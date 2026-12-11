// SPDX-License-Identifier: GPL-2.0
/*
 * Stubs for 4.19 vendor interfaces that 6.1 does not have and that are not
 * needed for the QCA6390 boot path.
 *
 * socinfo: the alioth 4.19 tree patched drivers/soc/qcom/socinfo.c to expose
 * Xiaomi's hardware platform, country and BOM revision; cnss2 uses them only
 * to pick a codename-specific BDF file name (cnss_get_bdf_file_name(), which
 * is reached only when the firmware reports board_id == 0xFF).  6.1's
 * socinfo.c has none of these helpers, so they report "unknown" and cnss2
 * falls back to the generic bdwlan.bin/bdwlan.elf name.
 */
#include <linux/types.h>
#include <soc/qcom/socinfo.h>

uint32_t get_hw_version_platform(void)
{
	return HARDWARE_PLATFORM_UNKNOWN;
}

uint32_t get_hw_country_version(void)
{
	return INVALID;
}

uint32_t get_hw_version_major(void)
{
	return 0;
}

uint32_t get_hw_version_minor(void)
{
	return 0;
}

uint32_t get_hw_version_build(void)
{
	return 0;
}

const char *product_name_get(void)
{
	return "unknown";
}
