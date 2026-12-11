/*
 * Linux mac80211 Host SPI Transport Backend for ESP8089-SPI (HSPI Slave Mode)
 *
 * Drop-in replacement for spi_sif_esp.c in ~/ESP8089-SPI when compiled with
 * HSPI_SLAVE=1 (-DCONFIG_ESP_HSPI_SLAVE).
 *
 * Matches patch_fw2/hspi_shim.c 64-byte chunked HSPI slave protocol on ESP-12F:
 *   - SPI1 (HSPI): GPIO12=MISO, GPIO13=MOSI, GPIO14=SCLK, GPIO15=CS0
 *   - OOB IRQ:     GPIO4 (active-low -> host esp_interrupt=26)
 *   - SPI Mode 0, spi1.0 (or platform spi_stub.c board config)
 *
 * Wire commands (SPI_SLAVE3 = 0x04010203, SPI_SLAVE1 = 0xf9ff1c70):
 *   0x01 RD_STATUS : [0x01] + 4B LE status read
 *   0x02 WR_BUF    : [0x02][0x00] + 64B chunk -> W0..W15
 *   0x03 RD_BUF    : [0x03][0x00] + 64B chunk <- W0..W15
 *   0x04 WR_STATUS : [0x04] + 4B LE status write
 *
 * RD_STATUS bits:
 *   [15:0]  pending Target->Host SIP frame byte length (0 if empty)
 *   [23:16] Host->Target RX credit slots (0 or 1)
 *   [31:24] magic/ready byte (0xA5)
 */

#if defined(ESP_USE_SPI) && defined(CONFIG_ESP_HSPI_SLAVE)

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/spi/spi.h>
#include <linux/interrupt.h>
#include <linux/kthread.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <net/mac80211.h>

#include "esp_pub.h"
#include "esp_sif.h"
static unsigned int esp_spi_speed = 4000000;
module_param(esp_spi_speed, uint, 0444);
#include "esp_sip.h"
#include "esp_ctrl.h"
#include "esp_debug.h"
#include "esp_file.h"
#include "sip2_common.h"
#ifdef USE_EXT_GPIO
#include "esp_ext.h"
#endif

#define HSPI_CMD_RD_STATUS      0x04
#define HSPI_CMD_WR_BUF         0x02
#define HSPI_CMD_RD_BUF         0x03
#define HSPI_CMD_WR_STATUS      0x04

#define HSPI_CHUNK_BYTES        64
#define HSPI_MAX_PKT_BYTES 1664
#define HSPI_MAGIC_READY        0xA5

#define HSPI_STATUS_MAGIC(s)    (((s) >> 24) & 0xffU)
#define HSPI_STATUS_CREDITS(s)  (((s) >> 16) & 0x0fU)
#define HSPI_STATUS_TX_LEN(s)   ((s) & 0xffffU)

struct esp_hspi_glue {
	struct spi_device *spi;
	struct esp_pub *epub;
	u8 sta_tx[6];
	u8 sta_rx[6];
	u8 tx_chunk[2 + HSPI_CHUNK_BYTES];
	u8 rd_cmd[2 + HSPI_CHUNK_BYTES];
	u8 rx_chunk[2 + HSPI_CHUNK_BYTES];
};

unsigned int esp_msg_level = ESP_DBG_ERROR | ESP_SHOW;

#ifdef ESP_ANDROID_LOGGER
bool log_off = false;
#endif

struct task_struct *sif_irq_thread;
struct esp_spi_ctrl *sif_sctrl;
static struct semaphore esp_powerup_sem;
static enum esp_sdio_state sif_sdio_state;
static struct esp_spi_resp spi_resp;
static struct esp_hspi_glue *g_hspi_glue;
static int esp_probe_err;

#define ESP_DMA_IBUFSZ 2048

static int __init esp_spi_init(void);
static void __exit esp_spi_exit(void);

#include "spi_stub.c"

