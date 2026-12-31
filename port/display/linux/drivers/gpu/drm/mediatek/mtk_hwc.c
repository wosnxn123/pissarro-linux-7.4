// SPDX-License-Identifier: GPL-2.0-only
/* Xiaomi MT6877 primary display ABI. Drive the same atomic KMS pipeline as
 * normal DRM clients. No register access, trusted handles or writeback.
 */
#include <linux/dma-buf.h>
#include <linux/dma-fence.h>
#include <linux/file.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/sync_file.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_blend.h>
#include <drm/drm_crtc.h>
#include <drm/drm_device.h>
#include <drm/drm_file.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_plane.h>
#include <drm/drm_property.h>
#include <uapi/drm/mediatek_drm.h>

#include "mtk_hwc.h"
#include "../panel/k16-modes.h"

#define PRIMARY_SESSION BIT(16)
#define MAX_LAYERS 4
#define MAX_POINTS 64

enum { PRESENT = MAX_LAYERS, SF_PRESENT, TIMELINES };
enum { C_PRESENT, C_SF_PRESENT, C_HRT, C_LAYERS, C_SEQ, C_MODE, C_COUNT };
enum { P_NEXT, P_ALPHA_EN, P_ALPHA, P_DATASPACE, P_VPITCH, P_COUNT };

struct hwc_property {
	const char *name;
	u32 max;
	u32 initial;
};

static const struct hwc_property crtc_props[C_COUNT] = {
	[C_PRESENT] = { MTK_DRM_PROP_PRESENT_FENCE, U32_MAX },
	[C_SF_PRESENT] = { "SF_PRESENT_FENCE", U32_MAX },
	[C_HRT] = { MTK_DRM_PROP_OVERLAP_LAYER_NUM, U32_MAX },
	[C_LAYERS] = { "LAYERING_IDX", U32_MAX },
	[C_SEQ] = { MTK_DRM_PROP_OVL_DSI_SEQ, U32_MAX },
	[C_MODE] = { "DISP_MODE_IDX", 1 },
};

static const struct hwc_property plane_props[P_COUNT] = {
	[P_NEXT] = { MTK_DRM_PROP_NEXT_BUFF_IDX, U32_MAX },
	[P_ALPHA_EN] = { "PLANE_PROP_ALPHA_CON", 1, 1 },
	[P_ALPHA] = { "PLANE_PROP_PLANE_ALPHA", 255, 255 },
	[P_DATASPACE] = { "DATASPACE", INT_MAX },
	[P_VPITCH] = { "VPITCH", U32_MAX },
};

struct hwc_point {
	struct dma_fence fence;
	struct list_head link;
	struct dma_buf *buf;
	struct drm_framebuffer *fb;
};

struct hwc_queue {
	struct list_head pending;
	u64 issued;
	unsigned int count;
	/* The previously latched layer remains owned by scanout until replaced. */
	struct list_head held;
};

struct mtk_hwc {
	struct drm_mode_config_helper_funcs helpers;
	void (*tail)(struct drm_atomic_commit *commit);
	const struct mtk_hwc_access *state;
	struct drm_crtc *primary;
	struct drm_property *cp[C_COUNT], *pp[P_COUNT];
	struct mutex lock;
	struct drm_file *owner;
	struct hwc_queue queue[TIMELINES];
	u64 context;
	u32 layer_index;
	bool k16;
};

static void hwc_tail(struct drm_atomic_commit *commit);

static struct mtk_hwc *hwc_device(struct drm_device *dev)
{
	const struct drm_mode_config_helper_funcs *h = dev->mode_config.helper_private;

	if (!h || h->atomic_commit_tail != hwc_tail)
		return NULL;
	return container_of(h, struct mtk_hwc, helpers);
}

static const char *hwc_driver_name(struct dma_fence *fence)
{
	return "mediatek";
}

static const char *hwc_timeline_name(struct dma_fence *fence)
{
	struct hwc_point *point = container_of(fence, struct hwc_point, fence);

	return point->buf || point->fb ? "mt6877-release" : "mt6877-present";
}

static const struct dma_fence_ops hwc_fence_ops = {
	.get_driver_name = hwc_driver_name,
	.get_timeline_name = hwc_timeline_name,
};

