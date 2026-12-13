/*
 * Bidirectional 64-Byte Chunked HSPI Slave Transport Shim for eagle_fw2.elf
 *
 * Replaces SDIO/SLC (0x60000bxx, GPIO6-11) with HSPI Slave (SPI1 @ 0x60000100,
 * GPIO12=MISO, GPIO13=MOSI, GPIO14=SCLK, GPIO15=CS0, GPIO4=active-low OOB IRQ).
 *
 * Fits within 824 B free IRAM (0x4010fcc8..0x4010ffff) with zero .data/.rodata
 * bytes (preserving stock 3-segment 0xe9 image layout).
 */

#include <stdint.h>

#define IRAM_SHIM __attribute__((section(".iram.text")))
#define DEAD_ISR_SHIM __attribute__((section(".dead_isr.text")))
#define NOINLINE  __attribute__((noinline))

extern void fw2_sip_rx_ctrl_dispatch(void *desc);
extern void fw2_sip_tx_cb(void *head, void *tail);
extern uint32_t __shim_bss_start[];
extern uint32_t __shim_bss_end[];

#define LOAD_PTR(val) ({ void *_p = (void *)(uint32_t)(val); __asm__ volatile("" : "+r"(_p)); _p; })

#define rom_intr_unlock()           ((void (*)(void))LOAD_PTR(0x40000f80u))()
#define rom_xtos_set_vpri(v)        ((uint32_t (*)(uint32_t))LOAD_PTR(0x40000574u))(v)
#define rom_isr_attach(n, fn, arg)  ((void (*)(int, void (*)(void *), void *))LOAD_PTR(0x40000f88u))((n), (fn), (arg))
#define rom_isr_mask(m)             ((void (*)(uint32_t))LOAD_PTR(0x40000f98u))(m)
#define rom_isr_unmask(m)           ((void (*)(uint32_t))LOAD_PTR(0x40000fa8u))(m)
#define rom_memcpy(d, s, n)         ((void *(*)(void *, const void *, uint32_t))LOAD_PTR(0x400018b4u))((d), (s), (n))
#define rom_bzero(d, n)             ((void (*)(void *, uint32_t))LOAD_PTR(0x40002ae8u))((d), (n))
#define rom_sip_reclaim_tx(d, s, l) ((void (*)(void *, void *, int))LOAD_PTR(0x400052c0u))((d), (s), (l))
#define rom_sip_get_ptr()           ((uint32_t (*)(void))LOAD_PTR(0x400058a8u))()
#define rom_ets_task(fn, p, q, l)   ((void (*)(void (*)(void *), uint8_t, void *, uint8_t))LOAD_PTR(0x40000dd0u))((fn), (p), (q), (l))
#define rom_ets_post(p, sig, par)   ((int (*)(uint8_t, uint32_t, uint32_t))LOAD_PTR(0x40000e24u))((p), (sig), (par))

static inline uint32_t irq_save(void)
{
    uint32_t ps;
    __asm__ volatile("rsil %0, 15" : "=a"(ps));
    return ps;
}

static inline void irq_restore(uint32_t ps)
{
    __asm__ volatile("wsr %0, ps; rsync" :: "a"(ps));
}

#define ETS_SLC_INUM            1
#define ETS_SPI_INUM            2

#define HSPI_SLV_RD_BUF_DONE    (1u << 0)
#define HSPI_SLV_WR_BUF_DONE    (1u << 1)
#define HSPI_SLV_WR_STA_DONE    (1u << 3)
#define HSPI_SLV_RAW_MASK       0x0bu
#define HSPI_SLV_CFG_VAL        ((1u << 30) | (1u << 29) | (1u << 28) | (0x0bu << 5))
#define OOB_GPIO_BIT            (1u << 4)
#define HSPI_MAGIC_READY        0xA5u

#define SHIM_MAX_PKT            1664u
#define SHIM_MAX_WORDS          (SHIM_MAX_PKT / 4u)
#define SHIM_TX_POOL_ADDR       0x3ffe9000u
#define SHIM_TX_POOL_SLOTS      4u
#define SHIM_TX_SLOT_STRIDE     2048u /* 0x3ffe9000..0x3ffeb000 (4 x 2048 B) */
#define SHIM_T2H_RING_ADDR      0x3ffeb000u
#define SHIM_T2H_SLOTS          8u    /* 0x3ffeb000..0x3ffee400 (8 x 1664 B < 0x3ffeeeb0) */
#define WDEV_RX_DESC_START      0x3fff25bcu
#define WDEV_RX_DESC_SPAN       (0x3fff3110u - WDEV_RX_DESC_START)

