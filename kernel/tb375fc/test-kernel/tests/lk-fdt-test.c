// SPDX-FileCopyrightText: 2026 buntOS contributors
// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * builtin-dtb.py가 setup.c에 넣는 코드의 단위 시험. run.sh가 고친 setup.c에서 그 코드만 떠서 extracted.c로 두고,
 * 커널 함수 흉내(kshim.h)와 함께 컴파일한다. LK 트리는 libfdt로 시험마다 새로 만든다.
 * 보는 것: 부팅 모드·까닭 읽기(이미 기기에서 쓰는 코드), LK 트리 남기기(memblock, CRC), /sys/firmware/buntos/lk_fdt
 * 만들기와 실패마다 정리(memunmap, kobject_put)
 */
#include "kshim.h"
#include "extracted.c"

static int failures;

#define CHECK(cond, ...)                              \
	do {                                          \
		if (!(cond)) {                        \
			failures++;                   \
			printf("    실패: " __VA_ARGS__); \
			printf("  (%s:%d)\n", __FILE__, __LINE__); \
		}                                     \
	} while (0)

#define LK_PHYS (SHIM_RAM_BASE + 0x100000)
#define INITRD_PHYS (SHIM_RAM_BASE + 0x400000)
#define BASE_CMDLINE "console=tty0 root=PARTLABEL=buntos"

struct lk_opts {
	int chosen;          /* /chosen를 넣는다 */
	int bootmode;        /* atag,boot의 셋째 낱말. 음수면 넣지 않는다 */
	int bootlen;         /* atag,boot 길이 (기본 12) */
	int cells64;         /* initrd 주소를 64비트 둘로 */
	const char *bootcfg; /* initrd 끝의 bootconfig 본문. NULL이면 없다 */
	u32 bootcfg_size;    /* 0이 아니면 bootconfig 머리의 크기를 이 값으로 속인다 */
};

static void reset(void)
{
	memset(shim_ram, 0, sizeof(shim_ram));
	tb375fc_lk_bootmode = U32_MAX;
	tb375fc_lk_bootreason[0] = '\0';
	tb375fc_lk_fdt_phys = 0;
	tb375fc_lk_fdt_size = 0;
	tb375fc_lk_fdt_crc = 0;
	strcpy(boot_command_line, BASE_CMDLINE);
	shim_fail_memblock = shim_fail_memremap = shim_fail_kobject = shim_fail_sysfs = 0;
	shim_memblock_calls = shim_memremap_calls = shim_memunmap_calls = shim_kobject_put_calls = 0;
	shim_reserved_base = shim_reserved_size = 0;
	shim_sysfs_attr = NULL;
	shim_sysfs_dir = NULL;
	shim_warns = 0;
}

/* LK 트리와 initrd(끝에 bootconfig)를 가짜 RAM에 놓는다. 트리의 크기를 낸다 */
static int make_lk(phys_addr_t at, const struct lk_opts *o)
{
	void *fdt = shim_phys(at, 0x10000);
	u64 start = INITRD_PHYS, end = INITRD_PHYS + 0x2000;
	u8 boot[16] = { 0 };

	fdt_create(fdt, 0x10000);
	fdt_finish_reservemap(fdt);
	fdt_begin_node(fdt, "");
	fdt_property_string(fdt, "model", "Lenovo TB375FC (LK)");
	if (o->chosen) {
		fdt_begin_node(fdt, "chosen");
		if (o->bootmode >= 0) {
			boot[8] = (u8)o->bootmode; /* 작은 끝 u32 셋째 낱말 */
			fdt_property(fdt, "atag,boot", boot, o->bootlen ? o->bootlen : 12);
		}
		if (o->cells64) {
			fdt64_t s = cpu_to_fdt64(start), e = cpu_to_fdt64(end);

			fdt_property(fdt, "linux,initrd-start", &s, 8);
			fdt_property(fdt, "linux,initrd-end", &e, 8);
		} else {
			fdt_property_u32(fdt, "linux,initrd-start", (u32)start);
			fdt_property_u32(fdt, "linux,initrd-end", (u32)end);
		}
		/* 퓨즈 사본처럼 기기 값이 든 큰 속성 */
		void *devinfo;

		fdt_property_placeholder(fdt, "atag,devinfo", 0x400, &devinfo);
		memset(devinfo, 0xa5, 0x400);
		fdt_end_node(fdt);
	}
	fdt_end_node(fdt);
	fdt_finish(fdt);

	if (o->bootcfg) {
		u8 *tail = shim_phys(end, 0);
		u32 len = strlen(o->bootcfg);
		u8 *data = tail - 20 - len;

		memcpy(data, o->bootcfg, len);
		u32 size = o->bootcfg_size ? o->bootcfg_size : len;
		memcpy(tail - 20, &size, 4); /* 작은 끝 (x86·arm64 모두) */
		memset(tail - 16, 0, 4);     /* 검사합은 이 코드가 보지 않는다 */
		memcpy(tail - 12, "#BOOTCONFIG\n", 12);
	}
	return fdt_totalsize(fdt);
}

