#!/bin/bash
# SPDX-FileCopyrightText: 2026 buntOS contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 시험 커널 도구의 단위 시험. 기기도 커널 빌드도 없이 돈다. 빌드 VM에서는 작업 트리를 그대로 쓴다.
# 1) 부트 프로필(profile.sh): 개발용이 옛 내장 명령줄(+ buntos.usbshell=1)과 같은지, 출시용이 개발용에서 개발용 낱말만 뺀 것인지,
#    잘못된 프로필(개발용 낱말, 빠진 root=, 따옴표, 너무 긴 줄, 모르는 이름)을 막는지, fdtput으로 넣고 읽으면 같은지
# 2) builtin-dtb.py: 커널 작업 트리의 setup.c 사본에 적용되는지 보고, 넣은 C 코드만 떠서 커널 함수 흉내(kshim.h)와
#    작업 트리의 libfdt로 컴파일해 lk-fdt-test.c의 경계 조건을 돌린다. LK 값 합치기는 lk-merge-test.c(2026-12-10)
# 3) 빌드 번호(../../buildno.sh): 첫 번호, 커널 링크 횟수 이어 세기, 깨진 파일, 상한, build-test.sh가 쓰는 읽기 길
# 4) build.sh와 빌드 번호(통합): 가짜 make로 kernel·dtbs·config가 넘기는 LOCALVERSION·KBUILD_BUILD_VERSION을 본다
# 5) 바뀐 곳(2026-12-11): build-test.sh의 검사(build-checks.sh, 옛 이름 device-values.sh): 내장 트리의 기기 값과 합치기 대상 노드,
#    빌드 단계의 실패를 덮지 않는지(run_logged와 파이프 검사), Image가 이번 빌드의 것인지(image_has_build).
#    2)에는 merge-check.sh를 견본 트리로 끝까지 돌리는 통합 시험과, 넣은 코드가 쓰는 이름의 헤더 검사를 더했다
# 사용법: tests/run.sh [커널 작업 트리]   (기본 ${BUNTOS_BUILD_DIR:-~/buntos-build}/tb375fc/linux-7.2.12-tb375fc)
#         작업 트리에는 arch/arm64/kernel/{setup.c,Makefile}과 scripts/dtc/libfdt만 있으면 된다
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
tk=$(cd "$here/.." && pwd)
T=${1:-${BUNTOS_BUILD_DIR:-$HOME/buntos-build}/tb375fc/linux-7.2.12-tb375fc}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fails=0
ok() { echo "  통과: $*"; }
bad() { echo "  실패: $*"; fails=$((fails + 1)); }

echo "1. 부트 프로필"
# 2026-12-09까지 시험 dts에 박혀 있던 명령줄. 개발용 프로필은 이것과 바이트까지 같아야 한다(기기 동작이 바뀌지 않게)
old='console=tty0 ignore_loglevel log_buf_len=1M root=PARTLABEL=buntos rootflags=subvol=buntos-full rootfstype=btrfs rw systemd.firstboot=no drm_client_lib.active= buntos.usbdebug=1 buntos.wait=10 buntos.telnet=1 buntos.autoreboot=30 modprobe.blacklist=mt7921soc,mtk_connsys,btmtkbeif,panthor,mt6375,mt6375_charger,tcpci_mt6375,mediatek_drm,mtk_mmsys,phy_mtk_mipi_dsi_drv,panel_novatek_nt36532,snd_soc_mt6897_afe,mt6897_mt6368,snd_soc_mt6368,snd_soc_aw88395,mtk_smi,mtk_iommu,mtk_dvfsrc,mt6897_vcp,mt6897_vdec,mt6897_seninf,mt6897_camsv buntos.dump=1 panic=30 clk_ignore_unused pd_ignore_unused regulator_ignore_unused arm64.nomte'
dev=$("$tk/profile.sh" dev)
rel=$("$tk/profile.sh" release)
# 바뀐 곳(2026-12-09): initramfs의 USB 셸이 buntos.usbshell=1일 때만 열리게 되어 개발용에 그 낱말 하나를 더했다
# 바뀐 곳(2026-12-11): 프로필 이름 낱말 buntos.profile=dev를 더했다(커널 꾸러미가 켜진 기기의 프로필을 안다)
[[ $dev == "${old/buntos.usbdebug=1 /buntos.profile=dev buntos.usbdebug=1 buntos.usbshell=1 }" ]] &&
	ok "개발용 = 옛 내장 명령줄 + buntos.profile=dev, buntos.usbshell=1" || bad "개발용이 옛 명령줄과 다르다"
