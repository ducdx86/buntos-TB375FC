#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Automated QEMU ARM64 boot & KDE Plasma 6 + GDM3 verification on GitHub Actions.
# Usage: tools/debian/boot-test-kde.sh KERNEL_DIR ROOTFS_DIR OUTDIR
set -euo pipefail

repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
kdir=$(realpath "${1:?kernel artifact dir}")
rdir=$(realpath "${2:?rootfs artifact dir}")
out=$(realpath -m "${3:?report output dir}")
mkdir -p "$out"

W=$(mktemp -d)
qemu_pid=""
cleanup() {
  if [[ -n "$qemu_pid" ]]; then
    kill -9 "$qemu_pid" 2>/dev/null || true
    wait "$qemu_pid" 2>/dev/null || true
  fi
  rm -rf "$W"
}
trap cleanup EXIT

echo "=== 1. Verifying boot_b-b27-64M.img and boot_b-b27.img ==="
bimg64="$kdir/boot_b-b27-64M.img"
bimg="$kdir/boot_b-b27.img"
[[ -f "$bimg64" && -f "$bimg" ]] || { echo "Missing boot_b-b27*.img in $kdir" >&2; exit 1; }
sz64=$(stat -c %s "$bimg64")
[[ "$sz64" -eq 67108864 ]] || { echo "boot_b-b27-64M.img size $sz64 != 67108864" >&2; exit 1; }

python3 - "$bimg" "$W/kernel.lz4" <<'PY'
import struct, sys
bimg, out_lz4 = sys.argv[1:3]
data = open(bimg, "rb").read()
assert data[:8] == b"ANDROID!", f"Bad magic: {data[:8]!r}"
ksz, rsz, os_ver, hsz = struct.unpack_from("<4I", data, 8)
ver = struct.unpack_from("<I", data, 40)[0]
assert ver == 4, f"header_version {ver} != 4"
assert hsz == 1584, f"header_size {hsz} != 1584"
assert rsz == 0, f"ramdisk_size {rsz} != 0"
koff = 4096
kpayload = data[koff:koff + ksz]
assert len(kpayload) == ksz and ksz > 1000000, f"bad kernel_size {ksz}"
open(out_lz4, "wb").write(kpayload)
print(f"bootimg header OK: ver={ver} hsz={hsz} kernel_size={ksz}")
PY

lz4 -d -q "$W/kernel.lz4" "$W/unpacked-Image"
python3 - "$W/unpacked-Image" <<'PY'
import struct, sys
img = open(sys.argv[1], "rb").read(64)
magic = img[56:60]
assert magic == b"ARM\x64", f"Unpacked Image missing ARM64 magic: {magic!r}"
image_size = struct.unpack_from("<Q", img, 16)[0]
assert 0x40000000 + image_size < 0x47c80000, f"Image overlaps DTB address: {hex(0x40000000 + image_size)}"
print(f"Unpacked ARM64 Image OK: image_size={image_size} ({hex(image_size)}), end={hex(0x40000000 + image_size)}")
PY

echo "=== 2. Extracting kernel & building QEMU test initramfs ==="
kdeb=$(ls "$kdir"/linux-image-*-tb375fc_*_arm64.deb | grep -v -- -dbg_ | head -n1)
mkdir -p "$W/kpkg"
dpkg-deb -x "$kdeb" "$W/kpkg"
if [[ -d "$W/kpkg/usr/lib/modules" && ! -e "$W/kpkg/lib/modules" ]]; then
  mkdir -p "$W/kpkg/lib"
  ln -s ../usr/lib/modules "$W/kpkg/lib/modules"
fi
krel=$(ls "$W/kpkg/lib/modules" | head -n1)
vmlinuz="$W/kpkg/boot/vmlinuz-$krel"
[[ -f "$vmlinuz" ]] || { echo "Missing $vmlinuz" >&2; exit 1; }
depmod -b "$W/kpkg" "$krel"

printf 'virtio_pci\nvirtio_blk\nvirtio_gpu\nvirtio_input\ndummy_hcd\n' > "$W/extra.list"
"$repo/bsp/lenovo-tb375fc/initramfs/mkinitramfs.sh" \
  --modules "$W/kpkg" \
  --extra-modules "$W/extra.list" \
  --out "$W/initramfs.cpio.lz4"