static void test_normal(void)
{
	struct lk_opts o = { .chosen = 1, .bootmode = 8, .bootcfg = "androidboot.bootreason = \"usb\"\nandroidboot.x = 1\n" };
	char buf[0x10000];
	int size;

	puts("  보통: 꺼진 채 충전 부팅, bootconfig 있음");
	reset();
	size = make_lk(LK_PHYS, &o);
	tb375fc_lk_boot_info(LK_PHYS);
	CHECK(tb375fc_lk_bootmode == 8, "부팅 모드 %u", tb375fc_lk_bootmode);
	CHECK(!strcmp(tb375fc_lk_bootreason, "usb"), "까닭 '%s'", tb375fc_lk_bootreason);
	CHECK(shim_reserved_base == LK_PHYS && shim_reserved_size == (phys_addr_t)size, "LK 트리를 통째로 잡지 않았다");
	CHECK(tb375fc_lk_fdt_size == size && tb375fc_lk_fdt_phys == LK_PHYS, "남길 트리를 적지 않았다");
	tb375fc_lk_cmdline();
	CHECK(!strcmp(boot_command_line, BASE_CMDLINE " buntos.lk_bootmode=8 buntos.lk_bootreason=usb"),
	      "명령줄 '%s'", boot_command_line);

	CHECK(shim_late_initcall() == 0, "lk_fdt를 만들지 못했다");
	CHECK(shim_sysfs_attr && !strcmp(shim_sysfs_attr->attr.name, "lk_fdt"), "파일 이름");
	CHECK(shim_sysfs_attr && shim_sysfs_attr->attr.mode == 0400, "root만 읽어야 한다");
	CHECK(shim_sysfs_attr && shim_sysfs_attr->size == (size_t)size, "파일 크기");
	CHECK(shim_sysfs_dir && !strcmp(shim_sysfs_dir->name, "buntos") && shim_sysfs_dir->parent == firmware_kobj,
	      "/sys/firmware/buntos 아래가 아니다");
	if (shim_sysfs_attr) {
		shim_sysfs_attr->read(NULL, NULL, shim_sysfs_attr, buf, 0, shim_sysfs_attr->size);
		CHECK(!memcmp(buf, shim_phys(LK_PHYS, size), size), "읽은 내용이 LK 트리와 다르다");
		CHECK(fdt_check_header(buf) == 0, "읽은 것이 FDT가 아니다");
	}
	CHECK(shim_memunmap_calls == 0, "만든 뒤 매핑을 풀면 안 된다");
}

static void test_rejected_pointers(void)
{
	struct lk_opts o = { .chosen = 1, .bootmode = 0 };

	puts("  거르기: 0, 8바이트 정렬이 아닌 주소, FDT가 아닌 곳");
	reset();
	tb375fc_lk_boot_info(0);
	CHECK(shim_memblock_calls == 0 && tb375fc_lk_bootmode == U32_MAX, "주소 0을 읽었다");

	reset();
	/* 트리는 정렬된 곳에 만들고 4바이트 옆으로 옮긴다(libfdt는 정렬 안 된 곳에 쓰지 않는다) */
	memmove(shim_phys(LK_PHYS + 4, 0x10000), shim_phys(LK_PHYS, 0x10000), make_lk(LK_PHYS, &o));
	tb375fc_lk_boot_info(LK_PHYS + 4);
	CHECK(shim_memblock_calls == 0 && tb375fc_lk_bootmode == U32_MAX, "정렬 안 된 주소를 읽었다");

	reset();
	tb375fc_lk_boot_info(LK_PHYS); /* 빈 RAM: magic이 없다 */
	CHECK(shim_memblock_calls == 0 && tb375fc_lk_fdt_size == 0, "FDT가 아닌 곳을 잡았다");
	CHECK(shim_late_initcall() == 0 && !shim_sysfs_attr && shim_memremap_calls == 0, "남긴 것이 없는데 만들었다");
	tb375fc_lk_cmdline();
	CHECK(!strcmp(boot_command_line, BASE_CMDLINE), "모르는 부팅 모드를 명령줄에 붙였다");
}

static void test_memblock_fails(void)
{
	struct lk_opts o = { .chosen = 1, .bootmode = 0, .bootcfg = "androidboot.bootreason=reboot\n" };

	puts("  memblock이 못 잡음: 부팅 모드는 그대로 읽고 lk_fdt는 만들지 않는다");
	reset();
	make_lk(LK_PHYS, &o);
	shim_fail_memblock = 1;
	tb375fc_lk_boot_info(LK_PHYS);
	CHECK(tb375fc_lk_bootmode == 0 && !strcmp(tb375fc_lk_bootreason, "reboot"), "부팅 모드를 잃었다");
	CHECK(tb375fc_lk_fdt_size == 0, "잡지 못한 트리를 적었다");
	CHECK(shim_late_initcall() == 0 && !shim_sysfs_attr, "잡지 못한 트리를 내놓았다");
}