/* No fence callback or final GEM/dma-buf release runs under the queue lock. */
static void finish_points(struct list_head *points, int error)
{
	struct hwc_point *p, *next;

	list_for_each_entry_safe(p, next, points, link) {
		list_del(&p->link);
		if (error)
			dma_fence_set_error(&p->fence, error);
		dma_fence_signal(&p->fence);
		if (p->buf)
			dma_buf_put(p->buf);
		if (p->fb)
			drm_framebuffer_put(p->fb);
		dma_fence_put(&p->fence);
	}
}

static int end_session(struct mtk_hwc *hwc, struct drm_file *file)
{
	LIST_HEAD(cancel);
	unsigned int i;

	mutex_lock(&hwc->lock);
	if (hwc->owner != file) {
		mutex_unlock(&hwc->lock);
		return -ENOENT;
	}
	hwc->owner = NULL;
	for (i = 0; i < TIMELINES; i++) {
		struct hwc_queue *q = &hwc->queue[i];

		list_splice_tail_init(&q->held, &cancel);
		list_splice_tail_init(&q->pending, &cancel);
		q->count = 0;
	}
	mutex_unlock(&hwc->lock);
	finish_points(&cancel, -ECANCELED);
	return 0;
}

void mtk_hwc_drop(struct drm_device *dev, struct drm_file *file)
{
	struct mtk_hwc *hwc = hwc_device(dev);

	if (hwc)
		end_session(hwc, file);
}
EXPORT_SYMBOL_GPL(mtk_hwc_drop);

static int create_session(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct drm_mtk_session *s = data;
	struct mtk_hwc *hwc = hwc_device(dev);

	if (!hwc || s->type != 1 || s->device_id || s->mode > MTK_DRM_SESSION_DL)
		return -EOPNOTSUPP;
	/* A leased connector is not the Android primary display master. */
	guard(mutex)(&dev->master_mutex);
	if (!file->is_master || !dev->master || dev->master != file->master)
		return -EACCES;
	guard(mutex)(&hwc->lock);
	if (hwc->owner && hwc->owner != file)
		return -EBUSY;
	hwc->owner = file;
	s->session_id = PRIMARY_SESSION;
	return 0;
}

static int destroy_session(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct drm_mtk_session *s = data;
	struct mtk_hwc *hwc = hwc_device(dev);

	if (!hwc || s->session_id != PRIMARY_SESSION)
		return -EINVAL;
	return end_session(hwc, file);
}

static int session_info(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct drm_mtk_session_info *info = data;
	struct mtk_hwc *hwc = hwc_device(dev);
	struct drm_crtc *crtc;
	int ret;

	if (!hwc || info->session_id != PRIMARY_SESSION)
		return -EINVAL;
	crtc = hwc->primary;
	ret = drm_modeset_lock(&crtc->mutex, NULL);
	if (ret)
		return ret;
	info->vsyncFPS = drm_mode_vrefresh(&crtc->state->mode) * 100;
	drm_modeset_unlock(&crtc->mutex);
	if (!info->vsyncFPS && hwc->k16)
		info->vsyncFPS = drm_mode_vrefresh(&k16_mode_60) * 100;
	info->physicalWidthUm = hwc->k16 ? 69500 : 0;
	info->physicalHeightUm = hwc->k16 ? 154600 : 0;
	return 0;
}

static int display_caps(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct mtk_drm_disp_caps_info *caps = data;
	struct mtk_hwc *hwc = hwc_device(dev);

	if (!hwc)
		return -EOPNOTSUPP;
	*caps = (struct mtk_drm_disp_caps_info) {
		.hw_ver = hwc->k16 ? MMSYS_MT6877 : 0,
		.disp_feature_flag = DRM_DISP_FEATURE_HRT | DRM_DISP_FEATURE_SF_PRESENT_FENCE |
				     DRM_DISP_FEATURE_FORCE_DISABLE_AOD,
		.lcm_color_mode = hwc->k16 ? 9 : 0, /* DISPLAY_P3 */
	};
	return 0;
}

static int pq_caps(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct mtk_drm_pq_caps_info *caps = data;
	struct mtk_hwc *hwc = hwc_device(dev);

	if (!hwc)
		return -EOPNOTSUPP;
	/* One active CCORR, signed 2.11 coefficients. No vendor PQ register IO. */
	*caps = (struct mtk_drm_pq_caps_info){};
	if (hwc->k16) {
		caps->ccorr_caps.ccorr_bit = 13;
		caps->ccorr_caps.ccorr_number = 1;
	}
	return 0;
}

