// SPDX-License-Identifier: GPL-2.0-only
/* MediaTek MT6877 PCM engines and interconnects, based on Xiaomi's MT6877 AFE. */
#include <linux/interrupt.h>
#include <linux/platform_device.h>
#include "mt6877-afe-common.h"
#include "mt6877-interconnection.h"
#include "../common/mtk-afe-fe-dai.h"
#include "../common/mtk-afe-platform-driver.h"

#define MTK_FORMATS (SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE | SNDRV_PCM_FMTBIT_S32_LE)
#define MTK_RATES (SNDRV_PCM_RATE_8000_48000 | SNDRV_PCM_RATE_96000 | SNDRV_PCM_RATE_192000)
#define VOICE_RATES (SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_16000 | SNDRV_PCM_RATE_32000 | SNDRV_PCM_RATE_48000)

static const struct snd_pcm_hardware mt6877_hardware = {
	.info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_MMAP_VALID,
	.formats = MTK_FORMATS,
	.period_bytes_min = 96,
	.period_bytes_max = 4 * 48 * 1024,
	.periods_min = 2,
	.periods_max = 256,
	.buffer_bytes_max = 4 * 48 * 1024,
};

/* The AP counter number is not the PCM ID. Keep its mapping immutable so
 * shutdown of a different stream cannot reassign an interrupt in flight. */
#define IRQ_ENTRY(_pcm, _link, _cpu, hw, n, bank) \
	[MT6877_MEMIF_##hw] = { \
		.id = n, .irq_cnt_reg = AFE_IRQ_MCU_CNT##n, \
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK, .irq_cnt_shift = AFE_IRQ_CNT_SHIFT, \
		.irq_fs_reg = AFE_IRQ_MCU_CON##bank, .irq_fs_shift = IRQ##n##_MCU_MODE_SFT, \
		.irq_fs_maskbit = IRQ##n##_MCU_MODE_MASK, \
		.irq_en_reg = AFE_IRQ_MCU_CON0, .irq_en_shift = IRQ##n##_MCU_ON_SFT, \
		.irq_clr_reg = AFE_IRQ_MCU_CLR, .irq_clr_shift = IRQ##n##_MCU_CLR_SFT, \
		.irq_status_shift = n, \
	},
static const struct mtk_base_irq_data mt6877_irqs[] = { MT6877_MEMIFS(IRQ_ENTRY) };

#define MEMIF(hw) \
	.name = #hw, .id = MT6877_MEMIF_##hw, \
	.reg_ofs_base = AFE_##hw##_BASE, .reg_ofs_base_msb = AFE_##hw##_BASE_MSB, \
	.reg_ofs_end = AFE_##hw##_END, .reg_ofs_end_msb = AFE_##hw##_END_MSB, \
	.reg_ofs_cur = AFE_##hw##_CUR, .reg_ofs_cur_msb = AFE_##hw##_CUR_MSB, \
	.fs_reg = AFE_##hw##_CON0, .fs_maskbit = hw##_MODE_MASK, .fs_shift = hw##_MODE_SFT, \
	.enable_reg = AFE_DAC_CON0, .enable_shift = hw##_ON_SFT, \
	.hd_reg = AFE_##hw##_CON0, .hd_shift = hw##_HD_MODE_SFT, \
	.hd_align_reg = -1, .agent_disable_reg = -1, .mono_reg = AFE_##hw##_CON0
#define DL_DATA(_pcm, _link, _cpu, hw, _irq, _bank) \
	[MT6877_MEMIF_##hw] = { \
		MEMIF(hw), .mono_shift = hw##_MONO_SFT, \
		.pbuf_reg = AFE_##hw##_CON0, .pbuf_mask = hw##_PBUF_SIZE_MASK, \
		.pbuf_shift = hw##_PBUF_SIZE_SFT, .minlen_reg = AFE_##hw##_CON0, \
		.minlen_mask = hw##_MINLEN_MASK, .minlen_shift = hw##_MINLEN_SFT, \
	},
#define UL_DATA(_pcm, _link, _cpu, hw, _irq, _bank) \
	[MT6877_MEMIF_##hw] = { \
		MEMIF(hw), .mono_shift = hw##_MONO_SFT, \
		.quad_ch_reg = MT6877_MEMIF_##hw == MT6877_MEMIF_VUL12 ? AFE_VUL12_CON0 : 0, \
		.quad_ch_mask = VUL12_4CH_EN_MASK, .quad_ch_shift = VUL12_4CH_EN_SFT, \
	},
#define MONO_DATA(_pcm, _link, _cpu, hw, _irq, _bank) \
	[MT6877_MEMIF_##hw] = { \
		MEMIF(hw), .mono_shift = hw##_DUPLICATE_WR_SFT, .mono_invert = 1, \
	},
