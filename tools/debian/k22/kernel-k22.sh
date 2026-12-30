#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build Debian 13 KDE kernel 7.2.12-tb375fc-k22 (based on raykennedy777 up105b + blackmallangcow 7.2.12),
# device-free locked-bootloader boot_b-k22-64M.img, and all matching out-of-tree .ko modules.
set -euo pipefail

repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
out=$(realpath -m "${1:?output directory}")
work=$(realpath -m "${2:-$repo/../k22-work}")
mkdir -p "$out" "$work"

UPSTREAM_SHA="9fc7615a3ec410b14a6403890e67a02baebd6ac0"
RAY_SHA="f21c04769293682e4ef8368485b2d97fbfa7bb43"
KVER="7.2.12"
export BUNTOS_BUILD_DIR="$work/kbuild"

echo "== 1. Cloning upstream buntos-TB375FC and raykennedy777/buntos_tablet =="
if [[ ! -d "$work/upstream/.git" ]]; then
  git clone --no-checkout https://github.com/blackmallangcow/buntos-TB375FC.git "$work/upstream"
  git -C "$work/upstream" checkout -q "$UPSTREAM_SHA"
fi
if [[ ! -d "$work/ray/.git" ]]; then
  git clone --depth 1 https://github.com/raykennedy777/buntos_tablet.git "$work/ray"
  if [[ "$(git -C "$work/ray" rev-parse HEAD)" != "$RAY_SHA" ]]; then
    git -C "$work/ray" fetch --depth 50 origin "$RAY_SHA"
    git -C "$work/ray" checkout -q "$RAY_SHA"
  fi
fi

echo "== 2. Reconstructing raykennedy777 up105b branch from source-branches.bundle =="
git -C "$work/upstream" fetch "$work/ray/source-backup/source-branches.bundle" 'refs/heads/*:refs/heads/ours/*'
git -C "$work/upstream" checkout -B up105b ours/up105b
git -C "$work/upstream" log -n 5 --oneline

echo "== 3. Verifying expected -22 patches in up105b =="
ser="$work/upstream/kernel/tb375fc/patches/series"
for pat in 0360 0421 0430 0431 0440; do
  if grep -q "^${pat}-" "$ser"; then
    echo "  OK patch $pat present"
  else
    echo "  WARN patch $pat not found by prefix in series (checking grep):"
    grep -i "$pat" "$ser" || true
  fi
done
echo "Total series lines: $(wc -l < "$ser")"

echo "== 4. Preparing Linux $KVER source tree =="
up="$work/upstream"
b="$BUNTOS_BUILD_DIR/tb375fc"
tree="$b/linux-$KVER-tb375fc"
kout="$b/out"
"$up/kernel/tb375fc/build.sh" prepare

echo "== 5. Configuring kernel (defconfig + tb375fc.config + k22-debian.config) =="
mkdir -p "$kout"
make -C "$tree" O="$kout" ARCH=arm64 LOCALVERSION= defconfig >/dev/null
(cd "$kout" && "$tree/scripts/kconfig/merge_config.sh" -m -O "$kout" "$kout/.config"   "$up/kernel/tb375fc/config/tb375fc.config"   "$repo/tools/debian/k22/k22-debian.config" >/dev/null)
"$tree/scripts/config" --file "$kout/.config"   --set-str LOCALVERSION "-tb375fc-k22"   -d LOCALVERSION_AUTO   -d MODULE_SIG_FORCE
make -C "$tree" O="$kout" ARCH=arm64 LOCALVERSION= olddefconfig >/dev/null

