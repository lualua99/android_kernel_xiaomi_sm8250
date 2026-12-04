// SPDX-License-Identifier: GPL-2.0-only
/*
 * Xiaomi Redmi K40 / alioth (SM8250) panel: k11a 38 08 0a, 1080x2400 AMOLED,
 * DSC command mode.  Ported from the vendor 4.19 panel description in
 * arch/arm64/boot/dts/vendor/qcom/dsi-panel-k11a-38-08-0a-dsc-cmd.dtsi.
 *
 * The vendor stack is the downstream SDE one; here the panel is a plain
 * drm_panel on dsi0 and the upstream msm/dpu1 stack drives it.  The DSC high
 * level fields are handed to the DSI host through mipi_dsi_device.dsc, which
 * msm turns into a drm_dsc_config (the rate control tables themselves are
 * filled by dsi_populate_dsc_params()).
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/regulator/consumer.h>
#include <linux/swab.h>

#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>

#include <video/mipi_display.h>

struct k11a_panel {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct regulator_bulk_data supplies[2];
	struct gpio_desc *reset_gpio;
	struct drm_dsc_config dsc;
	bool prepared;
};

static inline struct k11a_panel *to_k11a_panel(struct drm_panel *panel)
{
	return container_of(panel, struct k11a_panel, panel);
}

#define dsi_dcs_write_seq(dsi, seq...) do {				\
		static const u8 d[] = { seq };				\
		int ret;						\
		ret = mipi_dsi_dcs_write_buffer(dsi, d, ARRAY_SIZE(d));	\
		if (ret < 0)						\
			return ret;					\
	} while (0)

static void k11a_panel_reset(struct k11a_panel *ctx)
{
	/* vendor qcom,mdss-dsi-reset-sequence = <0 12>, <1 10> */
	if (!ctx->reset_gpio)
		return;

	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(12000, 13000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(10000, 11000);
}

/* The vendor PPS table, only kept to report how far the kernel's own packing
 * (which is what the DPU's DSC encoder is programmed with) differs from it. */
