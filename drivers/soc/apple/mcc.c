// SPDX-License-Identifier: GPL-2.0-only OR MIT

#include <linux/bitfield.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#define MCC_SLICE_STATUS(n)	(0x1c04 + (n) * 0x40000)
#define MCC_STATUS_TAG_WAYS	GENMASK(8, 4)
#define MCC_STATUS_DATA_WAYS	GENMASK(13, 9)
#define MCC_CACHE_INFO		0x100028
#define MCC_INFO_SIZE_MB	GENMASK(15, 8)
#define MCC_CACHE_ENABLE	0x1c1c00

#define MCC_NR_SLICES		2
#define MCC_NR_WAYS		16

static bool apple_mcc_on(u32 status)
{
	return FIELD_GET(MCC_STATUS_TAG_WAYS, status) == MCC_NR_WAYS &&
	       FIELD_GET(MCC_STATUS_DATA_WAYS, status) == MCC_NR_WAYS;
}

static int apple_mcc_enable(void __iomem *base)
{
	unsigned int i;
	u32 status;
	int ret;

	writel(1, base + MCC_CACHE_ENABLE);
	for (i = 0; i < MCC_NR_SLICES; i++) {
		ret = readl_poll_timeout(base + MCC_SLICE_STATUS(i), status, apple_mcc_on(status),
					 1, 10000);
		if (ret)
			return ret;
	}
	return 0;
}

static int apple_mcc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	unsigned int i, size = 0;
	int ret;

	for (i = 0; i < pdev->num_resources; i++) {
		void __iomem *base = devm_platform_ioremap_resource(pdev, i);

		if (IS_ERR(base))
			return PTR_ERR(base);
		ret = apple_mcc_enable(base);
		if (ret)
			return dev_err_probe(dev, ret, "controller %u did not power its cache up\n", i);
		size += FIELD_GET(MCC_INFO_SIZE_MB, readl(base + MCC_CACHE_INFO));
	}
	dev_info(dev, "%u MiB system cache enabled\n", size);
	return 0;
}

static const struct of_device_id apple_mcc_of_match[] = {
	{ .compatible = "apple,t8132-mcc" },
	{}
};
MODULE_DEVICE_TABLE(of, apple_mcc_of_match);

static struct platform_driver apple_mcc_driver = {
	.driver = {
		.name = "apple-mcc",
		.of_match_table = apple_mcc_of_match,
		.suppress_bind_attrs = true,
	},
	.probe = apple_mcc_probe,
};
module_platform_driver(apple_mcc_driver);

MODULE_DESCRIPTION("Apple memory cache controller");
MODULE_LICENSE("Dual MIT/GPL");
