#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Install k22-upgrade on TB375FC Debian 13 KDE with full backup for 1-minute rollback to b27 (7.3.7).
# Run as root on the tablet: sudo bash install-k22.sh
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
[[ "$(id -u)" -eq 0 ]] || { echo "Hay chay voi sudo!" >&2; exit 1; }

krel=$(cat "$here/kernel-release.txt")
bak="/root/backup-before-k22"
extras="/opt/tb375fc-k22-extras"

echo "== [1/8] Kiem tra SHA-256 goi cai dat =="
if [[ -f "$here/SHA256SUMS.inner" ]]; then
  (cd "$here" && sha256sum -c SHA256SUMS.inner)
fi

echo "== [2/8] Sao luu cau hinh cu vao $bak =="
mkdir -p "$bak/files"
for f in \
  /usr/lib/aarch64-linux-gnu/dri/mt6897_vdec_drv_video.so \
  /usr/share/alsa/ucm2/conf.d/TB375FC/HiFi.conf \
  /etc/wireplumber/wireplumber.conf.d/50-buntos-tb375fc-volume.conf \
  /usr/libexec/buntos/wifi-boot-kick \
  /usr/libexec/buntos/charge-sleep \
  /usr/lib/systemd/system-sleep/tb375fc-deep-sleep \
  /usr/lib/systemd/system-sleep/tb375fc-display-power \
  /usr/local/libexec/tb375fc-deep-sleep \
  /usr/local/libexec/tb375fc-release-power \
  /usr/local/libexec/tb375fc-bt-after-wifi \
  /etc/systemd/system/tb375fc-deep-sleep.service \
  /etc/systemd/system/tb375fc-release-power.service \
  /etc/systemd/system/buntos-bluetooth.service.d/after-wifi.conf
do
  if [[ -e "$f" || -L "$f" ]]; then
    mkdir -p "$bak/files$(dirname "$f")"
    cp -a "$f" "$bak/files$f"
  fi
done
dpkg-query -W -f='${Package} ${Version}\n' mesa-tb375fc 'linux-image-*' > "$bak/packages-before.txt" 2>/dev/null || true

cat > "$bak/rollback-to-b27.sh" <<'RB'
#!/bin/bash
set -euo pipefail
[[ "$(id -u)" -eq 0 ]] || { echo "Hay chay voi sudo!" >&2; exit 1; }
bak="/root/backup-before-k22"
echo "== Khoi phuc cau hinh userspace truoc k22 =="
systemctl disable tb375fc-deep-sleep.service tb375fc-release-power.service 2>/dev/null || true
rm -f /usr/lib/systemd/system-sleep/tb375fc-deep-sleep \
      /usr/lib/systemd/system-sleep/tb375fc-display-power \
      /usr/local/libexec/tb375fc-deep-sleep \
      /usr/local/libexec/tb375fc-release-power \
      /usr/local/libexec/tb375fc-bt-after-wifi \
      /etc/systemd/system/tb375fc-deep-sleep.service \
      /etc/systemd/system/tb375fc-release-power.service \
      /etc/systemd/system/buntos-bluetooth.service.d/after-wifi.conf
if [[ -d "$bak/files" ]]; then
  cp -a "$bak/files/." /
fi
systemctl daemon-reload
ldconfig
if [[ "${1:-}" == "--purge-k22" ]]; then
  krel=$(cat "$bak/krel.txt" 2>/dev/null || echo "7.2.12-tb375fc-k22")
  apt-mark unhold "linux-image-$krel" "linux-headers-$krel" 2>/dev/null || true
  apt-get remove -y "linux-image-$krel" "linux-headers-$krel" || true
fi
echo "XONG: da khoi phuc userspace ve b27. Nho flash lai boot_b-b27-64M.img neu dang o k22!"
RB
echo "$krel" > "$bak/krel.txt"
chmod 755 "$bak/rollback-to-b27.sh"

echo "== [3/8] Cai song song kernel $krel (KHONG go kernel 7.3.7 cu) =="
dpkg -i "$here"/debs/linux-image-"${krel}"_*.deb "$here"/debs/linux-headers-"${krel}"_*.deb
apt-mark hold "linux-image-$krel" "linux-headers-$krel" || true
echo "Cac kernel hien co trong /usr/lib/modules:"
ls -1 /usr/lib/modules/

