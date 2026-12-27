/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MT6877_IRTX_H
#define MT6877_IRTX_H

#include <linux/ioctl.h>
#include <linux/types.h>

/* Rely drivers/misc/mediatek/irtx/mtk_irtx.h. The ioctl argument is a
 * pointer to one 32-bit word in both ABIs. Solution 1 is memory-mode PWM.
 */
#define IRTX_SET_CARRIER _IOW('R', 0, __u32)
#define IRTX_GET_SOLUTION _IOR('R', 1, __u32)
#define IRTX_SET_DUTY _IOW('R', 2, __u32)
#define IRTX_SET_LED _IOW('R', 10, __u32)

struct mt6877_wave {
	__u16 duration;
	__u16 last_word;
	__u32 usec;
};

static inline int mt6877_ir_valid_size(unsigned long bytes)
{
	return bytes >= 8 && !(bytes % 4) && bytes <= 4 * (65536 + 1);
}

/* One bit is one high-time quantum. The HAL has already encoded all the
 * low bits. The trailer is the requested duration, never part of DMA.
 */
static inline int mt6877_ir_wave(__u32 carrier, __u32 duty, unsigned long bytes,
				__u32 trailer, struct mt6877_wave *out)
{
	__u32 high = duty >> 16, cycle = duty & 0xffff;
	__u64 scale = (__u64)carrier * cycle;
	__u64 ticks, words, usec;

	if (!scale || !high || high >= cycle || !mt6877_ir_valid_size(bytes) || trailer > 2000000)
		return 0;
	ticks = (26000000ULL * high + scale / 2) / scale;
	if (!ticks || ticks > 65536)
		return 0;
	words = bytes / 4 - 1;
	usec = (words * 32 * ticks + 25) / 26;
	if (usec > 2000000)
		return 0;
	out->duration = ticks - 1;
	out->last_word = words - 1;
	out->usec = usec;
	return 1;
}

#endif