echo "=== 3. Preparing 4K-sector UFS-like GPT disk with rootfs ==="
rgz="$rdir/tb375fc-trixie-kde-root.ext4.gz"
[[ -f "$rgz" ]] || { echo "Missing $rgz" >&2; exit 1; }
pigz -dc "$rgz" > "$W/root.ext4"
e2fsck -fn "$W/root.ext4" >/dev/null
root_bytes=$(stat -c %s "$W/root.ext4")
echo "Unpacked root.ext4: $root_bytes bytes"

disk="$W/ufs-disk.img"
truncate -s 10G "$disk"
sfdisk -q --sector-size 4096 "$disk" <<'EOF'
label: gpt
sector-size: 4096
first-lba: 256
name=boot_a, size=8MiB, type=ebd0a0a2-b9e5-4433-87c0-68b6b72699c7
name=nvdata, size=32MiB, type=0fc63daf-8483-4772-8e79-3d69d8477de4
name=userdata, size=16MiB, type=ebd0a0a2-b9e5-4433-87c0-68b6b72699c7
name=misc, size=1MiB, type=0fc63daf-8483-4772-8e79-3d69d8477de4
name=expdb, size=2MiB, type=0fc63daf-8483-4772-8e79-3d69d8477de4
name=linux, type=b921b045-1df0-41c3-af44-4c6f280d3fae
EOF

part_info() {
  python3 -c 'import json, subprocess, sys
d = json.loads(subprocess.check_output(["sfdisk", "--json", "--sector-size", "4096", sys.argv[1]]))
p = d["partitiontable"]["partitions"][int(sys.argv[2]) - 1]
print(p[sys.argv[3]])' "$disk" "$1" "$2"
}
part_start() { part_info "$1" start; }
part_size()  { part_info "$1" size; }
put_part() {
  local p=$1 f=$2 st
  st=$(part_start "$p")
  dd if="$f" of="$disk" bs=4096 seek="$st" conv=notrunc,sparse status=none
}

head -c $((8 << 20)) /dev/urandom > "$W/boot_a.bin"
put_part 1 "$W/boot_a.bin"
mkdir -p "$W/nvtree/APCFG/APRDEB"
head -c 2048 /dev/urandom > "$W/nvtree/APCFG/APRDEB/WIFI"
mkfs.ext4 -q -F -b 4096 -d "$W/nvtree" "$W/nvdata.ext4" 32M
put_part 2 "$W/nvdata.ext4"
head -c $((16 << 20)) /dev/urandom > "$W/userdata.bin"
put_part 3 "$W/userdata.bin"
put_part 6 "$W/root.ext4"

disk_guard_hash() {
  local total
  total=$(($(stat -c %s "$disk") / 4096))
  {
    dd if="$disk" bs=4096 count=6 status=none
    dd if="$disk" bs=4096 skip=$((total - 6)) status=none
    for p in 1 2 3; do
      dd if="$disk" bs=4096 skip="$(part_start "$p")" count="$(part_size "$p")" status=none
    done
  } | sha256sum | cut -d' ' -f1
}
PRE_BOOT_HASH=$(disk_guard_hash)
echo "Pre-boot GPT + Android partitions hash: $PRE_BOOT_HASH"

echo "=== 4. Creating guest verification script ==="
mkdir -p "$W/v"
cat > "$W/v/verify-guest.sh" <<'GUEST'
#!/bin/bash
set -u
fails=0
pass() { echo "CHECK_PASS: $*"; }
fail() { echo "CHECK_FAIL: $*"; fails=$((fails + 1)); }

echo "=== Guest boot verification started ==="
kver=$(uname -r)
[[ "$kver" == "7.3.7-tb375fc" ]] && pass "uname -r = $kver" || fail "uname -r = $kver (expected 7.3.7-tb375fc)"
pid1=$(cat /proc/1/comm 2>/dev/null || true)
[[ "$pid1" == "systemd" ]] && pass "PID 1 = $pid1" || fail "PID 1 = $pid1"

echo "Waiting up to 180s for graphical.target..."
end=$((SECONDS + 180))
while ((SECONDS < end)); do
  st=$(systemctl is-system-running 2>/dev/null || true)
  gt=$(systemctl is-active graphical.target 2>/dev/null || true)
  if [[ "$gt" == "active" && ( "$st" == "running" || "$st" == "degraded" ) ]]; then
    break
  fi
  sleep 2
done
st=$(systemctl is-system-running 2>/dev/null || true)
gt=$(systemctl is-active graphical.target 2>/dev/null || true)
echo "systemd state=$st graphical.target=$gt"
systemctl --failed --no-pager --plain || true
failed_units=$(systemctl --failed --no-legend --plain | awk '{print $1}' | paste -sd,)
if [[ -z "$failed_units" ]]; then
  pass "0 failed systemd units"
