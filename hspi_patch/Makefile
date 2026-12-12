# Self-contained ESP8266 HSPI-slave firmware patch build
# Reads ../eagle_fw1.h, ../eagle_fw2.h, and ../esp_init_data.h directly.

.SUFFIXES:
MAKEFLAGS += --no-builtin-rules

TOOLCHAIN_DIR ?= C:/msys64/opt/xtensa-lx106-elf/bin
CC            := $(TOOLCHAIN_DIR)/xtensa-lx106-elf-gcc
SIZE          := $(TOOLCHAIN_DIR)/xtensa-lx106-elf-size
PYTHON        ?= python3
SHIM_DEBUG    ?= 0
NO_MODEM_SLEEP ?= 1

ifeq ($(NO_MODEM_SLEEP),1)
PATCH_FLAGS += --no-modem-sleep
endif

CFLAGS := -Os -mno-longcalls -mno-serialize-volatile -mtext-section-literals \
          -fno-builtin -fno-common -fno-jump-tables -fno-strict-aliasing -std=gnu99 -Wall -Wextra

ifeq ($(SHIM_DEBUG),1)
CFLAGS += -DSHIM_DEBUG=1
else
CFLAGS += -DSHIM_DEBUG=0
endif

BOOT_DIR  := flash_boot_stub
BUILD_DIR := build

.PHONY: all clean

all: $(BUILD_DIR)/esp12f_hspi_fw.bin

$(BUILD_DIR):
	$(PYTHON) -c "import os; os.makedirs('$(BUILD_DIR)', exist_ok=True)"

$(BUILD_DIR)/hspi_shim.o: hspi_shim.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/hspi_shim.elf: $(BUILD_DIR)/hspi_shim.o hspi_shim.ld rom_syms.ld
	$(CC) -nostdlib -Wl,-T,hspi_shim.ld $< -lgcc -o $@
	$(SIZE) -A $@

$(BUILD_DIR)/eagle_fw2_patched.elf $(BUILD_DIR)/eagle_fw2_patched.bin: $(BUILD_DIR)/hspi_shim.elf ../eagle_fw2.h apply_patch.py | $(BUILD_DIR)
	$(PYTHON) apply_patch.py \
		--stock-elf ../eagle_fw2.h \
		--shim-elf $(BUILD_DIR)/hspi_shim.elf \
		--out-elf $(BUILD_DIR)/eagle_fw2_patched.elf \
		--out-bin $(BUILD_DIR)/eagle_fw2_patched.bin \
		$(PATCH_FLAGS)

$(BUILD_DIR)/boot_stub_code.o: $(BOOT_DIR)/boot_stub.c ../esp_init_data.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/boot_stub_code.elf: $(BUILD_DIR)/boot_stub_code.o $(BOOT_DIR)/boot_stub.ld
	$(CC) -nostdlib -Wl,-T,$(BOOT_DIR)/boot_stub.ld $< -lgcc -o $@
	$(SIZE) -A $@

$(BUILD_DIR)/flash_boot_stub.bin $(BUILD_DIR)/esp12f_hspi_fw.bin: $(BUILD_DIR)/boot_stub_code.elf ../eagle_fw1.h $(BUILD_DIR)/eagle_fw2_patched.bin $(BOOT_DIR)/mk_flash_boot_stub.py | $(BUILD_DIR)
	$(PYTHON) $(BOOT_DIR)/mk_flash_boot_stub.py \
		--fw1-elf ../eagle_fw1.h \
		--stub-elf $(BUILD_DIR)/boot_stub_code.elf \
		--fw2-bin $(BUILD_DIR)/eagle_fw2_patched.bin \
		--out-elf $(BUILD_DIR)/flash_boot_stub.elf \
		--out-bin $(BUILD_DIR)/flash_boot_stub.bin \
		--out-flash $(BUILD_DIR)/esp12f_hspi_fw.bin

clean:
	$(PYTHON) -c "import shutil; shutil.rmtree('$(BUILD_DIR)', ignore_errors=True)"
