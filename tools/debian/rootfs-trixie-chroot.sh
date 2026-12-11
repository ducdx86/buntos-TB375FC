#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Runs inside the new trixie root (tools/debian/rootfs-trixie.sh). Configures it for the TB375FC.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive

echo tb375fc > /etc/hostname
printf '127.0.0.1\tlocalhost\n127.0.1.1\ttb375fc\n::1\tlocalhost ip6-localhost ip6-loopback\n' > /etc/hosts

# English by default, Vietnamese available (chosen in the first-run setup or in Settings).
sed -i -E 's/^# *(en_US\.UTF-8|vi_VN) /\1 /' /etc/locale.gen
locale-gen
echo 'LANG=en_US.UTF-8' > /etc/default/locale
ln -sf /usr/share/zoneinfo/Asia/Ho_Chi_Minh /etc/localtime
echo Asia/Ho_Chi_Minh > /etc/timezone

# The root partition. The kernel command line names it too (root=PARTLABEL=linux). x-systemd.growfs
# grows the file system to the end of its partition on first boot; the partition table is never touched.
cat > /etc/fstab <<'EOF'
# <file system>    <mount point> <type> <options>                          <dump> <pass>
PARTLABEL=linux    /             ext4   defaults,noatime,x-systemd.growfs  0      1
EOF

# The UFS also holds Android's partitions. Never let systemd edit the GPT or auto-mount partitions
# by type GUID (same guard as buntOS, bsp/lenovo-tb375fc/mkosi.postinst.chroot).
systemctl mask systemd-repart.service systemd-repart.socket systemd-repart@.service 2>/dev/null || true
mkdir -p /etc/repart.d /etc/systemd/system-generators
ln -sf /dev/null /etc/systemd/system-generators/systemd-gpt-auto-generator

# Host keys are made on the tablet, not shared by every copy of the image.
rm -f /etc/ssh/ssh_host_*
systemctl disable ssh.service ssh.socket 2>/dev/null || true

# Board services (from buntOS): drivers load in order through these, not by udev.
for u in buntos-usb-gadget buntos-usb-shell buntos-usb-sshd buntos-slot-keep buntos-kedump-clear \
  buntos-display buntos-gpu buntos-wifi buntos-bluetooth buntos-sound buntos-video buntos-charge \
  buntos-sleep-keys buntos-radio-off buntos-wifi-boot-kick buntos-usb-host-watch buntos-charger-boot; do
  systemctl enable "$u.service"
done

# GDM on Wayland; the first boot with no account opens GNOME's first-run setup.
mkdir -p /etc/gdm3
cat > /etc/gdm3/daemon.conf <<'EOF'
[daemon]
WaylandEnable=true
[security]
[xdmcp]
[chooser]
[debug]
EOF
systemctl set-default graphical.target
# GDM starts after the board's display and GPU drivers are up (they load in order, not by udev).
mkdir -p /etc/systemd/system/gdm.service.d
printf '[Unit]\nWants=buntos-display.service buntos-gpu.service\nAfter=buntos-display.service buntos-gpu.service\n' \
  > /etc/systemd/system/gdm.service.d/10-tb375fc.conf

# The on-screen keyboard and touch-friendly defaults for every account (and the login screen).
mkdir -p /etc/dconf/profile /etc/dconf/db/local.d /etc/dconf/db/gdm.d
printf 'user-db:user\nsystem-db:local\n' > /etc/dconf/profile/user
printf 'user-db:user\nsystem-db:gdm\nfile-db:/usr/share/gdm/greeter-dconf-defaults\n' > /etc/dconf/profile/gdm
cat > /etc/dconf/db/local.d/10-tb375fc <<'EOF'
[org/gnome/desktop/a11y/applications]
screen-keyboard-enabled=true

[org/gnome/desktop/interface]
text-scaling-factor=1.0
show-battery-percentage=true

[org/gnome/mutter]
experimental-features=['scale-monitor-framebuffer']

[org/gnome/desktop/input-sources]
sources=[('xkb', 'us')]
EOF
sed "s/sources=\[('xkb', 'us')\]/sources=[('xkb', 'us'), ('ibus', 'Unikey')]/" /etc/dconf/db/local.d/10-tb375fc > /etc/dconf/db/local.d/10-tb375fc.new
# the login screen keeps the plain US layout
cp /etc/dconf/db/local.d/10-tb375fc /etc/dconf/db/gdm.d/10-tb375fc
mv /etc/dconf/db/local.d/10-tb375fc.new /etc/dconf/db/local.d/10-tb375fc
dconf update

# Bluetooth: a tablet, which plays to headphones and speakers but is not itself a Bluetooth speaker
# (phones took it for headphones and would not send it files).
sed -i -E 's/^#? *Class *=.*/Class = 0x00011C/' /etc/bluetooth/main.conf
grep -q '^Class = 0x00011C' /etc/bluetooth/main.conf || sed -i '0,/^\[General\]/s//[General]\nClass = 0x00011C/' /etc/bluetooth/main.conf
mkdir -p /etc/wireplumber/wireplumber.conf.d
cat > /etc/wireplumber/wireplumber.conf.d/60-tb375fc-bluetooth.conf <<'EOF2'
monitor.bluez.properties = {
  bluez5.roles = [ a2dp_source hfp_ag hsp_ag bap_source ]
}
EOF2

# VA-API driver of the MT6897 video decoder (bsp/lenovo-tb375fc/vaapi, MIT), built against trixie's libva.
# libva looks for the driver by the DRM driver's name, panthor, hence the second name.
# Without the decoder up (buntos-video.service) it backs off and the apps decode in software.
DEBIAN_FRONTEND=noninteractive apt-get install -y -q --no-install-recommends build-essential pkg-config libva-dev linux-libc-dev
make -C /tmp/vaapi mt6897_vdec_drv_video.so
install -D -m 0644 /tmp/vaapi/mt6897_vdec_drv_video.so /usr/lib/aarch64-linux-gnu/dri/mt6897_vdec_drv_video.so
ln -sf mt6897_vdec_drv_video.so /usr/lib/aarch64-linux-gnu/dri/panthor_drv_video.so
DEBIAN_FRONTEND=noninteractive apt-get purge -y -q --auto-remove build-essential pkg-config libva-dev linux-libc-dev
mkdir -p /etc/firefox-esr
cat > /etc/firefox-esr/tb375fc-video.js <<'EOF2'
// Hardware video decode through VA-API (the MT6897 decoder is not on Firefox's list)
pref("media.ffmpeg.vaapi.enabled", true);
pref("media.hardware-video-decoding.force-enabled", true);
// The decoder has no AV1: without this YouTube picks AV1 and decodes it on the CPU
pref("media.av1.enabled", false);
EOF2

# Mesa from /opt/mesa-tb375fc wins over Debian's (ld.so.conf.d/00-mesa-tb375fc.conf).
ldconfig
ldconfig -p | grep '/opt/mesa-tb375fc/lib/libgbm.so.1' >/dev/null || { echo "stop: libgbm does not come from /opt/mesa-tb375fc" >&2; exit 1; }

# Keep apt from replacing the tablet's kernel or Mesa with Debian's (the kernel lives in boot_b).
apt-mark hold mesa-tb375fc $(dpkg-query -W -f '${Package}\n' 'linux-image-*-tb375fc') >/dev/null

apt-get clean
rm -rf /var/lib/apt/lists/* /tmp/* /var/log/*.log
: > /etc/machine-id
