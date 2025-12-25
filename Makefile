# =============================================================================
# BSP Driver Stack — Master Makefile
# Cross-compile for ARM64 on x86 Linux host
#
# Prerequisites:
#   apt install gcc-aarch64-linux-gnu g++-aarch64-linux-gnu
#   apt install qemu-system-arm
#   apt install device-tree-compiler
#   apt install build-essential bc flex bison libssl-dev libelf-dev
#
# Usage:
#   make help         — Show this help
#   make all          — Build everything (kernel + drivers)
#   make drivers      — Build all drivers as kernel modules
#   make kunit        — Build KUnit test module
#   make userspace    — Build userspace test apps
#   make dtb          — Compile device tree
#   make qemu         — Launch QEMU with built kernel
#   make clean        — Clean all build artifacts
# =============================================================================

ARCH            := arm64
CROSS_COMPILE   := aarch64-linux-gnu-
KERNEL_VERSION  := 6.6
KERNEL_DIR      := kernel/linux-$(KERNEL_VERSION)
KERNEL_BUILD    := kernel/build-arm64

# Output directory for final binaries
OUT_DIR         := out

# Individual driver directories
DRV_I2C         := drivers/i2c
DRV_SPI         := drivers/spi
DRV_UART        := drivers/uart
DRV_USB         := drivers/usb
DRV_KUNIT       := tests/kunit
DRV_USER        := userspace-apps

.PHONY: all drivers kunit userspace dtb qemu clean help \
        driver-i2c driver-spi driver-uart driver-usb

# ---------------------------------------------------------------
# Default target
# ---------------------------------------------------------------
all: check-tools drivers kunit userspace dtb
	@echo
	@echo "============================================"
	@echo " BSP Driver Stack — Build Complete"
	@echo "============================================"
	@echo " Kernel modules : $(KERNEL_BUILD)/**/*.ko"
	@echo " Userspace apps : $(OUT_DIR)/"
	@echo " DTB            : device-tree/virt-bsp.dtb"
	@echo " Run QEMU       : make qemu"
	@echo "============================================"

# ---------------------------------------------------------------
# Check required tools
# ---------------------------------------------------------------
check-tools:
	@echo "[check] Verifying cross-compilation toolchain..."
	@which $(CROSS_COMPILE)gcc > /dev/null 2>&1 || \
		(echo "ERROR: $(CROSS_COMPILE)gcc not found"; \
		 echo "Install: apt install gcc-aarch64-linux-gnu"; exit 1)
	@which dtc > /dev/null 2>&1 || \
		echo "WARNING: dtc not found — 'make dtb' will fail"
	@which qemu-system-aarch64 > /dev/null 2>&1 || \
		echo "WARNING: qemu-system-aarch64 not found"

# ---------------------------------------------------------------
# Build all kernel modules (requires kernel source + .config)
# ---------------------------------------------------------------
drivers: driver-i2c driver-spi driver-uart driver-usb

