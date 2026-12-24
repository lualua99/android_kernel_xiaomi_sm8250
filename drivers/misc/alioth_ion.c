// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal legacy /dev/ion ABI for the vendor Android userspace.
 *
 * The vendor libion only uses the "new" ion ABI (msm ion 2.0):
 *   ION_IOC_ALLOC returns a dma-buf fd, ION_IOC_HEAP_QUERY lists the heaps,
 *   ION_IOC_PREFETCH/ION_IOC_DRAIN are allocation hints.
 * Heaps are described by the msm-ion device tree node.  Heaps that carry a
 * memory-region allocate physically contiguous memory from that CMA area
 * (QSEECOM passes those addresses to the secure world), the system heap
 * allocates ordinary pages.
 *
 * The legacy handle based ioctls (ION_IOC_FREE/MAP/SHARE/IMPORT/SYNC) are
 * deliberately NOT implemented and must keep returning -ENOTTY: libion probes
 * ION_IOC_FREE to decide which ABI the kernel speaks, and a successful FREE
 * makes it fall back to the handle ABI that this kernel no longer has.
 *
 * Secure heaps (SYSTEM_SECURE, SECURE_DMA, HYP_CMA, SECURE_CARVEOUT) are
 * advertised in HEAP_QUERY so that userspace sees the same heap list as the
 * vendor kernel, but allocations from them fail with -EINVAL: without
 * hyp_assign/secure CMA the memory would be plain HLOS memory and the secure
 * world would refuse it (or, worse, silently run unprotected).
 */
#define pr_fmt(fmt) "alioth-ion: " fmt

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/pgtable.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/dma-map-ops.h>
#include <linux/iosys-map.h>
#include <linux/scatterlist.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/of_device.h>
#include <linux/ion.h>
#include <linux/msm_ion.h>
#include <linux/alioth_ion.h>
#include <linux/namei.h>
#include <linux/workqueue.h>
#include <linux/jiffies.h>
#include <asm/cacheflush.h>

#define ALIOTH_ION_MAX_HEAPS	16

/*
 * Android's libion (system/core/libion) carries an additional u64 "align"
 * field in ion_allocation_data, which makes the ioctl argument 32 bytes
 * instead of the 24 bytes the 4.19/msm kernel header describes.  The ioctl
 * number encodes the size, so both requests arrive as ION_IOC_ALLOC but with
 * a different _IOC_SIZE(); accept both layouts.
 */
struct ion_allocation_data_aligned {
	__u64 len;
	__u64 align;
	__u32 heap_id_mask;
	__u32 flags;
	__u32 fd;
	__u32 unused;
};
#define ION_IOC_ALLOC_ALIGNED	_IOWR(ION_IOC_MAGIC, 0, \
				      struct ion_allocation_data_aligned)

/* The ioctl numbers encode these sizes; a mismatch silently breaks libion. */
static_assert(sizeof(struct ion_allocation_data) == 24);
static_assert(sizeof(struct ion_allocation_data_aligned) == 32);
static_assert(sizeof(struct ion_heap_query) == 24);

struct alioth_ion_heap {
	u32 id;
	u32 type;
	char name[32];
	struct device *dev;
	bool contiguous;
	bool secure;
};

static struct alioth_ion_heap alioth_heaps[ALIOTH_ION_MAX_HEAPS];
static int alioth_heap_count;
static int alioth_ion_probe_ret = -ENODEV;
static bool alioth_ion_misc_ok;

struct alioth_ion_buffer {
	struct dma_buf *dmabuf;
	struct device *dev;
	void *vaddr;		/* contiguous allocation */
	phys_addr_t paddr;	/* contiguous allocation */
	struct page **pages;	/* page based allocation */
	unsigned int npages;
	size_t size;
	unsigned long flags;
	struct sg_table *sgt;	/* owned scatterlist */
	void *vmap;		/* cached kernel mapping, page based only */
	unsigned int vmap_cnt;
	struct mutex lock;	/* protects vmap/vmap_cnt */
	bool contiguous;
};

struct alioth_ion_attachment {
	struct sg_table *sgt;
	enum dma_data_direction dir;
	bool dma_mapped;
};

