#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Run after test-kernel/builtin-dtb.py. Lets the kernel with the built-in
# TB375FC tree start from the UEFI boot manager (djpallax/tb375fc-boot-manager):
# it copies the EFI stub's /chosen parameters into the built-in tree and keeps
# the native memory banks. Adapted from that project's tb375fc-efi-kernel.patch.
# build.sh prepare restores the tree.
import sys
t = sys.argv[1]
p = t + '/arch/arm64/kernel/setup.c'
s = open(p).read()

helper = '''extern char __tb375fc_dtb[];

/*
 * Keep the built-in Lenovo tree while retaining the parameters supplied by
 * the EFI stub. The boot manager marks its tree with tb375fc,uefi-trial.
 */
static void __init tb375fc_efi_handoff(const void *incoming, void *board)
{
	static const struct {
		const char *name;
		int len;
	} props[] = {
		{ "linux,uefi-system-table", 8 },
		{ "linux,uefi-mmap-start", 8 },
		{ "linux,uefi-mmap-size", 4 },
		{ "linux,uefi-mmap-desc-size", 4 },
		{ "linux,uefi-mmap-desc-ver", 4 },
	};
	int from, to, len, i;
	const void *value;

	if (!incoming || fdt_check_header(incoming))
		return;
	from = fdt_path_offset(incoming, "/chosen");
	if (from < 0 || !fdt_getprop(incoming, from, "tb375fc,uefi-trial", NULL))
		return;

	to = fdt_path_offset(board, "/chosen");
	if (to < 0)
		panic("TB375FC: EFI handoff has no native /chosen");
	for (i = 0; i < ARRAY_SIZE(props); i++) {
		value = fdt_getprop(incoming, from, props[i].name, &len);
		if (!value || len != props[i].len ||
		    fdt_setprop(board, to, props[i].name, value, len))
			panic("TB375FC: invalid EFI parameter %s", props[i].name);
	}
	if (fdt_setprop_empty(board, to, "tb375fc,uefi-trial"))
		panic("TB375FC: EFI handoff cannot mark native DT");
	pr_info("TB375FC: accepted EFI handoff with native DT\\n");
}

static void __init setup_machine_fdt(phys_addr_t dt_phys)
{
	int size = 0;
	void *dt_virt = (void *)__tb375fc_dtb;
	const char *name;

	tb375fc_efi_handoff(dt_phys ? fixmap_remap_fdt(dt_phys, &size, PAGE_KERNEL) : NULL,
			    dt_virt);

	/* Test kernel: ignore the bootloader's tree and use the built-in one */
	dt_phys = __pa_symbol(__tb375fc_dtb);
'''
old = '''extern const char __tb375fc_dtb[];

static void __init setup_machine_fdt(phys_addr_t dt_phys)
{
	int size = 0;
	void *dt_virt = (void *)__tb375fc_dtb;
	const char *name;

	/* Test kernel: ignore the bootloader's tree and use the built-in one */
	dt_phys = __pa_symbol(__tb375fc_dtb);
'''
assert s.count(old) == 1, 'run test-kernel/builtin-dtb.py first'
s = s.replace(old, helper)
if '#include <linux/libfdt.h>' not in s:
    s = s.replace('#include <linux/of_fdt.h>', '#include <linux/of_fdt.h>\n#include <linux/libfdt.h>', 1)
assert '#include <linux/libfdt.h>' in s
open(p, 'w').write(s)

# The built-in tree must be writable and have room for the new properties.
d = t + '/arch/arm64/kernel/tb375fc-dtb.S'
ds = open(d).read()
assert '.section .rodata, "a"' in ds
open(d, 'w').write(ds.replace('.section .rodata, "a"', '.section .data, "aw"'))

e = t + '/drivers/firmware/efi/efi-init.c'
es = open(e).read()
old = '\tif (is_kho_boot()) {\n'
new = '''\tif (of_flat_dt_is_compatible(of_get_flat_dt_root(), "lenovo,tb375fc") &&
\t    of_get_flat_dt_prop(of_get_flat_dt_subnode_by_name(of_get_flat_dt_root(), "chosen"),
\t\t\t       "tb375fc,uefi-trial", NULL)) {
\t\t/* The boot manager maps only its loader arenas and verified devices. */
\t\tpr_info("TB375FC: retaining native DT memory banks\\n");
\t} else if (is_kho_boot()) {
'''
assert es.count(old) == 1
open(e, 'w').write(es.replace(old, new))
print('EFI handoff applied')
