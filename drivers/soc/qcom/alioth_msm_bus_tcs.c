// SPDX-License-Identifier: GPL-2.0-only
/*
 * alioth 6.1: RPMh TCS command generation for the GMU HFI bandwidth table.
 *
 * Mirrors vendor 4.19 drivers/soc/qcom/msm_bus/msm_bus_arb_rpmh.c
 * (query_client_usecase_all -> query_usecase -> query_path ->
 * bcm_query_bus_req -> msm_bus_query_gen -> tcs_cmd_query_list_gen ->
 * tcs_cmd_gen) and msm_bus_fabric_rpmh.c (cmd-db BCM aux data), but only
 * for the paths declared in kona-bus.dtsi and only to answer
 * msm_bus_scale_query_tcs_cmd_all() for kgsl_gmu:gmu_bus_vote_init().
 *
 * It does not touch the RPMh controller or the bus fabric: the commands
 * are returned to the GMU, which votes them itself through HFI.
 */

#define pr_fmt(fmt) "alioth-msm-bus-tcs: " fmt

#include <linux/kernel.h>
#include <linux/msm-bus.h>
#include <linux/alioth_bus_rpmh.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <soc/qcom/cmd-db.h>

int alioth_bus_tcs_query(const struct msm_bus_scale_pdata *pdata,
			 struct msm_bus_tcs_handle *hdl);

#define MAX_BUS_NODES	512
#define MAX_BCMS	80
#define MAX_CONNS	16
#define MAX_NODE_BCMS	8
#define MAX_VCD	16
#define BCM_TCS_CMD_ACV_APPS	0x8

#define BCM_TCS_CMD_COMMIT_MASK	0x40000000U
#define BCM_TCS_CMD_VALID_MASK	0x20000000U
#define BCM_TCS_CMD_VOTE_MASK	0x3FFFU
#define BCM_TCS_CMD(commit, valid, x, y) (			\
	(((commit) & 1U) << 30) | (((valid) & 1U) << 29) |	\
	(((x) & BCM_TCS_CMD_VOTE_MASK) << 14) |			\
	((y) & BCM_TCS_CMD_VOTE_MASK))

struct bcm_db {
	u32 unit_size;
	u16 width;
	u8 clk_domain;
	u8 reserved;
};

struct alioth_bcm {
	struct device_node *np;
	const char *name;
	u32 addr;
	u32 unit_size;
	u16 width;
	u8 clk_domain;
	bool is_acv;
	u64 lnode_ab;
	u64 lnode_ib;
	u64 max_ab;
	u64 max_ib;
	bool in_query;
};

struct alioth_bus_node {
	struct device_node *np;
	u32 cell_id;
	u32 buswidth;
	u32 agg_ports;
	struct alioth_bus_node *conn[MAX_CONNS];
	int nconn;
	struct alioth_bcm *bcms[MAX_NODE_BCMS];
	int nbcms;
	u64 query_ab;
	u64 query_ib;
};

static struct alioth_bus_node bus_nodes[MAX_BUS_NODES];
static int nr_bus_nodes;
static struct alioth_bcm bcms[MAX_BCMS];
static int nr_bcms;
static bool tcs_ready;
/* Static work buffers: the kernel has a 2048-byte frame limit and the
 * vendor topology has >200 nodes.  Caller holds alioth_bus_lock. */
static struct alioth_bus_node *bfs_queue[MAX_BUS_NODES];
static struct alioth_bus_node *path_buf[MAX_BUS_NODES];
static int bfs_prev[MAX_BUS_NODES];

/* Exact semantics of vendor 4.19 msm_bus_arb_adhoc.c:msm_bus_div64(). */
static u64 bus_div64(u64 num, unsigned int base)
{
	if (num > 0 && num < base)
		return 1;
	switch (base) {
	case 0:
		return 0;
	case 1: return num;
	case 2: return num >> 1;
	case 4: return num >> 2;
	case 8: return num >> 3;
	case 16: return num >> 4;
	case 32: return num >> 5;
	default: return num / base;
	}
}

