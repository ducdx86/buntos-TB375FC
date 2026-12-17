# SPDX-FileCopyrightText: 2026 buntOS contributors
# SPDX-License-Identifier: GPL-3.0-or-later
# shellcheck shell=bash
#
# build-test.sh의 검사. build-test.sh가 source하고, tests/run.sh가 시험한다.
# 바뀐 곳(2026-12-11): 이름을 device-values.sh에서 build-checks.sh로 바꾸고 빌드 단계 검사(run_logged, image_has_build)를 더했다.
#
# 바뀐 곳(2026-12-11, 설치기·복구 설계안 3.1절): 시험 커널의 내장 트리에는 어느 기기의 값도 없어야 한다. 커널이 부팅 때
# LK 트리에서 옮겨 받는다(builtin-dtb.py의 tb375fc_merge_lk).
# fdt_device_values <dtb>: 남은 기기 값을 한 줄에 하나씩 낸다. 없으면 아무것도 내지 않는다.
# 보는 것(2026-12-10까지 gen_dts.py가 시험 dts에 적던 것): 퓨즈 사본(/chosen atag,devinfo), LK 예약 영역
# (/reserved-memory/mblock-*), 0이 아닌 connsys emi-addr, wifi memory-region, GPUEB 메모리. 노드 경로는 mt6897.dtsi의 것이다.
# connsys 노드가 없거나 emi-addr을 읽지 못하면 남은 것으로 낸다(모르면 멈추는 쪽).
fdt_device_values() {
	local dtb=$1
	local consys=/soc/consys@18001000 wifi=/soc/wifi@18000000 gpueb=/soc/gpueb@13c2fd1c
	fdtget -p "$dtb" /chosen 2>/dev/null | grep -x 'atag,devinfo' || true
	fdtget -l "$dtb" /reserved-memory 2>/dev/null | grep '^mblock-' || true
	[[ $(fdtget -t x "$dtb" "$consys" emi-addr 2>/dev/null) =~ ^0( 0)?$ ]] || echo "$consys emi-addr"
	fdtget -p "$dtb" "$wifi" 2>/dev/null | grep -x 'memory-region' | sed "s|^|$wifi |" || true
	fdtget -p "$dtb" "$gpueb" 2>/dev/null | grep -Ex 'gpueb_mem_(addr|size)' | sed "s|^|$gpueb |" || true
}

# fdt_merge_targets <dtb>: 합치기가 값을 넣을 노드 가운데 없는 것을 한 줄에 하나씩 낸다. 없는 노드가 있으면 커널이
# 합치지 못하고, 내장 트리에는 기기 값이 없으므로 그 커널은 기기에서 켜지지 않고 다시 켜진다(tb375fc_merged_fdt).
fdt_merge_targets() {
	local dtb=$1 want
	[[ $(fdtget -t s "$dtb" /memory@40000000 device_type 2>/dev/null) == memory ]] || echo "/memory@40000000 device_type"
	[[ $(fdtget "$dtb" /reserved-memory '#address-cells' 2>/dev/null) == 2 &&
		$(fdtget "$dtb" /reserved-memory '#size-cells' 2>/dev/null) == 2 ]] || echo "/reserved-memory #address-cells, #size-cells"
	fdtget -p "$dtb" /chosen >/dev/null 2>&1 || echo /chosen
	for want in /soc/consys@18001000:mediatek,mt6897-consys /soc/wifi@18000000:mediatek,mt6897-wifi \
		/soc/gpueb@13c2fd1c:mediatek,mt6897-gpufreq; do
		fdtget -t s "$dtb" "${want%%:*}" compatible 2>/dev/null | tr ' ' '\n' | grep -qx "${want#*:}" || echo "${want%%:*} compatible ${want#*:}"
	done
}

# 바뀐 곳(2026-12-11): build-test.sh는 make의 출력을 `make … | grep … | tail`로 걸러 보였다. 파이프의 종료 코드는 마지막
# 명령(tail)의 것이라 make가 실패해도 이어 갔고, #383 첫 빌드(912a2f2)는 setup.c가 컴파일되지 않았는데도 지난 빌드의
# Image로 boot.img를 쌌다. 그래서 오래 걸리는 단계는 출력을 기록 파일에 두고 종료 코드를 그대로 돌려주며, 거르는 일은 따로 한다.

# run_logged <기록 파일> <명령> [인자...]: 명령의 출력(표준 출력과 오류)을 기록 파일에 쓰고 명령의 종료 코드를 돌려준다.
# 실패하면 기록 끝 20줄을 표준 오류로 보인다
run_logged() {
	local log=$1 rc=0
	shift
	"$@" >"$log" 2>&1 || rc=$?
	if ((rc)); then
		echo "멈춤: ${1##*/} 실패(종료 코드 $rc). 기록 $log의 끝:" >&2
		tail -n 20 "$log" | sed 's/^/  /' >&2
	fi
	return "$rc"
}

# 합치기 코드가 Image에 있는지 볼 때 찾는 문구. builtin-dtb.py가 넣는 pr_warn의 앞부분이고, tests/run.sh가 넣은 코드에
# 이 문구가 있는지 본다(문구를 바꾸면 시험이 알린다)
image_code_marker='buntos: cannot boot: '

# image_has_build <Image> <내장 트리 dtb> <판 이름>: 방금 빌드한 Image인지 본다. 내장 트리(바이트 그대로), 합치기 코드의
# 문구, 이 판 이름의 "Linux version" 줄이 모두 있어야 한다. 빠진 것을 한 줄에 하나씩 내고 실패한다.
# arch/arm64/boot/Image는 누르지 않은 것이라 .rodata의 바이트가 그대로 들어 있다
image_has_build() {
	python3 -I - "$1" "$2" "$3" "$image_code_marker" <<'EOF'
import sys

image, dtb, release, marker = sys.argv[1:5]
try:
    with open(image, 'rb') as f:
        img = f.read()
    with open(dtb, 'rb') as f:
        tree = f.read()
except OSError as e:
    print(f'읽지 못함: {e.filename}')
    sys.exit(1)
want = [('내장 트리', tree), ('합치기 코드', marker.encode()),
        ('판 이름', b'Linux version ' + release.encode() + b' (' if release else b'')]
# 빈 값은 어디에나 "들어 있다". 빈 트리나 빈 판 이름으로 통과하지 않게 빈 값은 빠진 것으로 본다
missing = [name for name, data in want if not data or data not in img]
for name in missing:
    print(name)
sys.exit(1 if missing else 0)
EOF
}

# 바뀐 곳(2026-12-11): write_boot_info <boot.img> <판 이름> <프로필> <커밋>: 부트 이미지의 판 정보(boot.info)를 표준 출력에
# 낸다. 기기의 buntos-bootimg(bsp/lenovo-tb375fc/mkosi.extra/usr/sbin)가 읽는 약속이고, 키는 release·build·sha256·size가
# 꼭 있어야 한다. tests/run.sh가 이 출력을 buntos-bootimg install에 넣어 약속을 맞대 본다
write_boot_info() {
	local img=$1 release=$2
	echo "release=$release"
	echo "build=${release##*-}"
	echo "sha256=$(sha256sum <"$img" | cut -d' ' -f1)"
	echo "size=$(stat -c %s "$img")"
	echo "profile=$3"
	echo "commit=$4"
}
