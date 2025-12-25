#!/bin/bash
# =============================================================================
# U-Boot Build Script for QEMU ARM64 virt board
# Phase 1 — Bootloader
#
# Boot chain:
#   ROM → SPL (Secondary Program Loader) → U-Boot → Linux kernel
#
# ROM stage:
#   - Hard-coded in QEMU; loads first 64 KB from flash to SRAM
#   - Minimal: sets up stack, jumps to SPL
#
# SPL (Secondary Program Loader):
#   - Initializes DRAM controller
#   - Copies full U-Boot to DRAM
#   - Jumps to U-Boot proper
#
# U-Boot proper:
#   - Full environment, commands, networking
#   - Loads kernel + initrd + DTB
#   - Issues booti (ARM64) to jump to Linux
#
# Linux kernel:
#   - Decompresses Image
#   - Parses DTB
#   - Initializes drivers, mounts rootfs
# =============================================================================

set -e

CROSS_COMPILE="aarch64-linux-gnu-"
ARCH="arm64"
UBOOT_VERSION="v2024.01"
UBOOT_DIR="u-boot"
DEFCONFIG="qemu_arm64_defconfig"

# Paths inside QEMU image
KERNEL_ADDR="0x40400000"
DTB_ADDR="0x44000000"
INITRD_ADDR="0x44400000"
INITRD_END="0x45000000"

echo "============================================================"
echo " Phase 1: U-Boot Build for QEMU ARM64"
echo "============================================================"

# ---------------------------------------------------------------
# Step 1: Clone U-Boot source
# ---------------------------------------------------------------
step_clone() {
    if [ ! -d "$UBOOT_DIR" ]; then
        echo "[1/5] Cloning U-Boot ${UBOOT_VERSION}..."
        git clone --depth=1 --branch "${UBOOT_VERSION}" \
            https://source.denx.de/u-boot/u-boot.git "$UBOOT_DIR"
    else
        echo "[1/5] U-Boot source already present"
    fi
}

# ---------------------------------------------------------------
# Step 2: Configure U-Boot
# ---------------------------------------------------------------
step_configure() {
    echo "[2/5] Configuring U-Boot (${DEFCONFIG})..."
    cd "$UBOOT_DIR"
    make ARCH=${ARCH} CROSS_COMPILE=${CROSS_COMPILE} ${DEFCONFIG}
    cd ..
    echo "      Config written to ${UBOOT_DIR}/.config"
}

# ---------------------------------------------------------------
# Step 3: Build U-Boot
# ---------------------------------------------------------------
step_build() {
    echo "[3/5] Building U-Boot..."
    cd "$UBOOT_DIR"
    make ARCH=${ARCH} CROSS_COMPILE=${CROSS_COMPILE} -j$(nproc)
    cd ..
    echo "      Output: ${UBOOT_DIR}/u-boot.bin"
    echo "      Output: ${UBOOT_DIR}/u-boot.elf"
    ls -lh ${UBOOT_DIR}/u-boot.bin
}

# ---------------------------------------------------------------
# Step 4: Boot QEMU with U-Boot
# ---------------------------------------------------------------
step_boot_uboot_only() {
    echo "[4/5] Launching QEMU with U-Boot (no kernel yet)..."
    echo "      Press Ctrl+A X to exit QEMU"
    echo
    qemu-system-aarch64 \
        -machine virt \
        -cpu cortex-a57 \
        -m 1G \
        -nographic \
        -bios ${UBOOT_DIR}/u-boot.bin
}

# ---------------------------------------------------------------
# Step 5: Boot QEMU with U-Boot + Linux kernel
# ---------------------------------------------------------------
step_boot_full() {
    local KERNEL_IMAGE="../kernel/arch/arm64/boot/Image"
    local DTB_FILE="../device-tree/virt-bsp.dtb"
    local ROOTFS_IMG="../rootfs.img"

    echo "[5/5] Launching QEMU with U-Boot + Linux kernel..."

    if [ ! -f "$KERNEL_IMAGE" ]; then
        echo "ERROR: Kernel image not found: $KERNEL_IMAGE"
        echo "       Build the kernel first (Phase 2)."
        exit 1
    fi

    qemu-system-aarch64 \
        -machine virt \
        -cpu cortex-a57 \
        -m 1G \
        -nographic \
        -bios ${UBOOT_DIR}/u-boot.bin \
        -kernel ${KERNEL_IMAGE} \
        -dtb    ${DTB_FILE} \
        -drive  file=${ROOTFS_IMG},format=raw,if=virtio \
        -netdev user,id=eth0 \
        -device virtio-net-device,netdev=eth0 \
        -device usb-ehci,id=ehci \
        -device usb-storage,bus=ehci.0 \
        -append "console=ttyAMA0,115200 root=/dev/vda rw
                 loglevel=8 earlycon=pl011,mmio32,0x9000000"
}

# ---------------------------------------------------------------
# U-Boot environment commands to paste at the U-Boot prompt
# ---------------------------------------------------------------
print_uboot_env() {
    cat <<'UBOOT_ENV'
============================================================
 U-Boot Interactive Commands (paste at U-Boot prompt)
============================================================

# Inspect boot environment
printenv
printenv bootargs
printenv bootcmd

# View memory
md 0x40000000 0x10
mw 0x40000000 0xDEADBEEF

# Load kernel over TFTP (if TFTP server at 10.0.2.2)
setenv serverip 10.0.2.2
setenv ipaddr   10.0.2.15
tftpboot 0x40400000 Image
tftpboot 0x44000000 virt-bsp.dtb

# Set boot arguments
setenv bootargs 'console=ttyAMA0,115200 root=/dev/vda rw loglevel=8'

# Boot kernel using booti (ARM64 Image format)
# booti <kernel_addr> <initrd_addr:size> <fdt_addr>
booti 0x40400000 - 0x44000000

# Save environment to flash
saveenv

# Load from virtio disk (block device 0)
virtio scan
virtio info
ls virtio 0:1
load virtio 0:1 0x40400000 Image
load virtio 0:1 0x44000000 virt-bsp.dtb
booti 0x40400000 - 0x44000000

# Full autoboot script
setenv bootcmd '
    virtio scan;
    load virtio 0:1 0x40400000 Image;
    load virtio 0:1 0x44000000 virt-bsp.dtb;
    setenv bootargs console=ttyAMA0,115200 root=/dev/vda rw;
    booti 0x40400000 - 0x44000000
'
saveenv
boot

UBOOT_ENV
}

# ---------------------------------------------------------------
# Main
# ---------------------------------------------------------------
case "${1:-help}" in
    clone)     step_clone ;;
    configure) step_configure ;;
    build)     step_clone && step_configure && step_build ;;
    boot-only) step_boot_uboot_only ;;
    boot-full) step_boot_full ;;
    env)       print_uboot_env ;;
    all)
        step_clone
        step_configure
        step_build
        print_uboot_env
        ;;
    help|*)
        echo "Usage: $0 {clone|configure|build|boot-only|boot-full|env|all}"
        echo
        echo "  clone      — Clone U-Boot source"
        echo "  configure  — Run qemu_arm64_defconfig"
        echo "  build      — Clone + configure + compile"
        echo "  boot-only  — Launch QEMU with U-Boot (no kernel)"
        echo "  boot-full  — Launch QEMU with U-Boot + kernel"
        echo "  env        — Print U-Boot interactive commands"
        echo "  all        — Build + print env"
        ;;
esac
