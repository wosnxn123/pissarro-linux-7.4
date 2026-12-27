// SPDX-License-Identifier: GPL-2.0-only
/* Exercise the stock HWC ABI against a single-output VKMS card, without libdrm. */
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/sync_file.h>
#include <drm/drm_fourcc.h>
#include <drm/mediatek_drm.h>

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define REQUIRE(test) do { if (!(test)) { \
	fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #test); exit(1); \
} } while (0)
#define DRM(cmd, arg) do { if (ioctl(card, DRM_IOCTL_##cmd, arg) < 0) { \
	perror(#cmd); exit(1); \
} } while (0)

enum { WIDTH = 640, HEIGHT = 480, TIMEOUT_MS = 3000 };
enum { CONNECTOR, CRTC, PRIMARY, OBJECTS };
static int card;
static uint32_t ids[OBJECTS];
static struct drm_mtk_session session = { .type = 1, .mode = MTK_DRM_SESSION_DL };
static struct drm_mode_create_blob mode_blob;

struct frame {
	uint32_t fb, handle;
	struct drm_mtk_gem_submit release;
	struct drm_mtk_fence present, sf;
};

/* Properties are flattened in connector, CRTC, plane order for MODE_ATOMIC. */
enum {
	ROUTE,
	MODE, ACTIVE, PRESENT, SF_PRESENT,
	FB, PIPE, DST_X, DST_Y, DST_W, DST_H, SRC_X, SRC_Y, SRC_W, SRC_H,
	NEXT, ALPHA_CON, PLANE_ALPHA, PROPS
};
static const char *const names[PROPS] = {
	[ROUTE] = "CRTC_ID",
	[MODE] = "MODE_ID", [ACTIVE] = "ACTIVE", [PRESENT] = MTK_DRM_PROP_PRESENT_FENCE,
	[SF_PRESENT] = "SF_PRESENT_FENCE",
	[FB] = "FB_ID", [PIPE] = "CRTC_ID", [DST_X] = "CRTC_X", [DST_Y] = "CRTC_Y",
	[DST_W] = "CRTC_W", [DST_H] = "CRTC_H", [SRC_X] = "SRC_X", [SRC_Y] = "SRC_Y",
	[SRC_W] = "SRC_W", [SRC_H] = "SRC_H", [NEXT] = MTK_DRM_PROP_NEXT_BUFF_IDX,
	[ALPHA_CON] = "PLANE_PROP_ALPHA_CON", [PLANE_ALPHA] = "PLANE_PROP_PLANE_ALPHA",
};
static uint32_t props[PROPS], counts[OBJECTS];

static void properties(unsigned int obj, uint32_t type, unsigned int start, unsigned int end)
{
	uint32_t keys[64];
	uint64_t values[COUNT(keys)];
	struct drm_mode_obj_get_properties q = {
		.obj_id = ids[obj], .obj_type = type, .count_props = COUNT(keys),
		.props_ptr = (uintptr_t)keys, .prop_values_ptr = (uintptr_t)values,
	};
	bool primary = false;

	DRM(MODE_OBJ_GETPROPERTIES, &q);
	REQUIRE(q.count_props <= COUNT(keys));
	for (unsigned int i = 0; i < q.count_props; i++) {
		struct drm_mode_get_property p = { .prop_id = keys[i] };

		DRM(MODE_GETPROPERTY, &p);
		if (!strcmp(p.name, "type"))
			primary = values[i] == 1; /* DRM_PLANE_TYPE_PRIMARY */
		for (unsigned int j = start; j < end; j++)
			if (!strcmp(p.name, names[j]))
				props[j] = p.prop_id;
	}
	REQUIRE(obj != PRIMARY || primary);
	for (unsigned int i = start; i < end; i++) {
		if (!props[i]) {
			fprintf(stderr, "KMS object %u lacks %s\n", ids[obj], names[i]);
			exit(1);
		}
	}
	counts[obj] = end - start;
}

