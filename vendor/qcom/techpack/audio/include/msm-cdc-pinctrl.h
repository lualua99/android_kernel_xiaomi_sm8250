/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2016-2020, The Linux Foundation. All rights reserved. */

#ifndef __MFD_CDC_PINCTRL_H_
#define __MFD_CDC_PINCTRL_H_

#include <linux/types.h>
#include <linux/of.h>

#if IS_ENABLED(CONFIG_VENDOR_QCOM_TECHPACK_AUDIO)
int msm_cdc_pinctrl_select_sleep_state(struct device_node *np);
int msm_cdc_pinctrl_select_active_state(struct device_node *np);
int msm_cdc_pinctrl_select_alt_active_state(struct device_node *np);
int msm_cdc_pinctrl_get_state(struct device_node *np);
int msm_cdc_get_gpio_state(struct device_node *np);
int msm_cdc_pinctrl_set_wakeup_capable(struct device_node *np, bool enable);
#else
/*
 * 6.1 note: the 4.19 header defined these as plain (non-static) functions in
 * the #else arm, which breaks the moment two translation units include it.
 * Keep them static inline here.
 */
static inline int msm_cdc_pinctrl_select_sleep_state(struct device_node *np)
{
	return 0;
}

static inline int msm_cdc_pinctrl_select_active_state(struct device_node *np)
{
	return 0;
}

static inline int msm_cdc_pinctrl_select_alt_active_state(struct device_node *np)
{
	return 0;
}

static inline int msm_cdc_pinctrl_get_state(struct device_node *np)
{
	return 1;
}

static inline int msm_cdc_get_gpio_state(struct device_node *np)
{
	return 0;
}

static inline int msm_cdc_pinctrl_set_wakeup_capable(struct device_node *np,
						     bool enable)
{
	return 0;
}
#endif

#endif
