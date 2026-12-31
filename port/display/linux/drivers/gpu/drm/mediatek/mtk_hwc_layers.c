// SPDX-License-Identifier: GPL-2.0-only
/* MT6877 primary display composition policy for the Rely HWC ABI. */

#include <linux/compat.h>
#include <linux/err.h>
#include <linux/minmax.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include <drm/drm_fourcc.h>
#include <drm/drm_plane.h>
#include <uapi/drm/mediatek_drm.h>

#include "mtk_hwc.h"

/* Bound the logical input list, not the number of physical OVL planes. */
#define HWC_MAX_INPUTS	64
#define HWC_HRT_UNIT	100

static bool hwc_in_bounds(u32 offset, u32 size, u32 limit)
{
	return size && offset < limit && size <= limit - offset;
}

/*
 * The K16 path forces opaque primary blending. The rule has no blend
 * state, so leave alpha-bearing inputs to the client as well as formats
 * requiring conversion. Return bytes per pixel, or zero for client.
 */
static int hwc_direct_cpp(const struct drm_mtk_layer_config *layer)
{
	if (layer->compress || layer->src_width != layer->dst_width ||
	    layer->src_height != layer->dst_height ||
	    layer->layer_caps & ~(MTK_LAYERING_OVL_ONLY | MTK_NO_FBDC))
		return 0;

	/* Rely's UNKNOWN, SRGB and V0_SRGB require no color conversion. */
	if (layer->dataspace != 0 && layer->dataspace != 513 &&
	    layer->dataspace != 142671872)
		return 0;

	switch (layer->src_fmt) {
	case DRM_FORMAT_XRGB8888:
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_BGRX8888:
		return 4;
	case DRM_FORMAT_RGB888:
	case DRM_FORMAT_BGR888:
		return 3;
	case DRM_FORMAT_RGB565:
		return 2;
	default:
		return 0;
	}
}

/* OVL0 exposes primary, two overlays and a cursor. Keep the same worst-case
 * bandwidth as a single 32-bit client target. For non-overlapping rectangles
 * Rely's peak HRT weight is the largest cpp, not their sum. All coordinates
 * have already been checked against the K16 bounds.
 */
#define HWC_DIRECT_PLANES 3

static int hwc_direct_peak(struct drm_device *dev, const struct drm_mtk_layer_config *layers,
			   int count)
{
	int peak = 0;

	for (int i = 0; i < count; i++) {
		const struct drm_mtk_layer_config *a = &layers[i];
		struct drm_plane *plane = drm_plane_from_index(dev, i);
		int cpp = hwc_direct_cpp(a);

		if (!cpp || !plane || plane->type == DRM_PLANE_TYPE_CURSOR ||
		    !drm_plane_has_format(plane, a->src_fmt, DRM_FORMAT_MOD_LINEAR))
			return 0;
		for (int j = 0; j < i; j++) {
			const struct drm_mtk_layer_config *b = &layers[j];

			if (a->dst_offset_x < b->dst_offset_x + b->dst_width &&
			    b->dst_offset_x < a->dst_offset_x + a->dst_width &&
			    a->dst_offset_y < b->dst_offset_y + b->dst_height &&
			    b->dst_offset_y < a->dst_offset_y + a->dst_height)
				return 0;
		}
		peak = max(peak, cpp);
	}
	return peak;
}