static void discover(void)
{
	struct drm_set_client_cap atomic = { .capability = DRM_CLIENT_CAP_ATOMIC, .value = 1 };
	struct drm_mode_card_res res = {
		.count_connectors = 1, .connector_id_ptr = (uintptr_t)&ids[CONNECTOR],
		.count_crtcs = 1, .crtc_id_ptr = (uintptr_t)&ids[CRTC],
	};
	struct drm_mode_get_plane_res planes = { .count_planes = 1, .plane_id_ptr = (uintptr_t)&ids[PRIMARY] };
	struct drm_mode_get_plane plane = { 0 };
	struct drm_mode_get_connector conn = { 0 };
	struct drm_mode_modeinfo *modes;

	DRM(SET_MASTER, NULL);
	DRM(SET_CLIENT_CAP, &atomic);
	DRM(MODE_GETRESOURCES, &res);
	REQUIRE(res.count_crtcs == 1 && res.count_connectors == 1 && ids[CRTC] && ids[CONNECTOR]);
	DRM(MODE_GETPLANERESOURCES, &planes);
	REQUIRE(planes.count_planes == 1 && ids[PRIMARY]);
	plane.plane_id = ids[PRIMARY];
	DRM(MODE_GETPLANE, &plane);
	REQUIRE(plane.possible_crtcs & 1);
	properties(CONNECTOR, DRM_MODE_OBJECT_CONNECTOR, ROUTE, MODE);
	properties(CRTC, DRM_MODE_OBJECT_CRTC, MODE, FB);
	properties(PRIMARY, DRM_MODE_OBJECT_PLANE, FB, PROPS);

	conn.connector_id = ids[CONNECTOR];
	DRM(MODE_GETCONNECTOR, &conn);
	REQUIRE(conn.connector_type == DRM_MODE_CONNECTOR_VIRTUAL && conn.connection == 1);
	uint32_t capacity = conn.count_modes;
	REQUIRE(capacity);
	modes = calloc(capacity, sizeof(*modes));
	REQUIRE(modes);
	conn.modes_ptr = (uintptr_t)modes;
	conn.count_encoders = conn.count_props = 0;
	DRM(MODE_GETCONNECTOR, &conn);
	REQUIRE(conn.count_modes <= capacity);
	for (unsigned int i = 0; i < conn.count_modes; i++) {
		if (modes[i].hdisplay != WIDTH || modes[i].vdisplay != HEIGHT || modes[i].vrefresh != 60)
			continue;
		mode_blob.data = (uintptr_t)&modes[i];
		mode_blob.length = sizeof(*modes);
		DRM(MODE_CREATEPROPBLOB, &mode_blob);
		break;
	}
	free(modes);
	REQUIRE(mode_blob.blob_id);
}

static void layering(void)
{
	struct drm_mtk_layer_config layers[2];
	struct drm_mtk_layering_info info = {
		.input_config = { layers }, .disp_mode = { MTK_DRM_SESSION_DL },
		.gles_head = { -1, -1, -1 }, .gles_tail = { -1, -1, -1 },
		.layer_num = { -1 },
	};

	for (unsigned int i = 0; i < COUNT(layers); i++)
		layers[i] = (struct drm_mtk_layer_config) {
			.src_fmt = DRM_FORMAT_XRGB8888, .ext_sel_layer = -1,
			.src_width = WIDTH, .src_height = HEIGHT,
			.dst_width = WIDTH, .dst_height = HEIGHT,
		};
	REQUIRE(ioctl(card, DRM_IOCTL_MTK_LAYERING_RULE, &info) < 0);
	info.layer_num[0] = COUNT(layers);
	DRM(MTK_LAYERING_RULE, &info);
	REQUIRE(info.gles_head[0] == 0 && info.gles_tail[0] == 1);
	REQUIRE(info.hrt_idx && info.hrt_weight && !layers[0].ovl_id && !layers[1].ovl_id);
	info.layer_num[0] = 1;
	info.hrt_idx = info.hrt_weight = 0;
	info.gles_head[0] = info.gles_tail[0] = -1;
	layers[0].secure = 1;
	REQUIRE(ioctl(card, DRM_IOCTL_MTK_LAYERING_RULE, &info) < 0);
	layers[0].secure = 0;
	DRM(MTK_LAYERING_RULE, &info);
	REQUIRE(info.gles_head[0] == -1 && info.gles_tail[0] == -1 && !layers[0].ovl_id);
}

static void create_fb(struct frame *frame, uint32_t color)
{
	struct drm_mode_create_dumb dumb = { .width = WIDTH, .height = HEIGHT, .bpp = 32 };
	struct drm_mode_map_dumb map = { 0 };
	struct drm_mode_fb_cmd2 fb = {
		.width = WIDTH, .height = HEIGHT, .pixel_format = DRM_FORMAT_XRGB8888,
	};

	DRM(MODE_CREATE_DUMB, &dumb);
	REQUIRE(dumb.pitch >= WIDTH * 4 && dumb.size >= (uint64_t)dumb.pitch * HEIGHT);
	map.handle = dumb.handle;
	DRM(MODE_MAP_DUMB, &map);
	uint8_t *pixels = mmap(NULL, dumb.size, PROT_READ | PROT_WRITE, MAP_SHARED, card, map.offset);
	REQUIRE(pixels != MAP_FAILED);
	for (unsigned int y = 0; y < HEIGHT; y++) {
		uint32_t *row = (uint32_t *)(pixels + y * dumb.pitch);

		for (unsigned int x = 0; x < WIDTH; x++)
			row[x] = color;
	}
	REQUIRE(!munmap(pixels, dumb.size));
	fb.handles[0] = frame->handle = dumb.handle;
	fb.pitches[0] = dumb.pitch;
	DRM(MODE_ADDFB2, &fb);
	frame->fb = fb.fb_id;
}

