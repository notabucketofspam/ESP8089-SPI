/*
 * Standalone Stage-0 Flash Boot Stub for HSPI-patched eagle_fw2 (ESP-12F)
 *
 * Lives at flash 0x00000 alongside eagle_fw1's RF/PHY calibration code:
 *   1. Zeros eagle_fw1 BSS and runs eagle_fw1 RF/PHY calibration with
 *      esp_init_data so RTC RAM 0x60001000+ (magic 0x471a0000) is populated.
 *   2. Reads eagle_fw2_patched.bin from flash offset 0x10000 via Mask ROM
 *      SPIRead (0x40004b1c), staging its IRAM segment at 0x3ffeb000 and loading
 *      its DRAM segments directly into 0x3ffe8000 / 0x3ffe83e0.
 *   3. Copies a 16-byte word-copy+jump trampoline to free top IRAM 0x4010ffec
 *      and transfers execution cleanly to eagle_fw2_patched (0x40100000).
 */

#include <stdint.h>
#include "../../esp_init_data.h"

#define FW1_BSS_START       0x3ffe8a20u
#define FW1_BSS_END         0x3ffef4f0u
#define FW1_LLDESC_INIT     0x4010006cu
#define FW1_PUTC1           0x401005b0u
#define FW1_PHY_CAL         0x40103e98u

#define FW2_FLASH_OFFSET    0x00010000u
#define FW2_IRAM_STAGE_BUF  0x3ffeb000u
#define FW2_TRAMP_ADDR      0x4010ffecu
#define RTC_CAL_MAGIC_REG   0x6000107cu
#define ROM_ETS_RUN_ADDR    0x40000e04u

typedef int (*rom_spird_fn)(uint32_t src_addr, uint32_t *des_addr, int32_t size);
typedef void (*rom_printf_fn)(const char *fmt, ...);
typedef void (*rom_putc1_fn)(void (*putc_fn)(int));
typedef void (*rom_eprintf_init_fn)(void);
typedef void (*fw1_phy_cal_fn)(void *init_data);
typedef void (*stage0_fn)(const uint32_t *src, uint32_t *dst, const uint32_t *dst_end, uint32_t entry, uint32_t ra);

#define LOAD_PTR(val) ({ void *_p = (void *)(uint32_t)(val); __asm__ volatile("" : "+r"(_p)); _p; })

#define rom_spi_read           ((rom_spird_fn)LOAD_PTR(0x40004b1cu))
#define rom_spi_unlock         ((int (*)(void))LOAD_PTR(0x40004878u))
#define rom_ets_printf         ((rom_printf_fn)LOAD_PTR(0x400024ccu))
#define rom_install_putc1      ((rom_putc1_fn)LOAD_PTR(0x4000242cu))
#define rom_install_uart_printf ((void (*)(void))LOAD_PTR(0x40002438u))
#define rom_eprintf_init       ((rom_eprintf_init_fn)LOAD_PTR(0x40001cb8u))
#define fw1_ll_init            ((void (*)(void))LOAD_PTR(FW1_LLDESC_INIT))
#define fw1_phy_cal            ((fw1_phy_cal_fn)LOAD_PTR(FW1_PHY_CAL))

/*
 * Position-independent 20-byte copier + IRQ restore + jump, copied to 0x4010ffec:
 *   a2=src, a3=dst, a4=dst_end, a5=fw2_entry, a6=rom_return_addr (ets_run)
 */
__asm__(
    ".section .boot.text, \"ax\"\n"
    ".align 4\n"
    ".global stage0_trampoline\n"
    "stage0_trampoline:\n"
    "1: l32i.n a7, a2, 0\n"
    "   addi.n a2, a2, 4\n"
    "   s32i.n a7, a3, 0\n"
    "   addi.n a3, a3, 4\n"
    "   bltu   a3, a4, 1b\n"
    "   rsil   a7, 0\n"
    "   mov.n  a0, a6\n"
    "   jx     a5\n"
    "   .align 4\n"
    ".global stage0_trampoline_end\n"
    "stage0_trampoline_end:\n"
);

extern uint32_t stage0_trampoline[];
extern uint32_t stage0_trampoline_end[];

