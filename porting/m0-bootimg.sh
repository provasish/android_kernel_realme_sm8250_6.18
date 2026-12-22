#!/usr/bin/env bash
# Make a boot.img for `fastboot boot` (RAM boot, nothing is flashed) from the
# m0 kernel and a boot image that already boots on RMX3371.
#
# Only the kernel (and, by default, the ramdisk) is replaced. Everything ABL
# looks at is copied from the base image unchanged: header v2 layout, page
# size, load offsets, os_version/patch level, cmdline, the STOCK multi-dtb
# and recovery_dtbo (if any). So ABL picks its dtb and applies the stock dtbo
# exactly as it does for the base image, and the kernel swaps in its built-in
# board tree (ARM64_BUILTIN_DTB_HANDOFF).
#
# Usage:
#   BASE_IMG=/path/to/boot.img ./porting/m0-bootimg.sh
#   fastboot boot out-m0/boot-m0.img
#
# BASE_IMG: the stock boot.img of the firmware on the phone is best (its dtb
#   is exactly what ABL expects). A TWRP image built for RMX3371 (header v2,
#   stock dtb, as in the device tree) also works as a base.
# Env: OUT (default out-m0), KERNEL (default $OUT/arch/arm64/boot/Image),
#      RAMDISK (default: a tiny generated cpio; "base" keeps the base image's
#               ramdisk; or a path), BOOTIMG (output, default $OUT/boot-m0.img),
#      MKBOOTIMG_DIR (dir with AOSP mkbootimg.py + unpack_bootimg.py; default:
#               mkbootimg/unpack_bootimg in PATH, else ~/twrp/system/tools/mkbootimg)
#
# The debug init does not need the ramdisk: it is in the kernel's built-in
# initramfs and started with rdinit=/debug-init. ABL's ramdisk is unpacked on
# top of it, so the default is a near-empty one (fast, nothing to collide).
set -euo pipefail
cd "$(dirname "$0")/.."

: "${OUT:=out-m0}"
: "${KERNEL:=$OUT/arch/arm64/boot/Image}"
: "${RAMDISK:=}"
: "${BOOTIMG:=$OUT/boot-m0.img}"

die() { echo "ERROR: $*" >&2; exit 1; }

[ -n "${BASE_IMG:-}" ] || die "set BASE_IMG to a boot image that boots on RMX3371 (stock boot.img or TWRP)"
[ -f "$BASE_IMG" ] || die "BASE_IMG '$BASE_IMG' not found"
[ -f "$KERNEL" ] || die "kernel '$KERNEL' not found; run ./porting/m0-build.sh first"

# --- AOSP mkbootimg tools ---
if [ -n "${MKBOOTIMG_DIR:-}" ]; then
    MKBOOTIMG=(python3 "$MKBOOTIMG_DIR/mkbootimg.py")
    UNPACK=(python3 "$MKBOOTIMG_DIR/unpack_bootimg.py")
elif command -v mkbootimg >/dev/null && command -v unpack_bootimg >/dev/null; then
    MKBOOTIMG=(mkbootimg)
    UNPACK=(unpack_bootimg)
elif [ -f "$HOME/twrp/system/tools/mkbootimg/mkbootimg.py" ]; then
    MKBOOTIMG=(python3 "$HOME/twrp/system/tools/mkbootimg/mkbootimg.py")
    UNPACK=(python3 "$HOME/twrp/system/tools/mkbootimg/unpack_bootimg.py")
else
    die "no mkbootimg/unpack_bootimg; set MKBOOTIMG_DIR (AOSP system/tools/mkbootimg)"
fi

W="$OUT/bootimg"
rm -rf "$W"
mkdir -p "$W/base" "$W/check"

# --- read the base image ---
"${UNPACK[@]}" --boot_img "$BASE_IMG" --out "$W/base" > "$W/base.info"
hv=$(sed -n 's/^boot image header version: //p' "$W/base.info")
[ "$hv" = 2 ] || die "base image header version is '$hv'; only v2 (kona, RMX3371) is supported"
[ -s "$W/base/dtb" ] || die "base image has no dtb section; ABL needs the stock dtb in it"
mapfile -d '' args < <("${UNPACK[@]}" --boot_img "$BASE_IMG" --out "$W/base" --format=mkbootimg -0)

# --- ramdisk ---
case "$RAMDISK" in
    base) rd="$W/base/ramdisk" ;;
    "")
        gen="$OUT/usr/gen_init_cpio"
        [ -x "$gen" ] || die "$gen missing; run ./porting/m0-build.sh first"
        printf 'dir /dev 0755 0 0\n' > "$W/ramdisk.list"
        "$gen" "$W/ramdisk.list" | gzip -9 -n > "$W/ramdisk.cpio.gz"
        rd="$W/ramdisk.cpio.gz" ;;
    *) [ -f "$RAMDISK" ] || die "RAMDISK '$RAMDISK' not found"; rd="$RAMDISK" ;;
esac

# --- swap kernel + ramdisk, keep every other argument ---
new=()
for ((i = 0; i < ${#args[@]}; i++)); do
    case "${args[i]}" in
        --kernel)  new+=(--kernel "$KERNEL"); i=$((i + 1)) ;;
        --ramdisk) new+=(--ramdisk "$rd");    i=$((i + 1)) ;;
        *)         new+=("${args[i]}") ;;
    esac
done
"${MKBOOTIMG[@]}" "${new[@]}" --output "$BOOTIMG"

# --- verify: same header/dtb as the base, our kernel inside ---
"${UNPACK[@]}" --boot_img "$BOOTIMG" --out "$W/check" > "$W/check.info"
cmp -s "$W/check/kernel" "$KERNEL" || die "kernel in $BOOTIMG differs from $KERNEL"
cmp -s "$W/check/dtb" "$W/base/dtb" || die "dtb in $BOOTIMG differs from the base image's"
cmp -s "$W/check/ramdisk" "$rd" || die "ramdisk in $BOOTIMG differs from $rd"
if [ -f "$W/base/recovery_dtbo" ]; then
    cmp -s "$W/check/recovery_dtbo" "$W/base/recovery_dtbo" ||
        die "recovery_dtbo in $BOOTIMG differs from the base image's"
fi
# Every header line except the sizes of what we replaced must match.
skip='^(kernel_size|ramdisk size|recovery dtbo offset):'
diff <(grep -Ev "$skip" "$W/base.info") <(grep -Ev "$skip" "$W/check.info") ||
    die "header of $BOOTIMG differs from the base image (see diff above)"

echo
grep -E '^(boot image header version|page size|os version|os patch level|command line args):' "$W/check.info"
echo "kernel  : $KERNEL ($(stat -c %s "$KERNEL") bytes)"
echo "ramdisk : $rd ($(stat -c %s "$rd") bytes)"
echo "dtb     : from $BASE_IMG ($(stat -c %s "$W/base/dtb") bytes, unchanged)"
echo "Boot img: $BOOTIMG ($(stat -c %s "$BOOTIMG") bytes)"
echo "Test    : fastboot boot $BOOTIMG   (RAM only; reboot returns to the installed boot)"
