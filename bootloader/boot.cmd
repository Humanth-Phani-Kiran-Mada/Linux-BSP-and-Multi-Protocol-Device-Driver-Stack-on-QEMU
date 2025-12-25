## U-Boot Boot Script for QEMU ARM64
## Source file: bootloader/boot.cmd
## Compile with:
##   mkimage -C none -A arm64 -T script -d boot.cmd boot.scr
##
## Boot chain:
##   ROM → (QEMU firmware) → U-Boot → booti → Linux

# ---------------------------------------------------------------------------
# Environment setup
# ---------------------------------------------------------------------------
setenv bootargs "console=ttyAMA0,115200 root=/dev/vda rw \
    loglevel=8 earlycon=pl011,0x9000000 \
    kasan.fault=panic \
    ftrace_boot_snapshot"

setenv kernel_addr  0x40200000
setenv fdt_addr     0x44000000
setenv initrd_addr  0x48000000

# ---------------------------------------------------------------------------
# Load kernel image (Image = raw ARM64 kernel)
# ---------------------------------------------------------------------------
echo "Loading kernel ..."
fatload virtio 0:1 ${kernel_addr} Image
echo "Kernel loaded at ${kernel_addr}"

# ---------------------------------------------------------------------------
# Load device tree blob
# ---------------------------------------------------------------------------
echo "Loading DTB ..."
fatload virtio 0:1 ${fdt_addr} qemu-arm64-bsp.dtb
echo "DTB loaded at ${fdt_addr}"

# ---------------------------------------------------------------------------
# (Optional) Load device tree overlay
# ---------------------------------------------------------------------------
# fdt addr ${fdt_addr}
# fatload virtio 0:1 0x45000000 bsp-overlay.dtbo
# fdt apply 0x45000000

# ---------------------------------------------------------------------------
# Print memory map before boot
# ---------------------------------------------------------------------------
echo "Memory map:"
fdt addr ${fdt_addr}
fdt print /memory

# ---------------------------------------------------------------------------
# Boot Linux kernel
##   booti <kernel_addr> <initrd_addr|-> <fdt_addr>
# ---------------------------------------------------------------------------
echo "Booting Linux kernel ..."
booti ${kernel_addr} - ${fdt_addr}

# If booti fails, drop to U-Boot shell
echo "ERROR: booti failed!"
