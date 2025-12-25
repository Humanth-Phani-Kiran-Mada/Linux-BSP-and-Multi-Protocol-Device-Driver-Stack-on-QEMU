#!/bin/bash
# =============================================================================
# bootloader/build-uboot.sh
# Phase 1: Build U-Boot for QEMU ARM64 virt board
# =============================================================================
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(dirname "$SCRIPT_DIR")"
BUILD_DIR="$SCRIPT_DIR/build"
UBOOT_VERSION="v2024.01"
UBOOT_SRC="$BUILD_DIR/u-boot"

CROSS_COMPILE="aarch64-linux-gnu-"
ARCH="arm64"

echo "============================================================"
echo " Phase 1: Building U-Boot for QEMU ARM64 virt"
echo "============================================================"

# ------------------------------------------------------------------
# Step 1: Clone U-Boot
# ------------------------------------------------------------------
mkdir -p "$BUILD_DIR"
if [ ! -d "$UBOOT_SRC" ]; then
    echo "[*] Cloning U-Boot $UBOOT_VERSION ..."
    git clone --depth=1 --branch "$UBOOT_VERSION" \
        https://github.com/u-boot/u-boot.git "$UBOOT_SRC"
else
    echo "[*] U-Boot source already present, skipping clone."
fi

cd "$UBOOT_SRC"

# ------------------------------------------------------------------
# Step 2: Configure
# ------------------------------------------------------------------
echo "[*] Configuring qemu_arm64_defconfig ..."
make ARCH="$ARCH" CROSS_COMPILE="$CROSS_COMPILE" \
    O="$BUILD_DIR/uboot-out" \
    qemu_arm64_defconfig

# ------------------------------------------------------------------
# Step 3: (Optional) Custom config tweaks
# ------------------------------------------------------------------
# Enable boot script support and FDT overlay support
cat >> "$BUILD_DIR/uboot-out/.config" << 'EOF'
CONFIG_OF_LIBFDT_OVERLAY=y
CONFIG_BOOTDELAY=2
CONFIG_USE_BOOTARGS=y
CONFIG_BOOTARGS="console=ttyAMA0 root=/dev/vda rw loglevel=8 earlycon"
EOF

# Re-run olddefconfig to resolve dependencies
make -C "$BUILD_DIR/uboot-out" \
    ARCH="$ARCH" CROSS_COMPILE="$CROSS_COMPILE" \
    olddefconfig

# ------------------------------------------------------------------
# Step 4: Compile
# ------------------------------------------------------------------
echo "[*] Compiling U-Boot (this may take a few minutes) ..."
make -C "$BUILD_DIR/uboot-out" \
    ARCH="$ARCH" CROSS_COMPILE="$CROSS_COMPILE" \
    -j"$(nproc)" all

echo "[+] U-Boot built successfully:"
ls -lh "$BUILD_DIR/uboot-out/u-boot.bin" \
       "$BUILD_DIR/uboot-out/u-boot.elf" 2>/dev/null || true

echo ""
echo "Output: $BUILD_DIR/uboot-out/u-boot.bin"
