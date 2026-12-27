// SPDX-License-Identifier: GPL-2.0-only
/* Compare stock 4.14 userspace packets with the 7.4 JM backend in both ABIs.
 * No GPU emulation: this does not claim rendering, IRQ or power-on coverage.
 */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <mali_base_kernel.h>
#include <mali_kbase_ioctl.h>
#include "mali_abi.h"
#include "../port/gpu/linux/drivers/gpu/arm/bifrost/platform/mt6877/pissarro_jm.h"

int main(void)
{
	const unsigned int current_ioctls[] = JM_HAL_IOCTLS;
	const unsigned int current_api = BASE_UK_VERSION_MAJOR << 20 | BASE_UK_VERSION_MINOR << 8;
	struct pissarro_atom_layout layout;
	unsigned char stream[144];

	assert(BASE_UK_VERSION_MAJOR == 11 && BASE_UK_VERSION_MINOR >= 38);
	assert(!memcmp(current_ioctls, rely_ioctls, sizeof(current_ioctls)));
	for (unsigned int format = 0; format < 4; format++) {
		bool seq = format & 1;
		unsigned int stride = rely_jobs(stream, seq, format & 2);

		assert(!pissarro_atom_layout(PISSARRO_JM_R32P1, stride, &layout));
		assert(layout.bytes <= stride && layout.offset + layout.bytes <= sizeof(struct base_jd_atom));
		for (unsigned int i = 0; i < 2; i++) {
			struct base_jd_atom job = { 0 };

			memcpy((unsigned char *)&job + layout.offset, stream + stride * i, layout.bytes);
			assert(!pissarro_validate_atom(&job, &layout));
			assert(job.seq_nr == (seq ? 0xbadface000000011ULL + i : 0));
			assert(job.jc == 0x81000 + i * 4096 && job.atom_number == 7 + i);
			assert(job.udata.blob[0] == 0x0123456789abcdefULL && job.udata.blob[1] == 0x4321);
			assert(job.pre_dep[0].atom_id == 1 && job.pre_dep[0].dependency_type == BASE_JD_DEP_TYPE_DATA);
			assert(job.core_req == BASE_JD_REQ_CS && job.prio == BASE_JD_PRIO_HIGH);
			job.padding[6] = 1;
			assert(pissarro_validate_atom(&job, &layout) == -EINVAL);
			job.padding[6] = 0;
			job.core_req = 1U << 19;
			assert(pissarro_validate_atom(&job, &layout) == -EOPNOTSUPP);
			job.core_req = 1U << 18;
			assert(pissarro_validate_atom(&job, &layout) == -EOPNOTSUPP);
		}
	}
	for (unsigned int n = 0; n < 80; n++)
		if (n != 48 && n != 56 && n != 64 && n != 72)
			assert(pissarro_atom_layout(PISSARRO_JM_R32P1, n, &layout) == -EINVAL);
	assert(!pissarro_atom_layout(current_api, 56, &layout) && layout.offset == 8);
	assert(!pissarro_atom_layout(current_api, 64, &layout) && layout.offset == 0);
	assert(pissarro_atom_layout(current_api, 72, &layout) == -EINVAL);
	printf("%zu-bit: r32p1 HAL request numbers and MTK JM job layouts passed\n", 8 * sizeof(void *));
	return 0;
}