# 출시용 = 개발용 - 개발용 낱말, 프로필 이름만 release (낱말 차례까지)
want=$(tr ' ' '\n' <<<"$dev" | grep -Ev '^(buntos\.usbdebug|buntos\.usbshell|buntos\.telnet|buntos\.autoreboot|buntos\.dump|ignore_loglevel)(=|$)' |
	sed 's/^buntos\.profile=dev$/buntos.profile=release/' | paste -sd' ')
[[ $rel == "$want" ]] && ok "출시용 = 개발용에서 개발용 낱말을 빼고 프로필 이름만 바꾼 것" || bad "출시용이 개발용과 개발용 낱말 말고도 다르다: $rel"

mkdir -p "$work/p/profiles"
cp "$tk/profile.sh" "$work/p/"
expect_fail() {
	local what=$1 name=$2 body=$3
	printf '%s\n' "$body" >"$work/p/profiles/$name.cmdline"
	if "$work/p/profile.sh" "$name" >/dev/null 2>"$work/err"; then
		bad "$what: 막지 않았다"
	else
		ok "$what: $(cat "$work/err")"
	fi
}
expect_fail "출시용의 telnet" release "root=PARTLABEL=buntos buntos.telnet=1"
expect_fail "출시용의 usbdebug" release "# 설명
root=PARTLABEL=buntos
buntos.usbdebug=1"
expect_fail "출시용의 usbshell" release "root=PARTLABEL=buntos buntos.usbshell=1"
expect_fail "출시용의 ignore_loglevel" release "ignore_loglevel root=PARTLABEL=buntos"
expect_fail "root= 없음" dev "console=tty0 rw"
expect_fail "비슷한 root=" dev "root=PARTLABEL=buntos2"
expect_fail "따옴표" dev 'root=PARTLABEL=buntos foo="a b"'
expect_fail "빈 프로필" dev "# 설명만"
expect_fail "너무 긴 줄" dev "root=PARTLABEL=buntos $(printf 'x%.0s' $(seq 1 1900))"
expect_fail "프로필 이름 낱말 없음" dev "root=PARTLABEL=buntos rw"
expect_fail "프로필 이름이 파일과 다르다" release "root=PARTLABEL=buntos buntos.profile=dev"
expect_fail "프로필 이름 낱말이 둘" dev "root=PARTLABEL=buntos buntos.profile=dev buntos.profile=dev"
if "$work/p/profile.sh" ../dev >/dev/null 2>&1; then bad "모르는 이름을 받았다"; else ok "모르는 이름을 막는다"; fi
printf 'console=tty0\n\n  root=PARTLABEL=buntos\t rw  buntos.profile=dev\n' >"$work/p/profiles/dev.cmdline"
[[ $("$work/p/profile.sh" dev) == "console=tty0 root=PARTLABEL=buntos rw buntos.profile=dev" ]] && ok "빈 줄·탭·끝 공백을 정리한다" || bad "공백 정리"

if command -v dtc >/dev/null && command -v fdtput >/dev/null; then
	printf '/dts-v1/;\n/ { chosen { stdout-path = "serial0"; }; };\n' | dtc -q -I dts -O dtb -o "$work/t.dtb" -
	for p in dev release; do
		c=$("$tk/profile.sh" "$p")
		fdtput -t s "$work/t.dtb" /chosen bootargs "$c"
		[[ $(fdtget -t s "$work/t.dtb" /chosen bootargs) == "$c" ]] && ok "$p: fdtput으로 넣고 읽으면 같다" || bad "$p: fdtput 왕복"
	done
else
	echo "  건너뜀: dtc·fdtput이 없다 (device-tree-compiler)"
fi

echo "2. builtin-dtb.py"
if [[ ! -f $T/arch/arm64/kernel/setup.c || ! -d $T/scripts/dtc/libfdt ]]; then
	bad "커널 작업 트리가 없다: $T"
