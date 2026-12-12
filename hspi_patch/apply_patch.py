#!/usr/bin/env python3
"""
Binary-patch stock eagle_fw2.elf with compiled hspi_shim.elf.

Copies all stock eagle_fw2.elf segments untouched, appends hspi_shim sections
in free IRAM (0x4010fcc8+) and free DRAM (0x3fffb348+), writes the exact
trampoline/pointer patches from hspi_patch_map.md, emits eagle_fw2_patched.elf
(with both PT_LOAD and SHT_PROGBITS/STRTAB headers), and builds a flashable
0xe9 image via esptool.py.
"""

import argparse
import os
import re
import struct
import subprocess
import sys

# ELF32 constants
ELF_MAGIC = b"\x7fELF"
ET_EXEC = 2
EM_XTENSA = 94
PT_LOAD = 1
PF_X, PF_W, PF_R = 1, 2, 4

SHT_NULL = 0
SHT_PROGBITS = 1
SHT_SYMTAB = 2
SHT_STRTAB = 3
SHT_NOBITS = 8
SHF_WRITE = 1
SHF_ALLOC = 2
SHF_EXECINSTR = 4

# Stock eagle_fw2 memory bounds
STOCK_IRAM_START = 0x40100000
STOCK_IRAM_END = 0x4010FCC8
IRAM_LIMIT = 0x40110000
STOCK_BSS_START = 0x3FFE8898
STOCK_BSS_END = 0x3FFFB348
DRAM_SHIM_LIMIT = 0x3FFFF000

# Xtensa encodings: l32r a9, imm16; jx a9
def encode_l32r_a9_jx_a9(pc: int, lit_addr: int) -> bytes:
    """Encode 6-byte `l32r a9, lit_addr; jx a9` trampoline."""
    if lit_addr & 3:
        raise ValueError(f"Literal address 0x{lit_addr:08x} is not 4-byte aligned")
    base = (pc + 3) & ~3
    diff = lit_addr - base
    if diff >= 0 or diff < -262144 or (diff & 3) != 0:
        raise ValueError(f"l32r target 0x{lit_addr:08x} out of range for pc=0x{pc:08x}")
    imm16 = (diff >> 2) & 0xFFFF
    l32r_insn = 0x000091 | (imm16 << 8)  # opcode=1, t=9
    jx_insn = 0x0009A0                   # jx a9
    return struct.pack("<I", l32r_insn)[:3] + struct.pack("<I", jx_insn)[:3]


def encode_self_trampoline14(target: int) -> bytes:
    """Encode 14-byte self-contained trampoline at 4-byte aligned entry F:
    F+0: j F+8; F+3: 0x00; F+4: .word target; F+8: l32r a9, F+4; F+11: jx a9.
    """
    return (
        b"\x06\x01\x00\x00"
        + struct.pack("<I", target)
        + b"\x91\xff\xff\xa0\x09\x00"
    )


def read_cstr(blob: bytes, offset: int) -> str:
    end = blob.find(b"\x00", offset)
    if end == -1:
        end = len(blob)
    return blob[offset:end].decode("utf-8", errors="replace")


def verify_and_describe_0xe9(blob: bytes):
    """Verify an ESP8266 0xe9 ROM image checksum and return metadata."""
    if len(blob) < 16 or blob[0] != 0xE9:
        raise ValueError(f"Bad 0xe9 magic: {blob[:4].hex()}")
    seg_cnt = blob[1]
    entry = struct.unpack_from("<I", blob, 4)[0]
    off = 8
    segs = []
    csum = 0xEF
    for _ in range(seg_cnt):
        vaddr, sz = struct.unpack_from("<II", blob, off)
        off += 8
        seg_data = blob[off : off + sz]
        if len(seg_data) != sz:
            raise ValueError(f"Truncated 0xe9 segment at 0x{vaddr:08x}")
        for b in seg_data:
            csum ^= b
        segs.append((vaddr, sz))
        off += sz
    pad_end = (off + 16) & ~15
    if pad_end > len(blob):
        raise ValueError("Truncated 0xe9 checksum trailer")
    file_csum = blob[pad_end - 1]
    if file_csum != csum:
        raise ValueError(f"0xe9 checksum mismatch: got 0x{file_csum:02x}, expected 0x{csum:02x}")
    return {
        "entry": entry,
        "seg_cnt": seg_cnt,
        "segs": segs,
        "checksum": csum,
        "size": len(blob),
    }


