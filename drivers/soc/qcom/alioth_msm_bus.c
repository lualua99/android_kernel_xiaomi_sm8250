// SPDX-License-Identifier: GPL-2.0-only
/*
 * alioth 6.1: msm_bus -> interconnect (icc) compatibility layer.
 *
 * Vendor 4.19 drivers (kgsl today, the camera techpack and friends later) call
 * msm_bus_scale_register_client()/msm_bus_scale_client_update_request() and get
 * their bandwidth table from the device-tree properties
 *
 *	qcom,msm-bus,name	  = "grp3d";
 *	qcom,msm-bus,num-cases	  = <12>;
 *	qcom,msm-bus,num-paths	  = <1>;
 *	qcom,msm-bus,vectors-KBps = <26 512 0 2136064>, ...;
 *
 * Upstream 6.1 has no msm_bus.  This file parses the very same properties (the
 * rules are copied from alioth-4.19 drivers/soc/qcom/msm_bus/msm_bus_of.c:
 * num-cases * num-paths quadruplets of <src dst ab_kbps ib_kbps>, KB -> bytes
 * via *1024) and then decides what to do with the votes:
 *
 *   mode 0 "off"      msm_bus_cl_get_pdata() returns NULL, register_client()
 *		       returns the legacy dummy handle 1 and update_request()
 *		       is a no-op.  Byte for byte the behaviour of the original
 *		       bring-up stub; this is the default and the rollback.
 *
 *   mode 1 "observe"  the table is parsed and handed to the driver, clients
 *		       register, every vote lands in debugfs
 *		       (/sys/kernel/debug/alioth-msm-bus/clients), but nothing is
 *		       sent to hardware.  Use it to check that the vendor driver
 *		       finds its table and that the wanted votes make sense.
 *
 *   mode 2 "icc"      as observe, and every path that resolves to an
 *		       interconnect provider is actually voted through
 *		       icc_set_bw()/icc_enable().  A path whose provider is
 *		       missing (every path on this DT today: the vendor kona DTS
 *		       carries no interconnect provider nodes) degrades to
 *		       observe for that path with an explicit log line.
 *
 * Selecting a mode: alioth_msm_bus.mode=<0|1|2> on the kernel command line, or
 * /sys/module/alioth_msm_bus/parameters/mode at runtime.  Modes 1 and 2 also
 * need CONFIG_ALIOTH_MSM_BUS_ICC=y; with that symbol off the header falls back
 * to the static no-op stubs and this file is not built at all.
 */

#define pr_fmt(fmt)	"alioth-msm-bus: " fmt

#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/idr.h>
#include <linux/interconnect.h>
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/list.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/alioth_probe.h>
#include <linux/msm-bus.h>
#include <linux/alioth_bus_rpmh.h>

extern int alioth_bus_tcs_query(const struct msm_bus_scale_pdata *pdata,
				struct msm_bus_tcs_handle *hdl);
extern void __init alioth_bus_tcs_init(void);

#define ALIOTH_BUS_MODE_OFF		0
#define ALIOTH_BUS_MODE_OBSERVE		1
#define ALIOTH_BUS_MODE_ICC		2

/* Sanity limits: the vendor DT uses 1..12 usecases and 1..2 paths. */
#define ALIOTH_BUS_MAX_CASES		64
#define ALIOTH_BUS_MAX_PATHS		8

#define ALIOTH_BUS_KBTOB(x)		((u64)(x) * 1024)
#define ALIOTH_BUS_BTOKB(x)		div_u64((x), 1024)

static int alioth_bus_mode = ALIOTH_BUS_MODE_OBSERVE;
/* GMU needs a real BW table (num_bwlevels>0) to answer HFI DCVS votes;
 * alioth_msm_bus_tcs.c derives RPMh TCS commands from the vendor
 * kona-bus.dtsi topology + cmd-db, so mode 1 (observe, no icc provider
 * on this DT) is the default.  mode=0 on the cmdline restores the old
 * empty-table behaviour. */
