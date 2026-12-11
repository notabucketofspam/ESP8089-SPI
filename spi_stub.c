
#define MHz (1000000)

/* https://www.signal.com.tr/pdf/cat/8n-esp8266_spi_reference_en_v1.0.pdf */

#define SPI_FREQ (10000000)
//#define SPI_FREQ (20000000)                             //  1. 22.5Mhz     2. 45Mhz
//#define SPI_FREQ (30000000)                             //  1. 22.5Mhz     2. 45Mhz

//Below are for spi HZ 22.5M
#if (SPI_FREQ == 30000000)

#define CMD_RESP_SIZE   (10) //(50)    //Common respon wait time
#define DATA_RESP_SIZE_W   (142+45) // (1024*13)//   (1024*16)  //(398+400) // (1024*10)    //Only for Write bytes function, data write response.  max:(361+109) 
#define DATA_RESP_SIZE_R   (231+75) //  (340+102)  //(231+75)//(340+102)   //Only for Read bytes function, data write response    max:(340+102) 

#define BLOCK_W_DATA_RESP_SIZE_EACH          (10)           //For each data write resp size, in block write 
#define BLOCK_W_DATA_RESP_SIZE_FINAL (152) // (142+52)   //For final data write resp size, in block write ,max: 119

#define BLOCK_R_DATA_RESP_SIZE_1ST   (265)  // (231+75)    //For each data read resp size, in block read  ,max: 134
#define BLOCK_R_DATA_RESP_SIZE_EACH    (10)  // (20)   //For each data read resp size, in block read 

#elif(SPI_FREQ == 20000000)

#define CMD_RESP_SIZE (10)    //Common respon wait time
#define DATA_RESP_SIZE_W (103+40)    //Only for Write bytes function, data write response.  max: 103
#define DATA_RESP_SIZE_R (118+40)    //Only for Read bytes function, data write response  max: 118
//w: oxFF : 218 clock.     oxFE : 214 clock.  

#define BLOCK_W_DATA_RESP_SIZE_EACH          (20)           //For each data write resp size, in block write 
#define BLOCK_W_DATA_RESP_SIZE_FINAL     (112+40)    //For final data write resp size, in block write ,max :112

#define BLOCK_R_DATA_RESP_SIZE_1ST          (123+40)   //For each data read resp size, in block read ,max: 123
#define BLOCK_R_DATA_RESP_SIZE_EACH       (20)   //For each data read resp size, in block read 
//0xE5 ~0xFF  30us totoal 

#elif (SPI_FREQ == 10000000)

#define CMD_RESP_SIZE 10
#define DATA_RESP_SIZE_W 99
#define DATA_RESP_SIZE_R 10

#define BLOCK_W_DATA_RESP_SIZE_EACH  30
#define BLOCK_W_DATA_RESP_SIZE_FINAL 152

#define BLOCK_R_DATA_RESP_SIZE_1ST   61
#define BLOCK_R_DATA_RESP_SIZE_EACH  30

#else /* Per 1*MHz */

#define CMD_RESP_SIZE                 (0*(SPI_FREQ/1000000)+10)
#define DATA_RESP_SIZE_W              (4.4*(SPI_FREQ/1000000)+55)
#define DATA_RESP_SIZE_R              (14.8*(SPI_FREQ/1000000)-138)

#define BLOCK_W_DATA_RESP_SIZE_EACH   (-1*(SPI_FREQ/1000000)+40)
#define BLOCK_W_DATA_RESP_SIZE_FINAL  (0*(SPI_FREQ/1000000)+152)

#define BLOCK_R_DATA_RESP_SIZE_1ST    (10.2*(SPI_FREQ/1000000)-41)
#define BLOCK_R_DATA_RESP_SIZE_EACH   (-1*(SPI_FREQ/1000000)+40)

#endif

/*
x per 10*MHz

CMD_RESP_SIZE                 0x+10
DATA_RESP_SIZE_W              44x+55
DATA_RESP_SIZE_R              148x-138
                              
BLOCK_W_DATA_RESP_SIZE_EACH   -10x+40
BLOCK_W_DATA_RESP_SIZE_FINAL  0x+152

BLOCK_R_DATA_RESP_SIZE_1ST    102x-41
BLOCK_R_DATA_RESP_SIZE_EACH   -10x+40
*/