static struct alioth_bus_node *node_by_np(struct device_node *np)
{
	int i;
	for (i = 0; i < nr_bus_nodes; i++)
		if (bus_nodes[i].np == np)
			return &bus_nodes[i];
	return NULL;
}

static struct alioth_bcm *bcm_by_np(struct device_node *np)
{
	int i;
	for (i = 0; i < nr_bcms; i++)
		if (bcms[i].np == np)
			return &bcms[i];
	return NULL;
}

static struct alioth_bus_node *node_by_id(u32 id)
{
	int i;
	for (i = 0; i < nr_bus_nodes; i++)
		if (bus_nodes[i].cell_id == id)
			return &bus_nodes[i];
	return NULL;
}

static void __init scan_node(struct device_node *np)
{
	struct alioth_bus_node *n;
	struct device_node *child;
	const char *bcm_name = NULL;
	struct bcm_db aux = {};
	size_t aux_len = 0;
	const void *aux_ptr;

	if (nr_bus_nodes >= MAX_BUS_NODES)
		return;

	if (!of_property_read_string(np, "qcom,bcm-name", &bcm_name)) {
		if (nr_bcms < MAX_BCMS) {
			struct alioth_bcm *b = &bcms[nr_bcms];
			b->np = np;
			b->name = bcm_name;
			b->is_acv = !strcmp(bcm_name, "ACV");
			b->addr = cmd_db_read_addr(bcm_name);
			aux_ptr = cmd_db_read_aux_data(bcm_name, &aux_len);
			if (!IS_ERR(aux_ptr) && aux_len >= sizeof(aux)) {
				memcpy(&aux, aux_ptr, sizeof(aux));
				b->unit_size = aux.unit_size;
				b->width = aux.width;
				b->clk_domain = aux.clk_domain;
			}
			if (b->addr && b->unit_size && b->width)
				nr_bcms++;
			else
				pr_info("skip bcm %s: addr=0x%x unit=%u width=%u\n",
					bcm_name, b->addr, b->unit_size, b->width);
		}
	}

	n = &bus_nodes[nr_bus_nodes];
	n->np = np;
	if (of_property_read_u32(np, "cell-id", &n->cell_id))
		n->cell_id = ~0U;
	of_property_read_u32(np, "qcom,buswidth", &n->buswidth);
	of_property_read_u32(np, "qcom,agg-ports", &n->agg_ports);
	nr_bus_nodes++;

	for_each_child_of_node(np, child)
		scan_node(child);
}

static void __init resolve_links(void)
{
	struct alioth_bus_node *n;
	struct device_node *ph;
	struct alioth_bcm *b;
	int i;

	for (i = 0; i < nr_bus_nodes; i++) {
		n = &bus_nodes[i];
		for (n->nconn = 0; n->nconn < MAX_CONNS; n->nconn++) {
			ph = of_parse_phandle(n->np, "qcom,connections", n->nconn);
			if (!ph)
				break;
			n->conn[n->nconn] = node_by_np(ph);
			of_node_put(ph);
		}
		for (n->nbcms = 0; n->nbcms < MAX_NODE_BCMS; n->nbcms++) {
			ph = of_parse_phandle(n->np, "qcom,bcms", n->nbcms);
			if (!ph)
				break;
			b = bcm_by_np(ph);
			n->bcms[n->nbcms] = b;
			of_node_put(ph);
		}
	}
}

void __init alioth_bus_tcs_init(void)
{
	struct device_node *root = of_find_node_by_path("/soc/ad-hoc-bus");
	struct device_node *child;
	int ok = 0, i;

	if (!root) {
		/* Fall back to the qcom,msm-bus-device node anywhere under /soc. */
		struct device_node *soc = of_find_node_by_path("/soc");
		if (soc) {
			for_each_child_of_node(soc, child) {
				if (of_device_is_compatible(child,
							    "qcom,msm-bus-device")) {
					root = of_node_get(child);
					break;
				}
			}
			of_node_put(soc);
		}
	}
	if (!root)
		return;
	scan_node(root);
	of_node_put(root);
	resolve_links();
	for (i = 0; i < nr_bcms; i++)
		if (bcms[i].addr)
			ok++;
	tcs_ready = ok > 0;
	pr_info("topology scanned: %u nodes, %u/%u cmd-db bcms (cmd_db_ready=%d)\n",
		nr_bus_nodes, ok, nr_bcms, cmd_db_ready());
}

