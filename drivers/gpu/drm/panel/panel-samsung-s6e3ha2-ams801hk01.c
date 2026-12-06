// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung AMS968HH01 / Anapass ANA38401 QXGA (2048x1536) dual-DSI
 * command-mode AMOLED panel driver (Samsung Galaxy Tab S2 9.7 SM-T813).
 *
 * Derived from Samsung msm8976 dsi-panel-ana38401-ams968hh01.dtsi.
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_graph.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>

struct ana38401_panel {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi[2];
	struct regulator_bulk_data supplies[2];
	struct gpio_desc *enable_gpio;
	struct gpio_desc *reset_gpio;
	enum drm_panel_orientation orientation;
	int last_bl_idx;
	unsigned int saved_bl_idx;
	bool prepared;
	bool powered;
};


static inline struct ana38401_panel *to_ana38401(struct drm_panel *panel)
{
	return container_of(panel, struct ana38401_panel, panel);
}

/*
 * Stock Samsung Anapass TCON uses explicit DCS packet types:
 *   0x15 (short write 1 param) for 0xB0 global-parameter offset
 *   0x39 (long write) for 0xB1 / 0xB2 / 0x44 / 0x83 / 0x90 / 0x35 / 0x34
 *   0x05 (short write 0 param) for 0x29 / 0x28
 */
static int ana38401_dsi_write_type(struct mipi_dsi_device *dsi, u8 type,
				   const void *data, size_t len)
{
	struct mipi_dsi_msg msg = {
		.channel = dsi->channel,
		.type = type,
		.tx_buf = data,
		.tx_len = len,
		.flags = (dsi->mode_flags & MIPI_DSI_MODE_LPM) ?
			 MIPI_DSI_MSG_USE_LPM : 0,
	};
	ssize_t ret;

	ret = dsi->host->ops->transfer(dsi->host, &msg);
	if (ret < 0)
		dev_err(&dsi->dev, "DSI write type 0x%02x cmd 0x%02x failed: %zd\n",
			type, len ? ((const u8 *)data)[0] : 0, ret);
	return ret < 0 ? (int)ret : 0;
}

#define ana38401_dcs_short1(dsi, seq...) ({				\
	static const u8 d[] = { seq };					\
	ana38401_dsi_write_type(dsi, MIPI_DSI_DCS_SHORT_WRITE_PARAM,	\
				d, ARRAY_SIZE(d));			\
})

#define ana38401_dcs_long(dsi, seq...) ({				\
	static const u8 d[] = { seq };					\
	ana38401_dsi_write_type(dsi, MIPI_DSI_DCS_LONG_WRITE,		\
				d, ARRAY_SIZE(d));			\
})

#define ana38401_dcs_short0(dsi, cmd) ({				\
	static const u8 d[] = { cmd };					\
	ana38401_dsi_write_type(dsi, MIPI_DSI_DCS_SHORT_WRITE,		\
				d, ARRAY_SIZE(d));			\
})

struct ana38401_bl_entry {
	u8 bl_max;
	u8 aid_hi;
	u8 aid_lo;
	u8 elvss_ctrl;
	u8 elvss;
};