def parse_0xe9_from_header(path: str):
    """Parse a C hex-byte header (e.g. eagle_fw1.h / eagle_fw2.h) containing a 0xe9 ROM image."""
    text = open(path, "r", encoding="utf-8", errors="ignore").read()
    # Strip C comments before extracting 0xNN byte literals
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//.*", "", text)
    blob = bytes(int(m, 16) for m in re.findall(r"0[xX][0-9a-fA-F]{1,2}", text))
    info = verify_and_describe_0xe9(blob)
    off = 8
    segs = []
    for _ in range(info["seg_cnt"]):
        vaddr, sz = struct.unpack_from("<II", blob, off)
        off += 8
        flags = (PF_R | PF_X) if vaddr >= 0x40000000 else (PF_R | PF_W)
        segs.append({"vaddr": vaddr, "flags": flags, "data": bytearray(blob[off : off + sz])})
        off += sz
    return info["entry"], 0x300, segs


def parse_stock_fw2(path: str):
    if path.endswith(".h"):
        e_entry, e_flags, segs = parse_0xe9_from_header(path)
        if e_entry != STOCK_IRAM_START:
            raise ValueError(f"Unexpected eagle_fw2 entry 0x{e_entry:08x}")
        if len(segs) != 3 or segs[0]["vaddr"] != STOCK_IRAM_START or len(segs[0]["data"]) != (STOCK_IRAM_END - STOCK_IRAM_START):
            raise ValueError("Unexpected segment layout in stock eagle_fw2.h")
        return e_entry, e_flags, segs
    data = open(path, "rb").read()
    if data[:4] != ELF_MAGIC:
        raise ValueError(f"{path}: bad ELF magic")
    e_entry, e_phoff, e_shoff, e_flags, e_ehsize, e_phentsize, e_phnum = struct.unpack_from(
        "<IIIIHHH", data, 24
    )
    if e_entry != STOCK_IRAM_START:
        raise ValueError(f"Unexpected eagle_fw2 entry 0x{e_entry:08x}")

    segs = []
    for i in range(e_phnum):
        p_type, p_off, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align = struct.unpack_from(
            "<IIIIIIII", data, e_phoff + i * e_phentsize
        )
        if p_type == PT_LOAD:
            segs.append(
                {
                    "vaddr": p_vaddr,
                    "flags": p_flags,
                    "data": bytearray(data[p_off : p_off + p_filesz]),
                }
            )
    if len(segs) != 3 or segs[0]["vaddr"] != STOCK_IRAM_START or len(segs[0]["data"]) != (STOCK_IRAM_END - STOCK_IRAM_START):
        raise ValueError("Unexpected segment layout in stock eagle_fw2.elf")
    return e_entry, e_flags, segs


def parse_shim_elf(path: str):
    data = open(path, "rb").read()
    if data[:4] != ELF_MAGIC:
        raise ValueError(f"{path}: bad ELF magic")
    e_shoff = struct.unpack_from("<I", data, 32)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 46)

    raw_shdrs = []
    for i in range(e_shnum):
        fields = struct.unpack_from("<IIIIIIIIII", data, e_shoff + i * e_shentsize)
        raw_shdrs.append(fields)

    shstr_off = raw_shdrs[e_shstrndx][4]
    shstr_sz = raw_shdrs[e_shstrndx][5]
    shstr = data[shstr_off : shstr_off + shstr_sz]

    sections = {}
    symtab_hdr = None
    strtab_hdr = None
    for idx, (sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size, sh_link, sh_info, sh_addralign, sh_entsize) in enumerate(raw_shdrs):
        name = read_cstr(shstr, sh_name)
        payload = b"" if sh_type == SHT_NOBITS else data[sh_offset : sh_offset + sh_size]
        sections[name] = {
            "type": sh_type,
            "flags": sh_flags,
            "addr": sh_addr,
            "size": sh_size,
            "align": sh_addralign,
            "data": payload,
        }
        if sh_type == SHT_SYMTAB:
            symtab_hdr = (sh_offset, sh_size, sh_entsize, sh_link)

    if symtab_hdr is None:
        raise ValueError(f"{path}: missing SHT_SYMTAB")
    sym_off, sym_sz, sym_ent, str_idx = symtab_hdr
    str_hdr = raw_shdrs[str_idx]
    strtab = data[str_hdr[4] : str_hdr[4] + str_hdr[5]]

    syms = {}
    for off in range(sym_off, sym_off + sym_sz, sym_ent):
        st_name, st_value, st_size, st_info, st_other, st_shndx = struct.unpack_from("<IIIBBH", data, off)
        sname = read_cstr(strtab, st_name)
        if sname:
            syms[sname] = st_value

    return sections, syms