/* BFS over qcom,connections (matches vendor 4.19 getpath()). */
static int find_path(struct alioth_bus_node *src, u32 dst_id,
		     struct alioth_bus_node **out, int max)
{
	int head = 0, tail = 0, i;

	if (!src)
		return 0;
	bfs_queue[tail] = src;
	bfs_prev[tail] = -1;
	tail++;
	while (head < tail) {
		struct alioth_bus_node *cur = bfs_queue[head];
		int idx = head;
		head++;
		if (cur->cell_id == dst_id) {
			int n = 0, k;
			for (k = idx; k >= 0; k = bfs_prev[k])
				if (n < max)
					out[n++] = bfs_queue[k];
			for (i = 0; i < n / 2; i++) {
				struct alioth_bus_node *tmp = out[i];
				out[i] = out[n - 1 - i];
				out[n - 1 - i] = tmp;
			}
			return n;
		}
		for (i = 0; i < cur->nconn && tail < MAX_BUS_NODES; i++) {
			struct alioth_bus_node *c = cur->conn[i];
			int j, seen = 0;
			if (!c)
				continue;
			for (j = 0; j < tail; j++)
				if (bfs_queue[j] == c) {
					seen = 1;
					break;
				}
			if (seen)
				continue;
			bfs_queue[tail] = c;
			bfs_prev[tail] = idx;
			tail++;
		}
	}
	return 0;
}

int alioth_bus_tcs_query_usecase(const struct msm_bus_scale_pdata *pdata,
				 unsigned int index,
				 struct alioth_bus_rpmh_cmd *out,
				 unsigned int max_cmds)
{
	struct msm_bus_tcs_handle hdl;
	unsigned int i, n = 0;
	int ret;

	if (!tcs_ready || !pdata || !out || index >= pdata->num_usecases)
		return 0;

	hdl.num_usecases = pdata->num_usecases;
	hdl.usecases = kcalloc(hdl.num_usecases, sizeof(*hdl.usecases),
			       GFP_KERNEL);
	if (!hdl.usecases)
		return -ENOMEM;

	ret = alioth_bus_tcs_query(pdata, &hdl);
	if (ret)
		goto out;

	for (i = 0; i < hdl.usecases[index].num_cmds && n < max_cmds; i++) {
		struct tcs_cmd *c = &hdl.usecases[index].cmds[i];

		out[n].addr = c->addr;
		out[n].data = c->data;
		out[n].wait = c->wait ? 1 : 0;
		n++;
	}
	ret = (int)n;
out:
	kfree(hdl.usecases);
	return ret;
}

/* vendor bcm_query_bus_req(), per path node and its attached BCMs */
static void bcm_query_node(struct alioth_bus_node *node, u64 ab, u64 ib)
{
	int i;

	node->query_ab = ab;
	node->query_ib = ib;
	for (i = 0; i < node->nbcms; i++) {
		struct alioth_bcm *b = node->bcms[i];
		u64 q_ib, q_ab;
		if (!b)
			continue;
		q_ib = bus_div64(ib * (u64)b->width, node->buswidth ?: 1);
		q_ab = bus_div64(ab * (u64)b->width,
				 (node->buswidth ?: 1) * (node->agg_ports ?: 1));
		b->lnode_ab += q_ab;
		b->lnode_ib = max(b->lnode_ib, q_ib);
	}
}

/* vendor tcs_cmd_query_list_gen() + tcs_cmd_gen() */
static int gen_usecase_cmds(struct alioth_bus_node **path, int npath,
			    struct msm_bus_tcs_usecase *uc, u32 *acv)
{
	struct alioth_bcm *ordered[MAX_BCMS];
	int n = 0, i, j, vcd, k;

	for (i = 0; i < npath; i++) {
		for (j = 0; j < path[i]->nbcms; j++) {
			struct alioth_bcm *b = path[i]->bcms[j];
			if (!b || b->in_query)
				continue;
			b->in_query = true;
			if (n < MAX_BCMS)
				ordered[n++] = b;
		}
	}