static bool alioth_ion_type_is_secure(u32 type)
{
	switch (type) {
	case ION_HEAP_TYPE_SECURE_DMA:
	case ION_HEAP_TYPE_SYSTEM_SECURE:
	case ION_HEAP_TYPE_HYP_CMA:
	case ION_HEAP_TYPE_SECURE_CARVEOUT:
		return true;
	default:
		return false;
	}
}

static struct alioth_ion_heap *alioth_ion_find_heap(u32 heap_mask)
{
	int i;

	for (i = 0; i < alioth_heap_count; i++)
		if (heap_mask & ION_BIT(alioth_heaps[i].id))
			return &alioth_heaps[i];
	return NULL;
}

static struct sg_table *alioth_ion_build_sgt(struct alioth_ion_buffer *buf)
{
	struct sg_table *sgt;
	struct scatterlist *sg;
	unsigned int i;
	int ret;

	sgt = kzalloc(sizeof(*sgt), GFP_KERNEL);
	if (!sgt)
		return ERR_PTR(-ENOMEM);

	if (buf->contiguous) {
		ret = sg_alloc_table(sgt, 1, GFP_KERNEL);
		if (ret) {
			kfree(sgt);
			return ERR_PTR(ret);
		}
		sg = sgt->sgl;
		/*
		 * qseecom reads sgl->length as the buffer size and derives the
		 * physical address from the page; leaving the entry zeroed made
		 * every QSEECOM_IOCTL_SET_MEM_PARAM fail with "requested length
		 * is > allocated (0)" and every listener registration fail.
		 */
		if (pfn_valid(buf->paddr >> PAGE_SHIFT))
			sg_set_page(sg, pfn_to_page(buf->paddr >> PAGE_SHIFT),
				    buf->size, 0);
		else
			sg->length = buf->size;
		sg_dma_address(sg) = buf->paddr;
		sg_dma_len(sg) = buf->size;
		return sgt;
	}

	ret = sg_alloc_table_from_pages(sgt, buf->pages, buf->npages, 0,
					buf->size, GFP_KERNEL);
	if (ret) {
		kfree(sgt);
		return ERR_PTR(ret);
	}

	for_each_sg(sgt->sgl, sg, sgt->orig_nents, i)
		sg_dma_address(sg) = page_to_phys(sg_page(sg));

	return sgt;
}

static void alioth_ion_free_buffer(struct alioth_ion_buffer *buf)
{
	unsigned int i;

	if (!buf)
		return;

	if (buf->vmap)
		vunmap(buf->vmap);
	if (buf->sgt) {
		sg_free_table(buf->sgt);
		kfree(buf->sgt);
	}
	if (buf->contiguous) {
		dma_free_coherent(buf->dev, buf->size, buf->vaddr, buf->paddr);
	} else {
		for (i = 0; i < buf->npages; i++)
			__free_page(buf->pages[i]);
		kvfree(buf->pages);
	}
	mutex_destroy(&buf->lock);
	kfree(buf);
}