static const struct mtk_base_memif_data mt6877_memifs[] = {
	MT6877_PLAYBACK(DL_DATA)
	MT6877_CAPTURE(UL_DATA)
	MT6877_MONO(MONO_DATA)
};

static int mt6877_irq_fs(struct snd_pcm_substream *s, unsigned int rate)
{
	switch (rate) {
	case 8000: return 0;
	case 11025: return 1;
	case 12000: return 2;
	case 16000: return 4;
	case 22050: return 5;
	case 24000: return 6;
	case 32000: return 8;
	case 44100: return 9;
	case 48000: return 10;
	case 96000: return 12;
	case 192000: return 14;
	default: return -EINVAL;
	}
}

static int mt6877_memif_fs(struct snd_pcm_substream *s, unsigned int rate)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(s);

	if (snd_soc_rtd_to_cpu(rtd, 0)->id != MT6877_MEMIF_DAI)
		return mt6877_irq_fs(s, rate);
	switch (rate) {
	case 8000: return 0;
	case 16000: return 1;
	case 32000: return 2;
	case 48000: return 3;
	default: return -EINVAL;
	}
}

static int mt6877_pbuf(struct snd_pcm_substream *s)
{
	/* 32 bytes for low latency, 256 for periods over 10 ms. */
	return s->runtime->period_size * 1000 / s->runtime->rate > 10 ? 3 : 0;
}

static int mt6877_startup(struct snd_pcm_substream *s, struct snd_soc_dai *dai)
{
	static const unsigned int counts[] = { 1, 2, 4 };
	static const struct snd_pcm_hw_constraint_list ul1 = {
		.count = ARRAY_SIZE(counts), .list = counts,
	};
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	int ret;

	if (dai->id == MT6877_MEMIF_VUL12) {
		ret = snd_pcm_hw_constraint_list(s->runtime, 0, SNDRV_PCM_HW_PARAM_CHANNELS, &ul1);
		if (ret)
			return ret;
	}
	ret = mtk_afe_fe_startup(s, dai);
	if (ret)
		WRITE_ONCE(afe->memif[dai->id].substream, NULL);
	return ret;
}

static void mt6877_shutdown(struct snd_pcm_substream *s, struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt6877_afe_private *priv = afe->platform_priv;

	mtk_afe_fe_shutdown(s, dai);
	WRITE_ONCE(afe->memif[dai->id].substream, NULL);
	synchronize_irq(priv->irq);
}

static const struct snd_soc_dai_ops mt6877_fe_ops = {
	.startup = mt6877_startup,
	.shutdown = mt6877_shutdown,
	.hw_params = mtk_afe_fe_hw_params,
	.hw_free = mtk_afe_fe_hw_free,
	.prepare = mtk_afe_fe_prepare,
	.trigger = mtk_afe_fe_trigger,
};

#define FE_STREAM(cpu, hw, dir, channels, mask) \
	{ .name = #cpu, .id = MT6877_MEMIF_##hw, .ops = &mt6877_fe_ops, \
	  .dir = { .stream_name = #cpu, .channels_min = 1, .channels_max = channels, \
		   .rates = mask, .formats = MTK_FORMATS } },