static void fence(int fd, int status, uint64_t earliest_ns)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	struct sync_fence_info detail = { 0 };
	struct sync_file_info info = { .num_fences = 1, .sync_fence_info = (uintptr_t)&detail };

	REQUIRE(fd >= 0);
	int ready = poll(&p, 1, status ? TIMEOUT_MS : 0);
	REQUIRE(ioctl(fd, SYNC_IOC_FILE_INFO, &info) == 0);
	if (ready != !!status || (status && !(p.revents & POLLIN)) || info.num_fences != 1 ||
	    info.status != status || detail.status != status || detail.timestamp_ns < earliest_ns) {
		fprintf(stderr, "fence fd=%d poll=%d events=%x status=%d expected=%d time=%llu min=%llu\n",
			fd, ready, p.revents, info.status, status, (unsigned long long)detail.timestamp_ns,
			(unsigned long long)earliest_ns);
		exit(1);
	}
}

static void submit(struct frame *frame, bool prime)
{
	frame->release = (struct drm_mtk_gem_submit) {
		.type = MTK_SUBMIT_IN_FENCE, .session_id = session.session_id, .layer_id = 0,
		.layer_en = 1, .fb_id = frame->fb, .ion_fd = -1, .fence_fd = -1,
	};
	frame->present = (struct drm_mtk_fence) { .crtc_id = ids[CRTC], .fence_fd = -1 };
	frame->sf = frame->present;
	if (prime) {
		struct drm_prime_handle share = { .handle = frame->handle, .flags = DRM_CLOEXEC | DRM_RDWR };

		DRM(PRIME_HANDLE_TO_FD, &share);
		frame->release.ion_fd = share.fd;
		frame->release.fb_id = 0;
	}
	DRM(MTK_GEM_SUBMIT, &frame->release);
	if (prime)
		REQUIRE(!close(frame->release.ion_fd));
	DRM(MTK_CRTC_GETFENCE, &frame->present);
	DRM(MTK_CRTC_GETSFFENCE, &frame->sf);
	REQUIRE(frame->release.index && frame->present.fence_idx && frame->sf.fence_idx);
}

static void pending(const struct frame *frame, const struct frame *old)
{
	fence(frame->release.fence_fd, 0, 0);
	fence(frame->present.fence_fd, 0, 0);
	fence(frame->sf.fence_fd, 0, 0);
	if (old)
		fence(old->release.fence_fd, 0, 0);
}

static void scanout(uint32_t fb)
{
	struct drm_mode_get_plane plane = { .plane_id = ids[PRIMARY] };
	struct drm_mode_crtc crtc = { .crtc_id = ids[CRTC] };

	DRM(MODE_GETPLANE, &plane);
	DRM(MODE_GETCRTC, &crtc);
	REQUIRE(plane.fb_id == fb && plane.crtc_id == (fb ? ids[CRTC] : 0));
	REQUIRE(crtc.fb_id == fb && crtc.mode_valid == (unsigned int)!!fb);
	if (fb)
		REQUIRE(crtc.mode.hdisplay == WIDTH && crtc.mode.vdisplay == HEIGHT && crtc.mode.vrefresh == 60);
}