static const struct ana38401_bl_entry ana38401_bl_table[] = {
	{   2, 0xF3, 0x70, 0x8C, 0x0D }, {   3, 0xE4, 0x70, 0x8C, 0x0D },
	{   4, 0xD5, 0x70, 0x8C, 0x0D }, {   5, 0xC7, 0x70, 0x8C, 0x0E },
	{   6, 0xB7, 0x70, 0x8C, 0x0E }, {   7, 0xA8, 0x70, 0x8C, 0x0E },
	{   8, 0x98, 0x70, 0x8C, 0x0E }, {   9, 0x89, 0x70, 0x8C, 0x0E },
	{  10, 0x7A, 0x70, 0x8C, 0x0F }, {  11, 0x6B, 0x70, 0x8C, 0x0F },
	{  12, 0x5A, 0x70, 0x8C, 0x0F }, {  13, 0x4D, 0x70, 0x8C, 0x0F },
	{  14, 0x3C, 0x70, 0x8C, 0x0F }, {  15, 0x2C, 0x70, 0x8C, 0x10 },
	{  16, 0x1D, 0x70, 0x8C, 0x10 }, {  17, 0x0D, 0x70, 0x8C, 0x10 },
	{  18, 0xEE, 0x60, 0x8C, 0x10 }, {  19, 0xDD, 0x60, 0x8C, 0x11 },
	{  20, 0xCD, 0x60, 0x8C, 0x11 }, {  21, 0xBD, 0x60, 0x8C, 0x11 },
	{  22, 0x9C, 0x60, 0x8C, 0x11 }, {  23, 0x8A, 0x60, 0x8C, 0x12 },
	{  24, 0x6A, 0x60, 0x8C, 0x12 }, {  25, 0x48, 0x60, 0x8C, 0x12 },
	{  26, 0x38, 0x60, 0x8C, 0x13 }, {  27, 0x16, 0x60, 0x8C, 0x13 },
	{  28, 0xF5, 0x50, 0x8C, 0x13 }, {  29, 0xC0, 0x50, 0x8C, 0x14 },
	{  30, 0x9E, 0x50, 0x8C, 0x14 }, {  32, 0x7A, 0x50, 0x8C, 0x14 },
	{  34, 0x47, 0x50, 0x9C, 0x15 }, {  36, 0x0F, 0x50, 0x9C, 0x16 },
	{  38, 0xD6, 0x40, 0x9C, 0x17 }, {  40, 0xA1, 0x40, 0x9C, 0x17 },
	{  42, 0x66, 0x40, 0x9C, 0x18 }, {  45, 0x1A, 0x40, 0x9C, 0x19 },
	{  48, 0xD0, 0x30, 0x9C, 0x19 }, {  51, 0x87, 0x30, 0x9C, 0x19 },
	{  54, 0x3D, 0x30, 0x9C, 0x19 }, {  57, 0xDF, 0x20, 0x9C, 0x19 },
	{  60, 0xDF, 0x20, 0x9C, 0x19 }, {  64, 0xDF, 0x20, 0x9C, 0x19 },
	{  68, 0xDF, 0x20, 0x9C, 0x19 }, {  72, 0xDF, 0x20, 0x9C, 0x19 },
	{  77, 0xDF, 0x20, 0x9C, 0x19 }, {  81, 0xDF, 0x20, 0x9C, 0x19 },
	{  87, 0xDF, 0x20, 0x9C, 0x19 }, {  92, 0xDF, 0x20, 0x9C, 0x18 },
	{  98, 0xDF, 0x20, 0x9C, 0x18 }, { 105, 0xDF, 0x20, 0x9C, 0x17 },
	{ 111, 0xDF, 0x20, 0x9C, 0x17 }, { 119, 0xDF, 0x20, 0x9C, 0x16 },
	{ 126, 0xDF, 0x20, 0x9C, 0x15 }, { 134, 0xDF, 0x20, 0x9C, 0x14 },
	{ 143, 0x6E, 0x20, 0x9C, 0x14 }, { 151, 0xFE, 0x10, 0x9C, 0x14 },
	{ 161, 0x81, 0x10, 0x9C, 0x14 }, { 171, 0xF6, 0x00, 0x9C, 0x13 },
	{ 182, 0x67, 0x00, 0x9C, 0x13 }, { 194, 0x67, 0x00, 0x9C, 0x12 },
	{ 206, 0x67, 0x00, 0x9C, 0x10 }, { 220, 0x67, 0x00, 0x9C, 0x10 },
	{ 231, 0x67, 0x00, 0x9C, 0x0F }, { 243, 0x67, 0x00, 0x9C, 0x0E },
	{ 255, 0x67, 0x00, 0x9C, 0x0D },
};

static unsigned int ana38401_bl_to_idx(u32 brightness)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ana38401_bl_table); i++) {
		if (brightness <= ana38401_bl_table[i].bl_max)
			return i;
	}
	return ARRAY_SIZE(ana38401_bl_table) - 1;
}

static int ana38401_apply_brightness(struct ana38401_panel *ctx,
				     unsigned int idx, bool force)
{
	struct mipi_dsi_device *dsi = ctx->dsi[0];
	const struct ana38401_bl_entry *e;
	u8 aid_cmd[3];
	u8 elvss_cmd[3];

	if (!force && (int)idx == ctx->last_bl_idx)
		return 0;

	e = &ana38401_bl_table[idx];
	aid_cmd[0] = 0xB2;
	aid_cmd[1] = e->aid_hi;
	aid_cmd[2] = e->aid_lo;

	elvss_cmd[0] = 0xB6;
	elvss_cmd[1] = e->elvss_ctrl;
	elvss_cmd[2] = e->elvss;

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	ana38401_dcs_long(dsi, 0xF0, 0x5A, 0x5A);
	ana38401_dsi_write_type(dsi, MIPI_DSI_DCS_LONG_WRITE, aid_cmd, sizeof(aid_cmd));
	ana38401_dsi_write_type(dsi, MIPI_DSI_DCS_LONG_WRITE, elvss_cmd, sizeof(elvss_cmd));
	ana38401_dcs_long(dsi, 0xF7, 0x03);
	usleep_range(100, 200);
	ana38401_dcs_long(dsi, 0xF7, 0x00);
	ana38401_dcs_long(dsi, 0xF0, 0xA5, 0xA5);

	ctx->last_bl_idx = idx;
	return 0;
}