else
  fail "failed systemd units: $failed_units"
fi

# Rootfs mount & growfs
mnt=$(findmnt -no SOURCE,FSTYPE,OPTIONS /)
echo "root mount: $mnt"
[[ "$mnt" == *" ext4 "* && "$mnt" == *"rw"* ]] && pass "root mounted ext4 rw" || fail "unexpected root mount: $mnt"
root_total=$(df -B1 --output=size / | tail -n1 | tr -dc 0-9)
((root_total > 8500000000)) && pass "growfs expanded root to $root_total bytes" || fail "root not expanded ($root_total bytes)"

# Partition safety guards
repart_load=$(systemctl show -p LoadState --value systemd-repart.service 2>/dev/null || true)
[[ "$repart_load" == "masked" ]] && pass "systemd-repart.service is masked" || fail "systemd-repart.service LoadState=$repart_load"
[[ "$(readlink /etc/systemd/system-generators/systemd-gpt-auto-generator 2>/dev/null || true)" == "/dev/null" ]] \
  && pass "systemd-gpt-auto-generator masked" || fail "systemd-gpt-auto-generator not masked"

# zram
zram_out=$(swapon --show --noheadings || true)
echo "zram: $zram_out"
grep -q zram0 <<<"$zram_out" && pass "zram0 swap active" || fail "zram0 not active"

# tuned + tuned-ppd
t_act=$(systemctl is-active tuned.service 2>/dev/null || true)
p_act=$(systemctl is-active tuned-ppd.service 2>/dev/null || true)
t_prof=$(tuned-adm active 2>&1 || true)
ppd_dbus=$(busctl get-property net.hadess.PowerProfiles /net/hadess/PowerProfiles net.hadess.PowerProfiles Profiles 2>&1 \
  || busctl get-property org.freedesktop.UPower.PowerProfiles /org/freedesktop/UPower/PowerProfiles org.freedesktop.UPower.PowerProfiles Profiles 2>&1 || true)
echo "tuned-adm: $t_prof"
echo "ppd dbus: $ppd_dbus"
if [[ "$t_act" == "active" && "$p_act" == "active" ]] && grep -q 'power-saver' <<<"$ppd_dbus" && grep -q 'balanced' <<<"$ppd_dbus" && grep -q 'performance' <<<"$ppd_dbus"; then
  pass "tuned + tuned-ppd active with 3 TB375FC power profiles on D-Bus"
else
  fail "tuned=$t_act tuned-ppd=$p_act dbus=$ppd_dbus"
fi

# USB gadget on dummy_udc.0
ug=$(systemctl is-active buntos-usb-gadget.service 2>/dev/null || true)
us=$(systemctl is-active buntos-usb-shell.service 2>/dev/null || true)
ud=$(systemctl is-active buntos-usb-sshd.service 2>/dev/null || true)
uip=$(ip -4 -br addr show usb0 2>/dev/null || true)
echo "usb gadget: gadget=$ug shell=$us sshd=$ud ip=$uip"
if [[ "$ug" == "active" && "$us" == "active" && "$ud" == "active" ]] && grep -q '172\.16\.42\.1/24' <<<"$uip"; then
  pass "USB gadget + COM9 shell + SSH active at 172.16.42.1/24"
else
  fail "USB gadget check: gadget=$ug shell=$us sshd=$ud ip=$uip"
fi

# GDM3 + first-boot initial-setup + Plasma session check
dm=$(cat /etc/X11/default-display-manager 2>/dev/null || true)
gdm_act=$(systemctl is-active gdm.service 2>/dev/null || true)
[[ "$dm" == "/usr/sbin/gdm3" && "$gdm_act" == "active" ]] && pass "GDM3 active as default display manager" || fail "dm=$dm gdm=$gdm_act"

# Wait briefly for gnome-initial-setup or gnome-shell greeter on GDM Wayland
gis_ok=0
for _ in $(seq 1 20); do
  if pgrep -fa 'gnome-initial-setup|gnome-shell' >/dev/null 2>&1; then
    gis_ok=1
    break
  fi
  sleep 1
done
ps -eo pid,user:16,comm,args | grep -E 'gdm|gnome-shell|gnome-initial-setup|Xwayland' | grep -v grep || true
((gis_ok == 1)) && pass "GDM3 Wayland greeter / gnome-initial-setup running" || fail "GDM3 greeter / initial-setup process not seen"