for sym in CONFIG_EXT4_FS=y CONFIG_OF_OVERLAY=y CONFIG_ZRAM=m CONFIG_CRYPTO_ZSTD=y CONFIG_MEDIATEK_WATCHDOG=y CONFIG_DRM_SIMPLEDRM=y; do
  if ! grep -qx "$sym" "$kout/.config"; then
    echo "WARN: $sym not exact after olddefconfig -> $(grep -E "^(# )?${sym%%=*}[= ]" "$kout/.config" || echo missing)"
  fi
done

grep -E "^CONFIG_(MEDIATEK_WATCHDOG|MTK_WDT|LOCALVERSION|EXT4_FS|ZRAM|OF_OVERLAY|DEBUG_INFO_BTF|DRM_SIMPLEDRM|TB375FC|MT6897)" "$kout/.config" | sort | tee "$out/config-check.txt"

echo "== 6. Building kernel Image, DTBs, modules and .deb packages =="
pkgver="$KVER-$(git -C "$repo" rev-list --count HEAD)~tb375fc+k22"
export KBUILD_BUILD_USER=tb375fc KBUILD_BUILD_HOST=debian DEBFULLNAME="TB375FC builder" DEBEMAIL=builder@localhost
export KDEB_PKGVERSION="$pkgver" KDEB_SOURCENAME=linux-tb375fc KDEB_CHANGELOG_DIST=trixie
export KBUILD_BUILD_VERSION="${pkgver##*-}"

make -C "$tree" O="$kout" ARCH=arm64 LOCALVERSION= -j"${JOBS:-$(nproc)}"   KBUILD_IMAGE=arch/arm64/boot/Image all
krel=$(cat "$kout/include/config/kernel.release")
echo "Built kernel release: $krel"
echo "$krel" > "$out/kernel-release.txt"

rm -f "$kout"/.tmp_vmlinux*
DEB_BUILD_PROFILES=pkg.linux-tb375fc.nokerneldbg make -C "$tree" O="$kout" ARCH=arm64 LOCALVERSION=   -j"${JOBS:-$(nproc)}" KBUILD_IMAGE=arch/arm64/boot/Image bindeb-pkg

for f in "$b"/linux-image-"$krel"_"$pkgver"_arm64.deb "$b"/linux-headers-"$krel"_"$pkgver"_arm64.deb; do
  mv "$f" "$out/"
done
cp "$kout/.config" "$out/config-$krel"
cp "$kout/arch/arm64/boot/dts/mediatek/mt6897-lenovo-tb375fc.dtb" "$out/mt6897-lenovo-tb375fc.dtb"

echo "== 7. Checking in-tree sleep / GPS modules inside linux-image deb =="
kdeb="$out/linux-image-${krel}_${pkgver}_arm64.deb"
dpkg-deb -c "$kdeb" | grep -E 'tb375fc|spmlog|clkoff|apuboot|usbback|mt6897_sleep|mtk_gps|mtk_dvfsrc|mt6897' | tee "$out/intree-modules.txt" || true

echo "== 8. Building device-free boot_b-k22.img and boot_b-k22-64M.img =="
W="$work/boot-img-work"
rm -rf "$W"
mkdir -p "$W"
tk="$up/kernel/tb375fc/test-kernel"

git -C "$tree" checkout -q -- arch/arm64/kernel/setup.c arch/arm64/kernel/Makefile 2>/dev/null || true

echo "== Running LK FDT / merge C unit tests =="
lf="$tree/scripts/dtc/libfdt"
twork="$W/tests"
mkdir -p "$twork/arch/arm64/kernel"
cp "$tree/arch/arm64/kernel/setup.c" "$tree/arch/arm64/kernel/Makefile" "$twork/arch/arm64/kernel/"
printf 'x' > "$twork/dummy.dtb"
python3 -I "$tk/builtin-dtb.py" "$twork" "$twork/dummy.dtb" >/dev/null
awk '/^extern const char __tb375fc_dtb\[\];/ {on = 1} /^static void __init setup_machine_fdt\(/ {on = 0} on'   "$twork/arch/arm64/kernel/setup.c" > "$twork/extracted.c"
for test_src in lk-fdt-test.c lk-merge-test.c; do
  if [[ -f "$tk/tests/$test_src" ]]; then
    bin="$twork/${test_src%.c}"
    cc -std=gnu11 -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter -Wno-sign-compare       -fsanitize=address,undefined -fno-sanitize-recover=all -g       -I "$twork" -I "$tk/tests" -I "$lf"       "$tk/tests/$test_src" "$lf"/fdt.c "$lf"/fdt_ro.c "$lf"/fdt_sw.c "$lf"/fdt_rw.c "$lf"/fdt_wip.c "$lf"/fdt_strerror.c "$lf"/fdt_empty_tree.c       -o "$bin"
    "$bin"
  fi
done

echo "== Extracting modules from $(basename "$kdeb") for initramfs =="
modroot="$W/modroot"
mkdir -p "$modroot"
dpkg-deb -x "$kdeb" "$modroot"
if [[ -d "$modroot/usr/lib/modules/$krel" && ! -e "$modroot/lib/modules/$krel" ]]; then
  mkdir -p "$modroot/lib"
  ln -s ../usr/lib/modules "$modroot/lib/modules"
fi
depmod -b "$modroot" "$krel"

"$repo/bsp/lenovo-tb375fc/initramfs/mkinitramfs.sh"   --modules "$modroot"   --out "$W/initramfs.cpio.lz4"

echo "== Compiling device-free test.dtb =="
cpp -nostdinc   -I "$tree/arch/arm64/boot/dts/mediatek"   -I "$tree/arch/arm64/boot/dts"   -I "$tree/include"   -I "$tree/scripts/dtc/include-prefixes"   -undef -D__DTS__ -x assembler-with-cpp   "$tk/mt6897-lenovo-tb375fc-test.dts" > "$W/test.pre.dts"
dtc -q -I dts -O dtb -i "$tree/arch/arm64/boot/dts/mediatek" -o "$W/test.dtb" "$W/test.pre.dts"

DEBIAN_CMDLINE="console=tty0 log_buf_len=1M root=PARTLABEL=linux rootfstype=ext4 rw systemd.firstboot=no drm_client_lib.active= buntos.usbdebug=1 buntos.wait=10 modprobe.blacklist=mt7921soc,mtk_connsys,btmtkbeif,panthor,mt6375,mt6375_charger,tcpci_mt6375,mediatek_drm,mtk_mmsys,phy_mtk_mipi_dsi_drv,panel_novatek_nt36532,snd_soc_mt6897_afe,mt6897_mt6368,snd_soc_mt6368,snd_soc_aw88395,mtk_smi,mtk_iommu,mtk_dvfsrc,mt6897_vcp,mt6897_vdec,mt6897_seninf,mt6897_camsv panic=30 clk_ignore_unused pd_ignore_unused regulator_ignore_unused arm64.nomte"
fdtput -t s "$W/test.dtb" /chosen bootargs "$DEBIAN_CMDLINE"

# shellcheck disable=SC1091
. "$tk/build-checks.sh"
if declare -F fdt_device_values >/dev/null; then
  leftover=$(fdt_device_values "$W/test.dtb")
  [[ -z "$leftover" ]] || { echo "boot-img: leftover device values: $leftover" >&2; exit 1; }
fi
if declare -F fdt_merge_targets >/dev/null; then
  missing=$(fdt_merge_targets "$W/test.dtb")
  [[ -z "$missing" ]] || { echo "boot-img: missing merge targets: $missing" >&2; exit 1; }
fi

echo "== Embedding builtin-dtb and initramfs into Image =="
restore_tree() {
  git -C "$tree" checkout -q -- arch/arm64/kernel/setup.c arch/arm64/kernel/Makefile 2>/dev/null || true
}
trap restore_tree EXIT

cp "$kout/.config" "$W/config.pre-initramfs"
python3 -I "$tk/builtin-dtb.py" "$tree" "$W/test.dtb"
"$tree/scripts/config" --file "$kout/.config" --set-str INITRAMFS_SOURCE "$W/initramfs.cpio.lz4" -e RD_LZ4
touch "$tree/arch/arm64/kernel/tb375fc-dtb.S"
make -C "$tree" O="$kout" ARCH=arm64 LOCALVERSION= olddefconfig >/dev/null
make -C "$tree" O="$kout" ARCH=arm64 LOCALVERSION= -j"${JOBS:-$(nproc)}" Image

if declare -F image_has_build >/dev/null; then
  if ! stale=$(image_has_build "$kout/arch/arm64/boot/Image" "$W/test.dtb" "$krel"); then
    echo "boot-img: stale Image check failed ($stale)" >&2
    exit 1
  fi
fi

echo "== Packing boot_b-k22.img and boot_b-k22-64M.img =="
"$repo/bsp/lenovo-tb375fc/boot/mkimages.sh"   --kernel "$kout/arch/arm64/boot/Image"   --dtb "$W/test.dtb"   --initramfs "$W/initramfs.cpio.lz4"   --out "$W/images"

cp "$W/images/boot.img" "$out/boot_b-k22.img"
cp "$W/images/boot.img" "$out/boot_b-k22-64M.img"
truncate -s 67108864 "$out/boot_b-k22-64M.img"
cp "$W/test.dtb" "$out/test.dtb"
cp "$W/images/images.txt" "$out/images.txt"
cp "$W/config.pre-initramfs" "$kout/.config"

echo "== 9. Building all out-of-tree .ko modules against $krel =="
mkdir -p "$out/modules/core" "$out/modules/fingerprint" "$out/modules/gps" "$out/modules/npu" "$out/modules/sleep-fallback"

build_mod() {
  local label="$1" mdir="$2" dest="$3"
  echo "  -> building $label ($mdir)"
  make -C "$tree" O="$kout" ARCH=arm64 LOCALVERSION= M="$mdir" -j"${JOBS:-$(nproc)}" KBUILD_MODPOST_WARN=1 modules
  find "$mdir" -maxdepth 2 -name '*.ko' -exec cp {} "$dest/" \;
}

rm -rf "$work/mod-scp"; cp -a "$repo/tools/debian/b28-scp" "$work/mod-scp"
build_mod "tb375fc_scp" "$work/mod-scp" "$out/modules/core"

for sm in spmlog clkoff apuboot usbback; do
  if ! grep -q "/${sm}\.ko" "$out/intree-modules.txt"; then
    echo "  -> $sm not in-tree, building from ray/sleep"
    src_sub="$sm"
    [[ "$sm" == "apuboot" ]] && src_sub="apuwake"
    if [[ -d "$work/ray/sleep/$src_sub" ]]; then
      rm -rf "$work/mod-$sm"; cp -a "$work/ray/sleep/$src_sub" "$work/mod-$sm"
      build_mod "$sm" "$work/mod-$sm" "$out/modules/sleep-fallback"
    fi
  fi
done

rm -rf "$work/mod-fp"; cp -a "$work/ray/fingerprint/kernel" "$work/mod-fp"
gcc -E -nostdinc -undef -D__DTS__ -x assembler-with-cpp   -I"$tree/include" -I"$tree/arch/arm64/boot/dts/mediatek"   "$work/mod-fp/hw/tb375fc_fp_hw.dtso" | dtc -q -I dts -O dtb -o "$work/mod-fp/hw/fp.dtbo" -
cp "$work/mod-fp/hw/fp.dtbo" "$out/modules/fingerprint/"
for m in ffa hw isee gf; do
  build_mod "fp-$m" "$work/mod-fp/$m" "$out/modules/fingerprint"
done

rm -rf "$work/mod-gps-hw" "$work/mod-gps-dl"
cp -a "$work/ray/gps/hw" "$work/mod-gps-hw"
cp -a "$work/ray/gps/driver" "$work/mod-gps-dl"
gcc -E -nostdinc -undef -D__DTS__ -x assembler-with-cpp   -I"$tree/include" -I"$tree/arch/arm64/boot/dts/mediatek"   "$work/mod-gps-hw/tb375fc_gps_hw.dtso" | dtc -q -@ -I dts -O dtb -o "$work/mod-gps-hw/gps.dtbo" -
cp "$work/mod-gps-hw/gps.dtbo" "$out/modules/gps/"
build_mod "gps-hw" "$work/mod-gps-hw" "$out/modules/gps"
if ! grep -q "mtk_gps_dl\.ko" "$out/intree-modules.txt"; then
  build_mod "gps-dl" "$work/mod-gps-dl" "$out/modules/gps"
fi

rm -rf "$work/mod-apu-warm" "$work/mod-apu-drv"
cp -a "$work/ray/apu/warm" "$work/mod-apu-warm"
cp -a "$work/ray/apu/driver" "$work/mod-apu-drv"
build_mod "apu-warm" "$work/mod-apu-warm" "$out/modules/npu"
build_mod "apu-driver" "$work/mod-apu-drv" "$out/modules/npu"

echo "== 10. Verifying vermagic of ALL built .ko modules =="
: > "$out/modinfo.txt"
bad=0
while IFS= read -r -d '' ko; do
  vm=$(modinfo -F vermagic "$ko")
  echo "$(basename "$ko"): $vm" | tee -a "$out/modinfo.txt"
  case "$vm" in
    "$krel "*) ;;
    *) echo "ERROR: vermagic mismatch on $ko: $vm != $krel" >&2; bad=1 ;;
  esac