module_param_named(mode, alioth_bus_mode, int, 0644);
MODULE_PARM_DESC(mode,
	"0=off (no pdata, no votes; default), 1=observe (parse DT, record votes, no hardware), 2=icc (parse DT and vote through interconnect)");

struct alioth_bus_path {
	struct icc_path *icc;
	u64 src;
	u64 dst;
};

struct alioth_bus_client {
	struct list_head node;
	unsigned int id;			/* handle, starts at 1 */
	char name[40];

	const struct msm_bus_scale_pdata *pdata;
	bool owns_pdata;			/* parsed here, free on unregister */

	struct device *dev;
	bool dev_ref;				/* we hold a ref on dev */
	unsigned int num_paths;
	struct alioth_bus_path *paths;

	unsigned int cur;			/* current usecase index */
	u64 cur_ab;
	u64 cur_ib;
};

static DEFINE_MUTEX(alioth_bus_lock);
static LIST_HEAD(alioth_bus_clients);
static DEFINE_IDA(alioth_bus_ida);

/* ------------------------------------------------------------------ */
/* Device tree parsing (mirrors vendor msm_bus_of.c:get_pdata())       */
/* ------------------------------------------------------------------ */

static int alioth_bus_parse_vectors(struct device_node *np, int num_cases,
				    int num_paths, struct msm_bus_paths *usecase)
{
	const char *prop = "qcom,msm-bus,vectors-KBps";
	int i, j;

	for (i = 0; i < num_cases; i++) {
		usecase[i].num_paths = num_paths;
		usecase[i].vectors = kcalloc(num_paths,
					     sizeof(struct msm_bus_vectors),
					     GFP_KERNEL);
		if (!usecase[i].vectors)
			return -ENOMEM;

		for (j = 0; j < num_paths; j++) {
			unsigned int idx = (i * num_paths + j) * 4;
			u32 src, dst, ab, ib;

			if (of_property_read_u32_index(np, prop, idx, &src) ||
			    of_property_read_u32_index(np, prop, idx + 1, &dst) ||
			    of_property_read_u32_index(np, prop, idx + 2, &ab) ||
			    of_property_read_u32_index(np, prop, idx + 3, &ib))
				return -EINVAL;

			usecase[i].vectors[j].src = src;
			usecase[i].vectors[j].dst = dst;
			usecase[i].vectors[j].ab = ALIOTH_BUS_KBTOB(ab);
			usecase[i].vectors[j].ib = ALIOTH_BUS_KBTOB(ib);
		}
	}

	return 0;
}

/**
 * alioth_bus_parse_pdata - build an msm_bus_scale_pdata from a DT node
 * @np: node carrying the qcom,msm-bus,* properties (the client node itself, or
 *      one of its "qcom,gpu-bus-table-*" children)
 * @dev: owning device, may be NULL
 *
 * Returns a heap allocated table (freed on client unregister) or NULL when the
 * node does not describe a bus table.
 */
static struct msm_bus_scale_pdata *alioth_bus_parse_pdata(struct device_node *np,
							  struct device *dev)
{
	struct msm_bus_scale_pdata *pdata;
	struct msm_bus_paths *usecase;
	const char *name = NULL;
	u32 num_cases, num_paths;
	int nvec, ret;

	if (!np)
		return NULL;

	if (of_property_read_u32(np, "qcom,msm-bus,num-cases", &num_cases) ||
	    of_property_read_u32(np, "qcom,msm-bus,num-paths", &num_paths))
		return NULL;

	if (!num_cases || num_cases > ALIOTH_BUS_MAX_CASES ||
	    !num_paths || num_paths > ALIOTH_BUS_MAX_PATHS)
		return NULL;

	nvec = of_property_count_elems_of_size(np, "qcom,msm-bus,vectors-KBps",
					       sizeof(u32));
	if (nvec != (int)(num_cases * num_paths * 4)) {
		pr_warn("%pOF: bad qcom,msm-bus,vectors-KBps length %d (want %u)\n",
			np, nvec, num_cases * num_paths * 4);
		return NULL;
	}

	if (of_property_read_bool(np, "qcom,msm-bus,alc-voter")) {
		pr_info("%pOF: ALC (latency) voter tables are not modelled, no pdata\n",
			np);
		return NULL;
	}

