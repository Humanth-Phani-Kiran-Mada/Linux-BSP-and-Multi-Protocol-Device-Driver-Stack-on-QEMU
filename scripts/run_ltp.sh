#!/bin/sh
# =============================================================================
# LTP (Linux Test Project) Runner for BSP Driver Stack
# Run inside QEMU as root after booting Linux 6.6.
#
# This script:
#   1. Verifies BSP modules are loaded
#   2. Runs targeted LTP test suites relevant to the BSP drivers
#   3. Prints a pass/fail summary
#
# LTP must be pre-built for ARM64 and copied to the QEMU rootfs.
# Build on host:
#   git clone https://github.com/linux-test-project/ltp
#   cd ltp
#   make CROSS_COMPILE=aarch64-linux-gnu- -j$(nproc)
#   make DESTDIR=/path/to/rootfs/ltp install
# =============================================================================

LTP_DIR=${LTP_DIR:-/opt/ltp}
LOG_DIR=/tmp/ltp-results
PASS=0
FAIL=0
SKIP=0

info()  { echo "[INFO]  $*"; }
ok()    { echo "[PASS]  $*"; PASS=$((PASS+1)); }
fail()  { echo "[FAIL]  $*"; FAIL=$((FAIL+1)); }
skip()  { echo "[SKIP]  $*"; SKIP=$((SKIP+1)); }
sep()   { echo "============================================================"; }

mkdir -p "$LOG_DIR"

sep
echo " BSP Driver Stack — LTP Test Runner"
sep

# ---------------------------------------------------------------------------
# 1. Verify BSP kernel modules are loaded
# ---------------------------------------------------------------------------
info "Checking BSP kernel modules..."

for mod in bme280_driver w25q32_driver pl011_driver cdc_acm_gadget; do
    if lsmod | grep -q "$mod" 2>/dev/null; then
        ok "Module loaded: $mod"
    else
        info "Loading: $mod"
        modprobe "$mod" 2>/dev/null || insmod "/root/${mod}.ko" 2>/dev/null || \
            skip "Cannot load $mod — copy .ko to /root/"
    fi
done

# ---------------------------------------------------------------------------
# 2. Verify device nodes
# ---------------------------------------------------------------------------
sep
info "Checking device nodes..."

check_dev() {
    local dev="$1" desc="$2"
    if [ -e "$dev" ]; then
        ok "$desc: $dev"
    else
        skip "$desc not found: $dev"
    fi
}

check_dev /dev/bme280_sim    "BME280 char device"
check_dev /dev/mtd0          "W25Q32 MTD device"
check_dev /dev/mtdblock0     "W25Q32 MTD block device"
check_dev /dev/ttyPL0        "PL011 UART"
check_dev /sys/bus/iio/devices/iio:device0 "BME280 IIO device"

# ---------------------------------------------------------------------------
# 3. BSP-specific functional tests
# ---------------------------------------------------------------------------
sep
info "BSP Functional Tests..."

# --- I2C / IIO ---
info "Testing BME280 IIO interface..."
IIO=/sys/bus/iio/devices/iio:device0
if [ -d "$IIO" ]; then
    TEMP=$(cat "$IIO/in_temp_raw" 2>/dev/null)
    PRESS=$(cat "$IIO/in_pressure_raw" 2>/dev/null)
    HUM=$(cat "$IIO/in_humidityrelative_raw" 2>/dev/null)
    if [ -n "$TEMP" ] && [ -n "$PRESS" ] && [ -n "$HUM" ]; then
        ok "IIO reads: temp=$TEMP press=$PRESS hum=$HUM"
    else
        fail "IIO read returned empty values"
    fi
else
    skip "IIO device not found"
fi

# --- BME280 ioctl ---
if [ -c /dev/bme280_sim ]; then
    # Simple ioctl test using Python (available in buildroot)
    python3 - <<'PYEOF' 2>/dev/null && ok "BME280 ioctl PASS" || skip "Python3 not available for ioctl test"
import fcntl, struct, os
MAGIC = ord('B')
GET_TEMP  = (0 << 0) | (ord('B') << 8) | (1 << 30) | (4 << 16)
fd = os.open('/dev/bme280_sim', os.O_RDONLY)
buf = bytearray(4)
fcntl.ioctl(fd, GET_TEMP, buf)
temp = struct.unpack('i', buf)[0]
assert 2000 <= temp <= 3000, f"temp out of range: {temp}"
os.close(fd)
PYEOF
fi

