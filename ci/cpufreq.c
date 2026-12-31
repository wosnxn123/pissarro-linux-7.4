// SPDX-License-Identifier: GPL-2.0-only
/* Independent AP OPP table versus the B25G firmware PVT and CCI data.
 * Run inside the ARM64 guest; no controller MMIO or firmware emulation.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include "mt6877-mcupm.h"
#include "mt6877-opp.h"

#define OPP(cpu, rail, i) { CPU_DVFS_FREQ##i##_##cpu##_B25G, CPU_DVFS_VOLT##i##_##rail##_B25G }
#define ROW(cpu, rail) { \
	OPP(cpu, rail, 0), OPP(cpu, rail, 1), OPP(cpu, rail, 2), OPP(cpu, rail, 3), \
	OPP(cpu, rail, 4), OPP(cpu, rail, 5), OPP(cpu, rail, 6), OPP(cpu, rail, 7), \
	OPP(cpu, rail, 8), OPP(cpu, rail, 9), OPP(cpu, rail, 10), OPP(cpu, rail, 11), \
	OPP(cpu, rail, 12), OPP(cpu, rail, 13), OPP(cpu, rail, 14), OPP(cpu, rail, 15) }

static const unsigned int ap[][16][2] = {
	ROW(LL, VPROC1), ROW(L, VPROC2), ROW(CCI, VPROC3),
};

static void tables(void)
{
	assert(sizeof(b25g_pvt) == 48 * 4 * sizeof(unsigned int));
	assert(sizeof(b25g_cci) == 512);
	assert(PVT_BASE(0) == 0x10 && PVT_BASE(1) == 0xa0 && PVT_BASE(2) == 0x130);
	assert(PVT_BASE(3) + PVT_END == 0x240 && CCI_BASE + sizeof(b25g_cci) == 0x11a0);
	assert(CLUSTER_CTL(1) == 0x1228 && CLUSTER_CTL(1) + 4 <= SRAM_BYTES);
	for (unsigned int d = 0; d < 3; d++) {
		for (unsigned int i = 0; i < 16; i++) {
			const unsigned int *row = b25g_pvt[d * 16 + i];
			unsigned int pvt = mt6877_pvt_word(row), div = mt6877_div_word(row);
			unsigned int post = div & 255;

			assert(mt6877_rate(d, i) == ap[d][i][0]);
			assert((pvt & 0xffff) * 1000 == ap[d][i][0]);
			assert((pvt >> 16) * 625 == ap[d][i][1]);
			assert((div >> 16) == 1 && (post == 1 || post == 2 || post == 4));
			if (i) {
				assert(ap[d][i - 1][0] > ap[d][i][0]);
				assert(ap[d][i - 1][1] >= ap[d][i][1]);
			}
			unsigned int pcw = ((pvt & 0xffff) * post << 14) / 26;
			unsigned int con1 = pcw | (__builtin_ctz(post) << 24);
			unsigned int hw = mt6877_pll_rate(con1, 8 << 17);
			assert(mt6877_nominal(d, hw) == ap[d][i][0]);
		}
	}
	for (unsigned int row = 0; row < 32; row++) {
		for (unsigned int col = 0; col < 16; col++) {
			unsigned int idx = b25g_cci[row][col];
			assert(idx < 16 && ap[2][idx][1] <= 100000);
			if (col)
				assert(idx >= b25g_cci[row][col - 1]);
			if (row % 16)
				assert(idx >= b25g_cci[row - 1][col]);
		}
	}
	assert(mt6877_rate(2, b25g_cci[0][0]) == 1271000);
	assert(mt6877_rate(2, b25g_cci[16][0]) == 1700000);
	assert(mt6877_rate(2, b25g_cci[31][15]) == 520000);
}

static void energy(void)
{
	unsigned long power = 0, freq = 0;

	assert(!mt6877_power_at(2, &power, &freq));
	for (unsigned int d = 0; d < CPU_DOMAINS; d++) {
		unsigned long prev = 0;

		freq = 0;
		for (int i = OPP_COUNT - 1; i >= 0; i--) {
			assert(mt6877_power_at(d, &power, &freq));
			assert(freq == ap[d][i][0] && power > prev);
			if (i == 15)
				assert(power == (d ? 164114 + 121191 : 18175 + 22101));
			if (freq == 2000000)
				assert(power == (d ? 710357 + 214743 : 127065 + 52504));
			prev = power;
			assert(mt6877_power_at(d, &power, &freq));
			assert(freq == ap[d][i][0] && power == prev);
			freq++;
		}
		assert(!mt6877_power_at(d, &power, &freq));
		assert(power == (d ? 1122210 + 316920 : 127065 + 52504));
	}
	puts("B25G energy: both domains, 32 frequency ceilings and per-core microwatts passed");
}

static void requests(void)
{
	unsigned int limit = 0;

	assert(mt6877_b25g(0x8f02) && !mt6877_b25g(0) && !mt6877_b25g(3));
	assert(!mt6877_request(2, 0, 1700000, &limit));
	assert(!mt6877_request(0, 16, 2000000, &limit));
	assert(!mt6877_request(1, ~0U, 2500000, &limit));
	assert(!mt6877_request(1, 15, 649999, &limit));
	assert(limit == 0);
	for (unsigned int d = 0; d < 2; d++) {
		for (unsigned int cap = 0; cap < 16; cap++) {
			for (unsigned int i = 0; i < 16; i++) {
				limit = ~0U;
				assert(mt6877_request(d, i, ap[d][cap][0], &limit) == (i >= cap));
				assert(limit == (i >= cap ? (cap << 16) | 15 : ~0U));
			}
		}
	}
	assert(mt6877_request(1, 4, 2149999, &limit) && limit == 0x4000f);
	assert(!mt6877_request(1, 3, 2149999, &limit));
	assert(mt6877_nominal(0, 0) == 0 && mt6877_nominal(1, 2444000) == 2444000);
	assert(mt6877_pll_rate(100 << 14, 9 << 17) == 1950000);
	assert(mt6877_pll_rate(100 << 14, 18 << 17) == 1560000);
	assert(mt6877_pll_rate(90 << 14, 29 << 17) == 390000);
}

int main(void)
{
	tables();
	energy();
	requests();
	puts("MT6877 B25G: 48 operating points, CCI maps and firmware request bounds passed");
	return 0;
}
