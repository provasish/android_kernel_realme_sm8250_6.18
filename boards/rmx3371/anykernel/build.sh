#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Build the RMX3371 Image that goes into the recovery zip: a normal boot into
# Android, without the test init of porting/rmx3371-build.sh. The two
# out-of-tree modules are linked in and loaded once /data is mounted
# (CONFIG_MODULE_LATE_RAMDISK), so nothing has to be stored on the phone.
#   boards/rmx3371/anykernel/build.sh
# Then pack it with pack.sh. Builds only; flashes nothing.
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
export OPLUS_TARGET=rmx3371 BUILD_MODE=${BUILD_MODE:-fast}
export KERNEL_OUT=${KERNEL_OUT:-$ROOT/out/rmx3371-flash}
D=$KERNEL_OUT/flash
mkdir -p "$D"
cd "$ROOT"

# The bootloader's words come after these and win.
#  m0_skip_sync_state, clk/pd_ignore_unused: keep what the bootloader left on
#  m0_selinux_permissive: Android asks for enforcing, the kernel stays permissive
#  qcom_pon.sticky_mode=2: a crash ends in the bootloader, not in a boot loop
CMDLINE="console=ttynull clk_ignore_unused pd_ignore_unused"
CMDLINE+=" m0_skip_sync_state=1 m0_selinux_permissive=1 qcom_pon.sticky_mode=2"
CMDLINE+=" printk.devkmsg=on ignore_loglevel log_buf_len=4M audit=0"
CMDLINE+=" swiotlb=2048 loop.max_part=7 stack_depot_disable=on"
CMDLINE+=" cgroup_disable=pressure reboot=panic_warm panic=5"
CMDLINE+=" firmware_class.path=/vendor/firmware,/vendor/firmware_mnt/image,/odm/firmware"

cat > "$D/initramfs.list" <<EOF
dir /dev 0755 0 0
nod /dev/console 0600 0 0 c 5 1
EOF
cat > "$D/extra.fragment" <<EOF
CONFIG_INITRAMFS_SOURCE="$D/initramfs.list"
CONFIG_MODULE_LATE_RAMDISK=y
CONFIG_CMDLINE_EXTEND=y
CONFIG_CMDLINE="$CMDLINE"
EOF
export EXTRA_FRAGMENT=$D/extra.fragment
./build.sh core --single-dtb
KDIR=$KERNEL_OUT MODULES_OUT=$KERNEL_OUT/dlkm ./build.sh modules

# The modules need the kernel above; link the Image again with them inside.
: > "$D/modules.list"
{
	echo "dir /late_modules 0755 0 0"
	echo "file /late_modules/modules.list $D/modules.list 0644 0 0"
	for m in msm-vidc camera; do
		llvm-strip --strip-debug -o "$D/$m.ko" "$KERNEL_OUT/dlkm/rmx3371/$m.ko"
		echo "$m.ko" >> "$D/modules.list"
		echo "file /late_modules/$m.ko $D/$m.ko 0644 0 0"
	done
} >> "$D/initramfs.list"
make O="$KERNEL_OUT" ARCH=arm64 LLVM=1 LLVM_IAS=1 -j"$(nproc)" Image
ls -lh "$D"/*.ko "$KERNEL_OUT/arch/arm64/boot/Image"