#include "esp_sif.h"
#include "linux/interrupt.h"
#include "linux/spi/spi.h"
#include <linux/init.h>

#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/driver.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/platform_device.h>
#include <linux/version.h>

/* *** *** Board info *** *** */

struct spi_device_id esp_spi_id[] = { 
  {"ESP8089_0", 0},
  {"ESP8089_1", 1},
  {"ESP8089_2", 2},
  {},
};
MODULE_DEVICE_TABLE(spi, esp_spi_id);

static int esp_cs0_pin = 16;
module_param(esp_cs0_pin, int, 0444);
MODULE_PARM_DESC(esp_cs0_pin, "SPI chip select zero");

#ifdef REGISTER_SPI_BOARD_INFO

#define MAX_SPEED_HZ (1000000)

static struct spi_controller *master;
static struct spi_device *spi;
static struct gpio_desc *esp_cs0_desc;
static int esp_cs0_gpio = -1;
static bool esp_cs0_owned;
static bool esp_cs0_dir_set;

static struct gpio_desc *esp_request_gpio_desc(int bcm_pin, const char *label, int *out_gpio);

static struct spi_board_info esp_board_spi_devices[] = {
  {
    .modalias = "ESP8089_0",
    .max_speed_hz = 1000000,
    .bus_num = 1,
    .chip_select = 0,
    .mode = SPI_MODE_2,
  },
};

static int esp_spi_find_controller_cb(struct device *dev, void *data)
{
  struct spi_controller **out = data;
  char name[16];
  struct device *child;

  snprintf(name, sizeof(name), "spi%u", esp_board_spi_devices[0].bus_num);
  child = device_find_child_by_name(dev, name);
  if (child) {
    if (child->class && strcmp(child->class->name, "spi_master") == 0) {
      *out = container_of(child, struct spi_controller, dev);
      return 1;
    }
    put_device(child);
  }
  return 0;
}

static struct spi_controller *esp_spi_find_controller(void)
{
  struct spi_controller *ctlr = NULL;

  bus_for_each_dev(&platform_bus_type, NULL, &ctlr, esp_spi_find_controller_cb);
  return ctlr;
}

void sif_platform_register_board_info(void) {
  //spi_register_board_info(esp_board_spi_devices, ARRAY_SIZE(esp_board_spi_devices));
}

static struct gpio_desc *esp_ensure_cs0_desc(struct spi_controller *ctlr) {
  struct spi_controller *found = NULL;

  if (esp_cs0_desc)
    return esp_cs0_desc;

  if (!ctlr) {
    found = esp_spi_find_controller();
    ctlr = found;
  }

  if (ctlr && ctlr->cs_gpiods && ctlr->cs_gpiods[0]) {
    esp_cs0_desc = ctlr->cs_gpiods[0];
    esp_cs0_owned = false;
    esp_cs0_dir_set = false;
  } else if (esp_cs0_pin >= 0) {
    struct gpio_desc *d = esp_request_gpio_desc(esp_cs0_pin, "esp_cs0_pin", &esp_cs0_gpio);
    if (!IS_ERR(d)) {
      esp_cs0_desc = d;
      esp_cs0_owned = true;
      esp_cs0_dir_set = false;
    }
  }

  if (found)
    put_device(&found->dev);

  return esp_cs0_desc;
}

void sif_platform_cs0_set(int high) {
  struct gpio_desc *d = esp_ensure_cs0_desc(master);
  if (!d)
    return;
  if (!esp_cs0_dir_set) {
    gpiod_direction_output_raw(d, high ? 1 : 0);
    esp_cs0_dir_set = true;
  } else {
    gpiod_set_raw_value(d, high ? 1 : 0);
  }
}

int sif_platform_cs0_get(void)
{
	return esp_cs0_desc ? gpiod_get_raw_value(esp_cs0_desc) : -1;
}

