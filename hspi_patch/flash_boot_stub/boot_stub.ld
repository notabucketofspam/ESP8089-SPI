/* Linker script for stage-0 flash boot stub (runs alongside eagle_fw1 cal code) */

ENTRY(boot_stub_main)

MEMORY
{
    iram_boot (RX) : ORIGIN = 0x4010c140, LENGTH = 0x3eb0   /* 0x4010c140..0x4010ffef */
    dram_boot (RW) : ORIGIN = 0x3fffb400, LENGTH = 0x1000   /* 0x3fffb400..0x3fffc400 (above fw2 stage buf & below stack) */
}

SECTIONS
{
    .text : ALIGN(4)
    {
        *(.boot.text*)
        *(.text .text.*)
        *(.literal .literal.*)
        . = ALIGN(4);
    } > iram_boot

    .data : ALIGN(4)
    {
        *(.rodata .rodata.*)
        *(.data .data.*)
        . = ALIGN(4);
    } > dram_boot

    .bss (NOLOAD) : ALIGN(4)
    {
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(4);
    } > dram_boot

    /DISCARD/ :
    {
        *(.comment)
        *(.xtensa.info)
        *(.xt.lit)
        *(.xt.prop)
    }
}
