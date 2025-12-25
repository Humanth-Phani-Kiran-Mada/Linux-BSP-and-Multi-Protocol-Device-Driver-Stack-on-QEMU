#!/bin/bash
# install-deps.sh -- Install all host dependencies for ARM64 BSP development
set -euo pipefail

echo "=== Installing BSP Development Dependencies ==="
sudo apt-get update -qq

# Cross-compilation toolchain
sudo apt-get install -y \
    gcc-aarch64-linux-gnu g++-aarch64-linux-gnu \
    binutils-aarch64-linux-gnu libc6-dev-arm64-cross

# QEMU
sudo apt-get install -y qemu-system-arm qemu-utils

# Kernel build deps
sudo apt-get install -y \
    build-essential flex bison libssl-dev libelf-dev \
    bc dwarves cpio zstd pahole

# Device tree + U-Boot tools
sudo apt-get install -y device-tree-compiler u-boot-tools

# U-Boot build deps
sudo apt-get install -y \
    libgnutls28-dev python3-dev python3-setuptools swig

# Test / debug tools
sudo apt-get install -y mtd-utils minicom picocom gdb-multiarch

echo ""
echo "=== Toolchain Verification ==="
aarch64-linux-gnu-gcc --version | head -1
qemu-system-aarch64 --version | head -1
dtc --version
echo "=== All dependencies installed ==="
