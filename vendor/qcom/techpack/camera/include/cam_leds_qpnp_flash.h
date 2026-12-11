/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * alioth 6.1: stand-in for 4.19's <linux/leds-qpnp-flash.h>.
 *
 * cam_flash_dev.h includes that header for a single symbol,
 * qpnp_flash_led_prepare().  The header belongs to the QTI SPMI flash LED
 * driver (4.19 drivers/leds/leds-qpnp-flash-v2.c + leds-qpnp-flash-common.c),
 * which is an external driver that has not been ported to this 6.1 tree -
 * drivers/leds/ here is plain upstream and has no CONFIG_LEDS_QPNP_FLASH_V2
 * and no CONFIG_LEDS_QTI_FLASH.
 *
 * The 4.19 header already had exactly this shape: a real prototype when the
 * LED driver is compiled in, and an -ENODEV stub otherwise.  So this is not a
 * behaviour change - it reproduces 4.19's "LED driver absent" build, which is
 * the configuration alioth is in until the flash LED driver lands in its own
 * worktree.  With the stub:
 *
 *   - cam_flash_dev.h still has struct led_trigger pointers (linux/leds.h),
 *     so the sub-device registers and its video node appears;
 *   - cam_flash_core.c's qpnp_flash_led_prepare() calls return -ENODEV, which
 *     the callers already handle (they only log and continue);
 *   - cam_res_mgr_led_trigger_register() is the standard led-trigger API and
 *     keeps working regardless.
 *
 * When CONFIG_LEDS_QPNP_FLASH_V2 (or a Kconfig alias for it) becomes
 * available in this tree, define SPECTRA_CAMERA_HAVE_QPNP_FLASH and this
 * header will defer to the real one.
 *
 * Copyright (c) 2026 The alioth 4.19->6.1 port.
 */

#ifndef _CAM_LEDS_QPNP_FLASH_H_
#define _CAM_LEDS_QPNP_FLASH_H_

#include <linux/errno.h>
#include <linux/leds.h>

/*
 * Kept identical to the 4.19 uapi-less vendor header so call sites do not
 * change: ENABLE_REGULATOR / DISABLE_REGULATOR / QUERY_MAX_AVAIL_CURRENT /
 * QUERY_MAX_CURRENT are the "options" bits cam_flash_core.c passes in.
 */
#define ENABLE_REGULATOR		BIT(0)
#define DISABLE_REGULATOR		BIT(1)
#define QUERY_MAX_AVAIL_CURRENT		BIT(2)
#define QUERY_MAX_CURRENT		BIT(3)

#define FLASH_LED_PREPARE_OPTIONS_MASK	GENMASK(3, 0)

#if defined(SPECTRA_CAMERA_HAVE_QPNP_FLASH)
#include <linux/leds-qpnp-flash.h>
#else
static inline int qpnp_flash_led_prepare(struct led_trigger *trig, int options,
					 int *max_current)
{
	return -ENODEV;
}
#endif

/*
 * The same 4.19 header gated wled_flash_led_prepare() on
 * CONFIG_BACKLIGHT_QCOM_SPMI_WLED, which is absent here too (this tree's
 * drivers/video/backlight is plain upstream).  cam_flash_core.c and
 * cam_flash_soc.c call it unconditionally, so 4.19 would have compiled the
 * -EINVAL stub as well.
 */
#if defined(SPECTRA_CAMERA_HAVE_SPMI_WLED)
#include <linux/backlight.h>
int wled_flash_led_prepare(struct led_trigger *trig, int options,
			   int *max_current);
#else
static inline int wled_flash_led_prepare(struct led_trigger *trig, int options,
					 int *max_current)
{
	return -EINVAL;
}
#endif

#endif /* _CAM_LEDS_QPNP_FLASH_H_ */