static inline u32 hspi_le32_dec(const u8 *p)
{
	return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static struct esp_hspi_glue *hspi_glue_from_epub(struct esp_pub *epub)
{
	struct esp_spi_ctrl *sctrl;

	if (!epub || !epub->sif)
		return g_hspi_glue;
	sctrl = (struct esp_spi_ctrl *)epub->sif;
	if (!sctrl->spi)
		return g_hspi_glue;
	return g_hspi_glue;
}

static int esp_hspi_sif_init(struct spi_device *spi, struct esp_pub *epub, struct esp_spi_ctrl *sctrl)
{
	struct esp_hspi_glue *glue;

	(void)sctrl;
	glue = kzalloc(sizeof(*glue), GFP_KERNEL);
	if (!glue)
		return -ENOMEM;

	glue->spi = spi;
	glue->epub = epub;
	glue->sta_tx[0] = HSPI_CMD_RD_STATUS;
	glue->tx_chunk[0] = HSPI_CMD_WR_BUF;
	glue->tx_chunk[1] = 0x00;
	glue->rd_cmd[0] = HSPI_CMD_RD_BUF;
	glue->rd_cmd[1] = 0x00;
	g_hspi_glue = glue;

	/*
	 * Explicitly drive esp_cs0_pin (GPIO16 -> ESP GPIO15) LOW before
	 * triggering a target reset so ESP8266 always samples GPIO15 == 0
	 * and boots from SPI flash (boot mode 3,6) instead of SDIO (7,6).
	 */
	{
		int setup_ret;

		spi->mode &= ~SPI_CS_HIGH;
		spi->mode = SPI_MODE_2;
		spi->max_speed_hz = esp_spi_speed;
		setup_ret = spi_setup(spi);
		printk("esp8089_spi: spi_setup(SPI_MODE_2) ret=%d mode=0x%x max_speed_hz=%u cs_gpiod_active_low=%d\n",
		       setup_ret, spi->mode, spi->max_speed_hz,
		       spi_get_csgpiod(spi, 0) ? gpiod_is_active_low(spi_get_csgpiod(spi, 0)) : -1);
	}

	return 0;
}

static void esp_hspi_sif_exit(struct esp_spi_ctrl *sctrl)
{
	(void)sctrl;
	kfree(g_hspi_glue);
	g_hspi_glue = NULL;
}

struct esp_spi_resp *sif_get_spi_resp(void)
{
	return &spi_resp;
}

void sif_lock_bus(struct esp_pub *epub)
{
	EPUB_FUNC_CHECK(epub, _exit);
	spi_bus_lock(EPUB_TO_FUNC(epub)->controller);
_exit:
	return;
}

void sif_unlock_bus(struct esp_pub *epub)
{
	EPUB_FUNC_CHECK(epub, _exit);
	spi_bus_unlock(EPUB_TO_FUNC(epub)->controller);
_exit:
	return;
}

/*
 * All low-level transfers below assume spi_bus_lock() (sif_lock_bus) is held
 * and therefore MUST use spi_sync_locked() rather than spi_sync_transfer().
 */
static int hspi_sync_locked(struct esp_hspi_glue *glue, struct spi_message *msg)
{
	int ret;

	if (glue->spi->mode & SPI_NO_CS) {
		static int logged;
		int v1, v2, v3;
		/*
		 * Keep CS0 LOW at idle so ESP8266 GPIO15 stays strapped to 0,
		 * while providing active-LOW framing around each SPI transfer.
		 */
		sif_platform_cs0_set(1);
		v1 = esp_cs0_desc ? gpiod_get_raw_value(esp_cs0_desc) : -1;
		udelay(15);
		sif_platform_cs0_set(0);
		v2 = esp_cs0_desc ? gpiod_get_raw_value(esp_cs0_desc) : -1;
		udelay(15);
		ret = spi_sync_locked(glue->spi, msg);
		v3 = esp_cs0_desc ? gpiod_get_raw_value(esp_cs0_desc) : -1;
		if (!logged) {
			logged = 1;
			printk("esp8089_spi: hspi_sync cs0=%d->%d->%d ret=%d\n", v1, v2, v3, ret);
		}
		udelay(15);
		sif_platform_cs0_set(1);
		udelay(15);
		sif_platform_cs0_set(0);
		return ret;
	}

	return spi_sync_locked(glue->spi, msg);
}

static int hspi_read_status_locked(struct esp_hspi_glue *glue, u32 *status_out)
{
	struct spi_transfer xfer = {
		.tx_buf = glue->sta_tx,
		.rx_buf = glue->sta_rx,
		.len    = sizeof(glue->sta_tx),
	};
	struct spi_message msg;
	int ret;

	spi_message_init(&msg);
	spi_message_add_tail(&xfer, &msg);
	ret = hspi_sync_locked(glue, &msg);
	if (ret == 0)
		*status_out = hspi_le32_dec(&glue->sta_rx[1]);
	return ret;
}

static int hspi_write_status_locked(struct esp_hspi_glue *glue)
{
	static const u8 wr_sta[5] = { 0x01, 0, 0, 0, 0 };
	struct spi_transfer xfer = {
		.tx_buf = wr_sta,
		.len    = sizeof(wr_sta),
	};
	struct spi_message msg;

	spi_message_init(&msg);
	spi_message_add_tail(&xfer, &msg);
	return hspi_sync_locked(glue, &msg);
}

static int hspi_write_chunk64_locked(struct esp_hspi_glue *glue, const u8 *src, size_t len)
{
	struct spi_transfer xfer = {
		.tx_buf = glue->tx_chunk,
		.len    = 2 + HSPI_CHUNK_BYTES,
	};
	struct spi_message msg;

	glue->tx_chunk[0] = HSPI_CMD_WR_BUF;
	glue->tx_chunk[1] = 0x00;
	memset(glue->tx_chunk + 2, 0, HSPI_CHUNK_BYTES);
	if (len > 0)
		memcpy(glue->tx_chunk + 2, src, min_t(size_t, len, HSPI_CHUNK_BYTES));

	spi_message_init(&msg);
	spi_message_add_tail(&xfer, &msg);
	return hspi_sync_locked(glue, &msg);
}

static int hspi_read_chunk64_locked(struct esp_hspi_glue *glue, u8 *dst, size_t copy_len)
{
	struct spi_transfer xfer = {
		.tx_buf = glue->rd_cmd,
		.rx_buf = glue->rx_chunk,
		.len    = 2 + HSPI_CHUNK_BYTES,
	};
	struct spi_message msg;
	int ret;

	spi_message_init(&msg);
	spi_message_add_tail(&xfer, &msg);
	ret = hspi_sync_locked(glue, &msg);
	if (ret == 0 && copy_len > 0) {
		memcpy(dst, glue->rx_chunk + 2, min_t(size_t, copy_len, HSPI_CHUNK_BYTES));
	}
	return ret;
}

static int hspi_wait_rx_credit_locked(struct esp_hspi_glue *glue, int max_polls)
{
	u32 st = 0;
	int ret;
	int i;

	for (i = 0; i < max_polls; i++) {
		ret = hspi_read_status_locked(glue, &st);
		if (ret)
			return ret;
		if (HSPI_STATUS_MAGIC(st) == HSPI_MAGIC_READY &&
		    HSPI_STATUS_CREDITS(st) > 0)
			return 0;
		if (i < 8)
			udelay(5);
		else
			usleep_range(50, 120);
	}
	return -ETIMEDOUT;
}

#define HSPI_STATUS_RX_ACK(st) (((st) >> 20) & 0x0fU)

static int hspi_send_one_pkt_locked(struct esp_hspi_glue *glue, const u8 *pkt, u32 len)
{
	u32 off = 0;
	int ret;

	{
		static int wr_log_cnt = 0;
		if (wr_log_cnt < 15) {
			printk(KERN_INFO "esp8089_spi: TX[%d] len=%u hdr=%16ph\n",
			       ++wr_log_cnt, len, pkt);
		}
	}
	ret = hspi_wait_rx_credit_locked(glue, 400);
	if (ret)
		return ret;

	while (off < len) {
		u32 chunk = min_t(u32, HSPI_CHUNK_BYTES, len - off);

		u32 pre_st = 0, post_st = 0;
		u8 pre_ack = 0;
		int w;
		hspi_read_status_locked(glue, &pre_st);
		pre_ack = HSPI_STATUS_RX_ACK(pre_st);
		ret = hspi_write_chunk64_locked(glue, pkt + off, chunk);
		if (ret)
			return ret;
		for (w = 0; w < 250; w++) {
			if (hspi_read_status_locked(glue, &post_st) == 0 &&
			    HSPI_STATUS_RX_ACK(post_st) != pre_ack)
				break;
			if (w < 8)
				udelay(5);
			else
				usleep_range(50, 120);
		}
		if (w >= 250)
			printk(KERN_WARNING "esp8089_spi: WR_BUF off=%u chunk=%u/%u ack=%u->%u (%d)\n",
			       off, chunk, len, pre_ack, HSPI_STATUS_RX_ACK(post_st), w);
		off += chunk;
	}
	return 0;
}

static int esp_hspi_read_irq_pin(void)
{
	int gpio = esp_resolve_gpio(esp_interrupt);
	struct gpio_desc *d;

	if (gpio < 0)
		return gpio;
	d = gpio_to_desc(gpio);
	if (!d)
		return -ENODEV;
	return gpiod_get_raw_value(d);
}


void esp_hspi_debug_status(struct esp_pub *epub, const char *tag)
{
	struct esp_hspi_glue *glue = hspi_glue_from_epub(epub);
	u32 st = 0;
	int ret;

	if (!glue)
		return;
	sif_lock_bus(epub);
	ret = hspi_read_status_locked(glue, &st);
	u8 hb_buf[64] = { 0 };
	int hb_ret = -1;
	if (strcmp(tag, "before_chip_init") == 0 || strcmp(tag, "after_poll_bootup") == 0) {
		hb_ret = hspi_read_chunk64_locked(glue, hb_buf, sizeof(hb_buf));
	}
	sif_unlock_bus(epub);
	printk(KERN_INFO "esp8089_spi: RD_STATUS[%s] ret=%d st=0x%08x rx=%6ph magic=0x%02x cred=%u tx_len=%u irq_pin=%d\n",
	       tag, ret, st, glue->sta_rx, HSPI_STATUS_MAGIC(st),
	       HSPI_STATUS_CREDITS(st), HSPI_STATUS_TX_LEN(st), esp_hspi_read_irq_pin());
	if (hb_ret == 0)
		printk(KERN_INFO "esp8089_spi: HB_W8..W12 hb=0x%08x ie=0x%08x ps=0x%08x dport=0x%08x slave=0x%08x\n",
		       hspi_le32_dec(&hb_buf[32]), hspi_le32_dec(&hb_buf[36]),
		       hspi_le32_dec(&hb_buf[40]), hspi_le32_dec(&hb_buf[44]),
		       hspi_le32_dec(&hb_buf[48]));
	}

/* Called by esp_download_fw() when CONFIG_ESP_HSPI_SLAVE is enabled */
int esp_hspi_wait_ready(struct esp_pub *epub)
{
	struct esp_hspi_glue *glue = hspi_glue_from_epub(epub);
	u32 st = 0;
	int tries;
	int ret = -ENODEV;

	if (!glue)
		return -ENODEV;

	for (tries = 0; tries < 200; tries++) {
		sif_lock_bus(epub);
		ret = hspi_read_status_locked(glue, &st);
		if (tries == 0) {
			printk("esp8089_spi: RD_STATUS[0] rx=%6ph ret=%d mode=0x%x hz=%u\n",
			       glue->sta_rx, ret, glue->spi->mode, glue->spi->max_speed_hz);
		}
		sif_unlock_bus(epub);
		if (ret == 0 && HSPI_STATUS_MAGIC(st) == HSPI_MAGIC_READY) {
			if (HSPI_STATUS_TX_LEN(st) == 0) {
				int settle;
				for (settle = 0; settle < 10; settle++) {
					u32 st2 = 0;
					msleep(20);
					sif_lock_bus(epub);
					ret = hspi_read_status_locked(glue, &st2);
					sif_unlock_bus(epub);
					if (ret == 0 && HSPI_STATUS_MAGIC(st2) == HSPI_MAGIC_READY) {
						st = st2;
						if (HSPI_STATUS_TX_LEN(st2) > 0)
							break;
					}
				}
			}
			esp_dbg(ESP_DBG_ERROR,
				"esp8089_spi: HSPI slave ready (status=0x%08x, spi_mode=0x%x, cs0=%d, irq_pin=%d)\n",
				st, glue->spi->mode,
				esp_cs0_desc ? gpiod_get_raw_value(esp_cs0_desc) : -1,
				esp_hspi_read_irq_pin());
			return 0;
		}
		msleep(20);
	}

	esp_dbg(ESP_DBG_ERROR,
		"esp8089_spi: HSPI slave ready timeout (last=0x%08x, rx=%6ph, mode=0x%x, hz=%u, cs0=%d, ret=%d, irq_pin=%d)\n",
		st, glue->sta_rx, glue->spi->mode, glue->spi->max_speed_hz, esp_cs0_desc ? gpiod_get_raw_value(esp_cs0_desc) : -1, ret, esp_hspi_read_irq_pin());
	return -ETIMEDOUT;
}

/* Called by esp_io.c:sif_dsr(spi) whenever GPIO26 fires */
void esp_hspi_dsr(struct esp_spi_ctrl *sctrl)
{
	struct esp_hspi_glue *glue;
	struct esp_pub *epub;
	int guard = 32;
	u32 last_pending = 0;

	if (!sctrl || !sctrl->epub || sctrl->epub->wait_reset)
		return;

	epub = sctrl->epub;
	glue = hspi_glue_from_epub(epub);
	if (!glue)
		return;

	atomic_set(&sctrl->irq_handling, 1);

	while (guard--) {
		u32 st = 0;
		u32 pending;
		int ret;
		static int dsr_logs = 0;

		sif_lock_bus(epub);
		ret = hspi_read_status_locked(glue, &st);
		pending = (ret == 0 && HSPI_STATUS_MAGIC(st) == HSPI_MAGIC_READY)
			? HSPI_STATUS_TX_LEN(st) : 0;
		if (dsr_logs < 10) {
			dsr_logs++;
			printk(KERN_INFO "esp8089_spi: esp_hspi_dsr[%d] ret=%d st=0x%08x pending=%u irq_pin=%d\n",
			       dsr_logs, ret, st, pending, esp_hspi_read_irq_pin());
		}

		if (pending > 0 && pending <= HSPI_MAX_PKT_BYTES) {
			memset(&sctrl->slc_regs, 0, sizeof(sctrl->slc_regs));
			sctrl->slc_regs.config_w0 = pending;
			sctrl->slc_regs.intr_raw = epub->sip ? epub->sip->to_host_seq : 0;
			/* esp_dsr -> sip_rx calls esp_common_read() then sif_unlock_bus() */
			esp_dsr(epub);
			(void)last_pending;
		} else {
			sif_unlock_bus(epub);
			break;
		}
	}

	atomic_set(&sctrl->irq_handling, 0);
}

/*
 * Core SIF read/write primitives invoked by esp_io.c:
 *   esp_common_read  -> sif_spi_read_nosync / sif_spi_read_sync
 *   esp_common_write -> sif_spi_write_nosync / sif_spi_write_sync
 */
int sif_spi_read_nosync(struct esp_pub *epub, unsigned char *buf, int len,
			int dummymode, bool noround)
{
	struct esp_hspi_glue *glue = hspi_glue_from_epub(epub);
	int off = 0;
	int ret = 0;

	(void)dummymode;
	(void)noround;

	if (!glue || !buf || len <= 0)
		return -EINVAL;

	ret = hspi_write_status_locked(glue);
	if (ret)
		return ret;
	{
		int w;
		u32 st = 0;
		for (w = 0; w < 250; w++) {
			if (hspi_read_status_locked(glue, &st) == 0 && (st & (1u << 17)))
				break;
			if (w < 8)
				udelay(5);
			else
				usleep_range(50, 120);
		}
		if (w >= 250) {
			printk(KERN_WARNING "esp8089_spi: WR_STATUS stage timeout st=0x%08x\n", st);
			return -ETIMEDOUT;
		}
	}

	while (off < len) {
		int chunk = min(HSPI_CHUNK_BYTES, len - off);

		u32 pre_st = 0;
		if (off == 0)
			hspi_read_status_locked(glue, &pre_st);
		ret = hspi_read_chunk64_locked(glue, buf + off, chunk);
		if (ret)
			return ret;
		if (off == 0 && (buf[0] | buf[1] | buf[2] | buf[3]) == 0) {
			u32 zst = 0;
			hspi_read_status_locked(glue, &zst);
			printk(KERN_WARNING "esp8089_spi: ZERO RD_BUF len=%d pre_st=0x%08x zst=0x%08x rx=%8ph\n",
			       len, pre_st, zst, glue->rx_chunk);
		}
		{
			u32 prev_rem = (u32)(len - off);
			u32 post_st = 0;
			int w;
			off += chunk;
			for (w = 0; w < 250; w++) {
				if (hspi_read_status_locked(glue, &post_st) == 0 &&
				    HSPI_STATUS_MAGIC(post_st) == HSPI_MAGIC_READY &&
				    HSPI_STATUS_TX_LEN(post_st) != prev_rem)
					break;
				if (w < 8)
					udelay(5);
				else
					usleep_range(50, 120);
			}
			if (w >= 250) {
				printk(KERN_WARNING "esp8089_spi: RD_BUF timeout off=%d/%d prev_rem=%u post_st=0x%08x\n",
				       off, len, prev_rem, post_st);
				return -ETIMEDOUT;
			}
		}
	}
	return 0;
}

int sif_spi_read_sync(struct esp_pub *epub, unsigned char *buf, int len, int dummymode)
{
	int ret;

	sif_lock_bus(epub);
	ret = sif_spi_read_nosync(epub, buf, len, dummymode, false);
	sif_unlock_bus(epub);
	return ret;
}

int sif_spi_write_nosync(struct esp_pub *epub, unsigned char *buf, int len, int dummymode)
{
	struct esp_hspi_glue *glue = hspi_glue_from_epub(epub);
	int off = 0;

	(void)dummymode;

	if (!glue || !buf || len < 12)
		return -EINVAL;

	/* Split tx_aggr_buf concatenated SIP frames on sip_hdr::len boundaries */
	while (off < len) {
		const struct sip_hdr *hdr = (const struct sip_hdr *)(buf + off);
		u32 pkt_len = hdr->len;
		int ret;

		if (pkt_len == 0)
			break;
		if (pkt_len < 12 || pkt_len > HSPI_MAX_PKT_BYTES ||
		    (u32)off + pkt_len > (u32)len) {
			esp_dbg(ESP_DBG_ERROR,
				"esp8089_spi: bad SIP write frame off=%d pkt_len=%u tot=%d\n",
				off, pkt_len, len);
			return -EINVAL;
		}
		ret = hspi_send_one_pkt_locked(glue, buf + off, pkt_len);
		if (ret)
			return ret;
		{
			u32 step = (epub->sip && epub->sip->tx_blksz) ?
				   roundup(pkt_len, epub->sip->tx_blksz) : pkt_len;
			off += step;
		}
	}
	return 0;
}

int sif_spi_write_sync(struct esp_pub *epub, unsigned char *buf, int len, int dummymode)
{
	int ret;

	sif_lock_bus(epub);
	ret = sif_spi_write_nosync(epub, buf, len, dummymode);
	sif_unlock_bus(epub);
	return ret;
}

/* Compatibility symbols referenced by esp_io.c / esp_sif.h */
int sif_spi_read_mix_nosync(struct spi_device *spi, unsigned int addr,
			    unsigned char *buf, int len, int dummymode)
{
	(void)spi;
	(void)addr;
	(void)dummymode;
	if (buf && len > 0)
		memset(buf, 0, len);
	return 0;
}

int sif_spi_write_mix_nosync(struct spi_device *spi, unsigned int addr,
			     unsigned char *buf, int len, int dummymode)
{
	(void)spi;
	(void)addr;
	(void)buf;
	(void)len;
	(void)dummymode;
	return 0;
}

int sif_spi_epub_read_mix_nosync(struct esp_pub *epub, unsigned int addr,
				 unsigned char *buf, int len, int dummymode)
{
	(void)epub;
	return sif_spi_read_mix_nosync(NULL, addr, buf, len, dummymode);
}

int sif_spi_epub_read_mix_sync(struct esp_pub *epub, unsigned int addr,
			       unsigned char *buf, int len, int dummymode)
{
	(void)epub;
	return sif_spi_read_mix_nosync(NULL, addr, buf, len, dummymode);
}

int sif_spi_epub_write_mix_nosync(struct esp_pub *epub, unsigned int addr,
				  unsigned char *buf, int len, int dummymode)
{
	(void)epub;
	return sif_spi_write_mix_nosync(NULL, addr, buf, len, dummymode);
}

int sif_spi_epub_write_mix_sync(struct esp_pub *epub, unsigned int addr,
				unsigned char *buf, int len, int dummymode)
{
	(void)epub;
	return sif_spi_write_mix_nosync(NULL, addr, buf, len, dummymode);
}

int sif_spi_read_bytes(struct spi_device *spi, unsigned int addr,
		       unsigned char *dst, int count, int check_idle)
{
	(void)check_idle;
	return sif_spi_read_mix_nosync(spi, addr, dst, count, NOT_DUMMYMODE);
}

int sif_spi_write_bytes(struct spi_device *spi, unsigned int addr,
			unsigned char *src, int count, int check_idle)
{
	(void)check_idle;
	return sif_spi_write_mix_nosync(spi, addr, src, count, NOT_DUMMYMODE);
}

static int spi_irq_thread(void *data)
{
	struct spi_device *spi = (struct spi_device *)data;

	do {
		sif_dsr(spi);

		set_current_state(TASK_INTERRUPTIBLE);
		sif_platform_irq_mask(0);

		if (!kthread_should_stop())
			schedule();

		set_current_state(TASK_RUNNING);
	} while (!kthread_should_stop());
	return 0;
}

static int sif_setup_irq_thread(struct spi_device *spi)
{
	sif_irq_thread = kthread_run(spi_irq_thread, spi, "kspiirqd/eagle");
	if (IS_ERR(sif_irq_thread)) {
		esp_dbg(ESP_DBG_ERROR, "esp8089_spi: setup irq thread error!\n");
		return -1;
	}
	return 0;
}

static irqreturn_t sif_irq_handler(int irq, void *dev_id)
{
	(void)irq;
	(void)dev_id;

	{
		static int irq_logs = 0;
		if (irq_logs < 10) {
			irq_logs++;
			printk(KERN_INFO "esp8089_spi: sif_irq_handler[%d] irq=%d\n", irq_logs, irq);
		}
	}
	sif_platform_irq_mask(1);
	if (sif_platform_is_irq_occur()) {
		wake_up_process(sif_irq_thread);
	} else {
		sif_platform_irq_mask(0);
		return IRQ_NONE;
	}
	return IRQ_HANDLED;
}

void sif_enable_irq(struct esp_pub *epub)
{
	struct esp_spi_ctrl *sctrl;
	struct spi_device *spi;
	int err;

	if (!epub || !epub->sif) {
		ESSERT(0);
		return;
	}
	sctrl = (struct esp_spi_ctrl *)epub->sif;
	spi = sctrl->spi;
	if (!spi) {
		ESSERT(0);
		return;
	}

	mdelay(100);
	err = sif_platform_irq_init();
	if (err)
		return;

	err = request_irq(sif_platform_get_irq_no(), sif_irq_handler,
			  IRQF_TRIGGER_LOW | IRQF_NO_AUTOEN, "esp_spi_irq", spi);
	if (err) {
		esp_dbg(ESP_DBG_ERROR, "esp8089_spi: request_irq failed %d\n", err);
		sif_platform_irq_deinit();
		return;
	}

	err = sif_setup_irq_thread(spi);
	if (err) {
		free_irq(sif_platform_get_irq_no(), spi);
		sif_platform_irq_deinit();
		return;
	}

	atomic_set(&sctrl->irq_installed, 1);
}

void sif_disable_irq(struct esp_pub *epub)
{
	struct esp_spi_ctrl *sctrl;
	struct spi_device *spi;
	int i = 0;

	if (!epub || !epub->sif) {
		ESSERT(0);
		return;
	}
	sctrl = (struct esp_spi_ctrl *)epub->sif;
	spi = sctrl->spi;
	if (!spi || atomic_read(&sctrl->irq_installed) == 0)
		return;

	while (atomic_read(&sctrl->irq_handling)) {
		msleep(10);
		if (i++ >= 400)
			break;
	}

	free_irq(sif_platform_get_irq_no(), spi);
	kthread_stop(sif_irq_thread);
	sif_platform_irq_deinit();
	atomic_set(&sctrl->irq_installed, 0);
}

static int esp_spi_probe(struct spi_device *spi)
{
	struct esp_spi_ctrl *sctrl;
	struct esp_pub *epub;
	int err;

	printk("esp8089_spi: %s ENTER (HSPI_SLAVE)\n", __func__);

	sctrl = kzalloc(sizeof(*sctrl), GFP_KERNEL);
	if (!sctrl)
		return -ENOMEM;

	sctrl->dma_buffer = kzalloc(ESP_DMA_IBUFSZ, GFP_KERNEL);
	if (!sctrl->dma_buffer) {
		err = -ENOMEM;
		goto _err_sctrl;
	}

	sif_sctrl = sctrl;
	sctrl->slc_blk_sz = SIF_SLC_BLOCK_SIZE;

	epub = esp_pub_alloc_mac80211(&spi->dev);
	if (IS_ERR_OR_NULL(epub)) {
		err = epub ? PTR_ERR(epub) : -ENOMEM;
		goto _err_dma;
	}

	epub->sif = (void *)sctrl;
	epub->sdio_state = sif_sdio_state;
	sctrl->epub = epub;
	sctrl->spi = spi;
	spi_set_drvdata(spi, sctrl);

	err = esp_hspi_sif_init(spi, epub, sctrl);
	if (err)
		goto _err_epub;

	check_target_id(epub);

	err = esp_pub_init_all(epub);
	if (err) {
		esp_dbg(ESP_DBG_ERROR, "esp8089_spi: esp_pub_init_all failed: %d\n", err);
		goto _err_hspi;
	}

	esp_probe_err = 0;
	up(&esp_powerup_sem);
	printk("esp8089_spi: %s EXIT OK\n", __func__);
	return 0;

_err_hspi:
	sif_disable_irq(epub);
	esp_hspi_sif_exit(sctrl);
_err_epub:
	if (epub->sip) {
		sip_detach(epub->sip);
		epub->sip = NULL;
	}
	esp_pub_dealloc_mac80211(epub);
_err_dma:
	kfree(sctrl->dma_buffer);
_err_sctrl:
	kfree(sctrl);
	sif_sctrl = NULL;
	esp_probe_err = err;
	up(&esp_powerup_sem);
	return err;
}

static void esp_spi_remove(struct spi_device *spi)
{
	struct esp_spi_ctrl *sctrl = spi_get_drvdata(spi);

	esp_dbg(ESP_SHOW, "esp8089_spi: %s\n", __func__);
	if (!sctrl)
		return;

	if (sctrl->epub) {
		if (sctrl->epub->sip) {
			sif_disable_irq(sctrl->epub);
			sip_detach(sctrl->epub->sip);
			sctrl->epub->sip = NULL;
		}
		if (test_and_clear_bit(ESP_WL_FLAG_HW_REGISTERED, &sctrl->epub->wl.flags))
			ieee80211_unregister_hw(sctrl->epub->hw);
		esp_pub_dealloc_mac80211(sctrl->epub);
	}

	esp_hspi_sif_exit(sctrl);
	kfree(sctrl->dma_buffer);
	kfree(sctrl);
	sif_sctrl = NULL;
	spi_set_drvdata(spi, NULL);
}

static int esp_spi_suspend(struct device *dev)
{
	struct spi_device *spi = to_spi_device(dev);
	struct esp_spi_ctrl *sctrl = spi_get_drvdata(spi);

	if (sctrl && sctrl->epub)
		atomic_set(&sctrl->epub->ps.state, ESP_PM_ON);
	return 0;
}

static int esp_spi_resume(struct device *dev)
{
	(void)dev;
	return 0;
}

static const struct dev_pm_ops esp_spi_pm_ops = {
	.suspend = esp_spi_suspend,
	.resume  = esp_spi_resume,
};

extern struct spi_device_id esp_spi_id[];

struct spi_driver esp_spi_driver = {
	.id_table = esp_spi_id,
	.driver = {
		.name  = "eagle",
		.bus   = &spi_bus_type,
		.owner = THIS_MODULE,
		.pm    = &esp_spi_pm_ops,
	},
	.probe  = esp_spi_probe,
	.remove = esp_spi_remove,
};

static int esp_spi_dummy_probe(struct spi_device *spi)
{
	(void)spi;
	up(&esp_powerup_sem);
	return 0;
}

static void esp_spi_dummy_remove(struct spi_device *spi)
{
	(void)spi;
}

struct spi_driver esp_spi_dummy_driver = {
	.id_table = esp_spi_id,
	.driver = {
		.name  = "eagle_dummy",
		.bus   = &spi_bus_type,
		.owner = THIS_MODULE,
	},
	.probe  = esp_spi_dummy_probe,
	.remove = esp_spi_dummy_remove,
};

#ifdef REGISTER_SPI_BOARD_INFO
static struct spi_device *esp_spi_dev;
#endif

static int __init esp_spi_init(void)
{
#define ESP_WAIT_UP_TIME_MS 11000
	int err;

#ifdef REGISTER_SPI_BOARD_INFO
	sif_platform_register_board_info();
#endif

	esp_debugfs_init();
	request_init_conf();
	esp_wakelock_init();
	esp_wake_lock();

	sema_init(&esp_powerup_sem, 0);
	sif_platform_target_poweron();

	err = spi_register_driver(&esp_spi_dummy_driver);
	if (err)
		goto _fail;

#ifdef REGISTER_SPI_BOARD_INFO
	esp_spi_dev = sif_platform_new_device();
	if (!esp_spi_dev) {
		err = -ENODEV;
		goto _fail_dummy;
	}
#endif

	if (down_timeout(&esp_powerup_sem, msecs_to_jiffies(ESP_WAIT_UP_TIME_MS))) {
		err = -ENODEV;
		goto _fail_dummy;
	}
	spi_unregister_driver(&esp_spi_dummy_driver);

	/* Single-stage boot directly into flash-resident eagle_fw2_patched */
	sif_sdio_state = ESP_SDIO_STATE_FIRST_INIT;
	esp_probe_err = -ETIMEDOUT;
	sema_init(&esp_powerup_sem, 0);

	err = spi_register_driver(&esp_spi_driver);
	if (err)
		goto _fail;

	if (down_timeout(&esp_powerup_sem, msecs_to_jiffies(ESP_WAIT_UP_TIME_MS))) {
		esp_dbg(ESP_DBG_ERROR, "esp8089_spi: timed out waiting for probe completion\n");
		err = -ETIMEDOUT;
		goto _fail_driver;
	}
	if (esp_probe_err) {
		err = esp_probe_err;
		goto _fail_driver;
	}
	esp_wake_unlock();
	return 0;

_fail_driver:
	spi_unregister_driver(&esp_spi_driver);
	goto _fail;
_fail_dummy:
	spi_unregister_driver(&esp_spi_dummy_driver);
_fail:
#ifdef REGISTER_SPI_BOARD_INFO
	if (esp_spi_dev) {
		spi_unregister_device(esp_spi_dev);
		esp_spi_dev = NULL;
	}
#endif
	sif_platform_target_poweroff();
	sif_platform_cs0_release();
	esp_debugfs_exit();
	esp_wake_unlock();
	esp_wakelock_destroy();
	return err;
}

static void __exit esp_spi_exit(void)
{
	esp_debugfs_exit();
	spi_unregister_driver(&esp_spi_driver);
#ifdef REGISTER_SPI_BOARD_INFO
	if (esp_spi_dev) {
		spi_unregister_device(esp_spi_dev);
		esp_spi_dev = NULL;
	}
#endif
	sif_platform_target_poweroff();
	sif_platform_cs0_release();
	esp_wakelock_destroy();
}

MODULE_AUTHOR("Espressif System");
MODULE_DESCRIPTION("HSPI Slave transport backend for ESP8089-SPI / patched ESP8266 eagle_fw2");
MODULE_LICENSE("GPL");

#endif /* ESP_USE_SPI && CONFIG_ESP_HSPI_SLAVE */
