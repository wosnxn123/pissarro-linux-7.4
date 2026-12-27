// SPDX-License-Identifier: GPL-2.0-only
/* Run on the Actions runner, against two verified OTA extents, not a live radio. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include "../port/radio/linux/drivers/misc/mediatek/connectivity/common/pissarro_bgf_patch.h"

int main(void)
{
	unsigned char *data = malloc(BGF_BT_END);
	int bt;

	assert(data);
	for (bt = 0; bt <= 1; ++bt) {
		unsigned int off;
		size_t size = bt ? 2912076 : 141622;

		int ret;

		assert(fread(data, 1, size, stdin) == size);
		ret = bgf_patch_offset(data, size, bt, &off);
		if (ret) {
			fprintf(stderr, "%s: BGF image validation failed: %d (%zu bytes)\n",
				bt ? "Bluetooth" : "MCU", ret, size);
			return EXIT_FAILURE;
		}
		assert(off == (bt ? 0x5bc00U : 0U));
		assert(bgf_patch_offset(data, size, !bt, &off) == -EINVAL);
		assert(bgf_patch_offset(data, BGF_EMI_HEADER - 1, bt, &off) == -EINVAL);
		assert(bgf_patch_offset(data, BGF_BT_END, bt, &off) == -EINVAL);
		data[27] ^= 1;
		assert(bgf_patch_offset(data, size, bt, &off) == -EINVAL);
		data[27] ^= 1;
		data[size - 1] ^= 1;
		assert(bgf_patch_offset(data, size, bt, &off) == -EBADMSG);
	}
	assert(getchar() == EOF && !ferror(stdin));
	free(data);
	puts("PASS: Xiaomi MT6635 MCU and Bluetooth patch addresses, bounds and checksums");
	return 0;
}