	k = 0;
	for (vcd = 0; vcd < MAX_VCD; vcd++) {
		int vcd_start = k;
		for (i = 0; i < n; i++) {
			struct alioth_bcm *b = ordered[i];
			u64 vec_a = 0, vec_b = 0;
			bool commit, valid;
			if (b->clk_domain != vcd)
				continue;
			commit = true;
			for (j = i + 1; j < n; j++) {
				if (ordered[j]->clk_domain == vcd) {
					commit = false;
					break;
				}
			}
			if (b->is_acv) {
				/* vendor bcm_update_acv_req(): cumulative RSC bit */
				if (b->lnode_ab || b->lnode_ib)
					*acv |= BCM_TCS_CMD_ACV_APPS;
				vec_b = *acv;
			} else {
				vec_a = bus_div64(b->lnode_ab, b->unit_size);
				vec_b = bus_div64(b->lnode_ib, b->unit_size);
			}
			valid = (vec_a || vec_b);
			if (k < MSM_BUS_MAX_TCS_CMDS) {
				uc->cmds[k].addr = b->addr;
				uc->cmds[k].data = BCM_TCS_CMD(commit, valid,
							       vec_a, vec_b);
				uc->cmds[k].wait = false;
				k++;
			}
		}
		if (k > vcd_start)
			uc->cmds[k - 1].data |= BCM_TCS_CMD_COMMIT_MASK;
	}
	uc->num_cmds = k;
	return 0;
}

int alioth_bus_tcs_query(const struct msm_bus_scale_pdata *pdata,
			 struct msm_bus_tcs_handle *hdl)
{
	u32 acv = 0;
	unsigned int i, j, n_usecases;
	int ret = 0;

	if (!tcs_ready || !pdata || !pdata->usecase || !hdl || !hdl->usecases)
		return 0;

	/* Vendor query_client_usecase_all() ignores the incoming handle count:
	 * it iterates this client's pdata->num_usecases and writes the count back.
	 * gmu_bus_vote_init() reuses one handle for the grp3d (12) and cnoc (2)
	 * clients, so hdl->num_usecases is the buffer capacity, not a constraint.
	 */
	n_usecases = min_t(unsigned int, pdata->num_usecases, hdl->num_usecases);
	for (i = 0; i < n_usecases; i++) {
		struct msm_bus_tcs_usecase *uc = &hdl->usecases[i];
		int b, n;
		uc->num_cmds = 0;
		for (b = 0; b < nr_bcms; b++) {
			bcms[b].lnode_ab = 0;
			bcms[b].lnode_ib = 0;
			bcms[b].max_ab = 0;
			bcms[b].max_ib = 0;
			bcms[b].in_query = false;
		}
		for (j = 0; j < pdata->usecase[i].num_paths; j++) {
			struct msm_bus_vectors *v =
				&pdata->usecase[i].vectors[j];
			struct alioth_bus_node *src = node_by_id(v->src);
			n = find_path(src, v->dst, path_buf, MAX_BUS_NODES);
			if (!n) {
				pr_warn("no path %u -> %u (usecase %u)\n",
					(unsigned int)v->src, (unsigned int)v->dst, i);
				continue;
			}
			for (b = 0; b < n; b++)
				bcm_query_node(path_buf[b], v->ab, v->ib);
			ret = gen_usecase_cmds(path_buf, n, uc, &acv);
			if (ret)
				return ret;
		}
	}
	hdl->num_usecases = n_usecases;
	if (pdata->name) {
		for (i = 0; i < n_usecases; i++) {
			if (i != 0 && i != n_usecases - 1)
				continue;
			struct msm_bus_tcs_usecase *uc = &hdl->usecases[i];
			int c;
			pr_info("DIAG tcs: client=%s uc=%u cmds=%u\n",
				pdata->name, i, uc->num_cmds);
			for (c = 0; c < uc->num_cmds; c++)
				pr_info("DIAG tcs:   [%d] addr=0x%08x data=0x%08x wait=%d\n",
					c, uc->cmds[c].addr, uc->cmds[c].data,
					uc->cmds[c].wait);
		}
	}
	return 0;
}