else
	k=$work/k
	mkdir -p "$k/arch/arm64/kernel"
	cp "$T/arch/arm64/kernel/setup.c" "$T/arch/arm64/kernel/Makefile" "$k/arch/arm64/kernel/"
	# 작업 트리가 이미 고쳐져 있으면(build-test.sh 도중) 원본이 아니라서 멈춘다
	if grep -q tb375fc "$k/arch/arm64/kernel/setup.c"; then
		bad "작업 트리의 setup.c가 이미 고쳐져 있다. build.sh prepare로 되돌린 뒤 돌린다"
	else
		printf 'x' >"$work/dummy.dtb"
		python3 -I "$tk/builtin-dtb.py" "$k" "$work/dummy.dtb" >/dev/null && ok "원본 setup.c에 적용된다" || bad "적용되지 않는다"
		grep -q 'obj-y += tb375fc-dtb.o' "$k/arch/arm64/kernel/Makefile" && ok "Makefile에 내장 트리 목적 파일을 더했다" || bad "Makefile"
		# 두 번 돌리면 앵커가 없어 멈춰야 한다(두 번 고치지 않는다)
		if python3 -I "$tk/builtin-dtb.py" "$k" "$work/dummy.dtb" >/dev/null 2>&1; then bad "두 번 적용했다"; else ok "두 번 적용하지 않는다"; fi
		# 넣은 코드: 내장 트리 선언부터 setup_machine_fdt 앞까지
		awk '/^extern const char __tb375fc_dtb\[\];/ {on = 1} /^static void __init setup_machine_fdt\(/ {on = 0} on' \
			"$k/arch/arm64/kernel/setup.c" >"$work/extracted.c"
		grep -q 'late_initcall(tb375fc_lk_fdt_init);' "$work/extracted.c" && ok "넣은 코드를 떴다 ($(wc -l <"$work/extracted.c")줄)" || bad "넣은 코드를 뜨지 못했다"
		# 바뀐 곳(2026-12-11): kshim.h가 대신 정의하는 커널 이름은 헤더가 빠져도 이 시험에서는 컴파일된다. 912a2f2는 그래서
		# 여기서 통과하고 맥 빌드에서 PSCI_0_2_FN_SYSTEM_RESET 정의 없음으로 깨졌다. 넣은 코드가 쓰는 이름마다 그 이름을
		# 정의한 커널 헤더를 setup.c에 넣었는지 본다(원래 setup.c가 넣는 헤더는 이 작업 트리 사본에 없어 보지 않는다)
		hdr_missing='' hdr_checked=0
		for pair in PSCI_0_2_FN_:uapi/linux/psci.h arm_smccc_:linux/arm-smccc.h crc32_:linux/crc32.h \
			get_unaligned_:linux/unaligned.h kobject_:linux/kobject.h sysfs_:linux/sysfs.h BIN_ATTR_:linux/sysfs.h \
			memremap:linux/io.h fdt_:linux/libfdt.h; do
			grep -qE "(^|[^A-Za-z0-9_])${pair%%:*}" "$work/extracted.c" || continue
			hdr_checked=$((hdr_checked + 1))
			grep -qxF "#include <${pair#*:}>" "$k/arch/arm64/kernel/setup.c" || hdr_missing+=" ${pair#*:}(${pair%%:*})"
		done
		[[ -z $hdr_missing && $hdr_checked -ge 8 ]] && ok "넣은 코드가 쓰는 이름의 헤더를 setup.c에 넣었다 ($hdr_checked개)" ||
			bad "setup.c에 빠진 헤더:${hdr_missing:- 없음, 본 이름이 $hdr_checked개뿐}"
		# build-test.sh가 Image에서 찾는 합치기 코드 문구가 넣은 코드에 그대로 있어야 한다(문구를 바꾸면 여기서 알린다)
		marker=$(. "$tk/build-checks.sh" && printf '%s' "$image_code_marker")
		[[ -n $marker ]] && grep -qF "pr_warn(\"$marker" "$work/extracted.c" && ok "Image 검사 문구('$marker')가 넣은 코드에 있다" ||
			bad "Image 검사 문구('$marker')가 넣은 코드에 없다(build-checks.sh의 image_code_marker를 맞춘다)"
		lf=$T/scripts/dtc/libfdt
		if cc -std=gnu11 -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter -Wno-sign-compare \
			-fsanitize=address,undefined -fno-sanitize-recover=all -g -I "$work" -I "$here" -I "$lf" \
			"$here/lk-fdt-test.c" "$lf"/fdt.c "$lf"/fdt_ro.c "$lf"/fdt_sw.c "$lf"/fdt_rw.c "$lf"/fdt_wip.c "$lf"/fdt_strerror.c "$lf"/fdt_empty_tree.c \
			-o "$work/lk-fdt-test" 2>"$work/cc.log"; then
			ok "넣은 코드가 흉내 함수와 함께 컴파일된다 (-Wall -Wextra -Werror, ASan·UBSan)"
			if "$work/lk-fdt-test"; then ok "lk-fdt-test"; else bad "lk-fdt-test"; fi
		else
			bad "컴파일 실패"
			sed 's/^/    /' "$work/cc.log" | head -40
		fi
		# 바뀐 곳(2026-12-10): LK 값 합치기(tb375fc_merge_lk)의 시험. 같은 떠 낸 코드를 따로 컴파일한다
		if cc -std=gnu11 -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter -Wno-sign-compare \
			-fsanitize=address,undefined -fno-sanitize-recover=all -g -I "$work" -I "$here" -I "$lf" \
			"$here/lk-merge-test.c" "$lf"/fdt.c "$lf"/fdt_ro.c "$lf"/fdt_sw.c "$lf"/fdt_rw.c "$lf"/fdt_wip.c "$lf"/fdt_strerror.c "$lf"/fdt_empty_tree.c \
			-o "$work/lk-merge-test" 2>"$work/cc.log"; then
			ok "합치기 코드가 흉내 함수와 함께 컴파일된다 (-Wall -Wextra -Werror, ASan·UBSan)"
			if "$work/lk-merge-test"; then ok "lk-merge-test"; else bad "lk-merge-test"; fi
			# 바뀐 곳(2026-12-11): 굽기 전 확인(merge-check.sh)을 견본 트리로 끝까지 돌린다(통합). 견본은 만든 값이다
			s=$work/samples
			mkdir -p "$s"
			"$work/lk-merge-test" --samples "$s" >/dev/null
			mc() { "$here/merge-check.sh" "$@" "$T" >"$work/mc.log" 2>&1; }
			mc "$s/builtin.dtb" "$s/lk.dtb" "$s/builtin-old.dtb" && grep -q '다른 줄 0개(phandle 번호만 다른 속성 2개' "$work/mc.log" &&
				ok "merge-check: 지금 내장 트리로 합친 것이 옛 트리(기기가 지금 쓰는 트리)와 phandle 번호만 다르다" ||
				{ bad "merge-check: 옛 트리와 맞대기"; sed 's/^/    /' "$work/mc.log" | tail -n 8; }
			rc=0 && mc "$s/builtin.dtb" "$s/lk.dtb" "$s/builtin.dtb" || rc=$?
			[[ $rc == 3 ]] && ok "merge-check: 기기 값 없는 트리와 맞대면 다르다(3)" || bad "merge-check: 다른 트리에 $rc"
			rc=0 && mc "$s/builtin.dtb" "$s/lk-nomem.dtb" - || rc=$?
			[[ $rc == 1 ]] && grep -q 'cannot boot' "$work/mc.log" && ok "merge-check: 메모리 없는 LK 트리는 합치지 못한다(1)" ||
				bad "merge-check: 합치지 못하는 트리에 $rc"
			mc -o "$s/merged.dtb" "$s/builtin.dtb" "$s/lk.dtb" - && [[ $(stat -c %a "$s/merged.dtb") == 600 ]] &&
				mc "$s/builtin.dtb" "$s/lk.dtb" "$s/merged.dtb" && grep -q '다른 줄 0개(phandle 번호만 다른 속성 0개' "$work/mc.log" &&
				ok "merge-check: -o로 쓴 합친 트리(0600)와 다시 맞대면 바이트까지 같다" || bad "merge-check -o"
			rc=0 && "$here/merge-check.sh" "$s/builtin.dtb" "$s/lk.dtb" >/dev/null 2>&1 || rc=$?
			[[ $rc == 2 ]] && ok "merge-check: 기대 트리를 주지 않으면 멈춘다(2)" || bad "merge-check: 기대 트리 없이 $rc"
		else
			bad "컴파일 실패"
			sed 's/^/    /' "$work/cc.log" | head -40
		fi
	fi