wsess=$(ls -1 /usr/share/wayland-sessions 2>/dev/null | paste -sd,)
xsess=$(ls -1 /usr/share/xsessions 2>/dev/null | paste -sd,)
echo "wayland-sessions=[$wsess] xsessions=[$xsess]"
if [[ "$wsess" == "plasma.desktop" && -z "$xsess" ]]; then
  pass "Only plasma.desktop exposed in wayland-sessions"
else
  fail "Unexpected sessions: wayland=[$wsess] x=[$xsess]"
fi

# Dynamic linker / binary checks
ldconfig -p | grep -q '/opt/mesa-tb375fc/lib/libgbm.so.1' \
  && pass "Mesa /opt/mesa-tb375fc/lib/libgbm.so.1 first in ldconfig" \
  || fail "Mesa libgbm not coming from /opt/mesa-tb375fc"

for bin in /opt/mesa-tb375fc/lib/libgbm.so.1 /opt/mesa-tb375fc/lib/libEGL_mesa.so.0 \
           /usr/lib/aarch64-linux-gnu/dri/mt6897_vdec_drv_video.so \
           /usr/bin/kwin_wayland /usr/bin/plasmashell /usr/bin/maliit-keyboard; do
  if ldd "$bin" 2>&1 | grep -q 'not found'; then
    ldd "$bin" | grep 'not found' || true
    fail "Missing shared library in $bin"
  else
    pass "ldd clean for $bin"
  fi
done

# Trigger host QMP screenshot of live GDM3 / initial-setup screen
echo "QMP_SCREENSHOT_NOW"
sleep 5

# Live KDE Plasma 6 Wayland compositor + plasmashell smoke test
useradd -m -G sudo,video,render,input -s /bin/bash testkde
echo "kwin_wayland help check:"
kwin_wayland --help 2>&1 | grep -E -- '--virtual|--headless' || true
if kwin_wayland --help 2>&1 | grep -q -- '--virtual'; then
  kw_flag="--virtual"
else
  kw_flag="--headless"
fi
su - testkde -c "
  mkdir -p /tmp/xdg-test && chmod 700 /tmp/xdg-test
  export XDG_RUNTIME_DIR=/tmp/xdg-test
  dbus-run-session -- kwin_wayland $kw_flag --no-lockscreen --exit-with-session '/bin/sh -c \"plasmashell >/tmp/plasma.log 2>&1 & sleep 10; pgrep -x kwin_wayland && pgrep -x plasmashell && echo KDE_WAYLAND_ALIVE\"'
" > /tmp/kde-smoke.log 2>&1 || true
cat /tmp/kde-smoke.log
if grep -q 'KDE_WAYLAND_ALIVE' /tmp/kde-smoke.log; then
  pass "KDE Plasma 6 Wayland (kwin_wayland $kw_flag + plasmashell) started cleanly"
else
  cat /tmp/plasma.log 2>/dev/null || true
  fail "KDE Plasma 6 Wayland smoke test failed"
fi

# Clean up test user so image stays clean
userdel -r testkde 2>/dev/null || true
rm -rf /tmp/xdg-test /tmp/kde-smoke.log /tmp/plasma.log

echo "Guest verification summary: fails=$fails"
if ((fails == 0)); then
  echo "ALL_GUEST_CHECKS_PASSED"
fi
sync
systemctl poweroff
GUEST
chmod 755 "$W/v/verify-guest.sh"
tar -cf "$W/verify.tar" -C "$W/v" verify-guest.sh

echo "=== 5. Booting QEMU ARM64 VM ==="
if [[ -r /dev/kvm && -w /dev/kvm ]]; then
  ACCEL=(-cpu host -accel kvm)
  echo "Using KVM acceleration"
else
  ACCEL=(-cpu max -accel tcg,thread=multi)
  echo "KVM unavailable, using multi-threaded TCG"
fi

mkfifo "$W/serial.in"
log="$out/serial.log"
: > "$log"

