// SPDX-License-Identifier: GPL-2.0-only
/*
 * DRM driver for the Xiaomi P11U 42 0D 0A DSC command mode AMOLED panel
 * (Novatek NT336xx DDIC), found in the Xiaomi POCO F8 Ultra (myron).
 *
 * Generated with linux-mdss-dsi-panel-driver-generator from the vendor device
 * tree ("xiaomi p11u 42 0d 0a cmd mode dsc dsi panel").
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

/* Normal-mode maximum of the vendor DT; higher levels are HBM. */
#define XIAOMI_P11U_MAX_BRIGHTNESS	5090
#define XIAOMI_P11U_INIT_BRIGHTNESS	858

struct xiaomi_p11u {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct drm_dsc_config dsc;
	struct regulator_bulk_data *supplies;
	struct gpio_desc *reset_gpio;
	struct drm_connector *connector;
};

/* Power-up order and delays follow the vendor "dsi_panel_pwr_supply_p11u". */
static const struct regulator_bulk_data xiaomi_p11u_supplies[] = {
	{ .supply = "vddio" },	/* 1.8 V */
	{ .supply = "vci" },	/* 3.0 V */
	{ .supply = "vddd" },	/* 1.2 V */
};

static inline struct xiaomi_p11u *to_xiaomi_p11u(struct drm_panel *panel)
{
	return container_of_const(panel, struct xiaomi_p11u, panel);
}

static int xiaomi_p11u_power_on(struct xiaomi_p11u *ctx)
{
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(xiaomi_p11u_supplies); i++) {
		ret = regulator_enable(ctx->supplies[i].consumer);
		if (ret) {
			while (--i >= 0)
				regulator_disable(ctx->supplies[i].consumer);
			return ret;
		}
		usleep_range(2000, 3000);
	}

	return 0;
}

static void xiaomi_p11u_power_off(struct xiaomi_p11u *ctx)
{
	int i;

	for (i = ARRAY_SIZE(xiaomi_p11u_supplies) - 1; i >= 0; i--) {
		regulator_disable(ctx->supplies[i].consumer);
		usleep_range(2000, 3000);
	}
}

static void xiaomi_p11u_reset(struct xiaomi_p11u *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(5000, 6000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 11000);
}

/*
 * Refresh rate selection, from the vendor timing nodes: all modes share the
 * same timings and DSI clock, only register 0x6c differs.
 */
static u8 xiaomi_p11u_rate_reg(int vrefresh)
{
	switch (vrefresh) {
	case 120:
		return 0x00;
	case 90:
		return 0x02;
	default:
		return 0x01;	/* 60 Hz */
	}
}

static int xiaomi_p11u_vrefresh(struct xiaomi_p11u *ctx)
{
	struct drm_connector_state *conn_state;

	if (!ctx->connector)
		return 60;
	conn_state = ctx->connector->state;
	if (!conn_state || !conn_state->crtc || !conn_state->crtc->state)
		return 60;

	return drm_mode_vrefresh(&conn_state->crtc->state->mode);
}

