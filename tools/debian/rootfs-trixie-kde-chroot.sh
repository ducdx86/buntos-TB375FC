#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Runs inside the new Debian 13 KDE Plasma 6 root (tools/debian/rootfs-trixie-kde.sh).
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive

echo tb375fc > /etc/hostname
printf '127.0.0.1\tlocalhost\n127.0.1.1\ttb375fc\n::1\tlocalhost ip6-localhost ip6-loopback\n' > /etc/hosts

# English by default, Vietnamese available.
sed -i -E 's/^# *(en_US\.UTF-8|vi_VN) /\1 /' /etc/locale.gen
locale-gen
echo 'LANG=en_US.UTF-8' > /etc/default/locale
ln -sf /usr/share/zoneinfo/Asia/Ho_Chi_Minh /etc/localtime
echo Asia/Ho_Chi_Minh > /etc/timezone

# Root partition with x-systemd.growfs on first boot.
cat > /etc/fstab <<'EOF'
# <file system>    <mount point> <type> <options>                          <dump> <pass>
PARTLABEL=linux    /             ext4   defaults,noatime,x-systemd.growfs  0      1
EOF

# Never let systemd edit the GPT or auto-mount Android partitions by type GUID.
systemctl mask systemd-repart.service systemd-repart.socket systemd-repart@.service 2>/dev/null || true
mkdir -p /etc/repart.d /etc/systemd/system-generators
ln -sf /dev/null /etc/systemd/system-generators/systemd-gpt-auto-generator

# Host keys are generated per device on first boot.
rm -f /etc/ssh/ssh_host_*
systemctl disable ssh.service ssh.socket 2>/dev/null || true

# Board services (ordered driver loading, USB gadget/COM9, radio-off, charger-boot).
for u in buntos-usb-gadget buntos-usb-shell buntos-usb-sshd buntos-slot-keep buntos-kedump-clear \
  buntos-display buntos-gpu buntos-wifi buntos-bluetooth buntos-sound buntos-video buntos-charge \
  buntos-sleep-keys buntos-radio-off buntos-wifi-boot-kick buntos-usb-host-watch buntos-charger-boot \
  buntos-scp; do
  systemctl enable "$u.service"
done
systemctl --global enable buntos-auto-brightness.service 2>/dev/null || true

# GDM3 on Wayland; gnome-initial-setup creates the user's account on first boot.
echo '/usr/sbin/gdm3' > /etc/X11/default-display-manager
ln -sf /usr/lib/systemd/system/gdm.service /etc/systemd/system/display-manager.service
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

mkdir -p /etc/systemd/system/gdm.service.d
printf '[Unit]\nWants=buntos-display.service buntos-gpu.service\nAfter=buntos-display.service buntos-gpu.service\n' \
  > /etc/systemd/system/gdm.service.d/10-tb375fc.conf

# Enable on-screen keyboard on GDM login screen and during gnome-initial-setup.
mkdir -p /etc/dconf/profile /etc/dconf/db/local.d /etc/dconf/db/gdm.d
printf 'user-db:user\nsystem-db:local\n' > /etc/dconf/profile/user
printf 'user-db:user\nsystem-db:gdm\nfile-db:/usr/share/gdm/greeter-dconf-defaults\n' > /etc/dconf/profile/gdm
cat > /etc/dconf/db/gdm.d/10-tb375fc <<'EOF'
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
cp /etc/dconf/db/gdm.d/10-tb375fc /etc/dconf/db/local.d/10-tb375fc
dconf update

