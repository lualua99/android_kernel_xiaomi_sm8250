// SPDX-License-Identifier: GPL-2.0-only
/*
 * PAS (PIL) firmware authentication over the vendor msm-4.19 SCM interface.
 *
 * Why this file exists
 * --------------------
 * The upstream remoteproc drivers authenticate firmware with
 * qcom_scm_pas_init_image() / qcom_scm_pas_mem_setup() /
 * qcom_scm_pas_auth_and_reset() / qcom_scm_pas_shutdown(), which are backed by
 * drivers/firmware/qcom_scm.c.  That driver is only functional after a
 * "qcom,scm-*" platform device probed, and on alioth the SCM handshake inside
 * qcom_scm_probe() resets the device before it can log anything (see
 * notes/sensors-port.md and agents/subsystems.md).  The kernel therefore runs
 * the 4.19 legacy SCM interface (CONFIG_QCOM_SCM_LEGACY, scm_call2()) --
 * qseecom, the QTI ICE crypto and the fingerprint HAL all depend on it -- and
 * nothing provides qcom_scm_pas_*().
 *
 * The SCM_SVC_PIL command set is identical in both worlds; only the transport
 * differs (scm_call2() with the QTI arginfo encoding vs. the ARM SMCCC
 * convention).  This file re-issues the exact same commands with the exact
 * same argument packs the 4.19 driver used in
 * drivers/soc/qcom/subsys-pil-tz.c, so ADSP/SLPI/CDSP images can be
 * authenticated with the SCM path this kernel actually has.
 *
 * Judgement: a wrong argument pack makes TZ fail the call (negative SCM status
 * reported as "PAS init failed (...)" from qcom_q6v5_pas), it does not reset
 * the device.  If the remotes stay down with those messages, compare the
 * arginfo values here against subsys-pil-tz.c in the 4.19 tree.
 */

#include <linux/dma-mapping.h>
#include <linux/elf.h>
#include <linux/err.h>
#include <linux/firmware.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/soc/qcom/mdt_loader.h>

#include <soc/qcom/alioth_pas_legacy.h>
#include <soc/qcom/scm.h>

/* enum scm_cmd from 4.19 drivers/soc/qcom/subsys-pil-tz.c */
#define PAS_INIT_IMAGE_CMD	1
#define PAS_MEM_SETUP_CMD	2
#define PAS_AUTH_AND_RESET_CMD	3
#define PAS_SHUTDOWN_CMD	4

/*
 * Every PAS command returns its own status in ret[0] on top of the transport
 * status in the return value; both are reported as an errno.
 */
static int pas_scm_call(u32 cmd, struct scm_desc *desc, const char *name)
{
	int ret;

	ret = scm_call2(SCM_SIP_FNID(SCM_SVC_PIL, cmd), desc);
	if (ret) {
		pr_err("alioth-pas: SMC call %s failed: %d\n", name, ret);
		return ret;
	}

	if ((int)desc->ret[0]) {
		pr_err("alioth-pas: %s rejected by TZ: %d\n", name,
		       (int)desc->ret[0]);
		return (int)desc->ret[0];
	}

	return 0;
}

/* 4.19 pil_init_image_trusted(): SCM_ARGS(2, SCM_VAL, SCM_RW) */
static int pas_init_image(int pas_id, phys_addr_t mdata_phys)
{
	struct scm_desc desc = { 0 };

	desc.args[0] = pas_id;
	desc.args[1] = mdata_phys;
	desc.arginfo = SCM_ARGS(2, SCM_VAL, SCM_RW);

	return pas_scm_call(PAS_INIT_IMAGE_CMD, &desc, "PAS init image");
}

/* 4.19 pil_mem_setup_trusted(): SCM_ARGS(3) */
static int pas_mem_setup(int pas_id, phys_addr_t addr, size_t size)
{
	struct scm_desc desc = { 0 };

	desc.args[0] = pas_id;
	desc.args[1] = addr;
	desc.args[2] = size;
	desc.arginfo = SCM_ARGS(3);

	return pas_scm_call(PAS_MEM_SETUP_CMD, &desc, "PAS mem setup");
}

/* 4.19 pil_auth_and_reset(): SCM_ARGS(1) */
int alioth_pas_auth_and_reset(int pas_id)
{
	struct scm_desc desc = { 0 };

	desc.args[0] = pas_id;
	desc.arginfo = SCM_ARGS(1);

	return pas_scm_call(PAS_AUTH_AND_RESET_CMD, &desc, "PAS auth and reset");
}
EXPORT_SYMBOL_GPL(alioth_pas_auth_and_reset);

