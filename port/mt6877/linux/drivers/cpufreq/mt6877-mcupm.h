/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MT6877_MCUPM_H
#define MT6877_MCUPM_H

/* Pissarro 4.14: cpufreq_v1/src/mtk_cpufreq_hybrid.c, MCUPM variant.
 * SRAM slots hold native little-endian words. Index zero is the fastest.
 */
#include "mt6877-b25g.h"

#define B25G_BIN	2U
#define CPU_DOMAINS	2U
#define OPP_COUNT	16U
#define SRAM_BYTES	0x1400
#define PVT_BASE(d)	(0x10 + 144 * (d))
#define PVT_DIV		0x40
#define PVT_END		0x80
#define DATA_BASE	0x2a0
#define SCHED_DISABLE	0x2bc
#define PPM_LIMIT(d)	(0x320 + 4 * (d))
#define CUR_INDEX(d)	(0x354 + 4 * (d))
#define WFI_INDEX(d)	(0x37c + 4 * (d))
#define CCI_BASE	0xfa0
#define CLUSTER_CTL(d)	(0x1224 + 4 * (d))
#define CLUSTER_ON	0x43434f4eU
#define CLUSTER_OFF	0x43434f46U
#define GUARD0		0x55aa55aaU
#define GUARD1		0xaa55aa55U

static inline bool mt6877_b25g(unsigned int segment)
{
	return (segment & 15) == B25G_BIN;
}

static inline unsigned int mt6877_pvt_word(const unsigned int *p)
{
	return (p[1] << 16) | p[0];
}

static inline unsigned int mt6877_div_word(const unsigned int *p)
{
	return (p[3] << 16) | p[2];
}

static inline unsigned int mt6877_rate(unsigned int domain, unsigned int idx)
{
	return b25g_pvt[domain * OPP_COUNT + idx][0] * 1000;
}

/* The Energy Model asks for a ceiling in kHz, whereas MCUPM numbers
 * the highest rate first. Only used when building the two policy tables.
 */
static inline bool mt6877_power_at(unsigned int domain, unsigned long *power,
				   unsigned long *khz)
{
	int i;

	if (domain >= CPU_DOMAINS)
		return false;
	for (i = OPP_COUNT - 1; i >= 0; i--) {
		unsigned int rate = mt6877_rate(domain, i);

		if (rate < *khz)
			continue;
		*khz = rate;
		*power = b25g_active_uw[domain][i];
		return true;
	}
	return false;
}

/* The PPM limit word packs the highest permitted OPP in the upper half.
 * Leave firmware free to go down to the slowest OPP for idle and thermal
 * protection; do not force a voltage floor from a userspace min request.
 */
static inline bool mt6877_request(unsigned int domain, unsigned int idx,
				  unsigned int max_khz, unsigned int *limit)
{
	unsigned int top = 0;

	if (domain >= CPU_DOMAINS || idx >= OPP_COUNT ||
	    mt6877_rate(domain, idx) > max_khz)
		return false;
	while (mt6877_rate(domain, top) > max_khz)
		top++;
	*limit = (top << 16) | (OPP_COUNT - 1);
	return true;
}

/* Same ARMPLL CON1 PCW and MCUCFG fractional dividers as mt6877's
 * get_cur_phy_freq(). Preserve the vendor MHz rounding before division.
 */
static inline unsigned int mt6877_pll_rate(unsigned int con1, unsigned int div)
{
	unsigned int khz = (((con1 & 0x3fffff) * 26) >> 14) * 1000;
	unsigned int shift = (con1 >> 24) & 7;
	unsigned int sel = (div >> 17) & 31;
	unsigned int denom = (sel >> 3) + 3;
	unsigned int drop = sel & 7;

	khz >>= shift < 4 ? shift : 4;
	if (sel >= 8 && drop < denom)
		khz = khz * (denom - drop) / denom;
	return khz;
}

/* PLL readback can be a fraction of one MHz below the nominal rate. Never
 * turn an unrecognised boot clock into a successful frequency transition.
 */
static inline unsigned int mt6877_nominal(unsigned int domain, unsigned int khz)
{
	unsigned int i;

	for (i = 0; i < OPP_COUNT; i++) {
		unsigned int rate = mt6877_rate(domain, i);

		if (khz >= rate - 1000 && khz <= rate + 1000)
			return rate;
	}
	return khz;
}
#endif