static DEAD_ISR_SHIM NOINLINE uint32_t *t2h_slot_ptr(uint32_t idx)
{
    uint32_t s = idx & (SHIM_T2H_SLOTS - 1u);
    return (uint32_t *)(SHIM_T2H_RING_ADDR + (((s << 3) + (s << 2) + s) << 7));
}

typedef struct lldesc_s {
    uint32_t word0;
    uint8_t *buf;
    struct lldesc_s *next;
} shim_lldesc_t;

typedef struct {
    shim_lldesc_t rx_desc;
    shim_lldesc_t evt_desc;
    uint32_t      tx_head;
    uint32_t      tx_tail;
    uint32_t      rx_off;
    uint32_t      rx_target;
    uint32_t      tx_chunk_off;
    uint32_t      tx_cnt;
    uint32_t      rx_free;     /* 1 = ready for host write, 0 = busy */
    uint32_t      rd_staged;   /* 1 = chunk 0 staged in SPI_W0..W15 on WR_STATUS demand */
    uint32_t      rx_ack;      /* 4-bit rolling per-chunk WR_BUF ACK */
    uint32_t      evt_seq;
    uint32_t      pending_credits;
    uint32_t      tx_pool_busy;
    uint32_t      hb_timer[6];
    uint32_t      evt_buf[16]; /* 64 B event staging buffer */
    uint32_t      rx_buf[SHIM_MAX_WORDS];
} shim_state_t;

static shim_state_t g_shim;

static DEAD_ISR_SHIM NOINLINE void copy16_words(volatile uint32_t *dst, const volatile uint32_t *src)
{
    uint32_t i = 16u;
    do {
        *dst++ = *src++;
    } while (--i);
}

static IRAM_SHIM NOINLINE void shim_sync_hw(shim_state_t *s)
{
    volatile uint32_t *m = (volatile uint32_t *)LOAD_PTR(0x60000100u);
    uint32_t tx_rem = 0u;

    if (s->tx_cnt) {
        tx_rem = (t2h_slot_ptr(s->tx_head)[0] >> 16) - s->tx_chunk_off;
    }
    m[4] = (HSPI_MAGIC_READY << 24) | ((s->rx_ack & 0xfu) << 20) |
           (s->rd_staged << 17) | (s->rx_free << 16) | tx_rem;
    (m + 0x80)[tx_rem ? 2 : 1] = OOB_GPIO_BIT;
}

/* HSPI Slave ISR (ETS_SPI_INUM = 2) */
void IRAM_SHIM shim_hspi_isr(void *arg)
{
    (void)arg;
    volatile uint32_t *m = (volatile uint32_t *)LOAD_PTR(0x60000100u);

    uint32_t st = m[12];
    if (!(st & HSPI_SLV_RAW_MASK)) {
        return;
    }
    m[12] = (0x0fu << 28);               /* Disable IRQ enables [9:5] + pulse SPI_SYNC_RESET, keep SLV_MODE|WR_RD_BUF|WR_RD_STA */
    m[12] = (0x07u << 28);               /* Clear raw status bits [4:0], keep SLV_MODE|WR_RD_BUF|WR_RD_STA */
    __asm__ volatile("memw");

    shim_state_t *s = (shim_state_t *)LOAD_PTR(&g_shim);

    if ((st & HSPI_SLV_WR_BUF_DONE) && s->rx_free) {
        s->rx_ack++;
        uint32_t off = s->rx_off;
        copy16_words(&s->rx_buf[off >> 2], m + 16);
        if (off == 0u) {
            s->rx_target = s->rx_buf[0] >> 16;
        }
        off += 64u;
        uint32_t tgt = s->rx_target;
        if (off >= tgt) {
            off = 0u;
            s->rx_desc.word0 = 2048u | (tgt << 12) | (3u << 30);
            s->rx_desc.buf = (uint8_t *)s->rx_buf;
            s->rx_free = 0u;
            rom_ets_post(28u, 0u, 0u);
        }
        s->rx_off = off;
    }

    if ((st & HSPI_SLV_WR_STA_DONE) && s->tx_cnt) {
        s->tx_chunk_off = 0u;
        copy16_words(m + 16, t2h_slot_ptr(s->tx_head));
        s->rd_staged = 1u;
    }

    if ((st & HSPI_SLV_RD_BUF_DONE) && s->tx_cnt) {
        uint32_t *slot = t2h_slot_ptr(s->tx_head);
        uint32_t off = s->tx_chunk_off + 64u;
        if (off >= (slot[0] >> 16)) {
            s->tx_head++;
            s->tx_cnt--;
            off = 0u;
            s->rd_staged = 0u;
        } else {
            copy16_words(m + 16, &slot[off >> 2]);
        }
        s->tx_chunk_off = off;
    }

    shim_sync_hw(s);
    m[12] = HSPI_SLV_CFG_VAL;            /* Re-enable RD_BUF/WR_BUF/WR_STA IRQ enables */
    m[0]  = (1u << 18);                  /* Re-arm SPI_CMD.usr (BIT18) */
}