/* 4.19 pil_shutdown_trusted(): SCM_ARGS(1) */
int alioth_pas_shutdown(int pas_id)
{
	struct scm_desc desc = { 0 };

	desc.args[0] = pas_id;
	desc.arginfo = SCM_ARGS(1);

	return pas_scm_call(PAS_SHUTDOWN_CMD, &desc, "PAS shutdown");
}
EXPORT_SYMBOL_GPL(alioth_pas_shutdown);

/* Same filter qcom_mdt_pas_init() applies before computing the load range. */
static bool pas_phdr_valid(const struct elf32_phdr *phdr)
{
	if (phdr->p_type != PT_LOAD)
		return false;

	if ((phdr->p_flags & QCOM_MDT_TYPE_MASK) == QCOM_MDT_TYPE_HASH)
		return false;

	if (!phdr->p_memsz)
		return false;

	return true;
}

/**
 * alioth_pas_load() - hand the firmware metadata to TZ and load the segments
 * @dev:	device doing the load (for firmware/metadata allocation)
 * @fw:		the .mdt header firmware
 * @fw_name:	firmware name, used for the split segment files
 * @pas_id:	PAS id of the remote processor
 * @mem_region:	carveout the segments are copied into (IOREMAP'ed)
 * @mem_phys:	physical base of @mem_region
 * @mem_size:	size of @mem_region
 * @mem_reloc:	returned relocation base (may differ when the firmware is
 *		relocatable)
 *
 * Mirrors qcom_mdt_pas_init() + qcom_mdt_load_no_init() from mdt_loader.c,
 * with the SCM calls routed through scm_call2().
 */
int alioth_pas_load(struct device *dev, const struct firmware *fw,
		    const char *fw_name, int pas_id, void *mem_region,
		    phys_addr_t mem_phys, size_t mem_size,
		    phys_addr_t *mem_reloc)
{
	const struct elf32_phdr *phdrs;
	const struct elf32_phdr *phdr;
	const struct elf32_hdr *ehdr;
	phys_addr_t min_addr = PHYS_ADDR_MAX;
	phys_addr_t max_addr = 0;
	phys_addr_t mdata_phys;
	dma_addr_t mdata_dma;
	bool relocate = false;
	size_t metadata_len;
	const void *metadata;
	void *mdata_buf;
	int ret;
	int i;

	if (fw->size < sizeof(*ehdr) ||
	    memcmp(((const struct elf32_hdr *)fw->data)->e_ident, ELFMAG,
		   SELFMAG)) {
		dev_err(dev, "%s: not an ELF image\n", fw_name);
		return -EINVAL;
	}

	ehdr = (const struct elf32_hdr *)fw->data;
	phdrs = (const struct elf32_phdr *)(ehdr + 1);

	for (i = 0; i < ehdr->e_phnum; i++) {
		phdr = &phdrs[i];

		if (!pas_phdr_valid(phdr))
			continue;

		if (phdr->p_flags & QCOM_MDT_RELOCATABLE)
			relocate = true;

		min_addr = min_t(phys_addr_t, min_addr, phdr->p_paddr);
		max_addr = max_t(phys_addr_t, max_addr,
				 ALIGN(phdr->p_paddr + phdr->p_memsz, SZ_4K));
	}

	metadata = qcom_mdt_read_metadata(fw, &metadata_len, fw_name, dev);
	if (IS_ERR(metadata))
		return PTR_ERR(metadata);

	/*
	 * TZ reads the metadata through its own mapping, so it has to be in
	 * physically contiguous, cache-coherent memory (4.19 did the same with
	 * pil->map_fw_mem()/dma_alloc_coherent()).
	 */
	mdata_buf = dma_alloc_coherent(dev, metadata_len, &mdata_dma, GFP_KERNEL);
	if (!mdata_buf) {
		ret = -ENOMEM;
		goto free_metadata;
	}

	memcpy(mdata_buf, metadata, metadata_len);
	mdata_phys = mdata_dma;

	ret = pas_init_image(pas_id, mdata_phys);
	dma_free_coherent(dev, metadata_len, mdata_buf, mdata_dma);
	if (ret) {
		dev_err(dev, "error %d initializing firmware %s\n", ret, fw_name);
		goto free_metadata;
	}

	if (relocate) {
		ret = pas_mem_setup(pas_id, mem_phys, max_addr - min_addr);
		if (ret) {
			dev_err(dev, "error %d setting up firmware %s\n",
				ret, fw_name);
			goto free_metadata;
		}
	}

	ret = qcom_mdt_load_no_init(dev, fw, fw_name, pas_id, mem_region,
				    mem_phys, mem_size, mem_reloc);

free_metadata:
	kfree((void *)metadata);
	return ret;
}
EXPORT_SYMBOL_GPL(alioth_pas_load);

MODULE_DESCRIPTION("Alioth PAS authentication over the legacy SCM interface");
MODULE_LICENSE("GPL v2");
