#!/bin/sh
# =============================================================================
# BSP Debug Script — ftrace, kprobes, KASAN, lockdep
# Run inside QEMU as root.
#
# Usage:
#   ./debug.sh ftrace    — function-level tracing for BSP drivers
#   ./debug.sh kprobes   — attach kprobes to probe/remove
#   ./debug.sh kasan     — dump any KASAN reports from dmesg
#   ./debug.sh lockdep   — dump lockdep warnings from dmesg
#   ./debug.sh pm        — show runtime PM state of all BSP devices
#   ./debug.sh iio       — dump all IIO device attributes
#   ./debug.sh mtd       — dump MTD device info
#   ./debug.sh all       — run everything
# =============================================================================

TRACEFS=/sys/kernel/debug/tracing
DMESG_LINES=200

info() { echo "[INFO]  $*"; }
ok()   { echo "[OK]    $*"; }
sep()  { echo "------------------------------------------------------------"; }

# ---------------------------------------------------------------------------
cmd_ftrace() {
    sep
    info "ftrace: function tracing for BSP drivers"
    sep

    # Disable tracing while configuring
    echo 0 > $TRACEFS/tracing_on
    echo > $TRACEFS/trace
    echo nop > $TRACEFS/current_tracer

    # Set function tracer
    echo function > $TRACEFS/current_tracer

    # Filter to BSP driver symbols only
    {
        echo bme280_*
        echo w25q32_*
        echo pl011_*
        echo cdc_acm_*
    } > $TRACEFS/set_ftrace_filter

    echo 1 > $TRACEFS/tracing_on
    info "Tracing ON — triggering driver activity..."

    # Trigger I2C read (IIO sysfs)
    cat /sys/bus/iio/devices/iio:device0/in_temp_raw 2>/dev/null && \
        ok "IIO temp read OK" || info "(IIO device not found — load bme280_driver.ko)"

    # Trigger MTD read
    dd if=/dev/mtd0 of=/dev/null bs=512 count=1 2>/dev/null && \
        ok "MTD read OK" || info "(MTD device not found — load w25q32_driver.ko)"

    echo 0 > $TRACEFS/tracing_on

    sep
    info "ftrace output (last 40 lines):"
    sep
    cat $TRACEFS/trace | grep -v "^#" | tail -40

    # Reset filter
    echo > $TRACEFS/set_ftrace_filter
    echo nop > $TRACEFS/current_tracer
}

# ---------------------------------------------------------------------------
cmd_kprobes() {
    sep
    info "kprobes: attach to driver probe/remove entry points"
    sep

    # Clear existing kprobe events
    echo > $TRACEFS/kprobe_events 2>/dev/null || true
    echo 0 > $TRACEFS/events/kprobes/enable 2>/dev/null || true

    # Register kprobes (requires CONFIG_KPROBES=y and symbols exported)
    for sym in bme280_probe bme280_remove \
               w25q32_probe w25q32_remove \
               pl011_probe pl011_remove; do
        if grep -q "^[0-9a-f]* [tT] ${sym}$" /proc/kallsyms 2>/dev/null; then
            echo "p:${sym}_entry ${sym}" >> $TRACEFS/kprobe_events
            ok "kprobe registered: $sym"
        else
            info "symbol not found (module not loaded?): $sym"
        fi
    done

    echo 1 > $TRACEFS/events/kprobes/enable 2>/dev/null || true
    echo 1 > $TRACEFS/tracing_on

    info "Reloading bme280 driver to trigger probe..."
    modprobe -r bme280_driver 2>/dev/null || true
    modprobe    bme280_driver 2>/dev/null || \
        info "(bme280_driver.ko not in module path — copy to /lib/modules/)"

    echo 0 > $TRACEFS/tracing_on
    echo 0 > $TRACEFS/events/kprobes/enable 2>/dev/null || true

    sep
    info "kprobe hits:"
    sep
    cat $TRACEFS/trace | grep -v "^#" | grep -E "probe|remove" | head -20
}

