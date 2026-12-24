#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Pack a recovery-flashable AnyKernel3 zip for RMX3371 from the Image that
# build.sh next to this script made. Builds nothing and flashes nothing.
#
# --ak3 is a checkout of https://github.com/provasish/AnyKernel3; its tools and
# banner are used with the anykernel.sh next to this script.
#
# --dtb is the dtb section of the phone's stock boot image. The bootloader
# checks and patches it, the kernel takes the runtime data from it and then
# uses its own device tree. It is not part of this repository.
set -euo pipefail

usage() {
	echo "usage: ${0##*/} --ak3 DIR --image FILE --dtb FILE --out FILE.zip [--name TEXT]" >&2
	exit 2
}

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ak3='' image='' dtb='' out='' name=''
while [ $# -gt 0 ]; do
	[ $# -ge 2 ] || usage
	case "$1" in
	--ak3) ak3=$2 ;;
	--image) image=$2 ;;
	--dtb) dtb=$2 ;;
	--out) out=$2 ;;
	--name) name=$2 ;;
	*) usage ;;
	esac
	shift 2
done
[ -n "$ak3" ] && [ -n "$image" ] && [ -n "$dtb" ] && [ -n "$out" ] || usage
for f in "$ak3/tools/ak3-core.sh" "$ak3/META-INF/com/google/android/update-binary" "$image" "$dtb"; do
	[ -s "$f" ] || { echo "error: missing $f" >&2; exit 1; }
done
[ ! -e "$out" ] || { echo "error: $out already exists" >&2; exit 1; }
if grep -aq 'rdinit=/debug-init' "$image"; then
	echo "error: this Image boots the test init, use build.sh next to ${0##*/}" >&2
	exit 1
fi
out=$(realpath -m "$out")

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
z=$work/zip
mkdir -p "$z/patch" "$z/ramdisk" "$(dirname "$out")"
: > "$z/patch/placeholder"
: > "$z/ramdisk/placeholder"
cp -r "$ak3/META-INF" "$ak3/tools" "$ak3/LICENSE" "$z/"
[ ! -f "$ak3/banner" ] || cp "$ak3/banner" "$z/"
cp "$here/anykernel.sh" "$z/"
[ -z "$name" ] || sed -i "s|^kernel\.string=.*|kernel.string=$name|" "$z/anykernel.sh"
cp "$image" "$z/Image"
cp "$dtb" "$z/dtb"

find "$z" -type d -exec chmod 755 {} +
find "$z" -type f -exec chmod 644 {} +
chmod 755 "$z/anykernel.sh"
(cd "$z" && zip -qr9 "$work/out.zip" .)
mv "$work/out.zip" "$out"
echo "packed: $out"
