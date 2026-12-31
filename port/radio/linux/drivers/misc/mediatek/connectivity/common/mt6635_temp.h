/* SPDX-License-Identifier: GPL-2.0-only */
/* Rely conninfra/platform/mt6877/mt6877.c, MT6635 E1/E2/E3 calibration. */
#ifndef PISSARRO_MT6635_TEMP_H
#define PISSARRO_MT6635_TEMP_H

static inline int mt6635_temperature(unsigned int revision, int sample,
				     int base, int slope, int offset)
{
	int reference = revision == 0x66358a10 || revision == 0x66358a11 ? 28 : 25;

	return (sample - (base ? base : 0x36)) * ((slope + 209) / 100) + offset + reference;
}
#endif
