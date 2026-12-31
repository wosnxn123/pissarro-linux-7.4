/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MTK_HWC_H
#define MTK_HWC_H

#include <drm/drm_ioctl.h>

struct drm_crtc;
struct drm_crtc_state;
struct drm_plane;
struct drm_plane_state;
struct drm_property;
struct drm_atomic_commit;

/* Values are part of the driver's duplicated atomic state. Indices are
 * transactions, not persistent requests: don't replay them on a modeset.
 */
struct mtk_hwc_props {
	u32 value[8];
	u32 changed;
};

struct mtk_hwc_access {
	struct mtk_hwc_props *(*crtc)(struct drm_crtc_state *state);
	struct mtk_hwc_props *(*plane)(struct drm_plane_state *state);
};

int mtk_hwc_layers(struct drm_device *dev, void *data, u32 index);
int mtk_hwc_attach(struct drm_device *dev, const struct mtk_hwc_access *access, bool k16);
int mtk_hwc_check(struct drm_device *dev, struct drm_atomic_commit *commit);
void mtk_hwc_drop(struct drm_device *dev, struct drm_file *file);
int mtk_hwc_crtc_set(struct drm_crtc *crtc, struct drm_crtc_state *state,
		     struct drm_property *prop, u64 value);
int mtk_hwc_crtc_get(struct drm_crtc *crtc, const struct drm_crtc_state *state,
		     struct drm_property *prop, u64 *value);
int mtk_hwc_plane_set(struct drm_plane *plane, struct drm_plane_state *state,
		      struct drm_property *prop, u64 value);
int mtk_hwc_plane_get(struct drm_plane *plane, const struct drm_plane_state *state,
		      struct drm_property *prop, u64 *value);

#if IS_ENABLED(CONFIG_DRM_MEDIATEK_PISSARRO_HWC)
/* The last implemented command is GET_PQ_CAPS. Unimplemented entries have
 * no handler; in particular no legacy debug / register access is exported.
 */
extern const struct drm_ioctl_desc mtk_hwc_ioctls[0x55];
#define MTK_HWC_DRIVER_OPS \
	.ioctls = mtk_hwc_ioctls, .num_ioctls = ARRAY_SIZE(mtk_hwc_ioctls), \
	.master_drop = mtk_hwc_drop,
#define MTK_HWC_CRTC_OPS \
	.atomic_set_property = mtk_hwc_crtc_set, .atomic_get_property = mtk_hwc_crtc_get,
#define MTK_HWC_PLANE_OPS \
	.atomic_set_property = mtk_hwc_plane_set, .atomic_get_property = mtk_hwc_plane_get,
#else
#define MTK_HWC_DRIVER_OPS
#define MTK_HWC_CRTC_OPS
#define MTK_HWC_PLANE_OPS
#endif
#endif
