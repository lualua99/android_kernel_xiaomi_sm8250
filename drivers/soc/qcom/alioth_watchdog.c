// SPDX-License-Identifier: GPL-2.0-only
/*
 * Vendor MSM watchdog, ported from the 4.19 tree's
 * drivers/soc/qcom/watchdog_v2.c for the alioth 6.1 port.
 *
 * WHY: on the stock 4.19 kernel this driver is bound to qcom,wdt@17c10000,
 * enables the APSS watchdog (WDT0_EN) and pets it every pet_time (9360 ms
 * on alioth) from a dedicated thread.  Our 6.1 tree has no equivalent:
 * alioth_bootlog.c prints "wdt qcom,wdt inserted=1 bound=none" and the
 * register read (opt=0080) shows en=0 sts=0.  The machine dies ~40 s in
 * with poff1=0x2 (PS_HOLD).  This driver restores the missing behaviour.
 *
 * SAFETY: the vendor driver enables the dog unconditionally (enable=1),
 * which on 6.1 could bite in ~11 s if the pet path does not run.  Here the
 * dog is only enabled when alioth.opt bit18 (ALIOTH_OPT_WDT_ENABLE) is set;
 * by default the driver is inert and the old behaviour is unchanged.  The
 * boot log prints exactly what it would do so a no-bit run still tells us
 * the dog state without risking a bite.
 *
 * Ported subset: probe / DT parse / enable / pet_timer + kthread /
 * IPI ping of online CPUs / bark handler / SCM secure-wdog disable.
 * Dropped (debug-only, depends on headers absent in 6.1): IRQ stats,
 * minidump region registration, initial-logbuf copy.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/delay.h>
#include <linux/panic_notifier.h>
#include <linux/io.h>
#include <linux/slab.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/percpu.h>
#include <linux/of.h>
#include <linux/cpu.h>
#include <linux/cpu_pm.h>
#include <linux/platform_device.h>
#include <linux/wait.h>
#include <linux/sched/clock.h>
#include <linux/cpumask.h>
#include <uapi/linux/sched/types.h>
#include <soc/qcom/scm.h>
#include <linux/alioth_probe.h>

#define MODULE_NAME "alioth_watchdog"

/* Register offsets (same as vendor watchdog_v2.c). */
#define WDT0_RST	0x04
#define WDT0_EN		0x08
#define WDT0_STS	0x0C
#define WDT0_BARK_TIME	0x10
#define WDT0_BITE_TIME	0x14
#define EN		0
#define UNMASKED_INT_EN 1

#define SCM_SVC_SEC_WDOG_DIS	0x7

/* WDT_HZ from the vendor driver; only used to convert bark ms -> ticks. */
#define ALIOTH_WDT_HZ	32765UL

struct alioth_wdog_data {
	void __iomem *base;
	struct device *dev;
	unsigned int pet_time;		/* ms */
	unsigned int bark_time;		/* ms */
	unsigned int bark_irq;
	unsigned int bite_irq;
	bool do_ipi_ping;
	bool wakeup_irq_enable;
	unsigned long long last_pet;
	struct task_struct *watchdog_task;
	struct timer_list pet_timer;
	wait_queue_head_t pet_complete;
	bool timer_expired;
	bool enabled;
	/* IPI ping state */
	struct mutex disable_lock;
	cpumask_t alive_mask;
	struct notifier_block panic_blk;
};

static struct alioth_wdog_data *alioth_wdog_data;

/* Set by opt bit; the driver stays inert otherwise. */
static bool alioth_wdog_enabled(void)
{
	return alioth_opt(ALIOTH_OPT_WDT_ENABLE);
}

static void alioth_wdog_pet(struct alioth_wdog_data *w)
{
	/* Same as vendor pet_watchdog(): reset the counter and remember when. */
	__raw_writel(1, w->base + WDT0_RST);
	w->last_pet = sched_clock();
}

static void alioth_wdog_keep_alive(void *info)
{
	int cpu = smp_processor_id();
	struct alioth_wdog_data *w = info;

	cpumask_set_cpu(cpu, &w->alive_mask);
	smp_mb();
}

static void alioth_wdog_ping_cpus(struct alioth_wdog_data *w)
{
	int cpu;

	if (!w->do_ipi_ping)
		return;
	cpumask_clear(&w->alive_mask);
	smp_mb();
	for_each_online_cpu(cpu)
		smp_call_function_single(cpu, alioth_wdog_keep_alive, w, 1);
}

