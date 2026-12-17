#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build a clean Debian 13 "trixie" + KDE Plasma 6 (Wayland) + GDM3 root file system
# for the Lenovo TB375FC as a gzip-compressed minimal ext4 image.
# Run as root inside a debian:trixie arm64 container (needs mmdebstrap, e2fsprogs, pigz).
# Usage:
#   rootfs-trixie-kde.sh DEBDIR OUTDIR
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/../.." && pwd)
debs=$(realpath "${1:?deb directory}")
out=$(realpath -m "${2:?output directory}")
size=${ROOT_SIZE:-10G}
mkdir -p "$out"

kdeb=$(ls "$debs"/linux-image-*-tb375fc_*_arm64.deb | grep -v -- -dbg_ | head -n1)
mdeb=$(ls "$debs"/mesa-tb375fc_*_arm64.deb | head -n1)
krel=$(dpkg-deb -f "$kdeb" Package); krel=${krel#linux-image-}
echo "kernel package: $(basename "$kdeb") ($krel)"
echo "mesa package:   $(basename "$mdeb")"

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
root="$work/root"
cp "$kdeb" "$mdeb" "$work/"

# Board services, sleep, USB gadget, and udev/libinput rules from buntOS.
# greetd.service is rewritten to gdm.service for buntos-video.service / buntos-video-late.service.
overlay="$work/overlay"
cp -a "$repo/bsp/lenovo-tb375fc/mkosi.extra" "$overlay"
rm -rf "$overlay/etc/buntos/apt-guard.conf.d"
rm -rf "$overlay/usr/libexec/buntos/__pycache__"
sed -i 's/greetd\.service/gdm.service/g' "$overlay"/usr/lib/systemd/system/*.service

pkgs=(
  # base
  systemd-sysv systemd-timesyncd systemd-zram-generator udev dbus dbus-user-session
  libnss-myhostname locales tzdata sudo apt ca-certificates curl less nano
  bash-completion e2fsprogs kmod procps psmisc
  # login + first-boot account creation (user creates account on first boot)
  gdm3 gnome-initial-setup dconf-cli accountsservice
  # clean KDE Plasma 6 desktop (no bloatware, no scientific stack)
  kde-plasma-desktop plasma-nm plasma-pa bluedevil powerdevil kscreen
  xdg-desktop-portal-kde kde-spectacle polkit-kde-agent-1
  fonts-noto-core fonts-noto-color-emoji
  # touch keyboard & Vietnamese IME
  maliit-keyboard qtwayland5 libxcb-cursor0 ibus ibus-wayland ibus-unikey
  # network, audio, bluetooth, sensors, hardware probes
  network-manager wpasupplicant iw rfkill bluez pipewire-audio wireplumber
  libspa-0.2-bluetooth rtkit alsa-utils alsa-ucm-conf iio-sensor-proxy
  python3 i2c-tools gpiod evtest busybox-static openssh-server usbutils pciutils
  # GPU naming, VA-API hardware video, tuned power profiles (3 modes), browser
  switcheroo-control libavcodec61 vainfo tuned tuned-ppd firefox-esr
)
inc=$(IFS=,; echo "${pkgs[*]}")

mmdebstrap --mode=root --variant=important --architectures=arm64 \
  --components="main contrib non-free non-free-firmware" \
  --include="$inc" \
  --setup-hook='echo "deb http://deb.debian.org/debian trixie-backports main non-free-firmware" > "$1/etc/apt/sources.list.d/backports.list"' \
  --setup-hook='echo "deb http://deb.debian.org/debian-security trixie-security main contrib non-free non-free-firmware" > "$1/etc/apt/sources.list.d/security.list"' \
  --setup-hook='echo "deb http://deb.debian.org/debian trixie-updates main contrib non-free non-free-firmware" > "$1/etc/apt/sources.list.d/updates.list"' \
  --setup-hook='mkdir -p "$1/etc/apt/preferences.d" && printf "Package: sddm sddm-theme-* power-profiles-daemon\nPin: release *\nPin-Priority: -1\n" > "$1/etc/apt/preferences.d/no-sddm.pref"' \
  --essential-hook='echo "tzdata tzdata/Areas select Asia" | chroot "$1" debconf-set-selections' \
  --essential-hook='echo "tzdata tzdata/Zones/Asia select Ho_Chi_Minh" | chroot "$1" debconf-set-selections' \
  --essential-hook='echo "gdm3 shared/default-x-display-manager select gdm3" | chroot "$1" debconf-set-selections' \
  --customize-hook="copy-in $work/$(basename "$kdeb") $work/$(basename "$mdeb") /tmp" \
  --customize-hook="sync-in $overlay /" \
  --customize-hook='chroot "$1" sh -c "DEBIAN_FRONTEND=noninteractive apt-get install -y -q -t trixie-backports firmware-misc-nonfree"' \
  --customize-hook='chroot "$1" sh -c "DEBIAN_FRONTEND=noninteractive apt-get install -y -q /tmp/*.deb && rm -f /tmp/*.deb"' \
  --customize-hook="mkdir -p \"\$1/tmp/vaapi\" && cp $repo/bsp/lenovo-tb375fc/vaapi/mt6897_va.c $repo/bsp/lenovo-tb375fc/vaapi/Makefile \"\$1/tmp/vaapi/\"" \
  --customize-hook="chroot \"\$1\" /bin/bash -s < $here/rootfs-trixie-kde-chroot.sh" \
  --customize-hook='chroot "$1" dpkg-query -W -f="\${Package}\t\${Version}\n" > "$1/../packages.tsv"' \
  trixie "$root" http://deb.debian.org/debian

test -f "$root/usr/lib/firmware/arm/mali/arch11.8/mali_csffw.bin" || test -f "$root/usr/lib/firmware/arm/mali/arch11.8/mali_csffw.bin.xz" \
  || { echo "stop: no Mali G615 firmware (arm/mali/arch11.8) in the image" >&2; exit 1; }
test -d "$root/usr/lib/modules/$krel" || { echo "stop: no modules for $krel" >&2; exit 1; }
test -f "$root/usr/share/wayland-sessions/plasma.desktop" || { echo "stop: missing plasma.desktop" >&2; exit 1; }
test -f "$root/usr/lib/aarch64-linux-gnu/qt5/plugins/platforms/libqwayland-generic.so" || { echo "stop: missing qtwayland5 plugin for maliit-keyboard" >&2; exit 1; }
test "$(cat "$root/etc/X11/default-display-manager")" = "/usr/sbin/gdm3" || { echo "stop: default-display-manager is not gdm3" >&2; exit 1; }
! grep -q '^sddm	' "$work/packages.tsv" || { echo "stop: sddm must not be installed" >&2; exit 1; }
! grep -q '^power-profiles-daemon	' "$work/packages.tsv" || { echo "stop: power-profiles-daemon must not be installed alongside tuned-ppd" >&2; exit 1; }
grep -q '^root:[*!]' "$root/etc/shadow" || { echo "stop: root must stay locked" >&2; exit 1; }
! awk -F: '$3>=1000 && $3<60000' "$root/etc/passwd" | grep -q . || { echo "stop: the image must not have user accounts" >&2; exit 1; }

img="$work/tb375fc-trixie-kde-root.ext4"
truncate -s "$size" "$img"
mkfs.ext4 -q -L linux -E root_owner=0:0 -d "$root" "$img"
e2fsck -fy "$img" >/dev/null || true
resize2fs -M "$img"
e2fsck -fn "$img" >/dev/null

pigz -6 -c "$img" > "$out/tb375fc-trixie-kde-root.ext4.gz"
stat -c '%s' "$img" > "$out/root-ext4-bytes.txt"
sha256sum "$img" | cut -d' ' -f1 > "$out/root-ext4-sha256.txt"
mv "$work/packages.tsv" "$out/packages.tsv"
du -sh "$root" | tee "$out/build-info.txt"
echo "kernel $krel" >> "$out/build-info.txt"
(cd "$out" && sha256sum tb375fc-trixie-kde-root.ext4.gz root-ext4-bytes.txt root-ext4-sha256.txt packages.tsv build-info.txt > SHA256SUMS && cat SHA256SUMS)