#define DL_DAI(_pcm, _link, cpu, hw, _irq, _bank) FE_STREAM(cpu, hw, playback, 2, MTK_RATES)
#define UL_DAI(_pcm, _link, cpu, hw, _irq, _bank) \
	FE_STREAM(cpu, hw, capture, MT6877_MEMIF_##hw == MT6877_MEMIF_VUL12 ? 4 : 2, MTK_RATES)
#define MONO_DAI(_pcm, _link, cpu, hw, _irq, _bank) FE_STREAM(cpu, hw, capture, 1, VOICE_RATES)
static struct snd_soc_dai_driver mt6877_dais[] = {
	MT6877_PLAYBACK(DL_DAI)
	MT6877_CAPTURE(UL_DAI)
	MT6877_MONO(MONO_DAI)
};

#define ADC_IN(n, reg) SOC_DAPM_SINGLE_AUTODISABLE("ADDA_UL_CH" #n, AFE_CONN##reg, I_ADDA_UL_CH##n, 1, 0)
#define ADC_MIX(name, ...) static const struct snd_kcontrol_new name##_mix[] = { __VA_ARGS__ }
ADC_MIX(UL1_CH1, ADC_IN(1, 21), ADC_IN(2, 21), ADC_IN(3, 21));
ADC_MIX(UL1_CH2, ADC_IN(1, 22), ADC_IN(2, 22), ADC_IN(3, 22), ADC_IN(4, 22));
ADC_MIX(UL1_CH3, ADC_IN(1, 9), ADC_IN(2, 9), ADC_IN(3, 9));
ADC_MIX(UL1_CH4, ADC_IN(1, 10), ADC_IN(2, 10), ADC_IN(3, 10), ADC_IN(4, 10));
#define ADC_SOURCES(X) \
	X(UL4, 1, 38) X(UL4, 2, 39) X(UL5, 1, 44) X(UL5, 2, 45) \
	X(UL6, 1, 46) X(UL6, 2, 47) X(UL7, 1, 48) X(UL7, 2, 49) \
	X(UL8, 1, 50) X(UL8, 2, 51) X(UL_MONO_2, 1, 11) X(UL_MONO_3, 1, 35)
#define PAIR_MIX(cpu, n, reg) ADC_MIX(cpu##_CH##n, ADC_IN(n, reg));
ADC_SOURCES(PAIR_MIX)
#define ADC_WIDGET(cpu, n, reg) SND_SOC_DAPM_MIXER(#cpu "_CH" #n, SND_SOC_NOPM, 0, 0, \
				cpu##_CH##n##_mix, ARRAY_SIZE(cpu##_CH##n##_mix)),
static const struct snd_soc_dapm_widget mt6877_inputs[] = {
	ADC_WIDGET(UL1, 1, 21) ADC_WIDGET(UL1, 2, 22)
	ADC_WIDGET(UL1, 3, 9) ADC_WIDGET(UL1, 4, 10)
	ADC_SOURCES(ADC_WIDGET)
};
#define ADC_ROUTE(cpu, n, reg) \
	{ #cpu, NULL, #cpu "_CH" #n }, \
	{ #cpu "_CH" #n, "ADDA_UL_CH" #n, "ADDA_UL_Mux" },
#define PRIMARY_ROUTE(n) \
	{ "UL1", NULL, "UL1_CH" #n }, \
	{ "UL1_CH" #n, "ADDA_UL_CH1", "ADDA_UL_Mux" }, \
	{ "UL1_CH" #n, "ADDA_UL_CH2", "ADDA_UL_Mux" }, \
	{ "UL1_CH" #n, "ADDA_UL_CH3", "ADDA_CH34_UL_Mux" },
static const struct snd_soc_dapm_route mt6877_routes[] = {
	PRIMARY_ROUTE(1) PRIMARY_ROUTE(2) PRIMARY_ROUTE(3) PRIMARY_ROUTE(4)
	{ "UL1_CH2", "ADDA_UL_CH4", "ADDA_CH34_UL_Mux" },
	{ "UL1_CH4", "ADDA_UL_CH4", "ADDA_CH34_UL_Mux" },
	ADC_SOURCES(ADC_ROUTE)
};

int mt6877_pcm_register(struct mtk_base_afe *afe)
{
	struct mt6877_afe_private *priv = afe->platform_priv;
	struct mtk_base_afe_dai *fe;
	int i, ret;

	afe->mtk_afe_hardware = &mt6877_hardware;
	afe->memif_32bit_supported = 1;
	afe->memif_fs = mt6877_memif_fs;
	afe->irq_fs = mt6877_irq_fs;
	afe->get_memif_pbuf_size = mt6877_pbuf;
	afe->memif_size = ARRAY_SIZE(mt6877_memifs);
	afe->irqs_size = ARRAY_SIZE(mt6877_irqs);
	afe->memif = devm_kcalloc(afe->dev, afe->memif_size, sizeof(*afe->memif), GFP_KERNEL);
	afe->irqs = devm_kcalloc(afe->dev, afe->irqs_size, sizeof(*afe->irqs), GFP_KERNEL);
	fe = devm_kzalloc_obj(afe->dev, struct mtk_base_afe_dai);
	if (!afe->memif || !afe->irqs || !fe)
		return -ENOMEM;

	for (i = 0; i < afe->memif_size; i++) {
		afe->memif[i].data = &mt6877_memifs[i];
		afe->memif[i].irq_usage = i;
		afe->memif[i].const_irq = 1;
		afe->irqs[i].irq_data = &mt6877_irqs[i];
		priv->irq_mask |= BIT(mt6877_irqs[i].irq_status_shift);
	}

	INIT_LIST_HEAD(&afe->sub_dais);
	ret = mt6877_dai_adda_register(afe);
	if (ret)
		return ret;
	fe->dai_drivers = mt6877_dais;
	fe->num_dai_drivers = ARRAY_SIZE(mt6877_dais);
	fe->dapm_widgets = mt6877_inputs;
	fe->num_dapm_widgets = ARRAY_SIZE(mt6877_inputs);
	fe->dapm_routes = mt6877_routes;
	fe->num_dapm_routes = ARRAY_SIZE(mt6877_routes);
	list_add(&fe->list, &afe->sub_dais);
	return mtk_afe_combine_sub_dai(afe);
}
