/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2018-2021, The Linux Foundation. All rights reserved.
 *
 * alioth 6.1: vendor extension of the upstream Qualcomm socinfo driver.
 * The definitions below are copied verbatim from
 * alioth-4.19/include/soc/qcom/socinfo.h.  They expose the hardware country
 * code, which the vendor USB PHY driver uses to decide whether to apply the
 * global parameter override sequence.
 */
#ifndef _SOC_QCOM_SOCINFO_H
#define _SOC_QCOM_SOCINFO_H

#include <linux/types.h>

#define HW_COUNTRY_VERSION_MASK		0xFFF00000
#define HW_COUNTRY_VERSION_SHIFT	20

typedef enum {
	CountryCN = 0,
	CountryGlobal = 1,
	CountryIndia = 2,
	INVALID,
} CountryType;

uint32_t get_hw_country_version(void);

#endif /* _SOC_QCOM_SOCINFO_H */