	pdata = kzalloc(sizeof(*pdata), GFP_KERNEL);
	usecase = kcalloc(num_cases, sizeof(*usecase), GFP_KERNEL);
	if (!pdata || !usecase)
		goto err_free;

	of_property_read_string(np, "qcom,msm-bus,name", &name);

	pdata->usecase = usecase;
	pdata->num_usecases = num_cases;
	pdata->name = name;
	pdata->active_only = of_property_read_bool(np,
					"qcom,msm-bus,active-only");
	pdata->dev = dev;
	pdata->of_node = np;
	pdata->magic = ALIOTH_BUS_PDATA_MAGIC;

	ret = alioth_bus_parse_vectors(np, num_cases, num_paths, usecase);
	if (ret)
		goto err_free_vectors;

	return pdata;

err_free_vectors:
	while (num_cases--)
		kfree(usecase[num_cases].vectors);
	kfree(usecase);
	kfree(pdata);
	return NULL;

err_free:
	kfree(usecase);
	kfree(pdata);
	return NULL;
}

static void alioth_bus_free_pdata(struct msm_bus_scale_pdata *pdata)
{
	unsigned int i;

	if (!pdata)
		return;

	for (i = 0; i < pdata->num_usecases; i++)
		kfree(pdata->usecase[i].vectors);
	kfree(pdata->usecase);
	kfree(pdata);
}

/* ------------------------------------------------------------------ */
/* Public parsing entry points                                         */
/* ------------------------------------------------------------------ */

struct msm_bus_scale_pdata *msm_bus_cl_get_pdata(struct platform_device *pdev)
{
	if (alioth_bus_mode == ALIOTH_BUS_MODE_OFF || !pdev)
		return NULL;

	return alioth_bus_parse_pdata(pdev->dev.of_node, &pdev->dev);
}
EXPORT_SYMBOL(msm_bus_cl_get_pdata);

struct msm_bus_scale_pdata *msm_bus_cl_get_pdata_from_dev(struct device *dev)
{
	if (alioth_bus_mode == ALIOTH_BUS_MODE_OFF || !dev)
		return NULL;

	return alioth_bus_parse_pdata(dev->of_node, dev);
}
EXPORT_SYMBOL(msm_bus_cl_get_pdata_from_dev);

/*
 * kgsl looks up its "qcom,gpu-bus-table-*" child node and hands us the node
 * (the 4.19 signature took a platform_device plus an of_node; the 6.1 port
 * passes the node plus a name).  @name is informational only: the table name
 * always comes from qcom,msm-bus,name, exactly like the vendor code.
 */
struct msm_bus_scale_pdata *msm_bus_pdata_from_node(struct device_node *np,
						    const char *name)
{
	if (alioth_bus_mode == ALIOTH_BUS_MODE_OFF)
		return NULL;

	return alioth_bus_parse_pdata(np, NULL);
}
EXPORT_SYMBOL(msm_bus_pdata_from_node);

/*
 * The vendor implementation kept the parsed table in devres.  Here the table is
 * plain kmalloc memory owned by the registered client and released when the
 * client unregisters; nothing in this tree calls this hook.
 */
void msm_bus_cl_clear_pdata(struct msm_bus_scale_pdata *pdata)
{
}
EXPORT_SYMBOL(msm_bus_cl_clear_pdata);

/* ------------------------------------------------------------------ */
/* Client registration and voting                                      */
/* ------------------------------------------------------------------ */

/* Walk up from @np until a node backed by a platform device is found. */
static struct device *alioth_bus_dev_from_node(struct device_node *np)
{
	struct platform_device *pdev;
	struct device_node *cur;

	for (cur = np; cur; cur = cur->parent) {
		pdev = of_find_device_by_node(cur);
		if (pdev)
			return &pdev->dev;	/* ref taken; put at unregister */
	}

	return NULL;
}

static struct alioth_bus_client *alioth_bus_find_locked(uint32_t cl)
{
	struct alioth_bus_client *c;

	list_for_each_entry(c, &alioth_bus_clients, node)
		if (c->id == cl)
			return c;

