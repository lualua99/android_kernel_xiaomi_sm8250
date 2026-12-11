// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal legacy /dev/ion ABI for the vendor Android userspace.
 *
 * The vendor libion/libQSEEComAPI only use the "new" ion ABI:
 *   ION_IOC_ALLOC returns a dma-buf fd, ION_IOC_HEAP_QUERY lists the heaps.
 * Heaps are described by the msm-ion device tree node.  Heaps that carry a
 * memory-region allocate physically contiguous memory from that CMA area
 * (QSEECOM passes those addresses to the secure world), the system heap
 * allocates ordinary pages.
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
#include <linux/alioth_ion.h>
#include <linux/msm_ion.h>
#include <linux/namei.h>
#include <linux/workqueue.h>
#include <linux/jiffies.h>
#include <asm/cacheflush.h>

#define ALIOTH_ION_MAX_HEAPS	16

struct alioth_ion_heap {
	u32 id;
	u32 type;
	char name[32];
	struct device *dev;
	bool contiguous;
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
	bool contiguous;
};

static struct alioth_ion_heap *alioth_ion_find_heap(u32 heap_mask)
{
	int i;

	for (i = 0; i < alioth_heap_count; i++)
		if (heap_mask & ION_BIT(alioth_heaps[i].id))
			return &alioth_heaps[i];
	return NULL;
}

static void alioth_ion_free_buffer(struct alioth_ion_buffer *buf)
{
	unsigned int i;

	if (!buf)
		return;

	if (buf->contiguous) {
		dma_free_coherent(buf->dev, buf->size, buf->vaddr, buf->paddr);
	} else {
		for (i = 0; i < buf->npages; i++)
			__free_page(buf->pages[i]);
		kvfree(buf->pages);
	}
	kfree(buf);
}

static struct alioth_ion_buffer *alioth_ion_alloc_buffer(
					struct alioth_ion_heap *heap, size_t len)
{
	struct alioth_ion_buffer *buf;
	unsigned int i;

	len = PAGE_ALIGN(len);
	if (!len)
		return ERR_PTR(-EINVAL);

	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf)
		return ERR_PTR(-ENOMEM);

	buf->size = len;
	buf->dev = heap->dev;

	if (heap->contiguous) {
		buf->vaddr = dma_alloc_coherent(heap->dev, len, &buf->paddr,
						GFP_KERNEL);
		if (!buf->vaddr) {
			pr_err("heap %u: %zu coherent bytes unavailable\n",
			       heap->id, len);
			kfree(buf);
			return ERR_PTR(-ENOMEM);
		}
		buf->contiguous = true;
		return buf;
	}

	buf->npages = len >> PAGE_SHIFT;
	buf->pages = kvmalloc_array(buf->npages, sizeof(*buf->pages),
				    GFP_KERNEL);
	if (!buf->pages) {
		kfree(buf);
		return ERR_PTR(-ENOMEM);
	}

	for (i = 0; i < buf->npages; i++) {
		buf->pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!buf->pages[i]) {
			while (i--)
				__free_page(buf->pages[i]);
			kvfree(buf->pages);
			kfree(buf);
			return ERR_PTR(-ENOMEM);
		}
	}

	return buf;
}

static int alioth_ion_dmabuf_attach(struct dma_buf *dmabuf,
				    struct dma_buf_attachment *attach)
{
	return 0;
}

static struct sg_table *alioth_ion_dmabuf_map(
					struct dma_buf_attachment *attach,
					enum dma_data_direction dir)
{
	struct alioth_ion_buffer *buf = attach->dmabuf->priv;
	struct sg_table *sgt;
	struct scatterlist *sg;
	int i, ret;

	sgt = kzalloc(sizeof(*sgt), GFP_KERNEL);
	if (!sgt)
		return ERR_PTR(-ENOMEM);

