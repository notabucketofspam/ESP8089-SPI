/*
 * Linker script for standalone HSPI transport shim (hspi_shim.c)
 *
 * Places:
 *   - .iram.text  -> free IRAM after stock eagle_fw2.elf (0x4010fcc8..0x4010ffff, 824 B)
 *   - .irom0.text -> flash-cached IROM (0x40200000+ window, unused by active shim)
 *   - .bss        -> free DRAM above stock _bss_end (0x3fffb348..0x3fffc700, 5,048 B)
 *
 * All shim state resides in .shim.bss so eagle_fw2_patched.bin preserves the exact
 * 3-segment 0xe9 layout (0x40100000, 0x3ffe8000, 0x3ffe83e0) with zero 4th PT_LOAD.
 */

INCLUDE "rom_syms.ld"
shim_sip_tx = fw2_sip_tx_cb;

MEMORY
{
  dead_isr_seg (RX) : org = 0x401005f0, len = 0x020c
  iram0_seg    (RX) : org = 0x4010fcc8, len = 0x0324
  irom0_seg    (RX) : org = 0x40210000, len = 0x70000
  dram_shim    (RW) : org = 0x3fffb348, len = 0x0cb8
}

SECTIONS
{
  .dead_isr.text : ALIGN(4)
  {
    __shim_dead_isr_start = .;
    *(.dead_isr.text .dead_isr.text.*)
    . = ALIGN(4);
    __shim_dead_isr_end = .;
  } > dead_isr_seg

  .iram.text : ALIGN(4)
  {
    __shim_iram_start = .;
    *(.iram.text .iram.text.*)
    *(.literal .literal.* .text .text.*)
    . = ALIGN(4);
    __shim_iram_end = .;
  } > iram0_seg

  .irom0.text : ALIGN(4)
  {
    __shim_irom_start = .;
    *(.irom0.literal .irom0.literal.*)
    *(.irom0.text .irom0.text.*)
    . = ALIGN(4);
    __shim_irom_end = .;
  } > irom0_seg

  .data : ALIGN(4)
  {
    __shim_data_start = .;
    *(.data .data.*)
    *(.rodata .rodata.*)
    . = ALIGN(4);
    __shim_data_end = .;
  } > dram_shim

  .bss (NOLOAD) : ALIGN(4)
  {
    __shim_bss_start = .;
    *(.bss .bss.* COMMON)
    . = ALIGN(4);
    __shim_bss_end = .;
  } > dram_shim
}