static const u8 k11a_pps_vendor[128] = {
	0x11, 0x00, 0x00, 0x89, 0x30, 0x80, 0x09, 0x60,
	0x04, 0x38, 0x00, 0x08, 0x02, 0x1c, 0x02, 0x1c,
	0x02, 0x00, 0x02, 0x0e, 0x00, 0x20, 0x00, 0xbb,
	0x00, 0x07, 0x00, 0x0c, 0x0d, 0xb7, 0x0c, 0xb7,
	0x18, 0x00, 0x10, 0xf0, 0x03, 0x0c, 0x20, 0x00,
	0x06, 0x0b, 0x0b, 0x33, 0x0e, 0x1c, 0x2a, 0x38,
	0x46, 0x54, 0x62, 0x69, 0x70, 0x77, 0x79, 0x7b,
	0x7d, 0x7e, 0x01, 0x02, 0x01, 0x00, 0x09, 0x40,
	0x09, 0xbe, 0x19, 0xfc, 0x19, 0xfa, 0x19, 0xf8,
	0x1a, 0x38, 0x1a, 0x78, 0x1a, 0xb6, 0x2a, 0xf6,
	0x2b, 0x34, 0x2b, 0x74, 0x3b, 0x74, 0x6b, 0xf4,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

/*
 * Send the PPS built from the very same drm_dsc_config the DPU's DSC encoder
 * was programmed with.  Sending the vendor's static table instead only works
 * while every derived field (rate control tables, delays, offsets) happens to
 * match what dsi_populate_dsc_params() computed; if one differs the panel
 * decodes with different parameters than the encoder used, which looks like
 * correct frame pacing but garbage pixels.
 */
static int k11a_panel_send_pps(struct k11a_panel *ctx)
{
	struct drm_dsc_picture_parameter_set pps;
	u8 buf[1 + sizeof(pps)];
	int i, first = -1;

	BUILD_BUG_ON(sizeof(pps) != sizeof(k11a_pps_vendor));

	drm_dsc_pps_payload_pack(&pps, &ctx->dsc);
	memcpy(buf + 1, &pps, sizeof(pps));
	buf[0] = 0x9e;

	for (i = 0; i < ARRAY_SIZE(k11a_pps_vendor); i++) {
		if (k11a_pps_vendor[i] != buf[1 + i]) {
			first = i;
			break;
		}
	}

	pr_info("k11a: pps from kernel config, first diff vs vendor = %d (0x%02x vs 0x%02x)\n",
		first, first >= 0 ? buf[1 + first] : 0,
		first >= 0 ? k11a_pps_vendor[first] : 0);

	return mipi_dsi_dcs_write_buffer(ctx->dsi, buf, sizeof(buf));
}

static int k11a_panel_on(struct k11a_panel *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	int ret;

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	ret = mipi_dsi_dcs_exit_sleep_mode(dsi);
	if (ret < 0)
		return ret;
	usleep_range(10000, 11000);

	/* TE on */
	dsi_dcs_write_seq(dsi, 0x35, 0x00);

	/*
	 * Diagnostic: DSC is switched off (see the probe), so the host sends an
	 * uncompressed RGB888 stream and the panel must not enable its decoder.
	 * If the screen now shows what the framebuffer holds, the DPU/DSI data
	 * path is fine and the corruption is in the DSC path; if it still shows
	 * noise, the corruption is before the DSC encoder.
	 */
	if (ctx->dsi->dsc) {
		dsi_dcs_write_seq(dsi, 0x9d, 0x01);
		ret = k11a_panel_send_pps(ctx);
		if (ret < 0)
			return ret;
	} else {
		/*
		 * The bootloader leaves the panel's decoder enabled (it drives
		 * the splash with DSC), and that state survives into Linux, so
		 * it must be turned off explicitly - otherwise uncompressed
		 * pixels are still fed to the DSC decoder and the screen shows
		 * exactly the same garbage as with DSC on.
		 */
		dsi_dcs_write_seq(dsi, 0x9d, 0x00);
	}

	/* CASET / PASET */
	dsi_dcs_write_seq(dsi, 0x2a, 0x00, 0x00, 0x04, 0x37);
	dsi_dcs_write_seq(dsi, 0x2b, 0x00, 0x00, 0x09, 0x5f);

	/* 11-bit dimming */
	dsi_dcs_write_seq(dsi, 0xf0, 0x5a, 0x5a);
	dsi_dcs_write_seq(dsi, 0xb0, 0x01);
	dsi_dcs_write_seq(dsi, 0xb7, 0x4f);
	dsi_dcs_write_seq(dsi, 0xf0, 0xa5, 0xa5);

	/* Err FG */
	dsi_dcs_write_seq(dsi, 0xf0, 0x5a, 0x5a);
	dsi_dcs_write_seq(dsi, 0xb0, 0x02);
	dsi_dcs_write_seq(dsi, 0xec, 0x00, 0xc0, 0xc3, 0x43);
	dsi_dcs_write_seq(dsi, 0xb0, 0x0d);
	dsi_dcs_write_seq(dsi, 0xec, 0x19);
	dsi_dcs_write_seq(dsi, 0xb0, 0x06);
	dsi_dcs_write_seq(dsi, 0xe4, 0xd0);
	dsi_dcs_write_seq(dsi, 0xf0, 0xa5, 0xa5);

	/* Ripple improvement */
	dsi_dcs_write_seq(dsi, 0xf0, 0x5a, 0x5a);
	dsi_dcs_write_seq(dsi, 0xb0, 0x36);
	dsi_dcs_write_seq(dsi, 0xd3, 0x0f);
	dsi_dcs_write_seq(dsi, 0xf7, 0x03);
	dsi_dcs_write_seq(dsi, 0xf0, 0xa5, 0xa5);

	/* OFC (MIPI 1100Mbps/lane, OSC 108.5MHz) */
	dsi_dcs_write_seq(dsi, 0xf0, 0x5a, 0x5a);
	dsi_dcs_write_seq(dsi, 0xfc, 0x5a, 0x5a);
	dsi_dcs_write_seq(dsi, 0xb0, 0x01);
	dsi_dcs_write_seq(dsi, 0xe4, 0xa6, 0x75, 0xa3);
	dsi_dcs_write_seq(dsi, 0xe9, 0x11, 0x75, 0xa6, 0x75, 0xa3, 0x8d,
			  0x06, 0x20, 0x8c, 0xa2, 0x4e, 0x00, 0x32, 0x32);
	dsi_dcs_write_seq(dsi, 0xfc, 0xa5, 0xa5);
	dsi_dcs_write_seq(dsi, 0xf0, 0xa5, 0xa5);

	/* tsp_vsync / tsp_hsync */
	dsi_dcs_write_seq(dsi, 0xf0, 0x5a, 0x5a);
	dsi_dcs_write_seq(dsi, 0xdf, 0x83, 0x00, 0x10);
	dsi_dcs_write_seq(dsi, 0xb0, 0x01);
	dsi_dcs_write_seq(dsi, 0xe6, 0x01);
	dsi_dcs_write_seq(dsi, 0xf0, 0xa5, 0xa5);

	/* flicker */
	dsi_dcs_write_seq(dsi, 0xf0, 0x5a, 0x5a);
	dsi_dcs_write_seq(dsi, 0xb0, 0x08);
	dsi_dcs_write_seq(dsi, 0xd4, 0x05);
	dsi_dcs_write_seq(dsi, 0xf0, 0xa5, 0xa5);

	/* Hporch */
	dsi_dcs_write_seq(dsi, 0xf0, 0x5a, 0x5a);
	dsi_dcs_write_seq(dsi, 0xfc, 0x5a, 0x5a);
	dsi_dcs_write_seq(dsi, 0xb0, 0x16);
	dsi_dcs_write_seq(dsi, 0xd1, 0x2e);
	dsi_dcs_write_seq(dsi, 0xfc, 0xa5, 0xa5);
	msleep(90);
	dsi_dcs_write_seq(dsi, 0xf0, 0xa5, 0xa5);

	/* dimming */
	dsi_dcs_write_seq(dsi, 0xf0, 0x5a, 0x5a);
	dsi_dcs_write_seq(dsi, 0xb0, 0x06);
	dsi_dcs_write_seq(dsi, 0xb7, 0x10);
	dsi_dcs_write_seq(dsi, 0xb0, 0x05);
	dsi_dcs_write_seq(dsi, 0xb7, 0x93);
	dsi_dcs_write_seq(dsi, 0xf0, 0xa5, 0xa5);

	/* write control display (dimming) + a sane brightness so the panel is lit */
	dsi_dcs_write_seq(dsi, 0x53, 0x20);
	dsi_dcs_write_seq(dsi, 0x51, 0x07, 0xff);

	ret = mipi_dsi_dcs_set_display_on(dsi);
	if (ret < 0)
		return ret;

	/* 120 Hz frequency select */
	dsi_dcs_write_seq(dsi, 0x60, 0x00);

	return 0;
}

static int k11a_panel_off(struct k11a_panel *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	int ret;

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	ret = mipi_dsi_dcs_set_display_off(dsi);
	if (ret < 0)
		return ret;
	usleep_range(20000, 21000);

	dsi_dcs_write_seq(dsi, 0x53, 0x20);

	ret = mipi_dsi_dcs_enter_sleep_mode(dsi);
	if (ret < 0)
		return ret;
	msleep(120);

	return 0;
}

static int k11a_panel_prepare(struct drm_panel *panel)
{
	struct k11a_panel *ctx = to_k11a_panel(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	if (ctx->prepared)
		return 0;

	pr_info("k11a: prepare\n");

	ret = regulator_bulk_enable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret < 0) {
		dev_err(dev, "Failed to enable supplies: %d\n", ret);
		return ret;
	}

	k11a_panel_reset(ctx);

	ret = k11a_panel_on(ctx);
	if (ret < 0) {
		dev_err(dev, "Failed to initialize panel: %d\n", ret);
		if (ctx->reset_gpio)
			gpiod_set_value_cansleep(ctx->reset_gpio, 0);
		regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
		return ret;
	}

	ctx->prepared = true;
	pr_info("k11a: panel on done\n");
	return 0;
}

static int k11a_panel_unprepare(struct drm_panel *panel)
{
	struct k11a_panel *ctx = to_k11a_panel(panel);
	int ret;

	if (!ctx->prepared)
		return 0;

	ret = k11a_panel_off(ctx);
	if (ret < 0)
		dev_err(&ctx->dsi->dev, "Failed to un-initialize panel: %d\n", ret);

	regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
	ctx->prepared = false;
	return 0;
}

/*
 * 1080x2416 @ ~68 Hz.  With DSC switched off (diagnostic) the stream is
 * uncompressed RGB888, so pclk * 24 / (8 * 4 lanes) must stay inside the
 * panel's 1.1 Gbps/lane link budget: 183.333 MHz * 24 / 32 = 137.5 MHz byte
 * clock = exactly 1.1 Gbps per lane.
 */
static const struct drm_display_mode k11a_panel_mode = {
	.clock = 183333,
	.hdisplay = 1080,
	.hsync_start = 1080 + 16,
	.hsync_end = 1080 + 16 + 8,
	.htotal = 1080 + 16 + 8 + 8,
	.vdisplay = 2400,
	.vsync_start = 2400 + 4,
	.vsync_end = 2400 + 4 + 4,
	.vtotal = 2400 + 4 + 4 + 8,
	.width_mm = 70,
	.height_mm = 155,
};

static int k11a_panel_get_modes(struct drm_panel *panel,
				struct drm_connector *connector)
{
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, &k11a_panel_mode);
	if (!mode)
		return -ENOMEM;

	mode->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	drm_mode_set_name(mode);
	connector->display_info.width_mm = mode->width_mm;
	connector->display_info.height_mm = mode->height_mm;
	drm_mode_probed_add(connector, mode);

	return 1;
}