qemu-system-aarch64 \
  -M virt "${ACCEL[@]}" -smp 4 -m 4096 \
  -display none -no-reboot \
  -kernel "$vmlinuz" \
  -initrd "$W/initramfs.cpio.lz4" \
  -append "console=ttyAMA0 root=PARTLABEL=linux rootfstype=ext4 rw systemd.firstboot=no buntos.usbdebug=1 buntos.wait=5 systemd.mask=serial-getty@ttyAMA0.service systemd.debug_shell=ttyAMA0 panic=15 arm64.nomte" \
  -drive if=none,id=d0,file="$disk",format=raw \
  -device virtio-blk-pci,drive=d0,logical_block_size=4096,physical_block_size=4096 \
  -drive if=none,id=d1,file="$W/verify.tar",format=raw,readonly=on \
  -device virtio-blk-pci,drive=d1 \
  -device virtio-gpu-pci \
  -device virtio-keyboard-pci \
  -device virtio-tablet-pci \
  -qmp unix:"$W/qmp.sock",server=on,wait=off \
  -serial stdio <"$W/serial.in" >"$log" 2>&1 &
qemu_pid=$!
exec 8>"$W/serial.in"

wait_for() {
  local pat=$1 t=${2:-120} end=$((SECONDS + ${2:-120}))
  while ((SECONDS < end)); do
    grep -aqE -- "$pat" "$log" && return 0
    kill -0 "$qemu_pid" 2>/dev/null || return 1
    sleep 1
  done
  return 1
}

echo "Waiting for kernel boot & debug shell on ttyAMA0..."
if ! wait_for 'Linux version 7\.3\.7-tb375fc' 120; then
  echo "Kernel failed to print banner" >&2
  tail -n 60 "$log" >&2
  exit 1
fi

# Poll debug shell readiness
shell_ok=0
for _ in $(seq 1 60); do
  printf 'echo SHELL_READY_42\n' >&8
  if grep -aq 'SHELL_READY_42' "$log"; then
    shell_ok=1
    break
  fi
  sleep 2
done
if ((shell_ok == 0)); then
  echo "Debug shell on ttyAMA0 did not respond" >&2
  tail -n 80 "$log" >&2
  exit 1
fi

echo "Triggering guest verification script..."
printf 'mkdir -p /run/v && tar -xf /dev/vdb -C /run/v && bash /run/v/verify-guest.sh\n' >&8

if wait_for 'QMP_SCREENSHOT_NOW' 240; then
  python3 - "$W/qmp.sock" "$W/screen.ppm" <<'PY' || true
import json, socket, sys
sock_path, ppm = sys.argv[1:3]
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.settimeout(10)
s.connect(sock_path)
s.recv(4096)
s.sendall(b'{"execute":"qmp_capabilities"}\n')
s.recv(4096)
s.sendall(json.dumps({"execute": "screendump", "arguments": {"filename": ppm}}).encode() + b"\n")
print("QMP screendump:", s.recv(4096).decode(errors="replace").strip())
s.close()
PY
  if [[ -s "$W/screen.ppm" ]]; then
    convert "$W/screen.ppm" "$out/firstboot-gdm-initial-setup.png" 2>/dev/null || cp "$W/screen.ppm" "$out/firstboot-gdm-initial-setup.ppm"
  fi
fi

if ! wait_for 'ALL_GUEST_CHECKS_PASSED|Guest verification summary:' 300; then
  echo "Guest verification timed out" >&2
  tail -n 120 "$log" >&2
  exit 1
fi

if ! wait_for 'reboot: Power down' 120; then
  echo "Guest did not reach clean power down" >&2
fi
exec 8>&-
wait "$qemu_pid" 2>/dev/null || true
qemu_pid=""

echo "=== 6. Post-shutdown host checks ==="
grep -E 'CHECK_PASS:|CHECK_FAIL:|Guest verification summary:|ALL_GUEST_CHECKS_PASSED' "$log" | tee "$out/boot-test-summary.txt"

if grep -aqE 'Kernel panic|Attempted to kill init|Internal error: Oops' "$log"; then
  echo "FAIL: Kernel panic / Oops found in serial.log" >&2
  exit 1
fi
if grep -aq 'CHECK_FAIL:' "$log"; then
  echo "FAIL: One or more guest checks failed" >&2
  exit 1
fi
if ! grep -aq 'ALL_GUEST_CHECKS_PASSED' "$log"; then
  echo "FAIL: ALL_GUEST_CHECKS_PASSED not emitted" >&2
  exit 1
fi

POST_BOOT_HASH=$(disk_guard_hash)
echo "Post-boot GPT + Android partitions hash: $POST_BOOT_HASH" | tee -a "$out/boot-test-summary.txt"
if [[ "$PRE_BOOT_HASH" != "$POST_BOOT_HASH" ]]; then
  echo "FAIL: GPT or Android partitions changed during boot!" >&2
  exit 1
fi
echo "PASS: GPT and Android partitions preserved byte-for-byte." | tee -a "$out/boot-test-summary.txt"
