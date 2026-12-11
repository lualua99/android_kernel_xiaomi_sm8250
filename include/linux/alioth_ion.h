/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * alioth: in-kernel buffer allocation for vendor clients.
 *
 * The 4.19 alioth kernel exposed ion_alloc() from include/linux/ion_kernel.h
 * (drivers/staging/android/ion).  6.1 has no in-kernel ion allocator: the only
 * one this device has is the /dev/ion compatibility layer in
 * drivers/misc/alioth_ion.c, whose heaps come from the qcom,ion device tree
 * node (heap 25 = SYSTEM, heap 20 = CAMERA, ...).
 *
 * This header is the kernel-side entry point of that allocator.  It is what
 * techpack/camera's cam_mem_mgr maps its old ion_alloc() call onto.
 */

#ifndef _LINUX_ALIOTH_ION_H
#define _LINUX_ALIOTH_ION_H

#include <linux/err.h>
#include <linux/types.h>

struct dma_buf;

#ifdef CONFIG_ALIOTH_ION
/*
 * Allocate len bytes from the first heap selected by heap_mask.
 * Returns a dma_buf with one reference for the caller, or an ERR_PTR().
 */
struct dma_buf *alioth_ion_alloc_dmabuf(size_t len, u32 heap_mask);
#else
static inline struct dma_buf *alioth_ion_alloc_dmabuf(size_t len, u32 heap_mask)
{
	return ERR_PTR(-ENODEV);
}
#endif /* CONFIG_ALIOTH_ION */

#endif /* _LINUX_ALIOTH_ION_H */