static __maybe_unused void sif_platform_cs0_release(void) {
  if (esp_cs0_desc) {
    gpiod_direction_output_raw(esp_cs0_desc, 0);
    if (esp_cs0_owned && esp_cs0_gpio >= 0) {
      gpio_free(esp_cs0_gpio);
      esp_cs0_gpio = -1;
      esp_cs0_owned = false;
    }
    esp_cs0_desc = NULL;
    esp_cs0_dir_set = false;
  }
}

struct spi_device* sif_platform_new_device(void) {
  master = esp_spi_find_controller();
  if(!master) {
    printk("esp8089_spi: FAILED to find master\n");
    return NULL;
  }
  if (hspi_copro) {
    esp_board_spi_devices[0].mode = SPI_MODE_2;
    printk("esp8089_spi: spi%u mode_bits=0x%x chosen mode=0x%x\n",
           esp_board_spi_devices[0].bus_num, master->mode_bits,
           esp_board_spi_devices[0].mode);
  }
  esp_ensure_cs0_desc(master);
  spi = spi_new_device( master, esp_board_spi_devices );
  put_device(&master->dev);
  if(!spi) {
    printk("esp8089_spi: FAILED to create slave\n");
    return NULL;
  }
  if(spi_setup(spi)) {
    printk("esp8089_spi: FAILED to setup slave\n");
    spi_unregister_device(spi);
    spi = NULL;
    return NULL;
  }

  return spi;
}
#else
void sif_platform_cs0_set(int high) { (void)high; }
static __maybe_unused void sif_platform_cs0_release(void) { }
#endif

/* *** *** Interrupt *** *** */

static int esp_interrupt = 26;
module_param(esp_interrupt, int, 0444);
MODULE_PARM_DESC(esp_interrupt, "Interrupt pin");

static int esp_interrupt_gpio = -1;
static int esp_interrupt_irq = -ENXIO;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 8, 0)
static int esp_gpio_match_bcm_chip(struct gpio_chip *gc, const void *data)
{
	return gc->label &&
	       (!strcmp(gc->label, "pinctrl-bcm2835") ||
		!strcmp(gc->label, "pinctrl-bcm2711") ||
		!strcmp(gc->label, "pinctrl-rp1"));
}

static int esp_resolve_gpio(int pin)
{
	struct gpio_device *gdev;
	int base;

	if (pin < 0)
		return -EINVAL;

	gdev = gpio_device_find(NULL, esp_gpio_match_bcm_chip);
	if (!gdev) {
		printk(KERN_ERR "esp8089_spi: failed to find Raspberry Pi GPIO chip\n");
		return -ENODEV;
	}

	base = gpio_device_get_base(gdev);
	gpio_device_put(gdev);
	if (base < 0)
		return base;

	/* Accept raw BCM pin numbers (e.g. 13, 16, 26) or pre-offset global numbers. */
	if (base > 0 && pin >= base)
		return pin;

	return base + pin;
}
#else
static int esp_resolve_gpio(int pin)
{
	return pin;
}
#endif

static struct gpio_desc *esp_request_gpio_desc(int bcm_pin, const char *label, int *out_gpio)
{
	struct gpio_desc *desc;
	int gpio;
	int ret;

	gpio = esp_resolve_gpio(bcm_pin);
	if (gpio < 0)
		return ERR_PTR(gpio);

	ret = gpio_request(gpio, label);
	if (ret) {
		printk(KERN_ERR "esp8089_spi: request gpio %d (%s) error %d\n", gpio, label, ret);
		return ERR_PTR(ret);
	}

	desc = gpio_to_desc(gpio);
	if (!desc) {
		gpio_free(gpio);
		printk(KERN_ERR "esp8089_spi: failed to get gpio desc for %d (%s)\n", gpio, label);
		return ERR_PTR(-ENODEV);
	}

	*out_gpio = gpio;
	return desc;
}

