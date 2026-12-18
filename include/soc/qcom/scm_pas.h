/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Bridge between the legacy (QTI vendor) SCM stack in drivers/soc/qcom/scm.c
 * and the upstream qcom_scm API in drivers/firmware/qcom_scm.c.
 *
 * alioth's secure monitor only speaks the vendor ABI that scm_call2()
 * implements: there is no "qcom,scm" device tree node and the firmware does
 * not tolerate the upstream qcom_scm-64.c SCM_INTERRUPTED resume sequence.
 * CONFIG_QCOM_SCM_LEGACY_PAS therefore lets the upstream API (PAS, ICE
 * capability probes, ...) run on top of scm_call2() instead.
 */
#ifndef __SOC_QCOM_SCM_PAS_H
#define __SOC_QCOM_SCM_PAS_H

#include <linux/errno.h>
#include <linux/types.h>

struct device;

#ifdef CONFIG_QCOM_SCM_LEGACY_PAS

/*
 * Issue one secure-world command through the legacy transport.
 *
 * @svc, @cmd: QTI service/command ids (the same numbers the upstream
 *             qcom_scm_desc carries, e.g. SCM_SVC_PIL/PAS_INIT_IMAGE).
 * @arginfo:   arg count in the low nibble plus two bits of type per argument;
 *             both encodings (upstream QCOM_SCM_ARGS and legacy SCM_ARGS) are
 *             bit-identical for the types the upstream drivers use.
 * @args:      up to MAX_SCM_ARGS values.
 * @rets:      optional, receives the x1..x3 registers the secure world returns.
 * @atomic:    issue the non-sleeping variant (scm_call2_atomic()).
 *
 * Returns 0 on success, the SCM error otherwise.  PAS commands latch a
 * failure: once one of them fails the backend stops issuing further PAS
 * commands instead of retrying, see scm_pas.c.
 */
int scm_pas_legacy_smc(u32 svc, u32 cmd, u32 arginfo, const u64 *args,
		       u64 *rets, bool atomic);

/* True once the legacy transport has been installed into qcom_scm. */
bool scm_pas_legacy_available(void);

/*
 * Installed by the legacy stack so the upstream API stops deferring.  The
 * device is only used as the DMA parent for the buffers qcom_scm allocates
 * (PAS metadata); it carries no device tree node.
 */
int qcom_scm_set_legacy_backend(struct device *dev);

#else /* !CONFIG_QCOM_SCM_LEGACY_PAS */

static inline int scm_pas_legacy_smc(u32 svc, u32 cmd, u32 arginfo,
				     const u64 *args, u64 *rets, bool atomic)
{
	return -ENODEV;
}

static inline bool scm_pas_legacy_available(void)
{
	return false;
}

#endif /* CONFIG_QCOM_SCM_LEGACY_PAS */

#endif /* __SOC_QCOM_SCM_PAS_H */
