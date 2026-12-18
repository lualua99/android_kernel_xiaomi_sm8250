/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_QCOM_ALIOTH_PAS_LEGACY_H__
#define __SOC_QCOM_ALIOTH_PAS_LEGACY_H__

#include <linux/types.h>

struct device;
struct firmware;

/*
 * PAS (PIL) firmware authentication on top of the vendor msm-4.19 SMC ABI.
 *
 * The upstream qcom_q6v5_pas driver drives PAS through qcom_scm_pas_*(), which
 * lives in drivers/firmware/qcom_scm.c and only exists once the "qcom,scm-*"
 * platform device probed.  On alioth that node must not be instantiated (the
 * SMC handshake in qcom_scm_probe() hard-resets the device), so the tree runs
 * the 4.19 legacy interface (CONFIG_QCOM_SCM_LEGACY, scm_call2()) instead and
 * qcom_scm_pas_*() is unreachable.
 *
 * These helpers issue the very same SCM_SVC_PIL commands with the very same
 * argument packs the 4.19 driver used (drivers/soc/qcom/subsys-pil-tz.c), so
 * ADSP/SLPI/CDSP can be authenticated with the SCM path this kernel actually
 * has.  Command ids / arginfo below are copied verbatim from that file.
 */
#if IS_ENABLED(CONFIG_ALIOTH_PAS_LEGACY)

int alioth_pas_load(struct device *dev, const struct firmware *fw,
		    const char *fw_name, int pas_id, void *mem_region,
		    phys_addr_t mem_phys, size_t mem_size,
		    phys_addr_t *mem_reloc);
int alioth_pas_auth_and_reset(int pas_id);
int alioth_pas_shutdown(int pas_id);

#else /* !IS_ENABLED(CONFIG_ALIOTH_PAS_LEGACY) */

static inline int alioth_pas_load(struct device *dev,
				  const struct firmware *fw,
				  const char *fw_name, int pas_id,
				  void *mem_region, phys_addr_t mem_phys,
				  size_t mem_size, phys_addr_t *mem_reloc)
{
	return -ENODEV;
}

static inline int alioth_pas_auth_and_reset(int pas_id)
{
	return -ENODEV;
}

static inline int alioth_pas_shutdown(int pas_id)
{
	return -ENODEV;
}

#endif /* CONFIG_ALIOTH_PAS_LEGACY */

#endif /* __SOC_QCOM_ALIOTH_PAS_LEGACY_H__ */
