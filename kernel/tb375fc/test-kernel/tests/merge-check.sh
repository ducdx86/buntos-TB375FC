#!/bin/bash
# SPDX-FileCopyrightText: 2026 buntOS contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 굽기 전 확인(설치기·복구 설계안 3.1절 (2), 2026-12-10): 빌드한 내장 트리와 기기에서 읽은 LK 트리를 커널과 같은
# 합치기 코드(tb375fc_merge_lk)로 합친다. 합칠 버퍼의 크기도 커널과 같게 이 내장 트리로 정한다.
# LK 트리는 기기의 /sys/firmware/buntos/lk_fdt(root만 읽기)를 떠 온 것이다. 안드로이드로 돌아간 뒤라면 안드로이드의
# /sys/firmware/fdt(root)도 LK가 넘긴 트리다. 기기 식별자가 있어 저장소에 넣지 않는다.
# 바뀐 곳(2026-12-11): 합치기가 LK 트리의 부팅 모드를 읽는다. 복구(2)·꺼진 채 충전(8·9)에서 LK가 비운 묶음은 꺼진다.
# 바뀐 곳(2026-12-11, 시험 dts에서 기기 값을 뺌): 내장 트리와 맞대지 않고 기대 트리와 맞댄다. 기대 트리는 보통 같은 부팅에서
# 뜬 /sys/firmware/fdt(그 기기가 지금 쓰는 합친 트리)다. 다른 줄이 없으면 새 커널도 이 기기에서 지금과 같은 트리로 켜진다.
# 빌드가 달라 dtc가 phandle 번호를 다르게 매긴 것은 같은 노드를 가리키면 같은 것으로 보고 그 수만 알린다.
# 기대 트리 자리에 -를 주면 합쳐지는지만 본다(처음 보는 기기). 합치지 못하면 그 커널은 그 기기에서 켜지지 않고 다시 켜진다.
# 퓨즈 사본은 값을 보이지 않고 같은지만 말한다.
# 사용법: tests/merge-check.sh [-o <합친 트리를 쓸 곳>] <내장 트리(build-test.sh의 test.dtb)> <lk_fdt 사본> <기대 트리|-> [커널 작업 트리]
#         (작업 트리 기본 ${BUNTOS_BUILD_DIR:-~/buntos-build}/tb375fc/linux-7.2.12-tb375fc, setup.c는 고치기 전 것이어야 한다)
#         -o의 파일에는 퓨즈 사본이 들어 있어 0600으로 쓴다. 저장소 밖에 둔다.
# 끝 코드: 0 같다(-면 합쳐진다), 1 합치지 못했다, 3 다르다, 2 준비 실패
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
tk=$(cd "$here/.." && pwd)
die() { echo "멈춤: $*" >&2; exit 2; }
usage="사용법: $0 [-o <합친 트리를 쓸 곳>] <내장 트리> <lk_fdt 사본> <기대 트리|-> [커널 작업 트리]"
out=
while getopts o: opt; do
	case $opt in
	o) out=$OPTARG ;;
	*) die "$usage" ;;
	esac
done
shift $((OPTIND - 1))
[[ $# -ge 3 && $# -le 4 ]] || die "$usage"
builtin=$1 lk=$2 expected=$3
T=${4:-${BUNTOS_BUILD_DIR:-$HOME/buntos-build}/tb375fc/linux-7.2.12-tb375fc}
[[ -f $builtin && -f $lk ]] || die "파일이 없다: $builtin, $lk"
[[ $expected == - || -f $expected ]] || die "기대 트리가 없다: $expected"
[[ -f $T/arch/arm64/kernel/setup.c && -d $T/scripts/dtc/libfdt ]] || die "커널 작업 트리가 없다: $T"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/k/arch/arm64/kernel"
cp "$T/arch/arm64/kernel/setup.c" "$T/arch/arm64/kernel/Makefile" "$work/k/arch/arm64/kernel/"
! grep -q tb375fc "$work/k/arch/arm64/kernel/setup.c" || die "작업 트리의 setup.c가 이미 고쳐져 있다. build.sh prepare로 되돌린다"
python3 -I "$tk/builtin-dtb.py" "$work/k" "$builtin" >/dev/null
# run.sh와 같은 자리를 뜬다: 내장 트리 선언부터 setup_machine_fdt 앞까지
awk '/^extern const char __tb375fc_dtb\[\];/ {on = 1} /^static void __init setup_machine_fdt\(/ {on = 0} on' \
	"$work/k/arch/arm64/kernel/setup.c" >"$work/extracted.c"
lf=$T/scripts/dtc/libfdt
cc -std=gnu11 -O1 -g -Wall -Wno-unused-function -Wno-unused-parameter -Wno-sign-compare \
	-fsanitize=address,undefined -fno-sanitize-recover=all -I "$work" -I "$here" -I "$lf" \
	"$here/lk-merge-test.c" "$lf"/fdt.c "$lf"/fdt_ro.c "$lf"/fdt_sw.c "$lf"/fdt_rw.c "$lf"/fdt_wip.c "$lf"/fdt_strerror.c \
	"$lf"/fdt_empty_tree.c -o "$work/merge-check"
# -o의 합친 트리에는 퓨즈 사본이 있다: 남이 읽지 못하게 만든다
args=("$builtin" "$lk" "$expected")
if [[ -n $out ]]; then
	{ : >"$out" && chmod 600 "$out"; } || die "쓸 수 없다: $out"
	args+=("$out")
fi
"$work/merge-check" "${args[@]}"