static int layering(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct mtk_hwc *hwc = hwc_device(dev);
	u32 index;

	if (!hwc)
		return -EOPNOTSUPP;
	mutex_lock(&hwc->lock);
	if (!++hwc->layer_index)
		hwc->layer_index++;
	index = hwc->layer_index;
	mutex_unlock(&hwc->lock);
	return mtk_hwc_layers(dev, data, index);
}

/* Transfer one reference to the timeline and one to the returned sync_file.
 * Indices are never reset on master changes (late flips can still drain).
 */
static int export_point(struct mtk_hwc *hwc, struct drm_file *file, unsigned int slot,
			struct dma_buf *buf, struct drm_framebuffer *fb, u32 *index, s32 *out)
{
	struct hwc_queue *q = &hwc->queue[slot];
	struct hwc_point *p;
	struct sync_file *sync;
	int fd;

	guard(mutex)(&hwc->lock);
	if (hwc->owner != file)
		return -ENOENT;
	if (q->count >= MAX_POINTS)
		return -EBUSY;
	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0)
		return fd;
	p = kzalloc_obj(*p);
	if (!p) {
		put_unused_fd(fd);
		return -ENOMEM;
	}
	p->buf = buf;
	p->fb = fb;
	do {
		q->issued++;
	} while (!(u32)q->issued || (u32)q->issued == U32_MAX);
	dma_fence_init64(&p->fence, &hwc_fence_ops, NULL, hwc->context + slot, q->issued);
	sync = sync_file_create(&p->fence);
	if (!sync) {
		put_unused_fd(fd);
		dma_fence_put(&p->fence);
		return -ENOMEM;
	}
	list_add_tail(&p->link, &q->pending);
	q->count++;
	*index = (u32)q->issued;
	*out = fd;
	fd_install(fd, sync->file);
	return 0;
}

static int submit(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct drm_mtk_gem_submit *s = data;
	struct mtk_hwc *hwc = hwc_device(dev);
	struct drm_framebuffer *fb = NULL;
	struct dma_buf *buf = NULL;
	int ret;

	if (!hwc || s->session_id != PRIMARY_SESSION || s->layer_id >= dev->mode_config.num_total_plane ||
	    s->layer_en > 1)
		return -EINVAL;
	if (s->type != MTK_SUBMIT_IN_FENCE && s->type != MTK_SUBMIT_NO_IMPLICIT)
		return -EOPNOTSUPP;
	s->interface_index = 0;
	s->interface_fence_fd = -1;
	s->index = 0;
	s->fence_fd = -1;
	if (!s->layer_en)
		return 0;
	/* HWC can submit the ION fd before ADDFB2 has allocated its KMS id. */
	if (s->ion_fd >= 0) {
		buf = dma_buf_get(s->ion_fd);
		if (IS_ERR(buf))
			return PTR_ERR(buf);
	} else {
		fb = drm_framebuffer_lookup(dev, file, s->fb_id);
		if (!fb)
			return -ENOENT;
	}
	ret = export_point(hwc, file, s->layer_id, buf, fb, &s->index, &s->fence_fd);
	if (ret && buf)
		dma_buf_put(buf);
	if (ret && fb)
		drm_framebuffer_put(fb);
	return ret;
}

static int present(struct drm_device *dev, void *data, struct drm_file *file, unsigned int slot)
{
	struct drm_mtk_fence *f = data;
	struct mtk_hwc *hwc = hwc_device(dev);

	if (!hwc || drm_crtc_find(dev, file, f->crtc_id) != hwc->primary)
		return -ENOENT;
	return export_point(hwc, file, slot, NULL, NULL, &f->fence_idx, &f->fence_fd);
}

static int get_fence(struct drm_device *dev, void *data, struct drm_file *file)
{
	return present(dev, data, file, PRESENT);
}

static int get_sf_fence(struct drm_device *dev, void *data, struct drm_file *file)
{
	return present(dev, data, file, SF_PRESENT);
}

