# Linux BSP Driver Stack — QEMU ARM64

A complete end-to-end embedded BSP (Board Support Package) and multi-protocol device driver stack targeting **QEMU ARM64 virt board**, simulating the real embedded development workflow used at Qualcomm, NVIDIA, AMD, and Broadcom.

---

## Architecture Overview

```
┌─────────────────────────────────────────────────────────────────┐
│                        QEMU ARM64 virt                          │
│                                                                 │
│  ┌──────────┐  ┌──────────┐  ┌──────────┐  ┌──────────────┐  │
│  │  BME280  │  │  W25Q32  │  │  PL011   │  │  DWC2 USB    │  │
│  │  (I2C)   │  │  (SPI)   │  │  (UART)  │  │  (Gadget)    │  │
│  └────┬─────┘  └────┬─────┘  └────┬─────┘  └──────┬───────┘  │
│       │             │             │               │            │
│  ┌────▼─────────────▼─────────────▼───────────────▼─────────┐ │
│  │              Linux 6.6 LTS — Kernel Drivers               │ │
│  │  bme280_driver.ko  w25q32_driver.ko  pl011_driver.ko      │ │
│  │  cdc_acm_gadget.ko                                        │ │
│  │  ┌──────────┐ ┌──────────┐ ┌──────────┐ ┌────────────┐  │ │
│  │  │IIO sysfs │ │MTD sysfs │ │tty_driver│ │ ttyACM0    │  │ │
│  │  │/dev/bme  │ │/dev/mtd0 │ │/dev/ttyPL│ │ configfs   │  │ │
│  │  │280_sim   │ │/dev/mtdB0│ │0         │ │            │  │ │
│  │  └──────────┘ └──────────┘ └──────────┘ └────────────┘  │ │
│  └───────────────────────────────────────────────────────────┘ │
│                                                                 │
│  ┌─────────────────────────────────────────────────────────┐   │
│  │         Boot Chain: ROM → SPL → U-Boot → Linux          │   │
│  │         Device Tree: virt-bsp.dts → virt-bsp.dtb        │   │
│  │         Power Mgmt: Runtime PM + Suspend/Resume          │   │
│  │         Testing: KUnit + ftrace + KASAN + lockdep        │   │
│  └─────────────────────────────────────────────────────────┘   │
└─────────────────────────────────────────────────────────────────┘
```

---

## Project Structure

```
linux-bsp-driver-stack/
│
├── bootloader/
│   └── build_uboot.sh          # U-Boot build + QEMU launch script
│
├── kernel/
│   └── build_kernel.sh         # Linux 6.6 download + build script
│
├── device-tree/
│   └── virt-bsp.dts            # Custom DTS: I2C + SPI + UART + USB nodes
│
├── drivers/
│   ├── i2c/
│   │   ├── bme280_driver.c     # BME280 I2C sensor (IIO + cdev + PM)
│   │   └── Kbuild
│   ├── spi/
│   │   ├── w25q32_driver.c     # W25Q32 SPI NOR flash (MTD + PM)
│   │   └── Kbuild
│   ├── uart/
│   │   ├── pl011_driver.c      # ARM PL011 UART (uart_ops + DMA + PM)
│   │   └── Kbuild
│   └── usb/
│       ├── cdc_acm_gadget.c    # USB CDC-ACM gadget (composite framework)
│       └── Kbuild
│
├── qemu-devices/
│   ├── bme280_qemu_device.c    # QEMU I2C device model (hw/i2c/)
│   └── w25q32_qemu_device.c    # QEMU SPI device model (hw/block/)
│
├── tests/
│   └── kunit/
│       └── bsp_driver_kunit_test.c  # KUnit tests for all drivers
│
├── userspace-apps/
│   └── test_drivers.c          # Userspace test apps (I2C/SPI/UART/USB)
│
├── scripts/
│   └── run.sh                  # Master orchestration script
│
├── Makefile                    # Top-level cross-compile Makefile
└── docs/
    └── README.md               # This file
```

---

## Prerequisites

