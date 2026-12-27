/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef XIAOMI_K16_MODES_H
#define XIAOMI_K16_MODES_H

#include <drm/drm_modes.h>

/* The vendor DISP_MODE_IDX order is part of the HWC ABI on both K16 panels. */
static const struct drm_display_mode k16_mode_60 = {
	.clock = 365384,
	.hdisplay = 1080,
	.hsync_start = 1080 + 98,
	.hsync_end = 1080 + 98 + 16,
	.htotal = 1080 + 98 + 16 + 58,
	.vdisplay = 2400,
	.vsync_start = 2400 + 2452,
	.vsync_end = 2400 + 2452 + 2,
	.vtotal = 2400 + 2452 + 2 + 10,
	.flags = DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC,
};

static const struct drm_display_mode k16_mode_120 = {
	.clock = 365384,
	.hdisplay = 1080,
	.hsync_start = 1080 + 98,
	.hsync_end = 1080 + 98 + 16,
	.htotal = 1080 + 98 + 16 + 58,
	.vdisplay = 2400,
	.vsync_start = 2400 + 20,
	.vsync_end = 2400 + 20 + 2,
	.vtotal = 2400 + 20 + 2 + 10,
	.flags = DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC,
};
#endif
