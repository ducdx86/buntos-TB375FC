#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build the Debian 13 "trixie" + GNOME root file system for the Lenovo TB375FC as an ext4 image.
# Run as root on an arm64 Debian 13 host or container (needs mmdebstrap). Usage:
#   rootfs-trixie.sh DEBDIR OUTDIR
#     DEBDIR  linux-image-*-tb375fc_*.deb (tools/debian/kernel-deb.sh) and mesa-tb375fc_*.deb
#             (tools/debian/mesa-panfrost.sh)
#     OUTDIR  gets tb375fc-trixie-root.ext4.zst, the package list, and SHA256SUMS
# The image has no user account and no password: GNOME's first-run setup (gnome-initial-setup)
# creates the owner's account on the tablet, by touch. root stays locked.
# No Lenovo/MediaTek firmware goes in here (the image is public). The GPU firmware comes from
# Debian (firmware-misc-nonfree from trixie-backports, arm/mali/arch11.8). The board firmware
# (touch, speaker amps, Wi-Fi calibration) is added to the image later, on a private machine.
# The file system label is "linux" and the boot command line uses root=PARTLABEL=linux.
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/../.." && pwd)
debs=$(realpath "${1:?deb directory}")
out=$(realpath -m "${2:?output directory}")
size=${ROOT_SIZE:-8G}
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

# The board files that buntOS keeps for this tablet (services that load the drivers in order,
# sound UCM, sleep and power-key policy, the USB debug gadget). greetd is GDM here.
overlay="$work/overlay"
cp -a "$repo/bsp/lenovo-tb375fc/mkosi.extra" "$overlay"
rm -rf "$overlay/etc/buntos/apt-guard.conf.d"
sed -i 's/greetd\.service/gdm.service/g' "$overlay"/usr/lib/systemd/system/*.service

pkgs=(
  # base
  systemd-sysv systemd-timesyncd udev dbus dbus-user-session libnss-myhostname locales tzdata
  sudo apt ca-certificates curl less nano bash-completion e2fsprogs kmod procps psmisc
  # desktop
  gnome-core gdm3 gnome-initial-setup gnome-tweaks xdg-desktop-portal-gnome dconf-cli
  fonts-noto-core fonts-noto-color-emoji
  # network, sound, bluetooth
  network-manager wpasupplicant iw rfkill bluez pipewire-audio wireplumber libspa-0.2-bluetooth
  alsa-utils alsa-ucm-conf
  # board scripts and the test path (USB serial shell, ssh over USB, hardware probes)
  python3 i2c-tools gpiod evtest busybox-static openssh-server usbutils pciutils
  # apps (eog: the sandboxed loaders of Loupe fail here)
  firefox-esr eog xournalpp
  # Vietnamese typing (Telex) through IBus, also from the on-screen keyboard
  ibus ibus-unikey
  # names the GPU in Settings > About (udev rule 71-tb375fc-gpu-name)
  switcheroo-control
  # hardware video: Firefox reaches the VA-API driver of the decoder through the system libavcodec
  libavcodec61 vainfo
  # power: balanced / power-saver in the GNOME menu
  power-profiles-daemon
)
inc=$(IFS=,; echo "${pkgs[*]}")

mmdebstrap --mode=root --variant=important --architectures=arm64 \
  --components="main contrib non-free non-free-firmware" \
  --include="$inc" \
  --setup-hook='echo "deb http://deb.debian.org/debian trixie-backports main non-free-firmware" > "$1/etc/apt/sources.list.d/backports.list"' \
  --setup-hook='echo "deb http://deb.debian.org/debian-security trixie-security main contrib non-free non-free-firmware" > "$1/etc/apt/sources.list.d/security.list"' \
  --setup-hook='echo "deb http://deb.debian.org/debian trixie-updates main contrib non-free non-free-firmware" > "$1/etc/apt/sources.list.d/updates.list"' \
  --essential-hook='echo "tzdata tzdata/Areas select Asia" | chroot "$1" debconf-set-selections' \
  --essential-hook='echo "tzdata tzdata/Zones/Asia select Ho_Chi_Minh" | chroot "$1" debconf-set-selections' \
  --customize-hook="copy-in $work/$(basename "$kdeb") $work/$(basename "$mdeb") /tmp" \
  --customize-hook="sync-in $overlay /" \
  --customize-hook='chroot "$1" sh -c "DEBIAN_FRONTEND=noninteractive apt-get install -y -q -t trixie-backports firmware-misc-nonfree"' \
  --customize-hook='chroot "$1" sh -c "DEBIAN_FRONTEND=noninteractive apt-get install -y -q /tmp/*.deb && rm -f /tmp/*.deb"' \
  --customize-hook="mkdir -p \"\$1/tmp/vaapi\" && cp $repo/bsp/lenovo-tb375fc/vaapi/mt6897_va.c $repo/bsp/lenovo-tb375fc/vaapi/Makefile \"\$1/tmp/vaapi/\"" \
  --customize-hook="chroot \"\$1\" /bin/bash -s < $here/rootfs-trixie-chroot.sh" \
  --customize-hook='chroot "$1" dpkg-query -W -f="\${Package}\t\${Version}\n" > "$1/../packages.tsv"' \
  trixie "$root" http://deb.debian.org/debian

test -f "$root/usr/lib/firmware/arm/mali/arch11.8/mali_csffw.bin" || test -f "$root/usr/lib/firmware/arm/mali/arch11.8/mali_csffw.bin.xz" \
  || { echo "stop: no Mali G615 firmware (arm/mali/arch11.8) in the image" >&2; exit 1; }
test -d "$root/usr/lib/modules/$krel" || { echo "stop: no modules for $krel" >&2; exit 1; }
grep -q '^root:[*!]' "$root/etc/shadow" || { echo "stop: root must stay locked" >&2; exit 1; }
! awk -F: '$3>=1000 && $3<60000' "$root/etc/passwd" | grep -q . || { echo "stop: the image must not have user accounts" >&2; exit 1; }

img="$work/tb375fc-trixie-root.ext4"
truncate -s "$size" "$img"
mkfs.ext4 -q -L linux -E root_owner=0:0 -d "$root" "$img"
e2fsck -fn "$img" >/dev/null
zstd -q -T0 -12 "$img" -o "$out/tb375fc-trixie-root.ext4.zst"
mv "$work/packages.tsv" "$out/packages.tsv"
du -sh "$root" | tee "$out/build-info.txt"
echo "kernel $krel" >> "$out/build-info.txt"
(cd "$out" && sha256sum tb375fc-trixie-root.ext4.zst packages.tsv > SHA256SUMS && cat SHA256SUMS)
