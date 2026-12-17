// SPDX-FileCopyrightText: 2026 buntOS contributors
// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * LK 값 합치기(tb375fc_merge_lk, 설치기·복구 설계안 3.1절 (2))의 단위 시험. run.sh가 builtin-dtb.py로 고친 setup.c에서
 * 넣은 코드만 떠서 extracted.c로 두고, 커널 함수 흉내(kshim.h)와 커널 작업 트리의 libfdt로 함께 컴파일한다.
 * 내장 트리와 LK 트리는 시험마다 libfdt로 만든다. 모양은 기기의 것을 줄였다. 내장 트리는 보드 dts 모양(지금)과, 거기에
 * 기준 기기 값(mblock-*, 펌웨어 주소, 퓨즈 사본)을 더한 옛 모양(2026-12-10까지) 둘이다. LK 트리는 합치기가 읽는 자리
 * (/consys@18000000, /wifi@18000000, /soc/gpueb@13c00000 등)를 갖는다.
 * 보는 것:
 * - 기준 기기: 지금 내장 트리로 합치면 옛 내장 트리와 phandle 번호만 다르고, 옛 내장 트리로 합치면 바이트까지 같다
 * - 다른 기기(메모리 12 GiB, 예약 영역이 하나 빠지고 하나 늘고 wifi 자리가 옮김, 펌웨어 주소·퓨즈 사본이 다름):
 *   합친 트리가 LK 값을 갖고 기준 기기의 mblock-*이 하나도 남지 않으며 wifi의 memory-region이 새 자리를 가리킨다
 * 바뀐 곳(2026-12-11): 부팅 모드(/chosen atag,boot). 보통(0)이 아니면 LK가 connsys·GPUEB를 비울 수 있다
 * - 복구(2), 기기에서 뜬 모양(#381): emi-addr이 4바이트 0, wifi memory-region 없음, connsys·wifi 예약 영역 없음,
 *   GPUEB는 채움. 메모리·예약 영역·퓨즈 사본·GPUEB는 LK 것이 되고 consys·wifi·bluetooth만 꺼진다
 * - 복구(2), connsys·GPUEB 둘 다 빈 모양(가정): 메모리·예약 영역·퓨즈 사본은 LK 것이 되고,
 *   consys·wifi·bluetooth·gpufreq·gpu가 꺼지며, 꺼진 묶음은 보드 dts의 값(emi-addr 0, GPUEB 메모리·wifi
 *   memory-region 없음)으로 돌아가고 가리킬 곳 없는 phandle이 남지 않는다. 없는 것과 0은 같게 다룬다
 * - 꺼진 채 충전(8·9): connsys만 꺼지고 GPUEB 값은 LK 것이 된다
 * - 보통이 아닌 모드라도 LK가 채운 묶음은 보통처럼 맞춰 보고 합친다
 * 바뀐 곳(2026-12-11, 시험 dts에서 기기 값을 뺌): 내장 트리를 그대로 켜는 일이 없어졌다
 * - 묶음이 맞지 않으면(보통 부팅이나 모르는 모드에서 비거나 0, 어느 모드든 반만 차거나 길이가 틀림) 합치기는 되고
 *   그 묶음을 쓰는 노드만 꺼지며 까닭을 경고로 남긴다. 보통이 아닌 모드에서 빈 묶음은 경고하지 않는다
 * - 메모리·예약 영역·퓨즈 사본을 못 받거나 사본에 안 들어가면(값이 없거나 길이가 틀림, 셀 수, 너무 많은 예약 영역,
 *   이름 겹침, 버퍼가 모자람, 깨진 머리, 내장 트리에 노드가 없음) tb375fc_merged_fdt()가 PSCI SYSTEM_RESET을 부른다.
 *   경고는 하나, 내장 트리는 그대로다. 합치면 부르지 않는다. 실패 뒤의 합치기도 처음처럼 된다
 * - 굽기 전 확인의 맞대기: phandle 번호만 다른 것은 같고, 다른 노드를 가리키거나 값·길이가 다르면 다르다
 */
#include "kshim.h"
#include "extracted.c"

static int failures;

#define CHECK(cond, ...)                                           \
	do {                                                       \
		if (!(cond)) {                                     \
			failures++;                                \
			printf("    실패: " __VA_ARGS__);              \
			printf("  (%s:%d)\n", __FILE__, __LINE__); \
		}                                                  \
	} while (0)

#define TREE_SIZE 0x8000
#define LK_SIZE 0x20000 /* 합칠 버퍼보다 큰 퓨즈 사본을 담을 만큼 */
static u8 builtin[TREE_SIZE] __attribute__((aligned(8)));
static u8 lk[LK_SIZE] __attribute__((aligned(8)));
static u8 builtin_before[TREE_SIZE];

struct carve {
	const char *lk_name; /* LK의 이름(밑줄, 대문자 그대로) */
	const char *name;    /* 합친 트리의 이름(옛 내장 트리의 이름과 같다) */
	u64 addr, size;
	int nomap, wifi;
};

/* 기기의 일부. 순서를 일부러 섞었다(LK는 주소 차례로 두지 않는다) */
static const struct carve ref[] = {
	{ "mblock-24-tee_reserved", "mblock-24-tee-reserved@70000000", 0x70000000, 0x5000000, 1, 0 },
	{ "mblock-1-aee_debug_kinfo", "mblock-1-aee-debug-kinfo@48080000", 0x48080000, 0x10000, 1, 0 },
	{ "mblock-38-shared_dma_pool-wifi_reserve_memory_dma", "mblock-38-shared-dma-pool-wifi-reserve-memory-dma@8d900000",
	  0x8d900000, 0x1400000, 1, 1 },
	{ "mblock-5-aee_lk", "mblock-5-aee-lk@7e000000", 0x7e000000, 0x800000, 0, 0 },
	{ "mblock-37-consys_emi_reserved", "mblock-37-consys-emi-reserved@8cc00000", 0x8cc00000, 0xd00000, 1, 0 },
};
#define NREF (int)(sizeof(ref) / sizeof(ref[0]))

/* 다른 기기: tee가 없고 gz가 늘고 wifi가 옮겼다 */
static const struct carve other[] = {
	{ "mblock-1-aee_debug_kinfo", "mblock-1-aee-debug-kinfo@48080000", 0x48080000, 0x10000, 1, 0 },
	{ "mblock-38-shared_dma_pool-wifi_reserve_memory_dma", "mblock-38-shared-dma-pool-wifi-reserve-memory-dma@2c0000000",
	  0x2c0000000ULL, 0x1400000, 1, 1 },
	{ "mblock-5-aee_lk", "mblock-5-aee-lk@7e000000", 0x7e000000, 0x800000, 0, 0 },
	{ "mblock-29-GZ_Reserved", "mblock-29-gz-reserved@60000000", 0x60000000, 0x2000000, 1, 0 },
	{ "mblock-37-consys_emi_reserved", "mblock-37-consys-emi-reserved@8cc00000", 0x8cc00000, 0xd00000, 1, 0 },
};
#define NOTHER (int)(sizeof(other) / sizeof(other[0]))

/* 바뀐 곳(2026-12-11): 복구 모드(2)의 다른 기기. LK가 connsys·GPUEB를 올리지 않아 wifi·consys 자리가 없다 */
static const struct carve rec[] = {
	{ "mblock-1-aee_debug_kinfo", "mblock-1-aee-debug-kinfo@48080000", 0x48080000, 0x10000, 1, 0 },
	{ "mblock-5-aee_lk", "mblock-5-aee-lk@7e000000", 0x7e000000, 0x800000, 0, 0 },
	{ "mblock-29-GZ_Reserved", "mblock-29-gz-reserved@60000000", 0x60000000, 0x2000000, 1, 0 },
};
#define NREC (int)(sizeof(rec) / sizeof(rec[0]))

/* 꺼진 채 충전(8·9)의 다른 기기: connsys 자리만 없다 */
static const struct carve chg[] = {
	{ "mblock-1-aee_debug_kinfo", "mblock-1-aee-debug-kinfo@48080000", 0x48080000, 0x10000, 1, 0 },
	{ "mblock-5-aee_lk", "mblock-5-aee-lk@7e000000", 0x7e000000, 0x800000, 0, 0 },
	{ "mblock-43-me_gpueb_shared", "mblock-43-me-gpueb-shared@2a0000000", 0x2a0000000ULL, 0x200000, 1, 0 },
};
#define NCHG (int)(sizeof(chg) / sizeof(chg[0]))

#define REF_EMI 0x8cc00000ULL
#define REF_GPUEB_ADDR 0x7fe70000ULL
#define REF_GPUEB_SIZE 0x180000ULL
#define WIFI_PHANDLE 0x40 /* 내장 트리의 wifi_dma (dtc가 준 값처럼) */
#define LK_WIFI_PHANDLE 0x123

static void must(int err, const char *what)
{
	if (err < 0) {
		printf("    시험 트리를 만들지 못했다: %s: %s\n", what, fdt_strerror(err));
		exit(2);
	}
}

static int node(void *fdt, const char *parent, const char *name)
{
	int off = fdt_path_offset(fdt, parent);

	must(off, parent);
	off = fdt_add_subnode(fdt, off, name);
	must(off, name);
	return off;
}

static int at(void *fdt, const char *path)
{
	int off = fdt_path_offset(fdt, path);

	must(off, path);
	return off;
}

static void reg(void *fdt, int off, u64 addr, u64 size)
{
	fdt64_t r[2] = { cpu_to_fdt64(addr), cpu_to_fdt64(size) };

	must(fdt_setprop(fdt, off, "reg", r, sizeof(r)), "reg");
}

static void cells(void *fdt, int off, u32 a, u32 s)
{
	must(fdt_setprop_u32(fdt, off, "#address-cells", a), "#address-cells");
	must(fdt_setprop_u32(fdt, off, "#size-cells", s), "#size-cells");
}

static void u64prop(void *fdt, const char *path, const char *name, u64 v)
{
	must(fdt_setprop_u64(fdt, at(fdt, path), name, v), name);
}

static void devinfo(void *fdt, const char *path, int len, u8 fill)
{
	u8 *v;

	must(fdt_setprop_placeholder(fdt, at(fdt, path), "atag,devinfo", len, (void **)&v), "atag,devinfo");
	memset(v, fill, len);
}

struct builtin_opts {
	int device_values; /* 옛 모양: 기준 기기 값(mblock-*, 펌웨어 주소, wifi memory-region, 퓨즈 사본)이 있다 */
	int no_consys, no_reserved;
};

/* 내장 트리: 보드 dts + test-stage. 옛 모양이면 2026-12-10까지 시험 dts에 있던 기준 기기 값을 더한다 */
static void make_builtin(const struct builtin_opts *o)
{
	void *f = builtin;
	int off;

	memset(builtin, 0, sizeof(builtin));
	must(fdt_create_empty_tree(f, TREE_SIZE), "빈 트리");
	cells(f, 0, 2, 2);
	must(fdt_setprop_string(f, 0, "model", "Lenovo TB375FC"), "model");
	node(f, "/", "chosen");
	must(fdt_setprop_string(f, at(f, "/chosen"), "bootargs", "console=tty0 root=PARTLABEL=buntos"), "bootargs");
	if (o->device_values)
		devinfo(f, "/chosen", 0x200, 0x11);
	off = node(f, "/", "memory@40000000");
	must(fdt_setprop_string(f, off, "device_type", "memory"), "device_type");
	reg(f, at(f, "/memory@40000000"), 0x40000000, 0x200000000ULL);
	if (!o->no_reserved) {
		off = node(f, "/", "reserved-memory");
		cells(f, off, 2, 2);
		must(fdt_setprop_empty(f, at(f, "/reserved-memory"), "ranges"), "ranges");
		off = node(f, "/reserved-memory", "framebuffer@fc16f000");
		reg(f, off, 0xfc16f000, 0x3e90000);
		must(fdt_setprop_empty(f, at(f, "/reserved-memory/framebuffer@fc16f000"), "no-map"), "no-map");
		off = node(f, "/reserved-memory", "ramoops@48090000");
		must(fdt_setprop_string(f, off, "compatible", "ramoops"), "compatible");
		reg(f, at(f, "/reserved-memory/ramoops@48090000"), 0x48090000, 0xe0000);
		for (int i = 0; o->device_values && i < NREF; i++) {
			char path[128];

			off = node(f, "/reserved-memory", ref[i].name);
			snprintf(path, sizeof(path), "/reserved-memory/%s", ref[i].name);
			if (ref[i].wifi)
				must(fdt_setprop_string(f, off, "compatible", "shared-dma-pool"), "compatible");
			reg(f, at(f, path), ref[i].addr, ref[i].size);
			if (ref[i].nomap)
				must(fdt_setprop_empty(f, at(f, path), "no-map"), "no-map");
			if (ref[i].wifi)
				must(fdt_setprop_u32(f, at(f, path), "phandle", WIFI_PHANDLE), "phandle");
		}
	}
	off = node(f, "/", "soc");
	cells(f, off, 2, 2);
	/* 다른 phandle이 있는 노드: 새 phandle이 이것과 겹치면 안 된다 */
	off = node(f, "/soc", "pinctrl@10005000");
	must(fdt_setprop_u32(f, off, "phandle", 0x77), "phandle");
	off = node(f, "/soc", "wifi@18000000");
	must(fdt_setprop_string(f, off, "compatible", "mediatek,mt6897-wifi"), "compatible");
	/* 바뀐 곳(2026-12-11): test-stage.dtsi처럼 켜 둔다. 복구·충전 모드에서 끄는지 본다 */
	must(fdt_setprop_string(f, at(f, "/soc/wifi@18000000"), "status", "okay"), "status");
	if (o->device_values)
		must(fdt_setprop_u32(f, at(f, "/soc/wifi@18000000"), "memory-region", WIFI_PHANDLE), "memory-region");
	if (!o->no_consys) {
		off = node(f, "/soc", "consys@18001000");
		must(fdt_setprop_string(f, off, "compatible", "mediatek,mt6897-consys"), "compatible");
		u64prop(f, "/soc/consys@18001000", "emi-addr", o->device_values ? REF_EMI : 0);
		must(fdt_setprop_string(f, at(f, "/soc/consys@18001000"), "status", "okay"), "status");
	}
	off = node(f, "/soc", "bluetooth@18800000");
	must(fdt_setprop_string(f, off, "compatible", "mediatek,mt6897-bluetooth"), "compatible");
	must(fdt_setprop_string(f, at(f, "/soc/bluetooth@18800000"), "status", "okay"), "status");
	off = node(f, "/soc", "gpu@13000000");
	must(fdt_setprop_string(f, off, "compatible", "mediatek,mt6897-mali"), "compatible");
	must(fdt_appendprop_string(f, at(f, "/soc/gpu@13000000"), "compatible", "arm,mali-valhall-csf"), "compatible");
	must(fdt_setprop_string(f, at(f, "/soc/gpu@13000000"), "status", "okay"), "status");
	off = node(f, "/soc", "gpueb@13c2fd1c");
	must(fdt_setprop_string(f, off, "compatible", "mediatek,mt6897-gpufreq"), "compatible");
	u64prop(f, "/soc/gpueb@13c2fd1c", "gpueb_mem_addr", o->device_values ? REF_GPUEB_ADDR : 0);
	u64prop(f, "/soc/gpueb@13c2fd1c", "gpueb_mem_size", o->device_values ? REF_GPUEB_SIZE : 0);
	must(fdt_setprop_string(f, at(f, "/soc/gpueb@13c2fd1c"), "status", "okay"), "status");
	must(fdt_pack(f), "pack");
	memcpy(builtin_before, builtin, sizeof(builtin));
}

struct lk_opts {
	const struct carve *carves;
	int n;
	u64 mem_size, emi, gpueb_addr, gpueb_size;
	int devinfo_len;
	u8 devinfo_fill;
	/* 망가뜨리기 */
	int no_emi, short_gpueb, mem_reg_len, no_memory, size_cells, no_wifi_region, wifi_without_phandle;
	int extra_carves;  /* 이름이 다른 예약 영역을 이만큼 더한다 */
	int twin;          /* 바뀐 이름이 겹치는 예약 영역을 하나 더한다 */
	/* 바뀐 곳(2026-12-11): 부팅 모드와 LK가 비운 묶음 */
	u32 bootmode;      /* /chosen atag,boot의 모드 */
	int no_atag_boot;  /* atag,boot가 없다(모드를 모름) */
	int short_atag_boot; /* atag,boot가 8바이트뿐이다 */
	int no_gpueb;      /* gpueb_mem_addr·size가 없다 */
	int half_gpueb;    /* gpueb_mem_addr만 있다 */
	int zero_emi, zero_gpueb; /* 값은 있는데 0이다 */
	int short_emi;     /* emi-addr가 4바이트다 */
	int emi_cell0;     /* emi-addr가 4바이트 0이다(복구 모드의 LK, #381에서 봄) */
	int no_devinfo;    /* 바뀐 곳(2026-12-11): 퓨즈 사본이 없다 */
	int wifi_on_size_only; /* wifi memory-region이 크기만 있는 예약 영역(8바이트 reg)을 가리킨다 */
};

static void make_lk(const struct lk_opts *o)
{
	void *f = lk;
	int off;

	memset(lk, 0, sizeof(lk));
	must(fdt_create_empty_tree(f, LK_SIZE), "빈 트리");
	cells(f, 0, 2, o->size_cells ? (u32)o->size_cells : 2);
	node(f, "/", "chosen");
	off = at(f, "/chosen");
	must(fdt_setprop_u64(f, off, "kaslr-seed", 0x1234), "kaslr-seed");
	/* 바뀐 곳(2026-12-11): LK처럼 세 번째 32비트 칸(리틀 엔디언)에 부팅 모드를 둔다 */
	if (!o->no_atag_boot) {
		u8 boot[12] = { 0x0c, 0, 0, 0, 0x02, 0x00, 0x41, 0x54 };

		boot[8] = o->bootmode & 0xff;
		boot[9] = (o->bootmode >> 8) & 0xff;
		boot[10] = (o->bootmode >> 16) & 0xff;
		boot[11] = (o->bootmode >> 24) & 0xff;
		must(fdt_setprop(f, at(f, "/chosen"), "atag,boot", boot, o->short_atag_boot ? 8 : 12), "atag,boot");
	}
	if (!o->no_devinfo)
		devinfo(f, "/chosen", o->devinfo_len ? o->devinfo_len : 0x200, o->devinfo_fill ? o->devinfo_fill : 0x11);
	if (!o->no_memory) {
		off = node(f, "/", "memory");
		must(fdt_setprop_string(f, off, "device_type", "memory"), "device_type");
		if (o->mem_reg_len) {
			u8 junk[64] = { 0 };

			must(fdt_setprop(f, at(f, "/memory"), "reg", junk, o->mem_reg_len), "reg");
		} else {
			reg(f, at(f, "/memory"), 0x40000000, o->mem_size ? o->mem_size : 0x200000000ULL);
		}
	}
	off = node(f, "/", "reserved-memory");
	cells(f, off, 2, 2);
	/* 합치기가 건너뛰는 둘(보드 dts에 있다)과 8바이트 reg */
	off = node(f, "/reserved-memory", "mblock-14-framebuffer");
	reg(f, off, 0xfc16f000, 0x3e90000);
	off = node(f, "/reserved-memory", "mblock-2-pstore");
	reg(f, off, 0x48090000, 0xe0000);
	off = node(f, "/reserved-memory", "mblock-50-size_only");
	must(fdt_setprop_u64(f, off, "reg", 0x1000), "reg");
	if (o->wifi_on_size_only)
		must(fdt_setprop_u32(f, at(f, "/reserved-memory/mblock-50-size_only"), "phandle", LK_WIFI_PHANDLE), "phandle");
	for (int i = 0; i < o->n; i++) {
		char path[128];

		snprintf(path, sizeof(path), "/reserved-memory/%s", o->carves[i].lk_name);
		off = node(f, "/reserved-memory", o->carves[i].lk_name);
		reg(f, off, o->carves[i].addr, o->carves[i].size);
		if (o->carves[i].nomap)
			must(fdt_setprop_empty(f, at(f, path), "no-map"), "no-map");
		if (o->carves[i].wifi && !o->wifi_without_phandle)
			must(fdt_setprop_u32(f, at(f, path), "phandle", LK_WIFI_PHANDLE), "phandle");
	}
	for (int i = 0; i < o->extra_carves; i++) {
		char name[32];

		snprintf(name, sizeof(name), "mblock-9%d-extra", i);
		off = node(f, "/reserved-memory", name);
		reg(f, off, 0x100000000ULL + (u64)i * 0x1000, 0x1000);
	}
	if (o->twin) {
		/* "mblock-5-aee_lk"와 바뀐 이름이 같다 */
		off = node(f, "/reserved-memory", "mblock-5-AEE_LK");
		reg(f, off, 0x7e000000, 0x1000);
	}
	off = node(f, "/", "wifi@18000000");
	if (!o->no_wifi_region)
		must(fdt_setprop_u32(f, off, "memory-region", LK_WIFI_PHANDLE), "memory-region");
	off = node(f, "/", "consys@18000000");
	if (o->short_emi)
		must(fdt_setprop_u32(f, off, "emi-addr", 0x8cc00000), "emi-addr");
	else if (o->emi_cell0)
		must(fdt_setprop_u32(f, off, "emi-addr", 0), "emi-addr");
	else if (o->zero_emi)
		u64prop(f, "/consys@18000000", "emi-addr", 0);
	else if (!o->no_emi)
		u64prop(f, "/consys@18000000", "emi-addr", o->emi ? o->emi : REF_EMI);
	off = node(f, "/", "soc");
	cells(f, off, 2, 2);
	off = node(f, "/soc", "gpueb@13c00000");
	if (!o->no_gpueb)
		u64prop(f, "/soc/gpueb@13c00000", "gpueb_mem_addr",
			o->zero_gpueb ? 0 : o->gpueb_addr ? o->gpueb_addr : REF_GPUEB_ADDR);
	if (o->short_gpueb)
		must(fdt_setprop_u32(f, at(f, "/soc/gpueb@13c00000"), "gpueb_mem_size", 0x18), "gpueb_mem_size");
	else if (!o->no_gpueb && !o->half_gpueb)
		u64prop(f, "/soc/gpueb@13c00000", "gpueb_mem_size",
			o->zero_gpueb ? 0 : o->gpueb_size ? o->gpueb_size : REF_GPUEB_SIZE);
	must(fdt_pack(f), "pack");
}

/*
 * 트리를 "경로|속성" 열쇠와 값의 항목들로 펴서 열쇠 차례로 늘어놓는다. 노드·속성의 차례는 보지 않는다.
 * 퓨즈 사본(atag,devinfo)은 기기 식별자라 보일 때 값 대신 길이만 적는다.
 * 바뀐 곳(2026-12-11): 줄 문자열 대신 열쇠와 값을 따로 둔다. 굽기 전 확인이 다른 빌드의 트리(기기가 지금 쓰는 트리)와
 * 맞대게 되어, dtc가 phandle 번호를 다르게 매긴 것만 다른 값은 같은 것으로 볼 수 있어야 한다(tree_diff_ph).
 */
struct ent {
	char *key;	/* "경로|속성", 속성 없는 노드는 "경로|" */
	const u8 *v;	/* 트리 안의 값 */
	int len;
};

struct flat {
	struct ent *e;
	int n, cap;
};

static void add_ent(struct flat *f, char *key, const u8 *v, int len)
{
	if (f->n == f->cap) {
		f->cap = f->cap ? f->cap * 2 : 256;
		f->e = realloc(f->e, f->cap * sizeof(*f->e));
		if (!f->e)
			abort();
	}
	f->e[f->n++] = (struct ent){ key, v, len };
}

static char *join(const char *path, const char *name)
{
	size_t size = strlen(path) + strlen(name) + 2;
	char *k = malloc(size);

	if (!k)
		abort();
	snprintf(k, size, "%s|%s", path, name);
	return k;
}

static void flatten(struct flat *f, const void *fdt, int off, const char *path)
{
	int p, child;

	fdt_for_each_property_offset(p, fdt, off) {
		const char *name;
		int len;
		const u8 *v = fdt_getprop_by_offset(fdt, p, &name, &len);

		add_ent(f, join(path, name), v, len);
	}
	if (fdt_first_property_offset(fdt, off) < 0) /* 속성 없는 노드도 남긴다 */
		add_ent(f, join(path, ""), NULL, 0);
	fdt_for_each_subnode(child, fdt, off) {
		char sub[512];

		snprintf(sub, sizeof(sub), "%s/%s", strcmp(path, "/") ? path : "", fdt_get_name(fdt, child, NULL));
		flatten(f, fdt, child, sub);
	}
}

static int cmp(const void *a, const void *b)
{
	return strcmp(((const struct ent *)a)->key, ((const struct ent *)b)->key);
}

static void flat_tree(struct flat *f, const void *fdt)
{
	memset(f, 0, sizeof(*f));
	flatten(f, fdt, 0, "/");
	qsort(f->e, f->n, sizeof(*f->e), cmp);
}

static void flat_free(struct flat *f)
{
	for (int i = 0; i < f->n; i++)
		free(f->e[i].key);
	free(f->e);
}

/* 한 항목을 "-"/"+"와 함께 160자까지 보인다. 퓨즈 사본은 길이만 */
static void show_ent(char sign, const struct ent *x)
{
	char line[168];
	int n = snprintf(line, sizeof(line), "%s|", x->key);
	const char *prop = strrchr(x->key, '|') + 1;

	if (!strcmp(prop, "atag,devinfo"))
		snprintf(line + n, sizeof(line) - n, "<%d bytes>", x->len);
	else
		for (int i = 0; i < x->len && n < (int)sizeof(line) - 3; i++)
			n += snprintf(line + n, sizeof(line) - n, "%02x", x->v[i]);
	printf("    %c %.160s\n", sign, line);
}

/* phandle 값이 가리키는 노드의 경로. 없으면 0 */
static int phandle_path(const void *fdt, u32 ph, char *out, int size)
{
	int off = fdt_node_offset_by_phandle(fdt, ph);

	return off >= 0 && !fdt_get_path(fdt, off, out, size);
}

/*
 * 같은 열쇠의 두 값이 같은지. aware면 phandle 번호만 다른 것도 같다고 보고 *renumbered를 센다:
 * 노드 자신의 phandle 속성, 그리고 길이가 같고 다른 4바이트 칸마다 두 값이 각 트리에서 같은 경로의 노드를 가리키는 속성.
 * 어느 칸이 phandle인지는 모르므로 바이트가 같은 칸은 같다고 본다(번호가 밀려 같은 번호가 다른 노드를 가리켜도).
 * 합치기는 phandle을 옮기지 않고 wifi 자리에만 새 번호를 주므로 그런 일은 dtc가 만든 참조에서만 생기고, dtc는 참조를
 * 번호와 함께 매긴다
 */
static int same_value(const void *fa, const struct ent *x, const void *fb, const struct ent *y, int aware,
		      int *renumbered)
{
	const char *prop = strrchr(x->key, '|') + 1;

	if (x->len == y->len && (!x->len || !memcmp(x->v, y->v, x->len)))
		return 1;
	if (!aware || x->len != y->len || x->len % 4)
		return 0;
	if (!strcmp(prop, "phandle") || !strcmp(prop, "linux,phandle")) {
		(*renumbered)++;
		return 1;
	}
	for (int i = 0; i < x->len; i += 4) {
		u32 p = fdt32_ld((const fdt32_t *)(x->v + i)), q = fdt32_ld((const fdt32_t *)(y->v + i));
		char pa[512], pb[512];

		if (p == q)
			continue;
		if (!phandle_path(fa, p, pa, sizeof(pa)) || !phandle_path(fb, q, pb, sizeof(pb)) || strcmp(pa, pb))
			return 0;
	}
	(*renumbered)++;
	return 1;
}

/* 두 트리의 다른 줄 수. show만큼 보인다("-" a에만, "+" b에만). 값이 다른 속성은 두 줄로 센다 */
static int diff_trees(const void *a, const void *b, int show, int aware, int *renumbered)
{
	struct flat x, y;
	int i = 0, j = 0, diff = 0, renum = 0;

	flat_tree(&x, a);
	flat_tree(&y, b);
	while (i < x.n || j < y.n) {
		int c = i >= x.n ? 1 : j >= y.n ? -1 : strcmp(x.e[i].key, y.e[j].key);

		if (!c && same_value(a, &x.e[i], b, &y.e[j], aware, &renum)) {
			i++, j++;
			continue;
		}
		if (c <= 0) {
			if (diff++ < show)
				show_ent('-', &x.e[i]);
			i++;
		}
		if (c >= 0) {
			if (diff++ < show)
				show_ent('+', &y.e[j]);
			j++;
		}
	}
	flat_free(&x);
	flat_free(&y);
	if (renumbered)
		*renumbered = renum;
	return diff;
}

/* 바이트까지 같은지 본다(시험 안의 트리는 phandle 번호도 같아야 한다) */
static int tree_diff(const void *a, const void *b, int show)
{
	return diff_trees(a, b, show, 0, NULL);
}

/* 바뀐 곳(2026-12-11): 빌드가 다른 두 트리. phandle 번호만 다른 속성은 같다고 보고 그 수를 *renumbered에 둔다 */
static int tree_diff_ph(const void *a, const void *b, int show, int *renumbered)
{
	return diff_trees(a, b, show, 1, renumbered);
}

static int same_tree(const void *a, const void *b)
{
	return tree_diff(a, b, 4) == 0;
}

static void reset(void)
{
	shim_warns = shim_infos = 0;
	shim_warn_log[0] = 0;
}

/* 속성 값은 4바이트 정렬이라 64비트로 바로 읽지 않는다 */
static u64 get64(const void *fdt, const char *path, const char *name, int idx)
{
	int len;
	const u8 *v = fdt_getprop(fdt, fdt_path_offset(fdt, path), name, &len);

	return v && len >= (idx + 1) * 8 ? get_unaligned_be64(v + idx * 8) : 0;
}

/* 바뀐 곳(2026-12-11): 노드의 status. 없으면 켜진 것("okay")으로 본다 */
static const char *status_of(const void *fdt, const char *path)
{
	int off = fdt_path_offset(fdt, path);
	const char *v = off < 0 ? NULL : fdt_getprop(fdt, off, "status", NULL);

	return off < 0 ? "(없음)" : v ? v : "okay";
}

static int has_prop(const void *fdt, const char *path, const char *name)
{
	int off = fdt_path_offset(fdt, path);

	return off >= 0 && fdt_getprop(fdt, off, name, NULL) != NULL;
}

/* memory-region이 가리킬 곳 없는 phandle을 가진 노드 수 */
static int dangling(const void *fdt)
{
	int off, bad = 0;

	for (off = fdt_next_node(fdt, -1, NULL); off >= 0; off = fdt_next_node(fdt, off, NULL)) {
		int len;
		const fdt32_t *p = fdt_getprop(fdt, off, "memory-region", &len);

		for (int i = 0; p && i < len / 4; i++)
			if (fdt_node_offset_by_phandle(fdt, fdt32_to_cpu(p[i])) < 0) {
				printf("    가리킬 곳 없는 memory-region: %s\n", fdt_get_name(fdt, off, NULL));
				bad++;
			}
	}
	return bad;
}

/* 예약 영역의 mblock-* 이름들이 carves의 것과 꼭 같은지(수와 이름, reg) */
static int carveouts_are(const void *m, const struct carve *carves, int n)
{
	int child, seen = 0, ok = 1;

	fdt_for_each_subnode(child, m, fdt_path_offset(m, "/reserved-memory")) {
		const char *nm = fdt_get_name(m, child, NULL);
		int found = 0;

		if (strncmp(nm, "mblock-", 7))
			continue;
		seen++;
		for (int j = 0; j < n; j++) {
			char path[128];

			if (strcmp(carves[j].name, nm))
				continue;
			found = 1;
			snprintf(path, sizeof(path), "/reserved-memory/%s", nm);
			if (get64(m, path, "reg", 0) != carves[j].addr || get64(m, path, "reg", 1) != carves[j].size ||
			    !!has_prop(m, path, "no-map") != carves[j].nomap || has_prop(m, path, "phandle") ||
			    has_prop(m, path, "compatible"))
				ok = 0, printf("    %s의 속성이 LK와 다르다\n", nm);
		}
		if (!found)
			ok = 0, printf("    LK에 없는 예약 영역: %s\n", nm);
	}
	if (seen != n)
		printf("    mblock-* %d개, LK는 %d개\n", seen, n);
	return ok && seen == n;
}

static void test_bootmode_of(void)
{
	struct lk_opts l = { .carves = ref, .n = NREF, .bootmode = 8 };

	puts("  부팅 모드: atag,boot의 세 번째 칸, 없거나 짧으면 모름(U32_MAX)");
	make_lk(&l);
	CHECK(tb375fc_lk_bootmode_of(lk) == 8, "모드 8을 읽지 못했다: %u", tb375fc_lk_bootmode_of(lk));
	l.bootmode = 0x01020304;
	make_lk(&l);
	CHECK(tb375fc_lk_bootmode_of(lk) == 0x01020304, "리틀 엔디언: %#x", tb375fc_lk_bootmode_of(lk));
	l.no_atag_boot = 1;
	make_lk(&l);
	CHECK(tb375fc_lk_bootmode_of(lk) == U32_MAX, "atag,boot 없음: %u", tb375fc_lk_bootmode_of(lk));
	l.no_atag_boot = 0, l.short_atag_boot = 1;
	make_lk(&l);
	CHECK(tb375fc_lk_bootmode_of(lk) == U32_MAX, "8바이트 atag,boot: %u", tb375fc_lk_bootmode_of(lk));
}

/*
 * 옛 내장 트리(2026-12-10까지, 기준 기기 값이 든 것): LK 값이 그 값과 같으면 합친 트리도 같다.
 * 바뀐 곳(2026-12-11): 지금 내장 트리에는 기기 값이 없다(test_generic_builtin). 옛 트리로 만든 부트 이미지와의 맞대기와
 * 옛 트리의 mblock-*을 지우는 길을 보려고 남긴다
 */
static void test_reference_device(void)
{
	struct builtin_opts b = { .device_values = 1 };
	struct lk_opts l = { .carves = ref, .n = NREF };
	void *m;

	puts("  옛 내장 트리(기기 값 있음), 기준 기기: 합친 트리가 내장 트리와 같다");
	reset();
	make_builtin(&b);
	make_lk(&l);
	m = tb375fc_merge_lk(builtin, lk);
	CHECK(m == tb375fc_fdt, "합치지 못했다");
	if (!m)
		return;
	CHECK(fdt_check_header(m) == 0, "합친 트리의 머리가 깨졌다");
	CHECK(same_tree(builtin, m), "합친 트리가 내장 트리와 다르다");
	CHECK(fdt_totalsize(m) < TB375FC_FDT_SIZE, "줄이지 않았다(fdt_pack)");
	CHECK(shim_infos == 1 && shim_warns == 0, "알림 %d, 경고 %d", shim_infos, shim_warns);
	CHECK(!memcmp(builtin, builtin_before, sizeof(builtin)), "내장 트리를 고쳤다");
}

/* 바뀐 곳(2026-12-11): 지금 모양(기기 값 없음)과 옛 모양(있음)의 내장 트리 둘 다 본다 */
static void test_other_device(int device_values)
{
	struct builtin_opts b = { .device_values = device_values };
	struct lk_opts l = { .carves = other, .n = NOTHER, .mem_size = 0x300000000ULL, .emi = 0x2b0000000ULL,
			     .gpueb_addr = 0x2a0000000ULL, .gpueb_size = 0x200000, .devinfo_len = 0x300, .devinfo_fill = 0x5a };
	const char *names[NOTHER + 2];
	int child, i = 0, wifi, len;
	u64 prev = 0;
	const fdt32_t *ph;
	const u8 *dv;
	u32 p = 0;
	void *m;

	printf("  다른 기기(%s 내장 트리): 메모리 12 GiB, 예약 영역이 바뀌고 wifi가 옮겼다\n",
	       device_values ? "옛" : "지금");
	reset();
	make_builtin(&b);
	make_lk(&l);
	m = tb375fc_merge_lk(builtin, lk);
	CHECK(m != NULL, "합치지 못했다");
	if (!m)
		return;
	CHECK(get64(m, "/memory@40000000", "reg", 1) == 0x300000000ULL, "메모리 크기");
	CHECK(get64(m, "/soc/consys@18001000", "emi-addr", 0) == 0x2b0000000ULL, "connsys emi-addr");
	CHECK(get64(m, "/soc/gpueb@13c2fd1c", "gpueb_mem_addr", 0) == 0x2a0000000ULL &&
	      get64(m, "/soc/gpueb@13c2fd1c", "gpueb_mem_size", 0) == 0x200000, "GPUEB 메모리");
	dv = fdt_getprop(m, fdt_path_offset(m, "/chosen"), "atag,devinfo", &len);
	CHECK(dv && len == 0x300 && dv[0] == 0x5a && dv[len - 1] == 0x5a, "퓨즈 사본");
	CHECK(!strcmp(fdt_getprop(m, fdt_path_offset(m, "/chosen"), "bootargs", NULL), "console=tty0 root=PARTLABEL=buntos"),
	      "bootargs가 바뀌었다");
	CHECK(fdt_getprop(m, fdt_path_offset(m, "/chosen"), "kaslr-seed", NULL) == NULL, "범위 밖의 /chosen 값을 옮겼다");
	CHECK(!strcmp(status_of(m, "/soc/wifi@18000000"), "okay") && !strcmp(status_of(m, "/soc/gpu@13000000"), "okay"),
	      "켜 둔 노드를 껐다");

	/* 예약 영역: 새 mblock-*이 주소 차례로 앞에, 보드의 둘이 뒤에. 기준 기기의 tee는 없다 */
	fdt_for_each_subnode(child, m, fdt_path_offset(m, "/reserved-memory")) {
		if (i < NOTHER + 2)
			names[i] = fdt_get_name(m, child, NULL);
		i++;
	}
	CHECK(i == NOTHER + 2, "예약 영역 %d개", i);
	for (int k = 0; k < NOTHER && k < i; k++) {
		char path[128];
		int found = 0;

		CHECK(!strncmp(names[k], "mblock-", 7), "앞의 %d번째가 mblock-이 아니다: %s", k, names[k]);
		snprintf(path, sizeof(path), "/reserved-memory/%s", names[k]);
		CHECK(get64(m, path, "reg", 0) > prev, "주소 차례가 아니다: %s", names[k]);
		prev = get64(m, path, "reg", 0);
		for (int j = 0; j < NOTHER; j++) {
			if (strcmp(other[j].name, names[k]))
				continue;
			found = 1;
			CHECK(get64(m, path, "reg", 0) == other[j].addr && get64(m, path, "reg", 1) == other[j].size, "%s reg", path);
			CHECK(!!fdt_getprop(m, fdt_path_offset(m, path), "no-map", NULL) == other[j].nomap, "%s no-map", path);
		}
		CHECK(found, "LK에 없는 예약 영역: %s", names[k]);
	}
	/* 보드의 둘은 차례와 상관없이 뒤에 남는다 */
	CHECK(i >= NOTHER + 2 &&
	      ((!strcmp(names[NOTHER], "framebuffer@fc16f000") && !strcmp(names[NOTHER + 1], "ramoops@48090000")) ||
	       (!strcmp(names[NOTHER], "ramoops@48090000") && !strcmp(names[NOTHER + 1], "framebuffer@fc16f000"))),
	      "보드의 framebuffer·ramoops를 잃었다");
	CHECK(fdt_path_offset(m, "/reserved-memory/mblock-24-tee-reserved@70000000") < 0, "기준 기기의 예약 영역이 남았다");
	CHECK(fdt_path_offset(m, "/reserved-memory/mblock-50-size-only@1000") < 0, "8바이트 reg를 옮겼다");

	/* wifi: memory-region이 옮긴 자리를 가리킨다. 옛 트리면 내장 트리의 phandle, 지금 트리면 겹치지 않는 새 것 */
	ph = fdt_getprop(m, fdt_path_offset(m, "/soc/wifi@18000000"), "memory-region", &len);
	if (ph && len == 4)
		p = fdt32_to_cpu(*ph);
	if (device_values)
		CHECK(p == WIFI_PHANDLE, "wifi memory-region %#x", p);
	else
		CHECK(p && p != 0x77 && p != (u32)-1 && p != LK_WIFI_PHANDLE, "새 phandle %#x", p);
	wifi = fdt_node_offset_by_phandle(m, p);
	CHECK(wifi >= 0 && !strcmp(fdt_get_name(m, wifi, NULL), "mblock-38-shared-dma-pool-wifi-reserve-memory-dma@2c0000000"),
	      "phandle이 가리키는 노드");
	CHECK(wifi >= 0 && fdt_node_check_compatible(m, wifi, "shared-dma-pool") == 0, "wifi 자리에 shared-dma-pool이 없다");
	CHECK(fdt_node_offset_by_phandle(m, 0x77) == fdt_path_offset(m, "/soc/pinctrl@10005000"), "다른 phandle이 흔들렸다");
	CHECK(dangling(m) == 0, "가리킬 곳 없는 phandle");
	CHECK(shim_infos == 1 && shim_warns == 0, "알림 %d, 경고 %d", shim_infos, shim_warns);
	CHECK(!memcmp(builtin, builtin_before, sizeof(builtin)), "내장 트리를 고쳤다");
}

/*
 * 바뀐 곳(2026-12-11): 지금의 내장 트리(기기 값 없음)로 기준 기기를 합치면 옛 내장 트리(기준 기기 값)와 phandle 번호만
 * 다르다. 굽기 전 확인(check_files)이 기기가 지금 쓰는 트리와 맞댈 때 보는 것과 같다
 */
static void test_generic_builtin(void)
{
	struct builtin_opts b = { .device_values = 0 };
	struct builtin_opts full = { .device_values = 1 };
	struct lk_opts l = { .carves = ref, .n = NREF };
	static u8 from_generic[TREE_SIZE];
	const fdt32_t *ph;
	int renumbered = -1;
	u32 p = 0;
	void *m;

	puts("  지금의 내장 트리(기기 값 없음), 기준 기기: 옛 내장 트리와 phandle 번호만 다르다");
	reset();
	make_builtin(&b);
	make_lk(&l);
	m = tb375fc_merge_lk(builtin, lk);
	CHECK(m != NULL, "합치지 못했다");
	if (!m)
		return;
	CHECK(shim_infos == 1 && shim_warns == 0, "알림 %d, 경고 %d", shim_infos, shim_warns);
	ph = fdt_getprop(m, fdt_path_offset(m, "/soc/wifi@18000000"), "memory-region", NULL);
	if (ph)
		p = fdt32_to_cpu(*ph);
	CHECK(p && p != 0x77 && p != (u32)-1, "새 phandle %#x", p);
	CHECK(fdt_node_offset_by_phandle(m, p) == fdt_path_offset(m, "/reserved-memory/" "mblock-38-shared-dma-pool-wifi-reserve-memory-dma@8d900000"),
	      "새 phandle이 wifi 자리를 가리키지 않는다");
	CHECK(fdt_node_offset_by_phandle(m, 0x77) == fdt_path_offset(m, "/soc/pinctrl@10005000"), "다른 phandle이 흔들렸다");
	memcpy(from_generic, m, fdt_totalsize(m));

	/* 옛 내장 트리와 맞대기: 바이트로는 wifi의 두 칸이 다르고, phandle을 따라가면 같다 */
	make_builtin(&full);
	CHECK(tree_diff(builtin, from_generic, 0) == 4, "바이트로 맞대면 wifi phandle 두 속성(4줄)만 달라야 한다");
	CHECK(tree_diff_ph(builtin, from_generic, 4, &renumbered) == 0 && renumbered == 2,
	      "phandle을 따라 맞대면 같아야 한다(번호만 다른 속성 %d개)", renumbered);

	/* phandle 값을 기준 기기 것으로 바꾸면 옛 내장 트리와 바이트까지 같다 */
	must(fdt_open_into(from_generic, from_generic, sizeof(from_generic)), "open");
	must(fdt_setprop_u32(from_generic, fdt_path_offset(from_generic, "/soc/wifi@18000000"), "memory-region", WIFI_PHANDLE), "mr");
	must(fdt_setprop_u32(from_generic, fdt_node_offset_by_phandle(from_generic, p), "phandle", WIFI_PHANDLE), "ph");
	CHECK(same_tree(builtin, from_generic), "기기 값 없는 트리에서 합친 것이 옛 내장 트리와 다르다");
}

/*
 * 복구 모드에서 합친 트리를 본다. 다른 기기 값(메모리 12 GiB, 퓨즈 사본 0x5a)이 들어갔는지와 꺼진 노드.
 * 바뀐 곳(2026-12-11): gpueb가 1이면 GPUEB는 LK 값(0x2a0000000, 0x200000)으로 합쳐지고 켜져 있어야 한다
 */
static void check_recovery(const void *m, const char *what, const struct carve *carves, int n, int gpueb)
{
	const u8 *dv;
	int len;

	CHECK(get64(m, "/memory@40000000", "reg", 1) == 0x300000000ULL, "%s: 메모리 크기", what);
	dv = fdt_getprop(m, fdt_path_offset(m, "/chosen"), "atag,devinfo", &len);
	CHECK(dv && len == 0x300 && dv[0] == 0x5a && dv[len - 1] == 0x5a, "%s: 퓨즈 사본", what);
	CHECK(carveouts_are(m, carves, n), "%s: 예약 영역이 LK의 것이 아니다", what);
	CHECK(fdt_path_offset(m, "/reserved-memory/framebuffer@fc16f000") >= 0 &&
	      fdt_path_offset(m, "/reserved-memory/ramoops@48090000") >= 0, "%s: 보드의 framebuffer·ramoops를 잃었다", what);
	CHECK(!strcmp(status_of(m, "/soc/consys@18001000"), "disabled"), "%s: consys가 %s", what, status_of(m, "/soc/consys@18001000"));
	CHECK(!strcmp(status_of(m, "/soc/wifi@18000000"), "disabled"), "%s: wifi가 %s", what, status_of(m, "/soc/wifi@18000000"));
	CHECK(!strcmp(status_of(m, "/soc/bluetooth@18800000"), "disabled"), "%s: bluetooth가 %s", what,
	      status_of(m, "/soc/bluetooth@18800000"));
	CHECK(!strcmp(status_of(m, "/soc/gpueb@13c2fd1c"), gpueb ? "okay" : "disabled"), "%s: gpufreq가 %s", what,
	      status_of(m, "/soc/gpueb@13c2fd1c"));
	CHECK(!strcmp(status_of(m, "/soc/gpu@13000000"), gpueb ? "okay" : "disabled"), "%s: gpu가 %s", what,
	      status_of(m, "/soc/gpu@13000000"));
	/* 꺼진 묶음은 보드 dts의 값으로: emi-addr 0, GPUEB 메모리와 wifi memory-region 없음 */
	CHECK(has_prop(m, "/soc/consys@18001000", "emi-addr") && get64(m, "/soc/consys@18001000", "emi-addr", 0) == 0,
	      "%s: emi-addr가 0이 아니다", what);
	if (gpueb)
		CHECK(get64(m, "/soc/gpueb@13c2fd1c", "gpueb_mem_addr", 0) == 0x2a0000000ULL &&
		      get64(m, "/soc/gpueb@13c2fd1c", "gpueb_mem_size", 0) == 0x200000, "%s: GPUEB 메모리가 LK 것이 아니다", what);
	else
		CHECK(!has_prop(m, "/soc/gpueb@13c2fd1c", "gpueb_mem_addr") && !has_prop(m, "/soc/gpueb@13c2fd1c", "gpueb_mem_size"),
		      "%s: 기준 기기의 GPUEB 메모리가 남았다", what);
	CHECK(!has_prop(m, "/soc/wifi@18000000", "memory-region"), "%s: wifi memory-region이 남았다", what);
	CHECK(dangling(m) == 0, "%s: 가리킬 곳 없는 phandle", what);
	CHECK(fdt_node_offset_by_phandle(m, WIFI_PHANDLE) < 0, "%s: 기준 기기의 wifi 자리 phandle이 남았다", what);
	/* 상관없는 것은 그대로 */
	CHECK(fdt_node_offset_by_phandle(m, 0x77) == fdt_path_offset(m, "/soc/pinctrl@10005000"), "%s: 다른 phandle이 흔들렸다", what);
	CHECK(!strcmp(fdt_getprop(m, fdt_path_offset(m, "/chosen"), "bootargs", NULL), "console=tty0 root=PARTLABEL=buntos"),
	      "%s: bootargs가 바뀌었다", what);
	CHECK(shim_infos == 1 && shim_warns == 0, "%s: 알림 %d, 경고 %d", what, shim_infos, shim_warns);
	CHECK(!memcmp(builtin, builtin_before, sizeof(builtin)), "%s: 내장 트리를 고쳤다", what);
}

/* 바뀐 곳(2026-12-11): 내장 트리는 지금 모양(기기 값 없음)이 기본이고, 옛 모양과 같은 결과인지도 본다 */
static void test_recovery_mode(void)
{
	struct builtin_opts b = { .device_values = 0 };
	struct lk_opts l = { .carves = rec, .n = NREC, .bootmode = 2, .mem_size = 0x300000000ULL, .devinfo_len = 0x300,
			     .devinfo_fill = 0x5a, .no_emi = 1, .no_gpueb = 1, .no_wifi_region = 1 };
	static u8 absent[TREE_SIZE];
	void *m;

	/* 바뀐 곳(2026-12-11): #381에서 뜬 복구 모드 LK 트리의 모양 */
	struct lk_opts real = { .carves = chg, .n = NCHG, .bootmode = 2, .mem_size = 0x300000000ULL, .devinfo_len = 0x300,
				.devinfo_fill = 0x5a, .emi_cell0 = 1, .no_wifi_region = 1, .gpueb_addr = 0x2a0000000ULL,
				.gpueb_size = 0x200000 };

	puts("  복구 모드(2), 기기에서 뜬 모양: emi-addr 4바이트 0, wifi 자리 없음, GPUEB 채움 → connsys만 끈다");
	reset();
	make_builtin(&b);
	make_lk(&real);
	m = tb375fc_merge_lk(builtin, lk);
	CHECK(m != NULL, "합치지 못했다");
	if (m)
		check_recovery(m, "기기 모양", chg, NCHG, 1);

	puts("  복구 모드(2), 다른 기기: connsys·GPUEB 값이 없어도 메모리·예약 영역·퓨즈 사본은 합치고 쓰는 노드를 끈다");
	reset();
	make_builtin(&b);
	make_lk(&l);
	m = tb375fc_merge_lk(builtin, lk);
	CHECK(m == tb375fc_fdt, "합치지 못했다");
	if (!m)
		return;
	check_recovery(m, "값 없음", rec, NREC, 0);
	memcpy(absent, m, fdt_totalsize(m));

	puts("  복구 모드(2): 값이 0이고 wifi가 크기만 있는 자리를 가리켜도 값이 없을 때와 같다");
	l.no_emi = 0, l.no_gpueb = 0, l.no_wifi_region = 0;
	l.zero_emi = 1, l.zero_gpueb = 1, l.wifi_on_size_only = 1;
	reset();
	make_builtin(&b);
	make_lk(&l);
	m = tb375fc_merge_lk(builtin, lk);
	CHECK(m != NULL, "합치지 못했다");
	if (!m)
		return;
	check_recovery(m, "값 0", rec, NREC, 0);
	CHECK(same_tree(absent, m), "값이 0일 때와 없을 때가 다르다");

	puts("  옛 내장 트리(기기 값 있음)도 복구 모드에서 같은 결과");
	reset();
	make_builtin(&(struct builtin_opts){ .device_values = 1 });
	make_lk(&l);
	m = tb375fc_merge_lk(builtin, lk);
	CHECK(m != NULL && same_tree(absent, m), "옛 내장 트리에서 다르게 합쳤다");
}

static void test_charging_mode(void)
{
	struct builtin_opts b = { .device_values = 0 };
	struct lk_opts l = { .carves = chg, .n = NCHG, .mem_size = 0x300000000ULL, .gpueb_addr = 0x2a0000000ULL,
			     .gpueb_size = 0x200000, .no_emi = 1, .no_wifi_region = 1 };
	void *m;

	for (u32 mode = 8; mode <= 9; mode++) {
		printf("  꺼진 채 충전(%u): connsys만 끄고 GPUEB 값은 LK 것\n", mode);
		l.bootmode = mode;
		reset();
		make_builtin(&b);
		make_lk(&l);
		m = tb375fc_merge_lk(builtin, lk);
		CHECK(m != NULL, "%u: 합치지 못했다", mode);
		if (!m)
			continue;
		CHECK(get64(m, "/memory@40000000", "reg", 1) == 0x300000000ULL, "%u: 메모리 크기", mode);
		CHECK(carveouts_are(m, chg, NCHG), "%u: 예약 영역이 LK의 것이 아니다", mode);
		CHECK(get64(m, "/soc/gpueb@13c2fd1c", "gpueb_mem_addr", 0) == 0x2a0000000ULL &&
		      get64(m, "/soc/gpueb@13c2fd1c", "gpueb_mem_size", 0) == 0x200000, "%u: GPUEB 메모리", mode);
		CHECK(!strcmp(status_of(m, "/soc/gpueb@13c2fd1c"), "okay") && !strcmp(status_of(m, "/soc/gpu@13000000"), "okay"),
		      "%u: GPUEB 쪽을 껐다", mode);
		CHECK(!strcmp(status_of(m, "/soc/consys@18001000"), "disabled") &&
		      !strcmp(status_of(m, "/soc/wifi@18000000"), "disabled") &&
		      !strcmp(status_of(m, "/soc/bluetooth@18800000"), "disabled"), "%u: connsys 쪽이 켜져 있다", mode);
		CHECK(get64(m, "/soc/consys@18001000", "emi-addr", 0) == 0 && !has_prop(m, "/soc/wifi@18000000", "memory-region"),
		      "%u: connsys 값이 남았다", mode);
		CHECK(dangling(m) == 0, "%u: 가리킬 곳 없는 phandle", mode);
		CHECK(shim_infos == 1 && shim_warns == 0, "%u: 알림 %d, 경고 %d", mode, shim_infos, shim_warns);
	}
}

static void test_partial_mode_filled(void)
{
	struct builtin_opts b = { .device_values = 1 };
	struct lk_opts l = { .carves = ref, .n = NREF, .bootmode = 2 };
	void *m;

	puts("  보통이 아닌 모드라도 LK가 다 채웠으면 보통처럼 합친다(옛 내장 트리와 같다)");
	reset();
	make_builtin(&b);
	make_lk(&l);
	m = tb375fc_merge_lk(builtin, lk);
	CHECK(m != NULL && same_tree(builtin, m), "다 채운 복구 모드 트리");
	CHECK(shim_infos == 1 && shim_warns == 0, "알림 %d, 경고 %d", shim_infos, shim_warns);
}

/*
 * 바뀐 곳(2026-12-11): 묶음 하나가 맞지 않으면 합치기는 되고 그 묶음을 쓰는 노드만 꺼진다. 켜진 묶음은 LK 값(기준
 * 기기 값), 꺼진 묶음은 보드 dts 값이다. 메모리·예약 영역·퓨즈 사본은 LK 것이고 가리킬 곳 없는 phandle이 없다.
 * warns는 까닭을 남긴 묶음 수(보통이 아닌 모드에서 빈 묶음은 남기지 않는다), why는 경고에 있어야 할 까닭
 */
static void expect_off(const char *what, const struct lk_opts *l, int connsys_on, int gpueb_on, int warns,
		       const char *why)
{
	const char *on = "okay", *off = "disabled";
	const u8 *dv;
	int len;
	void *m;

	reset();
	make_builtin(&(struct builtin_opts){ .device_values = 0 });
	make_lk(l);
	m = tb375fc_merge_lk(builtin, lk);
	CHECK(m != NULL, "%s: 합치지 못했다", what);
	if (!m)
		return;
	CHECK(shim_infos == 1 && shim_warns == warns, "%s: 알림 %d, 경고 %d(기대 %d)", what, shim_infos, shim_warns, warns);
	CHECK(!why || strstr(shim_warn_log, why), "%s: 경고에 \"%s\"가 없다", what, why);
	CHECK(get64(m, "/memory@40000000", "reg", 1) == 0x200000000ULL, "%s: 메모리", what);
	dv = fdt_getprop(m, fdt_path_offset(m, "/chosen"), "atag,devinfo", &len);
	CHECK(dv && len == 0x200 && dv[0] == 0x11, "%s: 퓨즈 사본", what);
	CHECK(!strcmp(status_of(m, "/soc/consys@18001000"), connsys_on ? on : off) &&
	      !strcmp(status_of(m, "/soc/wifi@18000000"), connsys_on ? on : off) &&
	      !strcmp(status_of(m, "/soc/bluetooth@18800000"), connsys_on ? on : off), "%s: connsys 쪽이 %s여야 한다", what,
	      connsys_on ? "켜짐" : "꺼짐");
	CHECK(!strcmp(status_of(m, "/soc/gpueb@13c2fd1c"), gpueb_on ? on : off) &&
	      !strcmp(status_of(m, "/soc/gpu@13000000"), gpueb_on ? on : off), "%s: GPUEB 쪽이 %s여야 한다", what,
	      gpueb_on ? "켜짐" : "꺼짐");
	CHECK(get64(m, "/soc/consys@18001000", "emi-addr", 0) == (connsys_on ? REF_EMI : 0) &&
	      has_prop(m, "/soc/wifi@18000000", "memory-region") == connsys_on, "%s: connsys 값", what);
	if (gpueb_on)
		CHECK(get64(m, "/soc/gpueb@13c2fd1c", "gpueb_mem_addr", 0) == REF_GPUEB_ADDR &&
		      get64(m, "/soc/gpueb@13c2fd1c", "gpueb_mem_size", 0) == REF_GPUEB_SIZE, "%s: GPUEB 값", what);
	else
		CHECK(!has_prop(m, "/soc/gpueb@13c2fd1c", "gpueb_mem_addr") && !has_prop(m, "/soc/gpueb@13c2fd1c", "gpueb_mem_size"),
		      "%s: GPUEB 값이 남았다", what);
	/* connsys가 꺼지면 wifi 자리도 여느 예약 영역이다(shared-dma-pool·phandle 없음) */
	if (!connsys_on)
		CHECK(carveouts_are(m, l->carves, l->n), "%s: 예약 영역이 LK의 것이 아니다", what);
	CHECK(dangling(m) == 0, "%s: 가리킬 곳 없는 phandle", what);
	CHECK(!memcmp(builtin, builtin_before, sizeof(builtin)), "%s: 내장 트리를 고쳤다", what);
}

static void test_groups_off(void)
{
	struct lk_opts ok = { .carves = ref, .n = NREF };
	struct lk_opts rshape = { .carves = rec, .n = NREC, .no_emi = 1, .no_gpueb = 1, .no_wifi_region = 1 };
	struct lk_opts l;

	puts("  묶음이 맞지 않으면 그 묶음만 끈다: 보통 부팅이나 모르는 모드에서 비거나 0인 묶음, 어느 모드든 반만 찬 묶음과 틀린 길이");
	l = ok, l.no_emi = 1;
	expect_off("보통 부팅에 emi-addr 없음", &l, 0, 1, 1,
		   "left the connsys emi-addr empty");
	l = ok, l.zero_emi = 1;
	expect_off("보통 부팅에 emi-addr 0", &l, 0, 1, 1,
		   "left the connsys emi-addr empty");
	l = ok, l.emi_cell0 = 1, l.no_wifi_region = 1;
	expect_off("보통 부팅에 emi-addr 4바이트 0", &l, 0, 1, 1,
		   "left the connsys emi-addr empty");
	l = ok, l.short_emi = 1;
	expect_off("4바이트 emi-addr", &l, 0, 1, 1,
		   "connsys emi-addr did not fit (-15)");
	l = ok, l.no_wifi_region = 1;
	expect_off("wifi memory-region 없음", &l, 0, 1, 1,
		   "wifi memory-region did not fit (-6)");
	l = ok, l.wifi_without_phandle = 1;
	expect_off("wifi가 가리키는 예약 영역 없음", &l, 0, 1, 1,
		   "wifi carve-out did not fit (-1)");
	l = ok, l.wifi_on_size_only = 1, l.wifi_without_phandle = 1;
	expect_off("wifi가 크기만 있는 자리를 가리킨다", &l, 0, 1, 1,
		   "wifi carve-out did not fit (-1)");
	l = ok, l.no_gpueb = 1;
	expect_off("보통 부팅에 GPUEB 없음", &l, 1, 0, 1,
		   "left the GPUEB memory empty");
	l = ok, l.zero_gpueb = 1;
	expect_off("보통 부팅에 GPUEB 0", &l, 1, 0, 1,
		   "left the GPUEB memory empty");
	l = ok, l.half_gpueb = 1;
	expect_off("gpueb_mem_addr만", &l, 1, 0, 1,
		   "GPUEB memory did not fit (-15)");
	l = ok, l.short_gpueb = 1;
	expect_off("4바이트 gpueb_mem_size", &l, 1, 0, 1,
		   "GPUEB memory did not fit (-15)");
	l = ok, l.no_emi = 1, l.no_gpueb = 1;
	expect_off("보통 부팅에 둘 다 없음", &l, 0, 0, 2,
		   "left the GPUEB memory empty");
	l = rshape, l.no_atag_boot = 1;
	expect_off("모르는 모드에 복구 모양 트리", &l, 0, 0, 2,
		   "left the connsys emi-addr empty");
	l = rshape, l.short_atag_boot = 1, l.bootmode = 2;
	expect_off("8바이트 atag,boot에 복구 모양 트리", &l, 0, 0, 2,
		   "left the GPUEB memory empty");
	l = ok, l.bootmode = 2, l.short_emi = 1;
	expect_off("복구 모드에 4바이트 emi-addr", &l, 0, 1, 1,
		   "connsys emi-addr did not fit (-15)");
	l = ok, l.bootmode = 2, l.half_gpueb = 1;
	expect_off("복구 모드에 gpueb_mem_addr만", &l, 1, 0, 1,
		   "GPUEB memory did not fit (-15)");
	l = ok, l.bootmode = 2, l.no_gpueb = 1, l.no_wifi_region = 1;
	expect_off("복구 모드에 emi-addr만 있고 wifi memory-region 없음(GPUEB 빔)", &l, 0, 0, 1,
		   "wifi memory-region did not fit (-6)");
	l = ok, l.bootmode = 2, l.short_gpueb = 1;
	expect_off("복구 모드에 4바이트 gpueb_mem_size", &l, 1, 0, 1,
		   "GPUEB memory did not fit (-15)");
}

/* 바뀐 곳(2026-12-11): tb375fc_merged_fdt()를 부른다. 다시 켜기(PSCI)를 불렀으면 1, 합친 트리를 돌려받았으면 0 */
static int call_merged(const void *b, const void *l, void **out)
{
	volatile int restarted = 0;

	*out = NULL;
	shim_smc_calls = 0;
	shim_smc_fn = 0;
	shim_restart_armed = 1;
	if (!setjmp(shim_restart))
		*out = tb375fc_merged_fdt(b, l);
	else
		restarted = 1;
	shim_restart_armed = 0;
	return restarted;
}

/*
 * 바뀐 곳(2026-12-11): 메모리·예약 영역·퓨즈 사본을 못 받으면 내장 트리로 켜지 않고 PSCI SYSTEM_RESET으로 다시 켠다.
 * 경고는 하나, 내장 트리는 그대로
 */
static void expect_restart(const char *what, const struct builtin_opts *b, const struct lk_opts *l, const void *lk_tree)
{
	void *m;

	reset();
	make_builtin(b);
	make_lk(l);
	CHECK(call_merged(builtin, lk_tree, &m), "%s: 다시 켜지 않았다", what);
	CHECK(shim_smc_calls == 1 && shim_smc_fn == 0x84000009UL, "%s: SMC %d번, 함수 %#lx", what, shim_smc_calls, shim_smc_fn);
	CHECK(shim_warns == 1 && shim_infos == 0, "%s: 경고 %d, 알림 %d", what, shim_warns, shim_infos);
	CHECK(!memcmp(builtin, builtin_before, sizeof(builtin)), "%s: 내장 트리를 고쳤다", what);
}

static void test_failures(void)
{
	struct builtin_opts b = { .device_values = 0 };
	struct builtin_opts no_consys = { .device_values = 0, .no_consys = 1 };
	struct builtin_opts no_reserved = { .device_values = 0, .no_reserved = 1 };
	struct lk_opts ok = { .carves = ref, .n = NREF };
	struct lk_opts l;
	void *m;

	puts("  합치면 PSCI를 부르지 않고 합친 사본을 돌려준다");
	reset();
	make_builtin(&b);
	make_lk(&ok);
	CHECK(!call_merged(builtin, lk, &m) && m == tb375fc_fdt && shim_smc_calls == 0, "합쳤는데 다시 켰다");

	puts("  실패: 메모리·예약 영역·퓨즈 사본을 못 받으면 다시 켠다(SYSTEM_RESET, 경고 하나)");
	expect_restart("LK 트리 없음", &b, &ok, NULL);
	l = ok, l.mem_reg_len = 24;
	expect_restart("16의 배수가 아닌 메모리 reg", &b, &l, lk);
	l = ok, l.no_memory = 1;
	expect_restart("메모리 노드 없음", &b, &l, lk);
	l = ok, l.size_cells = 1;
	expect_restart("#size-cells 1", &b, &l, lk);
	l = ok, l.no_devinfo = 1;
	expect_restart("퓨즈 사본 없음", &b, &l, lk);
	l = ok, l.devinfo_len = TB375FC_FDT_SIZE - 0x100;
	expect_restart("퓨즈 사본이 버퍼에 안 들어간다", &b, &l, lk);
	l = ok, l.extra_carves = TB375FC_MAX_CARVEOUTS - NREF + 1;
	expect_restart("예약 영역이 너무 많다", &b, &l, lk);
	l = ok, l.twin = 1;
	expect_restart("바뀐 이름이 겹친다", &b, &l, lk);
	l = (struct lk_opts){ .carves = ref, .n = 0 };
	expect_restart("보통 부팅에 예약 영역이 하나도 없다", &b, &l, lk);
	l = (struct lk_opts){ .carves = rec, .n = 0, .bootmode = 2, .no_emi = 1, .no_gpueb = 1, .no_wifi_region = 1 };
	expect_restart("복구 모드에 예약 영역이 하나도 없다", &b, &l, lk);
	expect_restart("내장 트리에 connsys 없음", &no_consys, &ok, lk);
	expect_restart("내장 트리에 /reserved-memory 없음", &no_reserved, &ok, lk);
	reset();
	make_builtin(&b);
	make_lk(&ok);
	((fdt32_t *)lk)[0] = cpu_to_fdt32(0xdeadbeef);
	CHECK(call_merged(builtin, lk, &m) && shim_warns == 1, "깨진 LK 머리를 받았다");

	puts("  실패 뒤에도 다시 합칠 수 있다(정적 버퍼와 표를 새로 쓴다)");
	reset();
	make_builtin(&(struct builtin_opts){ .device_values = 1 });
	make_lk(&ok);
	CHECK(tb375fc_merge_lk(builtin, lk) != NULL && same_tree(builtin, tb375fc_fdt), "실패 뒤 합치기");
}

/* 바뀐 곳(2026-12-11): 굽기 전 확인의 맞대기(tree_diff_ph). phandle 번호가 달라도 같은 노드를 가리키면 같다 */
static void test_phandle_diff(void)
{
	static u8 a[0x1000] __attribute__((aligned(8))), b[0x1000] __attribute__((aligned(8)));
	int renumbered = -1, off;

	puts("  phandle을 따라 맞대기: 번호만 바뀐 것은 같고, 다른 노드를 가리키거나 값이 다르면 다르다");
	/* a: x=1, w=2, v=3, y는 x를 가리킨다. b: x와 w의 번호를 바꿨다 */
	for (int t = 0; t < 2; t++) {
		void *f = t ? b : a;

		must(fdt_create_empty_tree(f, sizeof(a)), "빈 트리");
		off = node(f, "/", "x");
		must(fdt_setprop_u32(f, off, "phandle", t ? 2 : 1), "phandle");
		off = node(f, "/", "w");
		must(fdt_setprop_u32(f, off, "phandle", t ? 1 : 2), "phandle");
		off = node(f, "/", "v");
		must(fdt_setprop_u32(f, off, "phandle", 3), "phandle");
		off = node(f, "/", "y");
		must(fdt_setprop_u32(f, off, "clocks", t ? 2 : 1), "clocks");
		must(fdt_setprop_u32(f, at(f, "/y"), "reg", 5), "reg");
	}
	CHECK(tree_diff(a, b, 0) == 6, "바이트로는 세 속성(6줄)이 다르다: %d", tree_diff(a, b, 0));
	CHECK(tree_diff_ph(a, b, 0, &renumbered) == 0 && renumbered == 3, "번호만 바꾼 트리: 다른 줄 %d, 번호 %d",
	      tree_diff_ph(a, b, 0, &renumbered), renumbered);
	/* y가 b에서 v를 가리키면 다르다 */
	must(fdt_setprop_u32(b, at(b, "/y"), "clocks", 3), "clocks");
	CHECK(tree_diff_ph(a, b, 0, &renumbered) == 2, "다른 노드를 가리키는데 같다고 봤다");
	must(fdt_setprop_u32(b, at(b, "/y"), "clocks", 2), "clocks");
	/* phandle이 아닌 값(reg 5 → 6)이나 없는 phandle(7)은 다르다 */
	must(fdt_setprop_u32(b, at(b, "/y"), "reg", 6), "reg");
	CHECK(tree_diff_ph(a, b, 0, &renumbered) == 2, "phandle이 아닌 값이 다른데 같다고 봤다");
	must(fdt_setprop_u32(b, at(b, "/y"), "reg", 5), "reg");
	must(fdt_setprop_u32(b, at(b, "/y"), "clocks", 7), "clocks");
	CHECK(tree_diff_ph(a, b, 0, &renumbered) == 2, "없는 phandle을 같다고 봤다");
	/* 길이가 다르면 다르다 */
	must(fdt_setprop_u64(b, at(b, "/y"), "clocks", 2), "clocks");
	CHECK(tree_diff_ph(a, b, 0, &renumbered) == 2, "길이가 다른데 같다고 봤다");
}

static void test_names(void)
{
	char out[96];

	puts("  이름: 옛 내장 트리처럼 밑줄은 -, 소문자, @주소");
	CHECK(tb375fc_carveout_name(out, sizeof(out), "mblock-38-Shared_DMA", 0x8d900000) == 0 &&
	      !strcmp(out, "mblock-38-shared-dma@8d900000"), "'%s'", out);
	CHECK(tb375fc_carveout_name(out, sizeof(out), "mblock-1-x", 0x2c0000000ULL) == 0 && !strcmp(out, "mblock-1-x@2c0000000"),
	      "'%s'", out);
	CHECK(tb375fc_carveout_name(out, 12, "mblock-38-shared", 0x8d900000) == -FDT_ERR_NOSPACE, "긴 이름을 자르지 않고 막는다");
	CHECK(tb375fc_carveout_name(out, sizeof(out), NULL, 0) < 0, "이름 없음");
}

/* 파일 하나를 8바이트 정렬된 버퍼로 읽는다 */
static void *load(const char *path)
{
	FILE *f = fopen(path, "rb");
	void *buf;
	long n;

	if (!f || fseek(f, 0, SEEK_END) || (n = ftell(f)) <= 0 || fseek(f, 0, SEEK_SET)) {
		printf("  읽지 못했다: %s\n", path);
		exit(2);
	}
	buf = aligned_alloc(8, (n + 7) & ~7L);
	if (!buf || fread(buf, 1, n, f) != (size_t)n) {
		printf("  읽지 못했다: %s\n", path);
		exit(2);
	}
	fclose(f);
	if (fdt_check_header(buf) || fdt_totalsize(buf) > (u32)n) {
		printf("  FDT가 아니다: %s\n", path);
		exit(2);
	}
	return buf;
}

/*
 * 굽기 전 확인(merge-check.sh): 실제 내장 트리(build-test.sh의 test.dtb)와 기기에서 읽은 LK 트리
 * (/sys/firmware/buntos/lk_fdt)를 커널과 같은 코드로 합친다.
 * 바뀐 곳(2026-12-11): 내장 트리에 기기 값이 없어져 내장 트리와 맞대는 뜻이 없다. 대신 기대 트리와 맞댄다: 같은 부팅에서
 * 뜬 /sys/firmware/fdt(기기가 지금 쓰는 트리)면 새 커널이 이 기기에서 지금과 같은 트리로 켜지는지 본다. 빌드가 달라
 * dtc가 phandle 번호를 다르게 매긴 것은 같은 노드를 가리키면 같은 것으로 본다. 기대 트리가 "-"면 합쳐지는지만 본다.
 * out이 있으면 합친 트리를 쓴다(퓨즈 사본이 들어 있어 저장소 밖에 둔다). 퓨즈 사본은 값을 보이지 않고 같은지만 말한다.
 * 0 같다(또는 합쳐진다), 1 합치지 못했다(그 커널은 기기에서 다시 켜진다), 3 다르다
 */
static int check_files(const char *builtin_path, const char *lk_path, const char *expected_path, const char *out_path)
{
	void *b = load(builtin_path), *l = load(lk_path), *e = NULL;
	const void *de, *dm;
	int le, lm, diff, renumbered = 0;
	u32 mode = tb375fc_lk_bootmode_of(l);
	void *m;

	printf("  내장 트리 %u바이트, LK 트리 %u바이트, 합칠 버퍼 %d바이트\n", fdt_totalsize(b), fdt_totalsize(l), TB375FC_FDT_SIZE);
	if (mode == U32_MAX)
		puts("  LK 부팅 모드: 모름");
	else
		printf("  LK 부팅 모드: %u%s\n", mode, mode ? " (보통이 아니다: LK가 비운 묶음은 꺼진다)" : " (보통)");
	m = tb375fc_merge_lk(b, l);
	if (!m) {
		puts("  합치지 못했다(까닭은 위 경고). 이 커널은 이 기기에서 켜지지 않고 다시 켜진다");
		free(b);
		free(l);
		return 1;
	}
	printf("  합친 트리 %u바이트\n", fdt_totalsize(m));
	if (out_path) {
		FILE *f = fopen(out_path, "wb");

		if (!f || fwrite(m, 1, fdt_totalsize(m), f) != fdt_totalsize(m) || fclose(f)) {
			printf("  쓰지 못했다: %s\n", out_path);
			exit(2);
		}
		printf("  합친 트리를 썼다: %s\n", out_path);
	}
	if (!strcmp(expected_path, "-")) {
		free(b);
		free(l);
		return 0;
	}
	e = load(expected_path);
	de = fdt_getprop(e, fdt_path_offset(e, "/chosen"), "atag,devinfo", &le);
	dm = fdt_getprop(m, fdt_path_offset(m, "/chosen"), "atag,devinfo", &lm);
	printf("  퓨즈 사본: %s\n", !de ? "기대 트리에 없다" : dm && le == lm && !memcmp(de, dm, le) ? "같다" : "다르다");
	diff = tree_diff_ph(e, m, 200, &renumbered);
	printf("  기대 트리와 다른 줄 %d개(phandle 번호만 다른 속성 %d개는 같은 것으로 봤다)\n", diff, renumbered);
	free(b);
	free(l);
	free(e);
	return diff ? 3 : 0;
}

/* 바뀐 곳(2026-12-11): run.sh가 merge-check.sh를 돌려 볼 견본 트리를 dir에 쓴다(기기 값이 아닌 만든 값) */
static void write_file(const char *dir, const char *name, const void *fdt)
{
	char path[512];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	f = fopen(path, "wb");
	if (!f || fwrite(fdt, 1, fdt_totalsize(fdt), f) != fdt_totalsize(fdt) || fclose(f)) {
		printf("  쓰지 못했다: %s\n", path);
		exit(2);
	}
}

static int write_samples(const char *dir)
{
	struct lk_opts ok = { .carves = ref, .n = NREF };
	struct lk_opts bad = { .carves = ref, .n = NREF, .no_memory = 1 };

	make_builtin(&(struct builtin_opts){ .device_values = 0 });
	write_file(dir, "builtin.dtb", builtin);	/* 지금의 내장 트리 */
	make_builtin(&(struct builtin_opts){ .device_values = 1 });
	write_file(dir, "builtin-old.dtb", builtin);	/* 옛 내장 트리 = 기준 기기에서 지금 쓰는 트리 */
	make_lk(&ok);
	write_file(dir, "lk.dtb", lk);
	make_lk(&bad);
	write_file(dir, "lk-nomem.dtb", lk);
	return 0;
}

int main(int argc, char **argv)
{
	/* 줄마다 내보낸다: 산니타이저가 멈춰도 앞선 줄은 남는다 */
	setvbuf(stdout, NULL, _IOLBF, 0);
	/* 바뀐 곳(2026-12-11): 굽기 전 확인은 기대 트리(또는 "-")와 쓸 곳(없어도 된다)을 받는다 */
	if (argc == 4 || argc == 5)
		return check_files(argv[1], argv[2], argv[3], argc == 5 ? argv[4] : NULL);
	if (argc == 3 && !strcmp(argv[1], "--samples"))
		return write_samples(argv[2]);
	if (argc != 1) {
		puts("  사용법: lk-merge-test [<내장 트리> <LK 트리> <기대 트리|-> [합친 트리를 쓸 곳] | --samples <디렉터리>]");
		return 2;
	}
	test_names();
	test_reference_device();
	test_other_device(0);
	test_other_device(1);
	test_generic_builtin();
	/* 바뀐 곳(2026-12-11): 묶음 끄기, 다시 켜기, phandle을 따르는 맞대기 */
	test_groups_off();
	test_failures();
	test_phandle_diff();
	/* 바뀐 곳(2026-12-11): 부팅 모드 */
	test_bootmode_of();
	test_recovery_mode();
	test_charging_mode();
	test_partial_mode_filled();
	if (failures) {
		printf("  실패 %d개\n", failures);
		return 1;
	}
	puts("  모두 통과");
	return 0;
}
