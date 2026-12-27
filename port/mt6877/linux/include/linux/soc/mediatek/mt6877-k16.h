/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MT6877_K16_H
#define MT6877_K16_H

#ifdef __KERNEL__
#include <linux/string.h>
#else
#include <string.h>
#endif

/* Compare complete LK names only. The property can include tail padding. */
static inline int k16_lk_name_matches(const char *name, int len, int is_0c_0a)
{
	if (!name || len <= 0 || !memchr(name, '\0', len))
		return 0;
	if (is_0c_0a)
		return !strcmp(name, "k16_38_0c_0a_dsc_vdo") ||
		       !strcmp(name, "dsi_k16_38_0c_0a_dsc_vdo") ||
		       !strcmp(name, "k16_38_0c_0a_dsc_vdo_lcm_drv");
	return !strcmp(name, "k16_38_0e_0b_dsc_vdo") ||
	       !strcmp(name, "dsi_k16_38_0e_0b_dsc_vdo") ||
	       !strcmp(name, "k16_38_0e_0b_dsc_vdo_lcm_drv");
}

/* The base overlay in both Rely and the Xiaomi OTA describes an uninitialized
 * development panel. It is not an LK result. It may neither select glass nor
 * veto an explicit board when LK did not replace these properties.
 */
static inline int k16_lk_split_matches(const char *name, int len, int is_0c_0a,
				       int automatic, int uninitialized)
{
	static const char template[] = "td4330_fhdp_dsi_cmd_auo_rt4831_drv";

	if (!automatic && uninitialized && name && len == (int)sizeof(template) &&
	    !memcmp(name, template, sizeof(template)))
		return 1;
	return k16_lk_name_matches(name, len, is_0c_0a);
}

/* Rely tag_video_lfb: native little-endian u64 fb_base, u32 islcmfound,
 * u32 fps, u32 vram, then the driver name. Not an array of OF cells.
 */
static inline int k16_lk_tag_matches(const unsigned char *tag, int len, int is_0c_0a)
{
	if (!tag || len <= 20 || tag[8] != 1 || tag[9] || tag[10] || tag[11])
		return 0;
	return k16_lk_name_matches((const char *)tag + 20, len - 20, is_0c_0a);
}
#endif
