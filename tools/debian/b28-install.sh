#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Install or undo b28-upgrade (Auto-rotate SCP accel, PR #54 battery sleep, GPU soft ceiling, PanVK launcher)
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
krel="7.3.7-tb375fc"
mod_dst="/usr/lib/modules/$krel/kernel/drivers/iio/light/tb375fc_scp.ko"
modconf="/usr/lib/modprobe.d/tb375fc-scp.conf"
cs_dst="/usr/libexec/buntos/charge-sleep"
tuned_base="/etc/tuned/profiles"
panvk_bin="/usr/local/bin/panvk-run"
bak="/root/b28-backup"

if [ "${1:-}" = "undo" ]; then
  [ -d "$bak" ] || { echo "No backup found at $bak"; exit 1; }
  [ -f "$bak/tb375fc_scp.ko" ] && install -D -m 0644 "$bak/tb375fc_scp.ko" "$mod_dst"
  [ -f "$bak/tb375fc-scp.conf" ] && install -D -m 0644 "$bak/tb375fc-scp.conf" "$modconf"
  [ -f "$bak/charge-sleep" ] && install -D -m 0755 "$bak/charge-sleep" "$cs_dst"
  for p in tb375fc-powersave tb375fc-balanced tb375fc-performance; do
    [ -f "$bak/$p.tuned.conf" ] && install -D -m 0644 "$bak/$p.tuned.conf" "$tuned_base/$p/tuned.conf"
  done
  rm -f "$panvk_bin"
  depmod -a "$krel"
  systemctl restart tuned.service tuned-ppd.service || true
  echo "XONG: da hoan tac b28-upgrade (reboot de nap lai module cu)."
  exit 0
fi

[ "$(uname -r)" = "$krel" ] || { echo "SAI kernel: $(uname -r) != $krel"; exit 1; }
[ -f "$here/tb375fc_scp.ko" ] || { echo "Thieu tb375fc_scp.ko"; exit 1; }
[ -f "$here/charge-sleep" ] || { echo "Thieu charge-sleep"; exit 1; }

vm=$(modinfo -F vermagic "$here/tb375fc_scp.ko")
case "$vm" in
  "$krel "*) ;;
  *) echo "SAI vermagic: $vm"; exit 1 ;;
esac

# Save original files once
if [ ! -d "$bak" ]; then
  mkdir -p "$bak"
  [ -f "$mod_dst" ] && cp -a "$mod_dst" "$bak/tb375fc_scp.ko"
  [ -f "$modconf" ] && cp -a "$modconf" "$bak/tb375fc-scp.conf"
  [ -f "$cs_dst" ] && cp -a "$cs_dst" "$bak/charge-sleep"
  for p in tb375fc-powersave tb375fc-balanced tb375fc-performance; do
    [ -f "$tuned_base/$p/tuned.conf" ] && cp -a "$tuned_base/$p/tuned.conf" "$bak/$p.tuned.conf"
  done
fi

# 1. Install tb375fc_scp.ko v2 (light + icm4n607 accelerometer) + modprobe conf
install -D -m 0644 "$here/tb375fc_scp.ko" "$mod_dst"
cat > "$modconf" <<'EOF'
# TB375FC SCP sensor hub: ambient light + accelerometer (auto-rotate)
options tb375fc_scp stage=3 poll_ms=500 accel_period_ms=200
EOF
depmod -a "$krel"

# 2. Install charge-sleep v2 (PR #54 battery safety + KDE backlight + COM9 fix)
install -D -m 0755 "$here/charge-sleep" "$cs_dst"
python3 -m py_compile "$cs_dst"

# 3. Update tuned profiles with Panthor GPU soft frequency ceiling (patch 0203)
cat > "$tuned_base/tb375fc-powersave/tuned.conf" <<'EOF'
[main]
summary=TB375FC power saver: cap CPU 1.8-2.0 GHz and GPU soft ceiling 450 MHz

[sysfs]
/sys/devices/system/cpu/cpufreq/policy0/scaling_governor=schedutil
/sys/devices/system/cpu/cpufreq/policy4/scaling_governor=schedutil
/sys/devices/system/cpu/cpufreq/policy7/scaling_governor=schedutil
/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq=1800000
/sys/devices/system/cpu/cpufreq/policy4/scaling_max_freq=2000000
/sys/devices/system/cpu/cpufreq/policy7/scaling_max_freq=2000000
/sys/module/panthor/parameters/soft_max_mhz=450
EOF

cat > "$tuned_base/tb375fc-balanced/tuned.conf" <<'EOF'
[main]
summary=TB375FC balanced: full CPU range, GPU soft ceiling 542 MHz (lifts on load)

[sysfs]
/sys/devices/system/cpu/cpufreq/policy0/scaling_governor=schedutil
/sys/devices/system/cpu/cpufreq/policy4/scaling_governor=schedutil
/sys/devices/system/cpu/cpufreq/policy7/scaling_governor=schedutil
/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq=2200000
/sys/devices/system/cpu/cpufreq/policy4/scaling_max_freq=3200000
/sys/devices/system/cpu/cpufreq/policy7/scaling_max_freq=3350000
/sys/module/panthor/parameters/soft_max_mhz=542
EOF

cat > "$tuned_base/tb375fc-performance/tuned.conf" <<'EOF'
[main]
summary=TB375FC performance: full CPU/GPU range (unthrottled)

[sysfs]
/sys/devices/system/cpu/cpufreq/policy0/scaling_governor=schedutil
/sys/devices/system/cpu/cpufreq/policy4/scaling_governor=schedutil
/sys/devices/system/cpu/cpufreq/policy7/scaling_governor=schedutil
/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq=2200000
/sys/devices/system/cpu/cpufreq/policy4/scaling_max_freq=3200000
/sys/devices/system/cpu/cpufreq/policy7/scaling_max_freq=3350000
/sys/devices/system/cpu/cpufreq/policy4/scaling_min_freq=1800000
/sys/devices/system/cpu/cpufreq/policy7/scaling_min_freq=1800000
/sys/module/panthor/parameters/soft_max_mhz=0
EOF

systemctl restart tuned.service tuned-ppd.service

# 4. Install panvk-run wrapper for per-app Vulkan 1.4 on Mali-G615
cat > "$panvk_bin" <<'EOF'
#!/bin/sh
# Run a Vulkan application using Mali-G615 PanVK without enabling it globally for the desktop
export PAN_I_WANT_A_BROKEN_VULKAN_DRIVER=1
export VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/panfrost_icd.aarch64-tb375fc.json
exec "$@"
EOF
chmod 0755 "$panvk_bin"

sync
echo "XONG: da cai b28-upgrade. Khoi dong lai (reboot) de nap tb375fc_scp.ko moi."
