/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2012-2015, 2017-2019, The Linux Foundation. All rights reserved.
 *
 * QTI QPNP power-on (PON) public interface, trimmed for the alioth
 * 4.19 -> 6.1 port.  Only the one symbol this tree needs is exported:
 * qpnp_pon_modem_pwr_off(), which is the PMIC S2 ("secondary reset") SPMI
 * write that powers the SDX55M modem on and warm-resets it (alioth has no
 * reset GPIO).
 *
 * Trimmed against 4.19's include/linux/input/qpnp-power-on.h:
 *   - qpnp_pon_system_pwr_off()/set_restart_reason()/check_hard_reset_stored()/
 *     wd_config()/trigger_config()/is_lpk()/is_ps_hold_reset()/is_warm_reset()
 *     are gone: their 4.19 callers (drivers/power/reset/msm-poweroff.c and
 *     drivers/power/supply/qcom/qpnp-vm-bms.c, both vendor-only files) do not
 *     exist in this tree.  Restore them from 4.19 if a user ever appears.
 *   - enum pon_trigger_source and enum pon_restart_reason are gone with them.
 */

#ifndef QPNP_PON_H
#define QPNP_PON_H

#include <linux/errno.h>
#include <linux/types.h>

/*
 * 4.19 got these from <dt-bindings/input/qcom,qpnp-power-on.h>, which is on
 * the C include path there.  In this tree the file only exists as
 * vendor/qcom/include/dt-bindings/input/qcom,qpnp-power-on.h and that
 * directory is on the DTC include path only, so the values are restated here
 * with the same numbers.  The #ifndef guard keeps us compatible if the
 * binding header is ever moved into the C include path.
 */
#ifndef PON_POWER_OFF_TYPE_WARM_RESET
#define PON_POWER_ON_TYPE_KPDPWR		0
#define PON_POWER_ON_TYPE_RESIN			1
#define PON_POWER_ON_TYPE_CBLPWR		2
#define PON_POWER_ON_TYPE_KPDPWR_RESIN		3

#define PON_POWER_OFF_TYPE_WARM_RESET		0x01
#define PON_POWER_OFF_TYPE_SHUTDOWN		0x04
#define PON_POWER_OFF_TYPE_DVDD_SHUTDOWN	0x05
#define PON_POWER_OFF_TYPE_HARD_RESET		0x07
#define PON_POWER_OFF_TYPE_DVDD_HARD_RESET	0x08
#endif

/**
 * enum pon_power_off_type: Possible power off actions to perform
 * %PON_POWER_OFF_RESERVED:          Reserved, not used
 * %PON_POWER_OFF_WARM_RESET:        Reset the MSM but not all PMIC peripherals
 * %PON_POWER_OFF_SHUTDOWN:          Shutdown the MSM and PMIC completely
 * %PON_POWER_OFF_HARD_RESET:        Reset the MSM and all PMIC peripherals
 * %PON_POWER_OFF_MAX_TYPE:          Reserved, not used
 *
 * These are the raw values written into the PON S2 control register, so the
 * numbers must match the hardware specification, not a driver-private enum.
 */
enum pon_power_off_type {
	PON_POWER_OFF_RESERVED		= 0x00,
	PON_POWER_OFF_WARM_RESET	= PON_POWER_OFF_TYPE_WARM_RESET,
	PON_POWER_OFF_SHUTDOWN		= PON_POWER_OFF_TYPE_SHUTDOWN,
	PON_POWER_OFF_HARD_RESET	= PON_POWER_OFF_TYPE_HARD_RESET,
	PON_POWER_OFF_MAX_TYPE		= 0x10,
};

#ifdef CONFIG_QPNP_PON
int qpnp_pon_modem_pwr_off(enum pon_power_off_type type);
#else
static inline int qpnp_pon_modem_pwr_off(enum pon_power_off_type type)
{
	return -ENODEV;
}
#endif

#endif /* QPNP_PON_H */
