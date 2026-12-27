// SPDX-License-Identifier: GPL-2.0
/*
 * Pissarro (MT6877) K16 38-0C-0A and 38-0E-0B AMOLED panels.
 * Copyright (c) 2015 MediaTek Inc.
 * Derived from Rely 4.14 panel-k16-38-{0c-0a,0e-0b}-dsc-vdo.c;
 * modes and 0E-0B DCS sequence adapted from Ac1d1x/pissarro-kernel 0009.
 * A terminal bridge selects the refresh rate at modeset without adding
 * a mode_set callback to the generic drm_panel API.
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_graph.h>
#include <linux/regulator/consumer.h>
#include <linux/string.h>

#include <drm/display/drm_dsc.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_bridge.h>
#include <drm/drm_connector.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>

#include "panel-xiaomi-k16-lk.h"

struct k16_panel {
	struct drm_bridge bridge;
	struct mipi_dsi_device *dsi;
	struct drm_dsc_config dsc;
	struct gpio_desc *reset;
	struct gpio_desc *vddi;
	struct regulator *vci;
	struct backlight_device *backlight;
	struct led_classdev lcd_led;
	struct mutex lock; /* Serialize DCS power transitions with brightness. */
	bool vci_enabled;
	bool prepared;
	bool enabled;
	bool high_refresh;
	bool is_0c_0a;
};

static struct k16_panel *to_k16(struct drm_bridge *bridge)
{
	return container_of(bridge, struct k16_panel, bridge);
}

static const struct drm_display_mode k16_mode_60 = {
	/* 1080x2400@60, vendor k16 60 Hz timing */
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
	/* 1080x2400@120, vendor k16 120 Hz timing (same pixel clock) */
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

static int k16_get_modes(struct drm_bridge *bridge, struct drm_connector *connector)
{
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, &k16_mode_120);
	if (!mode)
		return 0;

	drm_mode_set_name(mode);
	mode->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	drm_mode_probed_add(connector, mode);

	connector->display_info.width_mm = 71;
	connector->display_info.height_mm = 153;
	connector->display_info.bpc = 8;

	mode = drm_mode_duplicate(connector->dev, &k16_mode_60);
	if (!mode)
		return 1;

	drm_mode_set_name(mode);
	mode->type = DRM_MODE_TYPE_DRIVER;
	drm_mode_probed_add(connector, mode);
	return 2;
}

static enum drm_mode_status k16_mode_valid(struct drm_bridge *bridge,
					   const struct drm_display_info *info,
					   const struct drm_display_mode *mode)
{
	if (drm_mode_equal(mode, &k16_mode_60) || drm_mode_equal(mode, &k16_mode_120))
		return MODE_OK;

	return MODE_BAD;
}

static void k16_mode_set(struct drm_bridge *bridge, const struct drm_display_mode *mode,
			 const struct drm_display_mode *adjusted)
{
	/* Full modesets turn the panel off first. Select the new refresh
	 * before sleep-out, never during scanout.
	 */
	to_k16(bridge)->high_refresh = drm_mode_equal(adjusted, &k16_mode_120);
}

static void k16_send_pps(struct mipi_dsi_multi_context *seq)
{
	/* DSC compression enable + PPS */
	mipi_dsi_dcs_write_seq_multi(seq, 0x9D, 0x01);
	mipi_dsi_dcs_write_seq_multi(seq, 0x9E, 0x11, 0x00, 0x00, 0x89, 0x30, 0x80, 0x09, 0x60,
				      0x04, 0x38, 0x00, 0x28, 0x02, 0x1C, 0x02, 0x1C, 0x02,
				      0x00, 0x02, 0x0E, 0x00, 0x20, 0x03, 0xDD, 0x00, 0x07,
				      0x00, 0x0C, 0x02, 0x77, 0x02, 0x8B, 0x18, 0x00, 0x10,
				      0xF0, 0x03, 0x0C, 0x20, 0x00, 0x06, 0x0B, 0x0B, 0x33,
				      0x0E, 0x1C, 0x2A, 0x38, 0x46, 0x54, 0x62, 0x69, 0x70,
				      0x77, 0x79, 0x7B, 0x7D, 0x7E, 0x01, 0x02, 0x01, 0x00,
				      0x09, 0x40, 0x09, 0xBE, 0x19, 0xFC, 0x19, 0xFA, 0x19,
				      0xF8, 0x1A, 0x38, 0x1A, 0x78, 0x1A, 0xB6, 0x2A, 0xF6,
				      0x2B, 0x34, 0x2B, 0x74, 0x3B, 0x74, 0x6B, 0xF4, 0x00);
}

