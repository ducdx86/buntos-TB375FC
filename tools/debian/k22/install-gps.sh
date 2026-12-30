#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Opt-in GPS module staging/loader for TB375FC kernel k22.
set -euo pipefail
[[ "$(id -u)" -eq 0 ]] || { echo "Hay chay voi sudo!" >&2; exit 1; }
extras="/opt/tb375fc-k22-extras"
krel=$(cat "$extras/kernel-release.txt")
[[ "$(uname -r)" == "$krel" ]] || { echo "Hay boot vao kernel $krel truoc!" >&2; exit 1; }
mkdir -p "/lib/modules/$krel/extra/gps"
install -m 0644 "$extras"/gps/*.ko "/lib/modules/$krel/extra/gps/"
depmod -a "$krel"
echo "XONG: da cai module GPS vao /lib/modules/$krel/extra/gps/ (chua tu dong load)."
echo "Thu load thu cong: sudo modprobe tb375fc_gps_hw && sudo modprobe mtk_gps_dl"
echo "Luu y: can trich libmnl.so tu Android slot A neu muon chay gps user harness ($extras/gps/user)."
