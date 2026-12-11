/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * alioth 6.1: bring-up shim for the vendor kgsl port.
 *
 * The vendor 4.19 GPU driver votes for DDR bandwidth through msm-bus.  Upstream
 * 6.1 replaced that with the interconnect framework, which needs per-platform
 * data we do not have yet.  These helpers keep kgsl linkable and simply do not
 * vote; replace them with icc votes once the GPU runs.
 */
#ifndef _ALIOTH_MSM_BUS_SHIM_H
#define _ALIOTH_MSM_BUS_SHIM_H

#include <linux/types.h>
#include <linux/platform_device.h>

#define MSM_BUS_MAX_TCS_CMDS	4
#define MSM_BUS_SLAVE_EBI_CH	0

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

struct msm_bus_scale_pdata {
	struct msm_bus_paths *usecase;
	unsigned int num_usecases;
	const char *name;
};

struct msm_bus_tcs_usecase {
	unsigned int num_cmds;
	struct tcs_cmd cmds[MSM_BUS_MAX_TCS_CMDS];
};

struct msm_bus_tcs_handle {
	unsigned int num_usecases;
	struct msm_bus_tcs_usecase *usecases;
};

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

static inline int
msm_bus_scale_query_tcs_cmd_all(struct msm_bus_tcs_handle *hdl, uint32_t cl)
{
	return 0;
}

static inline struct msm_bus_scale_pdata *
msm_bus_cl_get_pdata(struct platform_device *pdev)
{
	return NULL;
}

static inline struct msm_bus_scale_pdata *
msm_bus_pdata_from_node(struct device_node *np, const char *name)
{
	return NULL;
}

static inline struct msm_bus_scale_pdata *
msm_bus_cl_get_pdata_from_dev(struct device *dev)
{
	return NULL;
}

#endif
