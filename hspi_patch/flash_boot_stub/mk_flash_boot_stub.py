#!/usr/bin/env python3
"""
Merge stock eagle_fw1.elf RF/PHY calibration code with boot_stub_code.elf
into flash_boot_stub.elf / flash_boot_stub.bin (flash offset 0x00000), and
optionally assemble the combined esp12f_hspi_fw.bin image:
  0x00000: flash_boot_stub.bin (<= 64 KB)
  0x10000: eagle_fw2_patched.bin
"""

import argparse
import os
import struct
import subprocess
import sys

PATCH_FW2_DIR = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, PATCH_FW2_DIR)

from apply_patch import (
    PT_LOAD,
    SHT_PROGBITS,
    SHF_ALLOC,
    SHF_EXECINSTR,
    SHF_WRITE,
    build_elf,
    parse_0xe9_from_header,
    parse_shim_elf,
    verify_and_describe_0xe9,
)


def parse_fw1_segments(fw1_path):
    if fw1_path.endswith(".h"):
        _, e_flags, segs = parse_0xe9_from_header(fw1_path)
        if len(segs) != 3 or segs[0]["vaddr"] != 0x40100000:
            raise ValueError(f"Unexpected eagle_fw1.h layout: {[hex(s['vaddr']) for s in segs]}")
        return e_flags, segs
    blob = open(fw1_path, "rb").read()
    e_entry, e_phoff, _, e_flags, _, e_phentsize, e_phnum = struct.unpack_from(
        "<IIIIHHH", blob, 0x18
    )
    segs = []
    for i in range(e_phnum):
        p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align = struct.unpack_from(
            "<8I", blob, e_phoff + i * e_phentsize
        )
        if p_type == PT_LOAD and p_filesz > 0:
            segs.append(
                {
                    "vaddr": p_vaddr,
                    "flags": p_flags,
                    "data": bytearray(blob[p_offset : p_offset + p_filesz]),
                }
            )
    if len(segs) != 3 or segs[0]["vaddr"] != 0x40100000:
        raise ValueError(f"Unexpected eagle_fw1.elf layout: {[hex(s['vaddr']) for s in segs]}")
    return e_flags, segs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--fw1-elf", required=True)
    ap.add_argument("--stub-elf", required=True)
    ap.add_argument("--fw2-bin", default=None)
    ap.add_argument("--out-elf", required=True)
    ap.add_argument("--out-bin", required=True)
    ap.add_argument("--out-flash", default=None)
    ap.add_argument("--esptool", default="C:/msys64/opt/ESP8266_RTOS_SDK/components/esptool_py/esptool/esptool.py")
    args = ap.parse_args()

    e_flags, fw1_segs = parse_fw1_segments(args.fw1_elf)
    stub_secs, syms = parse_shim_elf(args.stub_elf)

    if "boot_stub_main" not in syms:
        raise KeyError("boot_stub_main symbol missing from boot_stub_code.elf")
    entry = syms["boot_stub_main"]

    iram = bytearray(fw1_segs[0]["data"])
    stub_text = stub_secs[".text"]
    fw1_end = 0x40100000 + len(iram)
    if stub_text["addr"] < fw1_end:
        raise ValueError(f"boot_stub .text 0x{stub_text['addr']:08x} overlaps fw1 IRAM end 0x{fw1_end:08x}")

    iram.extend(b"\x00" * (stub_text["addr"] - fw1_end))
    iram.extend(stub_text["data"])

    out_sections = [
        {
            "name": ".text",
            "type": SHT_PROGBITS,
            "flags": SHF_ALLOC | SHF_EXECINSTR,
            "addr": 0x40100000,
            "data": bytes(iram),
            "align": 4,
        },
        {
            "name": ".fw1_data0",
            "type": SHT_PROGBITS,
            "flags": SHF_ALLOC | SHF_WRITE,
            "addr": fw1_segs[1]["vaddr"],
            "data": bytes(fw1_segs[1]["data"]),
            "align": 4,
        },
        {
            "name": ".fw1_data1",
            "type": SHT_PROGBITS,
            "flags": SHF_ALLOC | SHF_WRITE,
            "addr": fw1_segs[2]["vaddr"],
            "data": bytes(fw1_segs[2]["data"]),
            "align": 4,
        },
    ]

    stub_data = stub_secs.get(".data")
    if not stub_data or len(stub_data["data"]) < 128:
        raise ValueError("boot_stub_code.elf .data missing esp_init_data (>= 128 B)")
    if not (0x3FFE8000 <= stub_data["addr"] and stub_data["addr"] + len(stub_data["data"]) <= 0x40000000):
        raise ValueError(f"boot_stub .data 0x{stub_data['addr']:08x} is not in DRAM (required for l8ui)")

    out_sections.append(
        {
            "name": ".stub_data",
            "type": SHT_PROGBITS,
            "flags": SHF_ALLOC | SHF_WRITE,
            "addr": stub_data["addr"],
            "data": bytes(stub_data["data"]),
            "align": 4,
        }
    )

    elf_bytes = build_elf(entry, e_flags, out_sections)
    with open(args.out_elf, "wb") as f:
        f.write(elf_bytes)

    cmd = [
        sys.executable,
        args.esptool,
        "--chip", "esp8266",
        "elf2image",
        "--version", "1",
        "--rom_print", "1",
        "-ff", "40m",
        "-fm", "qio",
        "-fs", "256KB",
        "-o", args.out_bin,
        args.out_elf,
    ]
    subprocess.check_call(cmd)

    stub_bin = open(args.out_bin, "rb").read()
    info = verify_and_describe_0xe9(stub_bin)
    seg_desc = ", ".join(f"0x{a:08x}:0x{l:x}" for a, l in info["segs"])
    print(
        f"[0xe9 OK] {args.out_bin} ({info['size']} B): "
        f"entry=0x{info['entry']:08x}, segs={info['seg_cnt']} [{seg_desc}], "
        f"csum=0x{info['checksum']:02x}"
    )

    if len(stub_bin) > 0x10000:
        raise ValueError(f"flash_boot_stub.bin ({len(stub_bin)} B) exceeds 0x10000 slot")

    if args.out_flash and args.fw2_bin:
        fw2_bin = open(args.fw2_bin, "rb").read()
        verify_and_describe_0xe9(fw2_bin)
        combined = stub_bin + (b"\xff" * (0x10000 - len(stub_bin))) + fw2_bin
        with open(args.out_flash, "wb") as f:
            f.write(combined)
        print(
            f"[FLASH IMAGE OK] {args.out_flash} ({len(combined)} B): "
            f"stub@0x00000 ({len(stub_bin)} B), fw2_patched@0x10000 ({len(fw2_bin)} B)"
        )


if __name__ == "__main__":
    main()