def patch_u32(buf: bytearray, base: int, addr: int, expected: int, new_val: int, label: str):
    off = addr - base
    cur = struct.unpack_from("<I", buf, off)[0]
    if cur != expected:
        raise ValueError(
            f"{label} @ 0x{addr:08x}: expected 0x{expected:08x}, found 0x{cur:08x}"
        )
    struct.pack_into("<I", buf, off, new_val)
    print(f"  [patch ptr]  0x{addr:08x} ({label}): 0x{cur:08x} -> 0x{new_val:08x}")


def patch_bytes(buf: bytearray, base: int, addr: int, expected: bytes, replacement: bytes, label: str):
    off = addr - base
    cur = bytes(buf[off : off + len(expected)])
    if cur != expected:
        raise ValueError(
            f"{label} @ 0x{addr:08x}: expected {expected.hex()}, found {cur.hex()}"
        )
    buf[off : off + len(replacement)] = replacement
    print(f"  [patch code] 0x{addr:08x} ({label}): {cur.hex()} -> {replacement.hex()}")


def build_elf(entry: int, flags: int, out_sections):
    """
    Build a 32-bit LE Xtensa ELF containing BOTH PT_LOAD program headers
    (for loadable PROGBITS sections) AND full ELF section headers (for objdump & esptool.py).
    """
    load_secs = [s for s in out_sections if s["type"] == SHT_PROGBITS and len(s["data"]) > 0]

    # Build .shstrtab
    shstrtab = bytearray(b"\x00")
    sh_name_offs = [0]  # index 0 = SHT_NULL
    for s in out_sections:
        sh_name_offs.append(len(shstrtab))
        shstrtab.extend(s["name"].encode("ascii") + b"\x00")
    shstr_name_off = len(shstrtab)
    shstrtab.extend(b".shstrtab\x00")

    ehdr_sz = 52
    phdr_sz = 32
    shdr_sz = 40
    phoff = ehdr_sz
    data_cursor = ehdr_sz + len(load_secs) * phdr_sz

    # Assign file offsets (4-byte aligned)
    sec_offsets = {}
    for s in out_sections:
        if s["type"] == SHT_PROGBITS and len(s["data"]) > 0:
            data_cursor = (data_cursor + 3) & ~3
            sec_offsets[s["name"]] = data_cursor
            data_cursor += len(s["data"])
        else:
            sec_offsets[s["name"]] = 0

    shstr_file_off = (data_cursor + 3) & ~3
    data_cursor = shstr_file_off + len(shstrtab)
    shoff = (data_cursor + 3) & ~3

    e_shnum = 1 + len(out_sections) + 1  # NULL + out_sections + .shstrtab
    e_shstrndx = e_shnum - 1
    total_sz = shoff + e_shnum * shdr_sz

    out = bytearray(total_sz)

    # ELF header
    out[0:4] = ELF_MAGIC
    out[4] = 1  # ELFCLASS32
    out[5] = 1  # ELFDATA2LSB
    out[6] = 1  # EV_CURRENT
    struct.pack_into("<HHIIIIIHHHHHH", out, 16,
                     ET_EXEC, EM_XTENSA, 1, entry, phoff, shoff, flags,
                     ehdr_sz, phdr_sz, len(load_secs), shdr_sz, e_shnum, e_shstrndx)

    # Program headers & payloads
    for i, s in enumerate(load_secs):
        p_off = sec_offsets[s["name"]]
        p_flags = PF_R | (PF_X if (s["flags"] & SHF_EXECINSTR) else 0) | (PF_W if (s["flags"] & SHF_WRITE) else 0)
        struct.pack_into("<IIIIIIII", out, phoff + i * phdr_sz,
                         PT_LOAD, p_off, s["addr"], s["addr"],
                         len(s["data"]), len(s["data"]), p_flags, 4)
        out[p_off : p_off + len(s["data"])] = s["data"]

    # .shstrtab payload
    out[shstr_file_off : shstr_file_off + len(shstrtab)] = shstrtab

    # Section headers: 0=NULL, 1..N=out_sections, N+1=.shstrtab
    for idx, s in enumerate(out_sections, start=1):
        sz = s["size"] if s["type"] == SHT_NOBITS else len(s["data"])
        struct.pack_into("<IIIIIIIIII", out, shoff + idx * shdr_sz,
                         sh_name_offs[idx], s["type"], s["flags"], s["addr"],
                         sec_offsets[s["name"]], sz, 0, 0, s.get("align", 4), 0)

    struct.pack_into("<IIIIIIIIII", out, shoff + e_shstrndx * shdr_sz,
                     shstr_name_off, SHT_STRTAB, 0, 0,
                     shstr_file_off, len(shstrtab), 0, 0, 1, 0)

    return bytes(out)


