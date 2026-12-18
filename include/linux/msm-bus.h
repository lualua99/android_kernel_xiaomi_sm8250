/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * alioth 6.1: msm_bus compatibility layer.
 *
 * The vendor 4.19 kernel votes for DDR/NoC bandwidth through msm-bus
 * (msm_bus_scale_register_client() / msm_bus_scale_client_update_request() and
 * the device-tree "qcom,msm-bus,vectors-KBps" tables).  Upstream 6.1 dropped
 * that framework in favour of interconnect (icc), so the vendor drivers have
 * nothing to call into.
 *
 * This header is the single place that bridges the two worlds:
 *
 *   CONFIG_ALIOTH_MSM_BUS_ICC=y  ->  drivers/soc/qcom/alioth_msm_bus.c,
 *                                    an adapter that parses the same DT
 *                                    properties and (optionally) forwards the
 *                                    votes to icc providers.
 *   CONFIG_ALIOTH_MSM_BUS_ICC=n  ->  the original bring-up stubs below, i.e.
 *                                    "no pdata, never vote".  This is the
 *                                    one-Kconfig-symbol rollback.
 *
 * Even with the adapter built in, the runtime default is msm_bus "off"
 * (alioth_msm_bus.mode=0), which behaves exactly like the stubs.  See
 * notes/bus-port.md for the mode matrix and the rollback procedure.
 */
#ifndef _ALIOTH_MSM_BUS_SHIM_H
#define _ALIOTH_MSM_BUS_SHIM_H

#include <linux/types.h>
#include <linux/kconfig.h>
#include <linux/platform_device.h>
#include <linux/of.h>

/*
 * Vendor values (alioth-4.19: include/linux/msm-bus.h and
 * include/dt-bindings/msm/msm-bus-ids.h).  Keep the numbers identical: the
 * vendor DT ("<26 512 ...>" in kona-gpu.dtsi) and the vendor drivers compare
 * against MSM_BUS_SLAVE_EBI_CH0 to find the DDR path of a bus table.
 */
#define MSM_BUS_MAX_TCS_CMDS	4
#define MSM_BUS_SLAVE_EBI_CH0	512
#define MSM_BUS_MASTER_GRAPHICS_3D	26

struct tcs_cmd {
	u32 addr;
	u32 data;
	bool wait;
};

struct msm_bus_vectors {
	u64 src;
	u64 dst;
	u64 ab;
	u64 ib;
};

struct msm_bus_paths {
	unsigned int num_paths;
	struct msm_bus_vectors *vectors;
};

struct msm_bus_lat_vectors {
	u64 fal_ns;
	u64 idle_t_ns;
};

/*
 * Field order of the first three members matches the 4.19 structure as well as
 * the 6.1 bring-up stub, so both positional and designated initialisers from
 * the vendor drivers keep compiling.  Everything from usecase_lat on is
 * appended; it stays zero for statically defined tables.
 */
struct msm_bus_scale_pdata {
	struct msm_bus_paths *usecase;
	unsigned int num_usecases;
	const char *name;

	/* --- 4.19 fields, kept for source compatibility (unused by the shim) */
	struct msm_bus_lat_vectors *usecase_lat;
	unsigned int active_only;
	unsigned int alc;

	/*
	 * --- adapter-private, set by msm_bus_cl_get_pdata()/
	 * msm_bus_pdata_from_node().  Drivers must not touch these.
	 */
	struct device *dev;		/* borrowed, may be NULL */
	struct device_node *of_node;	/* borrowed, may be NULL */
	u32 magic;			/* ALIOTH_BUS_PDATA_MAGIC if we allocated */
};

struct msm_bus_tcs_usecase {
	unsigned int num_cmds;
	struct tcs_cmd cmds[MSM_BUS_MAX_TCS_CMDS];
};

struct msm_bus_tcs_handle {
	unsigned int num_usecases;
	struct msm_bus_tcs_usecase *usecases;
};

/* Marks a table allocated by the adapter; see struct msm_bus_scale_pdata. */
#define ALIOTH_BUS_PDATA_MAGIC	0x616c6974

/* Obsolete 4.19 interface that no driver in this tree uses. */
struct msm_bus_client_handle {
	char *name;
	int mas;
	int slv;
	int first_hop;
	struct device *mas_dev;
	u64 cur_act_ib;
	u64 cur_act_ab;
	u64 cur_dual_ib;
	u64 cur_dual_ab;
	bool active_only;
};

#if IS_ENABLED(CONFIG_ALIOTH_MSM_BUS_ICC)

