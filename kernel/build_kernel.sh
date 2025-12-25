#!/bin/bash
# =============================================================================
# Linux Kernel 6.6 LTS Build Script
# Cross-compile for ARM64 on x86 Linux host
# Target: QEMU ARM64 virt board
# =============================================================================

set -e

CROSS_COMPILE="aarch64-linux-gnu-"
ARCH="arm64"
KERNEL_VERSION="6.6"
KERNEL_DIR="linux-6.6"
KERNEL_URL="https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.6.tar.xz"
BUILD_DIR="$(pwd)/build-arm64"

echo "============================================================"
echo " Linux ${KERNEL_VERSION} LTS — ARM64 Cross Build"
echo "============================================================"

# ---------------------------------------------------------------
# Step 1: Download kernel source
# ---------------------------------------------------------------
step_download() {
    if [ ! -d "$KERNEL_DIR" ]; then
        echo "[1/6] Downloading Linux ${KERNEL_VERSION} LTS..."
        wget -c "$KERNEL_URL" -O "linux-${KERNEL_VERSION}.tar.xz"
        tar xf "linux-${KERNEL_VERSION}.tar.xz"
    else
        echo "[1/6] Kernel source already present"
    fi
}

# ---------------------------------------------------------------
# Step 2: Apply kernel config for BSP project
# ---------------------------------------------------------------
step_configure() {
    echo "[2/6] Configuring kernel..."
    mkdir -p "$BUILD_DIR"
    cd "$KERNEL_DIR"

    # Start with QEMU arm64 defconfig
    make O="$BUILD_DIR" \
         ARCH=${ARCH} \
         CROSS_COMPILE=${CROSS_COMPILE} \
         defconfig

    # Enable BSP-specific options using merge_config / scripts/config
    ./scripts/config --file "$BUILD_DIR/.config" \
        --enable  CONFIG_MODULES \
        --enable  CONFIG_MODULE_UNLOAD \
        \
        `# I2C` \
        --enable  CONFIG_I2C \
        --enable  CONFIG_I2C_CHARDEV \
        --enable  CONFIG_I2C_COMPAT \
        --enable  CONFIG_I2C_VERSATILE \
        \
        `# SPI` \
        --enable  CONFIG_SPI \
        --enable  CONFIG_SPI_PL022 \
        --enable  CONFIG_MTD \
        --enable  CONFIG_MTD_BLOCK \
        --enable  CONFIG_MTD_CFI \
        --enable  CONFIG_MTD_PARTITIONS \
        --enable  CONFIG_MTD_CMDLINE_PARTS \
        \
        `# UART / TTY` \
        --enable  CONFIG_SERIAL_AMBA_PL011 \
        --enable  CONFIG_SERIAL_AMBA_PL011_CONSOLE \
        --enable  CONFIG_SERIAL_CORE \
        --enable  CONFIG_TTY \
        \
        `# USB Gadget` \
        --enable  CONFIG_USB_GADGET \
        --enable  CONFIG_USB_GADGET_DEBUG \
        --enable  CONFIG_USB_CONFIGFS \
        --enable  CONFIG_USB_CONFIGFS_SERIAL \
        --enable  CONFIG_USB_CONFIGFS_ACM \
        --enable  CONFIG_USB_DWC2 \
        --enable  CONFIG_USB_LIBCOMPOSITE \
        --enable  CONFIG_USB_F_ACM \
        --enable  CONFIG_USB_CDC_COMPOSITE \
        \
        `# IIO (for BME280)` \
        --enable  CONFIG_IIO \
        --enable  CONFIG_IIO_BUFFER \
        --enable  CONFIG_IIO_TRIGGERED_BUFFER \
        \
        `# Power management` \
        --enable  CONFIG_PM \
        --enable  CONFIG_PM_RUNTIME \
        --enable  CONFIG_PM_SLEEP \
        --enable  CONFIG_PM_AUTOSLEEP \
        --enable  CONFIG_SUSPEND \
        --enable  CONFIG_HIBERNATION \
        \
        `# Debug / Testing` \
        --enable  CONFIG_KUNIT \
        --enable  CONFIG_KUNIT_DEBUGFS \
        --enable  CONFIG_KASAN \
        --enable  CONFIG_KASAN_GENERIC \
        --enable  CONFIG_PROVE_LOCKING \
        --enable  CONFIG_LOCKDEP \
        --enable  CONFIG_DEBUG_SPINLOCK \
        --enable  CONFIG_DEBUG_MUTEXES \
        --enable  CONFIG_DEBUG_RWSEMS \
        --enable  CONFIG_FTRACE \
        --enable  CONFIG_FUNCTION_TRACER \
        --enable  CONFIG_FUNCTION_GRAPH_TRACER \
        --enable  CONFIG_DYNAMIC_FTRACE \
        --enable  CONFIG_KPROBES \
        --enable  CONFIG_KPROBE_EVENTS \
        --enable  CONFIG_UPROBE_EVENTS \
        --enable  CONFIG_BPF_SYSCALL \
        --enable  CONFIG_DEBUG_FS \
        --enable  CONFIG_DEBUG_KERNEL \
        --enable  CONFIG_DEBUG_INFO \
        \
        `# configfs (for USB gadget and DT overlays)` \
        --enable  CONFIG_CONFIGFS_FS \
        \
        `# VirtIO` \
        --enable  CONFIG_VIRTIO \
        --enable  CONFIG_VIRTIO_PCI \
        --enable  CONFIG_VIRTIO_BLK \
        --enable  CONFIG_VIRTIO_NET \
        --enable  CONFIG_VIRTIO_MMIO \
        \
        `# Filesystems` \
        --enable  CONFIG_EXT4_FS \
        --enable  CONFIG_VFAT_FS \
        --enable  CONFIG_FAT_FS \
        --enable  CONFIG_TMPFS \
        --enable  CONFIG_PROC_FS \
        --enable  CONFIG_SYSFS

    # Resolve dependencies
    make O="$BUILD_DIR" \
         ARCH=${ARCH} \
         CROSS_COMPILE=${CROSS_COMPILE} \
         olddefconfig

    cd ..
    echo "      Config written to ${BUILD_DIR}/.config"
}

