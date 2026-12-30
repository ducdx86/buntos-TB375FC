#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Opt-in NPU/APU module staging/loader for TB375FC kernel k22.
set -euo pipefail
[[ "$(id -u)" -eq 0 ]] || { echo "Hay chay voi sudo!" >&2; exit 1; }
extras="/opt/tb375fc-k22-extras"
krel=$(cat "$extras/kernel-release.txt")
[[ "$(uname -r)" == "$krel" ]] || { echo "Hay boot vao kernel $krel truoc!" >&2; exit 1; }
mkdir -p "/lib/modules/$krel/extra/npu"
install -m 0644 "$extras"/npu/*.ko "/lib/modules/$krel/extra/npu/"
depmod -a "$krel"
echo "XONG: da cai module NPU vao /lib/modules/$krel/extra/npu/ (chua tu dong load)."
echo "Thu load thu cong: sudo modprobe apuwarm && sudo modprobe mtk_apu"
echo "Luu y: can thu vien AI goc tu Android slot A neu muon chay model AI ($extras/npu/user)."