static struct alioth_ion_buffer *alioth_ion_alloc_buffer(
				struct alioth_ion_heap *heap, size_t len,
				unsigned long flags)
{
	struct alioth_ion_buffer *buf;
	struct sg_table *sgt;
	unsigned int i;

	len = PAGE_ALIGN(len);
	if (!len)
		return ERR_PTR(-EINVAL);
	/* Refuse allocations that could exhaust the machine on their own. */
	if (len >> PAGE_SHIFT > totalram_pages() / 2)
		return ERR_PTR(-ENOMEM);

	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf)
		return ERR_PTR(-ENOMEM);

	mutex_init(&buf->lock);
	buf->size = len;
	buf->dev = heap->dev;
	buf->flags = flags;

	if (heap->contiguous) {
		/*
		 * dma_alloc_coherent() gives non cacheable CMA memory, which is
		 * what the secure world wants; ION_FLAG_CACHED therefore has no
		 * effect on the contiguous heaps.
		 */
		buf->vaddr = dma_alloc_coherent(heap->dev, len, &buf->paddr,
						GFP_KERNEL);
		if (!buf->vaddr) {
			pr_err_ratelimited("heap %u: %zu coherent bytes unavailable\n",
					   heap->id, len);
			mutex_destroy(&buf->lock);
			kfree(buf);
			return ERR_PTR(-ENOMEM);
		}
		buf->contiguous = true;
	} else {
		buf->npages = len >> PAGE_SHIFT;
		buf->pages = kvmalloc_array(buf->npages, sizeof(*buf->pages),
					    GFP_KERNEL);
		if (!buf->pages) {
			mutex_destroy(&buf->lock);
			kfree(buf);
			return ERR_PTR(-ENOMEM);
		}

		for (i = 0; i < buf->npages; i++) {
			buf->pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
			if (!buf->pages[i]) {
				while (i--)
					__free_page(buf->pages[i]);
				kvfree(buf->pages);
				mutex_destroy(&buf->lock);
				kfree(buf);
				return ERR_PTR(-ENOMEM);
			}
		}
	}

	sgt = alioth_ion_build_sgt(buf);
	if (IS_ERR(sgt)) {
		alioth_ion_free_buffer(buf);
		return ERR_CAST(sgt);
	}
	buf->sgt = sgt;

	return buf;
}

static int alioth_ion_dmabuf_attach(struct dma_buf *dmabuf,
				    struct dma_buf_attachment *attach)
{
	struct alioth_ion_buffer *buf = dmabuf->priv;
	struct alioth_ion_attachment *a;
	struct sg_table *sgt;

	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;

	/*
	 * Every attachment gets its own copy of the scatterlist: dma_map_sg*
	 * rewrites the dma addresses in place and two importers (IOMMU and
	 * non-IOMMU devices) need different values in them.
	 */
	sgt = alioth_ion_build_sgt(buf);
	if (IS_ERR(sgt)) {
		kfree(a);
		return PTR_ERR(sgt);
	}

	a->sgt = sgt;
	attach->priv = a;

	return 0;
}

static void alioth_ion_dmabuf_detach(struct dma_buf *dmabuf,
				     struct dma_buf_attachment *attach)
{
	struct alioth_ion_attachment *a = attach->priv;

	if (!a)
		return;

	if (a->dma_mapped)
		dma_unmap_sgtable(attach->dev, a->sgt, a->dir, 0);
	sg_free_table(a->sgt);
	kfree(a->sgt);
	kfree(a);
	attach->priv = NULL;
}

static struct sg_table *alioth_ion_dmabuf_map(
					struct dma_buf_attachment *attach,
					enum dma_data_direction dir)
{
	struct alioth_ion_attachment *a = attach->priv;
	int ret;

	/*
	 * Only the IOMMU backed devices (display, camera) need IOVAs; the
	 * table already carries physical addresses for everybody else, which
	 * is exactly what qseecom hands to the secure world.  Keeping the
	 * direct devices on the precomputed addresses also keeps them working
	 * when their 32 bit dma mask cannot express a CMA page high in RAM.
	 */
	if (!attach->dev->dma_mask || !device_iommu_mapped(attach->dev)) {
		/*
		 * Direct/nommu devices (kgsl in nommu mode) skip dma_map_sgtable(),
		 * which is where dma_sync_sg_for_device() would normally clean cached
		 * CPU writes to PoC.  Do that cache maintenance explicitly here so
		 * the GPU never reads stale ION-backed command/vertex/texture data,
		 * without rewriting our precomputed sg_dma_address values.
		 */
		struct alioth_ion_buffer *buf = attach->dmabuf->priv;

		if (!buf->contiguous && (buf->flags & ION_FLAG_CACHED))
			dma_sync_sg_for_device(attach->dev, a->sgt->sgl,
					      a->sgt->nents, dir);
		return a->sgt;
	}

	ret = dma_map_sgtable(attach->dev, a->sgt, dir, 0);
	if (ret)
		return ERR_PTR(ret);

	a->dma_mapped = true;
	a->dir = dir;

	return a->sgt;
}

static void alioth_ion_dmabuf_unmap(struct dma_buf_attachment *attach,
				    struct sg_table *sgt,
				    enum dma_data_direction dir)
{
	struct alioth_ion_attachment *a = attach->priv;

