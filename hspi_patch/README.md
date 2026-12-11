# ESP8266 HSPI Coprocessor Firmware Patch (`hspi_patch`)

Self-contained binary-patch build pipeline that patches the stock `eagle_fw1.h` and `eagle_fw2.h` images in the parent `ESP8089-SPI` directory into a flashable ESP-12F / ESP8266EX HSPI coprocessor image (`build/esp12f_hspi_fw.bin`).

## Prerequisites

- **Python 3** (`python3`)
- **Xtensa LX106 toolchain** (`xtensa-lx106-elf-gcc`, `xtensa-lx106-elf-size`)
  - Default `TOOLCHAIN_DIR` is `C:/msys64/opt/xtensa-lx106-elf/bin` (override with `make -C hspi_patch TOOLCHAIN_DIR=/path/to/bin` on Linux/macOS).
- **`esptool`** (for `elf2image` during build and flashing the ESP-12F over UART)

## Build

From the root of `ESP8089-SPI`:

```bash
make -C hspi_patch
```

To enable firmware shim debug diagnostics (`-DSHIM_DEBUG=1`):

```bash
make -C hspi_patch SHIM_DEBUG=1
```

Clean all intermediate build artifacts (`hspi_patch/build/`):

```bash
make -C hspi_patch clean
```

All build outputs (`.o`, `.elf`, `eagle_fw2_patched.bin`, `flash_boot_stub.bin`, and `esp12f_hspi_fw.bin`) are written to `hspi_patch/build/`.

## Flashing the ESP-12F

Hold the host's `CS0` / `GPIO15` line LOW during reset (on Raspberry Pi: `pinctrl set 16 op dl`), then flash `build/esp12f_hspi_fw.bin` at offset `0x00000`:

```bash
esptool --chip esp8266 --port COM8 --baud 460800 \
  write-flash --flash-mode dio --flash-size 4MB \
  0x00000 hspi_patch/build/esp12f_hspi_fw.bin
```

*(Replace `COM8` with `/dev/ttyUSB0` on Linux.)*

## ESP-12F HSPI Coprocessor Pinout

| Signal | ESP-12F Pin | Notes |
|---|---|---|
| `HSPI_CLK` | `GPIO14` | SPI clock (`SPI_MODE_2`, up to `12.5 MHz`) |
| `HSPI_MISO` | `GPIO12` | Slave out to host |
| `HSPI_MOSI` | `GPIO13` | Host out to slave |
| `HSPI_CS0` | `GPIO15` | Active-LOW chip select (must be LOW at boot) |
| `OOB_IRQ` | `GPIO4` | Active-LOW host interrupt (e.g. Pi `GPIO26`) |
| `RST` | `RST` | Active-LOW hardware reset (e.g. Pi BCM `GPIO13` / pin 33) |
| `UART0_TX` | `GPIO1` | Optional runtime debug UART (`115200 8N1`) |