echo "== [4/8] Cai tb375fc_scp.ko (cam bien sang + gia toc + con quay) cho $krel =="
install -D -m 0644 "$here/modules/core/tb375fc_scp.ko" "/usr/lib/modules/$krel/kernel/drivers/iio/light/tb375fc_scp.ko"
if compgen -G "$here/modules/sleep-fallback/*.ko" >/dev/null; then
  mkdir -p "/var/lib/sleep-log/$krel"
  install -m 0644 "$here"/modules/sleep-fallback/*.ko "/var/lib/sleep-log/$krel/"
fi
depmod -a "$krel"

echo "== [5/8] Nang cap mesa-tb375fc (va loi nhap nhay Google Maps 0144) =="
if compgen -G "$here/debs/mesa-tb375fc_*.deb" >/dev/null; then
  apt-mark unhold mesa-tb375fc 2>/dev/null || true
  dpkg -i "$here"/debs/mesa-tb375fc_*.deb
  apt-mark hold mesa-tb375fc || true
  ldconfig
fi

echo "== [6/8] Cai VA-API 4 codec (VP9/H.264/HEVC/AV1 + PR #15), loa 0 dB, Wi-Fi reload som =="
if [[ -f "$here/userspace/mt6897_vdec_drv_video.so" ]]; then
  install -D -m 0644 "$here/userspace/mt6897_vdec_drv_video.so" /usr/lib/aarch64-linux-gnu/dri/mt6897_vdec_drv_video.so
  ln -sf mt6897_vdec_drv_video.so /usr/lib/aarch64-linux-gnu/dri/panthor_drv_video.so
fi
if [[ -f "$here/stage/audio/HiFi.conf" && -d /usr/share/alsa/ucm2/conf.d/TB375FC ]]; then
  install -m 0644 "$here/stage/audio/HiFi.conf" /usr/share/alsa/ucm2/conf.d/TB375FC/HiFi.conf
fi
if [[ -f "$here/stage/audio/50-buntos-tb375fc-volume.conf" ]]; then
  install -D -m 0644 "$here/stage/audio/50-buntos-tb375fc-volume.conf" /etc/wireplumber/wireplumber.conf.d/50-buntos-tb375fc-volume.conf
fi
if [[ -f "$here/stage/wifi/wifi-boot-kick" && -d /usr/libexec/buntos ]]; then
  install -m 0755 "$here/stage/wifi/wifi-boot-kick" /usr/libexec/buntos/wifi-boot-kick
fi

echo "== [7/8] Cai Deep Sleep INFRA+26M+VCORE (~10-13 mA, tat memory scaling mac dinh) =="
install -D -m 0755 "$here/stage/deep-sleep/sleep-hook" /usr/lib/systemd/system-sleep/tb375fc-display-power
install -D -m 0755 "$here/stage/deep-sleep/release-power" /usr/local/libexec/tb375fc-release-power
install -D -m 0755 "$here/stage/deep-sleep/deep-sleep" /usr/local/libexec/tb375fc-deep-sleep
ln -sf /usr/local/libexec/tb375fc-deep-sleep /usr/lib/systemd/system-sleep/tb375fc-deep-sleep
install -D -m 0644 "$here/stage/deep-sleep/tb375fc-deep-sleep.service" /etc/systemd/system/tb375fc-deep-sleep.service
install -D -m 0644 "$here/stage/deep-sleep/tb375fc-release-power.service" /etc/systemd/system/tb375fc-release-power.service
mkdir -p /var/lib/deep-sleep
touch /var/lib/deep-sleep/infra
if [[ -f "$here/stage/deep-sleep/bt-after-wifi" ]]; then
  install -D -m 0755 "$here/stage/deep-sleep/bt-after-wifi" /usr/local/libexec/tb375fc-bt-after-wifi
  mkdir -p /etc/systemd/system/buntos-bluetooth.service.d
  printf '[Service]\nExecStartPre=/usr/local/libexec/tb375fc-bt-after-wifi\n' > /etc/systemd/system/buntos-bluetooth.service.d/after-wifi.conf
fi
sed -i 's/After=buntos-video.service/After=graphical.target display-manager.service/' /etc/systemd/system/tb375fc-release-power.service /etc/systemd/system/tb375fc-deep-sleep.service
systemctl daemon-reload
systemctl enable tb375fc-release-power.service tb375fc-deep-sleep.service 2>/dev/null || true

if command -v apt-get >/dev/null && ! dpkg -s systemd-timesyncd >/dev/null 2>&1; then
  echo "Cai systemd-timesyncd..."
  apt-get update -q && apt-get install -y --no-install-recommends systemd-timesyncd || \
    echo "LUU Y: khong cai duoc systemd-timesyncd (chua co mang?). Sau khi co mang chay: sudo apt install -y systemd-timesyncd"
fi

echo "== [8/8] Dat san goi tuy chon (TAT MAC DINH) vao $extras =="
rm -rf "$extras"
mkdir -p "$extras"
cp -a "$here/modules/fingerprint" "$here/modules/gps" "$here/modules/npu" "$extras/"
cp -a "$here/stage/fingerprint" "$here/stage/gps" "$here/stage/npu" "$extras/"
mkdir -p "$extras/bin"
cp -a "$here/userspace/fppass" "$here/userspace/pam_tb375fc_fp.so" "$extras/bin/" 2>/dev/null || true
cp -a "$here"/install-fingerprint.sh "$here"/install-gps.sh "$here"/install-npu.sh "$extras/"
echo "$krel" > "$extras/kernel-release.txt"
chmod 755 "$extras"/install-*.sh

sync
echo "=================================================================="
echo "XONG buoc cai tren may bang! Ban sao luu o: $bak"
echo "Cac tuy chon (Van tay, GPS, NPU) nam san o: $extras (CHUA BAT)"
echo "BUOC TIEP THEO: Tat han may bang, dung SP Flash Tool flash RIENG"
echo "file boot_b-k22-64M.img vao phan vung boot_b roi bat may len!"
echo "=================================================================="
