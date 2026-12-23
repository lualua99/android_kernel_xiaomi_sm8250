// SPDX-License-Identifier: GPL-2.0-only
/*
 * alioth 6.1: CPU-side RPMh active-only voting for the vendor msm_bus path.
 *
 * Vendor 4.19 msm_bus_commit_data() calls rpmh_invalidate() and
 * rpmh_write_batch(req_state=ACTIVE_ONLY, ...) on every bandwidth update.
 * Our msm_bus shim has so far been observe-only (mode 1), so the CPU never
 * sent those DDR/CNOC TCS writes while the GMU firmware votes the same
 * resources autonomously.  This file restores that half of the 4.19
 * behaviour, gated by ALIOTH_OPT_BUS_RPMH_VOTE (bit 30).
 */

#include <linux/alioth_bus_rpmh.h>
#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <soc/qcom/rpmh.h>

static struct device *rpmh_client_dev;
static bool rpmh_client_checked;

static struct device *alioth_rpmh_client_device(void)
{
	struct device_node *np;
	struct platform_device *pdev;

	if (rpmh_client_checked)
		return rpmh_client_dev;
	rpmh_client_checked = true;

	/* rpmh_write*() resolves the RSC through get_rpmh_ctrlr(dev), which
	 * reads dev_get_drvdata(dev->parent).  We therefore need a device
	 * populated under apps_rsc (qcom,drv-id=2), not an arbitrary consumer.
	 */
	np = of_find_node_by_name(NULL, "rpmh-regulator-cxlvl");
	if (!np)
		return NULL;
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (pdev && pdev->dev.parent && dev_get_drvdata(pdev->dev.parent)) {
		rpmh_client_dev = &pdev->dev;
		get_device(rpmh_client_dev);
	}
	return rpmh_client_dev;
}

void alioth_bus_rpmh_vote(struct device *dev,
			  const struct alioth_bus_rpmh_cmd *cmds,
			  unsigned int n)
{
	struct device *rdev = alioth_rpmh_client_device();
	u32 count = n;
	int ret;

	if (!rdev || !n || !cmds)
		return;

	rpmh_invalidate(rdev);
	ret = rpmh_write_batch(rdev, RPMH_ACTIVE_ONLY_STATE,
			       (const struct tcs_cmd *)cmds, &count);
	if (ret)
		pr_err("alioth-bus-rpmh: vote n=%u failed ret=%d\n", n, ret);
	else
		pr_info("DIAG bus-rpmh: vote n=%u sent=%u\n", n, count);
}
