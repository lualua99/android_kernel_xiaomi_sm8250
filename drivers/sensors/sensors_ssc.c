// SPDX-License-Identifier: GPL-2.0-only
/*
 * Sensors SSC control device, ported from vendor 4.19
 * drivers/sensors/sensors_ssc.c.
 *
 * Two things live here and the Android sensor HAL needs both:
 *
 *   /dev/sensors   - 32 kHz SLPI "slow timer" reads.  sensors.ssc.so converts
 *                    its sensor timestamps between the AP QTimer and the SLPI
 *                    clock domain with DSPS_IOCTL_READ_SLOW_TIMER; without the
 *                    node the HAL aborts the sensor service on open().
 *   /sys/kernel/boot_slpi/{boot,ssr}
 *                  - "1" in boot makes the kernel bring SLPI up, "1" in ssr
 *                    restarts it.  The HAL polls/uses these ends of the
 *                    interface before it opens the QMI client for SNS.
 *
 * The 4.19 driver used the vendor PIL stack (subsystem_get_with_fwname() /
 * subsystem_restart_dev()).  This tree boots SLPI through remoteproc instead
 * (qcom,sm8250-slpi-pas + glink-edge), so the attributes drive the remoteproc
 * named by "qcom,rproc" in the device tree.  Writes always succeed even when
 * the remoteproc is already up (or missing): the HAL only checks that the
 * write() did not fail.
 */

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/remoteproc.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include <clocksource/arm_arch_timer.h>
#include <linux/clocksource.h>

#include <uapi/linux/msm_dsps.h>

#define IMAGE_LOAD_CMD		1
#define IMAGE_UNLOAD_CMD	0
#define SSR_RESET_CMD		1

#define CLASS_NAME		"ssc"
#define DRV_NAME		"sensors"
#define DRV_VERSION		"2.00"

/* 19.2 MHz QTimer ticks -> 32768 Hz SLPI clock */
#define QTICK_DIV_FACTOR	0x249F

struct sns_ssc_control_s {
	struct class *dev_class;
	dev_t dev_num;
	struct device *dev;
	struct cdev *cdev;
	struct kobject *boot_obj;
	struct platform_device *pdev;
	struct work_struct ldr_work;
	struct work_struct ssr_work;
	struct rproc *rproc;
};

static struct sns_ssc_control_s sns_ctl;

/*
 * Read virtual QTimer clock ticks and scale down to the 32 kHz clock used in
 * DSPS/SLPI.  x = (cntvct * 32768) / 19200000 == (cntvct << 4) / 0x249F; the
 * shift-first form never overflows for the 56-bit counter.
 */
static u32 sns_read_qtimer(void)
{
	u64 val;

	val = arch_timer_read_counter();
	val <<= 4;
	do_div(val, QTICK_DIV_FACTOR);

	return (u32)val;
}

static int sensors_ssc_open(struct inode *ip, struct file *fp)
{
	return 0;
}

static int sensors_ssc_release(struct inode *inode, struct file *file)
{
	return 0;
}

static long sensors_ssc_ioctl(struct file *file, unsigned int cmd,
			      unsigned long arg)
{
	u32 val;

	switch (cmd) {
	case DSPS_IOCTL_READ_SLOW_TIMER:
		val = sns_read_qtimer();
		return put_user(val, (u32 __user *)arg);
	default:
		return -EINVAL;
	}
}

static const struct file_operations sensors_ssc_fops = {
	.owner = THIS_MODULE,
	.open = sensors_ssc_open,
	.release = sensors_ssc_release,
	.unlocked_ioctl = sensors_ssc_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = sensors_ssc_ioctl,
#endif
};

