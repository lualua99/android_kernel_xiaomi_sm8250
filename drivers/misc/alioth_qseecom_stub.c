// SPDX-License-Identifier: GPL-2.0
/*
 * Bring-up stub for the Android userspace.
 *
 * MIUI's /vendor/etc/init/qseecomd.rc has an unconditional
 *
 *     on init
 *         wait /dev/qseecom
 *
 * This port has no vendor QSEECom driver (and no SCM node, because probing
 * one resets the board), so /dev/qseecom never appears and init blocks
 * forever before starting the rest of the system.  With
 * "alioth_fake_qseecom" on the command line, publish a node that refuses
 * open() so the wait completes and init moves on to the next service.
 */
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/types.h>

static bool alioth_fake_qseecom;

static int __init alioth_fake_qseecom_setup(char *str)
{
	alioth_fake_qseecom = true;
	return 1;
}
early_param("alioth_fake_qseecom", alioth_fake_qseecom_setup);

static int alioth_qseecom_stub_open(struct inode *inode, struct file *file)
{
	pr_info("alioth: stub /dev/qseecom opened, refusing\n");
	return -ENODEV;
}

static const struct file_operations alioth_qseecom_stub_fops = {
	.owner = THIS_MODULE,
	.open = alioth_qseecom_stub_open,
};

static struct miscdevice alioth_qseecom_stub_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "qseecom",
	.fops = &alioth_qseecom_stub_fops,
	.mode = 0666,
};

static int __init alioth_qseecom_stub_init(void)
{
	int ret;

	if (!alioth_fake_qseecom)
		return 0;

	ret = misc_register(&alioth_qseecom_stub_dev);
	if (ret)
		pr_err("alioth: cannot register /dev/qseecom stub: %d\n", ret);
	return ret;
}
device_initcall(alioth_qseecom_stub_init);