driver-i2c:
	@echo "[build] I2C BME280 driver..."
	$(MAKE) -C $(KERNEL_DIR) \
		O=$(abspath $(KERNEL_BUILD)) \
		ARCH=$(ARCH) \
		CROSS_COMPILE=$(CROSS_COMPILE) \
		M=$(abspath $(DRV_I2C)) \
		modules
	@mkdir -p $(OUT_DIR)
	@cp $(DRV_I2C)/*.ko $(OUT_DIR)/ 2>/dev/null || true

driver-spi:
	@echo "[build] SPI W25Q32 driver..."
	$(MAKE) -C $(KERNEL_DIR) \
		O=$(abspath $(KERNEL_BUILD)) \
		ARCH=$(ARCH) \
		CROSS_COMPILE=$(CROSS_COMPILE) \
		M=$(abspath $(DRV_SPI)) \
		modules
	@mkdir -p $(OUT_DIR)
	@cp $(DRV_SPI)/*.ko $(OUT_DIR)/ 2>/dev/null || true

driver-uart:
	@echo "[build] UART PL011 driver..."
	$(MAKE) -C $(KERNEL_DIR) \
		O=$(abspath $(KERNEL_BUILD)) \
		ARCH=$(ARCH) \
		CROSS_COMPILE=$(CROSS_COMPILE) \
		M=$(abspath $(DRV_UART)) \
		modules
	@mkdir -p $(OUT_DIR)
	@cp $(DRV_UART)/*.ko $(OUT_DIR)/ 2>/dev/null || true

driver-usb:
	@echo "[build] USB CDC-ACM driver..."
	$(MAKE) -C $(KERNEL_DIR) \
		O=$(abspath $(KERNEL_BUILD)) \
		ARCH=$(ARCH) \
		CROSS_COMPILE=$(CROSS_COMPILE) \
		M=$(abspath $(DRV_USB)) \
		modules
	@mkdir -p $(OUT_DIR)
	@cp $(DRV_USB)/*.ko $(OUT_DIR)/ 2>/dev/null || true

# ---------------------------------------------------------------
# KUnit tests
# ---------------------------------------------------------------
kunit:
	@echo "[build] KUnit test module..."
	$(MAKE) -C $(KERNEL_DIR) \
		O=$(abspath $(KERNEL_BUILD)) \
		ARCH=$(ARCH) \
		CROSS_COMPILE=$(CROSS_COMPILE) \
		M=$(abspath $(DRV_KUNIT)) \
		modules
	@mkdir -p $(OUT_DIR)
	@cp $(DRV_KUNIT)/*.ko $(OUT_DIR)/ 2>/dev/null || true

# ---------------------------------------------------------------
# Userspace test apps (cross-compiled static binaries)
# ---------------------------------------------------------------
userspace:
	@echo "[build] Userspace test applications..."
	@mkdir -p $(OUT_DIR)

	$(CROSS_COMPILE)gcc -static -o $(OUT_DIR)/test_bme280 \
		-DTEST_BME280 $(DRV_USER)/test_drivers.c

	$(CROSS_COMPILE)gcc -static -o $(OUT_DIR)/test_w25q32 \
		-DTEST_W25Q32 $(DRV_USER)/test_drivers.c

	$(CROSS_COMPILE)gcc -static -o $(OUT_DIR)/test_uart \
		-DTEST_UART $(DRV_USER)/test_drivers.c

	$(CROSS_COMPILE)gcc -static -o $(OUT_DIR)/test_usb \
		-DTEST_USB $(DRV_USER)/test_drivers.c

	@echo "  Built: $(OUT_DIR)/test_bme280"
	@echo "  Built: $(OUT_DIR)/test_w25q32"
	@echo "  Built: $(OUT_DIR)/test_uart"
	@echo "  Built: $(OUT_DIR)/test_usb"

# ---------------------------------------------------------------
# Device tree compilation
# ---------------------------------------------------------------
dtb:
	@echo "[dtb] Compiling device tree..."
	dtc -I dts -O dtb \
		-o device-tree/virt-bsp.dtb \
		device-tree/virt-bsp.dts
	@echo "  Output: device-tree/virt-bsp.dtb"

# ---------------------------------------------------------------
# Launch QEMU with built kernel
# ---------------------------------------------------------------
qemu:
	@echo "[qemu] Launching QEMU ARM64..."
	qemu-system-aarch64 \
		-machine virt \
		-cpu cortex-a57 \
		-m 1G \
		-smp 4 \
		-nographic \
		-kernel $(KERNEL_BUILD)/arch/arm64/boot/Image \
		-dtb device-tree/virt-bsp.dtb \
		-drive file=rootfs.img,format=raw,if=virtio,id=disk0 \
		-netdev user,id=eth0,hostfwd=tcp::2222-:22 \
		-device virtio-net-device,netdev=eth0 \
		-append "console=ttyAMA0,115200 root=/dev/vda rw loglevel=8 \
			earlycon=pl011,mmio32,0x9000000"

qemu-debug:
	@echo "[qemu] Launching QEMU with GDB stub (port 1234)..."
	qemu-system-aarch64 \
		-machine virt \
		-cpu cortex-a57 \
		-m 1G \
		-smp 4 \
		-nographic \
		-kernel $(KERNEL_BUILD)/arch/arm64/boot/Image \
		-dtb device-tree/virt-bsp.dtb \
		-drive file=rootfs.img,format=raw,if=virtio,id=disk0 \
		-netdev user,id=eth0,hostfwd=tcp::2222-:22 \
		-device virtio-net-device,netdev=eth0 \
		-s -S \
		-append "console=ttyAMA0,115200 root=/dev/vda rw loglevel=8 \
			earlycon=pl011,mmio32,0x9000000 nokaslr"

# Connect GDB: aarch64-linux-gnu-gdb vmlinux -ex 'target remote :1234'

# ---------------------------------------------------------------
# Clean
# ---------------------------------------------------------------
clean:
	@echo "[clean] Removing build artifacts..."
	rm -rf $(OUT_DIR)
	rm -f device-tree/virt-bsp.dtb

	for drv in $(DRV_I2C) $(DRV_SPI) $(DRV_UART) $(DRV_USB) $(DRV_KUNIT); do \
		$(MAKE) -C $(KERNEL_DIR) \
			O=$(abspath $(KERNEL_BUILD)) \
			ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) \
			M=$(abspath $$drv) clean 2>/dev/null || true; \
	done

# ---------------------------------------------------------------
# Sub-directory Kbuild files (for kernel module build system)
# ---------------------------------------------------------------

# Create Kbuild files if they don't exist
$(DRV_I2C)/Kbuild:
	echo "obj-m := bme280_driver.o" > $@

$(DRV_SPI)/Kbuild:
	echo "obj-m := w25q32_driver.o" > $@

$(DRV_UART)/Kbuild:
	echo "obj-m := pl011_driver.o" > $@

$(DRV_USB)/Kbuild:
	echo "obj-m := cdc_acm_gadget.o" > $@

$(DRV_KUNIT)/Kbuild:
	echo "obj-m := bsp_driver_kunit_test.o" > $@

# ---------------------------------------------------------------
# Help
# ---------------------------------------------------------------
help:
	@echo "BSP Driver Stack — Makefile targets:"
	@echo ""
	@echo "  all          Build everything"
	@echo "  drivers      Build all kernel modules"
	@echo "  driver-i2c   Build BME280 I2C driver only"
	@echo "  driver-spi   Build W25Q32 SPI driver only"
	@echo "  driver-uart  Build PL011 UART driver only"
	@echo "  driver-usb   Build CDC-ACM USB driver only"
	@echo "  kunit        Build KUnit test module"
	@echo "  userspace    Build userspace test apps"
	@echo "  dtb          Compile device tree blob"
	@echo "  qemu         Launch QEMU ARM64"
	@echo "  qemu-debug   Launch QEMU with GDB stub"
	@echo "  clean        Remove build artifacts"
	@echo ""
	@echo "Environment variables:"
	@echo "  CROSS_COMPILE=$(CROSS_COMPILE)"
	@echo "  ARCH=$(ARCH)"
	@echo "  KERNEL_DIR=$(KERNEL_DIR)"
