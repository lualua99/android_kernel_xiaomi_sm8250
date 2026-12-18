/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2018-2021, The Linux Foundation. All rights reserved.
 *
 * alioth 6.1: vendor extension of the upstream Qualcomm socinfo driver.
 *
 * The definitions below are copied verbatim from
 * alioth-4.19/include/soc/qcom/socinfo.h.  They expose:
 *
 *   - the hardware country code, which the vendor USB PHY driver uses to
 *     decide whether to apply the global parameter override sequence
 *     (drivers/usb/phy/phy-msm-snps-hs.c), and
 *   - the hardware platform id and the platform version, which the vendor
 *     WLAN cnss2 code uses to pick a codename-specific BDF file name
 *     (vendor/qcom/wlan/cnss2/qmi.c).
 *
 * This header used to carry only the country-version subset, and the WLAN
 * stack then failed to compile because <soc/qcom/socinfo.h> resolved here
 * instead of to the full copy kept under vendor/qcom/wlan/compat/include/:
 * -I$(srctree)/include comes first in the include search path, so the compat
 * copy could never win.  Keeping the full set here gives both consumers
 * their symbols from one place; the compat copy is now only a reference.
 */
#ifndef _SOC_QCOM_SOCINFO_H
#define _SOC_QCOM_SOCINFO_H

#include <linux/types.h>

/* Hardware platform ids, alioth-4.19/include/soc/qcom/socinfo.h */
#define HARDWARE_PLATFORM_UNKNOWN 0
#define HARDWARE_PLATFORM_CMI  1
#define HARDWARE_PLATFORM_UMI  2
#define HARDWARE_PLATFORM_LMI  3
#define HARDWARE_PLATFORM_PIPA  4
#define HARDWARE_PLATFORM_SKULD  6
#define HARDWARE_PLATFORM_CAS  7
#define HARDWARE_PLATFORM_APOLLO  8
#define HARDWARE_PLATFORM_ALIOTH  9
#define HARDWARE_PLATFORM_THYME  10
#define HARDWARE_PLATFORM_ENUMA  11
#define HARDWARE_PLATFORM_ELISH  12
#define HARDWARE_PLATFORM_PSYCHE  13
#define HARDWARE_PLATFORM_MUNCH  15
#define HARDWARE_PLATFORM_DAGU  16

/* Platform version B, alioth-4.19/include/soc/qcom/socinfo.h */
#define HW_MAJOR_VERSION_B  9
#define HW_MINOR_VERSION_B  1

#define HW_MAJOR_VERSION_SHIFT 16
#define HW_MAJOR_VERSION_MASK  0xFFFF0000
#define HW_MINOR_VERSION_SHIFT 0
#define HW_MINOR_VERSION_MASK  0x0000FFFF
#define HW_COUNTRY_VERSION_MASK 0xFFF00000
#define HW_COUNTRY_VERSION_SHIFT 20
#define HW_BUILD_VERSION_MASK  0x000F0000
#define HW_BUILD_VERSION_SHIFT 16

typedef enum {
	CountryCN = 0,
	CountryGlobal = 1,
	CountryIndia = 2,
	INVALID,
} CountryType;

/*
 * The 4.19 socinfo.c was not ported: these live in
 * vendor/qcom/wlan/compat/vendor_compat.c, which reports "unknown" for all
 * of them (see the comment there).  The WLAN stack only reaches them when
 * the firmware reports an unknown board id, and then just falls back to the
 * generic BDF name.
 */
uint32_t get_hw_version_platform(void);
uint32_t get_hw_country_version(void);
uint32_t get_hw_version_major(void);
uint32_t get_hw_version_minor(void);
uint32_t get_hw_version_build(void);
const char *product_name_get(void);

#endif /* _SOC_QCOM_SOCINFO_H */
