// SPDX-License-Identifier: GPL-2.0-only
/*
 * Legacy (QTI vendor) SCM backend for the upstream qcom_scm API.
 *
 * alioth (Redmi K40 / SM8250) has no "qcom,scm" device tree node: the secure
 * monitor only answers the vendor ABI that drivers/soc/qcom/scm.c implements,
 * and that is the stack qseecom, the ICE glue and the 4.19 subsys-pil-tz used.
 * Because drivers/firmware/qcom_scm.c only ever sets __scm from a device tree
 * match, qcom_scm_is_available() used to be false forever on this board, which
 * permanently deferred every PAS consumer (ADSP/remoteproc) and arm-smmu-qcom.
 *
 * This file bridges the two: it hands the upstream driver a DMA parent and
 * routes qcom_scm's descriptors through scm_call2()/scm_call2_atomic(), i.e.
 * through the 4.19 transport including its SCM_INTERRUPTED resume semantics
 * (re-issuing the SMC with the registers the secure world wrote back).  The
 * upstream qcom_scm-64.c resume logic must not be used here: it hangs EL3.
 *
 * Failure policy: a PAS command that fails is *not* retried.  Getting the
 * protocol wrong (e.g. issuing PAS to a monitor that does not implement it)
 * can make TZ take the device down, so the first PAS error latches and every
 * later PAS command returns -EOPNOTSUPP until the next boot.  Non-PAS
 * commands (capability probes) are not latched.
 */
#define pr_fmt(fmt) "alioth: scm-pas: " fmt

#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/types.h>

#include <soc/qcom/scm.h>
#include <soc/qcom/scm_pas.h>

/* Same service the upstream QCOM_SCM_SVC_PIL uses; see drivers/firmware/qcom_scm.h */
#define SCM_PAS_SVC_PIL			0x02
#define SCM_PAS_IS_SUPPORTED_CMD	0x07

/*
 * alioth: booting with scm_pas.disabled=1 restores the pre-bridge behaviour
 * (qcom_scm_is_available() == false, everything PAS related keeps deferring)
 * without a rebuild.  This is the escape hatch for the first boot on a tree
 * whose arm-smmu-qcom still does not know about qcom,skip-init.
 */
static bool disabled;
module_param(disabled, bool, 0444);
MODULE_PARM_DESC(disabled, "Keep qcom_scm unavailable (legacy PAS bridge off)");

static bool armed;
static bool pas_blocked;
static struct device *backend_dev;

bool scm_pas_legacy_available(void)
{
	return armed;
}

static void scm_pas_latch_failure(u32 cmd, int err)
{
	if (pas_blocked)
		return;

	pas_blocked = true;
	pr_err("alioth: scm-pas: PAS command %#x failed (%d); PAS disabled until reboot, not retrying\n",
	       cmd, err);
}

int scm_pas_legacy_smc(u32 svc, u32 cmd, u32 arginfo, const u64 *args,
		       u64 *rets, bool atomic)
{
	struct scm_desc desc = {0};
	u32 nargs = arginfo & 0xf;
	int i, ret;

	if (!armed)
		return -ENODEV;

	if (svc == SCM_PAS_SVC_PIL && pas_blocked)
		return -EOPNOTSUPP;

	if (nargs > MAX_SCM_ARGS)
		return -EINVAL;

	for (i = 0; i < nargs; i++)
		desc.args[i] = args[i];
	desc.arginfo = arginfo;

	ret = atomic ? scm_call2_atomic(SCM_SIP_FNID(svc, cmd), &desc)
		     : scm_call2_noretry(SCM_SIP_FNID(svc, cmd), &desc);

	if (rets) {
		rets[0] = desc.ret[0];
		rets[1] = desc.ret[1];
		rets[2] = desc.ret[2];
	}

	if (ret && svc == SCM_PAS_SVC_PIL)
		scm_pas_latch_failure(cmd, ret);

	return ret;
}

static int __init scm_pas_legacy_init(void)
{
	int ret;

	if (disabled) {
		pr_info("alioth: scm-pas: disabled by module parameter, qcom_scm stays unavailable\n");
		return 0;
	}

	if (!is_scm_armv8()) {
		pr_err("alioth: scm-pas: no usable SCM ABI, qcom_scm stays unavailable\n");
		return 0;
	}

	/*
	 * qcom_scm allocates its PAS metadata with dma_alloc_coherent(__scm->dev)
	 * and there is no device tree node to hand out, so carry our own DMA
	 * parent.  arm64 selects DMA_DIRECT_REMAP, so a non-coherent device gets
	 * the non-cacheable mapping the secure world needs to read the metadata.
	 */
	backend_dev = root_device_register("qcom-scm-pas");
	if (IS_ERR(backend_dev)) {
		ret = PTR_ERR(backend_dev);
		backend_dev = NULL;
		pr_err("alioth: scm-pas: cannot register backend device (%d)\n",
		       ret);
		return 0;
	}
	backend_dev->dma_mask = &backend_dev->coherent_dma_mask;
	backend_dev->coherent_dma_mask = DMA_BIT_MASK(37);

	ret = qcom_scm_set_legacy_backend(backend_dev);
	if (ret) {
		pr_err("alioth: scm-pas: qcom_scm refused the legacy backend (%d)\n",
		       ret);
		root_device_unregister(backend_dev);
		backend_dev = NULL;
		return 0;
	}

	armed = true;

	/*
	 * Pure capability probe, safe to run: it only asks the monitor whether it
	 * implements PAS_IS_SUPPORTED.  A zero here does not disable anything -
	 * the ADSP path uses init_image/auth_and_reset/shutdown, not this one.
	 */
	pr_info("alioth: scm-pas: armed over scm_call2, qcom_scm_is_available=1 pas_is_supported=%d\n",
		scm_is_call_available(SCM_PAS_SVC_PIL, SCM_PAS_IS_SUPPORTED_CMD));

	return 0;
}
device_initcall(scm_pas_legacy_init);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("alioth: legacy QTI SCM backend for the qcom_scm PAS API");
