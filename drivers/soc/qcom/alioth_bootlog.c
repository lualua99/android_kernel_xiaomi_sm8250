// SPDX-License-Identifier: GPL-2.0
/*
 * alioth: persist the kernel log to the "oops" partition when boot stalls.
 *
 * Retail alioth units have no accessible UART, and the ramoops region at
 * 0xB0000000 does not survive the reset path (measured: nothing readable
 * after a power cycle), so a hung or panicking boot leaves no evidence.
 * The vendor 4.19 kernel wrote its crash logs to the dedicated 16 MiB
 * "oops" partition (sda15) instead, which is what makes those logs survive.
 *
 * Do the same here through two paths:
 *
 *   - a panic dumper, so a panic that parks the kernel (panic_timeout=0)
 *     still gets its log saved;
 *   - a thread armed at core_initcall, which saves the log once userspace
 *     has had 40s to come up and then leaves the device alone, so the
 *     partition can be read back from recovery.
 *
 * The partition can then be read back from recovery with dd.
 */

#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/kmsg_dump.h>
#include <linux/kthread.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#include <asm/page.h>

#define ALIOTH_BOOTLOG_TIMEOUT	40
#define ALIOTH_WRITE_BUDGET	20
#define ALIOTH_LOG_MAX		(2 * 1024 * 1024)
#define ALIOTH_BLOCK_SIZE	4096
#define ALIOTH_OOPS_BYTES	(16 * 1024 * 1024)
/* sda15 == /dev/block/by-name/oops */
#define ALIOTH_OOPS_DEV		MKDEV(8, 15)

/*
 * The panel keeps showing the bootloader's logo until a display driver takes
 * over, so repainting the bootloader's splash buffer is the only way to show
 * anything without one.  Painting it flat white right before the reset tells
 * "the 40s thread did run" apart from "the kernel never got that far".
 */
#define ALIOTH_SPLASH_PHYS	0x9c000000UL
#define ALIOTH_SPLASH_BYTES	(2 * 1024 * 1024)
#define ALIOTH_SIGNAL_COLOR	0xffffffffU	/* white */

/*
 * Boot ladder.  The head.S rungs proved the kernel reaches rest_init, but the
 * 40s thread never runs and the oops partition stays untouched, which means
 * the boot CPU ends up wedged with preemption off.  The window between
 * rest_init and the first initcall level holds smp_init(), i.e. PSCI CPU_ON
 * for the seven secondary cores, so probe that window directly: each rung is
 * recorded in DDR and resets once, so the number of resets counts the rungs
 * reached.
 *
 * The rung page is 0xB0000000, what the vendor 4.19 kernel used for ramoops;
 * DDR keeps it across a warm reset (but a stock slot-a boot overwrites it).
 *
 * Rungs: 1 = rest_init, 2 = kernel_init, 3 = kernel_init_freeable,
 *        4 = before smp_init, 5 = after smp_init, 6 = first initcall level.
 */
#define ALIOTH_TRACE_MAGIC	0x414c4f57U	/* "ALOW", bumped to defeat stale state */
#define ALIOTH_TRACE_PHYS	0xb0000000UL
#define ALIOTH_LAST_STAGE	6

struct alioth_trace {
	u32 magic;
	u32 stage;
};

void alioth_step(int stage);

static const char alioth_hdr[] = "==== alioth bootlog ====\n";
static char *alioth_logbuf;
static struct completion alioth_write_done;
static int alioth_write_ret;

static size_t alioth_collect_log(void)
{
	struct kmsg_dump_iter iter;
	size_t total = 0;
	size_t len = 0;

	kmsg_dump_rewind(&iter);
	while (total < ALIOTH_LOG_MAX) {
		len = 0;
		if (!kmsg_dump_get_buffer(&iter, true, alioth_logbuf + total,
					  ALIOTH_LOG_MAX - total, &len))
			break;
		if (!len)
			break;
		total += len;
	}

	return total;
}

static int alioth_write_oops(const char *buf, size_t len)
{
	struct block_device *bdev;
	sector_t nblocks;
	sector_t i;
	int ret = 0;

	bdev = blkdev_get_by_dev(ALIOTH_OOPS_DEV, FMODE_WRITE | FMODE_READ, NULL);
	if (IS_ERR(bdev))
		return PTR_ERR(bdev);

	/* Refuse to touch anything that is not the expected partition. */
	if (bdev_nr_bytes(bdev) != ALIOTH_OOPS_BYTES) {
		ret = -ENODEV;
		goto out;
	}

	nblocks = DIV_ROUND_UP(len, ALIOTH_BLOCK_SIZE);
	for (i = 0; i < nblocks; i++) {
		struct buffer_head *bh;
		size_t off = i * ALIOTH_BLOCK_SIZE;
		size_t n = min_t(size_t, ALIOTH_BLOCK_SIZE, len - off);
		sector_t sector = i * (ALIOTH_BLOCK_SIZE >> 9);

		bh = __getblk(bdev, sector, ALIOTH_BLOCK_SIZE);
		if (!bh) {
			ret = -ENOMEM;
			break;
		}
		memset(bh->b_data, 0, ALIOTH_BLOCK_SIZE);
		memcpy(bh->b_data, buf + off, n);
		mark_buffer_dirty(bh);
		sync_dirty_buffer(bh);
		if (buffer_write_io_error(bh))
			ret = -EIO;
		brelse(bh);
	}

out:
	blkdev_put(bdev, FMODE_WRITE | FMODE_READ);
	return ret;
}