	if (a && a->dma_mapped) {
		dma_unmap_sgtable(attach->dev, a->sgt, dir, 0);
		a->dma_mapped = false;
	}
}

static void alioth_ion_dmabuf_release(struct dma_buf *dmabuf)
{
	alioth_ion_free_buffer(dmabuf->priv);
}

static int alioth_ion_dmabuf_mmap(struct dma_buf *dmabuf,
				  struct vm_area_struct *vma)
{
	struct alioth_ion_buffer *buf = dmabuf->priv;
	unsigned long addr = vma->vm_start;
	unsigned long pgoff = vma->vm_pgoff;
	unsigned int i;
	int ret;

	if (buf->contiguous)
		return dma_mmap_coherent(buf->dev, vma, buf->vaddr,
					 buf->paddr, buf->size);

	/* Same policy as the vendor ion: only cached buffers map with cache. */
	if (!(buf->flags & ION_FLAG_CACHED))
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);

	if (pgoff >= buf->npages)
		return -EINVAL;

	for (i = pgoff; i < buf->npages && addr < vma->vm_end; i++) {
		ret = remap_pfn_range(vma, addr, page_to_pfn(buf->pages[i]),
				      PAGE_SIZE, vma->vm_page_prot);
		if (ret)
			return ret;
		addr += PAGE_SIZE;
	}

	return 0;
}

static int alioth_ion_dmabuf_vmap(struct dma_buf *dmabuf,
				  struct iosys_map *map)
{
	struct alioth_ion_buffer *buf = dmabuf->priv;
	int ret = 0;

	mutex_lock(&buf->lock);
	if (buf->contiguous) {
		iosys_map_set_vaddr(map, buf->vaddr);
		goto out;
	}

	if (!buf->vmap) {
		buf->vmap = vmap(buf->pages, buf->npages, VM_MAP, PAGE_KERNEL);
		if (!buf->vmap) {
			ret = -ENOMEM;
			goto out;
		}
	}
	buf->vmap_cnt++;
	iosys_map_set_vaddr(map, buf->vmap);
out:
	mutex_unlock(&buf->lock);

	return ret;
}

static void alioth_ion_dmabuf_vunmap(struct dma_buf *dmabuf,
				     struct iosys_map *map)
{
	struct alioth_ion_buffer *buf = dmabuf->priv;

	mutex_lock(&buf->lock);
	if (!buf->contiguous && buf->vmap_cnt && --buf->vmap_cnt == 0) {
		vunmap(buf->vmap);
		buf->vmap = NULL;
	}
	mutex_unlock(&buf->lock);
}

/*
 * Page based buffers are mapped write combined unless ION_FLAG_CACHED was
 * passed, so cache maintenance is only needed for the cached ones.
 *
 * Vendor 4.19 ion.c __ion_dma_buf_begin/end_cpu_access() calls
 * dma_sync_sg_for_cpu()/dma_sync_sg_for_device().  flush_dcache_page() only
 * handles cache aliasing and does NOT write dirty user-space lines out to
 * PoC, so a non-coherent GPU (nommu + SMMU pass-through) would read stale
 * data from cached ION buffers with no SMMU fault at all.
 */
static int alioth_ion_dmabuf_begin_cpu_access(struct dma_buf *dmabuf,
					      enum dma_data_direction dir)
{
	struct alioth_ion_buffer *buf = dmabuf->priv;

	if (buf->contiguous || !(buf->flags & ION_FLAG_CACHED) || !buf->sgt)
		return 0;

	dma_sync_sg_for_cpu(buf->dev, buf->sgt->sgl, buf->sgt->nents, dir);
	return 0;
}

static int alioth_ion_dmabuf_end_cpu_access(struct dma_buf *dmabuf,
					    enum dma_data_direction dir)
{
	struct alioth_ion_buffer *buf = dmabuf->priv;

	if (buf->contiguous || !(buf->flags & ION_FLAG_CACHED) || !buf->sgt)
		return 0;

	dma_sync_sg_for_device(buf->dev, buf->sgt->sgl, buf->sgt->nents, dir);
	return 0;
}

