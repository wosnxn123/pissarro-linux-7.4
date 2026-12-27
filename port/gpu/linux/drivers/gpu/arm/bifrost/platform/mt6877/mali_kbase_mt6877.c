// SPDX-License-Identifier: GPL-2.0-only
/* MFG register sequence: Rely gpufreq_v1/mt6877/mtk_gpufreq_plat.c.
 * Retain the boot OPP. VPROC2 and VSRAM_MD are shared with the platform;
 * the PMIC constraints hold both rails and Linux must not retune either.
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/mfd/syscon.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <mali_kbase.h>
#include <mali_kbase_config.h>
#include "mali_kbase_config_platform.h"

#define MFG_DCM_CON	0x010
#define MFG_ASYNC_CON	0x020
#define MFG_GLOBAL_CON	0x0b0
#define MFG_QCHANNEL	0x0b4
#define MFG_TIMESTAMP	0x130
#define MFG_DEBUG_SEL	0x170
#define MFG_DEBUG_TOP	0x178

static int mt6877_platform_init(struct kbase_device *kbdev)
{
	static const char * const names[] = { "core0", "core1", "core2", "core3" };
	static const struct dev_pm_domain_attach_data attach = {
		.pd_names = names,
		.num_pd_names = ARRAY_SIZE(names),
		.pd_flags = PD_FLAG_DEV_LINK_ON,
	};
	struct device *dev = kbdev->dev;
	struct dev_pm_domain_list *domains;
	struct regmap *cfg;
	int ret;

	/* Kbase's optional clock/regulator lookups are mandatory on this SoC. */
	if (kbdev->nr_clocks != 1 || kbdev->nr_regulators != 2)
		return dev_err_probe(dev, -ENODEV, "missing MFG clock or rails\n");
	cfg = syscon_regmap_lookup_by_phandle(dev->of_node, "mediatek,mfgcfg");
	if (IS_ERR(cfg))
		return dev_err_probe(dev, PTR_ERR(cfg), "MFG register bank\n");
	kbdev->platform_context = cfg;

	/* Each shader has a link; genpd orders their common MFG0/MFG1 parents.
	 * Do not touch the gated register bank before every link is active.
	 */
	ret = devm_pm_domain_attach_list(dev, &attach, &domains);
	if (ret != ARRAY_SIZE(names))
		return dev_err_probe(dev, ret < 0 ? ret : -ENODEV, "MFG domains\n");
	/* MT6877 LK handoff guard, as observed on the ruby 7.3 port (0036). */
	msleep(20);
	return 0;
}

static int mt6877_mfg_on(struct kbase_device *kbdev)
{
	struct regmap *cfg = kbdev->platform_context;
	int ret;

	/* power_control_init has already prepared the BG3D clock. */
	ret = clk_enable(kbdev->clocks[0]);
	if (ret)
		return ret;
	ret = regmap_set_bits(cfg, MFG_ASYNC_CON, GENMASK(25, 22));
	if (!ret)
		ret = regmap_clear_bits(cfg, MFG_GLOBAL_CON,
					BIT(8) | BIT(10) | BIT(20) | BIT(21));
	if (!ret)
		ret = regmap_update_bits(cfg, MFG_DCM_CON, BIT(15) | GENMASK(6, 0),
					 BIT(15) | GENMASK(5, 0));
	if (!ret)
		ret = regmap_set_bits(cfg, MFG_TIMESTAMP, BIT(0) | BIT(1));
	if (ret) {
		clk_disable(kbdev->clocks[0]);
		return ret;
	}
	kbdev->power_control_enabled = true;
	return 0;
}

int mt6877_mfg_idle(struct kbase_device *kbdev)
{
	struct regmap *cfg = kbdev->platform_context;
	unsigned int status;
	int ret;

	ret = regmap_update_bits(cfg, MFG_QCHANNEL, GENMASK(1, 0), 1);
	if (!ret)
		ret = regmap_update_bits(cfg, MFG_DEBUG_SEL, GENMASK(7, 0), 3);
	if (!ret)
		ret = regmap_read_poll_timeout(cfg, MFG_DEBUG_TOP, status,
					       status & BIT(2), 10, 10000);
	/* Do not gate the clock or let runtime PM cut power under live DMA. */
	return ret == -ETIMEDOUT ? -EBUSY : ret;
}

static void mt6877_mfg_off(struct kbase_device *kbdev)
{
	clk_disable(kbdev->clocks[0]);
	kbdev->power_control_enabled = false;
}

static int mt6877_pm_init(struct kbase_device *kbdev)
{
	struct device *dev = kbdev->dev;
	int ret = mt6877_mfg_on(kbdev);

	if (ret)
		return ret;
	ret = pm_runtime_set_active(dev);
	if (ret) {
		mt6877_mfg_off(kbdev);
		return ret;
	}
	kbdev->is_runtime_resumed = true;
	pm_runtime_set_autosuspend_delay(dev, 100);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_enable(dev);
	return 0;
}

static void mt6877_pm_term(struct kbase_device *kbdev)
{
	pm_runtime_disable(kbdev->dev);
	pm_runtime_dont_use_autosuspend(kbdev->dev);
	if (kbdev->power_control_enabled)
		mt6877_mfg_off(kbdev);
	pm_runtime_set_suspended(kbdev->dev);
}

static int mt6877_power_on(struct kbase_device *kbdev)
{
	int ret = pm_runtime_get_sync(kbdev->dev);

	/* JM callback ABI: 0 means retained, 1 means reinitialize the GPU. */
	if (ret < 0) {
		pm_runtime_put_noidle(kbdev->dev);
		return ret;
	}
	return ret == 0;
}

static void mt6877_power_off(struct kbase_device *kbdev)
{
	pm_runtime_mark_last_busy(kbdev->dev);
	pm_runtime_put_autosuspend(kbdev->dev);
}

struct kbase_platform_funcs_conf mt6877_platform = {
	.platform_init_func = mt6877_platform_init,
};

struct kbase_pm_callback_conf mt6877_pm = {
	.power_on_callback = mt6877_power_on,
	.power_off_callback = mt6877_power_off,
	.power_runtime_init_callback = mt6877_pm_init,
	.power_runtime_term_callback = mt6877_pm_term,
	.power_runtime_on_callback = mt6877_mfg_on,
	.power_runtime_off_callback = mt6877_mfg_off,
};