static void alioth_wdog_pet_wakeup(struct timer_list *t)
{
	struct alioth_wdog_data *w = from_timer(w, t, pet_timer);

	w->timer_expired = true;
	wake_up(&w->pet_complete);
}

static int alioth_wdog_kthread(void *arg)
{
	struct alioth_wdog_data *w = arg;
	unsigned long delay_time;
	struct sched_param param = { .sched_priority = MAX_RT_PRIO - 1 };

	sched_setscheduler(current, SCHED_FIFO, &param);

	for (;;) {
		wait_event_interruptible(w->pet_complete, w->timer_expired);
		if (kthread_should_stop())
			break;
		w->timer_expired = false;
		alioth_wdog_ping_cpus(w);
		alioth_wdog_pet(w);
		delay_time = msecs_to_jiffies(w->pet_time);
		mod_timer(&w->pet_timer, jiffies + delay_time);
	}
	return 0;
}

static int alioth_wdog_panic(struct notifier_block *this,
			     unsigned long event, void *ptr)
{
	struct alioth_wdog_data *w =
		container_of(this, struct alioth_wdog_data, panic_blk);

	/* Vendor: on panic (panic_timeout==0) disarm the dog. */
	__raw_writel(0, w->base + WDT0_EN);
	mb();
	return NOTIFY_DONE;
}

static int alioth_wdog_disable_secure(void)
{
	struct scm_desc desc = { 0 };

	/* Vendor watchdog_v2.c:294-297: SCM_SVC_BOOT/0x7 disables the
	 * secure watchdog.  Best effort: failure only logged. */
	desc.args[0] = 1;
	desc.arginfo = SCM_ARGS(1);
	return scm_call2(SCM_SIP_FNID(SCM_SVC_BOOT, SCM_SVC_SEC_WDOG_DIS),
			 &desc);
}

static irqreturn_t alioth_wdog_bark(int irq, void *dev_id)
{
	struct alioth_wdog_data *w = dev_id;

	pr_emerg("alioth_wdog: BARK! last_pet=%llu ns, en=%08x sts=%08x\n",
		 w->last_pet, __raw_readl(w->base + WDT0_EN),
		 __raw_readl(w->base + WDT0_STS));
	/* Force a bite so the machine resets, matching vendor behaviour. */
	__raw_writel(1, w->base + WDT0_BITE_TIME);
	mb();
	__raw_writel(1, w->base + WDT0_RST);
	mb();
	mdelay(10000);
	return IRQ_HANDLED;
}