static int hwc_primary_layers(struct drm_device *dev, struct drm_mtk_layering_info *info, u32 index)
{
	struct drm_mtk_layer_config __user *input = info->input_config[0];
	struct drm_mtk_layer_config local[HWC_DIRECT_PLANES], *layers = local;
	int head = info->gles_head[0], tail = info->gles_tail[0];
	int count = info->layer_num[0];
	int i, cpp, ret;

	if (!index || info->res_idx || info->hrt_idx || info->hrt_weight ||
	    count <= 0 || count > HWC_MAX_INPUTS || !input)
		return -EINVAL;
	if ((head != -1 || tail != -1) &&
	    (head < 0 || tail < head || tail >= count))
		return -EINVAL;

	/* Both K16 refresh modes use the same panel geometry. */
	if (info->disp_mode[0] != MTK_DRM_SESSION_DL ||
	    info->disp_mode_idx[0] < 0 || info->disp_mode_idx[0] > 1 ||
	    info->mml_cfg[0])
		return -EOPNOTSUPP;
	for (i = 1; i < 3; i++) {
		if (info->layer_num[i] < 0)
			return -EINVAL;
		if (info->layer_num[i] || info->disp_mode[i] ||
		    info->disp_mode_idx[i] || info->input_config[i] ||
		    info->mml_cfg[i])
			return -EOPNOTSUPP;
		if (info->gles_head[i] != -1 || info->gles_tail[i] != -1)
			return -EINVAL;
	}

	if (count > HWC_DIRECT_PLANES) {
		layers = memdup_array_user(input, count, sizeof(*layers));
		if (IS_ERR(layers))
			return PTR_ERR(layers);
	} else if (copy_from_user(local, input, count * sizeof(*layers))) {
		return -EFAULT;
	}
	for (i = 0; i < count; i++) {
		struct drm_mtk_layer_config *layer = &layers[i];

		/* Actual framebuffer extents and modifiers are checked at KMS. */
		ret = -EINVAL;
		if (!hwc_in_bounds(layer->src_offset_x, layer->src_width, 4096) ||
		    !hwc_in_bounds(layer->src_offset_y, layer->src_height, 4096) ||
		    !hwc_in_bounds(layer->dst_offset_x, layer->dst_width, 1080) ||
		    !hwc_in_bounds(layer->dst_offset_y, layer->dst_height, 2400) ||
		    layer->compress > 1)
			goto out;

		ret = -EOPNOTSUPP;
		if (layer->secure)
			goto out;
		/* MDP hints force client composition; don't grant hardware caps. */
		if (layer->layer_caps & ~(MTK_LAYERING_OVL_ONLY | MTK_NO_FBDC |
					  MTK_MDP_RSZ_LAYER | MTK_MDP_ROT_LAYER |
					  MTK_MDP_HDR_LAYER))
			goto out;
	}

	/* Never split a pre-existing GLES group or promote it to direct. */
	cpp = head == -1 && count <= HWC_DIRECT_PLANES ? hwc_direct_peak(dev, layers, count) : 0;
	for (i = 0; i < count; i++) {
		struct drm_mtk_layer_config *layer = &layers[i];

		if (!cpp && (layer->layer_caps & MTK_LAYERING_OVL_ONLY)) {
			ret = -EOPNOTSUPP;
			goto out;
		}
		layer->ovl_id = cpp ? i : 0;
		layer->ext_sel_layer = -1;
		layer->clip = 0;
		layer->layer_caps &= MTK_LAYERING_OVL_ONLY | MTK_NO_FBDC;
		if (layer->compress)
			layer->layer_caps |= MTK_NO_FBDC;
	}

	ret = -EFAULT;
	if (copy_to_user(input, layers, count * sizeof(*layers)))
		goto out;

	info->gles_head[0] = cpp ? -1 : 0;
	info->gles_tail[0] = cpp ? -1 : count - 1;
	info->hrt_num = 0; /* HRT level 0, no addon paths */
	info->hrt_weight = HWC_HRT_UNIT * (cpp ? cpp : 4);
	info->hrt_idx = index;
	ret = 0;
out:
	if (layers != local)
		kfree(layers);
	return ret;
}

/* Only the two pointer arrays differ; each layer itself is fixed width. */
struct hwc_layering_info32 {
	compat_uptr_t input_config[3];
	int disp_mode[3];
	int disp_mode_idx[3];
	int layer_num[3];
	int gles_head[3];
	int gles_tail[3];
	int hrt_num;
	int res_idx;
	u32 hrt_weight;
	u32 hrt_idx;
	compat_uptr_t mml_cfg[3];
};

int mtk_hwc_layers(struct drm_device *dev, void *data, u32 index)
{
	struct hwc_layering_info32 *arg = data;
	struct drm_mtk_layering_info info = {};
	int i, ret;

	if (!in_compat_syscall())
		return hwc_primary_layers(dev, data, index);

	for (i = 0; i < 3; i++) {
		if (arg->mml_cfg[i])
			return -EOPNOTSUPP;
		info.input_config[i] = compat_ptr(arg->input_config[i]);
		info.disp_mode[i] = arg->disp_mode[i];
		info.disp_mode_idx[i] = arg->disp_mode_idx[i];
		info.layer_num[i] = arg->layer_num[i];
		info.gles_head[i] = arg->gles_head[i];
		info.gles_tail[i] = arg->gles_tail[i];
	}
	info.res_idx = arg->res_idx;
	info.hrt_weight = arg->hrt_weight;
	info.hrt_idx = arg->hrt_idx;
	ret = hwc_primary_layers(dev, &info, index);
	if (ret)
		return ret;

	/* DRM already owns the outer buffer. Leave all user pointers intact. */
	arg->gles_head[0] = info.gles_head[0];
	arg->gles_tail[0] = info.gles_tail[0];
	arg->hrt_num = info.hrt_num;
	arg->hrt_weight = info.hrt_weight;
	arg->hrt_idx = info.hrt_idx;
	return 0;
}