	if (buf->contiguous) {
		ret = sg_alloc_table(sgt, 1, GFP_KERNEL);
		if (ret) {
			kfree(sgt);
			return ERR_PTR(ret);
		}
		/*
		 * qseecom reads sgl->length as the buffer size and derives the
		 * physical address from the page; leaving the entry zeroed made
		 * every QSEECOM_IOCTL_SET_MEM_PARAM fail with "requested length
		 * is > allocated (0)" and every listener registration fail.
		 */
		sg_set_page(sgt->sgl, pfn_to_page(buf->paddr >> PAGE_SHIFT),
			    buf->size, 0);
		sg_dma_address(sgt->sgl) = buf->paddr;
		sg_dma_len(sgt->sgl) = buf->size;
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

static void alioth_ion_dmabuf_unmap(struct dma_buf_attachment *attach,
				    struct sg_table *sgt,
				    enum dma_data_direction dir)
{
	sg_free_table(sgt);
	kfree(sgt);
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
	void *vaddr;

	if (buf->contiguous) {
		iosys_map_set_vaddr(map, buf->vaddr);
		return 0;
	}

	vaddr = vmap(buf->pages, buf->npages, VM_MAP, PAGE_KERNEL);
	if (!vaddr)
		return -ENOMEM;

	iosys_map_set_vaddr(map, vaddr);
	return 0;
}

static void alioth_ion_dmabuf_vunmap(struct dma_buf *dmabuf,
				     struct iosys_map *map)
{
	struct alioth_ion_buffer *buf = dmabuf->priv;

	if (!buf->contiguous)
		vunmap(map->vaddr);
}

static int alioth_ion_dmabuf_begin_cpu_access(struct dma_buf *dmabuf,
					      enum dma_data_direction dir)
{
	struct alioth_ion_buffer *buf = dmabuf->priv;
	unsigned int i;

	if (buf->contiguous)
		return 0;

	/* Page based buffers are only used by normal clients, keep them in
	 * sync for the cpu side. */
	for (i = 0; i < buf->npages; i++)
		flush_dcache_page(buf->pages[i]);

	return 0;
}

static int alioth_ion_dmabuf_end_cpu_access(struct dma_buf *dmabuf,
					    enum dma_data_direction dir)
{
	return 0;
}

static const struct dma_buf_ops alioth_ion_dmabuf_ops = {
	.attach = alioth_ion_dmabuf_attach,
	.map_dma_buf = alioth_ion_dmabuf_map,
	.unmap_dma_buf = alioth_ion_dmabuf_unmap,
	.release = alioth_ion_dmabuf_release,
	.mmap = alioth_ion_dmabuf_mmap,
	.vmap = alioth_ion_dmabuf_vmap,
	.vunmap = alioth_ion_dmabuf_vunmap,
	.begin_cpu_access = alioth_ion_dmabuf_begin_cpu_access,
	.end_cpu_access = alioth_ion_dmabuf_end_cpu_access,
};

/*
 * Allocate a buffer behind a dma_buf instead of an fd.
 *
 * Used by in-kernel clients: the vendor camera stack (techpack/camera,
 * cam_mem_mgr) needs an opaque handle plus an fd, exactly like the old
 * ion_alloc().  The 4.19 kernel had that entry point in ion_kernel.h; there is
 * no upstream equivalent in 6.1, so it lives here next to the only buffer
 * allocator this device has.
 *
 * The returned dma_buf carries one reference for the caller; the caller owns
 * it and frees it with dma_buf_put().
 */
struct dma_buf *alioth_ion_alloc_dmabuf(size_t len, u32 heap_mask)
{
	struct alioth_ion_buffer *buf;
	struct alioth_ion_heap *heap;
	struct dma_buf *dmabuf;
	DEFINE_DMA_BUF_EXPORT_INFO(exp_info);

	heap = alioth_ion_find_heap(heap_mask);
	if (!heap) {
		pr_err("no heap for mask %#x\n", heap_mask);
		return ERR_PTR(-EINVAL);
	}

	buf = alioth_ion_alloc_buffer(heap, len);
	if (IS_ERR(buf))
		return ERR_CAST(buf);

	exp_info.ops = &alioth_ion_dmabuf_ops;
	exp_info.size = buf->size;
	exp_info.flags = O_RDWR;
	exp_info.priv = buf;
	exp_info.exp_name = "alioth-ion";

	dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(dmabuf)) {
		alioth_ion_free_buffer(buf);
		return dmabuf;
	}
	buf->dmabuf = dmabuf;

	return dmabuf;
}

static int alioth_ion_alloc_fd(size_t len, u32 heap_mask, u32 flags)
{
	struct dma_buf *dmabuf;
	int fd;

	dmabuf = alioth_ion_alloc_dmabuf(len, heap_mask);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	fd = dma_buf_fd(dmabuf, O_CLOEXEC);
	if (fd < 0) {
		dma_buf_put(dmabuf);
		/* dma_buf_put() runs release, which frees the buffer */
		return fd;
	}

	return fd;
}

static int alioth_ion_query_heaps(struct ion_heap_query *query)
{
	struct ion_heap_data __user *buffer = u64_to_user_ptr(query->heaps);
	struct ion_heap_data hdata;
	int i, cnt = 0;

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

static long alioth_ion_ioctl(struct file *filp, unsigned int cmd,
			     unsigned long arg)
{
	union {
		struct ion_allocation_data alloc;
		struct ion_heap_query query;
	} data;
	unsigned int dir;
	int ret = 0;

	if (_IOC_SIZE(cmd) > sizeof(data))
		return -EINVAL;

	dir = _IOC_DIR(cmd);

	if (copy_from_user(&data, (void __user *)arg, _IOC_SIZE(cmd)))
		return -EFAULT;

	switch (cmd) {
	case ION_IOC_ALLOC: {
		int fd;

		fd = alioth_ion_alloc_fd(data.alloc.len,
					 data.alloc.heap_id_mask,
					 data.alloc.flags);
		if (fd < 0) {
			pr_err("alloc len=%llu mask=%#x failed: %d\n",
			       data.alloc.len, data.alloc.heap_id_mask, fd);
			return fd;
		}
		pr_info("alloc len=%llu mask=%#x -> fd=%d (%s:%d)\n",
			data.alloc.len, data.alloc.heap_id_mask, fd,
			current->comm, current->pid);
		data.alloc.fd = fd;
		break;
	}
	case ION_IOC_HEAP_QUERY:
		ret = alioth_ion_query_heaps(&data.query);
		break;
	default:
		pr_err("unknown ioctl %#x (%s:%d)\n", cmd, current->comm,
		       current->pid);
		return -ENOTTY;
	}

	if ((dir & _IOC_READ) &&
	    copy_to_user((void __user *)arg, &data, _IOC_SIZE(cmd)))
		return -EFAULT;

	return ret;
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
		strscpy(alioth_heaps[count].name, type_name,
			sizeof(alioth_heaps[count].name));
		alioth_heaps[count].dev = &cdev->dev;
		alioth_heaps[count].contiguous = contiguous;
		pr_info("heap %u (%s): %s\n", id, type_name,
			contiguous ? "contiguous" : "pages");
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
	if (heap) {
		buf = alioth_ion_alloc_buffer(heap, PAGE_SIZE);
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
		pr_cont(" %u:%s", alioth_heaps[i].id,
			alioth_heaps[i].contiguous ? "cma" : "pages");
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