Install on x86 Ubuntu/Debian host:

```bash
# Cross-compiler toolchain
sudo apt install gcc-aarch64-linux-gnu g++-aarch64-linux-gnu

# QEMU
sudo apt install qemu-system-arm

# Kernel build dependencies
sudo apt install build-essential bc flex bison libssl-dev libelf-dev

# Device tree compiler
sudo apt install device-tree-compiler

# MTD utilities (for SPI flash testing)
sudo apt install mtd-utils

# U-Boot dependencies
sudo apt install python3-dev python3-setuptools swig
```

---

## Phase 1 — Bootloader (U-Boot)

### Boot Chain

```
QEMU resets CPU
    │
    ▼
ROM stage (hard-coded in QEMU)
  - Loads 64 KB from flash to SRAM
  - Sets up minimal stack
    │
    ▼
SPL (Secondary Program Loader)
  - Initializes DRAM controller
  - Relocates U-Boot proper to DRAM
  - Parses FIT image or raw binary
    │
    ▼
U-Boot proper
  - Initializes all peripherals
  - Provides command console
  - Loads kernel Image to 0x40400000
  - Loads DTB to 0x44000000
  - Sets bootargs environment variable
    │
    ▼
booti 0x40400000 - 0x44000000
  - Transfers control to Linux kernel entry
  - Passes DTB pointer in x0
    │
    ▼
Linux kernel
  - Decompresses Image
  - Reads DTB to discover hardware
  - Initializes drivers
  - Mounts rootfs, runs init
```

### Build U-Boot

```bash
cd bootloader
./build_uboot.sh all          # clone + configure + build
./build_uboot.sh boot-only    # launch QEMU with U-Boot only
./build_uboot.sh boot-full    # launch QEMU with U-Boot + kernel
./build_uboot.sh env          # print interactive U-Boot commands
```

### U-Boot Commands

```
# At U-Boot prompt:
printenv                         # Show all environment variables
mw 0x40000000 0xDEADBEEF        # Write test word to RAM
md 0x40000000 0x10              # Read 16 words from RAM

# Load kernel from virtio disk
virtio scan
load virtio 0:1 0x40400000 Image
load virtio 0:1 0x44000000 virt-bsp.dtb

# Set boot args and boot
setenv bootargs 'console=ttyAMA0,115200 root=/dev/vda rw'
booti 0x40400000 - 0x44000000
```

---

## Phase 2 — Device Tree

### Node Structure

```dts
/ {
    i2c0: i2c@9000000 {          # I2C controller
        compatible = "arm,versatile-i2c";
        reg = <0x0 0x09000000 0x0 0x1000>;
        clock-frequency = <400000>;    # 400 kHz Fast-mode

        bme280: bme280@76 {           # Sensor at address 0x76
            compatible = "bosch,bme280-sim";
            reg = <0x76>;
        };
    };

    spi0: spi@a000000 {          # SPI controller
        w25q32: flash@0 {             # NOR flash at CS0
            compatible = "winbond,w25q32-sim";
            reg = <0>;
            spi-max-frequency = <50000000>;
        };
    };

    uart1: uart@b000000 {        # Custom UART
        compatible = "arm,pl011-sim";
    };

    usb0: usb@c000000 {          # USB device controller
        compatible = "snps,dwc2";
        dr_mode = "peripheral";
    };
};
```

### Driver Binding

Each device node contains a `compatible` string. The kernel matches it to the driver's `of_device_id` table:

```c
static const struct of_device_id bme280_of_match[] = {
    { .compatible = "bosch,bme280-sim" },  // matches DTS compatible
    { }
};
MODULE_DEVICE_TABLE(of, bme280_of_match);
```

### Load Overlay via configfs

```bash
mkdir /sys/kernel/config/device-tree/overlays/bsp
cat bsp-overlay.dtbo > /sys/kernel/config/device-tree/overlays/bsp/dtbo
ls /sys/firmware/devicetree/base/i2c@9000000/
```

---

## Phase 3 — I2C Driver (BME280)

### Architecture