/* Rely uses generic packets for vendor commands >= 0xb0 on this part. */
static int k16_init_0c_0a(struct k16_panel *ctx)
{
	struct mipi_dsi_multi_context seq = { .dsi = ctx->dsi };

	mipi_dsi_dcs_exit_sleep_mode_multi(&seq);
	mipi_dsi_msleep(&seq, 20);

	/* 11-bit dimming */
	mipi_dsi_generic_write_seq_multi(&seq, 0xF0, 0x5A, 0x5A);
	mipi_dsi_generic_write_seq_multi(&seq, 0xB2, 0x01, 0x31);
	mipi_dsi_generic_write_seq_multi(&seq, 0xDF, 0x09, 0x30, 0x95, 0x46, 0xE9);
	mipi_dsi_generic_write_seq_multi(&seq, 0xF0, 0xA5, 0xA5);

	k16_send_pps(&seq);

	/* Level 2 access, refresh selection and panel voltages */
	mipi_dsi_generic_write_seq_multi(&seq, 0xF0, 0x5A, 0x5A);
	mipi_dsi_dcs_write_var_seq_multi(&seq, 0x60, ctx->high_refresh ? 0x01 : 0x21);
	mipi_dsi_generic_write_seq_multi(&seq, 0xF7, 0x0B);
	mipi_dsi_generic_write_seq_multi(&seq, 0xB0, 0x00, 0x15, 0xF6);
	mipi_dsi_generic_write_seq_multi(&seq, 0xF6, 0xF0);
	mipi_dsi_generic_write_seq_multi(&seq, 0xB0, 0x00, 0x28, 0xF6);
	mipi_dsi_generic_write_seq_multi(&seq, 0xF6, 0xF0);
	mipi_dsi_generic_write_seq_multi(&seq, 0xB0, 0x00, 0x3B, 0xF6);
	mipi_dsi_generic_write_seq_multi(&seq, 0xF6, 0xF0);
	mipi_dsi_generic_write_seq_multi(&seq, 0xB0, 0x00, 0x0A, 0xF4);
	mipi_dsi_generic_write_seq_multi(&seq, 0xF4, 0x98);
	mipi_dsi_generic_write_seq_multi(&seq, 0xB0, 0x00, 0x11, 0xF4);
	mipi_dsi_generic_write_seq_multi(&seq, 0xF4, 0xEE);
	mipi_dsi_generic_write_seq_multi(&seq, 0xB0, 0x00, 0x18, 0xB2);
	mipi_dsi_generic_write_seq_multi(&seq, 0xB2, 0x1C);

	/* Flat gamma off */
	mipi_dsi_generic_write_seq_multi(&seq, 0xB0, 0x00, 0x88, 0xB1);
	mipi_dsi_generic_write_seq_multi(&seq, 0xB1, 0x27, 0x0D, 0xFB, 0x0F, 0xA4, 0x86, 0x01,
					  0xFF, 0x10, 0x33, 0xFF, 0x10, 0xFF, 0x35, 0x34,
					  0x5A, 0x0A, 0x0A, 0x0A, 0x29, 0x29, 0x29, 0x37,
					  0x37, 0x37, 0x41, 0x41, 0x41, 0x45, 0x45, 0x45,
					  0x1B, 0x2F, 0xDA, 0x18, 0x74, 0x80, 0x00, 0x00,
					  0x22);

	/* VINT voltage */
	mipi_dsi_generic_write_seq_multi(&seq, 0xFC, 0x5A, 0x5A);
	mipi_dsi_generic_write_seq_multi(&seq, 0xB0, 0x00, 0x11, 0xFE);
	mipi_dsi_generic_write_seq_multi(&seq, 0xFE, 0x00);
	mipi_dsi_generic_write_seq_multi(&seq, 0xFC, 0xA5, 0xA5);

	/* 32-frame dimming and ELVSS */
	mipi_dsi_generic_write_seq_multi(&seq, 0xB0, 0x00, 0x0D, 0xB2);
	mipi_dsi_generic_write_seq_multi(&seq, 0xB2, 0x20);
	mipi_dsi_generic_write_seq_multi(&seq, 0xB0, 0x00, 0x0C, 0xB2);
	mipi_dsi_generic_write_seq_multi(&seq, 0xB2, 0x30);
	mipi_dsi_generic_write_seq_multi(&seq, 0xF7, 0x0B);

	/* ESD settings */
	mipi_dsi_generic_write_seq_multi(&seq, 0xFC, 0x5A, 0x5A);
	mipi_dsi_generic_write_seq_multi(&seq, 0xE1, 0x9B);
	mipi_dsi_generic_write_seq_multi(&seq, 0xB0, 0x00, 0x05, 0xE1);
	mipi_dsi_generic_write_seq_multi(&seq, 0xE1, 0xF9, 0xFC);
	mipi_dsi_generic_write_seq_multi(&seq, 0xED, 0x01, 0x01);
	mipi_dsi_generic_write_seq_multi(&seq, 0xB0, 0x00, 0x06, 0xF4);
	mipi_dsi_generic_write_seq_multi(&seq, 0xF4, 0x1F);

	/* Leave factory command pages before enabling display */
	mipi_dsi_generic_write_seq_multi(&seq, 0xF0, 0xA5, 0xA5);
	mipi_dsi_generic_write_seq_multi(&seq, 0xFC, 0xA5, 0xA5);
	mipi_dsi_dcs_write_seq_multi(&seq, 0x53, 0x20);
	mipi_dsi_dcs_write_seq_multi(&seq, 0x51, 0x00, 0x00);
	mipi_dsi_msleep(&seq, 100);
	mipi_dsi_dcs_write_seq_multi(&seq, 0x29, 0x00);
	return seq.accum_err;
}