static int alioth_ion_dmabuf_get_flags(struct dma_buf *dmabuf,
				       unsigned long *flags)
{
	struct alioth_ion_buffer *buf = dmabuf->priv;

	*flags = buf->flags;
	return 0;
}

static const struct dma_buf_ops alioth_ion_dmabuf_ops = {
	.attach = alioth_ion_dmabuf_attach,
	.detach = alioth_ion_dmabuf_detach,
	.map_dma_buf = alioth_ion_dmabuf_map,
	.unmap_dma_buf = alioth_ion_dmabuf_unmap,
	.release = alioth_ion_dmabuf_release,
	.mmap = alioth_ion_dmabuf_mmap,
	.vmap = alioth_ion_dmabuf_vmap,
	.vunmap = alioth_ion_dmabuf_vunmap,
	.begin_cpu_access = alioth_ion_dmabuf_begin_cpu_access,
	.end_cpu_access = alioth_ion_dmabuf_end_cpu_access,
	.get_flags = alioth_ion_dmabuf_get_flags,
};

/*
 * Export an allocated buffer as a dma_buf.  The caller owns the returned
 * reference; on failure the buffer is freed here.
 */
static struct dma_buf *alioth_ion_export_buffer(struct alioth_ion_buffer *buf)
{
	struct dma_buf *dmabuf;
	DEFINE_DMA_BUF_EXPORT_INFO(exp_info);

	exp_info.ops = &alioth_ion_dmabuf_ops;
	exp_info.size = buf->size;
	exp_info.flags = O_RDWR;
	exp_info.priv = buf;
	exp_info.exp_name = "alioth-ion";

	dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(dmabuf)) {
		alioth_ion_free_buffer(buf);
		pr_err_ratelimited("dma_buf_export failed: %ld\n", PTR_ERR(dmabuf));
		return dmabuf;
	}
	buf->dmabuf = dmabuf;

	return dmabuf;
}

/*
 * Pick the first heap of heap_mask that can serve the request and allocate
 * len bytes from it.  Secure heaps are refused: without hyp_assign and
 * secure CMA the memory would be plain HLOS memory that the secure world
 * refuses (or, worse, silently runs unprotected).
 */
static struct alioth_ion_buffer *alioth_ion_alloc_from_mask(size_t len,
							     u32 heap_mask,
							     u32 flags)
{
	struct alioth_ion_buffer *buf = NULL;
	struct alioth_ion_heap *heap;
	int err = -ENOMEM;
	int i;

	if (flags & (ION_FLAG_SECURE | ION_FLAGS_CP_MASK)) {
		pr_err_ratelimited("secure allocation rejected (mask=%#x flags=%#x, %s:%d)\n",
				   heap_mask, flags, current->comm, current->pid);
		return ERR_PTR(-EINVAL);
	}

	/* Same heap selection as the vendor ion: first heap of the mask that
	 * can serve the request wins. */
	for (i = 0; i < alioth_heap_count; i++) {
		heap = &alioth_heaps[i];
		if (!(heap_mask & ION_BIT(heap->id)))
			continue;
		if (heap->secure) {
			pr_err_ratelimited("heap %u (%s) is secure, not supported (%s:%d)\n",
					   heap->id, heap->name, current->comm,
					   current->pid);
			err = -EINVAL;
			continue;
		}
		buf = alioth_ion_alloc_buffer(heap, len, flags);
		if (!IS_ERR(buf))
			break;
		err = PTR_ERR(buf);
		buf = NULL;
	}

	if (!buf) {
		pr_err_ratelimited("no usable heap for mask %#x (len=%zu): %d\n",
				   heap_mask, len, err);
		return ERR_PTR(err);
	}

	return buf;
}

/*
 * In-kernel allocation entry point, see include/linux/alioth_ion.h.
 *
 * The 4.19 kernel exported ion_alloc() from include/linux/ion_kernel.h and
 * the vendor camera stack (techpack/camera, cam_mem_mgr) uses it to get a
 * dma_buf for every ISP buffer.  6.1 has no in-kernel ion allocator, so the
 * camera stack maps that call onto this one.  The caller owns the returned
 * dma_buf and frees it with dma_buf_put().
 */
