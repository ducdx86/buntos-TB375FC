#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build the TB375FC kernel (kernel/tb375fc/build.sh all) and package that same build as
# linux-image-<release>_<ver>_arm64.deb with `make bindeb-pkg`, for the Debian 13 rootfs.
# The boot image (boot_b) must be made from the Image of this same build, so that the
# modules in the rootfs match the running kernel. Usage: kernel-deb.sh OUTDIR
set -euo pipefail
repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
out=$(realpath -m "${1:?output directory}")
mkdir -p "$out"
"$repo/kernel/tb375fc/build.sh" all
version=$(sed -n 's/^version=//p' "$repo/kernel/tb375fc/build.sh")
b="${BUNTOS_BUILD_DIR:-$HOME/buntos-build}/tb375fc"
tree="$b/linux-$version-tb375fc" kout="$b/out"
krel=$(cat "$kout/include/config/kernel.release")
pkgver="$version-$(git -C "$repo" rev-list --count HEAD)~tb375fc+g$(git -C "$repo" rev-parse --short=12 HEAD)"
export KBUILD_BUILD_USER=tb375fc KBUILD_BUILD_HOST=debian DEBFULLNAME="TB375FC builder" DEBEMAIL=builder@localhost
export KDEB_PKGVERSION="$pkgver" KDEB_SOURCENAME=linux-tb375fc KDEB_CHANGELOG_DIST=trixie
# Uncompressed Image as /boot/vmlinuz-<release>, like Debian's arm64 kernels. No -dbg package.
DEB_BUILD_PROFILES=pkg.linux-tb375fc.nokerneldbg make -C "$tree" O="$kout" ARCH=arm64 LOCALVERSION= \
  -j"${JOBS:-$(nproc)}" KBUILD_IMAGE=arch/arm64/boot/Image bindeb-pkg
for f in "$b"/linux-image-"$krel"_"$pkgver"_arm64.deb "$b"/linux-headers-"$krel"_"$pkgver"_arm64.deb; do
  mv "$f" "$out/"
done
cp "$kout/arch/arm64/boot/Image" "$out/Image-$krel"
cp "$kout"/arch/arm64/boot/dts/mediatek/mt6897-lenovo-tb375fc.dtb "$out/"
cp "$kout/.config" "$out/config-$krel"
echo "kernel $krel, package $pkgver"
ls -l "$out"
