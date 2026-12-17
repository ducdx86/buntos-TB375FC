/* SPDX-FileCopyrightText: 2026 buntOS contributors */
/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * builtin-dtb.py가 setup.c에 넣는 C 코드를 사용자 공간에서 돌리기 위한 커널 함수 흉내.
 * 물리 주소는 SHIM_RAM_BASE부터의 배열(shim_ram)로 본다. 각 함수는 커널(7.2.12)의 같은 이름 함수가 이 코드에
 * 보이는 동작만 흉내 낸다: fixmap_remap_fdt는 arch/arm64/mm/fixmap.c처럼 magic과 2 MiB 한도를 보고,
 * sysfs_bin_attr_simple_read는 fs/sysfs/file.c처럼 private에서 복사한다(범위는 sysfs가 attr->size로 자른다).
 * 실패를 일부러 일으키는 스위치(shim_fail_*)와 부른 횟수(shim_*_calls)로 시험이 결과를 본다.
 */
#ifndef KSHIM_H
#define KSHIM_H

#include <ctype.h>
#include <setjmp.h>
#include <stdbool.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include "libfdt.h"

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint64_t phys_addr_t;

#define __init
#define __initdata
#define __ro_after_init
#define U32_MAX UINT32_MAX
#define SZ_64K 0x10000
#define IS_ALIGNED(x, a) (((x) & ((__typeof__(x))(a) - 1)) == 0)
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define COMMAND_LINE_SIZE 2048
#define PAGE_KERNEL 0
#define MEMREMAP_WB 1
#define MAX_FDT_SIZE (2 * 1024 * 1024)
#define __aligned(x) __attribute__((aligned(x)))

#define SHIM_RAM_BASE 0x40000000ULL
#define SHIM_RAM_SIZE (8u << 20)
/* 물리 주소의 정렬이 배열 안 위치의 정렬과 같도록 쪽 크기로 맞춘다 */
static u8 shim_ram[SHIM_RAM_SIZE] __attribute__((aligned(4096)));

static int shim_warns, shim_infos;
/* 바뀐 곳(2026-12-11): 경고의 글도 모아 둔다. 시험이 까닭(어느 값이 맞지 않았는지)을 본다 */
static char shim_warn_log[1024];
#define pr_warn(...)                                                                                     \
	(shim_warns++,                                                                                   \
	 snprintf(shim_warn_log + strlen(shim_warn_log), sizeof(shim_warn_log) - strlen(shim_warn_log), \
		  __VA_ARGS__),                                                                          \
	 printf("    pr_warn: " __VA_ARGS__))
/* 바뀐 곳(2026-12-10): LK 값 합치기가 성공을 알린다 */
#define pr_info(...) (shim_infos++, printf("    pr_info: " __VA_ARGS__))

/*
 * 바뀐 곳(2026-12-11): 합치지 못하면 tb375fc_merged_fdt()가 PSCI SYSTEM_RESET을 SMC로 부른다. 값은
 * include/uapi/linux/psci.h, 꼴은 include/linux/arm-smccc.h의 arm_smccc_smc(인자 8개와 결과). 시험은 shim_restart를
 * setjmp로 걸고(shim_restart_armed) 부르며, 여기서 함수 번호를 적고 그리로 돌아간다. 걸지 않고 부르면 시험이 틀린
 * 것이라 멈춘다. 펌웨어가 거절했을 때의 wfi() 고리까지는 오지 않으므로 오면 멈춘다.
 */
#define PSCI_0_2_FN_BASE 0x84000000UL
#define PSCI_0_2_FN(n) (PSCI_0_2_FN_BASE + (n))
#define PSCI_0_2_FN_SYSTEM_RESET PSCI_0_2_FN(9)

struct arm_smccc_res {
	unsigned long a0, a1, a2, a3;
};

static jmp_buf shim_restart;
static int shim_restart_armed, shim_smc_calls;
static unsigned long shim_smc_fn;

static void arm_smccc_smc(unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3, unsigned long a4,
			  unsigned long a5, unsigned long a6, unsigned long a7, struct arm_smccc_res *res)
{
	shim_smc_calls++;
	shim_smc_fn = a0;
	if (!shim_restart_armed || a1 || a2 || a3 || a4 || a5 || a6 || a7 || !res)
		abort();
	longjmp(shim_restart, 1);
}
#define wfi() abort()

/* late_initcall(fn): 시험이 직접 부르도록 함수 포인터만 남긴다 */
#define late_initcall(fn) static int (*const shim_late_initcall)(void) = fn

static void *shim_phys(phys_addr_t p, size_t n)
{
	if (p < SHIM_RAM_BASE || p - SHIM_RAM_BASE + n > SHIM_RAM_SIZE)
		return NULL;
	return shim_ram + (p - SHIM_RAM_BASE);
}

static inline u32 get_unaligned_le32(const void *p)
{
	const u8 *b = p;

	return b[0] | b[1] << 8 | b[2] << 16 | (u32)b[3] << 24;
}

