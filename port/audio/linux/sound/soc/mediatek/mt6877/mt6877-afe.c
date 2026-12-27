// SPDX-License-Identifier: GPL-2.0-only
/* Pissarro AP-side MT6877 AFE. AUDSYS owns the first two gate registers. */
#include <linux/arm-smccc.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include "mt6877-afe-common.h"
#include "../common/mtk-afe-platform-driver.h"

static bool mt6877_volatile(struct device *dev, unsigned int reg)
{
	struct mtk_base_afe *afe = dev_get_drvdata(dev);
	int i;

	switch (reg) {
	case AFE_DAC_MON:
	case AFE_IRQ_MCU_STATUS:
	case AFE_IRQ_MCU_CLR:
	case AFE_SIDETONE_CON0:
		return true;
	}
	for (i = 0; i < afe->memif_size; i++) {
		const struct mtk_base_memif_data *m = afe->memif[i].data;

		if (reg == m->reg_ofs_cur || reg == m->reg_ofs_cur_msb)
			return true;
	}
	return false;
}

static bool mt6877_ap_register(struct device *dev, unsigned int reg)
{
	return reg >= 8;
}

static const struct regmap_config mt6877_regmap = {
	.reg_bits = 32, .val_bits = 32, .reg_stride = 4,
	.max_register = 0x1ffc,
	.readable_reg = mt6877_ap_register,
	.writeable_reg = mt6877_ap_register,
	.volatile_reg = mt6877_volatile,
	.cache_type = REGCACHE_MAPLE,
};

static int mt6877_audio_smc(enum mtk_audio_smc_call_op op)
{
	struct arm_smccc_res res;

	arm_smccc_smc(MTK_SIP_AUDIO_CONTROL, op, 0, 0, 0, 0, 0, 0, &res);
	return (int)res.a0 < 0 ? -EIO : 0;
}

static irqreturn_t mt6877_irq(int irq, void *data)
{
	struct mtk_base_afe *afe = data;
	struct mt6877_afe_private *priv = afe->platform_priv;
	unsigned int pending;
	int i;

	if (regmap_read(afe->regmap, AFE_IRQ_MCU_STATUS, &pending))
		return IRQ_NONE;
	pending &= priv->irq_mask;
	if (!pending)
		return IRQ_NONE;
	regmap_write(afe->regmap, AFE_IRQ_MCU_CLR, pending);
	for (i = 0; i < afe->irqs_size; i++) {
		struct snd_pcm_substream *s;

		if (!(pending & BIT(afe->irqs[i].irq_data->irq_status_shift)))
			continue;
		s = READ_ONCE(afe->memif[i].substream);
		if (s)
			snd_pcm_period_elapsed(s);
	}
	return IRQ_HANDLED;
}

int mt6877_apll2_event(struct snd_soc_dapm_widget *widget,
		       struct snd_kcontrol *control, int event)
{
	struct snd_soc_component *c = snd_soc_dapm_to_component(widget->dapm);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(c);
	struct regmap *map = afe->regmap;
	int ret;

	if (event == SND_SOC_DAPM_PRE_PMU) {
		ret = regmap_update_bits(map, AFE_APLL2_TUNER_CFG, 0xfff7, 0x375);
		if (ret)
			return ret;
		return regmap_set_bits(map, AFE_HD_ENGEN_ENABLE, AFE_24M_ON_MASK_SFT);
	}
	ret = regmap_clear_bits(map, AFE_HD_ENGEN_ENABLE, AFE_24M_ON_MASK_SFT);
	return ret ?: regmap_clear_bits(map, AFE_APLL2_TUNER_CFG, BIT(0));
}