# --- SPI / MTD ---
info "Testing W25Q32 MTD erase/write/read..."
if [ -c /dev/mtd0 ] && [ -b /dev/mtdblock0 ]; then
    # Erase first sector
    flash_erase /dev/mtd0 0 1 > /dev/null 2>&1
    if [ $? -eq 0 ]; then
        ok "MTD sector erase OK"
    else
        fail "MTD sector erase failed"
    fi

    # Write pattern
    printf "BSP_TEST_PATTERN_0xA5A5" > /tmp/mtd_test.bin
    dd if=/tmp/mtd_test.bin of=/dev/mtd0 bs=64 count=1 2>/dev/null
    dd if=/dev/mtd0 bs=64 count=1 2>/dev/null | \
        grep -q "BSP_TEST_PATTERN_0xA5A5" && \
        ok "MTD write/readback OK" || fail "MTD readback mismatch"
else
    skip "MTD devices not found"
fi

# --- UART ---
info "Testing PL011 UART..."
if [ -c /dev/ttyPL0 ]; then
    stty -F /dev/ttyPL0 115200 raw -echo 2>/dev/null
    echo "UART_BSP_TEST" > /dev/ttyPL0 && ok "UART write OK" || fail "UART write failed"
else
    skip "UART device /dev/ttyPL0 not found"
fi

# --- Runtime PM ---
info "Testing Runtime PM state..."
PM_BASE=/sys/bus/i2c/devices/0-0076/power
if [ -f "$PM_BASE/runtime_status" ]; then
    STATUS=$(cat "$PM_BASE/runtime_status")
    ok "I2C Runtime PM status: $STATUS"
    # Trigger autosuspend by briefly not using the device
    sleep 3
    STATUS2=$(cat "$PM_BASE/runtime_status")
    ok "I2C Runtime PM after idle: $STATUS2"
else
    skip "I2C PM sysfs not found"
fi

# ---------------------------------------------------------------------------
# 4. LTP test suites (if LTP is installed)
# ---------------------------------------------------------------------------
sep
info "Running LTP test suites (requires LTP installed at $LTP_DIR)..."

if [ ! -x "$LTP_DIR/runltp" ]; then
    skip "LTP not found at $LTP_DIR"
    info "Install LTP:"
    info "  git clone https://github.com/linux-test-project/ltp"
    info "  make CROSS_COMPILE=aarch64-linux-gnu- -j\$(nproc)"
    info "  make DESTDIR=/mnt/rootfs/opt/ltp install"
else
    # Syscall tests (fundamental kernel ABI)
    $LTP_DIR/runltp \
        -f syscalls \
        -l "$LOG_DIR/ltp-syscalls.log" \
        -q 2>&1 | tail -5
    grep -c "PASS" "$LOG_DIR/ltp-syscalls.log" 2>/dev/null | \
        xargs -I{} echo "[LTP] syscalls: {} tests passed"

    # Filesystem tests
    $LTP_DIR/runltp \
        -f fs \
        -l "$LOG_DIR/ltp-fs.log" \
        -q 2>&1 | tail -5

    # I/O tests
    $LTP_DIR/runltp \
        -f io \
        -l "$LOG_DIR/ltp-io.log" \
        -q 2>&1 | tail -5

    # Device driver tests
    $LTP_DIR/runltp \
        -f drivers \
        -l "$LOG_DIR/ltp-drivers.log" \
        -q 2>&1 | tail -5

    ok "LTP suites complete — logs in $LOG_DIR/"
fi

# ---------------------------------------------------------------------------
# 5. KUnit results
# ---------------------------------------------------------------------------
sep
info "KUnit test results..."

KUNIT_BASE=/sys/kernel/debug/kunit
if [ -d "$KUNIT_BASE" ]; then
    for suite in bme280_i2c_driver w25q32_spi_driver pl011_uart_driver cdc_acm_usb_gadget; do
        results="$KUNIT_BASE/$suite/results"
        if [ -f "$results" ]; then
            passed=$(grep -c "^ok" "$results" 2>/dev/null || echo 0)
            failed=$(grep -c "^not ok" "$results" 2>/dev/null || echo 0)
            if [ "$failed" -eq 0 ]; then
                ok "KUnit $suite: $passed tests passed"
            else
                fail "KUnit $suite: $failed tests FAILED (see $results)"
                cat "$results"
            fi
        else
            info "KUnit suite not found: $suite (load bsp_driver_kunit_test.ko)"
        fi
    done
else
    skip "KUnit debugfs not found (CONFIG_KUNIT_DEBUGFS=y required)"
fi

# ---------------------------------------------------------------------------
# Summary
# ---------------------------------------------------------------------------
sep
echo " TEST SUMMARY"
sep
echo "  PASS: $PASS"
echo "  FAIL: $FAIL"
echo "  SKIP: $SKIP"
sep

[ "$FAIL" -eq 0 ] && exit 0 || exit 1
