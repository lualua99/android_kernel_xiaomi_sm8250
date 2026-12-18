/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * alioth 6.1: shims for vendor-only kernel helpers used by techpack/camera.
 *
 * Every entry here is a 4.19-QTI helper that has no upstream 6.1 equivalent.
 * Each one is either a pure rename or a documented no-op; anything that cannot
 * be expressed that way was fixed at the call site instead (see
 * notes/cam-port.md for the full 4.19 -> 6.1 delta table).
 *
 * Copyright (c) 2026 The alioth 4.19->6.1 port.
 */

#ifndef _CAM_KERNEL_COMPAT_H_
#define _CAM_KERNEL_COMPAT_H_

#include <linux/dma-buf.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/types.h>

#include <linux/ion.h>		/* ION_FLAG_CACHED (uapi) */
#include <linux/msm_ion.h>	/* ION_HEAP(), heap ids, secure/CP flags (uapi) */
#include <linux/alioth_ion.h>
#include <linux/msm-bus.h>

/*
 * 1) writel_relaxed_no_log()
 *
 * The QTI 4.19 arm64 asm/io.h carried a family of "..._no_log" accessors
 * (arch/arm64/include/asm/io.h:51,188): writel_relaxed() minus the vendor
 * "register access logging" hook that QTI patched into the write path.
 * Upstream 6.1 has no such hook, so the plain accessor is exactly
 * equivalent - same MMIO instruction, same ordering.
 */
#if !defined(writel_relaxed_no_log)
#define writel_relaxed_no_log(v, c)	writel_relaxed((v), (c))
#endif

/*
 * 2) ion_alloc()
 *
 * 4.19: include/linux/ion_kernel.h declared
 *	struct dma_buf *ion_alloc(size_t len, unsigned int heap_id_mask,
 *				  unsigned int flags);
 * 6.1 has no in-kernel ion allocator at all.  The only buffer allocator this
 * device has is drivers/misc/alioth_ion.c, whose heaps come from the qcom,ion
 * device tree node (heap 25 = SYSTEM, heap 20 = CAMERA, which is exactly the
 * mask cam_mem_mgr asks for).
 *
 * The 4.19 call honoured the ION_FLAG_CACHED / secure bits passed in
 * "flags", and so does this one: alioth_ion maps a buffer cached when
 * ION_FLAG_CACHED is set and write combined otherwise, and it refuses
 * secure allocations with -EINVAL.  Secure heaps
 * (ION_SECURE_DISPLAY_HEAP_ID) are not implemented yet - they are a phase-2
 * item that also needs apps_smmu, so the camera's protected-mode path
 * fails cleanly instead of handing out unprotected memory.
 */
static inline struct dma_buf *ion_alloc(size_t len, unsigned int heap_id_mask,
					unsigned int flags)
{
	return alioth_ion_alloc_dmabuf(len, heap_id_mask, flags);
}

/*
 * 3) iommu_dma_enable_best_fit_algo() / iommu_dma_reserve_iova()
 *
 * 4.19 include/linux/dma-iommu.h exported these two hooks into the IOMMU-DMA
 * layer.  6.1 deleted that header; the IOMMU-DMA internals moved into
 * drivers/iommu/dma-iommu.c and are no longer callable from drivers.
 *
 *   - iommu_dma_enable_best_fit_algo(dev) only flips the iova allocator from
 *     "first fit" to "best fit".  Allocation policy, not correctness.
 *   - iommu_dma_reserve_iova(dev, base, size) marks an iova window as
 *     unavailable.  cam_smmu uses it to keep cb->discard_iova_start (the
 *     secure/CMS carveout) out of the allocator.
 *
 * Both are no-ops here: phase 1 has no secure carveout to protect, and the
 * whole secure path is phase 2 anyway.  Risk is recorded in
 * notes/cam-port.md - once a CMS/secure context bank is brought up this has
 * to become a real iova reservation, or the secure buffer can land inside the
 * discard window.
 */
static inline void iommu_dma_enable_best_fit_algo(struct device *dev)
{
}

static inline int iommu_dma_reserve_iova(struct device *dev, dma_addr_t base,
					 u64 size)
{
	return 0;
}

/*
 * 4) cam_msm_bus_pdata_from_node()
 *
 * The two trees disagree on the signature:
 *
 *   4.19 include/linux/msm-bus.h:210
 *        msm_bus_pdata_from_node(struct platform_device *pdev,
 *                                struct device_node *of_node)
 *   6.1 include/linux/msm-bus.h:82 (alioth kgsl bring-up shim)
 *        msm_bus_pdata_from_node(struct device_node *np, const char *name)
 *        -> always NULL
 *
 * The shim's shape is what the already-landed kgsl port calls, and kgsl is
 * out of scope for this branch, so the shim is left alone and the 4.19 call
 * shape is kept here instead.  Both return NULL for the same reason: msm_bus
 * was never ported to 6.1 and there is no bus scaling on this tree yet.
 * Swapping this wrapper for real interconnect (icc_set_bw) votes is the phase-2
 * "msm_bus -> ICC" item.
 */
static inline struct msm_bus_scale_pdata *
cam_msm_bus_pdata_from_node(struct platform_device *pdev,
			    struct device_node *of_node)
{
	return msm_bus_pdata_from_node(of_node, NULL);
}

#endif /* _CAM_KERNEL_COMPAT_H_ */