done < <(find "$out/modules" -name '*.ko' -print0 | sort -z)
[[ "$bad" -eq 0 ]] || exit 1

echo "== 11. Staging raykennedy777 userspace scripts and sources for local opt-in =="
mkdir -p "$out/stage/deep-sleep" "$out/stage/audio" "$out/stage/wifi" "$out/stage/fingerprint" "$out/stage/gps" "$out/stage/npu"
cp -a "$work/ray/sleep/deep/"* "$out/stage/deep-sleep/"
cp -a "$work/ray/scripts/display-power/"* "$out/stage/deep-sleep/"
cp -a "$work/ray/scripts/bt-after-wifi/"* "$out/stage/deep-sleep/"
find "$up" -name "HiFi.conf" -path "*TB375FC*" -exec cp {} "$out/stage/audio/" \;
find "$up" -name "50-buntos-tb375fc-volume.conf" -exec cp {} "$out/stage/audio/" \;
find "$up" -name "wifi-boot-kick" -exec cp {} "$out/stage/wifi/" \;
cp -a "$work/ray/fingerprint/host" "$work/ray/fingerprint/user" "$work/ray/fingerprint/runtime" "$out/stage/fingerprint/"
cp -a "$work/ray/gps/user" "$out/stage/gps/"
cp -a "$work/ray/apu/user" "$out/stage/npu/"

(cd "$out" && sha256sum *.deb *.img *.dtb *.txt config-* > SHA256SUMS.kernel && cat SHA256SUMS.kernel)
echo "DONE kernel-k22 build for $krel"