const struct drm_ioctl_desc mtk_hwc_ioctls[] = {
	DRM_IOCTL_DEF_DRV(MTK_SESSION_CREATE, create_session, DRM_MASTER),
	DRM_IOCTL_DEF_DRV(MTK_SESSION_DESTROY, destroy_session, DRM_MASTER),
	DRM_IOCTL_DEF_DRV(MTK_GET_SESSION_INFO, session_info, DRM_MASTER),
	DRM_IOCTL_DEF_DRV(MTK_GET_DISPLAY_CAPS, display_caps, DRM_MASTER),
	DRM_IOCTL_DEF_DRV(MTK_GET_PQ_CAPS, pq_caps, DRM_MASTER),
	DRM_IOCTL_DEF_DRV(MTK_LAYERING_RULE, layering, DRM_MASTER),
	DRM_IOCTL_DEF_DRV(MTK_GEM_SUBMIT, submit, DRM_MASTER),
	DRM_IOCTL_DEF_DRV(MTK_CRTC_GETFENCE, get_fence, DRM_MASTER),
	DRM_IOCTL_DEF_DRV(MTK_CRTC_GETSFFENCE, get_sf_fence, DRM_MASTER),
};
EXPORT_SYMBOL_GPL(mtk_hwc_ioctls);

static int property_index(struct drm_property *const *props, int count,
			  struct drm_property *prop)
{
	int i;

	for (i = 0; i < count; ++i)
		if (props[i] == prop)
			return i;
	return -EINVAL;
}

int mtk_hwc_crtc_set(struct drm_crtc *crtc, struct drm_crtc_state *state,
		     struct drm_property *prop, u64 value)
{
	struct mtk_hwc *hwc = hwc_device(crtc->dev);
	struct mtk_hwc_props *values;
	int i;

	if (!hwc)
		return -EINVAL;
	i = property_index(hwc->cp, C_COUNT, prop);
	if (i < 0)
		return i;
	values = hwc->state->crtc(state);
	values->value[i] = value;
	values->changed |= BIT(i);
	return 0;
}
EXPORT_SYMBOL_GPL(mtk_hwc_crtc_set);

int mtk_hwc_crtc_get(struct drm_crtc *crtc, const struct drm_crtc_state *state,
		     struct drm_property *prop, u64 *value)
{
	struct mtk_hwc *hwc = hwc_device(crtc->dev);
	int i;

	if (!hwc)
		return -EINVAL;
	i = property_index(hwc->cp, C_COUNT, prop);
	if (i < 0)
		return i;
	*value = hwc->state->crtc((struct drm_crtc_state *)state)->value[i];
	return 0;
}
EXPORT_SYMBOL_GPL(mtk_hwc_crtc_get);

int mtk_hwc_plane_set(struct drm_plane *plane, struct drm_plane_state *state,
		      struct drm_property *prop, u64 value)
{
	struct mtk_hwc *hwc = hwc_device(plane->dev);
	struct mtk_hwc_props *values;
	int i;

	if (!hwc)
		return -EINVAL;
	i = property_index(hwc->pp, P_COUNT, prop);
	if (i < 0)
		return i;
	values = hwc->state->plane(state);
	values->value[i] = value;
	values->changed |= BIT(i);
	if (i == P_ALPHA)
		state->alpha = value * 257;
	if (i == P_ALPHA_EN)
		state->pixel_blend_mode = value ? DRM_MODE_BLEND_PREMULTI : DRM_MODE_BLEND_PIXEL_NONE;
	return 0;
}
EXPORT_SYMBOL_GPL(mtk_hwc_plane_set);

int mtk_hwc_plane_get(struct drm_plane *plane, const struct drm_plane_state *state,
		      struct drm_property *prop, u64 *value)
{
	struct mtk_hwc *hwc = hwc_device(plane->dev);
	int i;

	if (!hwc)
		return -EINVAL;
	i = property_index(hwc->pp, P_COUNT, prop);
	if (i < 0)
		return i;
	if (i == P_ALPHA)
		*value = state->alpha >> 8;
	else if (i == P_ALPHA_EN)
		*value = state->pixel_blend_mode != DRM_MODE_BLEND_PIXEL_NONE;
	else
		*value = hwc->state->plane((struct drm_plane_state *)state)->value[i];
	return 0;
}
EXPORT_SYMBOL_GPL(mtk_hwc_plane_get);

static u32 point_index(const struct mtk_hwc_props *props, unsigned int id)
{
	if (!(props->changed & BIT(id)) || props->value[id] == U32_MAX)
		return 0;
	return props->value[id];
}

static struct hwc_point *lookup(struct hwc_queue *q, u32 index)
{
	struct hwc_point *p;

	if (!index)
		return NULL;
	list_for_each_entry(p, &q->pending, link)
		if ((u32)p->fence.seqno == index)
			return p;
	return NULL;
}