	return NULL;
}

static void alioth_bus_bind_icc(struct alioth_bus_client *c)
{
	struct device *dev = c->dev;
	const char *path_name = NULL;
	int nnames, i, resolved = 0;

	if (!dev && c->pdata->of_node) {
		dev = alioth_bus_dev_from_node(c->pdata->of_node);
		if (dev) {
			c->dev = dev;
			c->dev_ref = true;
		}
	}

	if (!dev || !dev->of_node) {
		pr_info("client %u (%s): no client device, votes are recorded but not applied\n",
			c->id, c->name);
		return;
	}

	nnames = of_property_count_strings(dev->of_node,
					   "qcom,msm-bus,icc-paths");

	for (i = 0; i < c->num_paths; i++) {
		struct icc_path *path;

		if (nnames > 0) {
			if (i >= nnames ||
			    of_property_read_string_index(dev->of_node,
					"qcom,msm-bus,icc-paths", i,
					&path_name)) {
				pr_warn("client %u (%s): missing qcom,msm-bus,icc-paths[%d]\n",
					c->id, c->name, i);
				continue;
			}
			path = of_icc_get(dev, path_name);
		} else {
			path = of_icc_get_by_index(dev, i);
		}

		/*
		 * of_icc_get*() returns NULL when the consumer node has no
		 * "interconnects" property: on this DT that is the normal case,
		 * there are no interconnect provider nodes at all yet.
		 */
		if (IS_ERR_OR_NULL(path)) {
			if (IS_ERR(path))
				pr_info("client %u (%s): path %d (src %llu dst %llu) has no interconnect provider: %ld\n",
					c->id, c->name, i,
					(unsigned long long)c->paths[i].src,
					(unsigned long long)c->paths[i].dst,
					PTR_ERR(path));
			else
				pr_info("client %u (%s): path %d (src %llu dst %llu) has no interconnects DT entry\n",
					c->id, c->name, i,
					(unsigned long long)c->paths[i].src,
					(unsigned long long)c->paths[i].dst);
			continue;
		}

		c->paths[i].icc = path;
		resolved++;
	}

	if (resolved)
		pr_info("client %u (%s): voting through icc on %d/%u paths\n",
			c->id, c->name, resolved, c->num_paths);
	else
		pr_info("client %u (%s): no icc provider for any of its %u paths, votes are recorded but not applied\n",
			c->id, c->name, c->num_paths);
}

uint32_t msm_bus_scale_register_client(struct msm_bus_scale_pdata *pdata)
{
	struct alioth_bus_client *c;
	unsigned int i, npaths;
	int id;

	if (alioth_bus_mode == ALIOTH_BUS_MODE_OFF)
		return 1;	/* legacy stub handle */

	if (!pdata || !pdata->usecase || !pdata->num_usecases) {
		pr_warn("register_client() without a usable bus table\n");
		return 0;
	}

	npaths = pdata->usecase[0].num_paths;
	if (!npaths) {
		pr_warn("register_client() for %s with zero paths\n",
			pdata->name ? pdata->name : "?");
		return 0;
	}

	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return 0;

	c->paths = kcalloc(npaths, sizeof(*c->paths), GFP_KERNEL);
	if (!c->paths)
		goto err_free;

	id = ida_alloc(&alioth_bus_ida, GFP_KERNEL);
	if (id < 0)
		goto err_free;

	c->id = id + 1;
	snprintf(c->name, sizeof(c->name), "%s",
		 pdata->name ? pdata->name : "anonymous");
	c->pdata = pdata;
	c->owns_pdata = (pdata->magic == ALIOTH_BUS_PDATA_MAGIC);
	c->dev = pdata->dev;
	c->num_paths = npaths;

	for (i = 0; i < npaths; i++) {
		c->paths[i].src = pdata->usecase[0].vectors[i].src;
		c->paths[i].dst = pdata->usecase[0].vectors[i].dst;
	}

	if (alioth_bus_mode == ALIOTH_BUS_MODE_ICC)
		alioth_bus_bind_icc(c);

	mutex_lock(&alioth_bus_lock);
	list_add_tail(&c->node, &alioth_bus_clients);
	mutex_unlock(&alioth_bus_lock);

	pr_info("client %u (%s) registered: %u usecases, %u paths, mode %s\n",
		c->id, c->name, pdata->num_usecases, npaths,
		alioth_bus_mode == ALIOTH_BUS_MODE_ICC ? "icc" : "observe");

	return c->id;

err_free:
	kfree(c->paths);
	kfree(c);
	return 0;
}
EXPORT_SYMBOL(msm_bus_scale_register_client);