static int xiaomi_p11u_on(struct xiaomi_p11u *ctx, int vrefresh)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	const u8 rate[] = { 0x6c, xiaomi_p11u_rate_reg(vrefresh) };

	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0x83);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf8, 0x05);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xea, 0x48, 0xcb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x0d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xea, 0x0c, 0x00, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xea, 0x0c, 0x80, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x13);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xea, 0xc8, 0xae, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x16);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xea, 0x64, 0xc1, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x19);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xea, 0x98, 0xa5, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x28);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xea, 0x0c, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x0a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xeb, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc7, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x59, 0x09);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xeb, 0x00, 0x00, 0x30);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xea, 0x0f, 0x41, 0x00, 0x88);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x11);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x19);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd0, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x19);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0xe0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x1a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0x81);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x05);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3, 0x48);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x0e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf9, 0xa1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x03, 0x01);
	mipi_dsi_dcs_set_tear_on_multi(&dsi_ctx, MIPI_DSI_DCS_TEAR_MODE_VBLANK);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY,
				     0x20);
	mipi_dsi_dcs_set_display_brightness_multi(&dsi_ctx, 0x0000);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x6b, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x6f, 0x02);
	mipi_dsi_dcs_write_buffer_multi(&dsi_ctx, rate, sizeof(rate));
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x6d, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x70,
				     0x12, 0x00, 0x00, 0xab, 0x30, 0x80, 0x0a,
				     0x30, 0x04, 0xb0, 0x00, 0x10, 0x02, 0x58,
				     0x02, 0x58, 0x02, 0x00, 0x02, 0x2c, 0x00,
				     0x20, 0x01, 0x98, 0x00, 0x08, 0x00, 0x0c,
				     0x06, 0x67, 0x05, 0xb9, 0x18, 0x00, 0x10,
				     0xf0, 0x07, 0x10, 0x20, 0x00, 0x06, 0x0f,
				     0x0f, 0x33, 0x0e, 0x1c, 0x2a, 0x38, 0x46,
				     0x54, 0x62, 0x69, 0x70, 0x77, 0x79, 0x7b,
				     0x7d, 0x7e, 0x02, 0x02, 0x22, 0x00, 0x2a,
				     0x40, 0x2a, 0xbe, 0x3a, 0xfc, 0x3a, 0xfa,
				     0x3a, 0xf8, 0x3b, 0x38, 0x3b, 0x78, 0x3b,
				     0xb6, 0x4b, 0xb6, 0x4b, 0xf4, 0x4b, 0xf4,
				     0x6c, 0x34, 0x84, 0x74, 0x74, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x72, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0x00);
	mipi_dsi_dcs_exit_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 120);
	mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x87);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc8, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa4, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x11);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd5, 0x13);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3, 0x31);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa4, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xa6, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x12);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd1, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0xdd, 0x79);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x14);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc1, 0x0b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3,
				     0x41, 0x22, 0x04, 0x03, 0xa7, 0x03, 0xa7,
				     0x03, 0xa7, 0x03, 0xa7, 0x03, 0xa7, 0x03,
				     0xa7, 0x03, 0xa7, 0x00, 0xc7, 0x00, 0xc7,
				     0x00, 0xc7, 0x00, 0xc7, 0x00, 0x31, 0x00,
				     0x31, 0x00, 0x31);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x0a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc4,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x11);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc4, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x12);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb2,
				     0x75, 0x35, 0x77, 0x75, 0x35, 0x77, 0x75,
				     0x35, 0x77, 0x57, 0x05);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x5a, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x19);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd4,
				     0xfa, 0xf9, 0xf6, 0xf5, 0xf4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x1d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd4, 0x1c, 0x18);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd6, 0xf6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x1d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd6, 0xfa);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x1d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd8, 0xf6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x09);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcf, 0x5b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x00);

	return dsi_ctx.accum_err;
}

static int xiaomi_p11u_off(struct xiaomi_p11u *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xaa, 0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xca, 0x01, 0xe8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x40);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xca, 0x01, 0xd4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce, 0x01, 0xfc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x40);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xce, 0x01, 0xe8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd2, 0x01, 0xe8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x65, 0x40);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd2, 0x01, 0xd4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc9, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd1, 0x00, 0x00);
	mipi_dsi_dcs_set_display_brightness_multi(&dsi_ctx, 0x0000);
	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_usleep_range(&dsi_ctx, 10000, 11000);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 120);

	return dsi_ctx.accum_err;
}

static int xiaomi_p11u_prepare(struct drm_panel *panel)
{
	struct xiaomi_p11u *ctx = to_xiaomi_p11u(panel);
	struct device *dev = &ctx->dsi->dev;
	struct drm_dsc_picture_parameter_set pps;
	int vrefresh = xiaomi_p11u_vrefresh(ctx);
	int ret;

	ret = xiaomi_p11u_power_on(ctx);
	if (ret) {
		dev_err(dev, "Failed to enable regulators: %d\n", ret);
		return ret;
	}

	xiaomi_p11u_reset(ctx);

	dev_dbg(dev, "Powering on at %d Hz\n", vrefresh);

	ret = xiaomi_p11u_on(ctx, vrefresh);
	if (ret < 0) {
		dev_err(dev, "Failed to initialize panel: %d\n", ret);
		goto err_power_off;
	}

	drm_dsc_pps_payload_pack(&pps, &ctx->dsc);

	ret = mipi_dsi_picture_parameter_set(ctx->dsi, &pps);
	if (ret < 0) {
		dev_err(dev, "Failed to transmit PPS: %d\n", ret);
		goto err_power_off;
	}

	ret = mipi_dsi_compression_mode(ctx->dsi, true);
	if (ret < 0) {
		dev_err(dev, "Failed to enable compression mode: %d\n", ret);
		goto err_power_off;
	}

	msleep(28);

	return 0;

err_power_off:
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	xiaomi_p11u_power_off(ctx);
	return ret;
}

static int xiaomi_p11u_unprepare(struct drm_panel *panel)
{
	struct xiaomi_p11u *ctx = to_xiaomi_p11u(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	ret = xiaomi_p11u_off(ctx);
	if (ret < 0)
		dev_err(dev, "Failed to un-initialize panel: %d\n", ret);

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	xiaomi_p11u_power_off(ctx);

	return 0;
}

/* Command mode panel: the porches only feed the DSI clock calculation. */
#define XIAOMI_P11U_MODE(hz, mode_type) {					\
	.clock = (1200 + 64 + 32 + 64) * (2608 + 64 + 32 + 64) * (hz) / 1000,	\
	.hdisplay = 1200,							\
	.hsync_start = 1200 + 64,						\
	.hsync_end = 1200 + 64 + 32,						\
	.htotal = 1200 + 64 + 32 + 64,						\
	.vdisplay = 2608,							\
	.vsync_start = 2608 + 64,						\
	.vsync_end = 2608 + 64 + 32,						\
	.vtotal = 2608 + 64 + 32 + 64,						\
	.width_mm = 73,								\
	.height_mm = 158,							\
	.type = (mode_type),							\
}