static void test_overwritten(void)
{
	struct lk_opts o = { .chosen = 1, .bootmode = 0 };
	int size;

	puts("  부팅 뒤 덮어쓰임: CRC가 달라 내놓지 않는다");
	reset();
	size = make_lk(LK_PHYS, &o);
	tb375fc_lk_boot_info(LK_PHYS);
	((u8 *)shim_phys(LK_PHYS, size))[size - 1] ^= 0xff;
	CHECK(shim_late_initcall() == 0, "덮어쓰인 트리에서 오류를 냈다(조용히 넘어가야 한다)");
	CHECK(!shim_sysfs_attr && shim_warns == 1, "덮어쓰인 트리를 내놓았거나 알리지 않았다");
	CHECK(shim_memremap_calls == shim_memunmap_calls, "매핑을 풀지 않았다");
}

static void test_init_failures(void)
{
	struct lk_opts o = { .chosen = 1, .bootmode = 0 };

	puts("  늦은 initcall 실패: memremap, kobject, sysfs마다 정리");
	reset();
	make_lk(LK_PHYS, &o);
	tb375fc_lk_boot_info(LK_PHYS);
	shim_fail_memremap = 1;
	CHECK(shim_late_initcall() == -ENOMEM && !shim_sysfs_attr, "memremap 실패");

	reset();
	make_lk(LK_PHYS, &o);
	tb375fc_lk_boot_info(LK_PHYS);
	shim_fail_kobject = 1;
	CHECK(shim_late_initcall() == -ENOMEM, "kobject 실패를 알리지 않았다");
	CHECK(shim_memunmap_calls == 1 && shim_kobject_put_calls == 0, "kobject 실패 뒤 정리");

	reset();
	make_lk(LK_PHYS, &o);
	tb375fc_lk_boot_info(LK_PHYS);
	shim_fail_sysfs = 1;
	CHECK(shim_late_initcall() == -EEXIST, "sysfs 실패를 알리지 않았다");
	CHECK(shim_memunmap_calls == 1 && shim_kobject_put_calls == 1, "sysfs 실패 뒤 정리");
}

static void test_odd_trees(void)
{
	struct lk_opts no_chosen = { .chosen = 0 };
	struct lk_opts short_boot = { .chosen = 1, .bootmode = 8, .bootlen = 8 };
	struct lk_opts long_reason = { .chosen = 1, .bootmode = 0, .cells64 = 1,
				       .bootcfg = "androidboot.bootreason=\"abcdefghijklmnopqrstuvwxyz0123\"\n" };
	struct lk_opts lying_size = { .chosen = 1, .bootmode = 0, .bootcfg = "androidboot.bootreason=usb\n",
				      .bootcfg_size = 0x20000 };
	struct lk_opts odd_chars = { .chosen = 1, .bootmode = 0, .bootcfg = "androidboot.bootreason=\"a b;rm\"\n" };

	puts("  드문 트리: /chosen 없음, 짧은 atag,boot, 긴 까닭, 크기를 속인 bootconfig, 이상한 글자");
	reset();
	make_lk(LK_PHYS, &no_chosen);
	tb375fc_lk_boot_info(LK_PHYS);
	CHECK(tb375fc_lk_bootmode == U32_MAX, "/chosen 없이 부팅 모드를 읽었다");
	CHECK(tb375fc_lk_fdt_size > 0 && shim_late_initcall() == 0 && shim_sysfs_attr, "/chosen이 없어도 트리는 내놓아야 한다");

	reset();
	make_lk(LK_PHYS, &short_boot);
	tb375fc_lk_boot_info(LK_PHYS);
	CHECK(tb375fc_lk_bootmode == U32_MAX, "12바이트보다 짧은 atag,boot를 읽었다");

	reset();
	make_lk(LK_PHYS, &long_reason);
	tb375fc_lk_boot_info(LK_PHYS);
	CHECK(strlen(tb375fc_lk_bootreason) == sizeof(tb375fc_lk_bootreason) - 1, "긴 까닭을 자르지 않았다 ('%s')",
	      tb375fc_lk_bootreason);
	CHECK(!strncmp(tb375fc_lk_bootreason, "abcdefghijklmnopqrstuvw", 23), "64비트 initrd 주소를 읽지 못했다");

	reset();
	make_lk(LK_PHYS, &lying_size);
	tb375fc_lk_boot_info(LK_PHYS);
	CHECK(tb375fc_lk_bootreason[0] == '\0', "창보다 큰 bootconfig를 믿었다");

	reset();
	make_lk(LK_PHYS, &odd_chars);
	tb375fc_lk_boot_info(LK_PHYS);
	tb375fc_lk_cmdline();
	CHECK(!strcmp(tb375fc_lk_bootreason, "a"), "명령줄에 들어갈 까닭에 공백·기호를 받았다 ('%s')", tb375fc_lk_bootreason);
}

int main(void)
{
	test_normal();
	test_rejected_pointers();
	test_memblock_fails();
	test_overwritten();
	test_init_failures();
	test_odd_trees();
	if (failures) {
		printf("  실패 %d개\n", failures);
		return 1;
	}
	puts("  모두 통과");
	return 0;
}
