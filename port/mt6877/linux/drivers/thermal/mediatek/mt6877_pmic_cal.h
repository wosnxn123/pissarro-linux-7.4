/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (C) 2018 MediaTek Inc.
 * MT6877 mtk_pmic_efuse.c uses integer mV for the die and three bucks,
 * but raw converter codes for TSX and DCXO. Outputs are millidegrees C.
 */
#ifndef _MT6877_PMIC_CAL_H
#define _MT6877_PMIC_CAL_H

struct mt6359p_trim {
	int intercept;
	int divisor;
};

static inline int mt6359p_decode_trim(struct mt6359p_trim *trim, unsigned int elr8,
				    unsigned int vts, int buck)
{
	int golden = (elr8 >> 8) & 0x3f;
	int slope = elr8 & 1 ? (elr8 >> 1) & 0x3f : 0;
	int factor = buck ? 1863 : 1681;

	vts &= 0x1fff;
	if (!(elr8 & 0x4000)) {
		/* Documented untrimmed coefficients, not a fallback reading. */
		vts = 1600;
		golden = 50;
		slope = 0;
	} else if (!vts || vts >= 4096) {
		return 0;
	}
	if (golden < 38 || golden > 60)
		golden = 53;
	if (elr8 & 0x80)
		slope = -slope;
	/* The Rely intercept uses ten times the slope adjustment applied
	 * to the measured voltage. Preserve the two divisions separately.
	 */
	trim->divisor = factor + slope;
	trim->intercept = golden * 500 + (int)(vts * 1800 / 4096) * 1000000 /
			  (factor + 10 * slope);
	return 1;
}

static inline int mt6359p_die_temp(const struct mt6359p_trim *trim, int raw, int *temp)
{
	if (raw <= 0 || raw >= 4095)
		return 0;
	*temp = trim->intercept - (raw * 1800 / 4096) * 1000000 / trim->divisor;
	return *temp >= -50000;
}

static inline int mt6359p_dcxo_temp(int raw)
{
	int temp = (5450000 - (18000000 / 32768) * raw) / 17 + 120000;

	return temp > 120000 ? 120000 : temp < -40000 ? -40000 : temp;
}

static inline int mt6359p_tsx_temp(unsigned int raw)
{
	/* The Rely TSX table is descending in 1 C steps. The 15-bit ADC
	 * cannot reach the negative-temperature portion above code 32768.
	 */
	static const unsigned short code[] = {
		32768, 31996, 31229, 30469, 29716, 28968, 28231, 27502,
		26780, 26070, 25371, 24683, 24004, 23339, 22682, 22042,
		21412, 20795, 20191, 19600, 19023, 18458, 17908, 17369,
		16846, 16331, 15834, 15347, 14878, 14415, 13969, 13535,
		13111, 12701, 12302, 11914, 11539, 11176, 10822, 10482,
		10147, 9827, 9517, 9214, 8922, 8637, 8364, 8098,
		7840, 7590, 7354, 7120, 6896, 6674, 6467, 6264,
		6065, 5876, 5691, 5510, 5339,
	};
	unsigned int low = 0, high = sizeof(code) / sizeof(*code) - 1;

	if (raw <= code[high])
		return 85000;
	while (high - low > 1) {
		unsigned int mid = (low + high) / 2;

		if (raw > code[mid])
			high = mid;
		else
			low = mid;
	}
	return 25000 + low * 1000 + (code[low] - raw) * 1000 / (code[low] - code[high]);
}
#endif
