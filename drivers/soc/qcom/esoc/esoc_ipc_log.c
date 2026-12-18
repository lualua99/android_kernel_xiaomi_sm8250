// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal stand-in for 4.19's kernel/ipc_logging.c, for the esoc port.
 *
 * esoc uses ipc_logging purely as a diagnostic sink: every state transition,
 * GPIO poke and PMIC action is written with esoc_mdm_log() so a field engineer
 * can reconstruct what the modem power sequence did.  That is exactly what the
 * bring-up gates need, so instead of dropping the logging we keep one fixed
 * ring buffer and dump it through debugfs:
 *
 *	cat /sys/kernel/debug/esoc/log
 *
 * Only the three entry points esoc calls are implemented.
 */

#include <linux/debugfs.h>
#include <linux/kfifo.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/timekeeping.h>

#include "esoc_compat.h"

#define ESOC_LOG_BYTES	16384

struct esoc_ipc_log {
	struct kfifo	fifo;
	spinlock_t	lock;
	char		name[32];
};

/* One esoc instance on alioth; the debugfs file reads this. */
static struct esoc_ipc_log *esoc_log;

void *esoc_ipc_log_create(const char *name)
{
	struct esoc_ipc_log *log;
	int err;

	log = kzalloc(sizeof(*log), GFP_KERNEL);
	if (!log)
		return NULL;

	err = kfifo_alloc(&log->fifo, ESOC_LOG_BYTES, GFP_KERNEL);
	if (err) {
		kfree(log);
		return NULL;
	}

	spin_lock_init(&log->lock);
	strscpy(log->name, name, sizeof(log->name));
	esoc_log = log;

	return log;
}
EXPORT_SYMBOL(esoc_ipc_log_create);

/*
 * Reachable from atomic context: the errfatal/status IRQ handlers log through
 * esoc_mdm_log(), so this must stay allocation-free.
 */
__printf(2, 3)
void esoc_ipc_log_write(void *ctx, const char *fmt, ...)
{
	struct esoc_ipc_log *log = ctx;
	struct timespec64 ts;
	va_list args;
	char buf[256];
	int len;

	if (!log)
		return;

	ktime_get_ts64(&ts);
	len = scnprintf(buf, sizeof(buf), "[%5lld.%06ld] ",
			(s64)ts.tv_sec, ts.tv_nsec / NSEC_PER_USEC);

	va_start(args, fmt);
	len += vscnprintf(buf + len, sizeof(buf) - len, fmt, args);
	va_end(args);

	/* kfifo_in_spinlocked() also locks out a concurrent debugfs read. */
	kfifo_in_spinlocked(&log->fifo, buf, len, &log->lock);
}
EXPORT_SYMBOL(esoc_ipc_log_write);

void esoc_ipc_log_destroy(void *ctx)
{
	struct esoc_ipc_log *log = ctx;

	if (!log)
		return;
	if (esoc_log == log)
		esoc_log = NULL;
	kfifo_free(&log->fifo);
	kfree(log);
}
EXPORT_SYMBOL(esoc_ipc_log_destroy);

static int esoc_log_show(struct seq_file *s, void *unused)
{
	struct esoc_ipc_log *log = esoc_log;
	unsigned int len;
	char *buf;

	if (!log)
		return 0;

	buf = kmalloc(ESOC_LOG_BYTES, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	/* kfifo_out_spinlocked() drains, which is what a log reader wants. */
	len = kfifo_out_spinlocked(&log->fifo, buf, ESOC_LOG_BYTES, &log->lock);
	if (len)
		seq_write(s, buf, len);

	kfree(buf);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(esoc_log);

static int __init esoc_log_init(void)
{
	struct dentry *dir;

	dir = debugfs_create_dir("esoc", NULL);
	debugfs_create_file("log", 0444, dir, NULL, &esoc_log_fops);
	return 0;
}
late_initcall(esoc_log_init);