fi

echo "3. 빌드 번호"
(
	fails=0
	# shellcheck source-path=SCRIPTDIR source=../../buildno.sh
	. "$tk/../buildno.sh"
	r=$work/b/root o=$work/b/out
	[[ -z $(buildno_current "$r") ]] && ok "처음에는 번호가 없다" || bad "처음 번호"
	[[ $(buildno_next "$r" "$o") == 1 ]] && ok "링크 기록도 없으면 1부터" || bad "첫 번호"
	[[ $(buildno_current "$r") == 1 && $(<"$o/.version") == 1 ]] && ok "번호와 커널의 .version을 함께 적는다" || bad "적기"
	# 지금까지 커널이 센 링크 횟수(#372)를 이어 센다
	echo 372 >"$o/.version"
	[[ $(buildno_next "$r" "$o") == 373 ]] && ok "커널 링크 횟수(#372) 다음은 373" || bad "링크 횟수 이어 세기"
	# 누가 make를 따로 돌려 .version이 줄어도 번호는 줄지 않는다
	echo 5 >"$o/.version"
	[[ $(buildno_next "$r" "$o") == 374 ]] && ok ".version이 작아져도 번호는 커진다" || bad "번호가 줄었다"
	echo junk >"$o/.version"
	[[ $(buildno_next "$r" "$o") == 375 ]] && ok "읽을 수 없는 .version은 무시한다" || bad ".version이 깨졌을 때"
	for b in '' 0 007 -3 '12 3' abc 1234567890; do
		buildno_valid "$b" && bad "잘못된 번호를 받았다: '$b'"
	done
	buildno_valid 1 && buildno_valid 999999999 && ok "1~999999999만 받는다" || bad "올바른 번호를 막았다"
	cp "$r/kernel-build" "$work/b/keep"
	echo 'x1' >"$r/kernel-build"
	if buildno_current "$r" >/dev/null 2>&1; then bad "깨진 번호 파일을 받았다"; else ok "깨진 번호 파일이면 멈춘다"; fi
	if buildno_next "$r" "$o" >/dev/null 2>&1; then bad "깨진 파일 위에 새 번호를 올렸다"; else ok "깨진 파일 위에 올리지 않는다"; fi
	[[ $(<"$r/kernel-build") == x1 ]] && ok "실패하면 파일을 건드리지 않는다" || bad "실패한 뒤 파일이 바뀌었다"
	echo 999999999 >"$r/kernel-build"
	if buildno_next "$r" "$o" >/dev/null 2>&1; then bad "상한을 넘겼다"; else ok "상한을 넘기지 않는다"; fi
	cp "$work/b/keep" "$r/kernel-build"
	[[ ! -e $r/kernel-build.tmp ]] && ok "임시 파일을 남기지 않는다" || bad "kernel-build.tmp가 남았다"
	# initramfs에 적힌 모듈 판을 읽는다(build-test.sh가 커널 판과 맞댄다)
	if command -v lz4 >/dev/null && command -v cpio >/dev/null; then
		mk() {
			rm -rf "$work/i" && mkdir -p "$work/i/etc/buntos"
			[[ -n $1 ]] && printf '%s\n' "$1" >"$work/i/etc/buntos/initramfs"
			(cd "$work/i" && find . | cpio -o -H newc --quiet) | lz4 -l -q -f - "$work/i.lz4"
		}
		mk "busybox 1.37.0, modules 7.2.12-tb375fc-373, git abc"
		[[ $(buildno_initramfs_modules "$work/i.lz4") == 7.2.12-tb375fc-373 ]] && ok "initramfs의 모듈 판을 읽는다" || bad "모듈 판"
		mk "busybox 1.37.0, modules none, git abc"
		[[ $(buildno_initramfs_modules "$work/i.lz4") == none ]] && ok "모듈 없는 initramfs는 none" || bad "none"
		mk ""
		[[ -z $(buildno_initramfs_modules "$work/i.lz4") ]] && ok "표시가 없으면 빈 값" || bad "표시 없음"
		[[ -z $(buildno_initramfs_modules "$work/없는 파일") ]] && ok "파일이 없으면 빈 값" || bad "파일 없음"
	else
		echo "  건너뜀: lz4·cpio가 없다"
	fi
	exit "$fails"
) || fails=$((fails + $?))

