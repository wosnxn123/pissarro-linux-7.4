/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PISSARRO_MTKAIF_H
#define PISSARRO_MTKAIF_H

#include <linux/errno.h>

/* CKSYS_AUD_TOP_MON has one done bit and a four-bit cycle count per
 * MISO. Use the last phase before each lane's first cycle transition. */
#define MTKAIF_DONE (7U << 28)
#define MTKAIF_MAX_PHASE 42
struct mtkaif_phase_scan {
	int phase[3];
	int cycle[3];
	unsigned int found;
};

static inline int mtkaif_sample(struct mtkaif_phase_scan *scan,
				unsigned int phase, unsigned int monitor)
{
	int i;

	if ((monitor & MTKAIF_DONE) != MTKAIF_DONE || phase > MTKAIF_MAX_PHASE)
		return -EINVAL;
	for (i = 0; i < 3; i++) {
		int cycle = (monitor >> (4 * i)) & 15;

		if (!phase)
			scan->cycle[i] = cycle;
		else if (!(scan->found & (1U << i)) && cycle != scan->cycle[i]) {
			scan->phase[i] = phase - 1;
			scan->found |= 1U << i;
		}
	}
	if (scan->found == 7)
		return 1;
	return phase == MTKAIF_MAX_PHASE ? -ERANGE : 0;
}
#endif
