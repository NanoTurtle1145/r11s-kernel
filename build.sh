#!/bin/sh
# Build the R11S mainline kernel (7.2.3-sdm660-Nan5heng)
#
#   ./build.sh [JOBS]
#
# Requirements: aarch64 cross toolchain (aarch64-linux-gnu-gcc), bc, bison,
# flex, libssl-dev, dtc, zstd.
set -e
cd "$(dirname "$0")"
JOBS=${1:-$(nproc)}
: "${CROSS_COMPILE:=aarch64-linux-gnu-}"
export ARCH=arm64 CROSS_COMPILE

[ -f .config ] || cp configs/r11s_defconfig .config
make olddefconfig
make -j"$JOBS"

echo
echo "== artifacts =="
ls -lh arch/arm64/boot/Image arch/arm64/boot/Image.gz 2>/dev/null || true
ls -lh arch/arm64/boot/dts/qcom/sdm660-oppo-r11s*.dtb 2>/dev/null || true
echo
echo "Install modules into a rootfs:"
echo "  make INSTALL_MOD_PATH=/path/to/rootfs modules_install"
echo "Pack a boot image: see r11s-dualboot/initramfs/pack-bootimg.py"
