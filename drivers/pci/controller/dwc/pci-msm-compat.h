/* SPDX-License-Identifier: GPL-2.0 */
/*
 * 4.19 -> 6.1 compatibility shims for the vendor pci-msm driver.
 *
 * Only things that genuinely have no 6.1 counterpart live here; everything the
 * upstream kernel still provides is called directly from pci-msm.c.  Keep this
 * file small: each entry is a known behavioural hole to close in phase 2.
 */
#ifndef __PCI_MSM_COMPAT_H
#define __PCI_MSM_COMPAT_H

#include <linux/errno.h>

/*
 * <soc/qcom/subsystem_notif.h> (subsystem restart early notifiers).
 *
 * pci-msm registers msm_pcie_early_notifier() for the "adsp" subsystem so that
 * PCIe can be brought up as soon as ADSP is out of reset; ADSP hosts the IPA
 * firmware that talks to the WLAN endpoint.  The whole MSM subsystem-restart
 * framework is absent from 6.1 and CONFIG_MSM_SUBSYSTEM_RESTART is off in
 * alioth_android_defconfig, so mirror the 4.19 header's own disabled path and
 * report -ENOTSUPP.  pci-msm ignores the return value, so boot proceeds; the
 * only consequence is that RC0 is not re-enabled by an ADSP restart
 * notification (irrelevant until IPA/MHI are ported in phase 2).
 */
#ifndef CONFIG_MSM_SUBSYSTEM_RESTART

enum early_subsys_notif_type {
	PCIE_DRV_LAYER_NOTIF,
};

static inline int subsys_register_early_notifier(const char *subsys_name,
						 enum early_subsys_notif_type notif_type,
						 void (*early_notif_cb)(void *),
						 void *data)
{
	return -ENOTSUPP;
}

#endif /* !CONFIG_MSM_SUBSYSTEM_RESTART */

#endif /* __PCI_MSM_COMPAT_H */
