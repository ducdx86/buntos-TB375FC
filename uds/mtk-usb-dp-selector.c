// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek USB/DP selector: the switch in the SoC that sends the SuperSpeed
 * lanes of the USB-C port to the USB 3 PHY or the DisplayPort transmitter, and
 * swaps them for the side of the plug that is in use. Found on the MT6897
 * (Lenovo TB375FC) at 0x10005600, inside the GPIO block, with no redriver
 * between it and the connector.
 *
 * As an orientation switch it puts the lanes on the USB 3 PHY and sets the
 * flip bit for a reversed plug, so the controller can train SuperSpeed.
 *
 * No documentation is public. The values are those the vendor kernel writes on
 * the same device (register version 2): 0x13 for the USB path, bit 18 for a
 * reversed plug (bit 11 on version 1). Bit 19 belongs to DisplayPort and is
 * left alone here.
 */
#include <linux/bits.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mod_devicetable.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/usb/typec_mux.h>

#define UDS_USB_PATH	0x13
#define UDS_USB_MASK	GENMASK(4, 0)
#define UDS_FLIP	BIT(18)

/* test: 0 = only the flip bit, like the vendor source; 1 = also write the USB path 0x13 */
static bool set_path;
module_param(set_path, bool, 0644);

struct usb_dp_selector {
	struct device *dev;
	void __iomem *reg;
	struct typec_switch_dev *sw;
	struct mutex lock;
};

static int usb_dp_selector_switch_set(struct typec_switch_dev *sw,
				      enum typec_orientation orientation)
{
	struct usb_dp_selector *uds = typec_switch_get_drvdata(sw);
	u32 val;

	mutex_lock(&uds->lock);
	u32 old;

	val = old = readl(uds->reg);
	if (set_path)
		val = (val & ~UDS_USB_MASK) | UDS_USB_PATH;
	if (orientation == TYPEC_ORIENTATION_REVERSE)
		val |= UDS_FLIP;
	else if (orientation == TYPEC_ORIENTATION_NORMAL)
		val &= ~UDS_FLIP;
	/* With nothing attached the lanes stay as they were */
	writel(val, uds->reg);
	mutex_unlock(&uds->lock);

	dev_info(uds->dev, "orientation %d: %#010x -> %#010x\n", orientation, old, val);
	return 0;
}

static int usb_dp_selector_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct typec_switch_desc sw_desc = { };
	struct usb_dp_selector *uds;
	struct resource *res;

	uds = devm_kzalloc(dev, sizeof(*uds), GFP_KERNEL);
	if (!uds)
		return -ENOMEM;
	uds->dev = dev;
	mutex_init(&uds->lock);

	/* The register sits inside the GPIO block, whose driver owns the region */
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -EINVAL;
	uds->reg = devm_ioremap(dev, res->start, resource_size(res));
	if (!uds->reg)
		return -ENOMEM;

	sw_desc.drvdata = uds;
	sw_desc.fwnode = dev_fwnode(dev);
	sw_desc.set = usb_dp_selector_switch_set;
	uds->sw = typec_switch_register(dev, &sw_desc);
	if (IS_ERR(uds->sw))
		return dev_err_probe(dev, PTR_ERR(uds->sw), "failed to register the switch\n");

	platform_set_drvdata(pdev, uds);
	dev_info(dev, "probe: reg %#010x set_path %d\n", readl(uds->reg), set_path);
	return 0;
}

static void usb_dp_selector_remove(struct platform_device *pdev)
{
	struct usb_dp_selector *uds = platform_get_drvdata(pdev);

	typec_switch_unregister(uds->sw);
}

static const struct of_device_id usb_dp_selector_of_match[] = {
	{ .compatible = "mediatek,mt6897-usb-dp-selector" },
	{ }
};
MODULE_DEVICE_TABLE(of, usb_dp_selector_of_match);

static struct platform_driver usb_dp_selector_driver = {
	.driver = {
		.name = "mtk-usb-dp-selector",
		.of_match_table = usb_dp_selector_of_match,
	},
	.probe = usb_dp_selector_probe,
	.remove = usb_dp_selector_remove,
};
module_platform_driver(usb_dp_selector_driver);

MODULE_DESCRIPTION("MediaTek USB/DP selector for USB-C SuperSpeed lanes");
MODULE_LICENSE("GPL");