void *DEAD_ISR_SHIM shim_sip_alloc_evt(uint32_t body_len, uint32_t evt_id);
void IRAM_SHIM shim_sip_send(void *head_ptr, void *tail_ptr);

static void IRAM_SHIM shim_rx_task(void *evt)
{
    (void)evt;
    shim_state_t *s = (shim_state_t *)LOAD_PTR(&g_shim);
    if ((s->rx_buf[0] & 0x0fu) == 0u) {
        if (*(const uint8_t *)&s->rx_buf[1] == 0x1bu) {
            s->pending_credits = 0x810u;
            shim_sip_send(shim_sip_alloc_evt(0u, 5u), (void *)0);
        } else {
            fw2_sip_rx_ctrl_dispatch(&s->rx_desc);
        }
    } else {
        uint32_t bit = 1u;
        for (uint32_t base = SHIM_TX_POOL_ADDR; bit < 16u; bit <<= 1, base += SHIM_TX_SLOT_STRIDE) {
            if (!(s->tx_pool_busy & bit)) {
                s->tx_pool_busy |= bit;
                shim_lldesc_t *td = (shim_lldesc_t *)base;
                uint8_t *tbuf = (uint8_t *)(base + 16u);
                rom_memcpy(tbuf, s->rx_buf, s->rx_target);
                td->word0 = s->rx_desc.word0;
                td->buf = tbuf;
                td->next = (shim_lldesc_t *)0;
                fw2_sip_tx_cb(td, td);
                break;
            }
        }
        if (bit == 16u) {
            return;
        }
    }
    uint32_t ps = irq_save();
    s->pending_credits += (s->rx_target >> 8) + 1u;
    s->rx_free = 1u;
    shim_sync_hw(s);
    irq_restore(ps);
}

/* Hook 1: Replaces stock slc_init (0x4010051c) */
void DEAD_ISR_SHIM shim_slc_init(void)
{
    shim_state_t *s = (shim_state_t *)LOAD_PTR(&g_shim);
    rom_bzero(s, sizeof(*s));
    s->rx_free = 1u;
    s->pending_credits = 0x10u;

    /* Populate DAT_3ffe88a0 (slc_info) and DAT_3ffe8898 (tx_hdr_len/flag) as stock 0x4010051c does */
    volatile uint32_t *slc_ptrs = (volatile uint32_t *)LOAD_PTR(0x3ffe8898u);
    uint32_t slc_info = rom_sip_get_ptr();
    slc_ptrs[0] = *(volatile uint32_t *)(slc_info + 0x30u);
    slc_ptrs[2] = slc_info;

    volatile uint32_t *m = (volatile uint32_t *)LOAD_PTR(0x60000100u);

    m[0x1cf] = m[0x1cf] & ~0x130u;     /* Ensure GPIO4 is FUNC_GPIO4 (0) */

    for (uint32_t i = 1u; i <= 4u; i++) {
        m[0x1c0 + i] = (m[0x1c0 + i] & ~0x130u) | 0xa0u;
    }

    uint32_t u = (1u << 18);
    uint32_t cfg = HSPI_SLV_CFG_VAL;
    m[2]  = 0u;                        /* SPI_CTRL: 0 */
    m[5]  = (u << 6);                  /* SPI_CTRL2: mosi_delay_num = 2 (1u << 24) */
    m[6]  = 0u;                        /* SPI_CLOCK (+0x18): 0 in slave mode */
    m[7]  = (3u << 30);                /* SPI_USER (+0x1c): usr_command=1, usr_addr=1, ck_i_edge=0 */
    m[8]  = (7u << 26) | (31u << 17) | (31u << 8); /* SPI_USER1: 8b addr, 32b mosi/miso */
    m[9]  = (7u << 28);                /* SPI_USER2: usr_command_bitlen = 7 (8b cmd) */
    m[11] = (u << 1) | (1u << 29);     /* SPI_PIN: slave_mode (BIT19) | SPI_IDLE_EDGE (BIT29, CPOL=1) */
    m[13] = (31u << 27) | (511u << 16) | (7u << 10) | (7u << 4);
    m[14] = 0u;                        /* SPI_SLAVE2: no dummy cycles */
    m[12] = cfg;                       /* Enter slave mode (cmd_define=0) */
    m[12] = cfg | (u << 13);           /* SLV_SYNC_RESET (BIT31) */
    m[12] = cfg;
    m[0]  = u;                         /* SPI_CMD: usr (BIT18) AFTER SLV_SYNC_RESET */

    shim_sync_hw(s);
    m[0x80 + 4] = OOB_GPIO_BIT;

    m[0x4c] &= ~0x3ffu; /* Disable/clear SPI0 (0x60000230) IRQ before unmasking shared ETS_SPI_INUM=2 */
    *(volatile uint32_t *)LOAD_PTR(0x3fffc010u) = 0x4000048cu; /* _xtos_exc_handler_table[4] = _xtos_l1int_handler */
    rom_ets_task(shim_rx_task, 28u, s->hb_timer, 3u);
    rom_isr_attach(ETS_SPI_INUM, shim_hspi_isr, (void *)0);
    rom_xtos_set_vpri(0xffffffffu);
    rom_intr_unlock();
    rom_isr_unmask(1u << ETS_SPI_INUM);
}