echo "4. build.sh와 빌드 번호"
(
	fails=0
	# 가짜 make: 받은 인자를 적고, kernel.release·Image·dtb·설치한 모듈 폴더를 커널처럼 만든다
	mkdir -p "$work/fake"
	cat >"$work/fake/make" <<'FAKE'
#!/bin/bash
echo "$*" >>"$FAKE_LOG"
o= lv= targets=() imp=
for a; do
	case $a in
	O=*) o=${a#O=} ;;
	LOCALVERSION=*) lv=${a#LOCALVERSION=} ;;
	INSTALL_MOD_PATH=*) imp=${a#INSTALL_MOD_PATH=} ;;
	-* | *=*) ;;
	*) targets+=("$a") ;;
	esac
done
mkdir -p "$o/include/config" "$o/arch/arm64/boot/dts/mediatek"
echo "7.2.12-tb375fc$lv" >"$o/include/config/kernel.release"
for t in "${targets[@]}"; do
	case $t in
	Image) : >"$o/arch/arm64/boot/Image" ;;
	dtbs) : >"$o/arch/arm64/boot/dts/mediatek/mt6897-lenovo-tb375fc.dtb" ;;
	modules_install) mkdir -p "$imp/lib/modules/7.2.12-tb375fc$lv" ;;
	esac