```
Linux Kernel
    │
    ├── i2c_driver.probe() called on device-tree match
    │   └── bme280_probe()
    │       ├── i2c_smbus_read_byte_data(0xD0) → verify chip ID
    │       ├── devm_iio_device_alloc() → allocate IIO device
    │       ├── iio_device_register() → register /sys/bus/iio/devices/iio:device0
    │       ├── cdev_add() → register /dev/bme280_sim
    │       ├── pm_runtime_enable() → enable runtime PM
    │       └── bme280_write_reg(CTRL_MEAS, 0x27) → start measurements
    │
    ├── IIO read path:
    │   └── bme280_read_raw(IIO_TEMP)
    │       ├── mutex_lock()
    │       ├── compensate_temp(raw_adc)  → BME280 compensation formula
    │       └── return temperature in 0.01 °C
    │
    └── ioctl path:
        └── bme280_cdev_ioctl(BME280_IOCTL_GET_TEMP)
            ├── compensate_temp()
            └── copy_to_user()
```

### Key Kernel APIs Used

| API | Purpose |
|-----|---------|
| `i2c_smbus_read_byte_data()` | Read single register via SMBus |
| `i2c_smbus_write_byte_data()` | Write single register via SMBus |
| `i2c_transfer()` | Low-level I2C transaction |
| `devm_iio_device_alloc()` | Allocate IIO device with auto-cleanup |
| `iio_device_register()` | Register IIO device |
| `pm_runtime_get_sync()` | Increment PM usage count |
| `pm_runtime_put_autosuspend()` | Decrement + schedule autosuspend |

### Test

```bash
# IIO sysfs
cat /sys/bus/iio/devices/iio:device0/in_temp_raw    # → 2500 (= 25.00°C)
cat /sys/bus/iio/devices/iio:device0/in_pressure_raw
cat /sys/bus/iio/devices/iio:device0/in_humidityrelative_raw

# ioctl
./test_bme280

# Runtime PM
cat /sys/bus/i2c/devices/0-0076/power/runtime_status  # → active / suspended
```

---

## Phase 4 — SPI Driver (W25Q32 Flash)

### SPI Command Sequence

```
WRITE ENABLE:
  CS↓ [06] CS↑

SECTOR ERASE (4KB at 0x001000):
  CS↓ [20] [00] [10] [00] CS↑

PAGE PROGRAM (256 bytes to 0x002000):
  CS↓ [06] CS↑                    # Write Enable
  CS↓ [02] [00] [20] [00]         # Command + 24-bit address
      [data byte 0] ... [data byte 255]
  CS↑

READ DATA (from 0x002000):
  CS↓ [03] [00] [20] [00]         # Command + address
      [rx byte 0] ... [rx byte N]
  CS↑

JEDEC ID:
  CS↓ [9F] [rx:EF] [rx:40] [rx:16] CS↑
```

### MTD Partitions

| Partition | Offset | Size |
|-----------|--------|------|
| bootloader | 0x000000 | 256 KB |
| kernel | 0x040000 | 2 MB |
| rootfs | 0x240000 | remainder |

### Test

```bash
# MTD info
cat /proc/mtd

# Erase + write + read cycle
flash_erase /dev/mtd0 0 0
echo "test data" > /tmp/data.bin
dd if=/tmp/data.bin of=/dev/mtd0 bs=512 count=1

# Block device (FAT filesystem)
mkdosfs /dev/mtdblock0
mount /dev/mtdblock0 /mnt/flash
ls /mnt/flash
```

---

## Phase 5 — UART Driver (PL011)

### Register Map

| Register | Offset | Description |
|----------|--------|-------------|
| UARTDR | 0x000 | Data Register |
| UARTFR | 0x018 | Flag Register (TX full, RX empty) |
| UARTIBRD | 0x024 | Integer Baud Rate Divisor |
| UARTFBRD | 0x028 | Fractional Baud Rate Divisor |
| UARTLCR_H | 0x02C | Line Control (data bits, parity, stop) |
| UARTCR | 0x030 | Control (UARTEN, TXE, RXE, RTSEN, CTSEN) |
| UARTIMSC | 0x038 | Interrupt Mask |
| UARTICR | 0x044 | Interrupt Clear |