/* Hook 5: Replaces ROM sip_alloc_to_host_evt (0x40005180 via 0x40100bcc) */
void *DEAD_ISR_SHIM shim_sip_alloc_evt(uint32_t body_len, uint32_t evt_id)
{
    shim_state_t *s = (shim_state_t *)LOAD_PTR(&g_shim);
    uint32_t total = 12u + body_len;
    s->evt_desc.word0 = total | (total << 12) | (1u << 30);
    s->evt_desc.buf = (uint8_t *)s->evt_buf;
    s->evt_buf[0] = ((evt_id & 0xffu) << 8) | (total << 16);
    s->evt_buf[2] = 0u;
    return &s->evt_desc;
}

/* Hook 2: Replaces stock slc_isr (0x401005e4) */
void DEAD_ISR_SHIM shim_slc_isr(void *arg)
{
    (void)arg;
}

/* Hook 3: Replaces Target->Host sip_send (0x40005808 via 0x40100b34) */
void IRAM_SHIM shim_sip_send(void *head_ptr, void *tail_ptr)
{
    (void)tail_ptr;
    shim_lldesc_t *head = (shim_lldesc_t *)head_ptr;
    uint32_t ps = irq_save();
    shim_state_t *s = (shim_state_t *)LOAD_PTR(&g_shim);
    shim_lldesc_t *d = head;
    shim_lldesc_t *last = head;
    uint32_t cnt = s->tx_cnt;
    if (cnt < SHIM_T2H_SLOTS) {
        uint32_t *slot_buf = t2h_slot_ptr(s->tx_tail);
        uint8_t *dst = (uint8_t *)slot_buf;
        uint32_t rem = SHIM_MAX_PKT;
        uint32_t total = 0u;

        for (; d; d = d->next) {
            uint32_t dlen = (d->word0 >> 12) & 0xfffu;
            if (dlen > rem) {
                total = 0u;
                break;
            }
            total += dlen;
            rem -= dlen;
            rom_memcpy(dst, d->buf, dlen);
            dst += dlen;
        }
        if (total) {
            ((uint16_t *)slot_buf)[1] = (uint16_t)total;
            slot_buf[1] = (total << 12) | s->pending_credits;
            s->pending_credits = 0u;
            slot_buf[2] = s->evt_seq++;
            s->tx_tail++;
            s->tx_cnt = cnt + 1u;
            if (cnt == 0u) {
                shim_sync_hw(s);
            }
        }
    }

    if ((uint32_t)head - WDEV_RX_DESC_START < WDEV_RX_DESC_SPAN) {
        while (last->next) {
            last = last->next;
        }
        uint32_t slc_info = *(volatile uint32_t *)0x3ffe88a0u;
        (*(void (**)(void *, void *))(slc_info + 0x48u))(head, last);
    }
    irq_restore(ps);
}

/* Hook 4b: Reclaims HSPI RX slot when WDEV finishes TX (0x400052c0 via 0x40100984) */
void DEAD_ISR_SHIM shim_sip_reclaim(void *head_ptr, void *tail_ptr, int count)
{
    shim_lldesc_t *c = (shim_lldesc_t *)head_ptr;
    if (((uint32_t)c >> 13) != (SHIM_TX_POOL_ADDR >> 13)) {
        rom_sip_reclaim_tx(head_ptr, tail_ptr, count);
        return;
    }
    shim_state_t *s = (shim_state_t *)LOAD_PTR(&g_shim);
    for (;;) {
        s->tx_pool_busy &= ~(1u << (((uint32_t)c >> 11) & 3u));
        if (c == (shim_lldesc_t *)tail_ptr || !c->next)
            break;
        c = c->next;
    }
}
