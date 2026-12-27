/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PISSARRO_JM_H
#define PISSARRO_JM_H

#include <linux/errno.h>
#include <linux/types.h>

/* Rely mali-r32p1, Kbuild-mtk-custom-env: MTK_GPU_BM_2 adds frame_nr
 * and tail alignment. Only the common prefix is consumed by Kbase JM.
 * Match the negotiated ABI, never guess v2/v3 from bytes in a job address.
 */
#define PISSARRO_JM_R32P1 ((11U << 20) | (38U << 8))
struct pissarro_atom_layout {
	unsigned int offset, bytes;
	bool mtk;
};

static inline int pissarro_atom_layout(unsigned int api, unsigned int stride,
				       struct pissarro_atom_layout *layout)
{
	bool mtk = api == PISSARRO_JM_R32P1;
	unsigned int off = offsetof(struct base_jd_atom, jc);

	layout->mtk = mtk;
	if (mtk) {
		switch (stride) {
		case 48: /* compact v2 */
		case 64: /* v2 + MTK frame_nr */
			layout->offset = off;
			break;
		case 56: /* compact v3 */
		case 72: /* v3 + MTK frame_nr */
			layout->offset = 0;
			break;
		default:
			return -EINVAL;
		}
		layout->bytes = stride >= 64 ? stride - 8 : stride;
	} else {
		if (stride != 48 && stride != sizeof(struct base_jd_atom_v2) &&
		    stride != sizeof(struct base_jd_atom))
			return -EINVAL;
		layout->offset = stride == sizeof(struct base_jd_atom) ? 0 : off;
		layout->bytes = stride;
	}
	return layout->offset + layout->bytes <= sizeof(struct base_jd_atom) ? 0 : -EINVAL;
}

static inline int pissarro_validate_atom(const struct base_jd_atom *atom,
					const struct pissarro_atom_layout *layout)
{
	unsigned int i;

	/* Incremental render-pass atoms are not supported by the newer JM.
	 * In particular END has a userspace pointer in jc, not a GPU address.
	 */
	if (atom->core_req & ((1U << 18) | (1U << 19)))
		return -EOPNOTSUPP;
	if (layout->mtk)
		for (i = 0; i < sizeof(atom->padding); i++)
			if (atom->padding[i])
				return -EINVAL;
	return 0;
}
#endif