static bool matches(struct hwc_point *p, struct drm_framebuffer *fb)
{
	struct drm_gem_object *obj = drm_gem_fb_get_obj(fb, 0);

	if (p->fb)
		return drm_gem_fb_get_obj(p->fb, 0) == obj;
	if (!obj)
		return false;
	if (obj->import_attach)
		return obj->import_attach->dmabuf == p->buf;
	/* PRIME exports imported back into the same device can be native GEM. */
	guard(mutex)(&fb->dev->object_name_lock);
	return obj->dma_buf == p->buf;
}

static int select_mode(struct drm_crtc_state *state, struct mtk_hwc_props *props)
{
	struct drm_display_mode mode;

	if (!state->active)
		return 0;
	if (!(props->changed & BIT(C_MODE))) {
		props->value[C_MODE] = drm_mode_equal(&state->mode, &k16_mode_120);
		return 0;
	}
	mode = props->value[C_MODE] ? k16_mode_120 : k16_mode_60;
	if (drm_mode_equal(&state->mode, &mode))
		return 0;
	/* Never retime DSI behind KMS's back or bypass ALLOW_MODESET. */
	if (!state->state->allow_modeset)
		return -EINVAL;
	drm_mode_set_name(&mode);
	mode.type = DRM_MODE_TYPE_DRIVER;
	return drm_atomic_set_mode_for_crtc(state, &mode);
}

/* Check the actual framebuffer behind each index. TEST_ONLY and failed
 * requests must leave every point queued for a later commit.
 */
int mtk_hwc_check(struct drm_device *dev, struct drm_atomic_commit *commit)
{
	struct mtk_hwc *hwc = hwc_device(dev);
	struct drm_plane_state *ps;
	struct drm_crtc_state *cs;
	struct drm_plane *plane;
	u32 touched = 0;
	int i, ret;

	if (!hwc)
		return drm_atomic_helper_check(dev, commit);
	for_each_new_plane_in_state(commit, plane, ps, i) {
		struct mtk_hwc_props *props = hwc->state->plane(ps);
		u32 idx = point_index(props, P_NEXT);
		struct hwc_point *p;

		touched |= drm_plane_mask(plane);
		if (!idx || !ps->fb)
			continue;
		if (ps->crtc != hwc->primary || ps->fb->modifier != DRM_FORMAT_MOD_LINEAR)
			return -EINVAL;
		cs = drm_atomic_get_crtc_state(commit, ps->crtc);
		if (IS_ERR(cs))
			return PTR_ERR(cs);
		guard(mutex)(&hwc->lock);
		p = lookup(&hwc->queue[i], idx);
		if (!p || !matches(p, ps->fb))
			return -EINVAL;
	}
	cs = drm_atomic_get_new_crtc_state(commit, hwc->primary);
	if (cs) {
		struct mtk_hwc_props *props = hwc->state->crtc(cs);
		u32 present_idx = point_index(props, C_PRESENT);
		u32 sf_idx = point_index(props, C_SF_PRESENT);

		/* A partial commit may leave the same DMA buffer on another
		 * plane. Snapshot that plane under KMS locks, not in the tail.
		 */
		if (cs->active && (cs->plane_mask & ~touched)) {
			ret = drm_atomic_add_affected_planes(commit, hwc->primary);
			if (ret)
				return ret;
		}
		if (hwc->k16) {
			ret = select_mode(cs, props);
			if (ret)
				return ret;
		}
		guard(mutex)(&hwc->lock);
		if ((present_idx && !lookup(&hwc->queue[PRESENT], present_idx)) ||
		    (sf_idx && !lookup(&hwc->queue[SF_PRESENT], sf_idx)))
			return -EINVAL;
	}
	return drm_atomic_helper_check(dev, commit);
}
EXPORT_SYMBOL_GPL(mtk_hwc_check);

static bool scanned_out(struct hwc_point *p, struct drm_atomic_commit *active)
{
	struct drm_plane_state *ps;
	struct drm_plane *plane;
	int i;

	if (!active)
		return false;
	for_each_new_plane_in_state(active, plane, ps, i)
		if (ps->fb && matches(p, ps->fb))
			return true;
	return false;
}

/* Move only points covered by this flip. A newer submit may already be in
 * the queue. Multiple submissions of the same scanned buffer stay held.
 */
static void collect(struct hwc_queue *q, struct list_head *done, u32 idx,
		    struct drm_atomic_commit *active)
{
	struct hwc_point *target = lookup(q, idx), *p, *next;