static int alioth_wdog_probe(struct platform_device *pdev)
{
	struct device_node *node = pdev->dev.of_node;
	struct resource *res;
	struct alioth_wdog_data *w;
	u64 timeout;
	u32 val;
	int ret;

	if (!node)
		return -ENODEV;

	w = kzalloc(sizeof(*w), GFP_KERNEL);
	if (!w)
		return -ENOMEM;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "wdt-base");
	if (!res) {
		ret = -ENODEV;
		goto err_free;
	}
	w->base = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(w->base)) {
		ret = PTR_ERR(w->base);
		goto err_free;
	}

	w->bark_irq = platform_get_irq(pdev, 0);
	w->bite_irq = platform_get_irq(pdev, 1);
	ret = of_property_read_u32(node, "qcom,bark-time", &w->bark_time);
	if (ret)
		goto err_free;
	ret = of_property_read_u32(node, "qcom,pet-time", &w->pet_time);
	if (ret)
		goto err_free;
	w->do_ipi_ping = of_property_read_bool(node, "qcom,ipi-ping");
	w->wakeup_irq_enable = of_property_read_bool(node, "qcom,wakeup-enable");
	if (!w->bark_time || !w->pet_time) {
		ret = -EINVAL;
		goto err_free;
	}

	w->dev = &pdev->dev;
	platform_set_drvdata(pdev, w);
	mutex_init(&w->disable_lock);
	init_waitqueue_head(&w->pet_complete);
	cpumask_clear(&w->alive_mask);
	alioth_wdog_data = w;

	/* Always report the register state and our intent, even when inert. */
	pr_info("alioth_wdog: %s base=%pa bark=%ums pet=%ums en=%08x sts=%08x\n",
		alioth_wdog_enabled() ? "ENABLE" : "inert (opt bit18 unset)",
		&res->start, w->bark_time, w->pet_time,
		__raw_readl(w->base + WDT0_EN),
		__raw_readl(w->base + WDT0_STS));

	if (!alioth_wdog_enabled())
		return 0;

	/* SCM: disable the secure watchdog (vendor does this only from the
	 * sysfs disable path; we do it up front because that is the one
	 * cross-world action the vendor tree can perform on this path). */
	ret = alioth_wdog_disable_secure();
	pr_info("alioth_wdog: SCM SEC_WDOG_DIS ret=%d\n", ret);

	/* Set bark/bite and arm the dog. */
	timeout = div_u64((u64)w->bark_time * ALIOTH_WDT_HZ, 1000);
	__raw_writel((u32)timeout, w->base + WDT0_BARK_TIME);
	__raw_writel((u32)(timeout + 10 * ALIOTH_WDT_HZ), w->base + WDT0_BITE_TIME);
	val = BIT(EN);
	if (w->wakeup_irq_enable)
		val |= BIT(UNMASKED_INT_EN);

	w->watchdog_task = kthread_create(alioth_wdog_kthread, w, "alioth_wdogd");
	if (IS_ERR(w->watchdog_task)) {
		ret = PTR_ERR(w->watchdog_task);
		goto err_free;
	}

	w->panic_blk.notifier_call = alioth_wdog_panic;
	atomic_notifier_chain_register(&panic_notifier_list, &w->panic_blk);

	if (w->bark_irq > 0) {
		ret = request_irq(w->bark_irq, alioth_wdog_bark,
				  IRQF_TRIGGER_RISING | IRQF_NO_THREAD,
				  "alioth_wdog_bark", w);
		if (ret)
			pr_warn("alioth_wdog: request bark irq %d failed: %d\n",
				w->bark_irq, ret);
	}

	timer_setup(&w->pet_timer, alioth_wdog_pet_wakeup, 0);
	w->timer_expired = false;
	w->pet_timer.expires = jiffies + msecs_to_jiffies(w->pet_time);
	add_timer(&w->pet_timer);
	wake_up_process(w->watchdog_task);

	/* Arm last, so the pet path is already running. */
	__raw_writel(val, w->base + WDT0_EN);
	__raw_writel(1, w->base + WDT0_RST);
	w->last_pet = sched_clock();
	w->enabled = true;

	pr_info("alioth_wdog: ARMED bark=%ums bite=%u ticks pet=%ums en=%08x\n",
		w->bark_time, (u32)(timeout + 10 * ALIOTH_WDT_HZ), w->pet_time,
		__raw_readl(w->base + WDT0_EN));
	return 0;

err_free:
	kfree(w);
	return ret;
}

static int alioth_wdog_remove(struct platform_device *pdev)
{
	struct alioth_wdog_data *w = platform_get_drvdata(pdev);

	if (!w)
		return 0;
	if (w->enabled) {
		__raw_writel(0, w->base + WDT0_EN);
		atomic_notifier_chain_unregister(&panic_notifier_list,
						 &w->panic_blk);
		del_timer_sync(&w->pet_timer);
		if (w->bark_irq > 0)
			free_irq(w->bark_irq, w);
		if (w->watchdog_task && !IS_ERR(w->watchdog_task))
			kthread_stop(w->watchdog_task);
	}
	if (alioth_wdog_data == w)
		alioth_wdog_data = NULL;
	kfree(w);
	return 0;
}

static const struct of_device_id alioth_wdog_match[] = {
	{ .compatible = "qcom,msm-watchdog" },
	{ },
};
MODULE_DEVICE_TABLE(of, alioth_wdog_match);

static struct platform_driver alioth_wdog_driver = {
	.probe = alioth_wdog_probe,
	.remove = alioth_wdog_remove,
	.driver = {
		.name = MODULE_NAME,
		.of_match_table = alioth_wdog_match,
	},
};

static int __init alioth_wdog_init(void)
{
	return platform_driver_register(&alioth_wdog_driver);
}
pure_initcall(alioth_wdog_init);

MODULE_DESCRIPTION("Alioth MSM watchdog (vendor watchdog_v2.c port)");
MODULE_LICENSE("GPL v2");
