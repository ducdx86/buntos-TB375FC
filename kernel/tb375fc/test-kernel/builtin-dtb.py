#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 buntOS contributors
# SPDX-License-Identifier: GPL-3.0-or-later
# 작업 트리의 setup.c를 고쳐 커널에 넣은 트리를 쓰게 한다(시험용). build.sh prepare가 되돌린다.
#
# LK의 트리를 버리기 전에 LK가 이번 부팅을 왜 시작했는지 읽어 명령줄에 붙인다(2026-12-04).
# /chosen의 atag,boot는 MediaTek 부팅 모드다(0 보통, 8 꺼진 채 충전: 충전기가 꺼진 기기를 켰다).
# initrd 뒤 bootconfig의 androidboot.bootreason은 켠 까닭이다(usb, reboot 들).
# 꺼진 채 충전 부팅에서는 LK가 Wi-Fi·블루투스 펌웨어를 올리지 않으므로 사용자 공간이 데스크톱 대신
# 충전 화면으로 간다(buntos-charging-generator, docs/tb375fc/offmode-charging.md).
#
# LK의 트리를 통째로 남겨 /sys/firmware/buntos/lk_fdt(root만 읽기)로 내놓는다(2026-12-09, 설치기·복구 설계안 3.1절).
# 내장 트리로 바꾸면 그 자리를 아무도 잡아 두지 않으므로 memblock으로 잡고, 늦은 initcall에서 CRC를 다시 맞대어
# 덮어쓰였으면 내놓지 않는다. 기기에서 gen_dts.py를 이 파일에 돌려 시험 dts와 같은지 본 뒤에 LK 값 합치기를 켠다.
# 트리에는 기기 식별자(퓨즈 사본 등)가 있어 0400이다.
#
# 바뀐 곳(2026-12-10): 기기에서 맞대 보니 같았으므로 LK 값 합치기를 켰다(설계안 3.1절 (2)). 내장 트리를 쓰기 가능한 사본에
# 옮기고 LK 트리의 메모리, 예약 영역(mblock-*), connsys·GPUEB 펌웨어 자리, 퓨즈 사본을 넣어 그 사본으로 켠다(tb375fc_merge_lk).
# 값을 모두 먼저 맞춰 보고, 하나라도 맞지 않으면 내장 트리 그대로 켠다. 시험: tests/lk-merge-test.c, 굽기 전 확인 tests/merge-check.sh
#
# 바뀐 곳(2026-12-11): 보통 부팅(모드 0)이 아니면 LK가 펌웨어를 덜 올린다. 복구(2)에서는 connsys를 올리지 않고
# 그 값과 예약 영역도 넣지 않는다(꺼진 채 충전 8·9도 connsys를 올리지 않는다). 그래서 복구 모드는 합치기에 실패해
# 다른 기기에서도 이 기기의 메모리·예약 영역·퓨즈 사본으로 켜졌다(#380 기기 시험). 이제 그런 모드에서는 LK가 넣은
# 메모리·예약 영역·퓨즈 사본은 합치고, LK가 비운 묶음(connsys 또는 GPUEB)은 그것을 쓰는 노드를 꺼서 내장 값이 더는
# 잡혀 있지 않은 메모리를 가리키지 않게 한다. 보통 부팅이나 모드를 모를 때는 예전처럼 모든 값이 있어야 합친다.
# 바뀐 곳(2026-12-11, #381 기기 시험): 복구 모드의 실제 LK 트리는 connsys emi-addr을 지우지 않고 순정 트리의
# 4바이트 0으로 남겼다(8바이트만 받던 #381은 -15로 물러났다). 4바이트 0도 "비움"으로 본다. GPUEB 값과 그 예약 영역은
# 복구 모드에서도 LK가 채웠다.
#
# 바뀐 곳(2026-12-11, 기기 값 빼기, 설계안 3.1절): 세 모드의 합치기를 기기(#382)에서 확인했으므로 내장 트리(시험 dts)에서
# 기준 기기의 메모리·예약 영역·펌웨어 주소·퓨즈 사본을 뺐다. 그래서 내장 트리를 그대로 켜는 일은 없다.
# 메모리·예약 영역·퓨즈 사본을 LK에서 받지 못하면 켤 것이 없으므로 PSCI SYSTEM_RESET으로 다시 켠다(LK가 7번 뒤 안드로이드로 간다).
# connsys·GPUEB 묶음이 비었거나 틀리면 어느 모드든 그 묶음을 쓰는 노드만 끄고 켠다(예약 영역은 모두 LK 것이라 안전하다).
import os
import sys
t = sys.argv[1]; dtb = sys.argv[2]
p = t + '/arch/arm64/kernel/setup.c'
s = open(p).read()
inc = '#include <linux/of_fdt.h>\n'
old1 = '''static void __init setup_machine_fdt(phys_addr_t dt_phys)
{
	int size = 0;
	void *dt_virt = fixmap_remap_fdt(dt_phys, &size, PAGE_KERNEL);
	const char *name;

	if (dt_virt)
		memblock_reserve(dt_phys, size);

'''
new1 = '''extern const char __tb375fc_dtb[];

/*
 * The bootloader says why it started in its own tree: atag,boot in /chosen holds the
 * MediaTek boot mode (0 normal, 8 power-off charging: a charger powered the tablet on)
 * and the bootconfig after its initrd holds androidboot.bootreason. The built-in tree
 * drops both, so hand them to user space as buntos.lk_bootmode= and buntos.lk_bootreason=.
 * In power-off charging LK does not load the Wi-Fi and Bluetooth firmware.
 */
static u32 tb375fc_lk_bootmode = U32_MAX;
static char tb375fc_lk_bootreason[24];

/*
 * The bootloader's own tree, kept as it was handed over. Once the built-in tree is used
 * nothing reserves it, so it is reserved here and shown read-only, root only, as
 * /sys/firmware/buntos/lk_fdt (it carries device identifiers). Changed 2026-12-11: with the
 * tree a boot used (/sys/firmware/fdt), it lets tests/merge-check.sh show what a new built-in
 * tree would merge into on this device before that kernel is flashed.
 */
static phys_addr_t tb375fc_lk_fdt_phys __initdata;
static int tb375fc_lk_fdt_size __initdata;
static u32 tb375fc_lk_fdt_crc __initdata;
static const void *tb375fc_lk_fdt_virt __initdata;

static u64 __init tb375fc_lk_cells(const fdt32_t *p, int len)
{
	if (len == 8)
		return ((u64)fdt32_to_cpu(p[0]) << 32) | fdt32_to_cpu(p[1]);
	return len == 4 ? fdt32_to_cpu(p[0]) : 0;
}

static void __init tb375fc_lk_bootreason_from(const char *s, const char *e)
{
	const char *k = strnstr(s, "androidboot.bootreason", e - s);
	size_t i = 0;

	if (!k)
		return;
	k += strlen("androidboot.bootreason");
	while (k < e && (*k == ' ' || *k == '=' || *k == '"'))
		k++;
	while (k < e && i < sizeof(tb375fc_lk_bootreason) - 1 &&
	       (isalnum(*k) || *k == '_' || *k == '-' || *k == ','))
		tb375fc_lk_bootreason[i++] = *k++;
	tb375fc_lk_bootreason[i] = '\\0';
}

/*
 * The MediaTek boot mode from the bootloader's /chosen atag,boot, or U32_MAX when it is not
 * there. Changed 2026-12-11: split out of tb375fc_lk_boot_info() so that tb375fc_merge_lk()
 * reads the mode from the same tree it merges.
 */
static u32 __init tb375fc_lk_bootmode_of(const void *fdt)
{
	int off = fdt_path_offset(fdt, "/chosen"), len = 0;
	const u8 *p = off < 0 ? NULL : fdt_getprop(fdt, off, "atag,boot", &len);

	return p && len >= 12 ? get_unaligned_le32(p + 8) : U32_MAX;
}

static void __init tb375fc_lk_boot_info(phys_addr_t lk)
{
	u64 start = 0, end = 0, n;
	int size = 0, off, len;
	const fdt32_t *p;
	void *fdt;
	u8 *t;

	if (!lk || !IS_ALIGNED(lk, 8))
		return;
	fdt = fixmap_remap_fdt(lk, &size, PAGE_KERNEL);
	if (!fdt)
		return;
	/* tb375fc_merge_lk() reads it next, while the fixmap still maps it */
	tb375fc_lk_fdt_virt = fdt;
	/* Keep the whole tree for tb375fc_lk_fdt_init(); the CRC tells if it was overwritten */
	if (!memblock_reserve(lk, size)) {
		tb375fc_lk_fdt_phys = lk;
		tb375fc_lk_fdt_size = size;
		tb375fc_lk_fdt_crc = crc32_be(~0, fdt, size);
	}
	/* Changed 2026-12-11: the same reading, now in tb375fc_lk_bootmode_of() */
	tb375fc_lk_bootmode = tb375fc_lk_bootmode_of(fdt);
	off = fdt_path_offset(fdt, "/chosen");
	if (off < 0)
		return;
	p = fdt_getprop(fdt, off, "linux,initrd-start", &len);
	if (p)
		start = tb375fc_lk_cells(p, len);
	p = fdt_getprop(fdt, off, "linux,initrd-end", &len);
	if (p)
		end = tb375fc_lk_cells(p, len);
	if (!start || end <= start)
		return;
	n = min_t(u64, end - start, SZ_64K);
	t = early_memremap(end - n, n);
	if (!t)
		return;
	if (n > 20 && !memcmp(t + n - 12, "#BOOTCONFIG\\n", 12)) {
		u32 bsize = get_unaligned_le32(t + n - 20);

		if (bsize <= n - 20)
			tb375fc_lk_bootreason_from((const char *)t + n - 20 - bsize,
						   (const char *)t + n - 20);
	}
	early_memunmap(t, n);
}

static void __init tb375fc_lk_cmdline(void)
{
	char arg[64];

	if (tb375fc_lk_bootmode == U32_MAX)
		return;
	snprintf(arg, sizeof(arg), " buntos.lk_bootmode=%u", tb375fc_lk_bootmode);
	strlcat(boot_command_line, arg, COMMAND_LINE_SIZE);
	if (!tb375fc_lk_bootreason[0])
		return;
	snprintf(arg, sizeof(arg), " buntos.lk_bootreason=%s", tb375fc_lk_bootreason);
	strlcat(boot_command_line, arg, COMMAND_LINE_SIZE);
}

static int __init tb375fc_lk_fdt_init(void)
{
	static __ro_after_init BIN_ATTR_SIMPLE_ADMIN_RO(lk_fdt);
	struct kobject *dir;
	void *fdt;
	int ret;

	if (!tb375fc_lk_fdt_size)
		return 0;
	fdt = memremap(tb375fc_lk_fdt_phys, tb375fc_lk_fdt_size, MEMREMAP_WB);
	if (!fdt)
		return -ENOMEM;
	/* Show nothing rather than a tree that something wrote over */
	if (crc32_be(~0, fdt, tb375fc_lk_fdt_size) != tb375fc_lk_fdt_crc) {
		pr_warn("buntos: the bootloader's tree changed after boot, not creating lk_fdt\\n");
		memunmap(fdt);
		return 0;
	}
	dir = kobject_create_and_add("buntos", firmware_kobj);
	if (!dir) {
		memunmap(fdt);
		return -ENOMEM;
	}
	bin_attr_lk_fdt.private = fdt;
	bin_attr_lk_fdt.size = tb375fc_lk_fdt_size;
	ret = sysfs_create_bin_file(dir, &bin_attr_lk_fdt);
	if (ret) {
		kobject_put(dir);
		memunmap(fdt);
	}
	return ret;
}
late_initcall(tb375fc_lk_fdt_init);

/*
 * The values LK fills in for this device (installer and recovery design 3.1 (2)). A writable
 * copy of the built-in tree takes them from the bootloader's tree, so that one boot image fits
 * other units: memory, LK's carve-outs in /reserved-memory (but its framebuffer and pstore,
 * which the board tree has), the connsys and GPUEB firmware addresses and the fuse copy. Every
 * value is read and checked before the copy changes. The copy is not __initdata because
 * /sys/firmware/fdt reads it after boot. Its size is the built-in tree's plus 64 KiB.
 *
 * Changed 2026-12-11: outside normal boot (mode 0) LK starts less firmware. In recovery (2) and
 * power-off charging (8, 9) it starts no connsys, and then leaves its values out or zero (in
 * recovery the stock tree's one-cell 0 emi-addr and no wifi memory-region, seen on #381) and
 * does not carve out its memory. GPUEB was filled in even in recovery on the reference tablet;
 * a mode that leaves it empty is handled the same way. Whatever uses a group LK left empty is
 * turned off, and the group goes back to the board tree's values (emi-addr 0, no GPUEB memory,
 * no wifi memory-region). A group LK did fill in is checked and merged as in normal boot. This
 * is what the stock recovery kernel gets: it boots with LK's tree as it is.
 *
 * Changed 2026-12-11 (device values out of the built-in tree): until now the built-in tree
 * carried what LK wrote on the reference tablet, and any value that did not fit meant booting
 * that tree as it is. It carries no device's values any more, so it is never booted as it is:
 * - memory, carve-outs and the fuse copy must come from LK. Without them nothing is safe to
 *   boot with (the kernel would map firmware memory, and the thermal sensors would have no
 *   calibration), so tb375fc_merged_fdt() restarts and LK goes back to Android after seven tries.
 * - a connsys or GPUEB group LK left empty or filled in wrongly (a bad length, half of a group)
 *   is turned off with its users in any mode, which is safe because every carve-out is LK's.
 *   It warns unless the mode is one where LK leaves groups empty. Before, in normal boot such a
 *   group made the whole merge fall back.
 */
#define TB375FC_FDT_SIZE @FDT_SIZE@
#define TB375FC_MAX_CARVEOUTS 96

static u8 tb375fc_fdt[TB375FC_FDT_SIZE] __aligned(8);

struct tb375fc_carveout {
	int node;	/* in the bootloader's tree */
	u64 addr;
	bool wifi;	/* the one /wifi@18000000 memory-region points at */
};
static struct tb375fc_carveout tb375fc_carveouts[TB375FC_MAX_CARVEOUTS] __initdata;

/* A property whose length is between min and max bytes, else NULL */
static const void *__init tb375fc_prop(const void *fdt, int node, const char *name, int min, int max,
				       int *lenp)
{
	const void *v;
	int len;

	if (node < 0)
		return NULL;
	v = fdt_getprop(fdt, node, name, &len);
	if (!v || len < min || len > max)
		return NULL;
	if (lenp)
		*lenp = len;
	return v;
}

static bool __init tb375fc_cells_2_2(const void *fdt, int node)
{
	const fdt32_t *a = tb375fc_prop(fdt, node, "#address-cells", 4, 4, NULL);
	const fdt32_t *s = tb375fc_prop(fdt, node, "#size-cells", 4, 4, NULL);

	return a && s && fdt32_to_cpu(*a) == 2 && fdt32_to_cpu(*s) == 2;
}

/*
 * LK's name with '_' as '-', in lower case, and the address as the unit address, the names the
 * reference tablet's carve-outs had in the built-in tree. Changed 2026-12-11: gen_dts.py, which
 * wrote them there, is gone with them.
 */
static int __init tb375fc_carveout_name(char *out, int size, const char *lk_name, u64 addr)
{
	int n, i;

	if (!lk_name)
		return -FDT_ERR_BADSTRUCTURE;
	n = snprintf(out, size, "%s@%llx", lk_name, (unsigned long long)addr);
	if (n < 0 || n >= size)
		return -FDT_ERR_NOSPACE;
	for (i = 0; lk_name[i]; i++)
		out[i] = out[i] == '_' ? '-' : tolower(out[i]);
	return 0;
}

/*
 * Changed 2026-12-11: an 8-byte value LK fills in for firmware it started. 1 when it is there
 * and not zero, 0 when it, its node or its value is missing or zero (LK did not start that
 * firmware), -FDT_ERR_BADVALUE for any other length or a non-zero one-cell value.
 */
static int __init tb375fc_lk_u64(const void *fdt, int node, const char *name, const void **v)
{
	int len = 0;

	*v = node < 0 ? NULL : fdt_getprop(fdt, node, name, &len);
	if (!*v)
		return 0;
	/* Changed 2026-12-11 (#381 in recovery): LK leaves the stock tree's one-cell 0 in place */
	if (len == 4 && !fdt32_ld(*v))
		return 0;
	if (len != 8)
		return -FDT_ERR_BADVALUE;
	return get_unaligned_be64(*v) != 0;
}

/* Changed 2026-12-11: a property that is already gone is fine */
static int __init tb375fc_delprop(void *fdt, int node, const char *name)
{
	int err = fdt_delprop(fdt, node, name);

	return err == -FDT_ERR_NOTFOUND ? 0 : err;
}

/* Changed 2026-12-11: status "disabled" on every node with this compatible; none is fine */
static int __init tb375fc_disable(void *fdt, const char *compatible)
{
	int node = -1, err;

	/* The node keeps its offset when its own property grows, so the search goes on from it */
	while ((node = fdt_node_offset_by_compatible(fdt, node, compatible)) >= 0) {
		err = fdt_setprop_string(fdt, node, "status", "disabled");
		if (err)
			return err;
	}
	return node == -FDT_ERR_NOTFOUND ? 0 : node;
}

#define TB375FC_FAIL(_what, _err)	\\
	do {				\\
		what = (_what);		\\
		err = (_err);		\\
		goto fail;		\\
	} while (0)

static void *__init tb375fc_merge_lk(const void *builtin, const void *lk)
{
	const void *mem, *emi, *gpueb_addr, *gpueb_size, *devinfo;
	int mem_len, devinfo_len, n = 0, i, j, node, res, err = 0;
	int connsys, gpueb, gpueb_size_set;
	struct tb375fc_carveout c;
	const fdt32_t *ph;
	const char *what, *connsys_what = "connsys emi-addr";
	u32 mode, wifi_lk = 0, wifi_ph = 0;
	bool partial, connsys_on, gpueb_on;
	char name[96], mode_name[16];
	void *dst = tb375fc_fdt;

	if (!lk) {
		/* Changed 2026-12-11: nothing to fall back to any more */
		pr_warn("buntos: cannot boot: no tree from the bootloader, restarting\\n");
		return NULL;
	}
	if (fdt_check_header(lk) || fdt_check_header(builtin))
		TB375FC_FAIL("tree header", -FDT_ERR_BADSTRUCTURE);
	if (!tb375fc_cells_2_2(lk, 0) || !tb375fc_cells_2_2(builtin, 0))
		TB375FC_FAIL("root #address-cells, #size-cells", -FDT_ERR_BADNCELLS);
	/* Changed 2026-12-11: only a known mode other than normal leaves groups empty on purpose */
	mode = tb375fc_lk_bootmode_of(lk);
	partial = mode != 0 && mode != U32_MAX;

	/* Read and check every value first: memory, the fuse copy and the carve-outs must be there */
	node = fdt_node_offset_by_prop_value(lk, -1, "device_type", "memory", sizeof("memory"));
	mem = tb375fc_prop(lk, node, "reg", 16, 16 * 16, &mem_len);
	if (!mem || mem_len % 16)
		TB375FC_FAIL("memory reg", -FDT_ERR_BADVALUE);
	node = fdt_path_offset(lk, "/chosen");
	devinfo = tb375fc_prop(lk, node, "atag,devinfo", 1, TB375FC_FDT_SIZE, &devinfo_len);
	if (!devinfo)
		TB375FC_FAIL("fuse copy", -FDT_ERR_NOTFOUND);
	/*
	 * Changed 2026-12-11: connsys and GPUEB are each 1 (filled in), 0 (left empty) or a libfdt
	 * error (filled in wrongly). Anything but 1 turns the group off further down instead of
	 * stopping the merge.
	 */
	connsys = tb375fc_lk_u64(lk, fdt_path_offset(lk, "/consys@18000000"), "emi-addr", &emi);
	if (connsys > 0) {
		node = fdt_path_offset(lk, "/wifi@18000000");
		ph = tb375fc_prop(lk, node, "memory-region", 4, 4, NULL);
		wifi_lk = ph ? fdt32_to_cpu(*ph) : 0;
		if (!wifi_lk || wifi_lk == (u32)-1) {
			wifi_lk = 0;
			connsys = -FDT_ERR_BADPHANDLE;
			connsys_what = "wifi memory-region";
		}
	}
	node = fdt_path_offset(lk, "/soc/gpueb@13c00000");
	gpueb = tb375fc_lk_u64(lk, node, "gpueb_mem_addr", &gpueb_addr);
	gpueb_size_set = tb375fc_lk_u64(lk, node, "gpueb_mem_size", &gpueb_size);
	/* Both or neither: a bad size, or one of the two without the other, is the group's error */
	if (gpueb >= 0 && gpueb != gpueb_size_set)
		gpueb = gpueb_size_set < 0 ? gpueb_size_set : -FDT_ERR_BADVALUE;

	res = fdt_path_offset(lk, "/reserved-memory");
	if (!tb375fc_cells_2_2(lk, res))
		TB375FC_FAIL("/reserved-memory", res < 0 ? res : -FDT_ERR_BADNCELLS);
	fdt_for_each_subnode(node, lk, res) {
		const char *nm = fdt_get_name(lk, node, NULL);
		const void *reg = tb375fc_prop(lk, node, "reg", 16, 16, NULL);

		/* One 16-byte reg; the board tree has LK's framebuffer and pstore already */
		if (!nm || !reg || !strcmp(nm, "mblock-14-framebuffer") || !strcmp(nm, "mblock-2-pstore"))
			continue;
		if (n == TB375FC_MAX_CARVEOUTS)
			TB375FC_FAIL("carve-outs (too many)", -FDT_ERR_NOSPACE);
		c.node = node;
		c.addr = get_unaligned_be64(reg);
		/* Changed 2026-12-11: without connsys wifi_lk is 0, which a node without a phandle also gives */
		c.wifi = wifi_lk && fdt_get_phandle(lk, node) == wifi_lk;
		/* Highest address first: each new node goes first, so the copy lists them lowest first */
		for (j = n++; j > 0 && tb375fc_carveouts[j - 1].addr < c.addr; j--)
			tb375fc_carveouts[j] = tb375fc_carveouts[j - 1];
		tb375fc_carveouts[j] = c;
	}
	if (node != -FDT_ERR_NOTFOUND)
		TB375FC_FAIL("/reserved-memory", node);
	/* Changed 2026-12-11: no carve-outs at all is its own failure; one wifi carve-out only with connsys */
	if (!n)
		TB375FC_FAIL("carve-outs (none)", -FDT_ERR_NOTFOUND);
	for (i = j = 0; i < n; i++)
		j += tb375fc_carveouts[i].wifi;
	if (connsys > 0 && j != 1) {
		connsys = -FDT_ERR_NOTFOUND;
		connsys_what = "wifi carve-out";
	}
	/* Changed 2026-12-11: from here on a group is either merged or off */
	connsys_on = connsys > 0;
	gpueb_on = gpueb > 0;

	/* Then change the copy */
	err = fdt_open_into(builtin, dst, TB375FC_FDT_SIZE);
	if (err)
		TB375FC_FAIL("copy of the built-in tree", err);
	node = fdt_node_offset_by_prop_value(dst, -1, "device_type", "memory", sizeof("memory"));
	err = node < 0 ? node : fdt_setprop(dst, node, "reg", mem, mem_len);
	if (err)
		TB375FC_FAIL("memory reg", err);
	/* Changed 2026-12-11: a group that is off gets the board tree's values back */
	node = fdt_node_offset_by_compatible(dst, -1, "mediatek,mt6897-consys");
	if (node < 0)
		err = node;
	else if (connsys_on)
		err = fdt_setprop(dst, node, "emi-addr", emi, 8);
	else
		err = fdt_setprop_u64(dst, node, "emi-addr", 0);
	if (err)
		TB375FC_FAIL("connsys emi-addr", err);
	node = fdt_node_offset_by_compatible(dst, -1, "mediatek,mt6897-gpufreq");
	if (node < 0)
		err = node;
	else if (gpueb_on)
		err = fdt_setprop(dst, node, "gpueb_mem_addr", gpueb_addr, 8);
	else
		err = tb375fc_delprop(dst, node, "gpueb_mem_addr");
	if (!err)
		err = gpueb_on ? fdt_setprop(dst, node, "gpueb_mem_size", gpueb_size, 8) :
				 tb375fc_delprop(dst, node, "gpueb_mem_size");
	if (err)
		TB375FC_FAIL("GPUEB memory", err);
	node = fdt_path_offset(dst, "/chosen");
	err = node < 0 ? node : fdt_setprop(dst, node, "atag,devinfo", devinfo, devinfo_len);
	if (err)
		TB375FC_FAIL("fuse copy", err);

	/* The wifi carve-out keeps a phandle the built-in tree gives wifi; a tree without one gets a new one */
	node = fdt_node_offset_by_compatible(dst, -1, "mediatek,mt6897-wifi");
	if (node < 0)
		TB375FC_FAIL("wifi node", node);
	/* Changed 2026-12-11: only with connsys; otherwise no carve-out is the wifi one */
	if (connsys_on) {
		ph = tb375fc_prop(dst, node, "memory-region", 4, 4, NULL);
		wifi_ph = ph ? fdt32_to_cpu(*ph) : 0;
		err = wifi_ph ? 0 : fdt_generate_phandle(dst, &wifi_ph);
		if (err)
			TB375FC_FAIL("wifi phandle", err);
	}

	/*
	 * Drop the built-in tree's own mblock-* carve-outs. Changed 2026-12-11: the built-in tree
	 * should have none any more (build-test.sh stops on them); an older one had the reference
	 * tablet's.
	 */
	res = fdt_path_offset(dst, "/reserved-memory");
	if (!tb375fc_cells_2_2(dst, res))
		TB375FC_FAIL("built-in /reserved-memory", res < 0 ? res : -FDT_ERR_BADNCELLS);
	node = fdt_first_subnode(dst, res);
	while (node >= 0) {
		const char *nm = fdt_get_name(dst, node, NULL);

		if (nm && !strncmp(nm, "mblock-", 7)) {
			err = fdt_del_node(dst, node);
			if (err)
				TB375FC_FAIL("old carve-out", err);
			node = fdt_first_subnode(dst, res);
		} else {
			node = fdt_next_subnode(dst, node);
		}
	}
	if (node != -FDT_ERR_NOTFOUND)
		TB375FC_FAIL("built-in /reserved-memory", node);

	for (i = 0; i < n; i++) {
		const struct tb375fc_carveout *e = &tb375fc_carveouts[i];
		/* Changed 2026-12-11: a wifi carve-out found before connsys was turned off is a plain one */
		bool wifi = connsys_on && e->wifi;

		err = tb375fc_carveout_name(name, sizeof(name), fdt_get_name(lk, e->node, NULL), e->addr);
		if (err)
			TB375FC_FAIL("carve-out name", err);
		node = fdt_add_subnode(dst, res, name);
		if (node < 0)
			TB375FC_FAIL("carve-out", node);
		err = fdt_setprop(dst, node, "reg", fdt_getprop(lk, e->node, "reg", NULL), 16);
		if (!err && fdt_getprop(lk, e->node, "no-map", NULL))
			err = fdt_setprop_empty(dst, node, "no-map");
		if (!err && wifi)
			err = fdt_setprop_string(dst, node, "compatible", "shared-dma-pool");
		if (!err && wifi)
			err = fdt_setprop_u32(dst, node, "phandle", wifi_ph);
		if (err)
			TB375FC_FAIL("carve-out", err);
	}
	/*
	 * Changed 2026-12-11: without connsys the wifi memory-region would point at a carve-out
	 * that is not there, so it goes, and the users of connsys are turned off.
	 */
	node = fdt_node_offset_by_compatible(dst, -1, "mediatek,mt6897-wifi");
	if (node < 0)
		err = node;
	else if (connsys_on)
		err = fdt_setprop_u32(dst, node, "memory-region", wifi_ph);
	else
		err = tb375fc_delprop(dst, node, "memory-region");
	if (err)
		TB375FC_FAIL("wifi memory-region", err);
	if (!connsys_on) {
		err = tb375fc_disable(dst, "mediatek,mt6897-consys");
		if (!err)
			err = tb375fc_disable(dst, "mediatek,mt6897-wifi");
		if (!err)
			err = tb375fc_disable(dst, "mediatek,mt6897-bluetooth");
		if (err)
			TB375FC_FAIL("connsys off", err);
	}
	/* Changed 2026-12-11: the GPU's clocks and power domain are the GPUEB's */
	if (!gpueb_on) {
		err = tb375fc_disable(dst, "mediatek,mt6897-gpufreq");
		if (!err)
			err = tb375fc_disable(dst, "mediatek,mt6897-mali");
		if (err)
			TB375FC_FAIL("GPUEB off", err);
	}
	err = fdt_pack(dst);
	if (err)
		TB375FC_FAIL("packed tree", err);
	/*
	 * Changed 2026-12-11: a group that is off says why, unless the mode is one where LK leaves
	 * it empty. These come only now, once the merge has gone through.
	 */
	if (connsys < 0)
		pr_warn("buntos: connsys, Wi-Fi and Bluetooth are off: the bootloader's %s did not fit (%d)\\n",
			connsys_what, connsys);
	else if (!connsys && !partial)
		pr_warn("buntos: connsys, Wi-Fi and Bluetooth are off: the bootloader left the connsys emi-addr empty\\n");
	if (gpueb < 0)
		pr_warn("buntos: GPUEB and the GPU are off: the bootloader's GPUEB memory did not fit (%d)\\n", gpueb);
	else if (!gpueb && !partial)
		pr_warn("buntos: GPUEB and the GPU are off: the bootloader left the GPUEB memory empty\\n");
	/*
	 * Changed 2026-12-11: the normal boot line is as before; otherwise it says what is off.
	 * "merged", not "too", which read as "off too" in the first check.
	 */
	if (connsys_on && gpueb_on) {
		pr_info("buntos: the bootloader's memory, %d carve-outs, connsys, GPUEB and fuse values are in the tree\\n", n);
	} else {
		if (mode == U32_MAX)
			snprintf(mode_name, sizeof(mode_name), "unknown");
		else
			snprintf(mode_name, sizeof(mode_name), "%u", mode);
		pr_info("buntos: boot mode %s: the bootloader's memory, %d carve-outs and fuse values are in the tree; connsys %s, GPUEB %s\\n",
			mode_name, n, connsys_on ? "merged" : "off", gpueb_on ? "merged" : "off");
	}
	return dst;

fail:
	/* Changed 2026-12-11: the built-in tree has no device values to fall back to */
	pr_warn("buntos: cannot boot: the bootloader's %s did not fit (%d), restarting\\n", what, err);
	return NULL;
}

/*
 * Changed 2026-12-11 (device values out of the built-in tree): the merged copy, or a restart.
 * The built-in tree has no device's memory map or fuse copy, so it is never booted as it is.
 * The psci driver is not up this early, so the firmware is asked directly: PSCI SYSTEM_RESET
 * over SMC, the method in the tree, the call the psci driver makes for a normal reboot. LK
 * counts each try against slot b and goes back to Android after seven.
 */
static void *__init tb375fc_merged_fdt(const void *builtin, const void *lk)
{
	struct arm_smccc_res res;
	void *fdt = tb375fc_merge_lk(builtin, lk);

	if (fdt)
		return fdt;
	arm_smccc_smc(PSCI_0_2_FN_SYSTEM_RESET, 0, 0, 0, 0, 0, 0, 0, &res);
	/* Only if the firmware refuses: wait here rather than boot without a memory map */
	for (;;)
		wfi();
}

static void __init setup_machine_fdt(phys_addr_t dt_phys)
{
	int size = 0;
	void *dt_virt;
	const char *name;

	/* Read why the bootloader started before its tree is dropped */
	tb375fc_lk_boot_info(dt_phys);

	/*
	 * Test kernel: the built-in tree with this device's values from the bootloader's.
	 * Changed 2026-12-11: never the built-in tree as it is; tb375fc_merged_fdt() restarts instead.
	 */
	dt_virt = tb375fc_merged_fdt(__tb375fc_dtb, tb375fc_lk_fdt_virt);
	dt_phys = __pa_symbol(tb375fc_fdt);

'''
old2 = '''	/* Early fixups are done, map the FDT as read-only now */
	fixmap_remap_fdt(dt_phys, &size, PAGE_KERNEL_RO);

'''
new2 = '''	/* The built-in bootargs are in boot_command_line now */
	tb375fc_lk_cmdline();

'''
# 바뀐 곳(2026-12-10): LK 값 합치기(설계안 3.1절 (2)). 합친 사본을 담을 버퍼는 내장 트리 크기에 64 KiB를 더해 잡는다.
# 넘치면 합치기가 실패하고 내장 트리 그대로 켠다(커널 기록에 까닭이 남는다)
fdt_size = (os.path.getsize(dtb) + 0x10000 + 0xfff) & ~0xfff
assert new1.count('@FDT_SIZE@') == 1
new1 = new1.replace('@FDT_SIZE@', hex(fdt_size))
assert s.count(old1) == 1 and s.count(old2) == 1 and s.count(inc) == 1
# 바뀐 곳(2026-12-09): LK 트리를 내놓는 데 crc32, kobject, sysfs를 더 쓴다
# 바뀐 곳(2026-12-11): 합치지 못하면 PSCI로 다시 켠다(arm-smccc, psci). PSCI_0_2_FN_SYSTEM_RESET은 uapi/linux/psci.h에 있고
# 7.2의 linux/psci.h는 그 헤더를 넣지 않는다. 처음(912a2f2)에는 linux/psci.h만 넣어 맥 빌드에서 setup.c가 컴파일되지 않았다
# (단위 시험은 kshim.h가 상수를 따로 정의해 못 봤다. 이제 tests/run.sh가 넣은 코드가 쓰는 이름마다 헤더를 본다)
s = s.replace(inc, inc + '#include <linux/arm-smccc.h>\n#include <linux/crc32.h>\n#include <linux/ctype.h>\n#include <linux/io.h>\n'
              '#include <linux/kobject.h>\n#include <linux/libfdt.h>\n#include <linux/psci.h>\n#include <linux/sysfs.h>\n'
              '#include <linux/unaligned.h>\n#include <uapi/linux/psci.h>\n')
s = s.replace(old1, new1).replace(old2, new2)
open(p, 'w').write(s)
# REUSE-IgnoreStart
open(t + '/arch/arm64/kernel/tb375fc-dtb.S', 'w').write(f'''/* SPDX-License-Identifier: GPL-2.0 */
	.section .rodata, "a"
	.balign 8
	.globl __tb375fc_dtb
__tb375fc_dtb:
	.incbin "{dtb}"
''')
# REUSE-IgnoreEnd
m = t + '/arch/arm64/kernel/Makefile'
ms = open(m).read()
if 'tb375fc-dtb.o' not in ms:
    ms += '\nobj-y += tb375fc-dtb.o\n'
    open(m, 'w').write(ms)
print('적용')