static void sns_get_rproc(struct work_struct *work)
{
	struct sns_ssc_control_s *ctl = &sns_ctl;
	struct device_node *np;
	struct rproc *rproc;
	int ret;
	int tries;

	if (!ctl->pdev)
		return;

	np = of_parse_phandle(ctl->pdev->dev.of_node, "qcom,rproc", 0);
	if (!np) {
		dev_err(&ctl->pdev->dev, "no qcom,rproc phandle\n");
		return;
	}

	/*
	 * The HAL writes "1" to boot as soon as it starts, which can happen
	 * before qcom_q6v5_pas finished probing (it may defer on its own
	 * dependencies).  Retry for a few seconds instead of giving up: the
	 * write() already returned success and the HAL does not retry.
	 */
	for (tries = 0; tries < 20; tries++) {
		rproc = rproc_get_by_phandle(np->phandle);
		if (rproc)
			break;
		msleep(500);
	}
	if (!rproc) {
		of_node_put(np);
		dev_err(&ctl->pdev->dev, "remoteproc still not registered\n");
		return;
	}
	of_node_put(np);
	ctl->rproc = rproc;

	ret = rproc_boot(rproc);
	if (ret && ret != -EINVAL)
		dev_err(&ctl->pdev->dev, "SLPI boot failed: %d\n", ret);
	else
		dev_info(&ctl->pdev->dev, "SLPI image is loaded\n");
}

static void sns_restart_rproc(struct work_struct *work)
{
	struct sns_ssc_control_s *ctl = &sns_ctl;
	int ret;

	if (!ctl->rproc)
		return;

	dev_info(&ctl->pdev->dev, "restarting SLPI\n");

	ret = rproc_shutdown(ctl->rproc);
	if (ret)
		dev_err(&ctl->pdev->dev, "SLPI shutdown failed: %d\n", ret);

	ret = rproc_boot(ctl->rproc);
	if (ret)
		dev_err(&ctl->pdev->dev, "SLPI restart failed: %d\n", ret);
}

static ssize_t slpi_boot_store(struct kobject *kobj,
			       struct kobj_attribute *attr,
			       const char *buf, size_t count)
{
	int boot;

	if (kstrtoint(buf, 10, &boot) < 0)
		return -EINVAL;

	if (boot == IMAGE_LOAD_CMD)
		schedule_work(&sns_ctl.ldr_work);
	else if (boot == IMAGE_UNLOAD_CMD && sns_ctl.rproc)
		rproc_shutdown(sns_ctl.rproc);

	return count;
}

static ssize_t slpi_ssr_store(struct kobject *kobj,
			      struct kobj_attribute *attr,
			      const char *buf, size_t count)
{
	int cmd;

	if (kstrtoint(buf, 10, &cmd) < 0)
		return -EINVAL;

	if (cmd != SSR_RESET_CMD)
		return -EINVAL;

	schedule_work(&sns_ctl.ssr_work);

	return count;
}

static struct kobj_attribute slpi_boot_attribute =
	__ATTR(boot, 0220, NULL, slpi_boot_store);
static struct kobj_attribute slpi_ssr_attribute =
	__ATTR(ssr, 0220, NULL, slpi_ssr_store);

static struct attribute *slpi_attrs[] = {
	&slpi_boot_attribute.attr,
	&slpi_ssr_attribute.attr,
	NULL,
};

static const struct attribute_group slpi_attr_group = {
	.attrs = slpi_attrs,
};