/*
 * Implemented by drivers/soc/qcom/alioth_msm_bus.c.  The runtime behaviour is
 * selected with alioth_msm_bus.mode= (0=off, 1=observe, 2=icc):
 *   off      msm_bus_cl_get_pdata() returns NULL and register/update are the
 *            same no-ops the bring-up stub used to be.
 *   observe  the DT bus table is parsed and handed to the driver, votes are
 *            recorded in debugfs, but nothing is sent to hardware.
 *   icc      as observe, plus real icc_set_bw() votes for every path that
 *            resolves to an interconnect provider.
 */
uint32_t msm_bus_scale_register_client(struct msm_bus_scale_pdata *pdata);
int msm_bus_scale_client_update_request(uint32_t cl, unsigned int index);
void msm_bus_scale_unregister_client(uint32_t cl);
struct msm_bus_scale_pdata *msm_bus_cl_get_pdata(struct platform_device *pdev);
struct msm_bus_scale_pdata *msm_bus_cl_get_pdata_from_dev(struct device *dev);
struct msm_bus_scale_pdata *msm_bus_pdata_from_node(struct device_node *np,
						    const char *name);
void msm_bus_cl_clear_pdata(struct msm_bus_scale_pdata *pdata);

#else /* !CONFIG_ALIOTH_MSM_BUS_ICC: original bring-up stubs */

static inline uint32_t
msm_bus_scale_register_client(struct msm_bus_scale_pdata *pdata)
{
	return 1;
}

static inline int
msm_bus_scale_client_update_request(uint32_t cl, unsigned int index)
{
	return 0;
}

static inline void msm_bus_scale_unregister_client(uint32_t cl)
{
}

static inline struct msm_bus_scale_pdata *
msm_bus_cl_get_pdata(struct platform_device *pdev)
{
	return NULL;
}

static inline struct msm_bus_scale_pdata *
msm_bus_cl_get_pdata_from_dev(struct device *dev)
{
	return NULL;
}

static inline void
msm_bus_cl_clear_pdata(struct msm_bus_scale_pdata *pdata)
{
}

static inline struct msm_bus_scale_pdata *
msm_bus_pdata_from_node(struct device_node *np, const char *name)
{
	return NULL;
}

static inline void msm_bus_cl_clear_pdata(struct msm_bus_scale_pdata *pdata)
{
}

#endif /* CONFIG_ALIOTH_MSM_BUS_ICC */

/* ------------------------------------------------------------------ */
/* Interfaces that stay no-ops in every configuration.                 */
/* ------------------------------------------------------------------ */

/*
 * The vendor bus driver answered this from its RPMh TCS command cache; an icc
 * adapter has no equivalent, so keep returning success with zero commands
 * (exactly what the bring-up stub did).  kgsl_gmu uses the returned count to
 * build the HFI bandwidth table, see notes/bus-port.md.
 */
static inline int
msm_bus_scale_query_tcs_cmd_all(struct msm_bus_tcs_handle *hdl, uint32_t cl)
{
	return 0;
}

static inline int
msm_bus_scale_query_tcs_cmd(struct msm_bus_tcs_usecase *tcs_usecase,
			    uint32_t cl, unsigned int index)
{
	return 0;
}

static inline int
msm_bus_scale_client_update_context(uint32_t cl, bool active_only,
				    unsigned int ctx_idx)
{
	return 0;
}

static inline struct msm_bus_client_handle *
msm_bus_scale_register(uint32_t mas, uint32_t slv, char *name, bool active_only)
{
	return NULL;
}

static inline void msm_bus_scale_unregister(struct msm_bus_client_handle *cl)
{
}

static inline int
msm_bus_scale_update_bw(struct msm_bus_client_handle *cl, u64 ab, u64 ib)
{
	return 0;
}

static inline int
msm_bus_scale_update_bw_context(struct msm_bus_client_handle *cl, u64 act_ab,
				u64 act_ib, u64 dual_ib, u64 dual_ab)
{
	return 0;
}

static inline int msm_bus_axi_porthalt(int master_port)
{
	return 0;
}

static inline int msm_bus_axi_portunhalt(int master_port)
{
	return 0;
}

static inline int __init msm_bus_fabric_init_driver(void)
{
	return 0;
}

static inline int msm_bus_floor_vote(const char *name, u64 floor_hz)
{
	return -EINVAL;
}

static inline int msm_bus_floor_vote_context(const char *name, u64 floor_hz,
					     bool active_only)
{
	return -EINVAL;
}

#endif /* _ALIOTH_MSM_BUS_SHIM_H */