# ---------------------------------------------------------------
# Step 3: Build kernel Image, modules, DTBs
# ---------------------------------------------------------------
step_build() {
    echo "[3/6] Building kernel (this may take 10-20 min)..."
    cd "$KERNEL_DIR"

    make O="$BUILD_DIR" \
         ARCH=${ARCH} \
         CROSS_COMPILE=${CROSS_COMPILE} \
         -j$(nproc) \
         Image modules dtbs

    echo "      Kernel: ${BUILD_DIR}/arch/arm64/boot/Image"
    ls -lh "${BUILD_DIR}/arch/arm64/boot/Image"
    cd ..
}

# ---------------------------------------------------------------
# Step 4: Install modules
# ---------------------------------------------------------------
step_modules_install() {
    local ROOTFS_DIR="${1:-rootfs}"
    echo "[4/6] Installing kernel modules to ${ROOTFS_DIR}..."
    cd "$KERNEL_DIR"

    make O="$BUILD_DIR" \
         ARCH=${ARCH} \
         CROSS_COMPILE=${CROSS_COMPILE} \
         INSTALL_MOD_PATH="${ROOTFS_DIR}" \
         modules_install

    cd ..
}

# ---------------------------------------------------------------
# Step 5: Compile Device Tree
# ---------------------------------------------------------------
step_dtb() {
    echo "[5/6] Compiling Device Tree..."
    if command -v dtc &>/dev/null; then
        dtc -I dts -O dtb \
            -o device-tree/virt-bsp.dtb \
            device-tree/virt-bsp.dts
        echo "      DTB: device-tree/virt-bsp.dtb"
        ls -lh device-tree/virt-bsp.dtb
    else
        echo "      WARNING: dtc not found — install device-tree-compiler"
        echo "      Alternatively: make ARCH=arm64 dtbs in kernel tree"
    fi
}

