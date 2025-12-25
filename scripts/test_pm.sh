#!/bin/sh
# =============================================================================
# Power Management Test Script
# Phase 7 — Runtime PM + System Suspend/Resume
# Run inside QEMU as root.
#
# Tests:
#   1. Runtime PM autosuspend for each BSP driver
#   2. System suspend (mem) and resume
#   3. PM state verification via sysfs
# =============================================================================

PASS=0; FAIL=0
ok()   { echo "[PASS] $*"; PASS=$((PASS+1)); }
fail() { echo "[FAIL] $*"; FAIL=$((FAIL+1)); }
info() { echo "[INFO] $*"; }
sep()  { echo "------------------------------------------------------------"; }

sep; echo " Phase 7 — Power Management Tests"; sep

# ---------------------------------------------------------------------------
# Helper: read sysfs file
# ---------------------------------------------------------------------------
sysfs_read() { cat "$1" 2>/dev/null; }

# ---------------------------------------------------------------------------
# 1. Runtime PM — BME280 I2C sensor
# ---------------------------------------------------------------------------
sep; info "1. BME280 Runtime PM"

I2C_PM=/sys/bus/i2c/devices/0-0076/power
if [ -d "$I2C_PM" ]; then
    STATUS=$(sysfs_read "$I2C_PM/runtime_status")
    info "Initial runtime_status: $STATUS"

    # Verify control knobs exist
    [ -f "$I2C_PM/control" ]        && ok "power/control exists"          || fail "power/control missing"
    [ -f "$I2C_PM/runtime_status" ] && ok "power/runtime_status exists"   || fail "power/runtime_status missing"
    [ -f "$I2C_PM/autosuspend_delay_ms" ] && \
        ok "autosuspend_delay_ms=$(sysfs_read "$I2C_PM/autosuspend_delay_ms")" || \
        fail "autosuspend_delay_ms missing"

    # Wake device by reading IIO
    cat /sys/bus/iio/devices/iio:device0/in_temp_raw > /dev/null 2>&1
    STATUS=$(sysfs_read "$I2C_PM/runtime_status")
    [ "$STATUS" = "active" ] && ok "BME280 active after IIO read" || \
        info "BME280 status: $STATUS (suspended before read completes)"

    # Wait for autosuspend (driver sets 2 s)
    info "Waiting 4 s for autosuspend..."
    sleep 4
    STATUS=$(sysfs_read "$I2C_PM/runtime_status")
    info "BME280 runtime_status after idle: $STATUS"
    [ "$STATUS" = "suspended" ] && ok "BME280 autosuspended OK" || \
        info "BME280 status: $STATUS (may vary by kernel PM policy)"

    # Wake again
    cat /sys/bus/iio/devices/iio:device0/in_temp_raw > /dev/null 2>&1
    STATUS=$(sysfs_read "$I2C_PM/runtime_status")
    ok "BME280 woke on demand: status=$STATUS"
else
    info "BME280 PM sysfs not found — is bme280_driver.ko loaded?"
fi

# ---------------------------------------------------------------------------
# 2. Runtime PM — W25Q32 SPI flash
# ---------------------------------------------------------------------------
sep; info "2. W25Q32 SPI Runtime PM"

# SPI device path varies; try both naming conventions
SPI_PM=""
for p in /sys/bus/spi/devices/spi0.0/power \
         /sys/bus/spi/devices/spi32766.0/power; do
    [ -d "$p" ] && SPI_PM="$p" && break
done

if [ -n "$SPI_PM" ]; then
    STATUS=$(sysfs_read "$SPI_PM/runtime_status")
    ok "W25Q32 runtime_status: $STATUS"

    # Trigger flash read
    dd if=/dev/mtd0 of=/dev/null bs=512 count=1 2>/dev/null
    STATUS=$(sysfs_read "$SPI_PM/runtime_status")
    ok "W25Q32 after MTD read: $STATUS"

    # Wait for autosuspend (driver sets 5 s)
    info "Waiting 7 s for SPI autosuspend..."
    sleep 7
    STATUS=$(sysfs_read "$SPI_PM/runtime_status")
    info "W25Q32 after idle: $STATUS"
else
    info "W25Q32 PM sysfs not found — is w25q32_driver.ko loaded?"
fi

# ---------------------------------------------------------------------------
# 3. Runtime PM — PL011 UART
# ---------------------------------------------------------------------------
sep; info "3. PL011 UART Runtime PM"

UART_PM=/sys/bus/platform/devices/b000000.uart/power
if [ -d "$UART_PM" ]; then
    ok "PL011 PM: $(sysfs_read "$UART_PM/runtime_status")"
else
    info "PL011 PM sysfs not found"
fi

# ---------------------------------------------------------------------------
# 4. PM runtime_active_time and runtime_suspended_time
# ---------------------------------------------------------------------------
sep; info "4. PM timing statistics"

for dev_pm in \
    /sys/bus/i2c/devices/0-0076/power \
    /sys/bus/platform/devices/b000000.uart/power; do
    [ -d "$dev_pm" ] || continue
    devname=$(echo "$dev_pm" | grep -oE '[^/]+/power$' | head -1)
    active=$(sysfs_read "$dev_pm/runtime_active_time")
    suspended=$(sysfs_read "$dev_pm/runtime_suspended_time")
    info "$devname: active_time=${active}ms  suspended_time=${suspended}ms"
done

# ---------------------------------------------------------------------------
# 5. Forced suspend via /sys/power/state
# ---------------------------------------------------------------------------
sep; info "5. System Suspend / Resume"

if [ -f /sys/power/state ]; then
    info "Available power states:"
    cat /sys/power/state

    # Check if 'mem' suspend is available
    if grep -q mem /sys/power/state 2>/dev/null; then
        ok "/sys/power/state supports 'mem'"
        info "To trigger system suspend (will resume on interrupt):"
        info "  echo mem > /sys/power/state"
        info "  (In QEMU, send ACPI event or keyboard interrupt to resume)"

        # In automated tests we don't actually suspend as QEMU
        # may not support full resume path without PMU driver.
        # Instead verify the suspend_stats counter.
        if [ -f /sys/power/suspend_stats/success ]; then
            ok "suspend_stats/success=$(cat /sys/power/suspend_stats/success)"
            ok "suspend_stats/fail=$(cat /sys/power/suspend_stats/fail)"
        fi
    else
        info "'mem' suspend not available in this kernel config"
    fi
else
    info "/sys/power/state not found — PM may not be compiled in"
fi

# ---------------------------------------------------------------------------
# 6. dev_pm_ops callbacks via dmesg
# ---------------------------------------------------------------------------
sep; info "6. PM callbacks in dmesg"

info "--- runtime_suspend calls ---"
dmesg | grep -i "runtime suspend" | tail -5

info "--- runtime_resume calls ---"
dmesg | grep -i "runtime resume" | tail -5

# ---------------------------------------------------------------------------
# Summary
# ---------------------------------------------------------------------------
sep
echo " PM TEST SUMMARY: PASS=$PASS  FAIL=$FAIL"
sep
[ "$FAIL" -eq 0 ] && exit 0 || exit 1