static void alioth_bus_apply(struct alioth_bus_client *c, unsigned int index)
{
	const struct msm_bus_paths *usecase = &c->pdata->usecase[index];
	unsigned int i;

	c->cur_ab = 0;
	c->cur_ib = 0;

	for (i = 0; i < usecase->num_paths && i < c->num_paths; i++) {
		u64 ab = usecase->vectors[i].ab;
		u64 ib = usecase->vectors[i].ib;
		struct icc_path *path = c->paths[i].icc;
		u32 avg_kbps, peak_kbps;

		c->cur_ab += ab;
		c->cur_ib += ib;

		if (!path)
			continue;

		/*
		 * msm_bus votes are in bytes/s (vendor msm_bus_of.c converts the
		 * DT KBps with *1024); icc wants kB/s, so divide back.
		 */
		avg_kbps = (u32)min_t(u64, ALIOTH_BUS_BTOKB(ab), U32_MAX);
		peak_kbps = (u32)min_t(u64, ALIOTH_BUS_BTOKB(ib), U32_MAX);

		icc_set_bw(path, avg_kbps, peak_kbps);

		/* usecase 0 of a vendor bus table is "bus off" */
		if (!ab && !ib)
			icc_disable(path);
		else
			icc_enable(path);
	}

	/* A/B (bit30): restore the vendor 4.19 CPU-side RPMh active-only
	 * TCS writes that msm_bus_commit_data() made on every update.
	 */
	if (ALIOTH_OPT(ALIOTH_OPT_BUS_RPMH_VOTE)) {
		struct alioth_bus_rpmh_cmd cmds[MSM_BUS_MAX_TCS_CMDS];
		int n;

		n = alioth_bus_tcs_query_usecase(c->pdata, index, cmds,
						MSM_BUS_MAX_TCS_CMDS);
		if (n > 0) {
			pr_info("DIAG bus-rpmh: client=%s uc=%u cmds=%d\n",
				c->name, index, n);
			alioth_bus_rpmh_vote(c->dev, cmds, n);
		}
	}
}

int msm_bus_scale_client_update_request(uint32_t cl, unsigned int index)
{
	struct alioth_bus_client *c;
	int ret = 0;

	if (alioth_bus_mode == ALIOTH_BUS_MODE_OFF)
		return 0;	/* legacy stub */

	mutex_lock(&alioth_bus_lock);
	c = alioth_bus_find_locked(cl);
	if (!c) {
		ret = -ENXIO;
		goto out;
	}

	if (index >= c->pdata->num_usecases) {
		pr_warn("client %u (%s): bad usecase index %u (num %u)\n",
			cl, c->name, index, c->pdata->num_usecases);
		ret = -ENXIO;
		goto out;
	}

	if (index == c->cur)
		goto out;

	alioth_bus_apply(c, index);
	c->cur = index;

out:
	mutex_unlock(&alioth_bus_lock);
	return ret;
}
EXPORT_SYMBOL(msm_bus_scale_client_update_request);

