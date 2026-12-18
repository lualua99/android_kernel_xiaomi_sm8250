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
#include <linux/libfdt.h>
#include <linux/of_fdt.h>
#include <linux/time.h>
#include <linux/timekeeping.h>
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

/*
 * 5) struct timeval
 *
 * 6.1's uapi/linux/time.h keeps struct timeval / struct timespec behind
 * "#ifndef __KERNEL__", so the kernel code cannot use them any more.
 * cam_isp does use struct timeval: struct cam_isp_timestamp (cam_isp_hw.h)
 * carries "mono_time" / "vt_time", and every VFE event payload in
 * vfe_top/cam_vfe_*_ver*.c carries sof_ts / epoch_ts / eof_ts / error_ts.
 *
 * This is deliberately NOT rewritten to struct timespec64.  The field is
 * filled with MICROSECONDS:
 *
 *     cam_isp_hw_get_timestamp(): mono_time.tv_usec = tv_nsec / 1000;
 *
 * and every consumer formats "tv_sec.tv_usec" straight into a CAM_DBG/CAM_ERR.
 * Swapping the type would have silently turned those into nanoseconds (a
 * 1000x error in every ISP timestamp in the log).  Keeping the 4.19 type and
 * the 4.19 units is the faithful port.
 *
 * Layout: on arm64 both timeval and timespec64 are { long; long } = 16 bytes,
 * and none of these structs cross the uapi boundary (they live in the hw-mgr
 * private event payloads), so a kernel-private definition is ABI-safe.
 */
#if !defined(__KERNEL__TV_DEFINED) && !defined(_STRUCT_TIMEVAL)
#define _STRUCT_TIMEVAL
struct timeval {
	__kernel_old_time_t	tv_sec;		/* seconds */
	__kernel_suseconds_t	tv_usec;	/* microseconds */
};
#endif

/*
 * 6) get_monotonic_boottime64() / getnstimeofday64()
 *
 * 4.19 include/linux/timekeeping.h:296-297 defined these as plain aliases of
 * the ktime-based 64-bit accessors.  6.1 dropped the aliases.  Note the
 * semantics are CLOCK_BOOTTIME (i.e. it keeps counting across suspend), not
 * CLOCK_MONOTONIC - ktime_get_ts64() would be subtly wrong on a phone that
 * suspends.
 */
#if !defined(get_monotonic_boottime64)
#define get_monotonic_boottime64(ts)	ktime_get_boottime_ts64(ts)
#endif
#if !defined(getnstimeofday64)
#define getnstimeofday64(ts)		ktime_get_real_ts64(ts)
#endif

/*
 * 7) of_fdt_get_ddrtype()
 *
 * 4.19 drivers/of/fdt.c:154 (EXPORT_SYMBOL_GPL) - vendor-private FDT helper
 * that reads /memory:ddr_device_type.  6.1 has no such function (the kgsl port
 * hit the same wall, see drivers/gpu/msm/kgsl.c:kgsl_get_ddr_type()).
 *
 * Reimplemented here verbatim from the 4.19 body, with fdt_getprop() instead
 * of the vendor-only fdt_getprop_w() (read-only access, same result).
 * Returns the DDR type, or -ENOENT when the property is absent/missized - both
 * camera call sites (cam_vfe_bus_ver3.c ubwc_static_ctrl, a5_core.c
 * ubwc_cfg_ext) treat "not LPDDR5/LPDDR5X" as the safe fallback index, so
 * -ENOENT degrades to the LPDDR4 timings rather than failing.
 */
static inline int cam_of_fdt_get_ddrtype(void)
{
	int memory, len;
	const fdt32_t *prop = NULL;

	memory = fdt_path_offset(initial_boot_params, "/memory");
	if (memory > 0)
		prop = fdt_getprop(initial_boot_params, memory,
				   "ddr_device_type", &len);

	if (!prop || len != sizeof(u32))
		return -ENOENT;

	return fdt32_to_cpu(*prop);
}

#endif /* _CAM_KERNEL_COMPAT_H_ */
