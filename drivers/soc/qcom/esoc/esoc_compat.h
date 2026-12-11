/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * 4.19 -> 6.1 glue for the alioth esoc port.
 *
 * The vendor esoc stack sits on four QTI-only subsystems that are not in this
 * 6.1 tree:
 *
 *   linux/ipc_logging.h                 kernel/ipc_logging.c
 *   soc/qcom/sysmon.h                   drivers/soc/qcom/sysmon.c
 *   soc/qcom/subsystem_restart.h        drivers/soc/qcom/subsystem_restart.c
 *   linux/input/qpnp-power-on.h         drivers/input/misc/qpnp-power-on.c
 *
 * Rather than rewrite the esoc sources around the missing pieces, this header
 * keeps them byte-for-byte identical to 4.19 wherever possible and substitutes
 * a shim for each missing symbol.  Every shim is fail-closed: it reports
 * "not available" instead of pretending to have done the work, so a half-wired
 * esoc cannot silently half-power the modem.
 */
#ifndef __ESOC_COMPAT_H__
#define __ESOC_COMPAT_H__

#include <linux/device.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/types.h>

/*
 * ---------------------------------------------------------------------------
 * ipc_logging
 * ---------------------------------------------------------------------------
 * 4.19's ipc_logging is a per-context ring buffer that userspace reads out of
 * debugfs.  esoc only ever uses it as a diagnostic sink (esoc_mdm_log()), so
 * we provide a single small ring buffer dumped at <debugfs>/esoc/log.  The
 * symbol names are macro-mapped below so esoc-mdm-4x.c needs no edits.
 */
void *esoc_ipc_log_create(const char *name);
void esoc_ipc_log_destroy(void *ctx);
__printf(2, 3) void esoc_ipc_log_write(void *ctx, const char *fmt, ...);

#define ipc_log_context_create(nr_pages, name, flags)	esoc_ipc_log_create(name)
#define ipc_log_context_destroy(ctx)			esoc_ipc_log_destroy(ctx)
#define ipc_log_string(ctx, fmt, ...) \
	esoc_ipc_log_write(ctx, fmt, ##__VA_ARGS__)

/*
 * ---------------------------------------------------------------------------
 * subsystem_restart / subsystem_notif
 * ---------------------------------------------------------------------------
 * 6.1's include/soc/qcom/subsystem_restart.h is a kgsl-only shim: it has
 * subsystem_get()/subsystem_restart() and nothing else -- no subsys_desc, no
 * subsys_register(), no subsystem_restart_dev(), no crash status.  esoc uses
 * that framework to (a) get a /sys/kernel/<name> knob from userspace and
 * (b) hand powerup/shutdown/ramdump sequencing to it.
 *
 * Without it esoc still works, but only through its own char device
 * (/dev/esoc-<n>, see esoc_dev.c).  Define ESOC_SSR_FRAMEWORK below if that
 * framework is ever ported.
 */
#ifdef CONFIG_ESOC_SSR_FRAMEWORK
#include <soc/qcom/subsystem_notif.h>
#include <soc/qcom/subsystem_restart.h>
typedef struct subsys_desc esoc_ssr_desc_t;
typedef struct subsys_device esoc_ssr_dev_t;

static inline void esoc_subsys_set_crash_status(esoc_ssr_dev_t *dev, bool st)
{
	subsys_set_crash_status(dev, st);
}
#else
/*
 * Field-compatible subset of struct subsys_desc.  Only these three members are
 * touched by esoc outside of the SSR callbacks themselves.
 */
struct esoc_ssr_desc {
	const char *name;
	struct device *dev;
	int sysmon_shutdown_ret;
};
typedef struct esoc_ssr_desc esoc_ssr_desc_t;
typedef void esoc_ssr_dev_t;

static inline void esoc_subsys_set_crash_status(esoc_ssr_dev_t *dev, bool st)
{
}
#endif

/*
 * ---------------------------------------------------------------------------
 * sysmon
 * ---------------------------------------------------------------------------
 * sysmon is the SFR (system failure reason) transport: sysmon_send_shutdown()
 * asks the modem to shut down gracefully over QMI, sysmon_get_reason() reads
 * the reason code the modem left in SMEM.
 *
 * NOTE: this differs from 4.19!  The vendor header's "no sysmon" fallback
 * returns 0, which makes callers believe the modem acknowledged a graceful
 * shutdown when nothing was sent at all -- esoc would then skip the forced
 * power-off and leave the modem running.  Returning -ENODEV here makes esoc
 * take the documented hard path instead (see ESOC_PWR_OFF in esoc-mdm-4x.c).
 */
#ifdef CONFIG_ESOC_MDM_SYSMON
#include <soc/qcom/sysmon.h>
#else
static inline int sysmon_send_shutdown(esoc_ssr_desc_t *dest_desc)
{
	return -ENODEV;
}

static inline int sysmon_get_reason(esoc_ssr_desc_t *dest_desc, char *buf,
				    size_t len)
{
	return -ENODEV;
}
#endif

/*
 * ---------------------------------------------------------------------------
 * qpnp-power-on
 * ---------------------------------------------------------------------------
 * SDX55M (alioth) has no reset GPIO at all: both power-on and warm reset go
 * through a PMIC S2 ("secondary reset") SPMI write, qpnp_pon_modem_pwr_off().
 * drivers/input/misc/qpnp-power-on.c does not exist in this tree and
 * drivers/input/ is out of scope for this port.
 *
 * Until that lands, sdx55m_pon_ops cannot power the modem and says so: ESOC
 * PWR_ON/soft-reset return -ENODEV and mdm4x_do_first_power_on() aborts
 * instead of driving a partial sequence.  This is the phase-1 gate: esoc
 * probes, parses DT, registers and serves read-only ioctls, but never touches
 * the modem's power state.
 */
#ifdef CONFIG_ESOC_MDM_PON_SPMI
#include <linux/input/qpnp-power-on.h>
#else
enum pon_power_off_type {
	PON_POWER_OFF_INVALID = 0,
	PON_POWER_OFF_WARM_RESET,
};

static inline int qpnp_pon_modem_pwr_off(enum pon_power_off_type type)
{
	return -ENODEV;
}
#endif

#endif /* __ESOC_COMPAT_H__ */
