// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT6877 audio clock gates
 * Copyright (c) 2021 MediaTek Inc.
 */

#include <linux/clk-provider.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/spinlock.h>

#include <dt-bindings/clock/mediatek,mt6877-clk.h>

#include "clk-gate.h"
#include "clk-mtk.h"

/*
 * CCF takes a runtime PM reference for prepare and the unused-clock pass.
 * During system sleep, however, pm_runtime_active() also returns true when
 * runtime PM is disabled. Drain atomic gate accesses before genpd's noirq
 * power-off and reject new ones until the PM core re-enables runtime PM.
 */
static DEFINE_SPINLOCK(audsys_lock);

static int mt6877_audsys_is_enabled(struct clk_hw *hw)
{
	guard(spinlock_irqsave)(&audsys_lock);
	if (!pm_runtime_enabled(clk_hw_get_dev(hw)))
		return 0;

	return mtk_clk_gate_ops_no_setclr.is_enabled(hw);
}

static int mt6877_audsys_enable(struct clk_hw *hw)
{
	guard(spinlock_irqsave)(&audsys_lock);
	if (!pm_runtime_enabled(clk_hw_get_dev(hw)))
		return -EHOSTDOWN;

	return mtk_clk_gate_ops_no_setclr.enable(hw);
}

static void mt6877_audsys_disable(struct clk_hw *hw)
{
	/* A prepared gate pins runtime PM and prevents noirq power-off. */
	guard(spinlock_irqsave)(&audsys_lock);
	mtk_clk_gate_ops_no_setclr.disable(hw);
}

static const struct clk_ops mt6877_audsys_ops = {
	.is_enabled = mt6877_audsys_is_enabled,
	.enable = mt6877_audsys_enable,
	.disable = mt6877_audsys_disable,
};

static const struct mtk_gate_regs audsys_regs[] = {
	{ .sta_ofs = 0x0, .set_ofs = 0x0, .clr_ofs = 0x0 },
	{ .sta_ofs = 0x4, .set_ofs = 0x4, .clr_ofs = 0x4 },
};

#define GATE_AUD(_bank, _id, _name, _parent, _bit) \
	GATE_MTK(_id, _name, _parent, &audsys_regs[_bank], _bit, &mt6877_audsys_ops)

static const struct mtk_gate audsys_clks[] = {
	GATE_AUD(0, CLK_AUDSYS_AFE, "aud_afe", "audio_ck", 2),
	GATE_AUD(0, CLK_AUDSYS_22M, "aud_22m", "aud_engen1_ck", 8),
	GATE_AUD(0, CLK_AUDSYS_24M, "aud_24m", "aud_engen2_ck", 9),
	GATE_AUD(0, CLK_AUDSYS_APLL2_TUNER, "aud_apll2_tuner", "aud_engen2_ck", 18),
	GATE_AUD(0, CLK_AUDSYS_APLL_TUNER, "aud_apll_tuner", "aud_engen1_ck", 19),
	GATE_AUD(0, CLK_AUDSYS_TDM, "aud_tdm_ck", "aud_1_ck", 20),
	GATE_AUD(0, CLK_AUDSYS_ADC, "aud_adc", "audio_ck", 24),
	GATE_AUD(0, CLK_AUDSYS_DAC, "aud_dac", "audio_ck", 25),
	GATE_AUD(0, CLK_AUDSYS_DAC_PREDIS, "aud_dac_predis", "audio_ck", 26),
	GATE_AUD(0, CLK_AUDSYS_TML, "aud_tml", "audio_ck", 27),
	GATE_AUD(0, CLK_AUDSYS_NLE, "aud_nle", "audio_ck", 28),
	GATE_AUD(1, CLK_AUDSYS_CONNSYS_I2S_ASRC, "aud_connsys_i2s_asrc", "audio_ck", 12),
	GATE_AUD(1, CLK_AUDSYS_GENERAL1_ASRC, "aud_general1_asrc", "audio_ck", 13),
	GATE_AUD(1, CLK_AUDSYS_GENERAL2_ASRC, "aud_general2_asrc", "audio_ck", 14),
	GATE_AUD(1, CLK_AUDSYS_DAC_HIRES, "aud_dac_hires", "audio_h_ck", 15),
	GATE_AUD(1, CLK_AUDSYS_ADC_HIRES, "aud_adc_hires", "audio_h_ck", 16),
	GATE_AUD(1, CLK_AUDSYS_ADC_HIRES_TML, "aud_adc_hires_tml", "audio_h_ck", 17),
	GATE_AUD(1, CLK_AUDSYS_ADDA6_ADC, "aud_adda6_adc", "audio_ck", 20),
	GATE_AUD(1, CLK_AUDSYS_ADDA6_ADC_HIRES, "aud_adda6_adc_hires", "audio_h_ck", 21),
	GATE_AUD(1, CLK_AUDSYS_3RD_DAC, "aud_3rd_dac", "audio_ck", 28),
	GATE_AUD(1, CLK_AUDSYS_3RD_DAC_PREDIS, "aud_3rd_dac_predis", "audio_ck", 29),
	GATE_AUD(1, CLK_AUDSYS_3RD_DAC_TML, "aud_3rd_dac_tml", "audio_ck", 30),
	GATE_AUD(1, CLK_AUDSYS_3RD_DAC_HIRES, "aud_3rd_dac_hires", "audio_h_ck", 31),
};
static_assert(ARRAY_SIZE(audsys_clks) == CLK_AUDSYS_NR_CLK);

static const struct mtk_clk_desc audsys_desc = {
	.clks = audsys_clks,
	.num_clks = ARRAY_SIZE(audsys_clks),
	.need_runtime_pm = true,
};

static int mt6877_audsys_suspend_noirq(struct device *dev)
{
	struct clk_hw_onecell_data *data = dev_get_drvdata(dev);
	unsigned int i;

	/* The bank loses state. Consumers must quiesce before power-off. */
	guard(spinlock_irqsave)(&audsys_lock);
	for (i = 0; i < data->num; i++)
		if (clk_hw_is_prepared(data->hws[i]))
			return -EBUSY;

	return 0;
}

static DEFINE_NOIRQ_DEV_PM_OPS(mt6877_audsys_pm, mt6877_audsys_suspend_noirq, NULL);

static int mt6877_audsys_probe(struct platform_device *pdev)
{
	if (!pdev->dev.pm_domain)
		return dev_err_probe(&pdev->dev, -ENODEV, "missing audio power domain\n");

	/* Gate-only registration uses the shared syscon map, not an exclusive
	 * region request for the AFE's first two registers.
	 */
	return mtk_clk_simple_probe(pdev);
}

static const struct of_device_id mt6877_audsys_match[] = {
	{ .compatible = "mediatek,mt6877-audiosys", .data = &audsys_desc },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6877_audsys_match);

static struct platform_driver mt6877_audsys_driver = {
	.probe = mt6877_audsys_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6877-audsys",
		.of_match_table = mt6877_audsys_match,
		.pm = pm_sleep_ptr(&mt6877_audsys_pm),
	},
};
module_platform_driver(mt6877_audsys_driver);

MODULE_DESCRIPTION("MediaTek MT6877 audio clock gates");
MODULE_LICENSE("GPL");