static int mt6877_runtime_suspend(struct device *dev)
{
	struct mtk_base_afe *afe = dev_get_drvdata(dev);
	struct mt6877_afe_private *priv = afe->platform_priv;
	struct regmap *map = afe->regmap;
	unsigned int mon;
	int ret;

	disable_irq(priv->irq);
	regmap_clear_bits(map, AFE_DAC_CON0, BIT(0));
	ret = regmap_read_poll_timeout(map, AFE_DAC_MON, mon,
				       !(mon & AFE_ON_RETM_MASK_SFT), 20, 100000);
	if (ret)
		goto restore;
	/* AFE must be idle before returning DRAM ownership to SPM. */
	ret = mt6877_audio_smc(MTK_AUDIO_SMC_OP_DRAM_RELEASE);
	if (ret)
		goto restore;
	regmap_clear_bits(map, AFE_IRQ_MCU_EN, priv->irq_mask);
	regmap_write(map, AFE_IRQ_MCU_CLR, priv->irq_mask);
	regcache_cache_only(map, true);
	regcache_mark_dirty(map);
	pinctrl_select_state(priv->pins, priv->sleep);
	clk_disable_unprepare(priv->gate);
	return 0;
restore:
	regmap_set_bits(map, AFE_DAC_CON0, BIT(0));
	enable_irq(priv->irq);
	return ret;
}

static int mt6877_runtime_resume(struct device *dev)
{
	struct mtk_base_afe *afe = dev_get_drvdata(dev);
	struct mt6877_afe_private *priv = afe->platform_priv;
	struct regmap *map = afe->regmap;
	int ret;

	ret = clk_prepare_enable(priv->gate);
	if (ret)
		return ret;
	ret = pinctrl_select_state(priv->pins, priv->active);
	if (ret)
		goto gate_off;
	if (!priv->initialized) {
		ret = mt6877_audio_smc(MTK_AUDIO_SMC_OP_INIT);
		if (ret)
			goto pins_off;
		priv->initialized = true;
	}
	ret = mt6877_audio_smc(MTK_AUDIO_SMC_OP_DRAM_REQUEST);
	if (ret)
		goto pins_off;
	regcache_cache_only(map, false);
	ret = regcache_sync(map);
	if (ret)
		goto release;
	regmap_clear_bits(map, AFE_MEMIF_CON0, CPU_HD_ALIGN_MASK_SFT);
	regmap_write(map, AFE_CONN_24BIT, ~0U);
	regmap_write(map, AFE_CONN_24BIT_1, ~0U);
	regmap_write(map, AFE_IRQ_MCU_CLR, priv->irq_mask);
	regmap_set_bits(map, AFE_IRQ_MCU_EN, priv->irq_mask);
	ret = regmap_set_bits(map, AFE_DAC_CON0, BIT(0));
	if (ret)
		goto release;
	enable_irq(priv->irq);
	return 0;
release:
	regcache_cache_only(map, true);
	regcache_mark_dirty(map);
	mt6877_audio_smc(MTK_AUDIO_SMC_OP_DRAM_RELEASE);
pins_off:
	pinctrl_select_state(priv->pins, priv->sleep);
gate_off:
	clk_disable_unprepare(priv->gate);
	return ret;
}

static int mt6877_component_probe(struct snd_soc_component *c)
{
	struct snd_soc_dapm_context *dapm = snd_soc_component_to_dapm(c);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(c);
	struct mtk_base_afe_dai *d;
	int ret;

	ret = pm_runtime_resume_and_get(afe->dev);
	if (ret < 0)
		return ret;
	/* Register all widgets first: PCM capture mixers reference ADDA. */
	list_for_each_entry(d, &afe->sub_dais, list) {
		if (d->num_controls) {
			ret = snd_soc_add_component_controls(c, d->controls, d->num_controls);
			if (ret)
				goto out;
		}
		ret = snd_soc_dapm_new_controls(dapm, d->dapm_widgets, d->num_dapm_widgets);
		if (ret)
			goto out;
	}
	list_for_each_entry(d, &afe->sub_dais, list) {
		ret = snd_soc_dapm_add_routes(dapm, d->dapm_routes, d->num_dapm_routes);
		if (ret)
			break;
	}
out:
	pm_runtime_put_autosuspend(afe->dev);
	return ret;
}

