// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2013, The Linux Foundation. All rights reserved.
 */

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/module.h>
#include <linux/reboot.h>
#include <linux/pm.h>
#include <linux/alioth_probe.h>

static void __iomem *msm_ps_hold;
static int deassert_pshold(struct notifier_block *nb, unsigned long action,
			   void *data)
{
	/* Which side pulled PS_HOLD?  This handler is reached both from
	 * kernel_restart() (which prints "Restarting system") and from
	 * emergency_restart() (which does not).  A record here means the
	 * kernel did it; its absence, together with no panic, points at the
	 * secure side.  This printk becomes dump evidence only if a later
	 * normal-path snapshot captures it; there is no panic-safe durable
	 * write in this notifier.
	 *
	 * No partition ladder record here: restart notifiers run in atomic
	 * context and the ladder path allocates a bio (GFP_NOIO) through
	 * __getblk()/submit_bh(), which is not a safe atomic-context write.
	 * The pr_emerg line below is the kernel-side evidence.  It can only be
	 * captured by a normal-path snapshot that runs AFTER this line; an
	 * earlier snapshot cannot contain it, and there is no durable panic
	 * record here. */
	pr_emerg("alioth: PS_HOLD deasserted by kernel, caller %pS\n",
		 __builtin_return_address(0));
	/* A/B: with NO_PSHOLD the register is left alone (and the 10 s mdelay
	 * skipped), so "the machine still resets by itself" becomes a direct
	 * answer: the reset is then not this handler. */
	if (ALIOTH_OPT(ALIOTH_OPT_NO_PSHOLD)) {
		pr_emerg("alioth: PS_HOLD write SKIPPED (NO_PSHOLD set)\n");
		ALIOTH_RESET_NOTE(5);
		return NOTIFY_DONE;
	}

	/* Note 3 = about to drop PS_HOLD, note 4 = the write returned (i.e.
	 * the PMIC did not power down from this write).  With note 1 (panic)
	 * and note 2 (machine_restart) these name the writer of the reset. */
	ALIOTH_RESET_NOTE(3);
	writel(0, msm_ps_hold);
	ALIOTH_RESET_NOTE(4);
	mdelay(10000);		/* 10 seconds, not 10 ms */

	return NOTIFY_DONE;
}

static struct notifier_block restart_nb = {
	.notifier_call = deassert_pshold,
	.priority = 128,
};

static void do_msm_poweroff(void)
{
	deassert_pshold(&restart_nb, 0, NULL);
}

static int msm_restart_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct resource *mem;

	mem = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	msm_ps_hold = devm_ioremap_resource(dev, mem);
	if (IS_ERR(msm_ps_hold))
		return PTR_ERR(msm_ps_hold);

	register_restart_handler(&restart_nb);

	pm_power_off = do_msm_poweroff;

	return 0;
}

static const struct of_device_id of_msm_restart_match[] = {
	{ .compatible = "qcom,pshold", },
	{},
};
MODULE_DEVICE_TABLE(of, of_msm_restart_match);

static struct platform_driver msm_restart_driver = {
	.probe = msm_restart_probe,
	.driver = {
		.name = "msm-restart",
		.of_match_table = of_match_ptr(of_msm_restart_match),
	},
};

static int __init msm_restart_init(void)
{
	return platform_driver_register(&msm_restart_driver);
}
device_initcall(msm_restart_init);