static int ana38401_on(struct ana38401_panel *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi[0];
	unsigned int init_bl_idx;
	int ret;

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	usleep_range(10000, 12000);

	ret = ana38401_dcs_short0(dsi, MIPI_DCS_EXIT_SLEEP_MODE);
	if (ret)
		return ret;
	msleep(5);

	ana38401_dcs_long(dsi, 0xF0, 0x5A, 0x5A);
	ana38401_dcs_long(dsi, 0xF2, 0x63);
	msleep(120);
	ana38401_dcs_long(dsi, 0xF0, 0xA5, 0xA5);
	msleep(50);

	ana38401_dcs_long(dsi, 0xF0, 0x5A, 0x5A);
	ana38401_dcs_long(dsi, 0xB8, 0x30, 0xB9);
	msleep(40);
	ana38401_dcs_long(dsi, 0xB8, 0x30, 0x00);
	ana38401_dcs_long(dsi, 0xF0, 0xA5, 0xA5);

	ana38401_dcs_long(dsi, 0xF0, 0x5A, 0x5A);
	ana38401_dcs_long(dsi, 0xB9, 0x10, 0x07, 0xFF, 0x00, 0x09);
	ana38401_dcs_long(dsi, 0xF0, 0xA5, 0xA5);

	ana38401_dcs_long(dsi, 0x35, 0x00);
	ana38401_dcs_long(dsi, 0xF0, 0x5A, 0x5A);
	ana38401_dcs_long(dsi, 0xBD, 0x11, 0x01, 0x02, 0x16, 0x02, 0x16);
	ana38401_dcs_long(dsi, 0xC0, 0x00, 0x0F, 0xD8, 0xD8);
	ana38401_dcs_long(dsi, 0xFC, 0x5A, 0x5A);
	ana38401_dcs_long(dsi, 0xB0, 0x20);
	ana38401_dcs_long(dsi, 0xFE, 0x08);
	ana38401_dcs_long(dsi, 0xFC, 0xA5, 0xA5);
	ana38401_dcs_long(dsi, 0xED, 0x44);

	ana38401_dcs_long(dsi, 0x2A, 0x00, 0x00, 0x05, 0xFF);
	ana38401_dcs_long(dsi, 0x2B, 0x00, 0x00, 0x07, 0xFF);

	ana38401_dcs_long(dsi, 0xCA,
		0x01, 0x00, 0x01, 0x00, 0x01, 0x00,
		0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
		0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
		0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
		0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
		0x00, 0x00, 0x00, 0x00, 0x00);

	ana38401_dcs_long(dsi, 0xB2, 0x0A, 0x00);
	ana38401_dcs_long(dsi, 0xB6, 0x9C, 0x0D);
	ana38401_dcs_long(dsi, 0xF4, 0xAB, 0x21);
	ana38401_dcs_long(dsi, 0xB5, 0x40);
	ana38401_dcs_long(dsi, 0x55, 0x00);
	ana38401_dcs_long(dsi, 0xF7, 0x03);
	usleep_range(100, 200);
	ana38401_dcs_long(dsi, 0xF7, 0x00);
	ana38401_dcs_long(dsi, 0xF0, 0xA5, 0xA5);

	ret = ana38401_dcs_short0(dsi, MIPI_DCS_SET_DISPLAY_ON);
	if (ret)
		return ret;
	msleep(50);

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	if (ctx->panel.backlight && ctx->panel.backlight->props.brightness > 0)
		init_bl_idx = ana38401_bl_to_idx(ctx->panel.backlight->props.brightness);
	else
		init_bl_idx = ctx->saved_bl_idx;

	return ana38401_apply_brightness(ctx, init_bl_idx, true);
}

static int ana38401_off(struct ana38401_panel *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi[0];

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	ana38401_dcs_short0(dsi, MIPI_DCS_SET_DISPLAY_OFF);
	ana38401_dcs_short0(dsi, MIPI_DCS_ENTER_SLEEP_MODE);
	msleep(120);

	return 0;
}

