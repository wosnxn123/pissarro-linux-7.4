// SPDX-License-Identifier: GPL-2.0-only
/* Xiaomi Pissarro: AP memory interfaces to MT6359P over 3-lane MTKAIF. */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <sound/jack.h>
#include "mt6877-afe-common.h"
#include "mtkaif.h"
#include "../../codecs/mt6359.h"
#include "../../codecs/mt6359-accdet.h"

#define CKSYS_AUD_TOP_CFG 0x32c
#define CKSYS_AUD_TOP_MON 0x330

static int calibrate(struct snd_soc_pcm_runtime *rtd)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(snd_soc_rtd_to_cpu(rtd, 0));
	struct snd_soc_component *codec = snd_soc_rtd_to_codec(rtd, 0)->component;
	struct mt6877_afe_private *priv = afe->platform_priv;
	struct regmap *top = priv->topckgen;
	struct mtkaif_phase_scan scan = {};
	unsigned int phase, mon, old;
	int ret, stop;

	ret = pm_runtime_resume_and_get(afe->dev);
	if (ret < 0)
		return ret;
	ret = regmap_read(top, CKSYS_AUD_TOP_CFG, &old);
	if (ret)
		goto put;
	if (old & BIT(0)) {
		ret = -EBUSY;
		goto put;
	}
	mt6359_set_mtkaif_protocol(codec, MT6359_MTKAIF_PROTOCOL_2_CLK_P2);
	priv->mtkaif_protocol = MTKAIF_PROTOCOL_2_CLK_P2;
	mt6359_mtkaif_calibration_enable(codec);
	ret = regmap_update_bits(afe->regmap, AFE_AUD_PAD_TOP, 0xff, 0x38);
	if (!ret)
		ret = regmap_set_bits(afe->regmap, AFE_AUD_PAD_TOP, BIT(0));
	if (!ret)
		ret = regmap_update_bits(top, CKSYS_AUD_TOP_CFG, 0xffff, 4);
	if (ret)
		goto disable;

	for (phase = 0; phase <= MTKAIF_MAX_PHASE; phase++) {
		mt6359_set_mtkaif_calibration_phase(codec, phase, phase, phase);
		ret = regmap_set_bits(top, CKSYS_AUD_TOP_CFG, BIT(0));
		if (ret)
			break;
		ret = regmap_read_poll_timeout(top, CKSYS_AUD_TOP_MON, mon,
					       (mon & MTKAIF_DONE) == MTKAIF_DONE, 5, 10000);
		stop = regmap_clear_bits(top, CKSYS_AUD_TOP_CFG, BIT(0));
		ret = ret ?: stop;
		if (ret)
			break;
		ret = mtkaif_sample(&scan, phase, mon);
		if (ret)
			break;
	}
	if (ret == 1) {
		mt6359_set_mtkaif_calibration_phase(codec, scan.phase[0], scan.phase[1], scan.phase[2]);
		memcpy(priv->mtkaif_phase_cycle, scan.cycle, sizeof(scan.cycle));
		ret = 0;
	}

disable:
	if (ret)
		mt6359_set_mtkaif_calibration_phase(codec, 0, 0, 0);
	stop = regmap_update_bits(top, CKSYS_AUD_TOP_CFG, 0xffff, old);
	ret = ret ?: stop;
	stop = regmap_clear_bits(afe->regmap, AFE_AUD_PAD_TOP, BIT(0));
	ret = ret ?: stop;
	mt6359_mtkaif_calibration_disable(codec);
put:
	pm_runtime_put_autosuspend(afe->dev);
	return ret;
}

struct pissarro_link {
	int id;
	const char *name, *cpu, *codec;
	bool capture;
};
#define DL_LINK(idx, link, cpu, hw, irq, bank) { idx, #link, #cpu, NULL, false },
#define UL_LINK(idx, link, cpu, hw, irq, bank) { idx, #link, #cpu, NULL, true },
static const struct pissarro_link endpoints[] = {
	MT6877_PLAYBACK(DL_LINK)
	MT6877_CAPTURE(UL_LINK)
	MT6877_MONO(UL_LINK)
	{ MT6877_DAI_ADDA, "Primary Codec", "ADDA", "mt6359-snd-codec-aif1" },
	{ MT6877_DAI_ADDA_CH34, "Primary Codec CH34", "ADDA_CH34", "mt6359-snd-codec-aif2" },
};

