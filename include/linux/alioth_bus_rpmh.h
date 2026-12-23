/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __LINUX_ALIOTH_BUS_RPMH_H
#define __LINUX_ALIOTH_BUS_RPMH_H

#include <linux/types.h>

struct device;
struct msm_bus_scale_pdata;

/* Layout-compatible with both <linux/msm-bus.h> and <soc/qcom/tcs.h>
 * struct tcs_cmd (u32 addr, u32 data, u32 wait).  Kept in its own header so
 * those two conflicting definitions never meet in one translation unit.
 */
struct alioth_bus_rpmh_cmd {
	u32 addr;
	u32 data;
	u32 wait;
};

int alioth_bus_tcs_query_usecase(const struct msm_bus_scale_pdata *pdata,
				 unsigned int index,
				 struct alioth_bus_rpmh_cmd *out,
				 unsigned int max_cmds);
void alioth_bus_rpmh_vote(struct device *dev,
			  const struct alioth_bus_rpmh_cmd *cmds,
			  unsigned int n);

#endif