### Baud Rate Calculation

```
Baud divisor = UARTCLK × 4 / Baud
IBRD = divisor >> 6
FBRD = divisor & 0x3F

Example (UARTCLK=24 MHz, Baud=115200):
  divisor = 24000000 × 4 / 115200 = 833
  IBRD = 833 >> 6 = 13
  FBRD = 833 & 0x3F = 1
```

### Test

```bash
# Configure and test
stty -F /dev/ttyPL0 115200 raw cs8 -parenb -cstopb crtscts
echo "Hello PL011" > /dev/ttyPL0
cat /dev/ttyPL0
```

---

## Phase 6 — USB CDC-ACM Gadget

### USB Enumeration Sequence

```
Host sends GET_DESCRIPTOR (Device)
    └→ Device Descriptor: VID=1D6B, PID=0104, class=CDC

Host sends GET_DESCRIPTOR (Configuration)
    └→ Config + Interface (Control) + CDC Descriptors
       + Interface (Data) + Endpoints (Bulk IN/OUT)

Host sends SET_CONFIGURATION(1)
    └→ cdc_acm_set_alt() → enable endpoints

Host sends SET_LINE_CODING (baud/parity/stop)
    └→ Driver stores line coding parameters

Data transfer:
    Host → Bulk OUT → Linux driver → /dev/ttyACM0 → userspace
    Userspace → /dev/ttyACM0 → Linux driver → Bulk IN → Host
```

### configfs Setup

```bash
modprobe usb_f_acm libcomposite dwc2
GADGET=/sys/kernel/config/usb_gadget/acm0
mkdir -p $GADGET
echo 0x1D6B > $GADGET/idVendor
echo 0x0104 > $GADGET/idProduct
mkdir -p $GADGET/strings/0x409
echo "QEMU BSP" > $GADGET/strings/0x409/manufacturer
mkdir -p $GADGET/configs/c.1
mkdir -p $GADGET/functions/acm.GS0
ln -s $GADGET/functions/acm.GS0 $GADGET/configs/c.1/
ls /sys/class/udc/ | head -1 | xargs -I{} echo {} > $GADGET/UDC
```

---

## Phase 7 — Power Management

### Runtime PM Flow

```
Driver probe
    │
    ├── pm_runtime_set_autosuspend_delay(dev, 2000)  # 2s
    ├── pm_runtime_use_autosuspend(dev)
    ├── pm_runtime_set_active(dev)
    └── pm_runtime_enable(dev)

When userspace opens /dev/bme280_sim:
    └── pm_runtime_get_sync(dev)    # wake up device

When userspace closes /dev/bme280_sim:
    ├── pm_runtime_mark_last_busy(dev)
    └── pm_runtime_put_autosuspend(dev)   # schedule suspend after 2s

After 2 seconds of inactivity:
    └── bme280_runtime_suspend()
        └── write CTRL_MEAS=0x00 to put sensor in sleep mode
```

### System Suspend/Resume

```bash
# Trigger system suspend
echo mem > /sys/power/state

# Resume happens automatically or via wake event
# Check driver state after resume:
cat /sys/bus/i2c/devices/0-0076/power/runtime_status
```

---

## Phase 8 — Testing and Debugging

### KUnit Tests

```bash
# Load KUnit test module
insmod bsp_driver_kunit_test.ko

# View results
cat /sys/kernel/debug/kunit/bme280_i2c_driver/results
cat /sys/kernel/debug/kunit/w25q32_spi_driver/results
cat /sys/kernel/debug/kunit/pl011_uart_driver/results
cat /sys/kernel/debug/kunit/cdc_acm_usb_gadget/results
```

### ftrace

```bash
cd /sys/kernel/debug/tracing
echo function > current_tracer
echo "bme280*" > set_ftrace_filter
echo 1 > tracing_on
# ... trigger some driver activity ...
echo 0 > tracing_on
cat trace | head -50
```