# Divert non-Plasma sessions out of /usr/share/{wayland-sessions,xsessions} so GDM
# logs newly created accounts straight into KDE Plasma 6 (Wayland).
# Leaves /usr/share/gnome-session/sessions/ (needed by gdm greeter & gnome-initial-setup) untouched.
mkdir -p /usr/share/gdm/hidden-sessions
for dir in /usr/share/wayland-sessions /usr/share/xsessions; do
  [ -d "$dir" ] || continue
  for f in "$dir"/*.desktop; do
    [ -e "$f" ] || continue
    base=$(basename "$f")
    if [ "$dir" = "/usr/share/wayland-sessions" ] && [ "$base" = "plasma.desktop" ]; then
      continue
    fi
    dpkg-divert --local --rename --divert "/usr/share/gdm/hidden-sessions/$(basename "$dir")-$base" --add "$f"
  done
done
test -f /usr/share/wayland-sessions/plasma.desktop

# zram swap (ram/2 = ~3.7 GB zstd, priority 100)
cat > /etc/systemd/zram-generator.conf <<'EOF'
[zram0]
zram-size = ram / 2
compression-algorithm = zstd
swap-priority = 100
EOF

# tuned + tuned-ppd: 3 tested TB375FC power profiles wired to KDE battery slider.
mkdir -p /etc/tuned/profiles/tb375fc-powersave /etc/tuned/profiles/tb375fc-balanced /etc/tuned/profiles/tb375fc-performance
cat > /etc/tuned/ppd.conf <<'EOF'
# TB375FC: map the power-profiles (KDE/GNOME slider) to the TB375FC tuned profiles.
[main]
default=balanced
battery_detection=false
sysfs_acpi_monitor=false

[profiles]
power-saver=tb375fc-powersave
balanced=tb375fc-balanced
performance=tb375fc-performance
EOF

cat > /etc/tuned/profiles/tb375fc-powersave/tuned.conf <<'EOF'
[main]
summary=TB375FC power saver: cap every CPU cluster at about 1.8-2.0 GHz

[sysfs]
/sys/devices/system/cpu/cpufreq/policy0/scaling_governor=schedutil
/sys/devices/system/cpu/cpufreq/policy4/scaling_governor=schedutil
/sys/devices/system/cpu/cpufreq/policy7/scaling_governor=schedutil
/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq=1800000
/sys/devices/system/cpu/cpufreq/policy4/scaling_max_freq=2000000
/sys/devices/system/cpu/cpufreq/policy7/scaling_max_freq=2000000
EOF

cat > /etc/tuned/profiles/tb375fc-balanced/tuned.conf <<'EOF'
[main]
summary=TB375FC balanced: schedutil, full frequency range (2.2/3.2/3.35 GHz)

[sysfs]
/sys/devices/system/cpu/cpufreq/policy0/scaling_governor=schedutil
/sys/devices/system/cpu/cpufreq/policy4/scaling_governor=schedutil
/sys/devices/system/cpu/cpufreq/policy7/scaling_governor=schedutil
/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq=2200000
/sys/devices/system/cpu/cpufreq/policy4/scaling_max_freq=3200000
/sys/devices/system/cpu/cpufreq/policy7/scaling_max_freq=3350000
EOF

cat > /etc/tuned/profiles/tb375fc-performance/tuned.conf <<'EOF'
[main]
summary=TB375FC performance: full range, big cores kept at 1.8 GHz or more

[sysfs]
/sys/devices/system/cpu/cpufreq/policy0/scaling_governor=schedutil
/sys/devices/system/cpu/cpufreq/policy4/scaling_governor=schedutil
/sys/devices/system/cpu/cpufreq/policy7/scaling_governor=schedutil
/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq=2200000
/sys/devices/system/cpu/cpufreq/policy4/scaling_max_freq=3200000
/sys/devices/system/cpu/cpufreq/policy7/scaling_max_freq=3350000
/sys/devices/system/cpu/cpufreq/policy4/scaling_min_freq=1800000
/sys/devices/system/cpu/cpufreq/policy7/scaling_min_freq=1800000
EOF

echo 'tb375fc-balanced' > /etc/tuned/active_profile
echo 'manual' > /etc/tuned/profile_mode
systemctl enable tuned.service tuned-ppd.service

# KDE Plasma 6 defaults: Maliit virtual keyboard + Firefox Picture-in-Picture always-on-top + Maliit log suppression.
maliit_desktop=$(ls /usr/share/applications/*maliit*.desktop 2>/dev/null | head -n1 || true)
test -n "$maliit_desktop" || { echo "stop: no maliit .desktop found in /usr/share/applications" >&2; exit 1; }
mkdir -p /etc/xdg /etc/xdg/QtProject /etc/systemd/journald.conf.d
cat > /etc/xdg/kwinrc <<EOF
[Wayland]
InputMethod[\$e]=$maliit_desktop
EOF

cat > /etc/xdg/kwinrulesrc <<'EOF'
[General]
count=1
rules=e502476e-0833-42ab-ac92-28ae4b445dd7

[e502476e-0833-42ab-ac92-28ae4b445dd7]
Description=Window settings for Picture-in-Picture
above=true
aboverule=2
title=Picture-in-Picture
titlematch=2
wmclass=firefox-esr
wmclasscomplete=false
wmclassmatch=1
EOF

# Quiet excessive Maliit / Qt Wayland debug+warning log spam and cap journald size.
cat > /etc/xdg/QtProject/qtlogging.ini <<'EOF'
[Rules]
*.debug=false
*.info=false
org.maliit.*.warning=false
qt.qpa.wayland*.warning=false
EOF

cat > /etc/systemd/journald.conf.d/50-tb375fc.conf <<'EOF'
[Journal]
SystemMaxUse=64M
EOF

# Bluetooth: tablet class & audio roles.
sed -i -E 's/^#? *Class *=.*/Class = 0x00011C/' /etc/bluetooth/main.conf
grep -q '^Class = 0x00011C' /etc/bluetooth/main.conf || sed -i '0,/^\[General\]/s//[General]\nClass = 0x00011C/' /etc/bluetooth/main.conf
mkdir -p /etc/wireplumber/wireplumber.conf.d
cat > /etc/wireplumber/wireplumber.conf.d/60-tb375fc-bluetooth.conf <<'EOF'
monitor.bluez.properties = {
  bluez5.roles = [ a2dp_source hfp_ag hsp_ag bap_source ]
}
EOF

