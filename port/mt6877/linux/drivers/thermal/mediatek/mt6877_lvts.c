// SPDX-License-Identifier: GPL-2.0-only
/*
 * MT6877 LVTS, based on the Pissarro 4.14 mtk_lvts_tc and mtk_tc_wrapper.
 * Unlike the auto-RCK parts, five controllers share one set of boot tags
 * and one thermal zone. Keep the original MCU-before-AP fuse ordering.
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/soc/mediatek/mt6877-devinfo.h>
#include <linux/thermal.h>

#include "mt6877_lvts_cal.h"

#define MONCTL0		0x00
#define MONCTL1		0x04
#define MONCTL2		0x08
#define MONINT		0x0c
#define MSRCTL0		0x38
#define MSRCTL1		0x3c
#define TSSEL		0x40
#define CALSCALE	0x48
#define DEVICE_ID	0x4c
#define CONFIG_ASIF	0x50
#define EDATA(n)	(0x54 + 4 * (n))
#define MSR(n)		(0x90 + 4 * (n))
#define RDATA0		0xb0
#define CLKEN		0xe4
#define ASIF_BUSY	BIT(24)
#define SENSING		BIT(25)
#define PAUSED		0x10e
#define RC_MASK		GENMASK(23, 0)

static const u8 sensors[] = { 2, 4, 4, 2, 3 };

struct mt6877_bank {
	void __iomem *base;
	u32 resistance[4];
	u32 rc;
	bool owned;
};

struct mt6877_lvts {
	struct mt6877_bank banks[ARRAY_SIZE(sensors)];
	u32 golden;
};

static int mt6877_load_calibration(struct mt6877_lvts *lvts)
{
	const __le32 *words = mt6877_devinfo(207);
	unsigned int i, j, n = 0;

	if (!words)
		return -ENODATA;
	lvts->golden = le32_to_cpu(words[116]) >> 24;
	if (!lvts->golden || lvts->golden >= 62)
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(sensors); i++) {
		struct mt6877_bank *bank = &lvts->banks[i];

		for (j = 0; j < sensors[i]; j++, n++) {
			unsigned int index = n < 3 ? 117 + n : 190 + n - 3;
			u32 r = le32_to_cpu(words[index]) & RC_MASK;

			if (!r || r == RC_MASK)
				return -EINVAL;
			bank->resistance[j] = r;
		}
		if (i < 3) {
			bank->rc = le32_to_cpu(words[205 + i]) & RC_MASK;
		} else {
			unsigned int k = i == 3 ? 117 : 190;

			bank->rc = mt6877_pack_rc(le32_to_cpu(words[k]),
						 le32_to_cpu(words[k + 1]),
						 le32_to_cpu(words[k + 2]));
		}
		if (!bank->rc || bank->rc == RC_MASK)
			return -EINVAL;
	}
	return 0;
}

static int mt6877_command(void __iomem *base, u32 command)
{
	u32 status;

	writel(command, base + CONFIG_ASIF);
	udelay(3);
	return readl_poll_timeout_atomic(base + CONFIG_ASIF, status,
					 !(status & ASIF_BUSY), 2, 200);
}

static int mt6877_calibrate(struct mt6877_bank *bank, unsigned int point)
{
	void __iomem *base = bank->base;
	u32 status, rc;
	u64 trim;
	int ret;

	/* Select with RCK, low-power single mode, 20 us window, start. */
	if (mt6877_command(base, 0xc1030d00 | point) ||
	    mt6877_command(base, 0xc10306b8) || mt6877_command(base, 0xc1030500) ||
	    mt6877_command(base, 0xc1030420) || mt6877_command(base, 0xc1030302))
		return -ETIMEDOUT;
	usleep_range(50, 100);
	ret = readl_poll_timeout(base + CONFIG_ASIF, status, !(status & SENSING), 2, 200);
	if (ret)
		return ret;
	ret = mt6877_command(base, 0xc1020000);
	if (ret)
		return ret;
	rc = mt6877_refine_rc(bank->rc, readl(base + RDATA0) & RC_MASK);
	trim = ((u64)rc * bank->resistance[point]) >> 14;
	if (!trim || trim > RC_MASK)
		return -ERANGE;
	writel(trim, base + EDATA(point));
	return mt6877_command(base, 0xc1030d10 | point);
}

