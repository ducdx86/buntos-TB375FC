#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build device-free boot_b-b27.img and boot_b-b27-64M.img from the same kernel build
# produced by tools/debian/kernel-deb.sh.
# Usage: tools/debian/boot-img.sh OUTDIR
set -euo pipefail

repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
out=$(realpath -m "${1:?output directory}")
version=$(sed -n 's/^version=//p' "$repo/kernel/tb375fc/build.sh")
b="${BUNTOS_BUILD_DIR:-$HOME/buntos-build}/tb375fc"
tree="$b/linux-$version-tb375fc"
kout="$b/out"
krel=$(cat "$kout/include/config/kernel.release")
tk="$repo/kernel/tb375fc/test-kernel"
W="$b/boot-img-work"

rm -rf "$W"
mkdir -p "$W" "$out"

kdeb=$(ls "$out"/linux-image-"$krel"_*_arm64.deb | grep -v -- -dbg_ | head -n1)
[[ -f "$kdeb" ]] || { echo "boot-img: missing linux-image-$krel deb in $out" >&2; exit 1; }

# Ensure tree is clean before running builtin-dtb tests and applying builtin-dtb.py
git -C "$tree" checkout -q -- arch/arm64/kernel/setup.c arch/arm64/kernel/Makefile 2>/dev/null || true

echo "== Running LK FDT / merge C unit tests =="
lf="$tree/scripts/dtc/libfdt"
twork="$W/tests"
mkdir -p "$twork/arch/arm64/kernel"
cp "$tree/arch/arm64/kernel/setup.c" "$tree/arch/arm64/kernel/Makefile" "$twork/arch/arm64/kernel/"
printf 'x' > "$twork/dummy.dtb"
python3 -I "$tk/builtin-dtb.py" "$twork" "$twork/dummy.dtb" >/dev/null
awk '/^extern const char __tb375fc_dtb\[\];/ {on = 1} /^static void __init setup_machine_fdt\(/ {on = 0} on' \
  "$twork/arch/arm64/kernel/setup.c" > "$twork/extracted.c"
for test_src in lk-fdt-test.c lk-merge-test.c; do
  bin="$twork/${test_src%.c}"
  cc -std=gnu11 -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter -Wno-sign-compare \
    -fsanitize=address,undefined -fno-sanitize-recover=all -g \
    -I "$twork" -I "$tk/tests" -I "$lf" \
    "$tk/tests/$test_src" "$lf"/fdt.c "$lf"/fdt_ro.c "$lf"/fdt_sw.c "$lf"/fdt_rw.c "$lf"/fdt_wip.c "$lf"/fdt_strerror.c "$lf"/fdt_empty_tree.c \
    -o "$bin"
  "$bin"
done

echo "== Extracting modules from $(basename "$kdeb") for initramfs =="
modroot="$W/modroot"
mkdir -p "$modroot"
dpkg-deb -x "$kdeb" "$modroot"
if [[ -d "$modroot/usr/lib/modules/$krel" && ! -e "$modroot/lib/modules/$krel" ]]; then
  mkdir -p "$modroot/lib"
  ln -s ../usr/lib/modules "$modroot/lib/modules"
fi
[[ -d "$modroot/lib/modules/$krel" ]] || { echo "boot-img: modules for $krel not found in $kdeb" >&2; exit 1; }
depmod -b "$modroot" "$krel"

"$repo/bsp/lenovo-tb375fc/initramfs/mkinitramfs.sh" \
  --modules "$modroot" \
  --out "$W/initramfs.cpio.lz4"

echo "== Compiling device-free test.dtb =="
cpp -nostdinc \
  -I "$tree/arch/arm64/boot/dts/mediatek" \
  -I "$tree/arch/arm64/boot/dts" \
  -I "$tree/include" \
  -I "$tree/scripts/dtc/include-prefixes" \
  -undef -D__DTS__ -x assembler-with-cpp \
  "$tk/mt6897-lenovo-tb375fc-test.dts" > "$W/test.pre.dts"
dtc -q -I dts -O dtb -i "$tree/arch/arm64/boot/dts/mediatek" -o "$W/test.dtb" "$W/test.pre.dts"

DEBIAN_CMDLINE="console=tty0 log_buf_len=1M root=PARTLABEL=linux rootfstype=ext4 rw systemd.firstboot=no drm_client_lib.active= buntos.usbdebug=1 buntos.wait=10 modprobe.blacklist=mt7921soc,mtk_connsys,btmtkbeif,panthor,mt6375,mt6375_charger,tcpci_mt6375,mediatek_drm,mtk_mmsys,phy_mtk_mipi_dsi_drv,panel_novatek_nt36532,snd_soc_mt6897_afe,mt6897_mt6368,snd_soc_mt6368,snd_soc_aw88395,mtk_smi,mtk_iommu,mtk_dvfsrc,mt6897_vcp,mt6897_vdec,mt6897_seninf,mt6897_camsv panic=30 clk_ignore_unused pd_ignore_unused regulator_ignore_unused arm64.nomte"
fdtput -t s "$W/test.dtb" /chosen bootargs "$DEBIAN_CMDLINE"
[[ "$(fdtget -t s "$W/test.dtb" /chosen bootargs)" == "$DEBIAN_CMDLINE" ]] || {
  echo "boot-img: bootargs round-trip failed" >&2
  exit 1
}

# shellcheck source=../../kernel/tb375fc/test-kernel/build-checks.sh
. "$tk/build-checks.sh"
leftover=$(fdt_device_values "$W/test.dtb")
[[ -z "$leftover" ]] || { echo "boot-img: leftover device values: $leftover" >&2; exit 1; }
missing=$(fdt_merge_targets "$W/test.dtb")
[[ -z "$missing" ]] || { echo "boot-img: missing merge targets: $missing" >&2; exit 1; }

echo "== Embedding builtin-dtb and initramfs into Image =="
restore_tree() {
  git -C "$tree" checkout -q -- arch/arm64/kernel/setup.c arch/arm64/kernel/Makefile 2>/dev/null || true
}
trap restore_tree EXIT

python3 -I "$tk/builtin-dtb.py" "$tree" "$W/test.dtb"
"$tree/scripts/config" --file "$kout/.config" --set-str INITRAMFS_SOURCE "$W/initramfs.cpio.lz4" -e RD_LZ4
touch "$tree/arch/arm64/kernel/tb375fc-dtb.S"
make -C "$tree" O="$kout" ARCH=arm64 LOCALVERSION= olddefconfig >/dev/null
make -C "$tree" O="$kout" ARCH=arm64 LOCALVERSION= -j"${JOBS:-$(nproc)}" Image

if ! stale=$(image_has_build "$kout/arch/arm64/boot/Image" "$W/test.dtb" "$krel"); then
  echo "boot-img: stale Image check failed ($stale)" >&2
  exit 1
fi

echo "== Packing boot_b-b27.img and boot_b-b27-64M.img =="
"$repo/bsp/lenovo-tb375fc/boot/mkimages.sh" \
  --kernel "$kout/arch/arm64/boot/Image" \
  --dtb "$W/test.dtb" \
  --initramfs "$W/initramfs.cpio.lz4" \
  --out "$W/images"

cp "$W/images/boot.img" "$out/boot_b-b27.img"
cp "$W/images/boot.img" "$out/boot_b-b27-64M.img"
truncate -s 67108864 "$out/boot_b-b27-64M.img"
cp "$W/test.dtb" "$out/test.dtb"
cp "$W/images/images.txt" "$out/images.txt"

(cd "$out" && sha256sum ./* > SHA256SUMS && cat SHA256SUMS)
