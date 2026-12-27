// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2019 MediaTek Inc.
 */

#include <linux/iopoll.h>
#include <linux/math64.h>

#include "phy-mtk-io.h"
#include "phy-mtk-mipi-dsi.h"

#define MIPITX_LANE_CON		0x000c
#define MIPITX_PRESERVED	0x0014

#define MIPITX_PLL_PWR		0x0028
#define AD_DSI_PLL_SDM_PWR_ON	BIT(0)
#define AD_DSI_PLL_SDM_ISO_EN	BIT(1)
#define DA_DSI_PLL_SDM_PWR_ACK	BIT(8)

#define MIPITX_PLL_CON0		0x002c
#define MIPITX_PLL_CON1		0x0030
#define RG_DSI_PLL_EN		BIT(4)
#define RG_DSI_PLL_POSDIV	GENMASK(10, 8)

#define MIPITX_PLL_CON4		0x003c

#define MIPITX_D2_SW_CTL_EN	0x0144
#define MIPITX_D0_SW_CTL_EN	0x0244
#define MIPITX_CK_SW_CTL_EN	0x0344
#define MIPITX_D1_SW_CTL_EN	0x0444
#define MIPITX_D3_SW_CTL_EN	0x0544
#define FLD_DSI_SW_CTL_EN	BIT(0)

#define MIPITX_SW_CTRL_CON4	0x0060

static void mtk_mipi_tx_switch_lanes(struct mtk_mipi_tx *mipi_tx, u32 value)
{
	void __iomem *base = mipi_tx->regs;

	mtk_phy_update_bits(base + MIPITX_D0_SW_CTL_EN, FLD_DSI_SW_CTL_EN, value);
	mtk_phy_update_bits(base + MIPITX_D1_SW_CTL_EN, FLD_DSI_SW_CTL_EN, value);
	mtk_phy_update_bits(base + MIPITX_D2_SW_CTL_EN, FLD_DSI_SW_CTL_EN, value);
	mtk_phy_update_bits(base + MIPITX_D3_SW_CTL_EN, FLD_DSI_SW_CTL_EN, value);
	mtk_phy_update_bits(base + MIPITX_CK_SW_CTL_EN, FLD_DSI_SW_CTL_EN, value);
}

static void mtk_mipi_tx_pll_unprepare(struct clk_hw *hw)
{
	struct mtk_mipi_tx *mipi_tx = mtk_mipi_tx_from_clk_hw(hw);
	void __iomem *base = mipi_tx->regs;

	if (!(readl(base + MIPITX_PLL_CON1) & RG_DSI_PLL_EN))
		return;

	mtk_phy_clear_bits(base + MIPITX_PLL_CON1, RG_DSI_PLL_EN);
	mtk_phy_clear_bits(base + MIPITX_SW_CTRL_CON4, BIT(0));

	mtk_phy_set_bits(base + MIPITX_PLL_PWR, AD_DSI_PLL_SDM_ISO_EN);
	mtk_phy_clear_bits(base + MIPITX_PLL_PWR, AD_DSI_PLL_SDM_PWR_ON);

	writel(0x3fff0180, base + MIPITX_LANE_CON);
	writel(0x3fff0100, base + MIPITX_LANE_CON);
}

static int mtk_mipi_tx_pll_prepare(struct clk_hw *hw)
{
	struct mtk_mipi_tx *mipi_tx = mtk_mipi_tx_from_clk_hw(hw);
	void __iomem *base = mipi_tx->regs;
	u32 div, pwr, pcw;
	int ret;

	/* Preserve the running bootloader link during the first modeset. */
	if (readl(base + MIPITX_PLL_CON1) & RG_DSI_PLL_EN)
		return 0;

	if (mipi_tx->data_rate < 125000000 || mipi_tx->data_rate > 2000000000)
		return -EINVAL;

	if (mipi_tx->data_rate >= 2000000000)
		div = 0;
	else if (mipi_tx->data_rate >= 1000000000)
		div = 1;
	else if (mipi_tx->data_rate >= 500000000)
		div = 2;
	else if (mipi_tx->data_rate > 250000000)
		div = 3;
	else
		div = 4;

	writel(0x0, base + MIPITX_PRESERVED);
	writel(0x00ff12e0, base + MIPITX_PLL_CON4);

	/* BG_LPF_EN / BG_CORE_EN */
	writel(0x3fff0180, base + MIPITX_LANE_CON);
	usleep_range(500, 600);
	writel(0x3fff0080, base + MIPITX_LANE_CON);

	/* Switch off each lane before programming the PLL */
	mtk_mipi_tx_switch_lanes(mipi_tx, 1);

	/* SDM power on, then release isolation */
	mtk_phy_set_bits(base + MIPITX_PLL_PWR, AD_DSI_PLL_SDM_PWR_ON);
	usleep_range(30, 100);
	mtk_phy_clear_bits(base + MIPITX_PLL_PWR, AD_DSI_PLL_SDM_ISO_EN);

	/* 24 fractional bits, 26 MHz reference. */
	pcw = div_u64((u64)mipi_tx->data_rate << (24 + div), 26000000);
	writel(pcw, base + MIPITX_PLL_CON0);

	mtk_phy_update_field(base + MIPITX_PLL_CON1, RG_DSI_PLL_POSDIV, div);
	mtk_phy_set_bits(base + MIPITX_PLL_CON1, RG_DSI_PLL_EN);

	ret = readl_poll_timeout(base + MIPITX_PLL_PWR, pwr,
				 pwr & DA_DSI_PLL_SDM_PWR_ACK, 10, 2000);
	if (ret) {
		mtk_mipi_tx_pll_unprepare(hw);
		return ret;
	}

	usleep_range(50, 100);
	mtk_phy_set_bits(base + MIPITX_SW_CTRL_CON4, BIT(0));

	/* Let the HS lanes settle before the first DSI packet. */
	usleep_range(200, 300);

	return 0;
}

static int mtk_mipi_tx_pll_determine_rate(struct clk_hw *hw,
					  struct clk_rate_request *req)
{
	req->rate = clamp_val(req->rate, 125000000, 2000000000);

	return 0;
}

static const struct clk_ops mtk_mipi_tx_pll_ops = {
	.prepare = mtk_mipi_tx_pll_prepare,
	.unprepare = mtk_mipi_tx_pll_unprepare,
	.determine_rate = mtk_mipi_tx_pll_determine_rate,
	.set_rate = mtk_mipi_tx_pll_set_rate,
	.recalc_rate = mtk_mipi_tx_pll_recalc_rate,
};

const struct mtk_mipitx_data mt6877_mipitx_data = {
	.mipi_tx_clk_ops = &mtk_mipi_tx_pll_ops,
};