static const struct drm_display_mode xiaomi_p11u_modes[] = {
	XIAOMI_P11U_MODE(120, DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED),
	XIAOMI_P11U_MODE(90, DRM_MODE_TYPE_DRIVER),
	XIAOMI_P11U_MODE(60, DRM_MODE_TYPE_DRIVER),
};

static int xiaomi_p11u_get_modes(struct drm_panel *panel,
				 struct drm_connector *connector)
{
	struct xiaomi_p11u *ctx = to_xiaomi_p11u(panel);
	int i, count = 0;

	ctx->connector = connector;

	for (i = 0; i < ARRAY_SIZE(xiaomi_p11u_modes); i++)
		count += drm_connector_helper_get_modes_fixed(connector,
							      &xiaomi_p11u_modes[i]);

	return count;
}

static const struct drm_panel_funcs xiaomi_p11u_panel_funcs = {
	.prepare = xiaomi_p11u_prepare,
	.unprepare = xiaomi_p11u_unprepare,
	.get_modes = xiaomi_p11u_get_modes,
};

static int xiaomi_p11u_bl_update_status(struct backlight_device *bl)
{
	struct mipi_dsi_device *dsi = bl_get_data(bl);
	u16 brightness = backlight_get_brightness(bl);
	int ret;

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	ret = mipi_dsi_dcs_set_display_brightness_large(dsi, brightness);
	if (ret < 0)
		return ret;

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	return 0;
}

static const struct backlight_ops xiaomi_p11u_bl_ops = {
	.update_status = xiaomi_p11u_bl_update_status,
};

static struct backlight_device *
xiaomi_p11u_create_backlight(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = XIAOMI_P11U_INIT_BRIGHTNESS,
		.max_brightness = XIAOMI_P11U_MAX_BRIGHTNESS,
	};

	return devm_backlight_device_register(dev, dev_name(dev), dev, dsi,
					      &xiaomi_p11u_bl_ops, &props);
}

static int xiaomi_p11u_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct xiaomi_p11u *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct xiaomi_p11u, panel,
				   &xiaomi_p11u_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ret = devm_regulator_bulk_get_const(dev,
					    ARRAY_SIZE(xiaomi_p11u_supplies),
					    xiaomi_p11u_supplies,
					    &ctx->supplies);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to get regulators\n");

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 4;
	/*
	 * The panel takes 10 bpc DSC (vendor DT: bpp 30). As on the other
	 * Kaanapali DSC panels, the DSI side runs RGB888 with widebus.
	 */
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_CLOCK_NON_CONTINUOUS |
			  MIPI_DSI_MODE_DSC_ALL_SLICES_IN_PKT;

	ctx->panel.prepare_prev_first = true;

	ctx->panel.backlight = xiaomi_p11u_create_backlight(dsi);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to create backlight\n");

	ret = devm_drm_panel_add(dev, &ctx->panel);
	if (ret)
		return ret;

	/* This panel only supports DSC; unconditionally enable it */
	dsi->dsc = &ctx->dsc;

	ctx->dsc.dsc_version_major = 1;
	ctx->dsc.dsc_version_minor = 2;
	ctx->dsc.slice_height = 16;
	ctx->dsc.slice_width = 600;
	ctx->dsc.slice_count = 1200 / ctx->dsc.slice_width;
	ctx->dsc.bits_per_component = 10;
	ctx->dsc.bits_per_pixel = 8 << 4; /* 4 fractional bits */
	ctx->dsc.block_pred_enable = true;

	return devm_mipi_dsi_attach(dev, dsi);
}

static const struct of_device_id xiaomi_p11u_of_match[] = {
	{ .compatible = "xiaomi,p11u-42-0d-0a" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, xiaomi_p11u_of_match);

static struct mipi_dsi_driver xiaomi_p11u_driver = {
	.probe = xiaomi_p11u_probe,
	.driver = {
		.name = "panel-xiaomi-p11u",
		.of_match_table = xiaomi_p11u_of_match,
	},
};
module_mipi_dsi_driver(xiaomi_p11u_driver);

MODULE_DESCRIPTION("DRM driver for the Xiaomi P11U 42 0D 0A DSC cmd mode AMOLED panel");
MODULE_LICENSE("GPL");