	list_for_each_entry_safe(p, next, &q->held, link) {
		if (scanned_out(p, active))
			continue;
		list_move_tail(&p->link, done);
		q->count--;
	}
	if (!target)
		return;
	list_for_each_entry_safe(p, next, &q->pending, link) {
		if (scanned_out(p, active)) {
			list_move_tail(&p->link, &q->held);
		} else {
			list_move_tail(&p->link, done);
			q->count--;
		}
		if (p == target)
			break;
	}
}

static void hwc_tail(struct drm_atomic_commit *commit)
{
	struct mtk_hwc *hwc = hwc_device(commit->dev);
	struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(commit, hwc->primary);
	struct drm_crtc_commit *flip = commit->crtcs[0].commit;
	LIST_HEAD(done);
	int i;

	/* The backend calls commit_hw_done: new states cannot be read after
	 * that. The CRTC commit reference, in contrast, is owned by commit.
	 */
	if (cs && flip) {
		struct mtk_hwc_props *props = hwc->state->crtc(cs);

		guard(mutex)(&hwc->lock);
		collect(&hwc->queue[PRESENT], &done, point_index(props, C_PRESENT), NULL);
		collect(&hwc->queue[SF_PRESENT], &done, point_index(props, C_SF_PRESENT), NULL);
		/* A buffer can outlive its original plane. Revisit even disabled
		 * queues until the final reader drops it on a completed flip.
		 */
		for (i = 0; i < commit->dev->mode_config.num_total_plane; ++i) {
			struct drm_plane_state *ps = commit->planes[i].new_state;
			u32 idx = cs->active && ps ? point_index(hwc->state->plane(ps), P_NEXT) : 0;

			collect(&hwc->queue[i], &done, idx, cs->active ? commit : NULL);
		}
	}
	hwc->tail(commit);
	if (!list_empty(&done)) {
		/* A vblank wait alone is not evidence that this flip completed. */
		if (wait_for_completion_timeout(&flip->flip_done, HZ))
			finish_points(&done, 0);
		else
			finish_points(&done, -ETIME);
	}
}

int mtk_hwc_attach(struct drm_device *dev, const struct mtk_hwc_access *access, bool k16)
{
	struct drm_mode_config *config = &dev->mode_config;
	struct mtk_hwc *hwc;
	struct drm_plane *plane;
	int i, ret;

	if (config->num_crtc != 1 || config->num_total_plane > MAX_LAYERS)
		return -EINVAL;
	hwc = drmm_kzalloc(dev, sizeof(*hwc), GFP_KERNEL);
	if (!hwc)
		return -ENOMEM;
	ret = drmm_mutex_init(dev, &hwc->lock);
	if (ret)
		return ret;
	hwc->primary = drm_crtc_from_index(dev, 0);
	hwc->state = access;
	hwc->k16 = k16;
	hwc->context = dma_fence_context_alloc(TIMELINES);
	for (i = 0; i < TIMELINES; ++i) {
		INIT_LIST_HEAD(&hwc->queue[i].pending);
		INIT_LIST_HEAD(&hwc->queue[i].held);
	}
	for (i = 0; i < C_COUNT; ++i) {
		const struct hwc_property *prop = &crtc_props[i];

		if (!k16 && i == C_MODE)
			continue;
		hwc->cp[i] = drm_property_create_range(dev, DRM_MODE_PROP_ATOMIC,
						       prop->name, 0, prop->max);
		if (!hwc->cp[i])
			return -ENOMEM;
		drm_object_attach_property(&hwc->primary->base, hwc->cp[i], prop->initial);
	}
	for (i = 0; i < P_COUNT; ++i) {
		const struct hwc_property *prop = &plane_props[i];

		hwc->pp[i] = drm_property_create_range(dev, DRM_MODE_PROP_ATOMIC,
						       prop->name, 0, prop->max);
		if (!hwc->pp[i])
			return -ENOMEM;
		drm_for_each_plane(plane, dev)
			drm_object_attach_property(&plane->base, hwc->pp[i], prop->initial);
	}
	hwc->tail = config->helper_private->atomic_commit_tail;
	hwc->helpers.atomic_commit_tail = hwc_tail;
	config->helper_private = &hwc->helpers;
	return 0;
}
EXPORT_SYMBOL_GPL(mtk_hwc_attach);

MODULE_IMPORT_NS("DMA_BUF");