struct dma_buf *alioth_ion_alloc_dmabuf(size_t len, u32 heap_mask, u32 flags)
{
	struct alioth_ion_buffer *buf;

	buf = alioth_ion_alloc_from_mask(len, heap_mask, flags);
	if (IS_ERR(buf))
		return ERR_CAST(buf);

	return alioth_ion_export_buffer(buf);
}

static int alioth_ion_alloc_fd(size_t len, u32 heap_mask, u32 flags,
			       u64 align)
{
	struct alioth_ion_buffer *buf;
	struct dma_buf *dmabuf;
	int fd;

	if (align > PAGE_SIZE) {
		if (!is_power_of_2(align))
			return -EINVAL;
		len = round_up(len, align);
	}

	buf = alioth_ion_alloc_from_mask(len, heap_mask, flags);
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	dmabuf = alioth_ion_export_buffer(buf);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	fd = dma_buf_fd(dmabuf, O_CLOEXEC);
	if (fd < 0) {
		dma_buf_put(dmabuf);
		/* dma_buf_put() runs release, which frees the buffer */
		return fd;
	}

	pr_info_ratelimited("alloc len=%zu mask=%#x flags=%#lx align=%llu -> fd=%d (%s:%d)\n",
			    dmabuf->size, heap_mask, (unsigned long)flags, align, fd,
			    current->comm, current->pid);

	return fd;
}

static int alioth_ion_query_heaps(struct ion_heap_query *query)
{
	struct ion_heap_data __user *buffer = u64_to_user_ptr(query->heaps);
	struct ion_heap_data hdata;
	int i, cnt = 0;

	if (query->reserved0 || query->reserved1 || query->reserved2)
		return -EINVAL;

	if (!buffer) {
		query->cnt = alioth_heap_count;
		return 0;
	}

	if (query->cnt <= 0)
		return 0;

	for (i = 0; i < alioth_heap_count && cnt < query->cnt; i++) {
		memset(&hdata, 0, sizeof(hdata));
		strscpy(hdata.name, alioth_heaps[i].name, sizeof(hdata.name));
		hdata.type = alioth_heaps[i].type;
		hdata.heap_id = alioth_heaps[i].id;
		if (copy_to_user(&buffer[cnt], &hdata, sizeof(hdata)))
			return -EFAULT;
		cnt++;
	}

	query->cnt = cnt;
	return 0;
}

/*
 * ION_IOC_PREFETCH/ION_IOC_DRAIN only exist to grow or shrink the page pools of
 * the secure system heap, which this shim does not have.  Userspace treats them
 * as hints, so answering "done" is the correct no-op.
 */
static long alioth_ion_ioctl_msm(unsigned int nr)
{
	switch (nr) {
	case 3:	/* ION_IOC_PREFETCH */
	case 4:	/* ION_IOC_DRAIN */
		pr_debug("heap prefetch/drain is a no-op\n");
		return 0;
	default:
		return -ENOTTY;
	}
}

static long alioth_ion_ioctl_alloc(unsigned int size, void __user *argp)
{
	union {
		struct ion_allocation_data v1;
		struct ion_allocation_data_aligned v2;
	} d;
	size_t len;
	u64 align = 0;
	u32 mask, flags;
	int fd;

	if (size != sizeof(d.v1) && size != sizeof(d.v2))
		return -EINVAL;

	if (copy_from_user(&d, argp, size))
		return -EFAULT;

	if (size == sizeof(d.v2)) {
		len = d.v2.len;
		align = d.v2.align;
		mask = d.v2.heap_id_mask;
		flags = d.v2.flags;
	} else {
		len = d.v1.len;
		mask = d.v1.heap_id_mask;
		flags = d.v1.flags;
	}

	fd = alioth_ion_alloc_fd(len, mask, flags, align);
	if (fd < 0)
		return fd;

	if (size == sizeof(d.v2))
		d.v2.fd = fd;
	else
		d.v1.fd = fd;

	if (copy_to_user(argp, &d, size))
		return -EFAULT;

	return 0;
}

