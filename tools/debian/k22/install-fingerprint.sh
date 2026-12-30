#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Opt-in Goodix GF3956 fingerprint setup for TB375FC Debian 13 KDE (GDM3 + KDE lock screen).
# Extracts proprietary blobs strictly locally from this tablet's own Android slot A partitions.
# Usage: sudo bash install-fingerprint.sh [install|uninstall]
set -euo pipefail
[[ "$(id -u)" -eq 0 ]] || { echo "Hay chay voi sudo!" >&2; exit 1; }
extras="/opt/tb375fc-k22-extras"
krel=$(cat "$extras/kernel-release.txt")
P=/var/lib/tb375fc-fp
R=$P/root
L=/usr/local/libexec/tb375fc-fp
PAM_SO="/usr/lib/aarch64-linux-gnu/security/pam_tb375fc_fp.so"

if [[ "${1:-install}" == "uninstall" ]]; then
  systemctl disable --now tb375fc-fp.service tb375fc-teei.service 2>/dev/null || true
  for pam in /etc/pam.d/gdm-password /etc/pam.d/kde; do
    if [[ -f "$P/backup-$(basename "$pam")" ]]; then
      cp -a "$P/backup-$(basename "$pam")" "$pam"
    fi
  done
  rm -f "$PAM_SO" /usr/local/bin/tb375fc-fp /usr/bin/tb375fc-fp
  echo "Da tat va go PAM van tay. Dang nhap mat khau binh thuong."
  exit 0
fi

[[ "$(uname -r)" == "$krel" ]] || { echo "Hay boot vao kernel $krel truoc khi bat van tay (hien tai: $(uname -r))" >&2; exit 1; }
command -v fsck.erofs >/dev/null || apt-get install -y --no-install-recommends erofs-utils gcc libc6-dev python3

mkdir -p "$P/modules/$krel" "$L" /etc/sysusers.d
echo 'u tb375fc-fp - "Fingerprint reader" /nonexistent' > /etc/sysusers.d/tb375fc-fp.conf
systemd-sysusers /etc/sysusers.d/tb375fc-fp.conf

if [[ ! -d "$R/vendor" ]]; then
  echo "== Dang doc metadata phan vung Android 'super' de tim vendor_a =="
  tmp=$(mktemp -d)
  trap 'rm -rf "$tmp"' EXIT
  dd if=/dev/disk/by-partlabel/vendor_boot_a of="$tmp/vendor_boot_a.img" bs=1M status=none
  python3 - "$tmp" <<'PY'
import struct, subprocess, sys
tmp = sys.argv[1]
super_path = "/dev/disk/by-partlabel/super"
with open(super_path, "rb") as f:
    f.seek(0x3000)
    hdr = f.read(256)
    magic = struct.unpack_from("<I", hdr, 0)[0]
    if magic != 0x414C5030:
        raise SystemExit(f"LP metadata magic mismatch: {hex(magic)}")
    hdr_size = struct.unpack_from("<I", hdr, 8)[0]
    part_off, part_num, part_sz = struct.unpack_from("<III", hdr, 80)
    ext_off, ext_num, ext_sz = struct.unpack_from("<III", hdr, 92)
    base = 0x3000 + hdr_size
    found = None
    for i in range(part_num):
        f.seek(base + part_off + i * part_sz)
        ent = f.read(part_sz)
        name = ent[:36].split(b"\x00", 1)[0].decode("ascii", "ignore")
        first_ext, num_ext = struct.unpack_from("<II", ent, 40)
        if name == "vendor_a" and num_ext == 1:
            f.seek(base + ext_off + first_ext * ext_sz)
            e = f.read(ext_sz)
            num_sectors, target_type, target_data = struct.unpack_from("<QIQ", e, 0)
            if target_type == 0:
                found = (target_data, num_sectors)
                break
    if not found:
        raise SystemExit("Khong tim thay vendor_a don-extent trong super! Hay kiem tra layout Android.")
    start_sec, count_sec = found
    print(f"Tim thay vendor_a: start={start_sec} count={count_sec} sectors")
    subprocess.check_call(["dd", f"if={super_path}", f"of={tmp}/vendor.img", f"skip={start_sec}", f"count={count_sec}", "bs=512", "status=none"])
PY
  mkdir -p "$tmp/vendor" "$tmp/bionic"
  fsck.erofs -d1 --no-preserve --extract="$tmp/vendor" "$tmp/vendor.img" >/dev/null
  python3 -I "$extras/fingerprint/runtime/vendor_boot.py" "$tmp/vendor_boot_a.img" "$tmp/bionic"
  mkdir -p "$R/vendor" "$R/system/lib64" "$R/system/bin"
  cp -a "$tmp/vendor/." "$R/vendor/"
  cp -a "$tmp/bionic/." "$R/system/"
  mkdir -p "$R/data/vendor/thh/"{system,tee_0{0..9},tee_0{A..F},tee/tas,ta,tee_log} \
           "$R/data/vendor/key_provisioning" "$R/data/vendor_de/0/fpdata" "$R/data/gf_data"
fi

echo "== Bien dich cuc bo fphal/shim voi Bionic cua may =="
make -C "$extras/fingerprint/user" CC=gcc BIONIC="$R/system/lib64"
install -m 0755 "$extras/fingerprint/user"/*.so "$R/system/lib64/"
install -m 0755 "$extras/fingerprint/user/fphal" "$R/vendor/bin/fphal"

echo "== Cai 5 module kernel + dich vu fpd/teei + PAM cho GDM3 & KDE =="
install -m 0644 "$extras"/fingerprint/*.ko "$P/modules/$krel/"
install -m 0755 "$extras/fingerprint/host/"{setup,teei,fpd,uninstall,tb375fc-fp} "$L/"
install -m 0755 "$extras/bin/fppass" "$L/fppass"
install -m 0644 "$extras/fingerprint/host/password.pam" /etc/pam.d/tb375fc-fp
install -m 0644 "$extras/fingerprint/host/"*.service /etc/systemd/system/
install -m 0755 "$extras/fingerprint/host/sleep" /usr/lib/systemd/system-sleep/tb375fc-fp
ln -sf "$L/tb375fc-fp" /usr/local/bin/tb375fc-fp
install -D -m 0644 "$extras/bin/pam_tb375fc_fp.so" "$PAM_SO"

for pam in /etc/pam.d/gdm-password /etc/pam.d/kde; do
  if [[ -f "$pam" ]]; then
    [[ -f "$P/backup-$(basename "$pam")" ]] || cp -a "$pam" "$P/backup-$(basename "$pam")"
    if ! grep -q "pam_tb375fc_fp.so" "$pam"; then
      sed -i '1a auth sufficient pam_tb375fc_fp.so' "$pam"
    fi
  fi
done

systemctl daemon-reload
systemctl enable --now tb375fc-teei.service tb375fc-fp.service
echo "XONG! Chay lenh sau de dang ky ngon tay cho tai khoan huynhduc:"
echo "  sudo tb375fc-fp enroll huynhduc"
echo "Neu muon tat/go: sudo bash $extras/install-fingerprint.sh uninstall"