# VA-API driver for MT6897 hardware video decoder (H.264 + VP9).
DEBIAN_FRONTEND=noninteractive apt-get install -y -q --no-install-recommends build-essential pkg-config libva-dev linux-libc-dev
make -C /tmp/vaapi mt6897_vdec_drv_video.so
install -D -m 0644 /tmp/vaapi/mt6897_vdec_drv_video.so /usr/lib/aarch64-linux-gnu/dri/mt6897_vdec_drv_video.so
ln -sf mt6897_vdec_drv_video.so /usr/lib/aarch64-linux-gnu/dri/panthor_drv_video.so
DEBIAN_FRONTEND=noninteractive apt-get purge -y -q --auto-remove build-essential pkg-config libva-dev linux-libc-dev

mkdir -p /etc/firefox-esr
cat > /etc/firefox-esr/tb375fc-video.js <<'EOF'
// Hardware video decode through VA-API & WebRender GPU acceleration on Mali-G615
pref("media.ffmpeg.vaapi.enabled", true);
pref("media.hardware-video-decoding.force-enabled", true);
pref("media.av1.enabled", false);
pref("gfx.webrender.all", true);
pref("gfx.webrender.software", false);
EOF

# Mesa from /opt/mesa-tb375fc wins over Debian's (ld.so.conf.d/00-mesa-tb375fc.conf).
ldconfig
ldconfig -p | grep '/opt/mesa-tb375fc/lib/libgbm.so.1' >/dev/null || { echo "stop: libgbm does not come from /opt/mesa-tb375fc" >&2; exit 1; }

# Keep apt from replacing the tablet's kernel or Mesa with Debian's.
apt-mark hold mesa-tb375fc $(dpkg-query -W -f '${Package}\n' 'linux-image-*-tb375fc') >/dev/null

# Remove build-time sddm pin now that gdm3 + kde-plasma-desktop are installed cleanly.
rm -f /etc/apt/preferences.d/no-sddm.pref

apt-get clean
rm -rf /var/lib/apt/lists/* /tmp/* /var/log/*.log
: > /etc/machine-id
