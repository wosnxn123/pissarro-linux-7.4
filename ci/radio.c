// SPDX-License-Identifier: GPL-2.0-only
/* Run on the Actions runner, against two verified OTA extents, not a live radio. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../port/radio/linux/drivers/misc/mediatek/connectivity/common/pissarro_bgf_patch.h"

/* 32768 words of 0xffff sum to 0x7fff8000. The next 0x8000 word
 * triggers a signed fold to -32768. Check both final and in-stream folds.
 */
static void check_carry(unsigned char *data)
{
	unsigned int off;
	size_t pos = BGF_EMI_HEADER + 65536;

	memset(data, 0, BGF_EMI_HEADER);
	data[27] = 0xf0;
	memset(data + BGF_EMI_HEADER, 0xff, 65536);
	data[pos] = 0;
	data[pos + 1] = 0x80;
	data[47] = 0x80;
	assert(!bgf_patch_offset(data, pos + 2, 0, &off) && off == 0);
	data[pos + 2] = 1;
	data[46] = 0xff;
	data[47] = 0x7f;
	assert(!bgf_patch_offset(data, pos + 3, 0, &off));
	data[pos + 2] = 0;
	data[pos + 3] = 0x80;
	data[47] = 0xff;
	assert(!bgf_patch_offset(data, pos + 4, 0, &off));
}

int main(void)
{
	unsigned char *data = malloc(BGF_BT_END);
	int bt;

	assert(data);
	check_carry(data);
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