done
FAKE
	chmod +x "$work/fake/make"
	export FAKE_LOG=$work/make.log BUNTOS_BUILD_DIR=$work/bd JOBS=1
	b=$tk/../build.sh
	mkdir -p "$work/bd/tb375fc/out" && echo 372 >"$work/bd/tb375fc/out/.version"
	PATH=$work/fake:$PATH "$b" dtbs >/dev/null 2>&1
	grep -q 'LOCALVERSION= -j1 dtbs$' "$FAKE_LOG" && ! grep -q KBUILD_BUILD_VERSION "$FAKE_LOG" &&
		ok "번호가 아직 없으면 dtbs는 판 끝에 아무것도 붙이지 않는다" || bad "번호 없는 dtbs: $(tail -n 1 "$FAKE_LOG")"
	: >"$FAKE_LOG"
	out=$(PATH=$work/fake:$PATH "$b" kernel 2>&1) || bad "build.sh kernel 실패: $out"
	grep -q 'LOCALVERSION=-373 KBUILD_BUILD_VERSION=373 -j1 Image dtbs modules$' "$FAKE_LOG" &&
		ok "kernel: 링크 횟수 372 다음 번호 373을 판과 #번호로 넘긴다" || bad "kernel 인자: $(head -n 1 "$FAKE_LOG")"
	grep -q 'LOCALVERSION=-373 KBUILD_BUILD_VERSION=373 .*modules_install$' "$FAKE_LOG" &&
		ok "modules_install도 같은 판" || bad "modules_install 인자"
	[[ -d $work/bd/tb375fc/modules/lib/modules/7.2.12-tb375fc-373 ]] && ok "모듈 폴더 7.2.12-tb375fc-373" || bad "모듈 폴더"
	[[ $out == *"커널: 7.2.12-tb375fc-373"* ]] && ok "판을 알린다" || bad "알림: $out"
	: >"$FAKE_LOG"
	PATH=$work/fake:$PATH "$b" config >/dev/null 2>&1 || true
	! grep -v 'LOCALVERSION=-373 KBUILD_BUILD_VERSION=373 ' "$FAKE_LOG" | grep -q . &&
		ok "config는 번호를 올리지 않고 마지막 번호(373)를 쓴다" || bad "config 인자: $(cat "$FAKE_LOG")"
	[[ $(<"$work/bd/tb375fc/kernel-build") == 373 ]] && ok "config·dtbs는 번호를 올리지 않는다" || bad "번호가 올랐다"
	: >"$FAKE_LOG"
	PATH=$work/fake:$PATH "$b" kernel >/dev/null 2>&1
	[[ -d $work/bd/tb375fc/modules/lib/modules/7.2.12-tb375fc-374 && ! -e $work/bd/tb375fc/modules/lib/modules/7.2.12-tb375fc-373 ]] &&
		ok "다음 kernel은 374, modules/에는 그 판 하나만" || bad "두 번째 kernel"
	echo garbage >"$work/bd/tb375fc/kernel-build"
	: >"$FAKE_LOG"
	if PATH=$work/fake:$PATH "$b" kernel >/dev/null 2>&1; then bad "깨진 번호로 빌드했다"; else
		[[ ! -s $FAKE_LOG ]] && ok "번호 파일이 깨졌으면 make를 부르기 전에 멈춘다" || bad "깨진 번호로 make를 불렀다"
	fi
	exit "$fails"
) || fails=$((fails + $?))

# 바뀐 곳(2026-12-11): 시험 dts에서 기기 값을 뺐다. build-test.sh가 만든 트리에 기기 값이 남았거나 합치기가 값을 넣을
# 노드가 없으면 멈추는 검사(build-checks.sh, 옛 이름 device-values.sh)를 작은 트리로 본다
echo "5. build-test.sh의 검사(build-checks.sh)"
if command -v dtc >/dev/null && command -v fdtget >/dev/null; then
	(
		fails=0
		# shellcheck source-path=SCRIPTDIR source=../build-checks.sh
		. "$tk/build-checks.sh"
		mk() { # mk <이름> <dts에 더할 줄들>: 보드 모양의 작은 트리
			printf '/dts-v1/;\n/ { #address-cells = <2>; #size-cells = <2>;\n chosen { %s };\n memory@40000000 { device_type = "memory"; reg = <0 0x40000000 0 0x40000000>; };\n reserved-memory { #address-cells = <2>; #size-cells = <2>; ranges; framebuffer@fc16f000 { reg = <0 0xfc16f000 0 0x3e90000>; no-map; }; %s };\n soc { #address-cells = <2>; #size-cells = <2>;\n  consys@18001000 { compatible = "mediatek,mt6897-consys"; emi-addr = /bits/ 64 <%s>; };\n  wifi@18000000 { compatible = "mediatek,mt6897-wifi"; %s };\n  gpueb@13c2fd1c { compatible = "mediatek,mt6897-gpufreq"; %s };\n }; };\n' \
				"$2" "$3" "$4" "$5" "$6" | dtc -q -I dts -O dtb -o "$work/$1.dtb" -
		}
		mk clean '' '' 0 '' ''
		[[ -z $(fdt_device_values "$work/clean.dtb") && -z $(fdt_merge_targets "$work/clean.dtb") ]] &&
			ok "기기 값 없고 노드가 다 있는 트리는 통과" || bad "깨끗한 트리를 막았다: $(fdt_device_values "$work/clean.dtb") $(fdt_merge_targets "$work/clean.dtb")"
		mk dirty 'atag,devinfo = [11 22];' 'w: mblock-38-wifi@8d900000 { reg = <0 0x8d900000 0 0x1400000>; };' 0x8cc00000 \
			'memory-region = <&w>;' 'gpueb_mem_addr = /bits/ 64 <0x7fe70000>; gpueb_mem_size = /bits/ 64 <0x180000>;'
		got=$(fdt_device_values "$work/dirty.dtb" | paste -sd'|')
		[[ $got == 'atag,devinfo|mblock-38-wifi@8d900000|/soc/consys@18001000 emi-addr|/soc/wifi@18000000 memory-region|/soc/gpueb@13c2fd1c gpueb_mem_addr|/soc/gpueb@13c2fd1c gpueb_mem_size' ]] &&
			ok "옛 시험 dts의 기기 값 여섯을 다 찾는다" || bad "기기 값 찾기: $got"
		printf '/dts-v1/;\n/ { chosen { }; };\n' | dtc -q -I dts -O dtb -o "$work/bare.dtb" -
		[[ $(fdt_device_values "$work/bare.dtb") == '/soc/consys@18001000 emi-addr' ]] &&
			ok "connsys를 읽지 못하면 남은 것으로 본다(모르면 멈춘다)" || bad "connsys 없는 트리: $(fdt_device_values "$work/bare.dtb")"
		[[ $(fdt_merge_targets "$work/bare.dtb" | wc -l) == 5 ]] && ok "노드 없는 트리에서 빠진 다섯을 낸다" ||
			bad "빠진 노드: $(fdt_merge_targets "$work/bare.dtb" | paste -sd'|')"
		exit "$fails"
	) || fails=$((fails + $?))