# ---------------------------------------------------------------------------
cmd_kasan() {
    sep
    info "KASAN: checking dmesg for memory safety violations"
    sep

    if dmesg | grep -q "KASAN"; then
        dmesg | grep -A 20 "KASAN:" | head -60
    else
        ok "No KASAN reports found (no memory safety violations detected)"
    fi

    # Also check for general BUGs
    if dmesg | grep -q "BUG:"; then
        sep
        info "BUG reports:"
        dmesg | grep -A 10 "BUG:" | head -40
    fi
}

# ---------------------------------------------------------------------------
cmd_lockdep() {
    sep
    info "lockdep: checking for lock dependency violations"
    sep

    if dmesg | grep -qE "WARNING:|possible deadlock|lock order"; then
        dmesg | grep -A 30 -E "WARNING: possible|possible deadlock" | head -80
    else
        ok "No lockdep warnings found"
    fi

    # Check if lockdep is enabled
    if [ -f /proc/lockdep_stats ]; then
        sep
        info "lockdep stats (/proc/lockdep_stats):"
        head -10 /proc/lockdep_stats
    fi
}

# ---------------------------------------------------------------------------
cmd_pm() {
    sep
    info "Runtime PM state of BSP devices"
    sep

    for bus in i2c spi platform; do
        for dev in /sys/bus/${bus}/devices/*/; do
            pm_file="${dev}power/runtime_status"
            pm_count="${dev}power/runtime_active_kids"
            if [ -f "$pm_file" ]; then
                status=$(cat "$pm_file")
                printf "  %-45s %s\n" "$(basename $dev)" "$status"
            fi
        done
    done

    sep
    info "System wakeup sources:"
    cat /sys/power/wakeup_count 2>/dev/null || echo "  (not available)"

    info "Suspend stats:"
    cat /sys/power/suspend_stats/success 2>/dev/null | \
        xargs -I{} echo "  Successful suspends: {}" || true
}

# ---------------------------------------------------------------------------
cmd_iio() {
    sep
    info "IIO devices"
    sep

    for dev in /sys/bus/iio/devices/iio:device*/; do
        [ -d "$dev" ] || continue
        echo "Device: $dev"
        for attr in name in_temp_raw in_temp_scale \
                    in_pressure_raw in_pressure_scale \
                    in_humidityrelative_raw in_humidityrelative_scale; do
            f="${dev}${attr}"
            if [ -f "$f" ]; then
                val=$(cat "$f" 2>/dev/null)
                printf "  %-35s = %s\n" "$attr" "$val"
            fi
        done
        echo
    done
}

# ---------------------------------------------------------------------------
cmd_mtd() {
    sep
    info "MTD devices"
    sep

    if [ -f /proc/mtd ]; then
        cat /proc/mtd
    else
        info "/proc/mtd not found — MTD subsystem not enabled?"
    fi

    sep
    info "MTD sysfs:"
    for dev in /sys/class/mtd/mtd*/; do
        [ -d "$dev" ] || continue
        name=$(cat "${dev}name" 2>/dev/null)
        size=$(cat "${dev}size" 2>/dev/null)
        erasesize=$(cat "${dev}erasesize" 2>/dev/null)
        printf "  %-10s name=%-15s size=%s  erasesize=%s\n" \
            "$(basename $dev)" "$name" "$size" "$erasesize"
    done
}

# ---------------------------------------------------------------------------
cmd_all() {
    cmd_ftrace
    cmd_kasan
    cmd_lockdep
    cmd_pm
    cmd_iio
    cmd_mtd
}

# ---------------------------------------------------------------------------
case "${1:-all}" in
    ftrace)  cmd_ftrace  ;;
    kprobes) cmd_kprobes ;;
    kasan)   cmd_kasan   ;;
    lockdep) cmd_lockdep ;;
    pm)      cmd_pm      ;;
    iio)     cmd_iio     ;;
    mtd)     cmd_mtd     ;;
    all)     cmd_all     ;;
    *)
        echo "Usage: $0 {ftrace|kprobes|kasan|lockdep|pm|iio|mtd|all}"
        exit 1
        ;;
esac
