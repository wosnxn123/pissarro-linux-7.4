/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MT6877_LVTS_CAL_H
#define _MT6877_LVTS_CAL_H

/* MT6877 stores two controller RC values across the unused high bytes of
 * the first six resistance counts. Inputs are CPU-endian devinfo words.
 */
static inline unsigned int mt6877_pack_rc(unsigned int a, unsigned int b, unsigned int c)
{
	return ((a >> 24) << 16) | ((b >> 24) << 8) | (c >> 24);
}

static inline unsigned int mt6877_refine_rc(unsigned int fuse, unsigned int measured)
{
	unsigned int hi = measured > fuse ? measured : fuse;
	unsigned int lo = measured > fuse ? fuse : measured;

	/* Same cutoff as the vendor's integer ratio > 1061 per mille. */
	if (!measured || (unsigned long long)hi * 1000 >= (unsigned long long)lo * 1062)
		return fuse;
	return measured;
}

static inline int mt6877_sample_temp(unsigned int sample, unsigned int golden, int *temp)
{
	unsigned int raw = sample & 0xffff;

	/* Do not turn the reset value into a spurious critical temperature. */
	if (!(sample & (1U << 16)) || !raw)
		return 0;
	*temp = (int)golden * 500 + 250460 + (int)((-250460LL * raw) >> 14);
	return 1;
}

#endif