### KASAN (Memory Error Detection)

```bash
# KASAN is compiled in; errors appear in dmesg automatically
dmesg | grep -i kasan
# Errors like: KASAN: use-after-free in bme280_probe+0x...
```

### lockdep (Lock Dependency Checking)

```bash
dmesg | grep -E "WARNING:|deadlock|lock"
# lockdep reports circular lock dependencies automatically
```

### LTP (Linux Test Project)

```bash
# Download and build LTP for ARM64
git clone https://github.com/linux-test-project/ltp
cd ltp
make CROSS_COMPILE=aarch64-linux-gnu- -j$(nproc)
make DESTDIR=/tmp/ltp-install install

# Copy to QEMU rootfs and run
./runltp -f syscalls     # System call tests
./runltp -f fs           # Filesystem tests
./runltp -f io           # I/O tests
```

---

## Quick Start

```bash
# 1. Check prerequisites
./scripts/run.sh prereqs

# 2. Compile device tree
./scripts/run.sh phase2

# 3. Build kernel (first time: ~20 minutes)
./scripts/run.sh kernel

# 4. Build driver modules
./scripts/run.sh drivers

# 5. Launch QEMU
make qemu

# 6. Inside QEMU — load drivers and run tests
insmod bme280_driver.ko
insmod bme280_kunit_test.ko
cat /sys/kernel/debug/kunit/bme280_i2c_driver/results
```

---

## QEMU Device Models

Two QEMU device models simulate the physical hardware:

### `qemu-devices/bme280_qemu_device.c`
- Implements `I2CSlave` QEMU object
- Responds to I2C read/write with simulated BME280 register values
- Returns chip ID 0x60, calibration data, and fixed sensor ADC values
- Add to QEMU: `hw/i2c/meson.build` + `i2c_slave_create_simple(bus, "bme280-sim", 0x76)`

### `qemu-devices/w25q32_qemu_device.c`
- Implements `SSIPeripheral` QEMU object
- Full SPI NOR flash state machine: JEDEC ID, READ, PROGRAM, ERASE
- 4 MB heap-allocated flash storage
- NOR AND-write semantics correctly implemented
- Add to QEMU: `hw/block/meson.build`

---

## Cross-Compilation Reference

```bash
# ARM64 compiler prefix
CROSS_COMPILE=aarch64-linux-gnu-

# Build kernel
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j$(nproc) Image

# Build out-of-tree module
make -C /path/to/kernel \
     ARCH=arm64 \
     CROSS_COMPILE=aarch64-linux-gnu- \
     M=/path/to/driver \
     modules

# Cross-compile userspace
aarch64-linux-gnu-gcc -static -o test_app test_app.c

# Inspect ARM64 binary
aarch64-linux-gnu-readelf -h drivers/i2c/bme280_driver.ko
file out/test_bme280    # → ELF 64-bit LSB executable, ARM aarch64
```

---

## Kernel Config Options Required

| Option | Purpose |
|--------|---------|
| `CONFIG_I2C` | I2C bus framework |
| `CONFIG_SPI` | SPI bus framework |
| `CONFIG_MTD` | Memory Technology Devices |
| `CONFIG_IIO` | Industrial I/O subsystem |
| `CONFIG_USB_GADGET` | USB gadget framework |
| `CONFIG_USB_CONFIGFS` | configfs-based gadget configuration |
| `CONFIG_SERIAL_AMBA_PL011` | ARM PL011 UART |
| `CONFIG_KUNIT` | KUnit testing framework |
| `CONFIG_KASAN` | Kernel Address Sanitizer |
| `CONFIG_PROVE_LOCKING` | lockdep lock dependency checker |
| `CONFIG_FTRACE` | Function tracer |
| `CONFIG_PM_RUNTIME` | Runtime power management |
| `CONFIG_CONFIGFS_FS` | configfs filesystem |

---

## License

All driver code: GPL-2.0
QEMU device models: GPL-2.0