static long alioth_ion_ioctl(struct file *filp, unsigned int cmd,
			     unsigned long arg)
{
	void __user *argp = (void __user *)arg;
	struct ion_heap_query query;
	int ret;

	if (_IOC_SIZE(cmd) > sizeof(struct ion_allocation_data_aligned))
		return -EINVAL;

	switch (_IOC_TYPE(cmd)) {
	case ION_IOC_MAGIC:
		switch (_IOC_NR(cmd)) {
		case 0:		/* ION_IOC_ALLOC, 24 or 32 byte argument */
			return alioth_ion_ioctl_alloc(_IOC_SIZE(cmd), argp);
		case 8:		/* ION_IOC_HEAP_QUERY */
			if (_IOC_SIZE(cmd) != sizeof(query))
				return -EINVAL;
			if (copy_from_user(&query, argp, sizeof(query)))
				return -EFAULT;
			ret = alioth_ion_query_heaps(&query);
			if (ret)
				return ret;
			if (copy_to_user(argp, &query, sizeof(query)))
				return -EFAULT;
			return 0;
		default:
			/*
			 * Legacy handle ABI (FREE/MAP/SHARE/IMPORT/SYNC) and
			 * the QCOM modular-heap probe: -ENOTTY is the answer
			 * libion expects from a dma-buf fd based kernel.
			 */
			pr_info_ratelimited("unimplemented ion ioctl %#x (%s:%d)\n",
					    cmd, current->comm, current->pid);
			return -ENOTTY;
		}
	case ION_IOC_MSM_MAGIC:
		return alioth_ion_ioctl_msm(_IOC_NR(cmd));
	default:
		return -ENOTTY;
	}
}

static int alioth_ion_open(struct inode *inode, struct file *file)
{
	/*
	 * No log here: sscrpcd opens /dev/ion every 30 ms, which used to fill
	 * the 128 KiB kmsg ring on its own and pushed out the interesting
	 * userspace lines of the first 4 seconds.
	 */
	return 0;
}

static const struct file_operations alioth_ion_fops = {
	.owner = THIS_MODULE,
	.open = alioth_ion_open,
	.unlocked_ioctl = alioth_ion_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = compat_ptr_ioctl,
#endif
};

static struct miscdevice alioth_ion_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ion",
	.fops = &alioth_ion_fops,
	.mode = 0666,
};

static u32 alioth_ion_type_from_name(const char *name)
{
	if (!strcmp(name, "SYSTEM"))
		return ION_HEAP_TYPE_SYSTEM;
	if (!strcmp(name, "SYSTEM_CONTIG"))
		return ION_HEAP_TYPE_SYSTEM_CONTIG;
	if (!strcmp(name, "CARVEOUT"))
		return ION_HEAP_TYPE_CARVEOUT;
	if (!strcmp(name, "DMA") || !strcmp(name, "SECURE_DMA"))
		return ION_HEAP_TYPE_DMA;
	if (!strcmp(name, "SYSTEM_SECURE"))
		return ION_HEAP_TYPE_SYSTEM_SECURE;
	if (!strcmp(name, "HYP_CMA"))
		return ION_HEAP_TYPE_HYP_CMA;
	if (!strcmp(name, "SECURE_CARVEOUT"))
		return ION_HEAP_TYPE_SECURE_CARVEOUT;
	if (!strcmp(name, "CAMERA"))
		return ION_HEAP_TYPE_CAMERA;
	return ION_HEAP_TYPE_CUSTOM;
}