void msm_bus_scale_unregister_client(uint32_t cl)
{
	struct alioth_bus_client *c, *other;
	bool pdata_shared = false;
	unsigned int i;

	if (alioth_bus_mode == ALIOTH_BUS_MODE_OFF)
		return;		/* legacy stub */

	mutex_lock(&alioth_bus_lock);
	c = alioth_bus_find_locked(cl);
	if (!c) {
		mutex_unlock(&alioth_bus_lock);
		return;
	}
	list_del(&c->node);
	ida_free(&alioth_bus_ida, c->id - 1);

	/* the same table can be registered more than once by one driver */
	list_for_each_entry(other, &alioth_bus_clients, node) {
		if (other->pdata == c->pdata) {
			pdata_shared = true;
			break;
		}
	}
	mutex_unlock(&alioth_bus_lock);

	for (i = 0; i < c->num_paths; i++) {
		if (!c->paths[i].icc)
			continue;
		icc_disable(c->paths[i].icc);
		icc_put(c->paths[i].icc);
	}

	if (c->dev_ref && c->dev)
		put_device(c->dev);

	if (c->owns_pdata && !pdata_shared)
		alioth_bus_free_pdata((struct msm_bus_scale_pdata *)c->pdata);

	kfree(c->paths);
	kfree(c);
}
EXPORT_SYMBOL(msm_bus_scale_unregister_client);

/* ------------------------------------------------------------------ */
/* debugfs: what did the drivers ask for?                              */
/* ------------------------------------------------------------------ */

static const char *alioth_bus_mode_name(void)
{
	switch (alioth_bus_mode) {
	case ALIOTH_BUS_MODE_OFF:
		return "off: no pdata, no votes";
	case ALIOTH_BUS_MODE_OBSERVE:
		return "observe: parse DT, record votes only";
	case ALIOTH_BUS_MODE_ICC:
		return "icc: parse DT, vote through interconnect";
	default:
		return "unknown";
	}
}

#if IS_ENABLED(CONFIG_DEBUG_FS)
static struct dentry *alioth_bus_dbgfs;

static int alioth_bus_clients_show(struct seq_file *s, void *unused)
{
	struct alioth_bus_client *c;
	unsigned int i;

	seq_printf(s, "mode: %d (%s)\n", alioth_bus_mode,
		   alioth_bus_mode_name());

	mutex_lock(&alioth_bus_lock);
	list_for_each_entry(c, &alioth_bus_clients, node) {
		seq_printf(s, "client %u \"%s\" dev=%s: %u usecases, %u paths, usecase %u, ab %llu B/s, ib %llu B/s\n",
			   c->id, c->name,
			   c->dev ? dev_name(c->dev) : "(none)",
			   c->pdata->num_usecases, c->num_paths, c->cur,
			   (unsigned long long)c->cur_ab,
			   (unsigned long long)c->cur_ib);
		for (i = 0; i < c->num_paths; i++)
			seq_printf(s, "  path %u: src %llu dst %llu icc %s\n",
				   i,
				   (unsigned long long)c->paths[i].src,
				   (unsigned long long)c->paths[i].dst,
				   c->paths[i].icc
					? icc_get_name(c->paths[i].icc)
					: "unresolved");
	}
	mutex_unlock(&alioth_bus_lock);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(alioth_bus_clients);

static void alioth_bus_debugfs_init(void)
{
	alioth_bus_dbgfs = debugfs_create_dir("alioth-msm-bus", NULL);
	debugfs_create_file("clients", 0444, alioth_bus_dbgfs, NULL,
			    &alioth_bus_clients_fops);
}
#else
static void alioth_bus_debugfs_init(void)
{
}
#endif /* CONFIG_DEBUG_FS */

static int __init alioth_bus_init(void)
{
	alioth_bus_tcs_init();
	alioth_bus_debugfs_init();

	pr_info("msm_bus compatibility layer ready, mode %d (%s)\n",
		alioth_bus_mode, alioth_bus_mode_name());

	return 0;
}
late_initcall(alioth_bus_init);

int msm_bus_scale_query_tcs_cmd_all(struct msm_bus_tcs_handle *hdl,
				    uint32_t cl)
{
	struct alioth_bus_client *c;
	int ret = -ENXIO;

	mutex_lock(&alioth_bus_lock);
	list_for_each_entry(c, &alioth_bus_clients, node) {
		if (c->id == cl) {
			ret = alioth_bus_tcs_query(c->pdata, hdl);
			break;
		}
	}
	mutex_unlock(&alioth_bus_lock);
	return ret;
}
EXPORT_SYMBOL(msm_bus_scale_query_tcs_cmd_all);
