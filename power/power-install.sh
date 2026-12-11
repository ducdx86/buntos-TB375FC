#!/bin/sh
# TB375FC power profiles via tuned + tuned-ppd (replaces power-profiles-daemon).
#   sudo sh power-install.sh          install
#   sudo sh power-install.sh status   show the active mode and CPU limits
#   sudo sh power-install.sh undo     remove tuned, put power-profiles-daemon back
set -e
here=$(cd "$(dirname "$0")" && pwd)
bak=/root/power-backup
[ "$(id -u)" = 0 ] || { echo "Chay voi sudo"; exit 1; }
show() {
	for p in 0 4 7; do
		d=/sys/devices/system/cpu/cpufreq/policy$p
		echo "policy$p: $(cat $d/scaling_governor) min $(cat $d/scaling_min_freq) max $(cat $d/scaling_max_freq) now $(cat $d/scaling_cur_freq)"
	done
	powerprofilesctl get 2>/dev/null || true
	tuned-adm active 2>/dev/null || true
}
case "${1:-install}" in
install)
	mkdir -p $bak
	[ -f /etc/tuned/ppd.conf ] && [ ! -f $bak/ppd.conf ] && cp /etc/tuned/ppd.conf $bak/ppd.conf || true
	apt-get update
	apt-get install -y tuned tuned-ppd
	mkdir -p /etc/tuned/profiles
	for d in "$here"/profiles/*; do rm -rf /etc/tuned/profiles/$(basename "$d"); cp -r "$d" /etc/tuned/profiles/; done
	[ -f /etc/tuned/ppd.conf ] && cp /etc/tuned/ppd.conf $bak/ppd.conf.dist
	cp "$here/ppd.conf" /etc/tuned/ppd.conf
	systemctl enable tuned tuned-ppd
	systemctl restart tuned
	systemctl restart tuned-ppd
	sleep 2
	powerprofilesctl set balanced
	echo "== Da cai. Kiem tra:"; show
	echo "Dang xuat roi dang nhap lai de KDE/GNOME nhan thanh truot che do pin."
	;;
status) show ;;
undo)
	systemctl disable --now tuned-ppd tuned 2>/dev/null || true
	apt-get purge -y tuned-ppd tuned
	rm -rf /etc/tuned/profiles/tb375fc-powersave /etc/tuned/profiles/tb375fc-balanced /etc/tuned/profiles/tb375fc-performance
	apt-get install -y power-profiles-daemon
	systemctl enable --now power-profiles-daemon
	for p in 0 4 7; do
		d=/sys/devices/system/cpu/cpufreq/policy$p
		cat $d/cpuinfo_max_freq > $d/scaling_max_freq; cat $d/cpuinfo_min_freq > $d/scaling_min_freq
	done
	echo "== Da go, ve power-profiles-daemon:"; show
	;;
*) echo "dung: sh power-install.sh [install|status|undo]"; exit 2 ;;
esac
