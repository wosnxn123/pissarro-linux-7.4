/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PISSARRO_BGF_PATCH_H
#define PISSARRO_BGF_PATCH_H

#include <linux/errno.h>

/* MT6877 Rely btmtk_mt66xx.c: the two middle bytes select the 256-byte
 * page, NOT the lower 24 bits. The low byte also carries image metadata.
 * MET starts at 0x2bc00. Bluetooth follows its log and dump (0x43c00 +
 * 0x18000), and must stop before the Wi-Fi MCU at 0x380000.
 */
#define BGF_EMI_HEADER 48U
#define BGF_MCU_END 0x2bc00U
#define BGF_BT_START 0x5bc00U
#define BGF_BT_END 0x380000U

/* Rely's fwp_checksume16 folds a signed 32-bit accumulator using an
 * arithmetic right shift. Sign-extend the high half explicitly, with
 * unsigned wraparound, so neither overflow nor signed shifts are needed.
 */
static inline unsigned int bgf_fold(unsigned int sum)
{
	unsigned int high = sum >> 16;

	return (sum & 0xffffU) + high - ((high & 0x8000U) << 1);
}

static inline int bgf_patch_offset(const unsigned char *file, unsigned long bytes,
				   int bluetooth, unsigned int *offset)
{
	unsigned int start = bluetooth ? BGF_BT_START : 0;
	unsigned int end = bluetooth ? BGF_BT_END : BGF_MCU_END;
	unsigned int sum = 0, i, expected;

	if (bytes <= 2 * BGF_EMI_HEADER || bytes - BGF_EMI_HEADER > end - start ||
	    file[27] != 0xf0 || ((unsigned int)file[26] << 16 | file[25] << 8) != start)
		return -EINVAL;
	expected = file[46] | file[47] << 8;
	/* Rely's complemented little-endian sum covers the inner header too. */
	for (i = BGF_EMI_HEADER; i + 1 < bytes; i += 2) {
		sum += file[i] | file[i + 1] << 8;
		if (sum & 0x80000000U)
			sum = bgf_fold(sum);
	}
	if (i < bytes)
		sum += file[i];
	while (sum >> 16)
		sum = bgf_fold(sum);
	if ((sum ^ 0xffff) != expected)
		return -EBADMSG;
	*offset = start;
	return 0;
}
#endif