static void commit(const struct frame *frame, const struct frame *old)
{
	uint64_t values[PROPS] = { [ALPHA_CON] = 1, [PLANE_ALPHA] = 255 };
	struct drm_mode_atomic req = {
		.flags = DRM_MODE_ATOMIC_ALLOW_MODESET, .count_objs = OBJECTS,
		.objs_ptr = (uintptr_t)ids, .count_props_ptr = (uintptr_t)counts,
		.props_ptr = (uintptr_t)props, .prop_values_ptr = (uintptr_t)values,
	};
	struct drm_event_vblank event;
	struct pollfd p = { .fd = card, .events = POLLIN };

	if (!frame) {
		DRM(MODE_ATOMIC, &req);
		scanout(0);
		fence(old->release.fence_fd, 1, 0);
		return;
	}
	values[ROUTE] = values[PIPE] = ids[CRTC];
	values[MODE] = mode_blob.blob_id;
	values[ACTIVE] = 1;
	values[PRESENT] = frame->present.fence_idx;
	values[SF_PRESENT] = frame->sf.fence_idx;
	values[FB] = req.user_data = frame->fb;
	values[DST_W] = WIDTH;
	values[DST_H] = HEIGHT;
	values[SRC_W] = WIDTH << 16;
	values[SRC_H] = HEIGHT << 16;
	values[NEXT] = frame->release.index;
	pending(frame, old);
	if (old) {
		/* Fail after parsing the fence properties; the same indices must remain usable. */
		values[FB] = old->fb;
		REQUIRE(ioctl(card, DRM_IOCTL_MODE_ATOMIC, &req) < 0);
		values[FB] = frame->fb;
		values[SRC_W] = (WIDTH + 1) << 16;
		REQUIRE(ioctl(card, DRM_IOCTL_MODE_ATOMIC, &req) < 0);
		values[SRC_W] = WIDTH << 16;
		scanout(old->fb);
		pending(frame, old);
	}
	req.flags |= DRM_MODE_ATOMIC_TEST_ONLY;
	DRM(MODE_ATOMIC, &req);
	pending(frame, old);
	if (old)
		scanout(old->fb);

	req.flags = DRM_MODE_ATOMIC_ALLOW_MODESET | DRM_MODE_PAGE_FLIP_EVENT;
	DRM(MODE_ATOMIC, &req);
	REQUIRE(poll(&p, 1, TIMEOUT_MS) == 1 && (p.revents & POLLIN));
	REQUIRE(read(card, &event, sizeof(event)) == (ssize_t)sizeof(event));
	REQUIRE(event.base.type == DRM_EVENT_FLIP_COMPLETE && event.base.length == sizeof(event));
	REQUIRE(event.crtc_id == ids[CRTC] && event.user_data == frame->fb);
	uint64_t flip_ns = event.tv_sec * 1000000000ULL + event.tv_usec * 1000ULL;
	scanout(frame->fb);
	fence(frame->present.fence_fd, 1, flip_ns);
	fence(frame->sf.fence_fd, 1, flip_ns);
	if (old)
		fence(old->release.fence_fd, 1, flip_ns);
	fence(frame->release.fence_fd, 0, 0);
}

int main(void)
{
	struct frame frames[2] = { 0 };
	struct mtk_drm_disp_caps_info caps = { 0 };
	struct drm_mtk_session_info info = { 0 };
	struct drm_mtk_fence missing = { .crtc_id = UINT32_MAX, .fence_fd = -1 };
	struct drm_mtk_fence abandoned = { .fence_fd = -1 };

	card = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	REQUIRE(card >= 0);
	discover();
	DRM(MTK_SESSION_CREATE, &session);
	REQUIRE(session.session_id == 0x10000);
	DRM(MTK_GET_DISPLAY_CAPS, &caps);
	REQUIRE(caps.disp_feature_flag & DRM_DISP_FEATURE_SF_PRESENT_FENCE);
	REQUIRE(ioctl(card, DRM_IOCTL_MTK_CRTC_GETFENCE, &missing) < 0);
	REQUIRE(ioctl(card, DRM_IOCTL_MTK_CRTC_GETSFFENCE, &missing) < 0);
	layering();
	create_fb(&frames[0], 0x00ff0000);
	create_fb(&frames[1], 0x000000ff);
	REQUIRE(frames[0].fb != frames[1].fb && frames[0].handle != frames[1].handle);
	submit(&frames[0], false);
	commit(&frames[0], NULL);
	info.session_id = session.session_id;
	DRM(MTK_GET_SESSION_INFO, &info);
	REQUIRE(info.vsyncFPS == 60 * 100);
	struct drm_mtk_gem_submit bad = frames[0].release;
	bad.session_id++;
	bad.index = 0;
	bad.fence_fd = -1;
	bad.fb_id = frames[1].fb;
	REQUIRE(ioctl(card, DRM_IOCTL_MTK_GEM_SUBMIT, &bad) < 0);
	submit(&frames[1], true);
	commit(&frames[1], &frames[0]);
	commit(NULL, &frames[1]);

	abandoned.crtc_id = ids[CRTC];
	DRM(MTK_CRTC_GETFENCE, &abandoned);
	fence(abandoned.fence_fd, 0, 0);
	DRM(MTK_SESSION_DESTROY, &session);
	fence(abandoned.fence_fd, -ECANCELED, 0);
	REQUIRE(!close(abandoned.fence_fd));
	for (unsigned int i = 0; i < COUNT(frames); i++) {
		struct drm_mode_destroy_dumb dumb = { .handle = frames[i].handle };

		REQUIRE(!close(frames[i].release.fence_fd));
		REQUIRE(!close(frames[i].present.fence_fd));
		REQUIRE(!close(frames[i].sf.fence_fd));
		DRM(MODE_RMFB, &frames[i].fb);
		DRM(MODE_DESTROY_DUMB, &dumb);
	}
	struct drm_mode_destroy_blob blob = { .blob_id = mode_blob.blob_id };
	DRM(MODE_DESTROYPROPBLOB, &blob);
	DRM(DROP_MASTER, NULL);
	REQUIRE(!close(card));
	printf("%zu-bit: MTK HWC session, GLES fallback, VKMS flips and sync_file retirement passed\n",
	       sizeof(void *) * 8);
	return 0;
}