static void ana38401_reset(struct ana38401_panel *ctx)
{
	/* qcom,mdss-dsi-reset-sequence = <0 5>, <1 30> (active-low GPIO) */
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(5000, 6000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(30000, 32000);
}

static int ana38401_prepare(struct drm_panel *panel)
{
	struct ana38401_panel *ctx = to_ana38401(panel);
	struct device *dev = &ctx->dsi[0]->dev;
	int ret;

	if (ctx->prepared)
		return 0;

	if (!ctx->powered) {
		ret = regulator_bulk_enable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
		if (ret < 0) {
			dev_err(dev, "Failed to enable regulators: %d\n", ret);
			return ret;
		}

		if (ctx->enable_gpio)
			gpiod_set_value_cansleep(ctx->enable_gpio, 1);

		ctx->powered = true;
	}

	/* samsung,mdss-power-on-reset-delay-us = <70000> while DSI0/1 are in LP11 */
	usleep_range(70000, 72000);

	ana38401_reset(ctx);

	ret = ana38401_on(ctx);
	if (ret < 0) {
		dev_err(dev, "Failed to initialize panel: %d\n", ret);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		if (ctx->enable_gpio)
			gpiod_set_value_cansleep(ctx->enable_gpio, 0);
		regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
		ctx->powered = false;
		return ret;
	}

	ctx->prepared = true;
	return 0;
}

static int ana38401_disable(struct drm_panel *panel)
{
	struct ana38401_panel *ctx = to_ana38401(panel);

	if (!ctx->prepared)
		return 0;

	ana38401_off(ctx);
	return 0;
}

static int ana38401_unprepare(struct drm_panel *panel)
{
	struct ana38401_panel *ctx = to_ana38401(panel);

	if (!ctx->prepared)
		return 0;

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	if (ctx->enable_gpio)
		gpiod_set_value_cansleep(ctx->enable_gpio, 0);
	if (ctx->powered) {
		regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
		ctx->powered = false;
	}
	/* Allow AMOLED ELVDD/ELVSS/boost rails to fully discharge before re-prepare */
	msleep(150);

	ctx->prepared = false;
	return 0;
}

/*
 * Dual-DSI bonded 2048x1536 @ 60 Hz command-mode timings.
 * msm_dsi halves horizontal values for each DSI link:
 *   hdisplay = 1024/link, vdisplay = 1536, vtotal = 1554
 *   clock = 298368 kHz -> pclk = 149.184 MHz/link -> bitclk = 895.1 Mbps/lane
 *   (matches stock qcom,mdss-dsi-panel-clockrate = 896 MHz) at 60.00 Hz.
 */
static const struct drm_display_mode ana38401_mode = {
	.clock = 246100,
	.hdisplay = 1536,
	.hsync_start = 1536 + 212,
	.hsync_end = 1536 + 212 + 16,
	.htotal = 1536 + 212 + 16 + 108,
	.vdisplay = 2048,
	.vsync_start = 2048 + 11,
	.vsync_end = 2048 + 11 + 2,
	.vtotal = 2048 + 11 + 2 + 5,
	.width_mm = 122,
	.height_mm = 163,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static int ana38401_get_modes(struct drm_panel *panel,
			      struct drm_connector *connector)
{
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, &ana38401_mode);
	if (!mode)
		return -ENOMEM;

	drm_mode_set_name(mode);
	drm_mode_probed_add(connector, mode);

	connector->display_info.width_mm = ana38401_mode.width_mm;
	connector->display_info.height_mm = ana38401_mode.height_mm;
	connector->display_info.bpc = 8;

	return 1;
}

static enum drm_panel_orientation ana38401_get_orientation(struct drm_panel *panel)
{
	struct ana38401_panel *ctx = to_ana38401(panel);

	return ctx->orientation;
}

static const struct drm_panel_funcs ana38401_panel_funcs = {
	.prepare = ana38401_prepare,
	.disable = ana38401_disable,
	.unprepare = ana38401_unprepare,
	.get_modes = ana38401_get_modes,
	.get_orientation = ana38401_get_orientation,
};

static int ana38401_bl_update_status(struct backlight_device *bl)
{
	struct ana38401_panel *ctx = bl_get_data(bl);
	struct mipi_dsi_device *dsi = ctx->dsi[0];
	u32 brightness = backlight_get_brightness(bl);
	unsigned int idx;

	if (!ctx->prepared || bl->props.power != FB_BLANK_UNBLANK)
		return 0;

	idx = ana38401_bl_to_idx(brightness);
	if (brightness > 0)
		ctx->saved_bl_idx = idx;
	dev_dbg(&dsi->dev, "bl update: %u -> idx %u\n", brightness, idx);

	return ana38401_apply_brightness(ctx, idx, false);
}

static const struct backlight_ops ana38401_bl_ops = {
	.update_status = ana38401_bl_update_status,
};

static int ana38401_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct device_node *dsi1_node;
	struct mipi_dsi_host *dsi1_host;
	struct ana38401_panel *ctx;
	const struct mipi_dsi_device_info dsi1_info = {
		.type = "ana38401-sec",
		.channel = 0,
		.node = NULL,
	};
	const struct backlight_properties bl_props = {
		.type = BACKLIGHT_RAW,
		.brightness = 255,
		.max_brightness = 255,
	};
	int i, ret;

	ctx = devm_drm_panel_alloc(dev, struct ana38401_panel, panel,
				   &ana38401_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->supplies[0].supply = "vdd";
	ctx->supplies[1].supply = "vddio";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to get regulators\n");

	ctx->enable_gpio = devm_gpiod_get_optional(dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->enable_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->enable_gpio),
				     "Failed to get enable-gpios\n");

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	/*
	 * Cold-reset the panel out of LK cont_splash BEFORE DSI0/DSI1 PHYs
	 * enter LP11, then bring up vdd/vddio/enable_gpio so rails are stable
	 * prior to LP11 init (matching stock 3.10 mdss_dsi_on order).
	 */
	usleep_range(15000, 16000);
	ret = regulator_bulk_enable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to enable regulators\n");
	if (ctx->enable_gpio)
		gpiod_set_value_cansleep(ctx->enable_gpio, 1);
	ctx->powered = true;

	/* Secondary (right half) DSI host via port@1 */
	dsi1_node = of_graph_get_remote_node(dev->of_node, 1, -1);
	if (!dsi1_node)
		return dev_err_probe(dev, -ENODEV, "Missing port@1 for secondary DSI\n");

	dsi1_host = of_find_mipi_dsi_host_by_node(dsi1_node);
	of_node_put(dsi1_node);
	if (!dsi1_host)
		return dev_err_probe(dev, -EPROBE_DEFER, "Secondary DSI host not ready\n");

	ctx->dsi[0] = dsi;
	ctx->dsi[1] = devm_mipi_dsi_device_register_full(dev, dsi1_host, &dsi1_info);
	if (IS_ERR(ctx->dsi[1]))
		return dev_err_probe(dev, PTR_ERR(ctx->dsi[1]),
				     "Failed to register secondary DSI device\n");

	mipi_dsi_set_drvdata(dsi, ctx);

	ret = of_drm_get_panel_orientation(dev->of_node, &ctx->orientation);
	if (ret < 0)
		ctx->orientation = DRM_MODE_PANEL_ORIENTATION_NORMAL;

	ctx->panel.prepare_prev_first = true;
	ctx->saved_bl_idx = 52; /* ~172 cd/m^2 default wake brightness */

	ctx->panel.backlight = devm_backlight_device_register(dev, "panel0-backlight",
							      dev, ctx,
							      &ana38401_bl_ops,
							      &bl_props);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to register backlight\n");

	drm_panel_add(&ctx->panel);

	/*
	 * Command mode (MIPI_DSI_MODE_VIDEO clear), 4 lanes per DSI,
	 * RGB888, continuous HS clock (qcom,mdss-dsi-force-clock-lane-hs),
	 * EoT appended (qcom,mdss-dsi-tx-eot-append).
	 */
	for (i = 0; i < 2; i++) {
		ctx->dsi[i]->lanes = 4;
		ctx->dsi[i]->format = MIPI_DSI_FMT_RGB888;
		ctx->dsi[i]->mode_flags = MIPI_DSI_MODE_LPM;

		ret = devm_mipi_dsi_attach(dev, ctx->dsi[i]);
		if (ret < 0) {
			drm_panel_remove(&ctx->panel);
			return dev_err_probe(dev, ret, "Failed to attach DSI%d\n", i);
		}
	}

	return 0;
}

static void ana38401_remove(struct mipi_dsi_device *dsi)
{
	struct ana38401_panel *ctx = mipi_dsi_get_drvdata(dsi);

	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id ana38401_of_match[] = {
	{ .compatible = "samsung,s6e3ha2-ams801hk01" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, ana38401_of_match);

static struct mipi_dsi_driver ana38401_driver = {
	.probe = ana38401_probe,
	.remove = ana38401_remove,
	.driver = {
		.name = "panel-samsung-s6e3ha2-ams801hk01",
		.of_match_table = ana38401_of_match,
	},
};
module_mipi_dsi_driver(ana38401_driver);

MODULE_DESCRIPTION("Samsung AMS801HK01 / S6E3HA2 QXGA dual-DSI AMOLED panel driver");
MODULE_LICENSE("GPL");