int sif_platform_irq_init(void) { 
	struct gpio_desc *desc;
	int gpio = -1;
	int ret;

	printk(KERN_ERR "esp8089_spi: %s enter\n", __func__);

	desc = esp_request_gpio_desc(esp_interrupt, "esp_interrupt", &gpio);
	if (IS_ERR(desc))
		return PTR_ERR(desc);

	ret = gpiod_direction_input(desc);
	if (ret) {
		gpio_free(gpio);
		printk(KERN_ERR "esp8089_spi: set irq gpio %d input error %d\n", gpio, ret);
		return ret;
	}

	ret = gpiod_to_irq(desc);
	if (ret < 0) {
		gpio_free(gpio);
		printk(KERN_ERR "esp8089_spi: gpio %d to irq error %d\n", gpio, ret);
		return ret;
	}

	esp_interrupt_gpio = gpio;
	esp_interrupt_irq = ret;

	sif_platform_irq_clear();

	udelay(1);

	return 0;
}

void sif_platform_irq_deinit(void) {
	esp_interrupt_irq = -ENXIO;
	if (esp_interrupt_gpio >= 0) {
		gpio_free(esp_interrupt_gpio);
		esp_interrupt_gpio = -1;
	}
}

int sif_platform_get_irq_no(void) { 
	return esp_interrupt_irq;
} 

int sif_platform_is_irq_occur(void) { 
  return 1;
}

void sif_platform_irq_clear(void) {

}

void sif_platform_irq_mask(int mask) {
	if (mask)
		disable_irq_nosync(sif_platform_get_irq_no());
	else
		enable_irq(sif_platform_get_irq_no());
}

void sif_platform_target_speed(int high_speed) {

}

#ifdef ESP_ACK_INTERRUPT
void sif_platform_ack_interrupt(struct esp_pub *epub) {
	sif_platform_irq_clear();
}
#endif

/* *** *** Platform power *** *** */

/* 
HSPI:
  GPIO12  HMISO
  GPIO13  HMOSI
  GPIO14  HSCLK
  GPIO15  HCS

SPI:
  GPIO6   SCLK
  GPIO7   MISO
  GPIO8   MOSI
  GPIO11  CS

SDIO:
  GPIO6   SDCLK
  GPIO7   SDD0
  GPIO8   SDD1
  GPIO9   SDD2
  GPIO10  SDD3
  GPIO11  SDCMD
*/

static int esp_reset_gpio = 13;
module_param(esp_reset_gpio, int, 0444);
MODULE_PARM_DESC(esp_reset_gpio, "ESP8266/ESP8089 hardware reset GPIO (default 13, -1 disables).");

static void esp_pulse_reset_target(bool pre_delay) {
  struct gpio_desc *desc;
  int gpio = -1;

  sif_platform_cs0_set(0);
  if (esp_reset_gpio < 0) {
    sif_platform_cs0_set(1);
    return;
  }

  desc = esp_request_gpio_desc(esp_reset_gpio, "esp_reset_gpio", &gpio);
  if (IS_ERR(desc)) {
    sif_platform_cs0_set(1);
    return;
  }

  if (pre_delay)
    msleep(20);
  if (hspi_copro && esp_cs0_pin >= 0)
    sif_platform_cs0_set(0);
  gpiod_direction_output_raw(desc, 0);
  msleep(20);
  /* Release RST/EN back to high-Z input so onboard pull-up / CH340 stays uncontested */
  gpiod_direction_input(desc);
  gpio_free(gpio);
  msleep(hspi_copro ? 250 : 100);
  if (hspi_copro && esp_cs0_pin >= 0)
    sif_platform_cs0_set(1);
}

void sif_platform_reset_target(void) {
  esp_pulse_reset_target(false);
}

void sif_platform_target_poweroff(void) {
  struct gpio_desc *desc;
  int gpio = -1;

  if (esp_reset_gpio >= 0) {
    desc = esp_request_gpio_desc(esp_reset_gpio, "esp_reset_gpio", &gpio);
    if (!IS_ERR(desc)) {
      /* Release RST/EN to high-Z input so onboard pull-up stays uncontested */
      gpiod_direction_input(desc);
      gpio_free(gpio);
    }
  }
  sif_platform_cs0_set(0);
}

void sif_platform_target_poweron(void) {
  esp_pulse_reset_target(true);
}

//module_init(esp_spi_init);
late_initcall(esp_spi_init);
module_exit(esp_spi_exit);



int sif_platform_read_irq_pin(void)
{
	int gpio = esp_resolve_gpio(esp_interrupt);
	return gpio_get_value(gpio);
}