static int k16_init_0e_0b(struct k16_panel *ctx)
{
	struct mipi_dsi_multi_context seq = { .dsi = ctx->dsi };

	/* Refresh rate select: 0x01 = 120 Hz, 0x21 = 60 Hz */
	mipi_dsi_dcs_write_seq_multi(&seq, 0xF1, 0x5A, 0x5A, 0x5A, 0x5A);
	mipi_dsi_dcs_write_var_seq_multi(&seq, 0x60, ctx->high_refresh ? 0x01 : 0x21);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xF7, 0x07);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xF1, 0xA5, 0xA5, 0xA5, 0xA5);

	/* sleep out */
	mipi_dsi_msleep(&seq, 10);
	mipi_dsi_dcs_exit_sleep_mode_multi(&seq);
	mipi_dsi_msleep(&seq, 20);

	/* FFC setting, OSC 96.3 MHz */
	mipi_dsi_dcs_write_seq_multi(&seq, 0xF1, 0x5A, 0x5A, 0x5A, 0x5A);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xB0, 0x00, 0x2C, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xE0, 0x00, 0x03, 0xC2, 0x07, 0x85, 0x03, 0x39,
				      0x05, 0x6D, 0x05, 0x51, 0x06, 0xC3, 0x12, 0x9E, 0x44);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xB0, 0x00, 0x38, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xE0, 0xF3);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xB0, 0x00, 0x41, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xE0, 0x13);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xF1, 0xA5, 0xA5, 0xA5, 0xA5);

	/* 11-bit DIM on */
	mipi_dsi_dcs_write_seq_multi(&seq, 0xF1, 0x5A, 0x5A, 0x5A, 0x5A);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xB2, 0x01, 0x30);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xF1, 0xA5, 0xA5, 0xA5, 0xA5);

	k16_send_pps(&seq);

	/* Err FG setting */
	mipi_dsi_dcs_write_seq_multi(&seq, 0xF1, 0x5A, 0x5A, 0x5A, 0x5A);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xB0, 0x00, 0x08, 0xEA, 0x01);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xEA, 0xF4, 0x89);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xB0, 0x00, 0x0A, 0xEA, 0x01);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xEA, 0x55, 0x01, 0x04);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xB0, 0x00, 0x0D, 0xEA, 0x01);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xEA, 0xFF, 0xFF);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xB0, 0x00, 0x74, 0xE1, 0x01);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xE1, 0x3F);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xB0, 0x00, 0x10, 0xEA, 0x01);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xEA, 0x01);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xF1, 0xA5, 0xA5, 0xA5, 0xA5);

	/* Flat gamma control */
	mipi_dsi_dcs_write_seq_multi(&seq, 0xF1, 0x5A, 0x5A, 0x5A, 0x5A);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xB0, 0x00, 0x88, 0xB1, 0x01);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xB1, 0x27, 0x0D);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xF1, 0xA5, 0xA5, 0xA5, 0xA5);

	/* Dimming setting 1 & 2 */
	mipi_dsi_dcs_write_seq_multi(&seq, 0xF1, 0x5A, 0x5A);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xB7, 0x02);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xF6, 0xE0, 0x0C, 0xC9);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xF1, 0xA5, 0xA5);

	/* Dimming setting */
	mipi_dsi_dcs_write_seq_multi(&seq, 0xF1, 0x5A, 0x5A, 0x5A, 0x5A);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xB0, 0x00, 0x0D, 0xB2, 0x01);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xB2, 0x20);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xB0, 0x00, 0x0C, 0xB2, 0x01);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xB2, 0x30);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xF1, 0xA5, 0xA5, 0xA5, 0xA5);

	mipi_dsi_dcs_write_seq_multi(&seq, 0x53, 0x20);
	mipi_dsi_dcs_write_seq_multi(&seq, 0x51, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xF7, 0x07);

	/* FPS setting */
	mipi_dsi_dcs_write_seq_multi(&seq, 0xF1, 0x5A, 0x5A, 0x5A, 0x5A);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xB0, 0x00, 0x2C, 0xF2, 0x01);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xF2, 0x01);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xF1, 0xA5, 0xA5, 0xA5, 0xA5);

	mipi_dsi_msleep(&seq, 100);

	/* Display on */
	mipi_dsi_dcs_set_display_on_multi(&seq);
	mipi_dsi_msleep(&seq, 20);

	return seq.accum_err;
}

