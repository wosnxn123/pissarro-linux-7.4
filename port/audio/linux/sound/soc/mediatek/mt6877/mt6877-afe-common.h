/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MT6877_AFE_COMMON_H
#define MT6877_AFE_COMMON_H

#include <linux/clk.h>
#include <linux/pinctrl/consumer.h>
#include <linux/regmap.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include "../common/mtk-base-afe.h"
#include "mt6877-reg.h"

/* PCM minor index, link name, CPU DAI, memory engine, IRQ, IRQ rate bank.
 * Preserve the 4.14 DAI-link numbering, including holes for routes that need
 * other processors. Do not renumber the MMAP and voice inputs after a gap.
 */
#define MT6877_PLAYBACK(X) \
	X(0, Playback_1, DL1, DL1, 0, 1) \
	X(1, Playback_12, DL12, DL12, 9, 2) \
	X(2, Playback_2, DL2, DL2, 1, 1) \
	X(3, Playback_3, DL3, DL3, 2, 1) \
	X(4, Playback_4, DL4, DL4, 3, 1) \
	X(5, Playback_5, DL5, DL5, 4, 1) \
	X(6, Playback_6, DL6, DL6, 5, 1) \
	X(7, Playback_7, DL7, DL7, 6, 1) \
	X(8, Playback_8, DL8, DL8, 7, 1)
#define MT6877_CAPTURE(X) \
	X(10, Capture_1, UL1, VUL12, 13, 2) \
	X(13, Capture_4, UL4, AWB2, 16, 3) \
	X(14, Capture_5, UL5, VUL3, 17, 3) \
	X(15, Capture_6, UL6, VUL4, 18, 3) \
	X(16, Capture_7, UL7, VUL5, 19, 3) \
	X(17, Capture_8, UL8, VUL6, 20, 3)
#define MT6877_MONO(X) \
	X(19, Capture_Mono_2, UL_MONO_2, DAI, 10, 2) \
	X(20, Capture_Mono_3, UL_MONO_3, DAI2, 12, 2)
#define MT6877_MEMIFS(X) MT6877_PLAYBACK(X) MT6877_CAPTURE(X) MT6877_MONO(X)
#define MEMIF_ID(_idx, _link, _cpu, _hw, _irq, _bank) MT6877_MEMIF_##_hw,
enum {
	MT6877_MEMIFS(MEMIF_ID)
	MT6877_MEMIF_NUM,
	MT6877_DAI_ADDA = MT6877_MEMIF_NUM,
	MT6877_DAI_ADDA_CH34,
	MT6877_DAI_AP_DMIC,
	MT6877_DAI_AP_DMIC_CH34,
	MT6877_DAI_NUM,
};
#undef MEMIF_ID

enum {
	MTKAIF_PROTOCOL_1,
	MTKAIF_PROTOCOL_2,
	MTKAIF_PROTOCOL_2_CLK_P2,
};

#define MTK_AFE_ADDA_DL_GAIN_NORMAL 0xf74f

struct mt6877_afe_private {
	struct regmap *topckgen;
	struct clk *gate;
	struct pinctrl *pins;
	struct pinctrl_state *active, *sleep;
	int irq;
	u32 irq_mask;
	bool initialized;
	int mtkaif_protocol;
	int mtkaif_phase_cycle[3];
	int stf_positive_gain_db;
	int mtkaif_dmic, mtkaif_dmic_ch34, mtkaif_adda6_only;
	void *dai_priv[MT6877_DAI_NUM];
};

int mt6877_dai_adda_register(struct mtk_base_afe *afe);
int mt6877_apll2_event(struct snd_soc_dapm_widget *widget,
		       struct snd_kcontrol *control, int event);
int mt6877_pcm_register(struct mtk_base_afe *afe);

#endif