# ---------------------------------------------------------------
# Step 6: Create minimal rootfs image
# ---------------------------------------------------------------
step_rootfs() {
    echo "[6/6] Creating minimal rootfs image..."
    local IMG="rootfs.img"
    local MNT="rootfs_mnt"

    dd if=/dev/zero of="$IMG" bs=1M count=512
    mkfs.ext4 -L rootfs "$IMG"
    mkdir -p "$MNT"
    sudo mount -o loop "$IMG" "$MNT"

    # Install BusyBox ARM64 (assumes busybox-aarch64 in PATH)
    if command -v busybox-aarch64 &>/dev/null; then
        sudo mkdir -p "$MNT"/{bin,sbin,usr/bin,usr/sbin,proc,sys,dev,etc,tmp,root}
        sudo cp "$(which busybox-aarch64)" "$MNT/bin/busybox"
        sudo chroot "$MNT" /bin/busybox --install -s 2>/dev/null || true
    fi

    # Install kernel modules
    step_modules_install "$MNT"

    sudo umount "$MNT"
    rmdir "$MNT"
    echo "      Rootfs: $IMG"
    ls -lh "$IMG"
}

# ---------------------------------------------------------------
# Build driver modules (out-of-tree)
# ---------------------------------------------------------------
step_build_drivers() {
    echo "[+] Building out-of-tree BSP drivers..."
    local KERNEL_BUILD="${KERNEL_DIR}"

    for drv in drivers/i2c drivers/spi drivers/uart drivers/usb tests/kunit; do
        echo "    → Building $drv"
        make -C "${KERNEL_DIR}" \
             O="$BUILD_DIR" \
             ARCH=${ARCH} \
             CROSS_COMPILE=${CROSS_COMPILE} \
             M="$(pwd)/$drv" \
             modules
    done
}

# ---------------------------------------------------------------
# Print QEMU launch command
# ---------------------------------------------------------------
print_qemu_cmd() {
    cat <<'QEMU_CMD'
============================================================
 QEMU Launch Command (Phase 1 + 2 combined)
============================================================

qemu-system-aarch64 \
    -machine virt \
    -cpu cortex-a57 \
    -m 1G \
    -smp 4 \
    -nographic \
    -kernel build-arm64/arch/arm64/boot/Image \
    -dtb device-tree/virt-bsp.dtb \
    -drive file=rootfs.img,format=raw,if=virtio,id=disk0 \
    -netdev user,id=eth0,hostfwd=tcp::2222-:22 \
    -device virtio-net-device,netdev=eth0 \
    -device usb-ehci,id=ehci \
    -append "console=ttyAMA0,115200 root=/dev/vda rw loglevel=8 \
             earlycon=pl011,mmio32,0x9000000 kasan.fault=panic"

# With U-Boot:
qemu-system-aarch64 \
    -machine virt \
    -cpu cortex-a57 \
    -m 1G \
    -smp 4 \
    -nographic \
    -bios bootloader/u-boot/u-boot.bin \
    -drive file=rootfs.img,format=raw,if=virtio,id=disk0 \
    -netdev user,id=eth0 \
    -device virtio-net-device,netdev=eth0

QEMU_CMD
}

# ---------------------------------------------------------------
# Main
# ---------------------------------------------------------------
case "${1:-help}" in
    download)   step_download ;;
    configure)  step_download && step_configure ;;
    build)      step_download && step_configure && step_build ;;
    dtb)        step_dtb ;;
    drivers)    step_build_drivers ;;
    rootfs)     step_rootfs ;;
    qemu)       print_qemu_cmd ;;
    all)
        step_download
        step_configure
        step_build
        step_dtb
        step_rootfs
        print_qemu_cmd
        ;;
    help|*)
        echo "Usage: $0 {download|configure|build|dtb|drivers|rootfs|qemu|all}"
        ;;
esac