static int sensors_ssc_probe(struct platform_device *pdev)
{
	int ret;

	sns_ctl.pdev = pdev;
	INIT_WORK(&sns_ctl.ldr_work, sns_get_rproc);
	INIT_WORK(&sns_ctl.ssr_work, sns_restart_rproc);

	sns_ctl.boot_obj = kobject_create_and_add("boot_slpi", kernel_kobj);
	if (!sns_ctl.boot_obj) {
		dev_err(&pdev->dev, "boot_slpi kobject failed\n");
		return -ENOMEM;
	}

	ret = sysfs_create_group(sns_ctl.boot_obj, &slpi_attr_group);
	if (ret) {
		dev_err(&pdev->dev, "boot_slpi sysfs group failed: %d\n", ret);
		goto err_kobject;
	}

	sns_ctl.dev_class = class_create(THIS_MODULE, CLASS_NAME);
	if (IS_ERR(sns_ctl.dev_class)) {
		ret = PTR_ERR(sns_ctl.dev_class);
		dev_err(&pdev->dev, "class_create failed: %d\n", ret);
		goto err_sysfs;
	}

	ret = alloc_chrdev_region(&sns_ctl.dev_num, 0, 1, DRV_NAME);
	if (ret) {
		dev_err(&pdev->dev, "alloc_chrdev_region failed: %d\n", ret);
		goto err_class;
	}

	sns_ctl.dev = device_create(sns_ctl.dev_class, NULL, sns_ctl.dev_num,
				    &sns_ctl, DRV_NAME);
	if (IS_ERR(sns_ctl.dev)) {
		ret = PTR_ERR(sns_ctl.dev);
		dev_err(&pdev->dev, "device_create failed: %d\n", ret);
		goto err_chrdev;
	}

	sns_ctl.cdev = cdev_alloc();
	if (!sns_ctl.cdev) {
		ret = -ENOMEM;
		goto err_device;
	}

	cdev_init(sns_ctl.cdev, &sensors_ssc_fops);
	sns_ctl.cdev->owner = THIS_MODULE;

	ret = cdev_add(sns_ctl.cdev, sns_ctl.dev_num, 1);
	if (ret) {
		dev_err(&pdev->dev, "cdev_add failed: %d\n", ret);
		goto err_cdev;
	}

	dev_info(&pdev->dev, "sensors ssc driver %s\n", DRV_VERSION);

	return 0;

err_cdev:
	kfree(sns_ctl.cdev);
	sns_ctl.cdev = NULL;
err_device:
	device_destroy(sns_ctl.dev_class, sns_ctl.dev_num);
err_chrdev:
	unregister_chrdev_region(sns_ctl.dev_num, 1);
err_class:
	class_destroy(sns_ctl.dev_class);
	sns_ctl.dev_class = NULL;
err_sysfs:
	sysfs_remove_group(sns_ctl.boot_obj, &slpi_attr_group);
err_kobject:
	kobject_del(sns_ctl.boot_obj);
	sns_ctl.boot_obj = NULL;

	return ret;
}

static int sensors_ssc_remove(struct platform_device *pdev)
{
	cancel_work_sync(&sns_ctl.ssr_work);
	cancel_work_sync(&sns_ctl.ldr_work);

	if (sns_ctl.rproc) {
		rproc_shutdown(sns_ctl.rproc);
		rproc_put(sns_ctl.rproc);
		sns_ctl.rproc = NULL;
	}

	if (sns_ctl.cdev) {
		cdev_del(sns_ctl.cdev);
		kfree(sns_ctl.cdev);
		sns_ctl.cdev = NULL;
	}

	if (sns_ctl.dev_class) {
		device_destroy(sns_ctl.dev_class, sns_ctl.dev_num);
		unregister_chrdev_region(sns_ctl.dev_num, 1);
		class_destroy(sns_ctl.dev_class);
		sns_ctl.dev_class = NULL;
	}

	if (sns_ctl.boot_obj) {
		sysfs_remove_group(sns_ctl.boot_obj, &slpi_attr_group);
		kobject_del(sns_ctl.boot_obj);
		sns_ctl.boot_obj = NULL;
	}

	return 0;
}

static const struct of_device_id msm_ssc_sensors_dt_match[] = {
	{ .compatible = "qcom,msm-ssc-sensors" },
	{ }
};
MODULE_DEVICE_TABLE(of, msm_ssc_sensors_dt_match);

static struct platform_driver sensors_ssc_driver = {
	.driver = {
		.name = "sensors-ssc",
		.of_match_table = msm_ssc_sensors_dt_match,
	},
	.probe = sensors_ssc_probe,
	.remove = sensors_ssc_remove,
};

static int __init sensors_ssc_init(void)
{
	int ret;

	ret = platform_driver_register(&sensors_ssc_driver);
	if (ret)
		pr_err("%s: failed to register sensors ssc driver: %d\n",
		       DRV_NAME, ret);

	return ret;
}

static void __exit sensors_ssc_exit(void)
{
	platform_driver_unregister(&sensors_ssc_driver);
}

module_init(sensors_ssc_init);
module_exit(sensors_ssc_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Sensors SSC driver");