else
	echo "  건너뜀: dtc·fdtget이 없다 (device-tree-compiler)"
fi
# 바뀐 곳(2026-12-11): #383 첫 빌드(912a2f2)는 make가 실패했는데 build-test.sh가 `make … | grep | tail`의 종료 코드(tail의 것)로
# 이어 가 지난 Image로 boot.img를 쌌다. 빌드 단계가 실패를 덮지 않는지와 Image 검사를 본다(dtc 없이 돈다)
(
	fails=0
	# shellcheck source-path=SCRIPTDIR source=../build-checks.sh
	. "$tk/build-checks.sh"
	rc=0 && run_logged "$work/rl.log" sh -c 'echo out; echo oops >&2; exit 3' >"$work/rl.out" 2>"$work/rl.err" || rc=$?
	[[ $rc == 3 && $(cat "$work/rl.log") == $'out\noops' && ! -s $work/rl.out ]] && grep -q '멈춤: sh 실패(종료 코드 3)' "$work/rl.err" &&
		grep -qx '  oops' "$work/rl.err" && ok "run_logged: 실패한 명령의 종료 코드(3)를 돌려주고 기록 끝을 보인다" ||
		bad "run_logged 실패 길: rc=$rc $(cat "$work/rl.err")"
	rc=0 && run_logged "$work/rl.log" sh -c 'echo fine' >"$work/rl.out" 2>"$work/rl.err" || rc=$?
	[[ $rc == 0 && $(cat "$work/rl.log") == fine && ! -s $work/rl.out && ! -s $work/rl.err ]] &&
		ok "run_logged: 성공하면 아무것도 보이지 않고 기록에만 남는다" || bad "run_logged 성공 길: rc=$rc"
	# build-test.sh처럼 set -e 아래에서 실패한 단계 뒤로 이어 가지 않아야 한다(#383의 실패)
	out=$(bash -c 'set -e; . "$1"; run_logged "$2" false; echo 이어감' _ "$tk/build-checks.sh" "$work/rl.log" 2>/dev/null) || true
	[[ -z $out ]] && ok "set -e 아래에서 실패한 단계 뒤로 이어 가지 않는다" || bad "실패한 단계 뒤로 이어 갔다"
	# build-test.sh에 빌드 단계의 출력을 파이프로 거르는 줄이 다시 생기면 막는다(그 줄의 종료 코드가 마지막 명령의 것이 된다)
	piped=$(grep -nE '^[[:space:]]*(make|cpp|dtc|python3|"?\$T/scripts/config|kernel/tb375fc/build\.sh|bsp/[^ ]*/mkimages\.sh)[[:space:]][^#]*\|' \
		"$tk/build-test.sh" || true)
	[[ -z $piped ]] && ok "build-test.sh가 빌드 단계의 출력을 파이프로 넘기지 않는다" || bad "파이프로 넘기는 빌드 단계: $piped"
	# image_has_build: 가짜 Image에 내장 트리, 합치기 문구, 판 이름을 넣고 하나씩 빼 본다
	head -c 4096 /dev/urandom >"$work/fake.dtb"
	head -c 4096 /dev/urandom >"$work/other.dtb"
	banner='Linux version 7.2.12-tb375fc-384 (builder@buntos-dev) #384 SMP PREEMPT'
	mkimg() { { head -c 65536 /dev/zero; cat "$@"; head -c 65536 /dev/zero; } >"$work/Image"; }
	printf '%s' "$image_code_marker" >"$work/marker"
	printf '%s' "$banner" >"$work/banner"
	ihb() { image_has_build "$work/Image" "$1" "$2" | paste -sd,; }
	mkimg "$work/fake.dtb" "$work/marker" "$work/banner"
	image_has_build "$work/Image" "$work/fake.dtb" 7.2.12-tb375fc-384 >/dev/null && ok "image_has_build: 이번 빌드의 Image는 통과" ||
		bad "image_has_build가 이번 Image를 막았다: $(ihb "$work/fake.dtb" 7.2.12-tb375fc-384)"
	[[ $(ihb "$work/other.dtb" 7.2.12-tb375fc-384) == '내장 트리' ]] && ok "image_has_build: 다른 내장 트리면 막는다" || bad "다른 트리"
	[[ $(ihb "$work/fake.dtb" 7.2.12-tb375fc-38) == '판 이름' ]] && ok "image_has_build: 앞부분만 같은 판 이름(-38과 -384)은 막는다" || bad "판 이름 앞부분"
	: >"$work/empty.dtb"
	[[ $(ihb "$work/empty.dtb" '') == '내장 트리,판 이름' ]] && ok "image_has_build: 빈 트리와 빈 판 이름은 통과하지 않는다" || bad "빈 값"
	mkimg "$work/fake.dtb" "$work/banner"
	[[ $(ihb "$work/fake.dtb" 7.2.12-tb375fc-384) == '합치기 코드' ]] && ok "image_has_build: 합치기 코드가 없는 Image(#382까지의 코드)는 막는다" || bad "합치기 코드"
	[[ $(ihb "$work/fake.dtb.none" 7.2.12-tb375fc-384) == '읽지 못함: '* ]] && ok "image_has_build: 없는 파일은 막는다" || bad "없는 파일"
	# 바뀐 곳(2026-12-11): build-test.sh가 내는 boot.info를 기기의 buntos-bootimg install이 받는지 맞대 본다(두 모듈의 약속).
	# 보통 파일을 boot_b로, 임시 디렉터리를 모듈과 이전 커널 자리로 쓴다. 기기 쪽 도구는 루트의 sh인 dash로 돈다
	bootimg=$tk/../../../bsp/lenovo-tb375fc/mkosi.extra/usr/sbin/buntos-bootimg
	if command -v dash >/dev/null && command -v flock >/dev/null; then
		bi=$work/bootimg
		mkdir -p "$bi/mods/7.2.12-tb375fc-383" "$bi/mods/7.2.12-tb375fc-384" "$bi/dir"
		echo x >"$bi/mods/7.2.12-tb375fc-383/modules.dep"
		echo x >"$bi/mods/7.2.12-tb375fc-384/modules.dep"
		head -c 1048576 /dev/zero >"$bi/boot_b"
		echo 'root=PARTLABEL=buntos rootflags=subvol=buntos-full rw' >"$bi/cmdline"
		{ printf 'ANDROID!'; head -c 32 /dev/zero; printf '\004\000\000\000'; head -c 8000 /dev/urandom; } >"$bi/boot.img"
		write_boot_info "$bi/boot.img" 7.2.12-tb375fc-384 dev 0123abc+dirty >"$bi/boot.info"
		if env BUNTOS_BOOTIMG_CMDLINE="$bi/cmdline" BUNTOS_BOOTIMG_DIR="$bi/dir" BUNTOS_BOOTIMG_MODULES="$bi/mods" \
			BUNTOS_BOOTIMG_BOOT="$bi/boot_b" BUNTOS_BOOTIMG_RELEASE=7.2.12-tb375fc-383 \
			dash "$bootimg" install "$bi/boot.img" "$bi/boot.info" >"$bi/out" 2>&1 &&
			cmp -s -n "$(stat -c %s "$bi/boot.img")" "$bi/boot_b" "$bi/boot.img" && grep -qx release=7.2.12-tb375fc-383 "$bi/dir/prev.info"; then
			ok "write_boot_info: buntos-bootimg install이 이 boot.info를 받아 굽고 이전 커널(383)을 떠 둔다"
		else
			bad "write_boot_info와 buntos-bootimg의 약속: $(tail -n 1 "$bi/out")"
		fi
	else
		echo "  건너뜀: dash나 flock이 없어 boot.info와 buntos-bootimg를 맞대 보지 못했다"
	fi
	exit "$fails"
) || fails=$((fails + $?))

if ((fails)); then
	echo "실패 $fails개"
	exit 1
fi
echo "모두 통과"