static void k16_power_off(struct k16_panel *ctx)
{
	int ret;

	if (ctx->vci_enabled) {
		ret = regulator_disable(ctx->vci);
		if (ret)
			dev_err(&ctx->dsi->dev, "failed to disable VCI: %d\n", ret);
		else
			ctx->vci_enabled = false;
	}
	gpiod_set_value_cansleep(ctx->vddi, 0);
	gpiod_set_value_cansleep(ctx->reset, 0);
	ctx->prepared = false;
}

static int k16_prepare(struct k16_panel *ctx)
{
	int ret;

	ret = gpiod_direction_output(ctx->vddi, 1);
	if (ret)
		return ret;

	if (!ctx->vci_enabled) {
		ret = regulator_enable(ctx->vci);
		if (ret) {
			gpiod_set_value_cansleep(ctx->vddi, 0);
			return ret;
		}
		ctx->vci_enabled = true;
	}
	msleep(12);
	ret = gpiod_direction_output(ctx->reset, 1);
	if (ret)
		goto power_off;
	msleep(12);
	gpiod_set_value_cansleep(ctx->reset, 0);
	usleep_range(2000, 2200);
	gpiod_set_value_cansleep(ctx->reset, 1);
	msleep(12);

	ret = ctx->is_0c_0a ? k16_init_0c_0a(ctx) : k16_init_0e_0b(ctx);
	if (ret)
		goto power_off;

	ctx->prepared = true;
	return 0;

power_off:
	k16_power_off(ctx);
	return ret;
}

static void k16_pre_enable(struct drm_bridge *bridge, struct drm_atomic_commit *state)
{
	struct k16_panel *ctx = to_k16(bridge);
	int ret;

	mutex_lock(&ctx->lock);
	ret = k16_prepare(ctx);
	mutex_unlock(&ctx->lock);
	if (ret)
		dev_err(&ctx->dsi->dev, "panel initialization failed: %d\n", ret);
}

static int k16_backlight_update(struct backlight_device *backlight)
{
	struct k16_panel *ctx = bl_get_data(backlight);
	int ret = 0;

	mutex_lock(&ctx->lock);
	if (ctx->enabled)
		ret = mipi_dsi_dcs_set_display_brightness_large(ctx->dsi,
						backlight_get_brightness(backlight));
	mutex_unlock(&ctx->lock);
	return ret;
}

static const struct backlight_ops k16_backlight_ops = {
	.update_status = k16_backlight_update,
};

/* Xiaomi's lights HAL uses /sys/class/leds/lcd-backlight, also at 11 bits. */
static int k16_led_set(struct led_classdev *led, enum led_brightness brightness)
{
	struct k16_panel *ctx = container_of(led, struct k16_panel, lcd_led);

	return backlight_device_set_brightness(ctx->backlight, brightness);
}

