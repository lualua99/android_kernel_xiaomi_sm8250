/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Glue between the vendor 4.19 QSEECOM driver and the 6.1 tree.
 * Everything here stubs out QTI subsystems that this tree does not carry.
 */
#ifndef __QSEECOM_COMPAT_H
#define __QSEECOM_COMPAT_H

#include <linux/types.h>
#include <linux/errno.h>
#include <linux/dma-buf.h>
#include <linux/platform_device.h>

/* kzfree() was renamed in 5.10 */
#define kzfree(p)		kfree_sensitive(p)

/* arm64 spelling of the cache helper used by the vendor driver */
#define dmac_flush_range(start, end) \
	dcache_clean_inval_poc((unsigned long)(start), (unsigned long)(end))

/* --- msm bus scaling: the alioth qseecom node does not enable it --- */
struct msm_bus_scale_pdata;

static inline struct msm_bus_scale_pdata *
msm_bus_cl_get_pdata(struct platform_device *pdev)
{
	return NULL;
}

static inline uint32_t
msm_bus_scale_register_client(struct msm_bus_scale_pdata *pdata)
{
	return 0;
}

static inline int msm_bus_scale_client_update_request(uint32_t cl,
						      unsigned int index)
{
	return 0;
}

static inline void msm_bus_scale_unregister_client(uint32_t cl)
{
}

/* --- inline crypto engine: no ICE driver in this tree --- */
static inline int qcom_ice_setup_ice_hw(const char *storage_type, int enable)
{
	return 0;
}

static inline void qcom_ice_set_fde_flag(int flag)
{
}

/* --- per-file key: not needed by the keymaster path --- */
static inline int pfk_fbe_clear_key(const unsigned char *key, size_t key_size,
				    const unsigned char *salt, size_t salt_size)
{
	return -ENODEV;
}

/*
 * msm ion added a flags accessor and a destructor hook to dma_buf.  The
 * alioth ion buffers are either uncached coherent memory or cpu-only pages,
 * so report no ION flags: qseecom then skips its cache maintenance.
 */
static inline int dma_buf_get_flags(struct dma_buf *dmabuf,
				    unsigned long *flags)
{
	*flags = 0;
	return 0;
}

typedef int (*dma_buf_destructor)(struct dma_buf *dmabuf, void *dtor_data);

static inline void dma_buf_set_destructor(struct dma_buf *dmabuf,
					  dma_buf_destructor dtor,
					  void *dtor_data)
{
}

/* secure buffer helpers, only reachable from the disabled bridge path */
static inline uint32_t ion_get_flags_num_vm_elems(unsigned long flags)
{
	return 0;
}

static inline int ion_populate_vm_list(unsigned long flags,
				       unsigned int *vm_list, int nelems)
{
	return -EINVAL;
}

static inline uint32_t msm_secure_get_vmid_perms(uint32_t vmid)
{
	return 0;
}

#endif /* __QSEECOM_COMPAT_H */
