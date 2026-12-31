// SPDX-License-Identifier: GPL-2.0-only
/* Exercise the stock HWC ABI on one VKMS CRTC. Writeback is a guest-only pixel oracle. */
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
enum { CONNECTOR, CRTC, PRIMARY, WRITEBACK, OBJECTS };
static int card;
static uint32_t ids[OBJECTS], plane_ids[4];
static struct drm_mtk_session session = { .type = 1, .mode = MTK_DRM_SESSION_DL };
static struct drm_mode_create_blob mode_blob;

struct frame {
	uint32_t fb, handle, pitch;
	struct drm_mtk_gem_submit release;
	struct drm_mtk_fence present, sf;
};

/* Properties are flattened in connector, CRTC, plane order for MODE_ATOMIC. */
enum {
	ROUTE,
	MODE, ACTIVE, PRESENT, SF_PRESENT,
	FB, PIPE, DST_X, DST_Y, DST_W, DST_H, SRC_X, SRC_Y, SRC_W, SRC_H,
	NEXT, ALPHA_CON, PLANE_ALPHA, WB_CRTC, WB_FB, WB_FENCE, PROPS
};
static const char *const names[PROPS] = {
	[ROUTE] = "CRTC_ID",
	[MODE] = "MODE_ID", [ACTIVE] = "ACTIVE", [PRESENT] = MTK_DRM_PROP_PRESENT_FENCE,
	[SF_PRESENT] = "SF_PRESENT_FENCE",
	[FB] = "FB_ID", [PIPE] = "CRTC_ID", [DST_X] = "CRTC_X", [DST_Y] = "CRTC_Y",
	[DST_W] = "CRTC_W", [DST_H] = "CRTC_H", [SRC_X] = "SRC_X", [SRC_Y] = "SRC_Y",
	[SRC_W] = "SRC_W", [SRC_H] = "SRC_H", [NEXT] = MTK_DRM_PROP_NEXT_BUFF_IDX,
	[ALPHA_CON] = "PLANE_PROP_ALPHA_CON", [PLANE_ALPHA] = "PLANE_PROP_PLANE_ALPHA",
	[WB_CRTC] = "CRTC_ID", [WB_FB] = "WRITEBACK_FB_ID", [WB_FENCE] = "WRITEBACK_OUT_FENCE_PTR",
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
	struct drm_mode_get_plane_res planes = {
		.count_planes = COUNT(plane_ids), .plane_id_ptr = (uintptr_t)plane_ids,
	};
	struct drm_mode_get_plane plane = { 0 };
	struct drm_mode_get_connector conn = { 0 };
	struct drm_mode_modeinfo *modes;

	DRM(SET_MASTER, NULL);
	DRM(SET_CLIENT_CAP, &atomic);
	DRM(MODE_GETRESOURCES, &res);
	REQUIRE(res.count_crtcs == 1 && res.count_connectors == 1 && ids[CRTC] && ids[CONNECTOR]);
	DRM(MODE_GETPLANERESOURCES, &planes);
	REQUIRE(planes.count_planes == COUNT(plane_ids));
	ids[PRIMARY] = plane_ids[0];
	plane.plane_id = ids[PRIMARY];
	DRM(MODE_GETPLANE, &plane);
	REQUIRE(plane.possible_crtcs & 1);
	properties(CONNECTOR, DRM_MODE_OBJECT_CONNECTOR, ROUTE, MODE);
	properties(CRTC, DRM_MODE_OBJECT_CRTC, MODE, FB);
	properties(PRIMARY, DRM_MODE_OBJECT_PLANE, FB, WB_CRTC);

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

	/* Android sees only the virtual display until writeback is explicitly enabled. */
	uint32_t connectors[2];
	atomic.capability = DRM_CLIENT_CAP_WRITEBACK_CONNECTORS;
	DRM(SET_CLIENT_CAP, &atomic);
	res = (struct drm_mode_card_res) {
		.count_connectors = COUNT(connectors), .connector_id_ptr = (uintptr_t)connectors,
	};
	DRM(MODE_GETRESOURCES, &res);
	REQUIRE(res.count_connectors == COUNT(connectors));
	ids[WRITEBACK] = connectors[0] == ids[CONNECTOR] ? connectors[1] : connectors[0];
	conn = (struct drm_mode_get_connector) { .connector_id = ids[WRITEBACK] };
	DRM(MODE_GETCONNECTOR, &conn);
	REQUIRE(conn.connector_type == DRM_MODE_CONNECTOR_WRITEBACK);
	properties(WRITEBACK, DRM_MODE_OBJECT_CONNECTOR, WB_CRTC, PROPS);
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

static struct drm_mtk_layering_info request_layers(struct drm_mtk_layer_config *layers, int count)
{
	return (struct drm_mtk_layering_info) {
		.input_config = { layers }, .disp_mode = { MTK_DRM_SESSION_DL },
		.gles_head = { -1, -1, -1 }, .gles_tail = { -1, -1, -1 }, .layer_num = { count },
	};
}

static void tiles(struct drm_mtk_layer_config *layers)
{
	for (int i = 0; i < 4; i++) {
		unsigned int y = i == 2 ? HEIGHT / 2 : 0;
		layers[i] = (struct drm_mtk_layer_config) {
			.src_fmt = DRM_FORMAT_XRGB8888, .ext_sel_layer = -1,
			.src_width = WIDTH / 2, .dst_width = WIDTH / 2,
			.src_height = i ? HEIGHT / 2 : HEIGHT, .dst_height = i ? HEIGHT / 2 : HEIGHT,
			.src_offset_y = y, .dst_offset_y = y, .dst_offset_x = i ? WIDTH / 2 : 0,
		};
	}
	struct drm_mtk_layering_info info = request_layers(layers, 3);
	info.gles_head[0] = 1;
	info.gles_tail[0] = 2;
	DRM(MTK_LAYERING_RULE, &info);
	REQUIRE(info.gles_head[0] == 0 && info.gles_tail[0] == 2 && !layers[2].ovl_id);
	layers[1].dst_offset_x--;
	info = request_layers(layers, 3);
	DRM(MTK_LAYERING_RULE, &info);
	REQUIRE(info.gles_head[0] == 0 && info.gles_tail[0] == 2);
	layers[1].layer_caps = MTK_LAYERING_OVL_ONLY;
	info = request_layers(layers, 3);
	REQUIRE(ioctl(card, DRM_IOCTL_MTK_LAYERING_RULE, &info) < 0 && errno == EOPNOTSUPP);
	layers[1].dst_offset_x++;
	info = request_layers(layers, 3);
	DRM(MTK_LAYERING_RULE, &info);
	REQUIRE(info.gles_head[0] == -1 && info.gles_tail[0] == -1 && info.hrt_weight == 400);
	REQUIRE(layers[0].ovl_id == 0 && layers[1].ovl_id == 1 && layers[2].ovl_id == 2);
	/* A fourth non-overlapping tile would use the cursor, not an overlay. */
	layers[3].dst_offset_x = WIDTH;
	layers[1].layer_caps = 0;
	info = request_layers(layers, 4);
	DRM(MTK_LAYERING_RULE, &info);
	REQUIRE(info.gles_head[0] == 0 && info.gles_tail[0] == 3 && !layers[3].ovl_id);
	info = request_layers(layers, 3);
	DRM(MTK_LAYERING_RULE, &info);
	REQUIRE(info.gles_head[0] == -1 && info.gles_tail[0] == -1 && info.hrt_idx);
}

static void create_fb(struct frame *frame, uint32_t top, uint32_t bottom, unsigned int skip)
{
	struct drm_mode_create_dumb dumb = { .width = WIDTH, .height = HEIGHT + skip, .bpp = 32 };
	struct drm_mode_map_dumb map = { 0 };
	struct drm_mode_fb_cmd2 fb = {
		.width = WIDTH, .height = HEIGHT, .pixel_format = DRM_FORMAT_XRGB8888,
	};

	DRM(MODE_CREATE_DUMB, &dumb);
	REQUIRE(dumb.pitch >= WIDTH * 4 && dumb.size >= (uint64_t)dumb.pitch * dumb.height);
	fb.offsets[0] = skip * dumb.pitch;
	map.handle = dumb.handle;
	DRM(MODE_MAP_DUMB, &map);
	uint8_t *pixels = mmap(NULL, dumb.size, PROT_READ | PROT_WRITE, MAP_SHARED, card, map.offset);
	REQUIRE(pixels != MAP_FAILED);
	for (unsigned int y = 0; y < HEIGHT; y++) {
		uint32_t *row = (uint32_t *)(pixels + fb.offsets[0] + y * dumb.pitch);

		for (unsigned int x = 0; x < WIDTH; x++)
			row[x] = y < HEIGHT / 2 ? top : bottom;
	}
	REQUIRE(!munmap(pixels, dumb.size));
	fb.handles[0] = frame->handle = dumb.handle;
	fb.pitches[0] = frame->pitch = dumb.pitch;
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

static struct drm_mtk_gem_submit release_point(const struct frame *frame, unsigned int layer, bool prime)
{
	struct drm_mtk_gem_submit release = {
		.type = MTK_SUBMIT_IN_FENCE, .session_id = session.session_id, .layer_id = layer,
		.layer_en = 1, .fb_id = frame->fb, .ion_fd = -1, .fence_fd = -1,
	};
	if (prime) {
		struct drm_prime_handle share = { .handle = frame->handle, .flags = DRM_CLOEXEC | DRM_RDWR };

		DRM(PRIME_HANDLE_TO_FD, &share);
		release.ion_fd = share.fd;
		release.fb_id = 0;
	}
	DRM(MTK_GEM_SUBMIT, &release);
	if (prime)
		REQUIRE(!close(release.ion_fd));
	return release;
}

static void submit(struct frame *frame, bool prime)
{
	frame->release = release_point(frame, 0, prime);
	frame->present = (struct drm_mtk_fence) { .crtc_id = ids[CRTC], .fence_fd = -1 };
	frame->sf = frame->present;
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
		.flags = DRM_MODE_ATOMIC_ALLOW_MODESET, .count_objs = WRITEBACK,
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

static void check_pixels(const struct frame *out)
{
	struct drm_mode_map_dumb map = { .handle = out->handle };
	size_t len = out->pitch * HEIGHT;

	DRM(MODE_MAP_DUMB, &map);
	uint8_t *data = mmap(NULL, len, PROT_READ, MAP_SHARED, card, map.offset);
	REQUIRE(data != MAP_FAILED);
	for (unsigned int y = 0; y < HEIGHT; y++) {
		const uint32_t *row = (uint32_t *)(data + y * out->pitch);
		uint32_t right = y < HEIGHT / 2 ? 0xff0000 : 0x00ff00;

		for (unsigned int x = 0; x < WIDTH; x++) {
			uint32_t expected = x < WIDTH / 2 ? 0x0000ff : right;

			if ((row[x] & 0xffffff) != expected) {
				fprintf(stderr, "VKMS (%u,%u) pixel %08x expected %06x\n", x, y, row[x], expected);
				exit(1);
			}
		}
	}
	REQUIRE(!munmap(data, len));
}

static void detach(uint32_t id, bool writeback)
{
	uint32_t n = writeback ? 1 : 2;
	uint64_t off[2] = { 0 };
	struct drm_mode_atomic req = {
		.flags = DRM_MODE_ATOMIC_ALLOW_MODESET, .count_objs = 1,
		.objs_ptr = (uintptr_t)&id, .count_props_ptr = (uintptr_t)&n,
		.props_ptr = (uintptr_t)&props[writeback ? WB_CRTC : FB], .prop_values_ptr = (uintptr_t)off,
	};
	DRM(MODE_ATOMIC, &req);
}

static void scan_tiles(const struct frame *base, const struct frame *shared, const struct frame *out)
{
	enum { N = NEXT - FB + 1, WRITE = N * 3 };
	struct drm_mtk_layer_config layers[4];
	struct drm_mtk_gem_submit points[2];
	uint32_t objects[] = { plane_ids[0], plane_ids[1], plane_ids[2], ids[WRITEBACK] };
	uint32_t sizes[] = { N, N, N, 3 }, keys[WRITE + 3];
	uint64_t values[WRITE + 3] = { 0 };
	int32_t done = -1;
	struct drm_mode_atomic req = {
		.flags = DRM_MODE_ATOMIC_ALLOW_MODESET, .count_objs = COUNT(objects),
		.objs_ptr = (uintptr_t)objects, .count_props_ptr = (uintptr_t)sizes,
		.props_ptr = (uintptr_t)keys, .prop_values_ptr = (uintptr_t)values,
	};

	tiles(layers);
	for (unsigned int i = 0; i < 3; ++i) {
		struct drm_mtk_layer_config *l = &layers[i];
		uint64_t *v = values + i * N;

		REQUIRE(l->ovl_id == i);
		memcpy(keys + i * N, props + FB, N * sizeof(*keys));
		v[0] = i ? shared->fb : base->fb;
		v[PIPE - FB] = ids[CRTC];
		v[DST_X - FB] = l->dst_offset_x;
		v[DST_Y - FB] = l->dst_offset_y;
		v[DST_W - FB] = l->dst_width;
		v[DST_H - FB] = l->dst_height;
		v[SRC_Y - FB] = l->src_offset_y << 16;
		v[SRC_W - FB] = l->src_width << 16;
		v[SRC_H - FB] = l->src_height << 16;
		if (i) {
			points[i - 1] = release_point(shared, i, i == 2);
			v[NEXT - FB] = points[i - 1].index;
		}
	}
	memcpy(keys + WRITE, props + WB_CRTC, 3 * sizeof(*keys));
	values[WRITE] = ids[CRTC];
	values[WRITE + 1] = out->fb;
	values[WRITE + 2] = (uintptr_t)&done;
	DRM(MODE_ATOMIC, &req);
	fence(done, 1, 0);
	REQUIRE(!close(done));
	check_pixels(out);
	detach(ids[WRITEBACK], true);
	/* The two crops share a GEM, submitted once by FB id and once by PRIME.
	 * Detach only one plane at a time. Neither producer may reuse it early. */
	detach(plane_ids[1], false);
	for (unsigned int i = 0; i < COUNT(points); ++i)
		fence(points[i].fence_fd, 0, 0);
	detach(plane_ids[2], false);
	for (unsigned int i = 0; i < COUNT(points); ++i) {
		fence(points[i].fence_fd, 1, 0);
		REQUIRE(!close(points[i].fence_fd));
	}
	fence(base->release.fence_fd, 0, 0);
	printf("%zu-bit: three HWC planes, VKMS pixel readback and shared buffer retirement passed\n",
	       sizeof(void *) * 8);
}

int main(void)
{
	struct frame frames[3] = { 0 };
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
	create_fb(&frames[0], 0xff0000, 0x00ff00, 1);
	create_fb(&frames[1], 0x0000ff, 0x0000ff, 0);
	create_fb(&frames[2], 0, 0, 0);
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
	scan_tiles(&frames[1], &frames[0], &frames[2]);
	commit(NULL, &frames[1]);

	abandoned.crtc_id = ids[CRTC];
	DRM(MTK_CRTC_GETFENCE, &abandoned);
	fence(abandoned.fence_fd, 0, 0);
	DRM(MTK_SESSION_DESTROY, &session);
	fence(abandoned.fence_fd, -ECANCELED, 0);
	REQUIRE(!close(abandoned.fence_fd));
	for (unsigned int i = 0; i < COUNT(frames); i++) {
		struct drm_mode_destroy_dumb dumb = { .handle = frames[i].handle };

		if (frames[i].release.index) {
			REQUIRE(!close(frames[i].release.fence_fd));
			REQUIRE(!close(frames[i].present.fence_fd));
			REQUIRE(!close(frames[i].sf.fence_fd));
		}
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