static int mt6877_sync_stop(struct snd_soc_component *c, struct snd_pcm_substream *s)
{
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(c);
	struct mt6877_afe_private *priv = afe->platform_priv;

	synchronize_irq(priv->irq);
	return 0;
}

static const struct snd_soc_component_driver mt6877_component = {
	.name = "mt6877-afe-pcm-dai",
	.probe = mt6877_component_probe,
	.use_dai_pcm_id = 1,
	.be_pcm_base = 32,
	.pcm_new = mtk_afe_pcm_new,
	.pointer = mtk_afe_pcm_pointer,
	.sync_stop = mt6877_sync_stop,
};

static void mt6877_afe_disable(void *arg)
{
	struct device *dev = arg;

	pm_runtime_disable(dev);
	if (!pm_runtime_status_suspended(dev))
		mt6877_runtime_suspend(dev);
	pm_runtime_dont_use_autosuspend(dev);
}

static int mt6877_afe_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6877_afe_private *priv;
	struct mtk_base_afe *afe;
	int ret;

	if (!dev->pm_domain)
		return -ENODEV;
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(34));
	if (ret)
		return ret;
	afe = devm_kzalloc_obj(dev, struct mtk_base_afe);
	priv = devm_kzalloc_obj(dev, struct mt6877_afe_private);
	if (!afe || !priv)
		return -ENOMEM;
	afe->dev = dev;
	afe->platform_priv = priv;
	platform_set_drvdata(pdev, afe);
	priv->topckgen = syscon_regmap_lookup_by_phandle(dev->of_node, "topckgen");
	if (IS_ERR(priv->topckgen))
		return PTR_ERR(priv->topckgen);
	priv->gate = devm_clk_get(dev, "aud_afe_clk");
	if (IS_ERR(priv->gate))
		return dev_err_probe(dev, PTR_ERR(priv->gate), "AFE gate unavailable\n");
	priv->pins = devm_pinctrl_get(dev);
	if (IS_ERR(priv->pins))
		return PTR_ERR(priv->pins);
	priv->active = pinctrl_lookup_state(priv->pins, "mtkaif");
	if (IS_ERR(priv->active))
		return PTR_ERR(priv->active);
	priv->sleep = pinctrl_lookup_state(priv->pins, "mtkaif-off");
	if (IS_ERR(priv->sleep))
		return PTR_ERR(priv->sleep);
	ret = mt6877_pcm_register(afe);
	if (ret)
		return ret;
	afe->base_addr = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(afe->base_addr))
		return PTR_ERR(afe->base_addr);
	afe->regmap = devm_regmap_init_mmio(dev, afe->base_addr, &mt6877_regmap);
	if (IS_ERR(afe->regmap))
		return PTR_ERR(afe->regmap);
	regcache_cache_only(afe->regmap, true);
	priv->irq = platform_get_irq(pdev, 0);
	if (priv->irq < 0)
		return priv->irq;
	ret = devm_request_irq(dev, priv->irq, mt6877_irq, IRQF_NO_AUTOEN,
			       dev_name(dev), afe);
	if (ret)
		return ret;
	pm_runtime_set_autosuspend_delay(dev, 200);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_enable(dev);
	ret = devm_add_action_or_reset(dev, mt6877_afe_disable, dev);
	if (ret)
		return ret;
	return devm_snd_soc_register_component(dev, &mt6877_component,
					       afe->dai_drivers, afe->num_dai_drivers);
}

static const struct dev_pm_ops mt6877_pm = {
	RUNTIME_PM_OPS(mt6877_runtime_suspend, mt6877_runtime_resume, NULL)
	SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend, pm_runtime_force_resume)
};

static const struct of_device_id mt6877_afe_ids[] = {
	{ .compatible = "mediatek,mt6877-afe" },
	{ }
};

static struct platform_driver mt6877_driver = {
	.probe = mt6877_afe_probe,
	.driver = {
		.name = "mt6877-afe",
		.of_match_table = mt6877_afe_ids,
		.pm = &mt6877_pm,
	},
};
module_platform_driver(mt6877_driver);
MODULE_LICENSE("GPL");