/* include/linux/unaligned.h의 get_unaligned_be64 (LK 값 합치기가 예약 영역의 주소를 읽는다) */
static inline u64 get_unaligned_be64(const void *p)
{
	const u8 *b = p;
	u64 v = 0;

	for (int i = 0; i < 8; i++)
		v = v << 8 | b[i];
	return v;
}

/* lib/string.c의 strnstr: s1의 앞 len바이트 안에서 s2를 찾는다 */
static char *shim_strnstr(const char *s1, const char *s2, size_t len)
{
	size_t l2 = strlen(s2);

	if (!l2)
		return (char *)s1;
	while (len >= l2) {
		len--;
		if (!memcmp(s1, s2, l2))
			return (char *)s1;
		s1++;
	}
	return NULL;
}
#define strnstr shim_strnstr

/* lib/string.c의 strlcat */
static size_t shim_strlcat(char *dest, const char *src, size_t count)
{
	size_t dsize = strlen(dest), len = strlen(src), res = dsize + len;

	if (dsize >= count)
		abort();
	dest += dsize;
	count -= dsize;
	if (len >= count)
		len = count - 1;
	memcpy(dest, src, len);
	dest[len] = 0;
	return res;
}
#define strlcat shim_strlcat

static char boot_command_line[COMMAND_LINE_SIZE];

/* lib/crc32.c의 crc32_be (다항식 0x04c11db7, 비트 하나씩) */
static u32 crc32_be(u32 crc, const void *p, size_t len)
{
	const u8 *b = p;

	while (len--) {
		crc ^= (u32)*b++ << 24;
		for (int i = 0; i < 8; i++)
			crc = (crc << 1) ^ ((crc & 0x80000000u) ? 0x04c11db7u : 0);
	}
	return crc;
}

static void *fixmap_remap_fdt(phys_addr_t dt_phys, int *size, int prot)
{
	void *v = shim_phys(dt_phys, sizeof(struct fdt_header));

	(void)prot;
	if (!v || fdt_magic(v) != FDT_MAGIC)
		return NULL;
	*size = fdt_totalsize(v);
	if (*size > MAX_FDT_SIZE || !shim_phys(dt_phys, *size))
		return NULL;
	return v;
}

static void *early_memremap(phys_addr_t p, unsigned long n)
{
	return shim_phys(p, n);
}

static void early_memunmap(void *v, unsigned long n)
{
	(void)v;
	(void)n;
}

static int shim_fail_memblock, shim_fail_memremap, shim_fail_kobject, shim_fail_sysfs;
static int shim_memblock_calls, shim_memremap_calls, shim_memunmap_calls, shim_kobject_put_calls;
static phys_addr_t shim_reserved_base;
static phys_addr_t shim_reserved_size;

static int memblock_reserve(phys_addr_t base, phys_addr_t size)
{
	shim_memblock_calls++;
	if (shim_fail_memblock)
		return -ENOMEM;
	shim_reserved_base = base;
	shim_reserved_size = size;
	return 0;
}

static void *memremap(phys_addr_t p, size_t n, unsigned long flags)
{
	(void)flags;
	if (shim_fail_memremap)
		return NULL;
	shim_memremap_calls++;
	return shim_phys(p, n);
}

static void memunmap(void *v)
{
	(void)v;
	shim_memunmap_calls++;
}

struct kobject {
	const char *name;
	struct kobject *parent;
};
static struct kobject shim_firmware = { "firmware", NULL };
static struct kobject *firmware_kobj = &shim_firmware;
static struct kobject shim_made;

static struct kobject *kobject_create_and_add(const char *name, struct kobject *parent)
{
	if (shim_fail_kobject)
		return NULL;
	shim_made.name = name;
	shim_made.parent = parent;
	return &shim_made;
}

static void kobject_put(struct kobject *k)
{
	(void)k;
	shim_kobject_put_calls++;
}

struct file;
struct bin_attribute {
	struct {
		const char *name;
		unsigned int mode;
	} attr;
	size_t size;
	void *private;
	ssize_t (*read)(struct file *, struct kobject *, const struct bin_attribute *, char *, off_t, size_t);
};

static ssize_t sysfs_bin_attr_simple_read(struct file *f, struct kobject *k, const struct bin_attribute *a,
					  char *buf, off_t off, size_t count)
{
	(void)f;
	(void)k;
	memcpy(buf, (const char *)a->private + off, count);
	return count;
}

#define BIN_ATTR_SIMPLE_ADMIN_RO(_name) \
	struct bin_attribute bin_attr_##_name = { { #_name, 0400 }, 0, NULL, sysfs_bin_attr_simple_read }

static const struct bin_attribute *shim_sysfs_attr;
static struct kobject *shim_sysfs_dir;

static int sysfs_create_bin_file(struct kobject *k, const struct bin_attribute *a)
{
	if (shim_fail_sysfs)
		return -EEXIST;
	shim_sysfs_dir = k;
	shim_sysfs_attr = a;
	return 0;
}

#endif