static enum led_brightness k16_led_get(struct led_classdev *led)
{
	struct k16_panel *ctx = container_of(led, struct k16_panel, lcd_led);

	return READ_ONCE(ctx->backlight->props.brightness);
}

static void k16_enable(struct drm_bridge *bridge, struct drm_atomic_commit *state)
{
	struct k16_panel *ctx = to_k16(bridge);
	int ret;

	mutex_lock(&ctx->lock);
	ctx->enabled = ctx->prepared;
	mutex_unlock(&ctx->lock);
	ret = backlight_update_status(ctx->backlight);
	if (ret)
		dev_err(&ctx->dsi->dev, "brightness update failed: %d\n", ret);
}

static void k16_disable(struct drm_bridge *bridge, struct drm_atomic_commit *state)
{
	struct k16_panel *ctx = to_k16(bridge);
	int ret;

	/* The host still clocks the link here, not in post_disable. */
	mutex_lock(&ctx->lock);
	ctx->enabled = false;
	if (ctx->prepared) {
		ret = mipi_dsi_dcs_set_display_off(ctx->dsi);
		if (ret)
			dev_err(&ctx->dsi->dev, "display off failed: %d\n", ret);
		msleep(10);
		ret = mipi_dsi_dcs_enter_sleep_mode(ctx->dsi);
		if (ret)
			dev_err(&ctx->dsi->dev, "sleep in failed: %d\n", ret);
		msleep(150);
	}
	mutex_unlock(&ctx->lock);
}

static void k16_post_disable(struct drm_bridge *bridge, struct drm_atomic_commit *state)
{
	struct k16_panel *ctx = to_k16(bridge);

	mutex_lock(&ctx->lock);
	if (ctx->prepared)
		k16_power_off(ctx);
	mutex_unlock(&ctx->lock);
}

static const struct drm_bridge_funcs k16_bridge_funcs = {
	.atomic_create_state = drm_atomic_helper_bridge_create_state,
	.atomic_destroy_state = drm_atomic_helper_bridge_destroy_state,
	.atomic_duplicate_state = drm_atomic_helper_bridge_duplicate_state,
	.atomic_get_input_bus_fmts = drm_atomic_helper_bridge_propagate_bus_fmt,
	.get_modes = k16_get_modes,
	.mode_valid = k16_mode_valid,
	.mode_set = k16_mode_set,
	.atomic_pre_enable = k16_pre_enable,
	.atomic_enable = k16_enable,
	.atomic_disable = k16_disable,
	.atomic_post_disable = k16_post_disable,
};

/* Both panel nodes share the GPIOs and regulator. LK patches the DSI
 * endpoint after applying DTBO. An unpatched DTBO points at panel 1,
 * so the link alone cannot identify the glass.
 */
static bool k16_selected(struct mipi_dsi_device *dsi, bool is_0c_0a)
{
	struct device_node *host = dsi->host->dev->of_node;
	bool automatic = of_property_read_bool(host, "xiaomi,lk-panel-selection");
	const unsigned char *tag;
	const char *name;
	u32 found;
	int len;

	if (automatic) {
		struct device_node *remote = of_graph_get_remote_node(host, 0, 0);
		bool routed = remote && remote == dsi->dev.of_node;

		of_node_put(remote);
		if (!routed)
			return false;
	}

	/* Even a manually selected DT must not contradict an LK identification. */
	if (!of_chosen)
		return !automatic;
	if (of_property_present(of_chosen, "atag,videolfb")) {
		tag = of_get_property(of_chosen, "atag,videolfb", &len);
		return k16_lk_tag_matches(tag, len, is_0c_0a);
	}
	if (!of_property_present(of_chosen, "atag,videolfb-lcmname") &&
	    !of_property_present(of_chosen, "atag,videolfb-islcmfound"))
		return !automatic;
	if (of_property_read_u32(of_chosen, "atag,videolfb-islcmfound", &found) || found != 1)
		return false;
	name = of_get_property(of_chosen, "atag,videolfb-lcmname", &len);
	return k16_lk_name_matches(name, len, is_0c_0a);
}

