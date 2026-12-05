#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Build an EFI-stub test kernel (built-in TB375FC tree + initramfs) that the
# UEFI + GRUB boot manager (djpallax/tb375fc-boot-manager) can start with
# GRUB `linux`. Same inputs as test-kernel/build-test.sh: run
# kernel/tb375fc/build.sh all and mkinitramfs.sh first, and keep the fuse copy
# lk-private.dtsi in the main checkout's .handoff (never in git).
# Usage: build-efi.sh [output directory]   (default .handoff/tb375fc-efi-kernel)
set -e
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
tk=$here/../test-kernel
repo=$(cd "$here/../../.." && pwd)
cd "$repo"
common=$(cd "$(git -c safe.directory='*' -C "$repo" rev-parse --path-format=absolute --git-common-dir)/.." && pwd)
private=$common/.handoff/tb375fc-test-kernel
if [[ ! -f "$private/lk-private.dtsi" ]]; then
	echo "stop: $private/lk-private.dtsi is missing (make it on the device with gen_dts.py)" >&2
	exit 1
fi
dest=${1:-$common/.handoff/tb375fc-efi-kernel}
version=$(sed -n "s/^version=//p" "$repo/kernel/tb375fc/build.sh")
B=${BUNTOS_BUILD_DIR:-$HOME/buntos-build}/tb375fc; T=$B/linux-$version-tb375fc; O=$B/out; K=$O/arch/arm64/boot; W=$B/efi-kernel
mkdir -p "$W" "$dest"
restore() { kernel/tb375fc/build.sh prepare >/dev/null 2>&1 || true; }
trap restore EXIT
kernel/tb375fc/build.sh prepare 2>&1 | tail -n 1 | cut -c1-100
cpp -nostdinc -I "$private" -I "$T/arch/arm64/boot/dts/mediatek" -I "$T/arch/arm64/boot/dts" -I "$T/include" -I "$T/scripts/dtc/include-prefixes" \
	-undef -D__DTS__ -x assembler-with-cpp "$tk/mt6897-lenovo-tb375fc-test.dts" 2>/dev/null >"$W/efi.pre.dts"
# EFI runtime services stay off: the boot manager does not keep them alive.
sed -i 's/bootargs = "/bootargs = "efi=noruntime efi=novamap /' "$W/efi.pre.dts"
[ -z "${TEST_ROOTFLAGS:-}" ] || sed -i "s/root=PARTLABEL=buntos rootflags=[^ ]* /root=PARTLABEL=buntos rootflags=$TEST_ROOTFLAGS /" "$W/efi.pre.dts"
# -p leaves room for the EFI properties copied in at boot.
dtc -q -I dts -O dtb -p 4096 -i "$T/arch/arm64/boot/dts/mediatek" -o "$W/efi.dtb" "$W/efi.pre.dts"
fdtget -t s "$W/efi.dtb" /chosen bootargs
if ! fdtget -p "$W/efi.dtb" /chosen | grep -qx 'atag,devinfo'; then
	echo "stop: the tree has no fuse copy" >&2
	exit 1
fi
python3 -I "$tk/builtin-dtb.py" "$T" "$W/efi.dtb"
python3 -I "$here/efi-handoff.py" "$T"
"$T/scripts/config" --file "$O/.config" --set-str INITRAMFS_SOURCE "$B/images/initramfs.cpio.lz4" -e RD_LZ4 -e EFI -e EFI_STUB
touch "$T/arch/arm64/kernel/tb375fc-dtb.S"
make -C "$T" O="$O" ARCH=arm64 LOCALVERSION= olddefconfig >/dev/null
make -C "$T" O="$O" ARCH=arm64 LOCALVERSION= -j"$(nproc)" Image 2>&1 | grep -E 'error|warning: .*(setup|tb375fc|efi-init)|OBJCOPY' | tail -n 6
# An EFI-stub Image starts with "MZ" and carries a PE header at offset 0x3c.
[ "$(head -c 2 "$K/Image")" = MZ ] || { echo "stop: Image has no EFI stub" >&2; exit 1; }
cp "$K/Image" "$dest/Image"
cp "$W/efi.dtb" "$dest/efi.dtb"
sha256sum "$dest/Image"
