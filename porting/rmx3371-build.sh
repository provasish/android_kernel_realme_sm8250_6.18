#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Build the RMX3371 test kernel: the board's Image with the debug init inside.
# That init write-protects every partition except metadata and super before it
# starts Android, so do not RAM-boot an Image made by plain build.sh.
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
export OPLUS_TARGET=rmx3371 BUILD_MODE=${BUILD_MODE:-fast}
export KERNEL_OUT=${KERNEL_OUT:-$ROOT/out/rmx3371}
D=$KERNEL_OUT/debug-init
mkdir -p "$D"
cd "$ROOT"

make O="$KERNEL_OUT" ARCH=arm64 LLVM=1 -s headers
clang --target=aarch64-linux-gnu -fuse-ld=lld -Os -static -nostdlib -nostdinc \
	-fno-stack-protector -fno-asynchronous-unwind-tables -fno-ident \
	-mno-outline-atomics -W -Wall -Wno-unused-parameter \
	-I tools/include/nolibc -I "$KERNEL_OUT/usr/include" -s \
	-o "$D/debug-init" porting/debug-init/init.c
cat > "$D/initramfs.list" <<EOF
dir /dev 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /debug-init $D/debug-init 0755 0 0
EOF
cat > "$D/extra.fragment" <<EOF
CONFIG_INITRAMFS_SOURCE="$D/initramfs.list"
CONFIG_CMDLINE_EXTEND=y
CONFIG_CMDLINE="rdinit=/debug-init blk_ro_lock=1 console=ttynull clk_ignore_unused pd_ignore_unused printk.devkmsg=on ignore_loglevel log_buf_len=4M swiotlb=2048 loop.max_part=7 stack_depot_disable=on cgroup_disable=pressure firmware_class.path=/vendor/firmware,/vendor/firmware_mnt/image,/odm/firmware"
EOF
export EXTRA_FRAGMENT=$D/extra.fragment
./build.sh core --single-dtb

# The modules need the kernel above; the test boot has no writable /data to
# load them from, so link the Image again with them inside ("mods" command).
[[ ${WITH_MODULES:-1} == 1 ]] || exit 0
KDIR=$KERNEL_OUT MODULES_OUT=$KERNEL_OUT/dlkm ./build.sh modules
{
	echo "dir /m0mod 0755 0 0"
	for m in msm-vidc camera; do
		llvm-strip --strip-debug -o "$D/$m.ko" "$KERNEL_OUT/dlkm/rmx3371/$m.ko"
		echo "file /m0mod/$m.ko $D/$m.ko 0644 0 0"
	done
} >> "$D/initramfs.list"
make O="$KERNEL_OUT" ARCH=arm64 LLVM=1 LLVM_IAS=1 -j"$(nproc)" Image
ls -lh "$D"/*.ko "$KERNEL_OUT/arch/arm64/boot/Image"
