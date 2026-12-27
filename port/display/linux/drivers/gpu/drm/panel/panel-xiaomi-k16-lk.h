/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PANEL_XIAOMI_K16_LK_H
#define PANEL_XIAOMI_K16_LK_H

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
