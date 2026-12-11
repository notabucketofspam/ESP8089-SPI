# ESP8089-SPI Linux Driver

Unified Linux `mac80211` SPI Wi-Fi driver (`esp8089-spi.ko`) supporting two runtime modes in a single kernel module:

- **`hspi_copro=1` (HSPI Coprocessor Mode):** Drives an unmodified, flash-booted **ESP-12F / NodeMCU / ESP8266EX** over HSPI (`SPI_MODE_2`, up to `12.5 MHz`) with an out-of-band active-LOW IRQ pin. See [hspi_patch/README.md](hspi_patch/README.md) for building and flashing the ESP8266 coprocessor firmware.
- **`hspi_copro=0` (Legacy SDIO-over-SPI Mode, default):** Drives flashless ESP8089/ESP8266 modules in ROM SDIO/SPI slave boot mode with host-side firmware download.

---

## Building the Kernel Module

```bash
make
sudo make install
```

To enable verbose driver debug logging (`-DESP_DEBUG_LOG`):

```bash
make ESP_DEBUG=1
```

To build the ESP8266 HSPI coprocessor firmware (requires `xtensa-lx106-elf-gcc` and `esptool`):

```bash
make -C hspi_patch
# Optional firmware shim diagnostics:
make -C hspi_patch SHIM_DEBUG=1
```

### DKMS Installation

```bash
sudo make cleandkms
sudo make dkms
```

---

## Module Parameters

All parameters are exposed under `/sys/module/esp8089_spi/parameters/`. Parameters with a `-1` auto-default resolve automatically at module load time based on `hspi_copro`.

| Parameter | Default | Description |
|---|---|---|
| `hspi_copro` | `0` | Transport mode: `0` = legacy SDIO-over-SPI, `1` = flash-booted HSPI coprocessor |
| `esp_cs0_pin` | `16` | SPI chip select GPIO (BCM pin on Raspberry Pi; driven LOW during ESP8266 reset in `hspi_copro=1` mode) |
| `esp_interrupt` | `26` | Active-LOW out-of-band interrupt GPIO from ESP8266 `GPIO4` |
| `esp_reset_gpio` | `13` | Hardware reset GPIO (Pi BCM GPIO 13 / physical pin 33 -> ESP `RST`; released to high-Z input after 20 ms pulse; `-1` disables) |
| `crystal_26m` | `1` | Crystal frequency: `1` = 26 MHz (ESP8266), `0` = 40 MHz (ESP8089) |
| `esp_spi_speed` | `-1` (auto) | SPI clock in Hz (`12500000` when `hspi_copro=1`, `10000000` when `hspi_copro=0`) |
| `no_rxampdu` | `-1` (auto) | Disable RX A-MPDU (`1` when `hspi_copro=1`, `0` when `hspi_copro=0`) |
| `no_txampdu` | `-1` (auto) | Disable TX A-MPDU (`1` when `hspi_copro=1`, `0` when `hspi_copro=0`) |

### Persistent Configuration Example (`/etc/modprobe.d/esp8089.conf`)

```text
options esp8089-spi hspi_copro=1 esp_cs0_pin=16 esp_interrupt=26
```

*(With `hspi_copro=1`, `esp_reset_gpio=13`, `crystal_26m=1`, `esp_spi_speed=12500000`, `no_rxampdu=1`, and `no_txampdu=1` are applied automatically.)*

For NetworkManager, disable Wi-Fi power save for lowest latency:

```ini
# /etc/NetworkManager/conf.d/esp8089-powersave.conf
[connection]
wifi.powersave = 2
```

---

## Raspberry Pi Zero <-> ESP-12F Wiring (`SPI1`, `hspi_copro=1`)

| Signal | Raspberry Pi Zero (BCM / Header Pin) | ESP-12F Pin | Notes |
|---|---|---|---|
| `HSPI_CLK` | `GPIO21` / Pin 40 (`SPI1_SCLK`) | `GPIO14` | SPI clock (`SPI_MODE_2`) |
| `HSPI_MISO` | `GPIO19` / Pin 35 (`SPI1_MISO`) | `GPIO12` | Slave out -> Pi |
| `HSPI_MOSI` | `GPIO20` / Pin 38 (`SPI1_MOSI`) | `GPIO13` | Pi -> Slave in |
| `HSPI_CS0` | `GPIO16` / Pin 36 (`esp_cs0_pin=16`) | `GPIO15` | Active-LOW CS (held LOW during reset) |
| `OOB_IRQ` | `GPIO26` / Pin 37 (`esp_interrupt=26`) | `GPIO4` | Active-LOW host IRQ |
| `RST` | `GPIO13` / Pin 33 (`esp_reset_gpio=13`) | `RST` | Active-LOW reset (high-Z when idle) |
| `GND` | Any GND pin (e.g. Pin 34 / 39) | `GND` | Common ground |
| `3V3` | `3.3V` (or external 3.3V rail) | `VCC` / `EN` | Stable 3.3V supply (>= 500 mA recommended) |
