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

#include "panel-samsung-ana38401-dimming.h"

struct ana38401_panel {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi[2];
	struct regulator_bulk_data supplies[2];
	struct gpio_desc *enable_gpio;
	struct gpio_desc *reset_gpio;
	enum drm_panel_orientation orientation;
	u8 mtp_orig[ANA38401_GAMMA_SET_MAX];
	u8 mdnie_xy[4];
	u8 gamma_tables[ANA38401_LUMINANCE_MAX][ANA38401_GAMMA_SET_MAX];
	bool mtp_loaded;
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

/*
 * 65-step AID + smart_acl_elvss (ACL ON) + CAPS + non-linear
 * candela_map_table_revA upper bounds from
 * dsi_panel_ANA38401_AMS968HH01_qxga_octa_cmd.dtsi.
 */
struct ana38401_bl_entry {
	u8 bl_max;
	u8 aid_hi;
	u8 aid_lo;
	u8 elvss;
	u8 caps;
};

static const struct ana38401_bl_entry ana38401_bl_table[] = {
	{   2, 0x01, 0x7F, 0x19, 0x81 }, /*  0:   2 cd/m^2 */
	{   3, 0x01, 0x7D, 0x19, 0x81 }, /*  1:   3 cd/m^2 */
	{   4, 0x01, 0x7A, 0x19, 0x81 }, /*  2:   4 cd/m^2 */
	{   5, 0x01, 0x78, 0x1A, 0x81 }, /*  3:   5 cd/m^2 */
	{   6, 0x01, 0x75, 0x1A, 0x81 }, /*  4:   6 cd/m^2 */
	{   7, 0x01, 0x72, 0x1A, 0x81 }, /*  5:   7 cd/m^2 */
	{   8, 0x01, 0x6F, 0x1A, 0x81 }, /*  6:   8 cd/m^2 */
	{   9, 0x01, 0x6C, 0x1A, 0x81 }, /*  7:   9 cd/m^2 */
	{  10, 0x01, 0x69, 0x1A, 0x81 }, /*  8:  10 cd/m^2 */
	{  11, 0x01, 0x67, 0x1B, 0x81 }, /*  9:  11 cd/m^2 */
	{  12, 0x01, 0x64, 0x1B, 0x81 }, /* 10:  12 cd/m^2 */
	{  13, 0x01, 0x61, 0x1B, 0x81 }, /* 11:  13 cd/m^2 */
	{  14, 0x01, 0x5E, 0x1B, 0x81 }, /* 12:  14 cd/m^2 */
	{  15, 0x01, 0x5A, 0x1B, 0x81 }, /* 13:  15 cd/m^2 */
	{  16, 0x01, 0x58, 0x1C, 0x81 }, /* 14:  16 cd/m^2 */
	{  17, 0x01, 0x56, 0x1C, 0x81 }, /* 15:  17 cd/m^2 */
	{  18, 0x01, 0x50, 0x1C, 0x81 }, /* 16:  19 cd/m^2 */
	{  19, 0x01, 0x4D, 0x1C, 0x81 }, /* 17:  20 cd/m^2 */
	{  20, 0x01, 0x48, 0x1D, 0x81 }, /* 18:  21 cd/m^2 */
	{  21, 0x01, 0x45, 0x1D, 0x81 }, /* 19:  22 cd/m^2 */
	{  22, 0x01, 0x3F, 0x1D, 0x81 }, /* 20:  24 cd/m^2 */
	{  23, 0x01, 0x3C, 0x1D, 0x81 }, /* 21:  25 cd/m^2 */
	{  24, 0x01, 0x36, 0x1E, 0x81 }, /* 22:  27 cd/m^2 */
	{  25, 0x01, 0x30, 0x1E, 0x81 }, /* 23:  29 cd/m^2 */
	{  26, 0x01, 0x2C, 0x1E, 0x81 }, /* 24:  30 cd/m^2 */
	{  27, 0x01, 0x26, 0x1F, 0x81 }, /* 25:  32 cd/m^2 */
	{  28, 0x01, 0x1F, 0x1F, 0x81 }, /* 26:  34 cd/m^2 */
	{  29, 0x01, 0x16, 0x20, 0x81 }, /* 27:  37 cd/m^2 */
	{  30, 0x01, 0x0F, 0x20, 0x81 }, /* 28:  39 cd/m^2 */
	{  32, 0x01, 0x09, 0x20, 0x85 }, /* 29:  41 cd/m^2 */
	{  34, 0x00, 0xFF, 0x21, 0x85 }, /* 30:  44 cd/m^2 */
	{  36, 0x00, 0xF5, 0x21, 0x85 }, /* 31:  47 cd/m^2 */
	{  38, 0x00, 0xEB, 0x21, 0x85 }, /* 32:  50 cd/m^2 */
	{  40, 0x00, 0xE1, 0x21, 0x85 }, /* 33:  53 cd/m^2 */
	{  42, 0x00, 0xD7, 0x21, 0x85 }, /* 34:  56 cd/m^2 */
	{  45, 0x00, 0xC9, 0x21, 0x85 }, /* 35:  60 cd/m^2 */
	{  48, 0x00, 0xBB, 0x21, 0x85 }, /* 36:  64 cd/m^2 */
	{  51, 0x00, 0xAD, 0x21, 0x85 }, /* 37:  68 cd/m^2 */
	{  54, 0x00, 0x99, 0x21, 0x85 }, /* 38:  72 cd/m^2 */
	{  57, 0x00, 0x99, 0x21, 0x85 }, /* 39:  77 cd/m^2 */
	{  60, 0x00, 0x99, 0x21, 0x85 }, /* 40:  82 cd/m^2 */
	{  64, 0x00, 0x99, 0x21, 0x85 }, /* 41:  87 cd/m^2 */
	{  68, 0x00, 0x99, 0x21, 0x85 }, /* 42:  93 cd/m^2 */
	{  72, 0x00, 0x99, 0x21, 0x85 }, /* 43:  98 cd/m^2 */
	{  77, 0x00, 0x99, 0x21, 0x85 }, /* 44: 105 cd/m^2 */
	{  81, 0x00, 0x99, 0x21, 0x85 }, /* 45: 111 cd/m^2 */
	{  87, 0x00, 0x99, 0x21, 0x85 }, /* 46: 119 cd/m^2 */
	{  92, 0x00, 0x99, 0x21, 0x85 }, /* 47: 126 cd/m^2 */
	{  98, 0x00, 0x99, 0x21, 0x85 }, /* 48: 134 cd/m^2 */
	{ 105, 0x00, 0x99, 0x21, 0x85 }, /* 49: 143 cd/m^2 */
	{ 111, 0x00, 0x99, 0x20, 0x85 }, /* 50: 152 cd/m^2 */
	{ 119, 0x00, 0x99, 0x20, 0x85 }, /* 51: 162 cd/m^2 */
	{ 126, 0x00, 0x99, 0x1F, 0x85 }, /* 52: 172 cd/m^2 */
	{ 134, 0x00, 0x86, 0x1F, 0x85 }, /* 53: 183 cd/m^2 */
	{ 143, 0x00, 0x71, 0x1F, 0x85 }, /* 54: 195 cd/m^2 */
	{ 151, 0x00, 0x5C, 0x1F, 0x85 }, /* 55: 207 cd/m^2 */
	{ 161, 0x00, 0x45, 0x1E, 0x85 }, /* 56: 220 cd/m^2 */
	{ 171, 0x00, 0x2B, 0x1E, 0x85 }, /* 57: 234 cd/m^2 */
	{ 182, 0x00, 0x0E, 0x1E, 0x85 }, /* 58: 249 cd/m^2 */
	{ 194, 0x00, 0x0E, 0x1E, 0x85 }, /* 59: 265 cd/m^2 (smart_acl_elvss) */
	{ 206, 0x00, 0x0E, 0x1E, 0x85 }, /* 60: 282 cd/m^2 (smart_acl_elvss) */
	{ 220, 0x00, 0x0E, 0x1D, 0x85 }, /* 61: 300 cd/m^2 (smart_acl_elvss) */
	{ 231, 0x00, 0x0E, 0x1C, 0x85 }, /* 62: 316 cd/m^2 (smart_acl_elvss) */
	{ 243, 0x00, 0x0E, 0x1C, 0x85 }, /* 63: 333 cd/m^2 (smart_acl_elvss) */
	{ 255, 0x00, 0x0E, 0x1B, 0x85 }, /* 64: 360 cd/m^2 (smart_acl_elvss) */
};

/* Stock 3.10 DSI0_UI_STANDARD_MDNIE (default UI_APP + STANDARD_MODE) */
static const u8 ana38401_mdnie_ui_standard_1[] = {
	0xB9, /* Start offset 0x08A8 */
	0x20, 0x67, 0xa9, 0x17, 0x29, 0x19, 0x27,
	0x00, 0x59, 0x0b, 0x00, 0x31, 0xf4, 0x00, 0x51, 0xec, 0x00, 0x34, 0x83,
	0xff, 0x50, 0x60, 0xff, 0xff, 0x00, 0xff, 0x00, 0xff, 0xff, 0xff, 0xff,
	0x00, 0xe6, 0xef, 0x30, 0xe6, 0x38, 0xfb, 0x00, 0x5c, 0xd5, 0xe6, 0x38,
	0xee, 0x3a, 0xed, 0x43, 0x53, 0xd2, 0xff, 0x00, 0xfb, 0x00, 0xf2, 0x00,
};

static const u8 ana38401_mdnie_ui_standard_2[] = {
	0xB9, /* Start offset 0x0842 */
	0x01, 0x00, 0x3c, 0x98, 0x24, 0x00, 0xb3, 0x01, 0x0e, 0x01, 0x00, 0x66,
	0x17, 0x03, 0x96, 0x00, 0xff, 0x00, 0x00, 0x07, 0xff, 0x07, 0xff, 0x14,
	0x00, 0x0a, 0x00, 0x32, 0x01, 0xf4, 0x0b, 0x8a, 0x20, 0x2d, 0x6e, 0x99,
	0x1b, 0x17, 0x14, 0x1e, 0x02, 0x5f, 0x02, 0xc8, 0x03, 0x33, 0x02, 0x22,
	0x10, 0x10, 0x07, 0x07, 0x01, 0x00,
	0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20,
	0x02, 0x1b, 0x02, 0x1b, 0x02, 0x1b, 0x02, 0x1b,
	0x09, 0xa6, 0x09, 0xa6, 0x09, 0xa6, 0x09, 0xa6,
	0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20,
	0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20,
	0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0xFF,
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

static int ana38401_send_gamma(struct mipi_dsi_device *dsi,
			       const u8 gamma[ANA38401_GAMMA_SET_MAX])
{
	u8 buf[1 + ANA38401_GAMMA_SET_MAX];

	buf[0] = 0x83;
	memcpy(&buf[1], gamma, ANA38401_GAMMA_SET_MAX);
	return ana38401_dsi_write_type(dsi, MIPI_DSI_DCS_LONG_WRITE,
				       buf, sizeof(buf));
}

static void ana38401_load_mtp(struct ana38401_panel *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi[0];
	static const u8 offsets[4] = { 0x5a, 0x62, 0x6a, 0x72 };
	u8 tail[5] = { 0 };
	u8 req[2];
	int i, ret;
	bool any_nonzero = false, any_nonff = false;

	if (ctx->mtp_loaded)
		return;

	for (i = 0; i < 4; i++) {
		u8 pos[2] = { 0xb0, offsets[i] };

		ret = ana38401_dsi_write_type(dsi, MIPI_DSI_DCS_SHORT_WRITE_PARAM,
					      pos, sizeof(pos));
		if (ret < 0)
			return;
		req[0] = 0xd8;
		req[1] = 8;
		ret = mipi_dsi_generic_read(dsi, req, sizeof(req),
					    &ctx->mtp_orig[i * 8], 8);
		if (ret < 8) {
			dev_warn(&dsi->dev,
				 "ANA38401 MTP read @0x%02x failed: %d\n",
				 offsets[i], ret);
			return;
		}
	}

	/* Read last MTP byte (0x7a) + 4-byte mDNIe X/Y coordinates (0x7b..0x7e) */
	ret = ana38401_dcs_short1(dsi, 0xb0, 0x7a);
	if (ret < 0)
		return;
	req[0] = 0xd8;
	req[1] = sizeof(tail);
	ret = mipi_dsi_generic_read(dsi, req, sizeof(req), tail, sizeof(tail));
	if (ret < (int)sizeof(tail)) {
		dev_warn(&dsi->dev, "ANA38401 MTP tail read @0x7a failed: %d\n", ret);
		return;
	}
	ctx->mtp_orig[32] = tail[0];
	memcpy(ctx->mdnie_xy, &tail[1], sizeof(ctx->mdnie_xy));

	for (i = 0; i < ANA38401_GAMMA_SET_MAX; i++) {
		if (ctx->mtp_orig[i] != 0x00)
			any_nonzero = true;
		if (ctx->mtp_orig[i] != 0xff)
			any_nonff = true;
	}
	if (!any_nonzero || !any_nonff) {
		dev_warn(&dsi->dev, "ANA38401 MTP invalid (all-00/ff), skipping\n");
		return;
	}

	ret = ana38401_smart_dimming_init(ctx->mtp_orig, ctx->gamma_tables);
	if (ret) {
		dev_warn(&dsi->dev, "ANA38401 smart dimming init failed: %d\n", ret);
		return;
	}

	ctx->mtp_loaded = true;
	dev_info(&dsi->dev, "ANA38401 MTP: %*ph\n",
		 ANA38401_GAMMA_SET_MAX, ctx->mtp_orig);
	dev_info(&dsi->dev, "ANA38401 mDNIe X=%u Y=%u\n",
		 (ctx->mdnie_xy[0] << 8) | ctx->mdnie_xy[1],
		 (ctx->mdnie_xy[2] << 8) | ctx->mdnie_xy[3]);
	dev_info(&dsi->dev, "ANA38401 gamma[52]: %*ph\n",
		 ANA38401_GAMMA_SET_MAX, ctx->gamma_tables[52]);
	dev_info(&dsi->dev, "ANA38401 gamma[64]: %*ph\n",
		 ANA38401_GAMMA_SET_MAX, ctx->gamma_tables[64]);
}

static int ana38401_send_mdnie(struct ana38401_panel *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi[0];
	int ret;

	ret = ana38401_dcs_short1(dsi, 0xb0, 0xa8);
	if (ret)
		return ret;
	ret = ana38401_dsi_write_type(dsi, MIPI_DSI_DCS_LONG_WRITE,
				      ana38401_mdnie_ui_standard_1,
				      sizeof(ana38401_mdnie_ui_standard_1));
	if (ret)
		return ret;

	ret = ana38401_dcs_short1(dsi, 0xb0, 0x42);
	if (ret)
		return ret;
	return ana38401_dsi_write_type(dsi, MIPI_DSI_DCS_LONG_WRITE,
				       ana38401_mdnie_ui_standard_2,
				       sizeof(ana38401_mdnie_ui_standard_2));
}

static int ana38401_apply_brightness(struct ana38401_panel *ctx,
				     unsigned int idx, bool force)
{
	struct mipi_dsi_device *dsi = ctx->dsi[0];
	const struct ana38401_bl_entry *e;
	u8 aid_cmd[4];
	u8 elvss_cmd[2];
	u8 caps_cmd[2];
	int ret;

	if (!force && (int)idx == ctx->last_bl_idx)
		return 0;

	e = &ana38401_bl_table[idx];

	/* Send brightness updates in HS mode */
	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	aid_cmd[0] = 0x90;
	aid_cmd[1] = e->aid_hi;
	aid_cmd[2] = 0x00;
	aid_cmd[3] = e->aid_lo;
	ret = ana38401_dsi_write_type(dsi, MIPI_DSI_DCS_LONG_WRITE,
				      aid_cmd, sizeof(aid_cmd));
	if (ret)
		return ret;

	ret = ana38401_dcs_short1(dsi, 0xb0, 0x67);
	if (ret)
		return ret;
	elvss_cmd[0] = 0xb2;
	elvss_cmd[1] = e->elvss;
	ret = ana38401_dsi_write_type(dsi, MIPI_DSI_DCS_LONG_WRITE,
				      elvss_cmd, sizeof(elvss_cmd));
	if (ret)
		return ret;

	ret = ana38401_dcs_short1(dsi, 0xb0, 0x6d);
	if (ret)
		return ret;
	caps_cmd[0] = 0xb2;
	caps_cmd[1] = e->caps;
	ret = ana38401_dsi_write_type(dsi, MIPI_DSI_DCS_LONG_WRITE,
				      caps_cmd, sizeof(caps_cmd));
	if (ret)
		return ret;

	/* Calibrated smart-dimming gamma for this luminance step */
	if (ctx->mtp_loaded) {
		ret = ana38401_send_gamma(dsi, ctx->gamma_tables[idx]);
		if (ret)
			return ret;
	}

	/* Commit brightness update */
	ret = ana38401_dcs_short1(dsi, 0xb0, 0x35);
	if (ret)
		return ret;
	ret = ana38401_dcs_long(dsi, 0xb2, 0x01);
	if (ret)
		return ret;

	ctx->last_bl_idx = idx;
	return 0;
}

static int ana38401_on(struct ana38401_panel *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi[0];
	unsigned int init_bl_idx;
	int ret;

	/* Init commands are sent over left (master) DSI in LP mode */
	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	/* Wait 57ms after LP11 before DCS init (qcom,mdss-dsi-init-delay-us) */
	usleep_range(57000, 60000);

	/*
	 * Stock 3.10 manufacture_read_pre_tx_cmds + one-time boot ID/MTP read.
	 * Subsequent wakes skip BTA reads and execute the clean on-command
	 * sequence without interruption.
	 */
	if (!ctx->mtp_loaded) {
		u8 id[3] = { 0 };
		int r0, r1, r2;

		ret = ana38401_dcs_short1(dsi, 0xb0, 0x34);
		if (ret)
			return ret;
		ret = ana38401_dcs_long(dsi, 0xb2, 0x64, 0x00);
		if (ret)
			return ret;

		ret = ana38401_dcs_short1(dsi, 0xb0, 0xd9);
		if (ret)
			return ret;
		ret = ana38401_dcs_long(dsi, 0xb1, 0x08);
		if (ret)
			return ret;

		ret = ana38401_dcs_short1(dsi, 0xb0, 0x51);
		if (ret)
			return ret;
		ret = ana38401_dcs_long(dsi, 0xb1, 0x06);
		if (ret)
			return ret;

		ret = ana38401_dcs_short1(dsi, 0xb0, 0x75);
		if (ret)
			return ret;
		ret = ana38401_dcs_long(dsi, 0xb2, 0x28);
		if (ret)
			return ret;

		r0 = mipi_dsi_dcs_read(dsi, 0xda, &id[0], 1);
		r1 = mipi_dsi_dcs_read(dsi, 0xdb, &id[1], 1);
		r2 = mipi_dsi_dcs_read(dsi, 0xdc, &id[2], 1);
		dev_info(&dsi->dev, "ANA38401 ID=%02x%02x%02x (r=%d,%d,%d)\n",
			 id[0], id[1], id[2], r0, r1, r2);

		/* Read factory MTP gamma calibration & build 65 tables */
		ana38401_load_mtp(ctx);
	}

	/* Check fail off */
	ret = ana38401_dcs_short1(dsi, 0xb0, 0x34);
	if (ret)
		return ret;
	ret = ana38401_dcs_long(dsi, 0xb2, 0x64, 0x00);
	if (ret)
		return ret;

	/* INTR setting */
	ret = ana38401_dcs_short1(dsi, 0xb0, 0x75);
	if (ret)
		return ret;
	ret = ana38401_dcs_long(dsi, 0xb2, 0x28);
	if (ret)
		return ret;

	/* Anapass compression mode setting */
	ret = ana38401_dcs_short1(dsi, 0xb0, 0xd9);
	if (ret)
		return ret;
	ret = ana38401_dcs_long(dsi, 0xb1, 0x08);
	if (ret)
		return ret;

	/* Dual DSI setting */
	ret = ana38401_dcs_short1(dsi, 0xb0, 0x51);
	if (ret)
		return ret;
	ret = ana38401_dcs_long(dsi, 0xb1, 0x06);
	if (ret)
		return ret;

	/* TSP_HTE / TSP_VTE & Tear Scanline 1526 */
	ret = ana38401_dcs_short1(dsi, 0xb0, 0x7f);
	if (ret)
		return ret;
	ret = ana38401_dcs_long(dsi, 0xb2, 0x15);
	if (ret)
		return ret;
	ret = ana38401_dcs_long(dsi, 0x44, 0x05, 0xf6);
	if (ret)
		return ret;

	/* Gamma offset index setting */
	ret = ana38401_dcs_short1(dsi, 0xb0, 0xbc);
	if (ret)
		return ret;
	ret = ana38401_dcs_long(dsi, 0xb2, 0x04);
	if (ret)
		return ret;

	/* Brightness condition set (calibrated 360 nit gamma from factory MTP) */
	if (ctx->mtp_loaded) {
		ret = ana38401_send_gamma(dsi, ctx->gamma_tables[ANA38401_LUMINANCE_MAX - 1]);
	} else {
		ret = ana38401_dcs_long(dsi, 0x83,
					0x80, 0x80, 0x80,
					0x80, 0x80, 0x80,
					0x80, 0x00, 0x80,
					0x80, 0x00, 0x80,
					0x80, 0x80, 0x80,
					0x80, 0x80, 0x80,
					0x00, 0x80, 0x80,
					0x00, 0x80, 0x80,
					0x80, 0x80, 0x80,
					0x80, 0x80, 0x00,
					0x80, 0x80, 0x00);
	}
	if (ret)
		return ret;

	/* AID 360 nit */
	ret = ana38401_dcs_long(dsi, 0x90, 0x00, 0x00, 0x0e);
	if (ret)
		return ret;

	/* 360 nit smart_acl_elvss */
	ret = ana38401_dcs_short1(dsi, 0xb0, 0x67);
	if (ret)
		return ret;
	ret = ana38401_dcs_long(dsi, 0xb2, 0x1b);
	if (ret)
		return ret;

	/* 32 Frame Avg at ACL on (stock default acl_status = 1) */
	ret = ana38401_dcs_short1(dsi, 0xb0, 0x4d);
	if (ret)
		return ret;
	ret = ana38401_dcs_long(dsi, 0xb2, 0x05);
	if (ret)
		return ret;

	/* ACL on (15% default) */
	ret = ana38401_dcs_short1(dsi, 0xb0, 0x36);
	if (ret)
		return ret;
	ret = ana38401_dcs_long(dsi, 0xb2, 0x12);
	if (ret)
		return ret;

	/* CAPS on */
	ret = ana38401_dcs_short1(dsi, 0xb0, 0x6d);
	if (ret)
		return ret;
	ret = ana38401_dcs_long(dsi, 0xb2, 0x85);
	if (ret)
		return ret;

	/* Update key */
	ret = ana38401_dcs_short1(dsi, 0xb0, 0x35);
	if (ret)
		return ret;
	ret = ana38401_dcs_long(dsi, 0xb2, 0x01);
	if (ret)
		return ret;

	/* UPLL_F = 35 (181ms settle) */
	ret = ana38401_dcs_short1(dsi, 0xb0, 0xd0);
	if (ret)
		return ret;
	ret = ana38401_dcs_long(dsi, 0xb1, 0x1d);
	if (ret)
		return ret;
	msleep(181);

	/* Display On (50ms settle) */
	ret = ana38401_dcs_short0(dsi, MIPI_DCS_SET_DISPLAY_ON);
	if (ret)
		return ret;
	msleep(50);

	/* Set TE Enable (LP mode from qcom,mdss-dsi-on-command) */
	ret = ana38401_dcs_long(dsi, MIPI_DCS_SET_TEAR_ON, 0x00);
	if (ret)
		return ret;

	/*
	 * Stock 3.10 mdss_dsi_unblank() sends SET_TEAR_ON (0x35 00) in HS mode,
	 * followed by mdss_samsung_panel_on_post() applying saved brightness
	 * and TCON mDNIe (0xB9) before the first frame streams.
	 */
	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	ret = ana38401_dcs_short1(dsi, MIPI_DCS_SET_TEAR_ON, 0x00);
	if (ret)
		return ret;

	if (ctx->panel.backlight && ctx->panel.backlight->props.brightness > 0)
		init_bl_idx = ana38401_bl_to_idx(ctx->panel.backlight->props.brightness);
	else
		init_bl_idx = ctx->saved_bl_idx;

	ret = ana38401_apply_brightness(ctx, init_bl_idx, true);
	if (ret)
		return ret;

	return ana38401_send_mdnie(ctx);
}

static int ana38401_off(struct ana38401_panel *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi[0];

	/* Off commands are sent in HS mode */
	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	ana38401_dcs_long(dsi, MIPI_DCS_SET_TEAR_OFF, 0x00);
	ana38401_dcs_short0(dsi, MIPI_DCS_SET_DISPLAY_OFF);
	msleep(100);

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
	.clock = 298368,
	.hdisplay = 2048,
	.hsync_start = 2048 + 32,
	.hsync_end = 2048 + 32 + 424,
	.htotal = 3200,
	.vdisplay = 1536,
	.vsync_start = 1536 + 10,
	.vsync_end = 1536 + 10 + 2,
	.vtotal = 1554,
	.width_mm = 196,
	.height_mm = 147,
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
	{ .compatible = "samsung,ana38401-ams968hh01" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, ana38401_of_match);

static struct mipi_dsi_driver ana38401_driver = {
	.probe = ana38401_probe,
	.remove = ana38401_remove,
	.driver = {
		.name = "panel-samsung-ana38401",
		.of_match_table = ana38401_of_match,
	},
};
module_mipi_dsi_driver(ana38401_driver);

MODULE_DESCRIPTION("Samsung AMS968HH01 / ANA38401 QXGA dual-DSI AMOLED panel driver");
MODULE_LICENSE("GPL");
