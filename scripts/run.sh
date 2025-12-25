#!/bin/bash
# =============================================================================
# BSP Driver Stack — Master Run Script
# Automates the full build + test workflow
# =============================================================================

set -e
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

RED='\033[0;31m'
GRN='\033[0;32m'
YLW='\033[0;33m'
BLU='\033[0;34m'
NC='\033[0m'

info()  { echo -e "${BLU}[INFO]${NC}  $*"; }
ok()    { echo -e "${GRN}[OK]${NC}    $*"; }
warn()  { echo -e "${YLW}[WARN]${NC}  $*"; }
err()   { echo -e "${RED}[ERROR]${NC} $*"; }

phase() {
    echo
    echo -e "${BLU}============================================================${NC}"
    echo -e "${BLU} $*${NC}"
    echo -e "${BLU}============================================================${NC}"
}

# ---------------------------------------------------------------
# Prerequisite check
# ---------------------------------------------------------------
check_prereqs() {
    phase "Checking Prerequisites"

    local missing=0

    for tool in aarch64-linux-gnu-gcc qemu-system-aarch64 make git wget; do
        if command -v "$tool" &>/dev/null; then
            ok "$tool found: $(which $tool)"
        else
            warn "$tool NOT found"
            missing=$((missing + 1))
        fi
    done

    if command -v dtc &>/dev/null; then
        ok "dtc (device-tree-compiler) found"
    else
        warn "dtc not found — install: apt install device-tree-compiler"
    fi

    if [ $missing -gt 0 ]; then
        echo
        warn "Missing tools. Install with:"
        warn "  apt install gcc-aarch64-linux-gnu qemu-system-arm"
        warn "  apt install build-essential bc flex bison libssl-dev libelf-dev"
        warn "  apt install device-tree-compiler"
    fi
}

# ---------------------------------------------------------------
# Phase 1: U-Boot
# ---------------------------------------------------------------
run_phase1() {
    phase "Phase 1: U-Boot Bootloader"
    info "Building U-Boot for QEMU ARM64..."
    bash bootloader/build_uboot.sh build
    ok "U-Boot built: bootloader/u-boot/u-boot.bin"
}

# ---------------------------------------------------------------
# Phase 2: Device Tree
# ---------------------------------------------------------------
run_phase2() {
    phase "Phase 2: Device Tree"
    info "Compiling device tree..."
    if command -v dtc &>/dev/null; then
        dtc -I dts -O dtb \
            -o device-tree/virt-bsp.dtb \
            device-tree/virt-bsp.dts
        ok "DTB compiled: device-tree/virt-bsp.dtb"
        info "Overlay instructions:"
        echo "  # Inside QEMU, to load overlay:"
        echo "  mkdir /sys/kernel/config/device-tree/overlays/bsp"
        echo "  cat bsp-overlay.dtbo > /sys/kernel/config/device-tree/overlays/bsp/dtbo"
        echo "  # Verify:"
        echo "  ls /sys/firmware/devicetree/base/"
    else
        warn "dtc not found — skipping DTB compilation"
    fi
}

# ---------------------------------------------------------------
# Phase 3-7: Kernel + Drivers
# ---------------------------------------------------------------
run_kernel_build() {
    phase "Kernel Build (Linux 6.6 LTS)"
    info "Downloading and building kernel (this takes a while)..."
    bash kernel/build_kernel.sh all
}

run_driver_build() {
    phase "Driver Modules (Phases 3-6)"

    info "Building I2C BME280 driver..."
    info "Building SPI W25Q32 driver..."
    info "Building UART PL011 driver..."
    info "Building USB CDC-ACM driver..."

    # Build drivers out-of-tree
    bash kernel/build_kernel.sh drivers

    ok "All driver modules built in out/ directory"
}