static int k16_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.max_brightness = 2047,
		.brightness = 512,
	};
	bool is_0c_0a = of_device_is_compatible(dev->of_node, "k16_38_0c_0a_dsc_vdo,lcm");
	struct k16_panel *ctx;
	int ret;

	if (!k16_selected(dsi, is_0c_0a))
		return -ENODEV;

	ctx = devm_drm_bridge_alloc(dev, struct k16_panel, bridge, &k16_bridge_funcs);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->dsi = dsi;
	ctx->is_0c_0a = is_0c_0a;
	mutex_init(&ctx->lock);
	ctx->bridge.of_node = dev->of_node;
	ctx->bridge.type = DRM_MODE_CONNECTOR_DSI;
	ctx->bridge.ops = DRM_BRIDGE_OP_MODES;
	ctx->bridge.pre_enable_prev_first = true;

	/* Do not reset a running bootloader display during deferred probe. */
	ctx->reset = devm_gpiod_get(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(ctx->reset))
		return dev_err_probe(dev, PTR_ERR(ctx->reset), "missing reset GPIO\n");
	ctx->vddi = devm_gpiod_get(dev, "vddi-enable", GPIOD_ASIS);
	if (IS_ERR(ctx->vddi))
		return dev_err_probe(dev, PTR_ERR(ctx->vddi), "missing VDDI GPIO\n");

	/* Reject absent supplies rather than accepting a dummy regulator. */
	ctx->vci = devm_regulator_get_optional(dev, "vci");
	if (IS_ERR(ctx->vci))
		return dev_err_probe(dev, PTR_ERR(ctx->vci), "VCI supply required\n");
	ret = regulator_set_voltage(ctx->vci, 3000000, 3000000);
	if (ret)
		return dev_err_probe(dev, ret, "cannot set 3 V VCI\n");

	ctx->backlight = devm_backlight_device_register(dev, "panel-backlight", dev,
						       ctx, &k16_backlight_ops, &props);
	if (IS_ERR(ctx->backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->backlight), "backlight registration failed\n");

	ctx->lcd_led.name = "lcd-backlight";
	ctx->lcd_led.max_brightness = props.max_brightness;
	ctx->lcd_led.brightness = props.brightness;
	ctx->lcd_led.brightness_get = k16_led_get;
	ctx->lcd_led.brightness_set_blocking = k16_led_set;
	ret = devm_led_classdev_register(dev, &ctx->lcd_led);
	if (ret)
		return dev_err_probe(dev, ret, "lcd-backlight registration failed\n");

	ctx->dsc = (struct drm_dsc_config) {
		.dsc_version_major = 1,
		.dsc_version_minor = 1,
		.pic_width = 1080,
		.pic_height = 2400,
		.slice_count = 2,
		.slice_width = 540,
		.slice_height = 40,
		.slice_chunk_size = 540,
		.bits_per_pixel = 8 << 4,
		.bits_per_component = 8,
		.convert_rgb = true,
		.block_pred_enable = true,
	};
	dsi->lanes = 4;
	dsi->hs_rate = 1100000000;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_SYNC_PULSE |
			  MIPI_DSI_MODE_LPM;

	ret = devm_drm_bridge_add(dev, &ctx->bridge);
	if (ret)
		return ret;

	mipi_dsi_set_drvdata(dsi, ctx);
	dsi->dsc = &ctx->dsc;
	ret = mipi_dsi_attach(dsi);
	if (ret)
		dsi->dsc = NULL;
	return ret;
}

static void k16_remove(struct mipi_dsi_device *dsi)
{
	struct k16_panel *ctx = mipi_dsi_get_drvdata(dsi);

	mutex_lock(&ctx->lock);
	ctx->enabled = false;
	mutex_unlock(&ctx->lock);
	if (dsi->attached)
		mipi_dsi_detach(dsi);
	dsi->dsc = NULL;
}

static const struct of_device_id k16_of_ids[] = {
	{ .compatible = "k16_38_0c_0a_dsc_vdo,lcm" },
	{ .compatible = "k16_38_0e_0b_dsc_vdo,lcm" },
	{ }
};
MODULE_DEVICE_TABLE(of, k16_of_ids);

static struct mipi_dsi_driver k16_driver = {
	.probe = k16_probe,
	.remove = k16_remove,
	.driver = {
		.name = "pissarro-k16-panel",
		.of_match_table = k16_of_ids,
	},
};
module_mipi_dsi_driver(k16_driver);

MODULE_DESCRIPTION("Pissarro MT6877 k16 AMOLED DSI panel");
MODULE_LICENSE("GPL");