def main():
    ap = argparse.ArgumentParser(description="Patch stock eagle_fw2.elf with HSPI shim")
    ap.add_argument("--stock-elf", default="../eagle_fw2.elf")
    ap.add_argument("--shim-elf", default="hspi_shim.elf")
    ap.add_argument("--out-elf", default="eagle_fw2_patched.elf")
    ap.add_argument("--out-bin", default="eagle_fw2_patched.bin")
    ap.add_argument("--esptool", default="C:/msys64/opt/ESP8266_RTOS_SDK/components/esptool_py/esptool/esptool.py")
    ap.add_argument("--trampoline-sip-tx", action="store_true",
                    help="Also overwrite 0x40100988 entry with 14-byte trampoline (in addition to 0x40100910 ptr)")
    ap.add_argument("--no-modem-sleep", action="store_true",
                    help="Patch pm_open (0x401085b0) to ret.n to disable autonomous modem-sleep")
    args = ap.parse_args()

    entry, e_flags, stock_segs = parse_stock_fw2(args.stock_elf)
    shim_secs, syms = parse_shim_elf(args.shim_elf)

    for req in (
        "shim_slc_init",
        "shim_slc_isr",
        "shim_sip_tx",
        "shim_hspi_isr",
        "shim_sip_send",
        "shim_sip_reclaim",
        "shim_sip_alloc_evt",
    ):
        if req not in syms:
            raise KeyError(f"Required symbol '{req}' missing from {args.shim_elf}")

    addr_slc_init = syms["shim_slc_init"]
    addr_slc_isr = syms["shim_slc_isr"]
    addr_sip_tx = syms["shim_sip_tx"]
    addr_hspi_isr = syms["shim_hspi_isr"]
    addr_sip_send = syms["shim_sip_send"]
    addr_sip_reclaim = syms["shim_sip_reclaim"]
    addr_sip_alloc_evt = syms["shim_sip_alloc_evt"]
    print(f"Resolved shim symbols: shim_slc_init=0x{addr_slc_init:08x}, "
          f"shim_slc_isr=0x{addr_slc_isr:08x}, shim_hspi_isr=0x{addr_hspi_isr:08x}, "
          f"shim_sip_tx=0x{addr_sip_tx:08x}, shim_sip_send=0x{addr_sip_send:08x}, "
          f"shim_sip_reclaim=0x{addr_sip_reclaim:08x}")

    iram_buf = stock_segs[0]["data"]

    # Merge .iram.text from hspi_shim.elf onto stock IRAM
    shim_iram = shim_secs.get(".iram.text")
    if shim_iram and len(shim_iram["data"]) > 0:
        if shim_iram["addr"] < STOCK_IRAM_END:
            raise ValueError(f"Shim IRAM 0x{shim_iram['addr']:08x} overlaps stock IRAM end 0x{STOCK_IRAM_END:08x}")
        if shim_iram["addr"] + len(shim_iram["data"]) > IRAM_LIMIT:
            raise ValueError(f"Shim IRAM exceeds 0x{IRAM_LIMIT:08x}")
        gap = shim_iram["addr"] - (STOCK_IRAM_START + len(iram_buf))
        if gap > 0:
            iram_buf.extend(b"\x00" * gap)
        iram_buf.extend(shim_iram["data"])
        print(f"Merged .iram.text: 0x{shim_iram['addr']:08x}..0x{shim_iram['addr']+len(shim_iram['data']):08x} "
              f"({len(shim_iram['data'])} B, {IRAM_LIMIT - (shim_iram['addr']+len(shim_iram['data']))} B free IRAM left)")

    # Overlay .dead_isr.text inside dead fw2_slc_isr space (0x401005f0..0x401007fc)
    dead_isr = shim_secs.get(".dead_isr.text")
    if dead_isr and len(dead_isr["data"]) > 0:
        if dead_isr["addr"] < 0x401005F0 or dead_isr["addr"] + len(dead_isr["data"]) > 0x401007FC:
            raise ValueError(f".dead_isr.text 0x{dead_isr['addr']:08x}+{len(dead_isr['data'])} out of dead fw2_slc_isr bounds")
        off = dead_isr["addr"] - STOCK_IRAM_START
        iram_buf[off : off + len(dead_isr["data"])] = dead_isr["data"]
        print(f"Placed .dead_isr.text: 0x{dead_isr['addr']:08x}..0x{dead_isr['addr']+len(dead_isr['data']):08x} "
              f"({len(dead_isr['data'])} B)")

    # Apply binary patches at hook addresses from hspi_patch_map.md
    print("Applying SLC/SIP hook patches:")
    # 1. slc_init (0x4010051c): literal @ 0x40100514, 6-byte trampoline @ 0x4010051c
    patch_u32(iram_buf, STOCK_IRAM_START, 0x40100514, 0x002A84F9, addr_slc_init, "slc_init_lit")
    patch_bytes(
        iram_buf, STOCK_IRAM_START, 0x4010051C,
        bytes.fromhex("12c1f0090101"),
        encode_l32r_a9_jx_a9(0x4010051C, 0x40100514),
        "slc_init_entry",
    )

    # 2. slc_isr (0x401005e4): literal @ 0x40100500 & 0x401005e0, 6-byte trampoline @ 0x401005e4
    patch_u32(iram_buf, STOCK_IRAM_START, 0x40100500, 0x401005E4, addr_slc_isr, "slc_isr_attach_lit")
    patch_u32(iram_buf, STOCK_IRAM_START, 0x401005E0, 0x40004CF0, addr_slc_isr, "slc_isr_lit")
    patch_bytes(
        iram_buf, STOCK_IRAM_START, 0x401005E4,
        bytes.fromhex("0c0812c1e0c9"),
        encode_l32r_a9_jx_a9(0x401005E4, 0x401005E0),
        "slc_isr_entry",
    )

    # 3. sip_tx_cb (0x40100988): literal @ 0x40100910 (and optional entry trampoline)
    patch_u32(iram_buf, STOCK_IRAM_START, 0x40100910, 0x40100988, addr_sip_tx, "sip_tx_cb_lit")
    if args.trampoline_sip_tx:
        patch_bytes(
            iram_buf, STOCK_IRAM_START, 0x40100988,
            bytes.fromhex("30532012c1e0c26101f261040901"),
            encode_self_trampoline14(addr_sip_tx),
            "sip_tx_cb_entry",
        )

    # 4. sip_send (0x40005808 -> shim_sip_send) via literal @ 0x40100b34
    patch_u32(iram_buf, STOCK_IRAM_START, 0x40100B34, 0x40005808, addr_sip_send, "sip_send_lit")

    # 5. sip_reclaim_tx_data_pkt (0x400052c0 -> shim_sip_reclaim) via literal @ 0x40100984
    patch_u32(iram_buf, STOCK_IRAM_START, 0x40100984, 0x400052C0, addr_sip_reclaim, "sip_reclaim_lit")
    patch_u32(iram_buf, STOCK_IRAM_START, 0x40100BCC, 0x40005180, addr_sip_alloc_evt, "sip_alloc_evt_lit")
    if args.no_modem_sleep:
        patch_bytes(
            iram_buf, STOCK_IRAM_START, 0x401085B0,
            bytes.fromhex("12c1f0"),
            bytes.fromhex("0df000"),
            "pm_open_disable",
        )

    # Collect output ELF sections
    out_sections = [
        {
            "name": ".text",
            "type": SHT_PROGBITS,
            "flags": SHF_ALLOC | SHF_EXECINSTR,
            "addr": STOCK_IRAM_START,
            "data": bytes(iram_buf),
            "align": 4,
        },
        {
            "name": ".data0",
            "type": SHT_PROGBITS,
            "flags": SHF_ALLOC | SHF_WRITE,
            "addr": stock_segs[1]["vaddr"],
            "data": bytes(stock_segs[1]["data"]),
            "align": 4,
        },
        {
            "name": ".data1",
            "type": SHT_PROGBITS,
            "flags": SHF_ALLOC | SHF_WRITE,
            "addr": stock_segs[2]["vaddr"],
            "data": bytes(stock_segs[2]["data"]),
            "align": 4,
        },
    ]

    # Enforce zero .data / .rodata / .irom0.text so 3-segment 0xe9 layout is preserved
    for forbidden in (".data", ".rodata", ".rodata.str1.1", ".irom0.text"):
        sec = shim_secs.get(forbidden)
        if sec and len(sec["data"]) > 0:
            raise ValueError(
                f"Shim section '{forbidden}' has {len(sec['data'])} B; must be 0 to preserve 3-segment 0xe9 image"
            )

    out_sections.append(
        {
            "name": ".bss",
            "type": SHT_NOBITS,
            "flags": SHF_ALLOC | SHF_WRITE,
            "addr": STOCK_BSS_START,
            "size": STOCK_BSS_END - STOCK_BSS_START,
            "data": b"",
            "align": 4,
        }
    )

    shim_bss = shim_secs.get(".bss")
    if shim_bss and shim_bss["size"] > 0:
        if shim_bss["addr"] < STOCK_BSS_END or shim_bss["addr"] + shim_bss["size"] > DRAM_SHIM_LIMIT:
            raise ValueError(f"Shim .bss 0x{shim_bss['addr']:08x} out of safe DRAM bounds")
        out_sections.append(
            {
                "name": ".shim.bss",
                "type": SHT_NOBITS,
                "flags": SHF_ALLOC | SHF_WRITE,
                "addr": shim_bss["addr"],
                "size": shim_bss["size"],
                "data": b"",
                "align": 4,
            }
        )

    patched_elf = build_elf(entry, e_flags, out_sections)
    with open(args.out_elf, "wb") as f:
        f.write(patched_elf)
    print(f"Wrote {args.out_elf} ({len(patched_elf)} B)")

    # Convert to flashable ESP8266 v1 0xe9 image via esptool.py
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

    # Validate 0xe9 image structure & XOR checksum
    raw_bin = open(args.out_bin, "rb").read()
    info = verify_and_describe_0xe9(raw_bin)
    seg_addrs = [a for a, _ in info["segs"]]
    expected_segs = [0x40100000, 0x3FFE8000, 0x3FFE83E0]
    if info["seg_cnt"] != 3 or seg_addrs != expected_segs:
        raise ValueError(f"Expected 3 segments {expected_segs}, got {seg_addrs}")
    seg_desc = ", ".join(f"0x{a:08x}:0x{l:x}" for a, l in info["segs"])
    print(
        f"[0xe9 OK] {args.out_bin} ({info['size']} B): "
        f"entry=0x{info['entry']:08x}, segs={info['seg_cnt']} [{seg_desc}], "
        f"csum=0x{info['checksum']:02x}"
    )


if __name__ == "__main__":
    main()
