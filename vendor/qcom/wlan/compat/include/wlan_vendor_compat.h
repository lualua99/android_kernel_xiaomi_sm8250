/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Glue that lets the 4.19 QCA WLAN stack compile against 6.1.
 *
 * This header is force-included (-include) for the whole vendor/qcom/wlan
 * build.  It only carries shims for interfaces whose *shape* changed, so the
 * vendor sources keep their original call sites and the difference stays
 * visible in one place.
 */
#ifndef _WLAN_VENDOR_COMPAT_H
#define _WLAN_VENDOR_COMPAT_H

#include <linux/types.h>
#include <linux/device.h>
#include <linux/notifier.h>
#include <linux/pm_qos.h>
#include <net/netlink.h>

/*
 * pm_qos: 6.1 removed the global pm_qos notifier API (only the per-device
 * dev_pm_qos_* notifiers are left) and renamed the CPU-latency accessors to
 * cpu_latency_qos_*().  hdd uses the notifier to drive dynamic runtime PM;
 * until that is rewritten against dev_pm_qos, registration fails with
 * -EOPNOTSUPP, hdd logs it and the rest of the driver carries on unchanged.
 */
#define PM_QOS_CPU_DMA_LATENCY			0
#define PM_QOS_CPU_DMA_LAT_DEFAULT_VALUE	PM_QOS_DEFAULT_VALUE

static inline int pm_qos_add_notifier(int pm_qos_class,
				      struct notifier_block *notifier)
{
	return -EOPNOTSUPP;
}

static inline int pm_qos_remove_notifier(int pm_qos_class,
					 struct notifier_block *notifier)
{
	return -EOPNOTSUPP;
}

#endif /* _WLAN_VENDOR_COMPAT_H */
