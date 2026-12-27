// SPDX-License-Identifier: GPL-2.0-only
/* Producer: the pinned 4.14 MTK job definitions, not the port's decoder. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
typedef uint32_t u32;
#include <mali_base_kernel.h>
#include <mali_kbase_ioctl.h>
#include "mali_abi.h"

_Static_assert(BASE_UK_VERSION_MAJOR == 11 && BASE_UK_VERSION_MINOR == 38, "r32p1");
_Static_assert(sizeof(struct base_jd_atom) == 72 && sizeof(struct base_jd_atom_v2) == 64,
	       "Pissarro MTK_GPU_BM_2");
const unsigned int rely_ioctls[] = JM_HAL_IOCTLS;

unsigned int rely_jobs(unsigned char *buf, bool seq, bool compact)
{
	struct base_jd_atom atom = {
		.seq_nr = 0xbadface000000011ULL,
		.jc = 0x81000,
		.udata.blob = { 0x0123456789abcdefULL, 0x4321 },
		.pre_dep[0] = { .atom_id = 1, .dependency_type = BASE_JD_DEP_TYPE_DATA },
		.atom_number = 7,
		.prio = BASE_JD_PRIO_HIGH,
		.core_req = BASE_JD_REQ_CS,
		.frame_nr = 0x88442211,
	};
	unsigned int offset = seq ? 0 : offsetof(struct base_jd_atom, jc);
	unsigned int stride = (compact ? offsetof(struct base_jd_atom, renderpass_id) :
			       sizeof(atom)) - offset;

	for (int i = 0; i < 2; i++) {
		memcpy(buf + i * stride, (unsigned char *)&atom + offset, stride);
		atom.seq_nr++;
		atom.atom_number++;
		atom.jc += 4096;
	}
	return stride;
}
