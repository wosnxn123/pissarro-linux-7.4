/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PISSARRO_BC12_H
#define PISSARRO_BC12_H

/* MT6360 USB_STATUS1[6:4] as interpreted by Pissarro's mt6360_pmu_chg.
 * A stale detector result after unplug is not a live input. The nonstandard
 * adapter is an AC supply in Xiaomi's Android ABI, but Rely still permits
 * the device-side USB handshake (mtk_chg_type_det.c:323).
 */
enum pissarro_source {
	PISSARRO_NONE,
	PISSARRO_UNCLASSIFIED,
	PISSARRO_SDP,
	PISSARRO_CDP,
	PISSARRO_NONSTANDARD,
	PISSARRO_DCP,
};

static inline enum pissarro_source pissarro_source_type(int vbus, unsigned int status)
{
	if (!vbus)
		return PISSARRO_NONE;
	switch ((status >> 4) & 7) {
	case 2:
		return PISSARRO_SDP;
	case 3:
		return PISSARRO_NONSTANDARD;
	case 4:
		return PISSARRO_DCP;
	case 5:
		return PISSARRO_CDP;
	default:
		return PISSARRO_UNCLASSIFIED;
	}
}

static inline int pissarro_data_cable(enum pissarro_source source)
{
	return source == PISSARRO_SDP || source == PISSARRO_CDP ||
	       source == PISSARRO_NONSTANDARD;
}

#endif