/* Panic path: panic_timeout is 0, so the kernel parks here for good. */
static void alioth_bootlog_kmsg_dump(struct kmsg_dumper *dumper,
				     enum kmsg_dump_reason reason)
{
	size_t len;

	memcpy(alioth_logbuf, alioth_hdr, sizeof(alioth_hdr) - 1);
	len = sizeof(alioth_hdr) - 1 + alioth_collect_log();
	alioth_write_oops(alioth_logbuf, len);
}

static struct kmsg_dumper alioth_dumper = {
	.dump = alioth_bootlog_kmsg_dump,
	.max_reason = KMSG_DUMP_PANIC,
};

/* Repaint the bootloader's splash buffer; the panel scans it until msm_drm
 * takes over, so this needs no driver.
 */
static void alioth_paint(u32 color)
{
	u32 *fb = (u32 *)__va(ALIOTH_SPLASH_PHYS);
	unsigned int i;

	for (i = 0; i < ALIOTH_SPLASH_BYTES / 4; i++)
		fb[i] = color;
	wmb();
}

/* PSCI SYSTEM_RESET; a raw smc/hvc needs no reboot framework. */
static void alioth_raw_reset(void)
{
	register u64 x0 asm("x0") = 0x84000009UL;

	asm volatile("smc #0" : "+r"(x0) :: "memory");
	asm volatile("hvc #0" : "+r"(x0) :: "memory");
}

/* Returns true when this rung is new, i.e. when a reset is owed. */
static bool alioth_trace_update(struct alioth_trace *t, int stage)
{
	if (t->magic != ALIOTH_TRACE_MAGIC) {
		t->magic = ALIOTH_TRACE_MAGIC;
		t->stage = 0;
	}

	if (t->stage >= (u32)stage)
		return false;

	t->stage = stage;
	wmb();
	return true;
}

/* Called once per initcall level; see the ranking above. */
void alioth_step(int stage)
{
	struct alioth_trace *t = (struct alioth_trace *)__va(ALIOTH_TRACE_PHYS);

	if (alioth_trace_update(t, stage))
		alioth_raw_reset();
}

/*
 * The block layer can block indefinitely if the storage driver is the thing
 * that hung, so the write runs on its own thread and the caller only waits
 * for a bounded time.
 */
static int alioth_writer_thread(void *unused)
{
	size_t len;

	memcpy(alioth_logbuf, alioth_hdr, sizeof(alioth_hdr) - 1);
	len = sizeof(alioth_hdr) - 1 + alioth_collect_log();

	alioth_write_ret = alioth_write_oops(alioth_logbuf, len);
	complete(&alioth_write_done);

	return 0;
}

static int alioth_bootlog_thread(void *unused)
{
	struct task_struct *writer;

	ssleep(ALIOTH_BOOTLOG_TIMEOUT);

	pr_emerg("alioth-bootlog: saving log (system_state=%d)\n", system_state);

	writer = kthread_run(alioth_writer_thread, NULL, "alioth-logw");
	if (!IS_ERR(writer))
		wait_for_completion_timeout(&alioth_write_done,
					    ALIOTH_WRITE_BUDGET * HZ);

	pr_emerg("alioth-bootlog: write ret=%d\n", alioth_write_ret);

	/*
	 * Stay put instead of resetting: the device is then reachable from
	 * recovery to read the partition back, and a white splash is the
	 * visible mark that this thread ran at all.
	 */
	alioth_paint(ALIOTH_SIGNAL_COLOR);

	return 0;
}

static int __init alioth_bootlog_init(void)
{
	struct task_struct *task;

	alioth_logbuf = vmalloc(ALIOTH_LOG_MAX);
	if (!alioth_logbuf)
		return -ENOMEM;

	init_completion(&alioth_write_done);

	kmsg_dump_register(&alioth_dumper);

	task = kthread_run(alioth_bootlog_thread, NULL, "alioth-bootlog");
	if (IS_ERR(task)) {
		kmsg_dump_unregister(&alioth_dumper);
		vfree(alioth_logbuf);
		alioth_logbuf = NULL;
		return PTR_ERR(task);
	}

	pr_emerg("alioth-bootlog: core_initcall reached, reset in %ds\n",
		 ALIOTH_BOOTLOG_TIMEOUT);
	return 0;
}
core_initcall(alioth_bootlog_init);