static void flash_read_chunks(uint32_t flash_off, uint32_t dst_addr, uint32_t byte_len)
{
    uint32_t aligned = (byte_len + 3u) & ~3u;
    uint32_t done = 0u;
    while (done < aligned) {
        uint32_t chunk = aligned - done;
        if (chunk > 4096u) {
            chunk = 4096u;
        }
        rom_spi_read(flash_off + done, (uint32_t *)(dst_addr + done), (int32_t)chunk);
        done += chunk;
    }
}

void __attribute__((noreturn)) boot_stub_main(void)
{
    for (uint32_t *p = (uint32_t *)FW1_BSS_START; p < (uint32_t *)FW1_BSS_END; p++) {
        *p = 0u;
    }

    rom_install_putc1((void (*)(int))LOAD_PTR(FW1_PUTC1));
    rom_ets_printf("\r\n[boot_stub] running fw1 RF/PHY cal...\r\n");

    fw1_ll_init();
    // rom_eprintf_init();
    fw1_phy_cal((void *)esp_init_data);

    uint32_t rtc_magic = *(volatile uint32_t *)RTC_CAL_MAGIC_REG;
    rom_ets_printf("[boot_stub] PHY cal done (RTC 0x6000107c=0x%08x)\r\n", rtc_magic);

    rom_spi_unlock();

    uint32_t hdr[2];
    rom_spi_read(FW2_FLASH_OFFSET, hdr, 8);
    uint32_t magic = hdr[0] & 0xffu;
    uint32_t seg_cnt = (hdr[0] >> 8) & 0xffu;
    uint32_t fw2_entry = hdr[1];

    if (magic != 0xe9u || seg_cnt == 0u || seg_cnt > 4u) {
        rom_ets_printf("[boot_stub] bad fw2 header @0x%x: hdr0=0x%08x\r\n", FW2_FLASH_OFFSET, hdr[0]);
        for (;;) {
        }
    }

    rom_ets_printf("[boot_stub] loading fw2 (%u segs, entry=0x%08x) from 0x%x\r\n",
                   seg_cnt, fw2_entry, FW2_FLASH_OFFSET);

    uint32_t flash_off = FW2_FLASH_OFFSET + 8u;
    uint32_t seg0_dst = 0x40100000u;
    uint32_t seg0_len = 0u;

    for (uint32_t i = 0u; i < seg_cnt; i++) {
        uint32_t shdr[2];
        rom_spi_read(flash_off, shdr, 8);
        flash_off += 8u;

        uint32_t load_addr = shdr[0];
        uint32_t seg_len = shdr[1];

        if (load_addr >= 0x40100000u && load_addr < 0x40110000u) {
            if (load_addr + seg_len > FW2_TRAMP_ADDR) {
                rom_ets_printf("[boot_stub] IRAM seg too big: 0x%08x+0x%x\r\n", load_addr, seg_len);
                for (;;) {
                }
            }
            flash_read_chunks(flash_off, FW2_IRAM_STAGE_BUF, seg_len);
            seg0_dst = load_addr;
            seg0_len = seg_len;
        } else {
            flash_read_chunks(flash_off, load_addr, seg_len);
        }
        flash_off += seg_len;
    }

    /* Restore Mask ROM default UART putc1 before overwriting fw1 IRAM */
    rom_install_uart_printf();

    __asm__ volatile("rsil a2, 15" ::: "a2");

    uint32_t *tramp_dst = (uint32_t *)FW2_TRAMP_ADDR;
    uint32_t words = (uint32_t)(stage0_trampoline_end - stage0_trampoline);
    for (uint32_t i = 0u; i < words; i++) {
        tramp_dst[i] = stage0_trampoline[i];
    }

    ((stage0_fn)FW2_TRAMP_ADDR)(
        (const uint32_t *)FW2_IRAM_STAGE_BUF,
        (uint32_t *)seg0_dst,
        (const uint32_t *)(seg0_dst + ((seg0_len + 3u) & ~3u)),
        fw2_entry,
        ROM_ETS_RUN_ADDR
    );
    for (;;) {
    }
}