static int alioth_ion_probe(struct platform_device *pdev)
{
	struct device_node *node;
	int count = 0;

	for_each_available_child_of_node(pdev->dev.of_node, node) {
		struct platform_device *cdev;
		const char *type_name = "CUSTOM";
		u32 id;
		bool contiguous = false;
		int ret;

		if (count >= ALIOTH_ION_MAX_HEAPS)
			break;
		if (of_property_read_u32(node, "reg", &id))
			continue;

		cdev = of_platform_device_create(node, NULL, &pdev->dev);
		if (!cdev) {
			pr_err("heap %u: cannot create child device\n", id);
			continue;
		}
		of_dma_configure(&cdev->dev, node, true);

		if (of_find_property(node, "memory-region", NULL)) {
			ret = of_reserved_mem_device_init_by_idx(&cdev->dev,
								 node, 0);
			if (ret) {
				pr_err("heap %u: reserved memory init failed: %d\n",
				       id, ret);
			} else if (cdev->dev.cma_area) {
				contiguous = true;
			}
		}

		of_property_read_string(node, "qcom,ion-heap-type",
					&type_name);

		alioth_heaps[count].id = id;
		alioth_heaps[count].type = alioth_ion_type_from_name(type_name);
		alioth_heaps[count].secure =
			alioth_ion_type_is_secure(alioth_heaps[count].type);
		strscpy(alioth_heaps[count].name, type_name,
			sizeof(alioth_heaps[count].name));
		alioth_heaps[count].dev = &cdev->dev;
		alioth_heaps[count].contiguous = contiguous;
		pr_info("heap %u (%s): %s%s\n", id, type_name,
			contiguous ? "contiguous" : "pages",
			alioth_heaps[count].secure ? " [secure, alloc rejected]" : "");
		count++;
	}

	if (!count) {
		pr_err("no ion heaps found in device tree\n");
		alioth_ion_probe_ret = -ENODEV;
		return -ENODEV;
	}
	alioth_heap_count = count;

	alioth_ion_probe_ret = misc_register(&alioth_ion_misc);
	alioth_ion_misc_ok = !alioth_ion_probe_ret;
	return alioth_ion_probe_ret;
}

static int alioth_ion_remove(struct platform_device *pdev)
{
	misc_deregister(&alioth_ion_misc);
	return 0;
}

static const struct of_device_id alioth_ion_match[] = {
	{ .compatible = "qcom,msm-ion" },
	{}
};

static struct platform_driver alioth_ion_driver = {
	.probe = alioth_ion_probe,
	.remove = alioth_ion_remove,
	.driver = {
		.name = "alioth-ion",
		.of_match_table = alioth_ion_match,
	},
};

static void alioth_ion_node_stat(const char *path)
{
	struct path p;
	struct inode *inode;

	if (kern_path(path, LOOKUP_FOLLOW, &p))
		return;
	inode = d_inode(p.dentry);
	pr_info("%s mode=%o uid=%d gid=%d\n", path, inode->i_mode & 0777,
		i_uid_read(inode), i_gid_read(inode));
	path_put(&p);
}

static void alioth_ion_diag(struct work_struct *work)
{
	struct alioth_ion_buffer *buf = NULL;
	struct alioth_ion_heap *heap;
	struct path path;
	int present, alloc = -ENODEV;
	int i;

	present = kern_path("/dev/ion", LOOKUP_FOLLOW, &path) == 0;
	if (present)
		path_put(&path);

	heap = alioth_ion_find_heap(ION_BIT(ION_QSECOM_HEAP_ID));
	if (heap && !heap->secure) {
		buf = alioth_ion_alloc_buffer(heap, PAGE_SIZE, 0);
		if (IS_ERR(buf)) {
			alloc = PTR_ERR(buf);
			buf = NULL;
		} else {
			alloc = 0;
		}
	}

	pr_info("alioth: ion probe=%d heaps=%d misc=%d dev=%d test_alloc=%d",
		alioth_ion_probe_ret, alioth_heap_count, alioth_ion_misc_ok,
		present, alloc);
	for (i = 0; i < alioth_heap_count; i++)
		pr_cont(" %u:%s%s", alioth_heaps[i].id,
			alioth_heaps[i].contiguous ? "cma" : "pages",
			alioth_heaps[i].secure ? "*" : "");
	pr_cont("\n");

	if (buf)
		alioth_ion_free_buffer(buf);

	alioth_ion_node_stat("/dev/ion");
}

static DECLARE_DELAYED_WORK(alioth_ion_diag_work, alioth_ion_diag);

static int __init alioth_ion_init(void)
{
	int ret;

	ret = platform_driver_register(&alioth_ion_driver);
	schedule_delayed_work(&alioth_ion_diag_work, 2 * HZ);
	return ret;
}
subsys_initcall(alioth_ion_init);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Minimal legacy ION ABI for alioth Android userspace");