# ---------------------------------------------------------------
# Phase 8: Testing
# ---------------------------------------------------------------
run_tests_in_qemu() {
    phase "Phase 8: In-QEMU Testing Instructions"

    cat <<'TESTS'
# After booting QEMU, run these commands inside the VM:

# ---- Load drivers ----
insmod bme280_driver.ko
insmod w25q32_driver.ko
insmod pl011_driver.ko
insmod cdc_acm_gadget.ko

# ---- KUnit Tests ----
insmod bsp_driver_kunit_test.ko
cat /sys/kernel/debug/kunit/bme280_i2c_driver/results
cat /sys/kernel/debug/kunit/w25q32_spi_driver/results
cat /sys/kernel/debug/kunit/pl011_uart_driver/results
cat /sys/kernel/debug/kunit/cdc_acm_usb_gadget/results

# ---- I2C Sensor (IIO sysfs) ----
cat /sys/bus/iio/devices/iio:device0/in_temp_raw
cat /sys/bus/iio/devices/iio:device0/in_pressure_raw
cat /sys/bus/iio/devices/iio:device0/in_humidityrelative_raw

# ---- SPI Flash (MTD) ----
cat /proc/mtd
flash_erase /dev/mtd0 0 0
dd if=/dev/urandom of=/dev/mtd0 bs=4096 count=1 2>/dev/null
dd if=/dev/mtd0 bs=4096 count=1 | xxd | head -4

# ---- UART ----
stty -F /dev/ttyPL0 115200 raw
echo "UART test" > /dev/ttyPL0
cat /dev/ttyPL0 &

# ---- USB Gadget (configfs) ----
modprobe usb_f_acm
mkdir /sys/kernel/config/usb_gadget/acm0
cd /sys/kernel/config/usb_gadget/acm0
echo 0x1D6B > idVendor
echo 0x0104 > idProduct
mkdir strings/0x409
echo "QEMU BSP" > strings/0x409/manufacturer
mkdir configs/c.1
mkdir functions/acm.GS0
ln -s functions/acm.GS0 configs/c.1/
ls /sys/class/udc/ | head -1 | xargs -I{} echo {} > UDC
cat /dev/ttyACM0

# ---- Runtime PM ----
cat /sys/bus/i2c/devices/0-0076/power/runtime_status
cat /sys/bus/spi/devices/spi0.0/power/runtime_status

# ---- ftrace ----
echo function > /sys/kernel/debug/tracing/current_tracer
echo 1 > /sys/kernel/debug/tracing/tracing_on
cat /sys/bus/iio/devices/iio:device0/in_temp_raw
echo 0 > /sys/kernel/debug/tracing/tracing_on
cat /sys/kernel/debug/tracing/trace | head -30

# ---- KASAN / lockdep ----
dmesg | grep -i kasan
dmesg | grep -i lockdep
dmesg | grep -i "WARNING:"

# ---- LTP ----
# Copy LTP binary to QEMU and run:
./ltp/runltp -f syscalls -l /tmp/ltp-results.log
./ltp/runltp -f fs -l /tmp/ltp-fs-results.log

TESTS
}

# ---------------------------------------------------------------
# Quick verification (no kernel build needed)
# ---------------------------------------------------------------
run_verify() {
    phase "Verifying Project Structure"

    local EXPECTED_FILES=(
        "drivers/i2c/bme280_driver.c"
        "drivers/spi/w25q32_driver.c"
        "drivers/uart/pl011_driver.c"
        "drivers/usb/cdc_acm_gadget.c"
        "tests/kunit/bsp_driver_kunit_test.c"
        "device-tree/virt-bsp.dts"
        "bootloader/build_uboot.sh"
        "kernel/build_kernel.sh"
        "qemu-devices/bme280_qemu_device.c"
        "qemu-devices/w25q32_qemu_device.c"
        "userspace-apps/test_drivers.c"
        "Makefile"
        "docs/README.md"
    )

    local pass=0 fail=0
    for f in "${EXPECTED_FILES[@]}"; do
        if [ -f "$f" ]; then
            ok "$f"
            pass=$((pass + 1))
        else
            err "$f — MISSING"
            fail=$((fail + 1))
        fi
    done

    echo
    info "Files present : $pass"
    if [ $fail -gt 0 ]; then
        err "Files missing : $fail"
    else
        ok "All expected files present"
    fi

    # Line counts
    echo
    info "Driver source sizes:"
    for f in drivers/i2c/*.c drivers/spi/*.c drivers/uart/*.c drivers/usb/*.c; do
        [ -f "$f" ] && printf "  %-45s %4d lines\n" "$f" "$(wc -l < "$f")"
    done
}

# ---------------------------------------------------------------
# Main menu
# ---------------------------------------------------------------
case "${1:-verify}" in
    prereqs)  check_prereqs ;;
    phase1)   run_phase1 ;;
    phase2)   run_phase2 ;;
    kernel)   run_kernel_build ;;
    drivers)  run_driver_build ;;
    tests)    run_tests_in_qemu ;;
    verify)   run_verify ;;
    all)
        check_prereqs
        run_phase1
        run_phase2
        run_kernel_build
        run_driver_build
        run_tests_in_qemu
        ;;
    *)
        echo "Usage: $0 {prereqs|phase1|phase2|kernel|drivers|tests|verify|all}"
        echo
        echo "  prereqs  — Check required tools"
        echo "  phase1   — Build U-Boot"
        echo "  phase2   — Compile device tree"
        echo "  kernel   — Download + build Linux 6.6"
        echo "  drivers  — Build all driver modules"
        echo "  tests    — Print in-QEMU test commands"
        echo "  verify   — Check project structure (fast, no build)"
        echo "  all      — Run everything in order"
        ;;
esac
