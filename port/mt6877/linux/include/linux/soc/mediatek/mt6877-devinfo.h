/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MT6877_DEVINFO_H
#define _MT6877_DEVINFO_H

#include <linux/of.h>

/* LK passes a little-endian count and that many words, not BE DT cells.
 * Keep device-specific fuse data in the kernel; only read the requested trim.
 */
static inline const __le32 *mt6877_devinfo(u32 last)
{
	const __le32 *tag;
	u32 count;
	int bytes;

	tag = of_get_property(of_chosen, "atag,devinfo", &bytes);
	if (!tag || bytes < sizeof(*tag))
		return NULL;
	count = le32_to_cpu(tag[0]);
	if (count > bytes / sizeof(*tag) - 1 || last >= count)
		return NULL;
	return tag + 1;
}

#endif