static const struct drm_panel_funcs k11a_panel_funcs = {
	.prepare = k11a_panel_prepare,
	.unprepare = k11a_panel_unprepare,
	.get_modes = k11a_panel_get_modes,
};

static int k11a_panel_bl_update_status(struct backlight_device *bl)
{
	struct mipi_dsi_device *dsi = bl_get_data(bl);
	u16 brightness = backlight_get_brightness(bl);

	/* 12-bit DCS brightness, big-endian */
	return mipi_dsi_dcs_set_display_brightness(dsi, swab16(brightness));
}

static const struct backlight_ops k11a_panel_bl_ops = {
	.update_status = k11a_panel_bl_update_status,
};

static struct backlight_device *
k11a_create_backlight(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_PLATFORM,
		.brightness = 0x7ff,
		.max_brightness = 0xfff,
	};

	return devm_backlight_device_register(dev, dev_name(dev), dev, dsi,
					      &k11a_panel_bl_ops, &props);
}

static int k11a_panel_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct k11a_panel *ctx;
	int ret;

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	pr_info("k11a: probe start\n");

	ctx->supplies[0].supply = "vddio";
	ctx->supplies[1].supply = "vci";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ctx->supplies),
				      ctx->supplies);
	if (ret < 0) {
		/* dev_err_probe() is silent for -EPROBE_DEFER, and a panel that
		 * defers forever is otherwise invisible in the log. */
		if (ret == -EPROBE_DEFER)
			pr_info("k11a: supplies deferred\n");
		return dev_err_probe(dev, ret, "Failed to get supplies\n");
	}

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->reset_gpio)) {
		ret = PTR_ERR(ctx->reset_gpio);

		/*
		 * The TLMM never probes on this board (pinctrl-sm8250 wants three
		 * named tiles the vendor DTB does not describe), so the reset line
		 * cannot be claimed.  The panel is already initialised and showing
		 * the bootloader splash, so carry on without reset control instead
		 * of blocking the whole display chain on the pinctrl driver.
		 */
		if (ret == -EPROBE_DEFER || ret == -ENOENT) {
			pr_info("k11a: no reset gpio (%d), continuing without it\n",
				ret);
			ctx->reset_gpio = NULL;
		} else {
			return dev_err_probe(dev, ret, "Failed to get reset-gpios\n");
		}
	}

	pr_info("k11a: supplies and reset gpio ok\n");

	/* DSC high level config; msm fills the rate-control tables. */
	ctx->dsc.dsc_version_major = 1;
	ctx->dsc.dsc_version_minor = 1;
	ctx->dsc.bits_per_component = 8;
	ctx->dsc.bits_per_pixel = 8 << 4;
	ctx->dsc.slice_width = 540;
	ctx->dsc.slice_height = 8;
	ctx->dsc.pic_width = 1080;
	ctx->dsc.pic_height = 2400;
	ctx->dsc.slice_count = 2;
	/*
	 * One slice per DSI packet.  The vendor DT says slice-per-pkt = 2, but
	 * the bootloader - the only stack that demonstrably drives this panel
	 * correctly - programs WC = 541 and pkt_per_line = 2, i.e. two packets
	 * of one slice each per line.  With two slices per packet (WC = 1081)
	 * the whole DSI/DPU pipeline stays healthy while the panel decodes
	 * structureless noise.
	 */
	ctx->dsc.slice_per_pkt = 1;
	ctx->dsc.block_pred_enable = true;
	ctx->dsc.line_buf_depth = 9;

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	/* command mode: no MIPI_DSI_MODE_VIDEO*; LPM is toggled in on/off */
	dsi->mode_flags = 0;
	/*
	 * Diagnostic: hand the panel no DSC config, so msm drives the DSI in
	 * plain uncompressed command mode and the DPU never enables its DSC
	 * encoder.  Everything else (timings, panel init sequence, link rate)
	 * stays as before, so a correct picture here means the corruption was
	 * introduced by the DSC encode/decode path.  Restore &ctx->dsc (and the
	 * 120 Hz mode) once that is settled.
	 */
	dsi->dsc = NULL;

	drm_panel_init(&ctx->panel, dev, &k11a_panel_funcs,
		       DRM_MODE_CONNECTOR_DSI);

	ctx->panel.backlight = k11a_create_backlight(dsi);
	if (IS_ERR(ctx->panel.backlight)) {
		ret = PTR_ERR(ctx->panel.backlight);
		if (ret == -EPROBE_DEFER)
			pr_info("k11a: backlight deferred\n");
		return dev_err_probe(dev, ret, "Failed to create backlight\n");
	}

	drm_panel_add(&ctx->panel);
	pr_info("k11a: panel registered, attaching to dsi host\n");

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		if (ret == -EPROBE_DEFER)
			pr_info("k11a: dsi attach deferred\n");
		dev_err(dev, "Failed to attach to DSI host: %d\n", ret);
		drm_panel_remove(&ctx->panel);
		return ret;
	}

	pr_info("k11a: probe done\n");

	return 0;
}

static void k11a_panel_remove(struct mipi_dsi_device *dsi)
{
	struct k11a_panel *ctx = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id k11a_panel_of_match[] = {
	{ .compatible = "xiaomi,k11a-38-08-0a" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, k11a_panel_of_match);

static struct mipi_dsi_driver k11a_panel_driver = {
	.probe = k11a_panel_probe,
	.remove = k11a_panel_remove,
	.driver = {
		.name = "panel-xiaomi-k11a",
		.of_match_table = k11a_panel_of_match,
	},
};
module_mipi_dsi_driver(k11a_panel_driver);

MODULE_AUTHOR("lualua99");
MODULE_DESCRIPTION("DRM panel driver for the Xiaomi k11a AMOLED DSI panel");
MODULE_LICENSE("GPL v2");