static int mt6877_start_bank(struct mt6877_bank *bank, unsigned int id)
{
	/* Stop counting, set delays, counting window, chopping and manual RCK. */
	static const u16 setup[] = {
		0x0300, 0x07a6, 0x0500, 0x0420, 0x0a8c, 0x0cfc, 0x098d, 0x08f1, 0x0e00,
	};
	void __iomem *base = bank->base;
	u32 mask = BIT(9) | (BIT(sensors[id]) - 1);
	u32 enabled = readl(base + MONCTL0);
	unsigned int j;
	int ret;

	/* Do not reset active firmware monitors or disarm an SPM trip. */
	if (enabled & 0xf) {
		if ((enabled & mask) != mask || !(readl(base + CLKEN) & 1) ||
		    (readl(base + DEVICE_ID) & 0xff) != 0x81 + id)
			return -EBUSY;
		return 0;
	}
	if (readl(base + MONINT) || (readl(base + MSRCTL1) & PAUSED))
		return -EBUSY;

	bank->owned = true;
	writel(1, base + CLKEN);
	if (mt6877_command(base, 0xc103ffff) || mt6877_command(base, 0xc502fc55))
		return -ETIMEDOUT;
	if ((readl(base + DEVICE_ID) & 0xff) != 0x81 + id)
		return -ENODEV;
	for (j = 0; j < ARRAY_SIZE(setup); j++) {
		ret = mt6877_command(base, 0xc1030000 | setup[j]);
		if (ret)
			return ret;
	}
	for (j = 0; j < sensors[id]; j++) {
		ret = mt6877_calibrate(bank, j);
		if (ret)
			return ret;
	}
	writel(0x13121110, base + TSSEL);
	writel(0x300, base + CALSCALE);
	ret = mt6877_command(base, 0xc10306b8);
	if (ret)
		return ret;
	writel(BIT(20) | (id ? 12 : 1), base + MONCTL1);
	writel(BIT(16) | 1, base + MONCTL2);
	writel(0, base + MSRCTL0);
	writel(mask, base + MONCTL0);
	return 0;
}

static int mt6877_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct mt6877_lvts *lvts = thermal_zone_device_priv(tz);
	int hottest = THERMAL_TEMP_INVALID;
	unsigned int i, j;

	for (i = 0; i < ARRAY_SIZE(sensors); i++) {
		void __iomem *base = lvts->banks[i].base;

		if (readl(base + MSRCTL1) & PAUSED)
			continue;
		for (j = 0; j < sensors[i]; j++) {
			int value;

			if (mt6877_sample_temp(readl(base + MSR(j)), lvts->golden, &value))
				hottest = max(hottest, value);
		}
	}
	if (hottest == THERMAL_TEMP_INVALID)
		return -EAGAIN;
	*temp = hottest;
	return 0;
}

static const struct thermal_zone_device_ops mt6877_thermal_ops = {
	.get_temp = mt6877_get_temp,
};

static void mt6877_stop(void *data)
{
	struct mt6877_lvts *lvts = data;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(sensors); i++) {
		struct mt6877_bank *bank = &lvts->banks[i];
		void __iomem *base = bank->base;
		u32 status;

		if (!bank->owned || readl(base + MONINT))
			continue;
		writel(0, base + MONCTL0);
		if (!readl_poll_timeout(base + MSRCTL1, status, !(status & 0x481), 2, 200))
			writel(0, base + CLKEN);
	}
}

static int mt6877_start(struct device *dev)
{
	struct mt6877_lvts *lvts = dev_get_drvdata(dev);
	unsigned int i, j;
	int ret;

	for (i = 0; i < ARRAY_SIZE(sensors); i++) {
		struct mt6877_bank *bank = &lvts->banks[i];

		ret = mt6877_start_bank(bank, i);
		if (ret)
			return dev_err_probe(dev, ret, "LVTS controller %u unavailable\n", i);
		for (j = 0; j < sensors[i]; j++) {
			u32 value;

			ret = readl_poll_timeout(bank->base + MSR(j), value,
						 (value & BIT(16)) && (value & 0xffff), 50, 5000);
			if (ret)
				return dev_err_probe(dev, ret, "LVTS %u:%u no sample\n", i, j);
		}
	}
	return 0;
}

static int mt6877_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct thermal_zone_device *zone;
	struct mt6877_lvts *lvts;
	void __iomem *mcu, *ap;
	struct clk *clk;
	unsigned int i;
	int ret;

	lvts = devm_kzalloc_obj(dev, *lvts);
	if (!lvts)
		return -ENOMEM;
	ret = mt6877_load_calibration(lvts);
	if (ret)
		return dev_err_probe(dev, ret, "missing or invalid LK LVTS calibration\n");
	mcu = devm_platform_ioremap_resource_byname(pdev, "mcu");
	if (IS_ERR(mcu))
		return PTR_ERR(mcu);
	ap = devm_platform_ioremap_resource_byname(pdev, "ap");
	if (IS_ERR(ap))
		return PTR_ERR(ap);
	for (i = 0; i < ARRAY_SIZE(sensors); i++)
		lvts->banks[i].base = i < 2 ? mcu + i * 0x100 : ap + (i - 2) * 0x100;
	clk = devm_clk_get_enabled(dev, "therm-main");
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "LVTS clock unavailable\n");
	platform_set_drvdata(pdev, lvts);
	ret = devm_add_action_or_reset(dev, mt6877_stop, lvts);
	if (ret)
		return ret;
	ret = mt6877_start(dev);
	if (ret)
		return ret;
	zone = devm_thermal_of_zone_register(dev, 0, lvts, &mt6877_thermal_ops);
	return PTR_ERR_OR_ZERO(zone);
}

/* Leave monitoring active across sleep. Restore lost banks on power-up. */
static DEFINE_SIMPLE_DEV_PM_OPS(mt6877_pm, NULL, mt6877_start);

static const struct of_device_id mt6877_match[] = {
	{ .compatible = "mediatek,mt6877-lvts" },
	{}
};

static struct platform_driver mt6877_driver = {
	.probe = mt6877_probe,
	.driver = {
		.name = "mt6877-lvts",
		.of_match_table = mt6877_match,
		.pm = pm_sleep_ptr(&mt6877_pm),
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(mt6877_driver);