struct pissarro_card {
	struct snd_soc_card card;
	struct snd_soc_dai_link link[ARRAY_SIZE(endpoints)];
	struct snd_soc_dai_link_component cpu[ARRAY_SIZE(endpoints)];
	struct snd_soc_dai_link_component codec[ARRAY_SIZE(endpoints)];
	struct snd_soc_dai_link_component platform;
	struct snd_soc_aux_dev accdet;
	struct snd_soc_jack headset;
};

static int headset_init(struct snd_soc_component *c)
{
	struct pissarro_card *p = snd_soc_card_get_drvdata(c->card);
	int ret;

	ret = snd_soc_card_jack_new(c->card, "Headset Jack", MT6359_ACCDET_JACK_MASK,
				    &p->headset);
	if (ret)
		return ret;
	return mt6359_accdet_enable_jack_detect(c, &p->headset);
}

static void release_nodes(void *data)
{
	struct pissarro_card *p = data;

	of_node_put(p->platform.of_node);
	of_node_put(p->accdet.dlc.of_node);
}

static int pissarro_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct pissarro_card *p;
	int i, ret;

	p = devm_kzalloc_obj(dev, struct pissarro_card);
	if (!p)
		return -ENOMEM;
	p->platform.of_node = of_parse_phandle(dev->of_node, "mediatek,platform", 0);
	p->accdet.dlc.of_node = of_parse_phandle(dev->of_node, "mediatek,headset", 0);
	ret = devm_add_action_or_reset(dev, release_nodes, p);
	if (ret)
		return ret;
	if (!p->platform.of_node || !p->accdet.dlc.of_node)
		return -EINVAL;
	p->accdet.init = headset_init;
	p->card.name = "mt6877-mt6359";
	p->card.owner = THIS_MODULE;
	p->card.dev = dev;
	p->card.dai_link = p->link;
	p->card.num_links = ARRAY_SIZE(endpoints);
	p->card.aux_dev = &p->accdet;
	p->card.num_aux_devs = 1;
	snd_soc_card_set_drvdata(&p->card, p);
	for (i = 0; i < ARRAY_SIZE(endpoints); i++) {
		const struct pissarro_link *ep = &endpoints[i];
		struct snd_soc_dai_link *link = &p->link[i];

		link->id = ep->id;
		link->name = ep->name;
		p->cpu[i].of_node = p->platform.of_node;
		p->cpu[i].dai_name = ep->cpu;
		link->cpus = &p->cpu[i];
		link->platforms = &p->platform;
		link->num_platforms = link->num_cpus = link->num_codecs = 1;
		if (ep->codec) {
			link->no_pcm = 1;
			link->codecs = &p->codec[i];
			p->codec[i].name = "mt6359-sound";
			p->codec[i].dai_name = ep->codec;
			if (ep->id == MT6877_DAI_ADDA)
				link->init = calibrate;
		} else {
			link->stream_name = ep->name;
			link->codecs = &snd_soc_dummy_dlc;
			link->dynamic = 1;
			link->capture_only = ep->capture;
			link->playback_only = !ep->capture;
			link->trigger[0] = link->trigger[1] = SND_SOC_DPCM_TRIGGER_PRE;
		}
	}
	return devm_snd_soc_register_card(dev, &p->card);
}

static const struct of_device_id pissarro_ids[] = {
	{ .compatible = "xiaomi,pissarro-mt6359" },
	{ }
};
static struct platform_driver pissarro_audio = {
	.probe = pissarro_probe,
	.driver = {
		.name = "pissarro-mt6359",
		.of_match_table = pissarro_ids,
		.pm = &snd_soc_pm_ops,
	},
};
module_platform_driver(pissarro_audio);
MODULE_LICENSE("GPL");
