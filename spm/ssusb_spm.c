// SPDX-License-Identifier: GPL-2.0-only
/*
 * TB375FC test: hold the SSUSB SPM resource requests on, as the vendor mtu3 does
 * at probe (ssusb_hwrscs_req MTU3_STATE_POWER_ON). IPPC SPM_CTRL at 0x11203e40,
 * ACK at +0x44. Prints the values; dry_run=1 only reads.
 */
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>

#define IPPC_BASE	0x11203e00
#define SPM_CTRL	0x40
#define SPM_ACK		0x44
#define REQ_MSK		0x5f	/* SRCCLKENA INFRE APSRC VRF18 DDR EMI, as the vendor REQ_MSK */

static bool dry_run;
module_param(dry_run, bool, 0444);
static uint mask = REQ_MSK;
module_param(mask, uint, 0444);

static void __iomem *ippc;

static int __init ssusb_spm_init(void)
{
	u32 ctrl, ack;
	int ret;

	ippc = ioremap(IPPC_BASE, 0x100);
	if (!ippc)
		return -ENOMEM;
	ctrl = readl(ippc + SPM_CTRL);
	ack = readl(ippc + SPM_ACK);
	pr_info("ssusb_spm: before ctrl %#010x ack %#010x hwid %#010x\n",
		ctrl, ack, readl(ippc + 0xa0));
	if (dry_run)
		return 0;
	ctrl &= ~GENMASK(14, 8);
	ctrl |= mask;
	writel(ctrl, ippc + SPM_CTRL);
	ret = readl_poll_timeout(ippc + SPM_ACK, ack, (ack & mask) == mask, 100, 20000);
	pr_info("ssusb_spm: after ctrl %#010x ack %#010x%s\n", readl(ippc + SPM_CTRL),
		ack, ret ? " (ack timeout)" : "");
	return 0;
}

static void __exit ssusb_spm_exit(void)
{
	pr_info("ssusb_spm: unload, ctrl left %#010x\n", readl(ippc + SPM_CTRL));
	iounmap(ippc);
}

module_init(ssusb_spm_init);
module_exit(ssusb_spm_exit);
MODULE_DESCRIPTION("TB375FC test: hold the SSUSB SPM resource requests on");
MODULE_LICENSE("GPL");
