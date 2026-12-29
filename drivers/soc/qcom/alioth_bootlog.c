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

#include <linux/alioth_probe.h>	/* option bits, kgsl trace prototypes */
#include <linux/alioth_evt.h>	/* fixed-time event tracer hooks */
#include <linux/timer.h>	/* delayed_work_timer_fn, from_timer */
#include <linux/workqueue.h>
#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/cache.h>
#include <linux/completion.h>
#include <linux/cpumask.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/bitops.h>
#include <linux/irqflags.h>
#include <linux/irq_work.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kmsg_dump.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/memblock.h>
#include <linux/processor.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <linux/smp.h>	/* smp_call_function_single(), IPI ping */
#include <linux/string.h>
#include <linux/sched/signal.h>	/* send_sig, for_each_process */
#include <linux/uaccess.h>
#include <linux/utsname.h>
#include <linux/vmalloc.h>
#include <linux/clk.h>
#include <linux/namei.h>
#include <linux/of.h>
#include <linux/of_address.h>	/* of_address_to_resource(), WDT read */
#include <linux/of_fdt.h>
#include <linux/of_platform.h>
#include <linux/console.h>
#include <linux/crc32.h>
#include <linux/nvmem-consumer.h>
#include <linux/regmap.h>
#include <asm/unaligned.h>
#include <linux/alioth_serror.h>


#include <linux/percpu.h>
#include <linux/preempt.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/sched/debug.h>
#include <linux/sched/signal.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/syscalls.h>
#include <asm/barrier.h>
#include <asm/byteorder.h>
#include <asm/cacheflush.h>
#include <asm/irq_regs.h>
#include <asm/page.h>
#include <asm/sysreg.h>
#if IS_ENABLED(CONFIG_FB)
#include <linux/fb.h>
#endif

#include "../../base/base.h"	/* device_private: deferred_probe_reason */
#include "alioth_font8x8.h"
#include "alioth_splash_logo.h"

#define ALIOTH_BOOTLOG_TIMEOUT	40
#define ALIOTH_WRITE_BUDGET	20
#define ALIOTH_LOG_MAX		(2 * 1024 * 1024)
/*
 * The readable window inside the dump partition: 20 MiB, laid out as one live
 * slot in front and full snapshots behind it (see the late dump thread).  The
 * window is what the extraction reads:
 *
 *	dd if=/dev/block/by-name/minidump bs=4096 count=5120
 *
 * It must stay above ALIOTH_LOG_MAX (the live slot) and below the smallest
 * dump target, which is the 16 MiB fallback partition - alioth_late_slots()
 * clamps the number of snapshots to whatever the opened partition holds.
 */
#define ALIOTH_DUMP_WINDOW	(20 * 1024 * 1024)
#define ALIOTH_BLOCK_SIZE	4096
/*
 * Complete forensic layout: the 20 MiB snapshot window plus 64 ladder, 8 text
 * tail and 8 hang blocks.  A target shorter than this still gets the live
 * snapshot (and as many late slots as fit), but the record areas at the end
 * are not advertised as available.
 */
#define ALIOTH_DUMP_LAYOUT_BYTES \
	(ALIOTH_DUMP_WINDOW + 80 * ALIOTH_BLOCK_SIZE)
#define ALIOTH_SNAP_SEAL_BYTES	64
#define ALIOTH_OOPS_BYTES	(16 * 1024 * 1024)
/* by-name "minidump": mtdoops/block2mtd own sda15 and clobber our dump, but
 * nothing writes minidump, so a panic log survives there for offline read.
 */
#define ALIOTH_DUMP_BYTES	(96 * 1024 * 1024)
/* Zero at least this much of the partition before writing a fresh dump, so no
 * stale vendor (4.19 Android) content survives inside the readable window.
 */
#define ALIOTH_OOPS_CLEAR	(1024 * 1024)
/* The bootloader's cmdline hands the kernel block2mtd/mtdoops on sda15, and
 * mtdoops fills all eight of its 2 MiB records, i.e. the whole 16 MiB
 * partition.  There is no free corner there, so this offset only keeps the
 * last-resort dump from landing on top of the record mtdoops is writing; the
 * real target is the minidump partition.
 */
#define ALIOTH_OOPS_OFFSET	(2 * 1024 * 1024)
/* sda15 == /dev/block/by-name/oops on the vendor kernel; the 6.1 port looks
 * the partition up by PARTNAME instead, because the disk letter is not stable.
 */

/*
 * The panel keeps showing the bootloader's logo until a display driver takes
 * over, so repainting the bootloader's splash buffer is the only way to show
 * anything without one.  Two probes use it: a band painted early in
 * setup_arch() (through early_ioremap, before the linear map exists) and a
 * full-screen repaint right before the reset at its end.
 */
#define ALIOTH_SPLASH_PHYS	0x9c000000UL
#define ALIOTH_SPLASH_BYTES	0x02300000UL	/* cont_splash_region */
#define ALIOTH_SIGNAL_COLOR	0xffff8000U	/* orange, must not read as white */

/*
 * Reachability probes.  DDR does not survive the reset path on this device
 * (the vendor 4.19 kernel's ramoops had record_size = 0 and never proved
 * otherwise), so a ladder that stores state in memory cannot work: the probe
 * in head.S fired on every single boot while every probe that ran later
 * never fired at all.
 *
 * Hence two signals, both readable from outside the kernel:
 *
 *   - the reset itself, which says "this point was reached";
 *   - the splash buffer, whose first megabyte can be repainted into a visible
 *     band even before the linear map exists, so a point can be marked
 *     without resetting and several can be tested in one build.
 */
void alioth_probe_reset(void);
void alioth_probe_paint_reset(void);
void __init alioth_probe_paint_band(u32 color, unsigned int bytes);
/* Defined beside the SDAM code: the hang thread mirrors its own progress
 * there, so the post-heartbeat window survives PS_HOLD too. */
static void alioth_sdam_put_merged(u32 hang_seq, u32 miss_mask, u32 ncpu);
static void alioth_sdam_put_shutdown(u8 reason, u8 state);
static void alioth_sdam_put_hits(void);
static void alioth_sdam_put_ctx(void);
static void alioth_sdam_put_panic(u8 reason, u8 state, u32 caller, u8 kind,
				  u32 esr, u32 far, bool serror,
				  u32 pc, u8 cpu);
static void alioth_imem_put_panic(u8 kind, const char *log, size_t len);
static int alioth_buf_rfind(const char *buf, size_t len, const char *needle);

/* The PMIC's live reset-path status, sampled by the storage-free liveness
 * thread and carried into the SDAM.  Implemented in alioth_pon_reason.c. */
extern int alioth_pon_rt_sts(void);

/* Per-CPU tick mask and the PMIC's RT_STS, both published by the liveness
 * thread and carried into the SDAM.  The hang thread is the one that writes
 * the merged record, and it must not do SPMI reads of its own (a stuck read
 * would kill the most reliable thread we have). */
static u32 alioth_live_tick_mask;
static u32 alioth_live_rt_sts;
/* Set once the PMIC's RT_STS has been read successfully at least once. */
static bool alioth_live_rt_sts_ok;

/* The published RT_STS: the OR of every successful sample, or the 0xff
 * read-failure sentinel while the sampler has not managed a single read
 * (so "the sampler was blind" stays distinguishable from "nothing
 * happened"). */
static u32 alioth_live_rt_sts_value(void)
{
	if (!READ_ONCE(alioth_live_rt_sts_ok))
		return 0xff;
	return READ_ONCE(alioth_live_rt_sts);
}

static const char alioth_hdr[] = "==== alioth bootlog ====\n";
static char *alioth_logbuf;
/* Private panic snapshot: the panic callback must not share alioth_logbuf with
 * a stopped normal writer, so it collects into this buffer and never takes
 * alioth_log_lock. */
static char *alioth_panicbuf;
static struct completion alioth_write_done;
static int alioth_write_ret;
/* Unique per boot: a partition may still hold valid-looking records from the
 * previous boot, so every record carries this generation and the parser can
 * discard anything that is not from the current session.  It is a 32-bit
 * hash, NOT a persistent monotonic counter: a collision across two boots is
 * theoretically possible (~1/2^32) and cannot be excluded without a
 * persistent boot counter, which this device does not provide. */
static u32 alioth_boot_gen;
/* 0 = written, negative = errno, this = deliberately skipped by
 * ALIOTH_OPT_NO_PARTITION_IO.  It must never be reported as success. */
#define ALIOTH_WRITE_SKIPPED 1

static const char *alioth_wret_text(int ret)
{
	if (ret == ALIOTH_WRITE_SKIPPED)
		return "SKIP";
	if (!ret)
		return "OK";
	return "ERR";
}

static u32 alioth_crc32(const void *data, size_t len)
{
	return crc32_le(~0U, data, len) ^ ~0U;
}

/*
 * kmsg_dump_get_buffer() returns the newest records that fit, and a following
 * call walks further back in time.  Appending those calls put the newer text
 * first and the older text after it, i.e. out of order.  One call is both the
 * newest window that fits and a single consistent snapshot of the ring.
 */
static size_t alioth_collect_log_buf(char *buf, size_t cap, size_t off)
{
	struct kmsg_dump_iter iter;
	size_t len = 0;

	if (off >= cap)
		return 0;
	kmsg_dump_rewind(&iter);
	if (!kmsg_dump_get_buffer(&iter, true, buf + off, cap - off, &len))
		return 0;
	return len;
}

static size_t alioth_collect_log_at(size_t off)
{
	return alioth_collect_log_buf(alioth_logbuf,
				      ALIOTH_LOG_MAX - ALIOTH_SNAP_SEAL_BYTES, off);
}

static size_t alioth_collect_log(void)
{
	return alioth_collect_log_buf(alioth_logbuf,
				      ALIOTH_LOG_MAX - ALIOTH_SNAP_SEAL_BYTES, 0);
}

/*
 * Optional integrity trailer for on-disk snapshots.  It covers every byte
 * before it and carries its own offset as the length, so a torn or mixed
 * snapshot fails validation instead of being read as a newer log.  The fixed
 * width keeps the trailer size constant.
 */
static size_t alioth_snapshot_seal(char *buf, size_t len, size_t cap)
{
	int n;
	u32 crc, gen = READ_ONCE(alioth_boot_gen);

	if (len + ALIOTH_SNAP_SEAL_BYTES > cap)
		len = cap - ALIOTH_SNAP_SEAL_BYTES;
	/* The generation is part of the seal: flipping gen alone must make
	 * the trailer invalid instead of relabelling an older snapshot. */
	crc = crc32_le(~0U, buf, len);
	crc = crc32_le(crc, (const u8 *)&gen, sizeof(gen)) ^ ~0U;
	n = scnprintf(buf + len, cap - len,
		      "==== snap len=%010zu crc=%08x gen=%08x ====\n",
		      len, crc, gen);
	return len + n;
}

/* Where the log ended up, for the screen. */
static char alioth_oops_name[32];
static unsigned int alioth_parts_seen;
/* Open handle of the dump partition, kept after the first successful find. */
static struct block_device *alioth_dump_bdev;

/* Size of the partition the dump went to, 0 while unknown.  Set on the first
 * successful open, so the late dump thread can clamp its snapshot slots to a
 * smaller fallback target (the 16 MiB "oops" partition) instead of writing
 * past its end.  Declared here because alioth_write_oops() is what learns the
 * size and it comes long before the late dump thread. */
static u64 alioth_dump_bytes;
/* Where live snapshots start: 0 for minidump / 96 MiB fallback, 2 MiB for the
 * degraded 16 MiB oops fallback.  Published before alioth_dump_bdev. */
static loff_t alioth_dump_live_off;
/* True only when the target holds the complete ladder/tail/hang layout. */
static bool alioth_dump_layout_ok;
static DEFINE_MUTEX(alioth_target_lock);
/* A probe scans thousands of minor numbers and the fallback reads 256 KiB;
 * neither is covered by the payload write timeout.  Give the whole discovery
 * phase one bounded budget and stop retrying once it is spent.  The deadline
 * is only checked BETWEEN calls: it cannot interrupt a single already-blocked
 * blkdev_get_by_dev()/set_blocksize()/__getblk(); that remains a kernel-level
 * residual requiring fault-injection validation on the device. */
#define ALIOTH_PROBE_BUDGET_MS	5000
#define ALIOTH_PROBE_SCAN_MS	3000
#define ALIOTH_PROBE_LOCK_MS	200
#define ALIOTH_PROBE_READ_MS	100
/* Bounded priority sampling, not a full partition enumeration: 64 opens
 * across two majors cover the low minor range while keeping discovery
 * inside the deadline.  The minor order is a heuristic: the merged driver
 * tree shifted the block enumeration once already (see the note above
 * alioth_part_label()), so the probe must never assume where minidump
 * lives -- and when the label is not found, the census print says what
 * the scan did see. */
/* Keep opens in reserve for the selected-target reopen (the old code
 * needed three for its size/content fallbacks; the extra headroom is
 * harmless).  Hitting the scan budget must never make the already
 * discovered target unreachable. */
#define ALIOTH_PROBE_RESERVE	3
/* 512 covers both majors' 0..255 minor range.  The merged driver tree
 * shifted the dynamic block numbering once; a 64-minor window no longer
 * reaches minidump. */
#define ALIOTH_PROBE_MAX_CALLS	512
static unsigned long alioth_probe_stop;

/* minidump is a GPT partition on BLOCK_EXT_MAJOR with a dynamic minor.
 * Visit the historically known minors first (26 = minidump, 15 = oops),
 * then the rest of 0..255.  Interleave the two majors so a global open
 * budget cannot starve major 259.  The old table stopped at 63; after the
 * driver merge the dynamic numbering shifted and that was not enough. */
static const unsigned int alioth_probe_minors[] = {
	26, 15,
	0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 18, 19,
	20, 21, 22, 23, 24, 25, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36,
	37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52,
	53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63,
	64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79,
	80, 81, 82, 83, 84, 85, 86, 87, 88, 89, 90, 91, 92, 93, 94, 95,
	96, 97, 98, 99, 100, 101, 102, 103, 104, 105, 106, 107, 108, 109,
	110, 111, 112, 113, 114, 115, 116, 117, 118, 119, 120, 121, 122, 123,
	124, 125, 126, 127, 128, 129, 130, 131, 132, 133, 134, 135, 136, 137,
	138, 139, 140, 141, 142, 143, 144, 145, 146, 147, 148, 149, 150, 151,
	152, 153, 154, 155, 156, 157, 158, 159, 160, 161, 162, 163, 164, 165,
	166, 167, 168, 169, 170, 171, 172, 173, 174, 175, 176, 177, 178, 179,
	180, 181, 182, 183, 184, 185, 186, 187, 188, 189, 190, 191, 192, 193,
	194, 195, 196, 197, 198, 199, 200, 201, 202, 203, 204, 205, 206, 207,
	208, 209, 210, 211, 212, 213, 214, 215, 216, 217, 218, 219, 220, 221,
	222, 223, 224, 225, 226, 227, 228, 229, 230, 231, 232, 233, 234, 235,
	236, 237, 238, 239, 240, 241, 242, 243, 244, 245, 246, 247, 248, 249,
	250, 251, 252, 253, 254, 255,
};


/*
 * Write the log at a byte offset of a block device.
 *
 * The offset is in bytes on purpose: __getblk()/__bread() take a *block* number
 * in units of the current blocksize (4096 here), not a 512-byte sector number.
 * Passing a sector number put the 2 MiB "past mtdoops" write at byte 16 MiB -
 * the very end of the 16 MiB partition - so the write errored out while the
 * offset-0 writes of earlier builds worked.
 */
/*
 * Never wait forever on a dump write.
 *
 * Measured 2026-12-12 (notes/reboot-investigation.md 3.9): the machine dies
 * *inside* a 4 KiB write -- the last partition-ladder record is "collect-done"
 * with no "WRITE-IN" after it, and no UFS error is printed.  sync_dirty_buffer()
 * waits with wait_on_buffer(): uninterruptible and unbounded, so a write that
 * never completes takes the whole machine with it (the PMIC watchdog finishes
 * the job ~30 s later).
 *
 * Sync a buffer the way __sync_dirty_buffer() does, but give up after
 * ALIOTH_WRITE_TIMEOUT_MS and say so.  A stalled write then costs one line in
 * the log instead of the boot -- and that line is itself the proof that the
 * block layer is what stops.
 */
#define ALIOTH_WRITE_TIMEOUT_MS 3000

static int alioth_sync_buffer_bounded(struct buffer_head *bh)
{
	unsigned long end;
	int ret = 0;

	/* The caller owns bh and holds its buffer lock. */
	if (!test_clear_buffer_dirty(bh)) {
		unlock_buffer(bh);
		return 0;
	}

	get_bh(bh);
	bh->b_end_io = end_buffer_write_sync;
	/* void in 6.1: the outcome is read back from the buffer below. */
	submit_bh(REQ_OP_WRITE | REQ_SYNC, bh);

	end = jiffies + msecs_to_jiffies(ALIOTH_WRITE_TIMEOUT_MS);
	while (buffer_locked(bh)) {
		if (time_after(jiffies, end)) {
			pr_warn_ratelimited("alioth: dump write stalled >%ums at block %llu, abandoning it\n",
					    ALIOTH_WRITE_TIMEOUT_MS,
					    (unsigned long long)bh->b_blocknr);
			return -ETIMEDOUT;
		}
		cpu_relax();
		cond_resched();
	}

	if (!buffer_uptodate(bh))
		ret = -EIO;

	return ret;
}

/* Defined next to the ladder ring further down; used by the payload writer. */
static void alioth_ladder(u32 tag, u64 arg);
/* The payload window is zeroed once per boot, not once per round. */
static bool alioth_payload_cleared;

static int alioth_write_bdev(struct block_device *bdev, loff_t start,
			     const char *buf, size_t len)
{
	sector_t nblocks, i;
	size_t total;
	int ret = 0;
	unsigned int failed = 0;
	unsigned long deadline;
	loff_t bbytes = bdev_nr_bytes(bdev);

	/* Skipping a failed block instead of giving the round up only works
	 * with a budget: every timeout costs ALIOTH_WRITE_TIMEOUT_MS, and the
	 * first round walks 1 MiB (256 blocks), so a storage that never
	 * answers would otherwise keep this thread busy for minutes. */
	deadline = jiffies + msecs_to_jiffies(ALIOTH_WRITE_TIMEOUT_MS * 2);

	/* The block size is set once, when the handle is acquired: calling
	 * set_blocksize() from every write (there are three writers) takes
	 * bd_mutex and can kill the device while another writer's I/O is in
	 * flight.  notes/reboot-investigation.md 3.9.
	 */

	/* Clear first, then write: wipe at least ALIOTH_OOPS_CLEAR bytes so the
	 * blocks past the log are zeroed and no stale vendor (4.19 Android)
	 * content remains inside the readable window. */
	if (alioth_opt(ALIOTH_OPT_NO_PAYLOAD)) {
		alioth_ladder(ALIOTH_LADDER_NO_PAYLOAD, len);
		return 0;
	}

	/* Every payload has to fit the device it was aimed at.  Normally the
	 * caller has already clamped its offset, but the partition table can
	 * describe a smaller target than expected. */
	if (start < 0 || (u64)len > bbytes || (u64)start > bbytes - len) {
		pr_warn_ratelimited("alioth: dump write outside target: start=%lld len=%zu bytes=%lld\n",
				    (long long)start, len,
				    (long long)bbytes);
		return -EFBIG;
	}

	total = len;
	/* Zero the rest of the readable window once, not 200 times: every block
	 * past the payload is memset to zero below anyway, so re-clearing 1 MiB
	 * per round is ~200 MiB of pointless I/O from the very thread whose
	 * write is the prime suspect for the ~13 s wall
	 * (notes/reboot-investigation.md 3.12). */
	if (!start && !READ_ONCE(alioth_payload_cleared) &&
	    total < ALIOTH_OOPS_CLEAR) {
		total = ALIOTH_OOPS_CLEAR;
		if ((loff_t)total > bbytes)
			total = (size_t)bbytes;
	}
	nblocks = DIV_ROUND_UP(total, ALIOTH_BLOCK_SIZE);
	for (i = 0; i < nblocks; i++) {
		struct buffer_head *bh;
		size_t off = i * ALIOTH_BLOCK_SIZE;
		size_t n = (off < len) ? min_t(size_t, ALIOTH_BLOCK_SIZE,
					       len - off) : 0;
		sector_t block = (start + off) / ALIOTH_BLOCK_SIZE;
		int err;

		bh = __getblk(bdev, block, ALIOTH_BLOCK_SIZE);
		if (!bh) {
			ret = -ENOMEM;
			break;
		}
		/*
		 * trylock before touching b_data.  The old order filled the
		 * buffer first and only then found it locked by the previous
		 * timed-out write; a second writer could therefore overwrite a
		 * page the block layer was still reading out.
		 */
		if (!trylock_buffer(bh)) {
			brelse(bh);
			/* No ladder write from a failure path: alioth_ladder()
			 * itself submits a block and can block forever, which
			 * would wedge this writer right here.  The round's
			 * WRITE_OUT / HB wret shows the failure. */
			failed++;
			if (time_after(jiffies, deadline))
				break;
			continue;
		}
		memset(bh->b_data, 0, ALIOTH_BLOCK_SIZE);
		if (n)
			memcpy(bh->b_data, buf + off, n);
		/* This is a full-block overwrite, so the buffer is up to date
		 * before it becomes dirty; otherwise mark_buffer_dirty() warns
		 * on the stale flag the previous owner left behind. */
		set_buffer_uptodate(bh);
		mark_buffer_dirty(bh);
		err = alioth_sync_buffer_bounded(bh);
		brelse(bh);
		if (err) {
			/*
			 * Do NOT give the round up here.  One block that does
			 * not come back within the timeout used to abort the
			 * whole snapshot, and that is what froze the
			 * instrument for the rest of the boot: the live slot
			 * kept the last good round (round=25 with a body
			 * that ended at "dump 24"), the text tail stopped
			 * growing and the write ladder's inflight count
			 * grew monotonically, while the kernel itself kept
			 * running (the heartbeat printed until 16.8 s).
			 *
			 * The block that timed out stays locked until its
			 * write completes, so the next attempt on it fails
			 * with -EAGAIN; every other block of the window is
			 * still worth writing.  Report the first failure
			 * and count the rest.
			 */
			failed++;
			ret = err;
			/* Budget spent: stop here, but still leave the rest of
			 * the window to the next round. */
			if (time_after(jiffies, deadline))
				break;
			continue;
		}
	}

	if (failed)
		ret = -ETIMEDOUT;
	else if (!start && !ret)
		WRITE_ONCE(alioth_payload_cleared, true);

	return ret;
}

/*
 * One block, no clear-ahead.
 *
 * alioth_write_bdev() always wipes at least ALIOTH_OOPS_CLEAR (1 MiB) from the
 * start offset, which is right for a dump snapshot and catastrophic for a
 * record ring.  The ladder, tail and hang writers therefore submit one block
 * through alioth_submit_block() instead.
 */
/* The ladder used to go through a blocking 4 KiB writer; it now submits the
 * record and returns (see alioth_ladder()), so the only synchronous write left
 * is the payload path in alioth_write_bdev(). */

static int alioth_write_at(dev_t dev, loff_t start, const char *buf, size_t len)
{
	struct block_device *bdev;
	int ret, err;

	bdev = blkdev_get_by_dev(dev, FMODE_WRITE | FMODE_READ, NULL);
	if (IS_ERR(bdev))
		return PTR_ERR(bdev);

	err = set_blocksize(bdev, ALIOTH_BLOCK_SIZE);
	if (err) {
		blkdev_put(bdev, FMODE_WRITE | FMODE_READ);
		return err;
	}
	ret = alioth_write_bdev(bdev, start, buf, len);
	blkdev_put(bdev, FMODE_WRITE | FMODE_READ);
	return ret;
}

/* GPT partition label, when the partition table carried one. */
static const char *alioth_part_label(struct block_device *bdev)
{
	if (bdev->bd_meta_info && bdev->bd_meta_info->volname[0])
		return bdev->bd_meta_info->volname;
	return NULL;
}

/* sd registers only SD_MINORS (16) minors per disk, so every partition past
 * sdX15 gets a dynamic minor under this major (BLOCK_EXT_MAJOR in the UAPI).
 */
#define ALIOTH_EXT_MAJOR	259

/*
 * Write the log to the dump partition.
 *
 * Scanning major 8 alone cannot work: sd registers only SD_MINORS (16) minors
 * per disk, so in block/partitions/core.c every partition past sdX15 gets a
 * dynamic minor on BLOCK_EXT_MAJOR (259).  "minidump" is partition 26, i.e.
 * 259:x, which the old MKDEV(8, minor) loop never looked at - so the dump
 * always fell through to the 16 MiB "oops" partition (sda15, minor < 16) and
 * that write fails with -EBUSY because block2mtd/mtdoops hold it exclusively
 * (measured: "write FAILED 8:15 ... ret=-16").
 *
 * Select by GPT label only, which is stable across boots (disk letters and
 * minor numbers are not):
 *   "minidump" - nothing writes it, so a panic dump survives.
 * There is deliberately NO size- or content-based fallback: the first boot
 * of the merged driver tree (4d7473e61, 2026-12-18) shifted the block
 * enumeration, the label probe missed, and the old "any 96 MiB partition"
 * rule picked vendor_boot_a -- also exactly 96 MiB -- whose first ~20 MiB
 * then held a kernel log instead of the stock image header.  ABL could no
 * longer load it ("No Media"), the slot was marked unbootable, and the
 * phone only booted again after vendor_boot was reflashed from the stock
 * ROM.  A missing label now means no target at all: no partition is ever
 * written unless its GPT name says "minidump", and a one-shot census print
 * reports what the scan did see.
 */
/* Fast path used by readers that must not scan or sleep. */
static struct block_device *alioth_dump_target(void)
{
	return smp_load_acquire(&alioth_dump_bdev);
}

/*
 * Publish a fully opened and configured target.  The release store is the
 * single hand-off point for every writer; bytes, live offset and layout
 * capability are stored before it, so an acquire load sees them together.
 */
static void alioth_publish_target(struct block_device *bdev, u64 bytes,
				  loff_t live_off, const char *name, bool layout)
{
	unsigned int i;

	if (layout) {
		/* Fault the record blocks in once, on a normal process, so the
		 * asynchronous record writers usually avoid page allocation and
		 * folio waits.  A miss still counts as a drop; see
		 * alioth_submit_block(). */
		for (i = 0; i < 80; i++) {
			struct buffer_head *bh;

			bh = __getblk(bdev, (ALIOTH_DUMP_WINDOW +
				     i * ALIOTH_BLOCK_SIZE) / ALIOTH_BLOCK_SIZE,
				     ALIOTH_BLOCK_SIZE);
			if (bh)
				brelse(bh);
		}
	}

	snprintf(alioth_oops_name, sizeof(alioth_oops_name), "%s", name);
	WRITE_ONCE(alioth_dump_bytes, bytes);
	WRITE_ONCE(alioth_dump_live_off, live_off);
	WRITE_ONCE(alioth_dump_layout_ok, layout);
	smp_store_release(&alioth_dump_bdev, bdev);
	pr_info("alioth: dump %s %llu MiB, live@%llu KiB, records %s\n",
		alioth_oops_name, (unsigned long long)(bytes >> 20),
		(unsigned long long)(live_off >> 10),
		layout ? "on" : "off (target too small)");
}

/* Called with alioth_target_lock held by alioth_target_ensure(). */
static void alioth_target_probe(void)
{
	static const int majors[] = { ALIOTH_EXT_MAJOR, 8 };
	/* Census of what the scan did see, printed once when no "minidump"
	 * label is found: the block enumeration already shifted under this
	 * probe once, and the next dump has to show the new layout. */
	struct {
		dev_t dev;
		u64 bytes;
		char label[16];
	} census[16];
	unsigned int ncensus = 0;
	bool deadline_hit = false;
	struct block_device *bdev;
	unsigned long deadline = jiffies + msecs_to_jiffies(ALIOTH_PROBE_SCAN_MS);
	unsigned int opens = 0;
	unsigned int i;
	int ma, minor;

	for (i = 0; i < ARRAY_SIZE(alioth_probe_minors); i++) {
		minor = alioth_probe_minors[i];
		for (ma = 0; ma < (int)ARRAY_SIZE(majors); ma++) {
		/* Scan the full 0..255 minor range on both majors.  The dump
		 * target is an early GPT partition; scanning all 1024 dynamic
		 * minors only widened the unbounded-open window. */
		int max_minors = 256;

		if (minor < max_minors) {
			const char *label;
			dev_t dev = MKDEV(majors[ma], minor);

			if (time_after(jiffies, deadline) ||
			    opens + ALIOTH_PROBE_RESERVE >=
			    ALIOTH_PROBE_MAX_CALLS) {
				deadline_hit = time_after(jiffies, deadline);
				goto scan_done;
			}
			opens++;
			bdev = blkdev_get_by_dev(dev, FMODE_READ, NULL);
			if (IS_ERR(bdev))
				continue;
			if (!bdev_is_partition(bdev)) {
				blkdev_put(bdev, FMODE_READ);
				continue;
			}

			alioth_parts_seen++;
			label = alioth_part_label(bdev);

			if (ncensus < ARRAY_SIZE(census)) {
				census[ncensus].dev = dev;
				census[ncensus].bytes = bdev_nr_bytes(bdev);
				snprintf(census[ncensus].label,
					 sizeof(census[ncensus].label), "%s",
					 label ? label : "?");
				ncensus++;
			}

			if (label && !strcmp(label, "minidump")) {
				u64 part = bdev_nr_bytes(bdev);
				char name[32];

				snprintf(name, sizeof(name), "%s",
					 dev_name(&bdev->bd_device));
				blkdev_put(bdev, FMODE_READ);
				if (opens++ >= ALIOTH_PROBE_MAX_CALLS)
					return;
				bdev = blkdev_get_by_dev(dev,
							 FMODE_WRITE | FMODE_READ,
							 NULL);
				if (IS_ERR(bdev)) {
					pr_warn("alioth: cannot open %s for write: %ld\n",
						name, PTR_ERR(bdev));
					return;
				}
				{
					int err = set_blocksize(bdev,
								ALIOTH_BLOCK_SIZE);

					if (err) {
						pr_warn("alioth: cannot set block size on %s: %d\n",
							name, err);
						blkdev_put(bdev,
							   FMODE_WRITE | FMODE_READ);
						return;
					}
				}
				alioth_publish_target(bdev, part, 0, name,
						      part >= ALIOTH_DUMP_LAYOUT_BYTES);
				return;
			}

			blkdev_put(bdev, FMODE_READ);
		}
		}
	}

scan_done:
	/* Label-only targeting: if no partition named "minidump" was found,
	 * publish NOTHING.  The size/content fallbacks that used to live
	 * here wrote a kernel log over vendor_boot_a (also 96 MiB) and
	 * unbricked nothing - see the comment above alioth_part_label().
	 * Print the census once so the next dump shows the enumeration. */
	{
		static bool printed;

		if (!printed) {
			printed = true;
			pr_warn("alioth: no minidump partition found, NOT writing anywhere (opens=%u parts=%u%s)\n",
				opens, alioth_parts_seen,
				deadline_hit ? ", scan deadline hit" : "");
			for (i = 0; i < ncensus; i++)
				pr_warn("alioth: census %u:%u label=%s %llu MiB\n",
					MAJOR(census[i].dev),
					MINOR(census[i].dev),
					census[i].label,
					(unsigned long long)(census[i].bytes >> 20));
		}
	}
}

/* Find and publish the dump target once.  A failed probe is retried by the
 * next writer: UFS and its partitions can appear after the first dump
 * attempt.  Once published, every later call only pays for an acquire load. */
static struct block_device *alioth_target_ensure(void)
{
	struct block_device *bdev = smp_load_acquire(&alioth_dump_bdev);
	unsigned long lock_deadline;

	if (bdev)
		return bdev;
	/* NO_PARTITION_IO must mean zero block-device access: no open, no
	 * read, no write, not even a probe.  Do this before any scan or lock. */
	if (alioth_opt(ALIOTH_OPT_NO_PARTITION_IO))
		return NULL;
	if (!READ_ONCE(alioth_probe_stop))
		WRITE_ONCE(alioth_probe_stop,
			   jiffies + msecs_to_jiffies(ALIOTH_PROBE_BUDGET_MS));
	if (time_after(jiffies, READ_ONCE(alioth_probe_stop))) {
		pr_warn_ratelimited("alioth: dump target probe budget spent\n");
		return NULL;
	}
	/* Bounded acquisition: a stuck probe in another writer must not make
	 * this writer wait forever for the target mutex. */
	lock_deadline = jiffies + msecs_to_jiffies(ALIOTH_PROBE_LOCK_MS);
	while (!mutex_trylock(&alioth_target_lock)) {
		if (time_after(jiffies, lock_deadline)) {
			pr_warn_ratelimited("alioth: dump target lock timed out\n");
			return NULL;
		}
		cond_resched();
	}
	if (!smp_load_acquire(&alioth_dump_bdev))
		alioth_target_probe();
	bdev = smp_load_acquire(&alioth_dump_bdev);
	mutex_unlock(&alioth_target_lock);
	return bdev;
}

/*
 * Write the live snapshot to an already resolved target.  Callers that hold
 * alioth_log_lock must resolve the target BEFORE taking that lock: probing
 * scans block devices and can block, and must not be done with the snapshot
 * lock held.  bdev == NULL means no target was published.
 */
static int alioth_write_oops(struct block_device *bdev, const char *buf,
			     size_t len)
{
	u64 bytes;
	loff_t off;

	if (alioth_opt(ALIOTH_OPT_NO_PARTITION_IO))
		return ALIOTH_WRITE_SKIPPED;
	if (!bdev)
		return -ENOENT;
	bytes = READ_ONCE(alioth_dump_bytes);
	off = READ_ONCE(alioth_dump_live_off);
	/* The published layout is the contract for the live slot too: a
	 * mislabelled small partition must be rejected before any write. */
	if (bytes && ((u64)len > bytes || (u64)off > bytes - len)) {
		pr_warn_ratelimited("alioth: live snapshot outside target: off=%lld len=%zu bytes=%llu\n",
				    (long long)off, len,
				    (unsigned long long)bytes);
		return -EFBIG;
	}
	return alioth_write_bdev(bdev, off, buf, len);
}

/* The name is published under alioth_target_lock; take a locked snapshot so
 * a screen/report reader cannot see a half-written string during re-probe. */
static void alioth_target_name(char *dst, size_t n)
{
	mutex_lock(&alioth_target_lock);
	snprintf(dst, n, "%s",
		 alioth_oops_name[0] ? alioth_oops_name : "(no oops)");
	mutex_unlock(&alioth_target_lock);
}

/* Forward declaration: the paint helper is defined further down. */
static void alioth_paint(u32 color);
static void alioth_spin_ms(unsigned int ms);
static unsigned int alioth_counter_sec(void);
static int alioth_blink_loop(void *unused);
static int alioth_late_loop(void *unused);
static void alioth_clock_test(void);
static void alioth_live_inline(void);
static void alioth_dump_after_wait(void);
static void alioth_arm_dump(void);

/*
 * Fill part of the bootloader's splash buffer.  The display pipeline keeps
 * scanning it until a driver takes over, so this is the only output device the
 * port has; the linear mapping is cacheable, hence the cache clean.
 */
static void alioth_fill(u32 color, unsigned long off, unsigned long bytes)
{
	unsigned long start = (unsigned long)__va(ALIOTH_SPLASH_PHYS + off);
	unsigned long end = start + bytes;
	u32 *p = (u32 *)start;

	while ((unsigned long)p < end)
		*p++ = color;
	dsb(sy);
	dcache_clean_inval_poc(start, end);
}

/* Serialises every normal-path collect/render/write that uses alioth_logbuf.
 * The panic callback deliberately does not take this lock and uses its own
 * buffer instead. */
static DEFINE_MUTEX(alioth_log_lock);

/*
 * Text on the splash buffer.
 *
 * The panel keeps scanning the bootloader's splash memory until a display
 * driver takes over, and the solid-colour fills above proved that whatever is
 * written there ends up on the panel.  Rendering the log as glyphs turns that
 * same channel into a readable one, which is what the missing UART and the
 * missing block device would otherwise have provided.
 *
 * The geometry is the panel's own: 1080x2400, 32 bpp ARGB, pitch == width * 4,
 * starting at the base of cont_splash_region.  The ARGB order is not a guess -
 * the solid fills were written that way and came out green, blue and red.
 *
 * Gates 90..99 select this mode instead of the colour probes, so one build can
 * show any page just by patching the digit in the Image (no rebuild):
 *
 *	90	geometry test card
 *	91..98	log page 0..7
 *	99	tail of the log, which is where a panic ends up
 *
 * The page is repainted once at late_initcall (initcalls are over, so the
 * driver probe results are in) and once from the 40 s thread (deferred probes
 * have run by then).
 */
#define ALIOTH_SCREEN_CARD	90
#define ALIOTH_SCREEN_DT	88
#define ALIOTH_SCREEN_DEVS	89
#define ALIOTH_SCREEN_DEPS	86
#define ALIOTH_SCREEN_RETRY	87
#define ALIOTH_SCREEN_LAST	99
#define ALIOTH_SCREEN_W		1080
#define ALIOTH_SCREEN_H		2400
#define ALIOTH_SCREEN_MARGIN	16
#define ALIOTH_GLYPH_W		8
#define ALIOTH_GLYPH_H		8
#define ALIOTH_GLYPH_SX		2
#define ALIOTH_GLYPH_SY		2
#define ALIOTH_CELL_W		(ALIOTH_GLYPH_W * ALIOTH_GLYPH_SX)
#define ALIOTH_CELL_H		(ALIOTH_GLYPH_H * ALIOTH_GLYPH_SY)
#define ALIOTH_COLS		((ALIOTH_SCREEN_W - 2 * ALIOTH_SCREEN_MARGIN) / ALIOTH_CELL_W)
/* Row 0 is the header, hence the extra row. */
#define ALIOTH_ROWS		((ALIOTH_SCREEN_H - 2 * ALIOTH_SCREEN_MARGIN) / ALIOTH_CELL_H - 1)

#define ALIOTH_COLOR_BG		0xff000000U
#define ALIOTH_COLOR_FG		0xffffffffU
#define ALIOTH_COLOR_DIM	0xff808080U

/*
 * Optional keyword filter, patched into the Image by the packaging script.
 * The field is fixed width so patching only rewrites bytes:
 *
 *	alioth.grep=KEY[,KEY...]	padded with spaces to ALIOTH_GREP_LEN
 *
 * Empty means "show everything".  Matching is case-insensitive and only
 * decides which lines reach the panel; a comma separates keywords.
 */
#define ALIOTH_GREP_LEN		48
static const char alioth_grep[] = "alioth.grep="
	"                                                ";

static char alioth_grep_keys[ALIOTH_GREP_LEN + 1];
static bool alioth_grep_active;

static bool alioth_screen_mode;

/* Gate value read from the in-image string by alioth_probe_start() in
 * setup_arch(); it selects both the reset site and, for 90..99, the screen
 * mode.  Declared here because the screen code comes before the probe section.
 */
static int alioth_probe_level = -1;

static u32 *alioth_screen_base(void)
{
	return (u32 *)__va(ALIOTH_SPLASH_PHYS);
}

/* The panel reads DRAM, so the dirty lines have to leave the cache first. */
static void alioth_screen_flush(void)
{
	unsigned long start = (unsigned long)alioth_screen_base();
	unsigned long bytes = (unsigned long)ALIOTH_SCREEN_W * ALIOTH_SCREEN_H * 4;

	dsb(sy);
	dcache_clean_inval_poc(start, start + bytes);
}

static void alioth_screen_fill(u32 color)
{
	u32 *p = alioth_screen_base();
	unsigned int n = ALIOTH_SCREEN_W * ALIOTH_SCREEN_H;

	while (n--)
		*p++ = color;
}

static void alioth_screen_rect(unsigned int x, unsigned int y,
			       unsigned int w, unsigned int h, u32 color)
{
	unsigned int x0 = min(x, (unsigned int)ALIOTH_SCREEN_W);
	unsigned int y0 = min(y, (unsigned int)ALIOTH_SCREEN_H);
	unsigned int x1 = min(x + w, (unsigned int)ALIOTH_SCREEN_W);
	unsigned int y1 = min(y + h, (unsigned int)ALIOTH_SCREEN_H);
	unsigned int i, j;

	for (j = y0; j < y1; j++) {
		u32 *row = alioth_screen_base() + j * ALIOTH_SCREEN_W;

		for (i = x0; i < x1; i++)
			row[i] = color;
	}
}

static void alioth_glyph(char ch, unsigned int col, unsigned int row, u32 color)
{
	const unsigned char *glyph;
	unsigned int gx, gy;

	if (ch < 32 || ch > 126)
		ch = '?';
	glyph = alioth_font8x8[(int)ch - 32];

	for (gy = 0; gy < ALIOTH_GLYPH_H; gy++) {
		unsigned char bits = glyph[gy];

		for (gx = 0; gx < ALIOTH_GLYPH_W; gx++) {
			if (!(bits & (0x80 >> gx)))
				continue;
			alioth_screen_rect(ALIOTH_SCREEN_MARGIN + col * ALIOTH_CELL_W +
					   gx * ALIOTH_GLYPH_SX,
					   ALIOTH_SCREEN_MARGIN + row * ALIOTH_CELL_H +
					   gy * ALIOTH_GLYPH_SY,
					   ALIOTH_GLYPH_SX, ALIOTH_GLYPH_SY, color);
		}
	}
}

static void alioth_text(const char *s, unsigned int col, unsigned int row, u32 color)
{
	while (*s && col < ALIOTH_COLS)
		alioth_glyph(*s++, col++, row, color);
}

static void alioth_text_center(const char *s, unsigned int row, u32 color)
{
	unsigned int len = strlen(s);

	alioth_text(s, len < ALIOTH_COLS ? (ALIOTH_COLS - len) / 2 : 0, row, color);
}

/* Copy the filter field out and trim the space padding. */
static void alioth_grep_init(void)
{
	const volatile char *p = alioth_grep + sizeof("alioth.grep=") - 1;
	size_t i;

	for (i = 0; i < ALIOTH_GREP_LEN; i++)
		alioth_grep_keys[i] = p[i];
	alioth_grep_keys[ALIOTH_GREP_LEN] = '\0';

	while (i && alioth_grep_keys[i - 1] == ' ')
		alioth_grep_keys[--i] = '\0';

	alioth_grep_active = i > 0;
}

static char alioth_lower(char c)
{
	return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

static bool alioth_contains(const char *line, size_t len,
			    const char *key, size_t klen)
{
	size_t i, j;

	if (klen > len)
		return false;

	for (i = 0; i + klen <= len; i++) {
		for (j = 0; j < klen; j++) {
			if (alioth_lower(line[i + j]) != alioth_lower(key[j]))
				break;
		}
		if (j == klen)
			return true;
	}

	return false;
}

static bool alioth_line_matches(const char *line, size_t len)
{
	char *key = alioth_grep_keys;

	if (!alioth_grep_active)
		return true;

	while (*key) {
		char *comma = strchrnul(key, ',');
		size_t klen = comma - key;

		if (klen && alioth_contains(line, len, key, klen))
			return true;
		key = *comma ? comma + 1 : comma;
	}

	return false;
}

/* Number of screen lines the log takes once hard-wrapped to ALIOTH_COLS. */
static unsigned int alioth_wrapped_lines(const char *buf, size_t len)
{
	unsigned int lines = 0;
	size_t i = 0;

	while (i < len) {
		size_t j = i;

		while (j < len && buf[j] != '\n')
			j++;
		if (!alioth_line_matches(buf + i, j - i)) {
			i = j + 1;
			continue;
		}
		lines += j > i ? DIV_ROUND_UP(j - i, ALIOTH_COLS) : 1;
		i = j + 1;
	}

	return lines;
}

static unsigned int alioth_render_lines(const char *buf, size_t len,
					unsigned int first, unsigned int want)
{
	char text[ALIOTH_COLS + 1];
	unsigned int line = 0, drawn = 0;
	size_t i = 0;

	while (i < len && drawn < want) {
		size_t j = i, off;

		while (j < len && buf[j] != '\n')
			j++;

		if (!alioth_line_matches(buf + i, j - i)) {
			i = j + 1;
			continue;
		}

		for (off = i; ; off += ALIOTH_COLS) {
			size_t chunk = min_t(size_t, ALIOTH_COLS, j - off);

			if (line >= first) {
				memcpy(text, buf + off, chunk);
				text[chunk] = '\0';
				alioth_text(text, 0, drawn + 1, ALIOTH_COLOR_FG);
				drawn++;
			}
			line++;
			if (off + chunk >= j || drawn >= want)
				break;
		}
		i = j + 1;
	}

	return drawn;
}

/* Test card: if the geometry is right this is a clean frame with four corner
 * squares and centred text; a wrong pitch or bpp shears it into diagonals.
 */
static void alioth_screen_card(void)
{
	unsigned int edge = 6;

	alioth_screen_fill(ALIOTH_COLOR_BG);
	alioth_screen_rect(0, 0, ALIOTH_SCREEN_W, edge, ALIOTH_COLOR_FG);
	alioth_screen_rect(0, ALIOTH_SCREEN_H - edge, ALIOTH_SCREEN_W, edge, ALIOTH_COLOR_FG);
	alioth_screen_rect(0, 0, edge, ALIOTH_SCREEN_H, ALIOTH_COLOR_FG);
	alioth_screen_rect(ALIOTH_SCREEN_W - edge, 0, edge, ALIOTH_SCREEN_H, ALIOTH_COLOR_FG);

	alioth_screen_rect(0, 0, 200, 200, 0xffff0000);			/* red */
	alioth_screen_rect(ALIOTH_SCREEN_W - 200, 0, 200, 200, 0xff00ff00);	/* green */
	alioth_screen_rect(0, ALIOTH_SCREEN_H - 200, 200, 200, 0xff0000ff);	/* blue */
	alioth_screen_rect(ALIOTH_SCREEN_W - 200, ALIOTH_SCREEN_H - 200,
			   200, 200, 0xffff00ff);			/* magenta */

	alioth_screen_rect(ALIOTH_SCREEN_W / 2 - 3, 300, 6, ALIOTH_SCREEN_H - 600,
			   0xff00ffff);					/* cyan */
	alioth_screen_rect(300, ALIOTH_SCREEN_H / 2 - 3, ALIOTH_SCREEN_W - 600, 6,
			   0xffffff00);					/* yellow */

	alioth_text_center("alioth test card", 4, ALIOTH_COLOR_FG);
	alioth_text_center("1080x2400 argb8888", 6, ALIOTH_COLOR_FG);
	alioth_text_center("pitch 4320 row 8x8 x2", 8, ALIOTH_COLOR_FG);
	alioth_screen_flush();
}

/*
 * Gate 50: what block devices exist at all.
 *
 * The oops partition could not be found by size and signature, so print every
 * partition of major 8 with its size and the first bytes of its content.  That
 * says which LUNs came up, whether the partition table was parsed, and where
 * the vendor log actually lives.
 */
static void alioth_block_map(void)
{
	static const int majors[] = { ALIOTH_EXT_MAJOR, 8 };
	char line[ALIOTH_COLS + 1];
	char name[16];
	unsigned int row = 1;
	unsigned int opens = 0;
	unsigned int i;
	unsigned long deadline = jiffies + msecs_to_jiffies(ALIOTH_PROBE_SCAN_MS);
	int ma, minor;

	/* This is a display-only diagnostic, but it opens block devices:
	 * NO_PARTITION_IO means zero block access on every gate. */
	if (alioth_opt(ALIOTH_OPT_NO_PARTITION_IO))
		return;

	alioth_screen_fill(ALIOTH_COLOR_BG);
	alioth_text("block devices", 0, 0, ALIOTH_COLOR_DIM);

	for (i = 0; i < ARRAY_SIZE(alioth_probe_minors); i++) {
		minor = alioth_probe_minors[i];
		for (ma = 0; ma < (int)ARRAY_SIZE(majors); ma++) {
		int max_minors = majors[ma] == 8 ? 256 : 1024;

		if (minor < max_minors && row < ALIOTH_ROWS) {
			struct block_device *bdev;
			const char *label;
			dev_t dev = MKDEV(majors[ma], minor);
			unsigned long long mb;

			if (time_after(jiffies, deadline) ||
			    opens++ >= ALIOTH_PROBE_MAX_CALLS)
				return;
			bdev = blkdev_get_by_dev(dev, FMODE_READ, NULL);
			if (IS_ERR(bdev))
				continue;

			strscpy(name, dev_name(&bdev->bd_device), sizeof(name));
			label = alioth_part_label(bdev);
			mb = div_u64(bdev_nr_bytes(bdev), 1024 * 1024);

			snprintf(line, sizeof(line), "%d:%-3d %-7s %5lluM %s",
				 majors[ma], minor, name, mb,
				 !bdev_is_partition(bdev) ? "disk" :
				 (label ? label : "-"));
			alioth_text(line, 0, row++, ALIOTH_COLOR_FG);
			blkdev_put(bdev, FMODE_READ);
		}
		}
	}

	if (row == 1)
		alioth_text("none", 0, 1, 0xffff0000);

	alioth_screen_flush();
}

/*
 * DDR black box.
 *
 * Every writable block device on this board sits behind UFS, which is the very
 * driver that does not work yet, and nothing outside the kernel can read
 * physical memory on this device (recovery has no /dev/mem and no /proc/kcore,
 * the bootloader's fastboot oem is disabled, and the emergency download path
 * reinitialises DDR).  So the only medium left is DDR itself: the probe ladder
 * was historically assumed to survive a warm reset (the vendor 4.19 kernel
 * relied on that for ramoops at 0xB0000000).  On THIS device the observed
 * reset path is a PMIC power-cut: `bb boot=1` every boot, so the DDR channel
 * is not a cross-reset evidence source.  Keep this writer only as a
 * same-boot / warm-reboot aid on designs that actually retain DDR.
 *
 * The writer below keeps the tail of dmesg in that reserved page, once a
 * second, so whatever the kernel managed to log before hanging is still there
 * when the device reboots.  The next boot copies it to RAM before the writer
 * starts (otherwise the writer would overwrite it with its own log) and gates
 * 60..69 replay it on the splash:
 *
 *	60..68	saved log page 0..8
 *	69	tail of the saved log
 *
 * The same alioth.grep filter applies, so a page holds only the lines wanted.
 */
/*
 * Where the black box lives.  It used to be 0xb0000000, which is inside the
 * vendor 4.19 kernel's ramoops range (ramoops_memreserve=4M) -- so any boot
 * through stock Android overwrote it.  It now sits after the 6.1 port's own
 * pstore console (0xb0400000+1M), see kona.dtsi.
 */
#define ALIOTH_BB_PHYS		0xb0500000UL
#define ALIOTH_BB_BYTES		(512 * 1024)
#define ALIOTH_BB_HDR		32
/* The hang sampler owns +0x60000 .. +0x70000 of this page, and the write
 * ladder sits in the last 4 KiB, so the log snapshot has to stop at the
 * sampler.  (It used to run to +0x80000, i.e. over both of them.) */
#define ALIOTH_HANG_OFF		0x60000UL
#define ALIOTH_BB_TEXT		(ALIOTH_HANG_OFF - ALIOTH_BB_HDR)
#define ALIOTH_BB_MAGIC		0x42424741U	/* "AGBB" */
#define ALIOTH_BB_PAGE		60
#define ALIOTH_BB_LAST		69
#define ALIOTH_BB_DIAG		60	/* instead of page 0 */

/*
 * Write ladder: which step of a dump died?
 *
 * The dump paths do header -> collect kmsg -> block write.  A dump that shows
 * up "half written" (header of round N, payload whose last marker is N-1) says
 * nothing about *which* step hung, and the kmsg read path is lock-free on 6.1
 * (notes/reset-hangdump.md 0.2), so "stuck in collect" is not an explanation
 * either.  Record the step in DDR before and after each blocking call: DDR is
 * what survives the reset, the partition is what may not.
 *
 * Lives in the last 4 KiB of the black box page, so it can neither collide with
 * the log text (0x20 .. ALIOTH_BB_TEXT) nor need a DT or Kconfig change.
 */
#define ALIOTH_BBL_MAGIC	0x4c444241U	/* "ABDL" */
#define ALIOTH_BBL_OFF		(ALIOTH_BB_BYTES - 4096)

/*
 * Does DDR actually survive what happens to this machine?
 *
 * Everything else in this file assumes it does, on the strength of the vendor
 * tree using the same page for ramoops.  That is an assumption, and the whole
 * investigation rests on it -- so measure it instead: bump a counter in the page
 * at every boot, before anything else runs, with no thread involved.  The
 * counter going up across a reset is the proof; if it comes back 1 every time,
 * the medium is gone and no DDR-based plan is worth building.
 *
 * 0x7ff00 leaves the write ladder (last 4 KiB) and the sampler (0x60000) alone.
 */
#define ALIOTH_BB_BOOT_OFF	0x7ff00UL
#define ALIOTH_BB_BOOT_MAGIC	0x544f4f42U	/* "BOOT" */

static void __init alioth_bb_boot_count(void)
{
	u32 *cell = (u32 *)((unsigned long)__va(ALIOTH_BB_PHYS)
			    + ALIOTH_BB_BOOT_OFF);
	u32 boots = 1;

	dcache_inval_poc((unsigned long)cell, (unsigned long)cell + 8);
	if (cell[0] == ALIOTH_BB_BOOT_MAGIC)
		boots = cell[1] + 1;

	cell[0] = ALIOTH_BB_BOOT_MAGIC;
	cell[1] = boots;
	dsb(sy);
	dcache_clean_inval_poc((unsigned long)cell, (unsigned long)cell + 8);

	pr_info("alioth: bb boot=%u (increments only if DDR survives the reset)\n",
		boots);
}
#define ALIOTH_BBL_REC		64

enum alioth_bbl_tag {
	ALIOTH_BBL_ROUND_HDR = 1,	/* loop writer: round header laid out */
	ALIOTH_BBL_ROUND_COLLECT,	/* loop writer: kmsg collected */
	ALIOTH_BBL_ROUND_WRITE_IN,	/* loop writer: block write entered */
	ALIOTH_BBL_ROUND_WRITE_OUT,	/* loop writer: block write returned */
	ALIOTH_BBL_LATE_HDR,		/* late writer: header written */
	ALIOTH_BBL_LATE_COLLECT,	/* late writer: payload collected */
	ALIOTH_BBL_LATE_WRITE_IN,	/* late writer: payload write entered */
	ALIOTH_BBL_LATE_WRITE_OUT,	/* late writer: payload write returned */
	ALIOTH_BBL_BB_STORE,		/* black box thread: page written */
	ALIOTH_BBL_TA_ENTER = 16,	/* qseecom: first-time TA load begins */
	ALIOTH_BBL_TA_EXIT,		/* qseecom: that load returned */
};

struct alioth_bbl_rec {
	u32 tag;
	u32 arg;
	u64 t_ms;
};

struct alioth_bbl {
	u32 magic;
	u32 head;
	struct alioth_bbl_rec rec[ALIOTH_BBL_REC];
};

static void alioth_bbl(u32 tag, u32 arg)
{
	struct alioth_bbl *l = (struct alioth_bbl *)
		((unsigned long)__va(ALIOTH_BB_PHYS) + ALIOTH_BBL_OFF);
	u32 i = l->head % ALIOTH_BBL_REC;

	l->rec[i].tag = tag;
	l->rec[i].arg = arg;
	l->rec[i].t_ms = div_u64(ktime_get_ns(), 1000000);
	dsb(sy);
	l->head = i + 1;
	l->magic = ALIOTH_BBL_MAGIC;
	dsb(sy);
	dcache_clean_inval_poc((unsigned long)l, (unsigned long)l + sizeof(*l));
}
#define ALIOTH_BB_LOOP		59	/* tail page, then reset to loop */
#define ALIOTH_BB_LOOP_DELAY	60
/*
 * The panel keeps scanning the splash buffer, so whatever was painted last
 * stays visible after the CPU stops.  Gate 58 repaints the live tail once a
 * second for the first 15 s and then every 5 s: a boot that dies at 1.5 s
 * leaves the 1 s frame on screen, which is the last second of its log instead
 * of whatever late_initcall had seen.
 */
#define ALIOTH_LIVE_GATE	58
#define ALIOTH_LIVE_FAST	15
#define ALIOTH_BUSY_GATE	57
#define ALIOTH_STAGE_GATE	56
#define ALIOTH_BLINK_GATE	55
#define ALIOTH_LATE_GATE	54
#define ALIOTH_CLOCK_GATE	53
#define ALIOTH_INLINE_GATE	52
#define ALIOTH_DUMP_GATE	51
#define ALIOTH_BLOCK_GATE	50
/*
 * Gate 49: dump from a thread, over and over.
 *
 * Every other dump runs on the boot thread and therefore cannot record a boot
 * that hangs inside a probe: with the SMMU finally bound, the kernel stopped
 * reaching late_initcall at all and the partition kept an older build's log.
 * A kthread on another CPU that keeps writing the current log every few
 * seconds leaves the last log before the hang on disk instead.
 */
#define ALIOTH_LOOP_DUMP_GATE	49
#define ALIOTH_LOOP_DUMP_SECS	1
#define ALIOTH_LOOP_DUMP_TIMES	200

/*
 * The loop dump gates (46/48/49) are the ones used on a phone that has to
 * keep looking like a phone: the bootloader's splash must stay on the panel.
 * Painting the splash buffer and the console framebuffer is how the old
 * builds told "how far did the boot get", but it also turns the screen into
 * colour bars and flashing bands.  Keep the log, skip the paint.
 */
static bool alioth_paint_enabled(void)
{
	return alioth_probe_level != ALIOTH_LOOP_DUMP_GATE &&
	       alioth_probe_level != 46 &&
	       alioth_probe_level != 48;
}

/* msm_fbdev asks this to seed (and force the first commit of) the splash. */
bool alioth_splash_wanted(void)
{
	return !alioth_paint_enabled();
}

struct alioth_bb_hdr {
	u32 magic;
	u32 len;
	u32 seq;
	u32 stamp;		/* seconds since boot, for cross-checking */
};

static char alioth_bb_snap[ALIOTH_BB_BYTES];
static size_t alioth_bb_snap_len;
static u32 alioth_bb_snap_seq;
static u32 alioth_bb_snap_stamp;
/* CNTVCT at core_initcall, so the header can show counter-based uptime. */
static u64 alioth_counter_base;
/* How many times the diagnostic page has been painted in this boot: 1 means
 * only late_initcall ran, 2 means the 40 s refresh got there too. */
static unsigned int alioth_paint_count;

/* Copy the previous boot's log out of DDR, before the writer touches it. */
static void alioth_bb_take(void)
{
	unsigned long start = (unsigned long)__va(ALIOTH_BB_PHYS);
	struct alioth_bb_hdr *h = (struct alioth_bb_hdr *)start;

	dcache_inval_poc(start, start + ALIOTH_BB_BYTES);

	if (h->magic != ALIOTH_BB_MAGIC || h->len > ALIOTH_BB_TEXT)
		return;

	memcpy(alioth_bb_snap, h, sizeof(*h));
	memcpy(alioth_bb_snap + ALIOTH_BB_HDR, (void *)start + ALIOTH_BB_HDR,
	       h->len);
	alioth_bb_snap_len = h->len;
	alioth_bb_snap_seq = h->seq;
	alioth_bb_snap_stamp = h->stamp;
}

/*
 * The ladder has to live on the block device, not in DDR.
 *
 * Measured 2026-12-12 (notes/reboot-investigation.md 3.9): the reset that ends
 * these runs is a PMIC watchdog power-cycle (WDT0_EN=0, PMIC POFF_REASON1 =
 * PMIC_WD), so DDR contents are gone afterwards -- bb boot=1 again on the next
 * boot, empty north of it.  The minidump partition is the only medium that
 * survives, so the ladder goes there: one self-contained 4 KiB record per step,
 * 64 slots, right after the 20 MiB read window.  A torn write leaves a record
 * whose checksum does not match, which is exactly how "the block write was cut
 * in half" becomes visible.
 */
#define ALIOTH_LADDER_OFF	ALIOTH_DUMP_WINDOW
/* 64 slots: the records are submitted without waiting, so several can be in
 * flight at once and a slot may still be busy when its turn comes round
 * again.  More slots is the cheapest way to keep the instrument talking. */
#define ALIOTH_LADDER_SLOTS	64
#define ALIOTH_LADDER_MAGIC	0x32444c41U	/* "ALD2" */
#define ALIOTH_LADDER_VER	2

/*
 * Layout of the minidump partition, in 4 KiB blocks:
 *
 *	[0, 512)	 the live kmsg snapshot (2 MiB)
 *	[512, 5120)	 up to 9 late kmsg snapshots (18 MiB)
 *	[5120, 5184)	 the write ladder (64 slots)
 *	[5184, 5192)	 the text tail (8 slots, the last 8 KiB of printk)
 *	[5192, 5200)	 the hang samples (8 slots, one per sampling round)
 *
 * The last two are defined here rather than next to their users, because the
 * hang sampler (which comes earlier in this file) needs the tail's offset to
 * place its own area.
 */
#define ALIOTH_TAIL_BYTES	8192
#define ALIOTH_TAIL_SLOTS	8
#define ALIOTH_TAIL_OFF		(ALIOTH_LADDER_OFF + \
				 ALIOTH_LADDER_SLOTS * ALIOTH_BLOCK_SIZE)

struct alioth_ladder_rec {
	u32 magic;
	u16 ver;
	u16 hdr_len;
	u32 boot_gen;		/* inside CRC, so residue cannot be relabelled */
	u32 seq;
	u32 tag;
	u64 t_ms;
	u64 arg;
	u32 inflight;		/* records still queued when this one was made */
	u32 crc;			/* crc32(header bytes 0..39) */
	u8 pad[ALIOTH_BLOCK_SIZE - 44];
};

#define ALIOTH_LADDER_BUFS	8
static char alioth_ladder_buf[ALIOTH_LADDER_BUFS][ALIOTH_BLOCK_SIZE];
static unsigned long alioth_ladder_bufs_busy;
static DEFINE_SPINLOCK(alioth_ladder_bufs_lock);
static atomic_t alioth_ladder_seq = ATOMIC_INIT(0);

/* Ladder records are fire-and-forget; this counts the ones still queued. */
static atomic_t alioth_ladder_inflight = ATOMIC_INIT(0);
/* Record submissions dropped because the target/lock/buffer was unavailable. */
static atomic_t alioth_submit_drops = ATOMIC_INIT(0);
static void alioth_ladder_done(struct buffer_head *bh, int uptodate);

/* Submit one 4 KiB block on the dump device without waiting for it. */
static bool alioth_submit_block(loff_t off, const char *buf)
{
	struct block_device *bdev;
	struct buffer_head *bh;

	if (alioth_opt(ALIOTH_OPT_NO_PARTITION_IO))
		return false;
	bdev = alioth_dump_target();
	if (!bdev) {
		atomic_inc(&alioth_submit_drops);
		return false;
	}
	/* One capacity check for every record area, including the fallbacks. */
	if (off < 0 || (u64)off + ALIOTH_BLOCK_SIZE >
			       READ_ONCE(alioth_dump_bytes)) {
		atomic_inc(&alioth_submit_drops);
		return false;
	}
	bh = __getblk(bdev, off / ALIOTH_BLOCK_SIZE, ALIOTH_BLOCK_SIZE);
	if (!bh) {
		atomic_inc(&alioth_submit_drops);
		return false;
	}
	if (!trylock_buffer(bh)) {
		brelse(bh);
		atomic_inc(&alioth_submit_drops);
		return false;
	}
	memset(bh->b_data, 0, ALIOTH_BLOCK_SIZE);
	memcpy(bh->b_data, buf, ALIOTH_BLOCK_SIZE);
	set_buffer_uptodate(bh);
	clear_buffer_dirty(bh);
	get_bh(bh);
	bh->b_end_io = alioth_ladder_done;
	atomic_inc(&alioth_ladder_inflight);
	submit_bh(REQ_OP_WRITE | REQ_SYNC, bh);
	brelse(bh);
	return true;
}

static void alioth_ladder_done(struct buffer_head *bh, int uptodate)
{
	atomic_dec(&alioth_ladder_inflight);
	end_buffer_write_sync(bh, uptodate);
}

static int alioth_ladder_buf_claim(void)
{
	unsigned long flags;
	int i, idx = -1;

	spin_lock_irqsave(&alioth_ladder_bufs_lock, flags);
	for (i = 0; i < ALIOTH_LADDER_BUFS; i++) {
		if (!(alioth_ladder_bufs_busy & BIT(i))) {
			alioth_ladder_bufs_busy |= BIT(i);
			idx = i;
			break;
		}
	}
	spin_unlock_irqrestore(&alioth_ladder_bufs_lock, flags);
	return idx;
}

static void alioth_ladder_buf_release(int idx)
{
	unsigned long flags;

	spin_lock_irqsave(&alioth_ladder_bufs_lock, flags);
	alioth_ladder_bufs_busy &= ~BIT(idx);
	spin_unlock_irqrestore(&alioth_ladder_bufs_lock, flags);
}

static void alioth_ladder(u32 tag, u64 arg)
{
	struct alioth_ladder_rec *r;
	struct block_device *bdev;
	loff_t off;
	u32 seq;
	unsigned int try;
	int idx;

	if (alioth_opt(ALIOTH_OPT_NO_PARTITION_IO))
		return;
	bdev = alioth_dump_target();
	if (!bdev) {
		atomic_inc(&alioth_submit_drops);
		return;
	}
	if (!READ_ONCE(alioth_dump_layout_ok))
		return;

	idx = alioth_ladder_buf_claim();
	if (idx < 0) {
		atomic_inc(&alioth_submit_drops);
		return;
	}
	r = (struct alioth_ladder_rec *)alioth_ladder_buf[idx];

	/*
	 * Submit and return: waiting for a 4 KiB write is what turned a slow
	 * block layer into a silent instrument (the record's own write took the
	 * whole 3 s bound, so the next beat arrived three records late, and an
	 * abandoned write left its buffer locked for good).  The timestamp is
	 * taken at creation time, so a record that lands late still says when
	 * the thing it describes happened.
	 */
	for (try = 0; try < 8; try++) {
		seq = (u32)atomic_inc_return(&alioth_ladder_seq);
		memset(r, 0, ALIOTH_BLOCK_SIZE);
		r->magic = ALIOTH_LADDER_MAGIC;
		r->ver = ALIOTH_LADDER_VER;
		r->hdr_len = offsetof(struct alioth_ladder_rec, pad);
		r->boot_gen = READ_ONCE(alioth_boot_gen);
		r->seq = seq;
		r->tag = tag;
		r->t_ms = div_u64(ktime_get_ns(), 1000000);
		r->arg = arg;
		r->inflight = (u32)atomic_read(&alioth_ladder_inflight);
		r->crc = alioth_crc32(r, offsetof(struct alioth_ladder_rec, crc));

		off = ALIOTH_LADDER_OFF +
			(loff_t)(seq & (ALIOTH_LADDER_SLOTS - 1)) *
			ALIOTH_BLOCK_SIZE;
		/* Slot still in flight: take the next one instead of dropping the
		 * record on the floor without a trace. */
		if (alioth_submit_block(off, (const char *)r)) {
			alioth_ladder_buf_release(idx);
			return;
		}
	}
	alioth_ladder_buf_release(idx);
}

/* For callers outside this file (qseecom TA loads). */
void alioth_ladder_mark(u32 tag, u64 arg)
{
	alioth_ladder(tag, arg);
}

/*
 * Per-CPU timer ticks, so the heartbeat can say *which* CPUs were still alive
 * between two beats.  Called from update_process_times(); one increment, no
 * lock, no print.
 */
static DEFINE_PER_CPU(u32, alioth_ticks);

void alioth_tick(void)
{
	this_cpu_inc(alioth_ticks);
}

/*
 * Replay the write ladder the previous boot left behind, oldest first, so the
 * next dump can say which step of which writer it died in.
 */
static void __init alioth_bbl_replay(void)
{
	struct alioth_bbl *l = (struct alioth_bbl *)
		((unsigned long)__va(ALIOTH_BB_PHYS) + ALIOTH_BBL_OFF);
	struct alioth_bbl snap;
	unsigned int i, n;

	dcache_inval_poc((unsigned long)l, (unsigned long)l + sizeof(*l));
	if (l->magic != ALIOTH_BBL_MAGIC)
		return;

	memcpy(&snap, l, sizeof(snap));
	n = snap.head;
	if (n > ALIOTH_BBL_REC)
		n = ALIOTH_BBL_REC;

	pr_info("alioth: bbl recap head=%u\n", snap.head);
	for (i = 0; i < n; i++) {
		unsigned int idx = (snap.head - n + i) % ALIOTH_BBL_REC;

		pr_info("alioth: bbl %2u tag=%u arg=%u t=%llums\n", i,
			snap.rec[idx].tag, snap.rec[idx].arg,
			(unsigned long long)snap.rec[idx].t_ms);
	}
}

/*
 * Per-CPU hang sampler and SMC breadcrumbs (notes/reset-hangdump.md 3.2).
 *
 * On this port "the log stopped" means "no CPU executed a printk", not "printk
 * broke": the 6.1 write path cannot block on a lock and this build has no
 * console (0.2, 0.3).  Three very different failures produce that signature:
 * a CPU inside EL3, a CPU spinning with interrupts off, and everybody asleep
 * with nobody left to wake them (0.4); the log cannot tell them apart.  Three
 * probes that need nothing but DDR and an IPI can:
 *
 *	R1  every 100 ms poke each online CPU with irq_work_queue_on() and wait at
 *	    most 2 ms for an ack; the CPU that stops acking is the first scene.
 *	R2  the ack runs in hard IRQ context, so get_irq_regs() holds the pc/lr/sp
 *	    of whatever that CPU was doing when it took the IPI.
 *	R3  alioth_mark() leaves {t, cpu, tag, arg} around each SMC, which turns
 *	    "probably entered EL3" into "ENTER without EXIT".
 *
 * Rules kept here, each one learned the hard way in this port:
 *	- no sleep (a thread that sleeps is never woken again), so a CNTVCT busy
 *	  wait via alioth_spin_ms();
 *	- no smp_call_function() (its csd has no timeout: one CPU that never
 *	  replies wedges the caller and every later IPI, 0.7), so irq_work, whose
 *	  queue call is non-blocking and returns false if the work is still
 *	  pending -- which is itself the "has not taken an IPI since" signal;
 *	- no trigger_all_cpu_backtrace() (a stub without an arm64 arch hook, 0.6);
 *	- no MMIO, no block device, no printk, no allocation on the sampling path;
 *	- no ktime_get() in the ack path: the timekeeper's latch read is a retry
 *	  loop that one stuck writer can spin every other CPU in, so timestamps
 *	  come from CNTVCT scaled by CNTFRQ.
 *
 * The area lives in the tail of the reserved DDR black box page (historically
 * assumed to survive a warm reset; NOT retained on this device's PMIC power-cut
 * reset).  Every field has exactly one writing CPU and
 * is cleaned by that CPU, and no struct alioth_hang_cpu entry shares a line
 * between its two writers, so a remote clean can never write back stale data.
 */
#define ALIOTH_HANG_MAGIC	0x6c706d73676e6168ULL	/* "hangsmpl" */
#define ALIOTH_HANG_VER		1U
#define ALIOTH_HANG_PERIOD_MS	100
#define ALIOTH_HANG_WAIT_MS	2
#define ALIOTH_MARK_SLOTS	8
#define ALIOTH_HANG_ANOM_MAX	16
/* Eight cores on this SoC; the cap keeps the region small even though NR_CPUS
 * is 256 here.  CPUs above it are simply not sampled. */
#if NR_CPUS > 16
#define ALIOTH_HANG_CPUS	16
#else
#define ALIOTH_HANG_CPUS	NR_CPUS
#endif

struct alioth_hang_hdr {
	u64 magic;		/* "hangsmpl", written once the area is claimed */
	u64 t_ns;		/* CNTVCT time of the last tick */
	u64 t0_ns;		/* CNTVCT time the sampler started */
	u32 ver;
	u32 ncpu;		/* online CPUs at the last tick */
	u32 seq;		/* tick counter */
	u32 miss_mask;		/* CPUs that missed the last tick */
	u32 miss_total;		/* ticks that had at least one miss */
	u32 n_anom;
	u32 pad[4];
};

/*
 * One entry per CPU, two cache lines, one writer each.  Line 1 belongs to the
 * CPU itself (its irq_work callback), line 2 to the sampler thread.
 */
struct alioth_hang_cpu {
	/* line 1: writer = this CPU, in alioth_hang_ack() */
	u32 ack;		/* acks stored so far; the sampler watches this */
	u32 pid;
	u32 preempt;		/* preempt_count() when the IPI arrived */
	u32 irqoff;		/* irqs_disabled() when the IPI arrived */
	u64 t_ns;
	u64 pc;			/* interrupted context */
	u64 lr;
	u64 sp;
	char comm[TASK_COMM_LEN];
	/* line 2: writer = alioth-hang */
	u32 miss;		/* consecutive ticks without an ack */
	u32 miss_total;
	u32 seq;		/* tick the line above belongs to */
	u32 flags;
	u8 pad[48];
};

/* 32 bytes, so a slot never straddles a cache line. */
struct alioth_mark_rec {
	u64 t_ns;
	u64 arg;
	u32 tag;
	u32 cpu;
	u32 seq;
	u32 pad;
};

enum alioth_hang_anom {
	ALIOTH_ANOM_ACK_MISS = 1,	/* CPU stopped taking IPIs */
};

/* alioth_hang_cpu::flags */
#define ALIOTH_HANG_F_QUEUE_BUSY	1U	/* previous work still pending */

struct alioth_hang_anom_rec {
	u64 t_ns;
	u64 arg;
	u32 kind;
	u32 cpu;
};

struct alioth_hang_area {
	struct alioth_hang_hdr hdr;				/* +0x0000 */
	struct alioth_hang_cpu cpu[ALIOTH_HANG_CPUS];		/* +0x0040 */
	struct alioth_mark_rec mark[ALIOTH_HANG_CPUS][ALIOTH_MARK_SLOTS];
	struct alioth_hang_anom_rec anom[ALIOTH_HANG_ANOM_MAX];
};

/* Set once the option bit and the memblock self-check both agree; the SMC
 * breadcrumbs are called from scm.c on every boot, so they must cost a load
 * and a branch when the sampler is not wanted. */
static bool alioth_mark_on;
static DEFINE_PER_CPU(u32, alioth_mark_seq);
static DEFINE_PER_CPU(struct irq_work, alioth_hang_work);

static struct alioth_hang_area *alioth_hang_area(void)
{
	return (struct alioth_hang_area *)
		((unsigned long)__va(ALIOTH_BB_PHYS) + ALIOTH_HANG_OFF);
}

/*
 * CNTVCT as ns, anchored to ktime.
 *
 * The first version converted the absolute counter value:
 *
 *	div_u64(cyc * 1000ULL, (u32)div_u64(freq, 1000))
 *
 * which is only as good as the assumption that the counter starts at zero.
 * It does not: CNTVCT_EL0 keeps counting across the bootloader's run, so
 * the absolute value carries an unknown epoch, and the dumps came out with
 * every sample stamped "t=27ms" - a number that never moved, because it
 * was the epoch and not the time.  Anchoring once against ktime_get_ns()
 * and adding the delta afterwards cannot be wrong about the epoch.
 *
 * ktime_get_ns() is only used for the anchor, which is taken in thread
 * context: the ack path must not call it (see the rules above).
 */
static u64 alioth_hang_t0_cyc;
static u64 alioth_hang_t0_ns;
static u64 alioth_hang_freq;

static void alioth_hang_time_init(void)
{
	alioth_hang_freq = read_sysreg(cntfrq_el0);
	alioth_hang_t0_cyc = read_sysreg(cntvct_el0);
	alioth_hang_t0_ns = ktime_get_ns();
}

static u64 alioth_hang_now(void)
{
	u64 cyc = read_sysreg(cntvct_el0);

	if (!alioth_hang_freq)
		return alioth_hang_t0_ns;
	return alioth_hang_t0_ns +
	       div_u64((cyc - alioth_hang_t0_cyc) * 1000ULL,
		       (u32)div_u64(alioth_hang_freq, 1000));
}

/*
 * Arm the breadcrumbs.  The region's own self-check comes first: if memblock
 * no longer has the page reserved then something else owns it and every write
 * below would corrupt live memory, so the whole feature stays off.
 */
static void __init alioth_hang_enable(void)
{
	struct alioth_hang_area *a = alioth_hang_area();

	if (!alioth_opt(ALIOTH_OPT_HANG_SAMPLE))
		return;
	if (!memblock_is_reserved(ALIOTH_BB_PHYS)) {
		pr_info("alioth: hang sampler off, 0x%lx not reserved\n",
			(unsigned long)ALIOTH_BB_PHYS);
		return;
	}

	/* Anchor the timebase BEFORE arming the breadcrumbs: alioth_mark() runs
	 * from other CPUs as soon as mark_on is set, and a mark taken before
	 * the thread used to anchor here was stamped t=0 forever. */
	alioth_hang_time_init();

	/*
	 * Replay has already copied the previous boot out, so the area is
	 * this boot's from here.  Claim it before the breadcrumbs are
	 * armed (they may fire from another CPU any moment), and write
	 * magic last: "magic but seq 0" then reads as "armed, but the
	 * sampler never got a tick in".
	 */
	memset(a, 0, sizeof(*a));
	a->hdr.ver = ALIOTH_HANG_VER;
	a->hdr.t0_ns = alioth_hang_now();
	dsb(sy);
	a->hdr.magic = ALIOTH_HANG_MAGIC;
	dsb(sy);
	dcache_clean_poc((unsigned long)a,
			  (unsigned long)a + sizeof(a->hdr));

	WRITE_ONCE(alioth_mark_on, true);
	pr_info("alioth: hang sampler armed, samples at 0x%lx+0x%lx\n",
		(unsigned long)ALIOTH_BB_PHYS, (unsigned long)ALIOTH_HANG_OFF);
}

/*
 * Breadcrumb for one key point.  Called from drivers/soc/qcom/scm.c on both
 * sides of the "smc #0", i.e. from a context where C is allowed but anything
 * that can sleep, allocate, take a lock or print is not -- so this does none of
 * those, and only cleans the one line it dirtied.
 */
void alioth_mark(u32 tag, u64 arg)
{
	struct alioth_hang_area *a;
	struct alioth_mark_rec *m;
	unsigned long start, end, cpu;
	u32 n;

	if (!READ_ONCE(alioth_mark_on))
		return;

	preempt_disable();
	cpu = smp_processor_id();
	if (unlikely(cpu >= ALIOTH_HANG_CPUS)) {
		preempt_enable();
		return;
	}
	n = __this_cpu_read(alioth_mark_seq);
	__this_cpu_write(alioth_mark_seq, n + 1);
	preempt_enable();

	a = alioth_hang_area();
	m = &a->mark[cpu][n & (ALIOTH_MARK_SLOTS - 1)];
	m->t_ns = alioth_hang_now();
	m->arg = arg;
	m->tag = tag;
	m->cpu = (u32)cpu;
	m->seq = n;
	dsb(sy);
	start = (unsigned long)m & ~(unsigned long)(L1_CACHE_BYTES - 1);
	end = ALIGN((unsigned long)m + sizeof(*m), L1_CACHE_BYTES);
	dcache_clean_poc(start, end);
}

/* Runs on the poked CPU, in hard IRQ context, from the IPI the queue sent. */
static void alioth_hang_ack(struct irq_work *work)
{
	struct alioth_hang_area *a = alioth_hang_area();
	struct pt_regs *regs = get_irq_regs();
	struct task_struct *p = current;
	struct alioth_hang_cpu *c;
	unsigned long cpu = smp_processor_id();

	if (unlikely(cpu >= ALIOTH_HANG_CPUS))
		return;
	c = &a->cpu[cpu];

	if (regs) {
		c->pc = regs->pc;
		c->lr = regs->regs[30];
		c->sp = regs->sp;
	}
	c->pid = (u32)p->pid;
	c->preempt = (u32)preempt_count();
	c->irqoff = irqs_disabled() ? 1U : 0U;
	memcpy(c->comm, p->comm, TASK_COMM_LEN);
	c->t_ns = alioth_hang_now();
	if (c->ack != U32_MAX)
		c->ack++;
	dsb(sy);
	/* Line 1 only: no other CPU ever writes it. */
	dcache_clean_poc((unsigned long)c, (unsigned long)c + L1_CACHE_BYTES);
}

/* First 16 anomalies of the boot; the first one is the interesting one. */
static void alioth_hang_anom(u32 kind, unsigned int cpu, u64 arg)
{
	struct alioth_hang_area *a = alioth_hang_area();
	struct alioth_hang_anom_rec *e;
	unsigned long start, end;
	unsigned int n = a->hdr.n_anom;

	if (n >= ALIOTH_HANG_ANOM_MAX)
		return;
	e = &a->anom[n];
	e->t_ns = alioth_hang_now();
	e->arg = arg;
	e->kind = kind;
	e->cpu = cpu;
	WRITE_ONCE(a->hdr.n_anom, n + 1);
	dsb(sy);
	start = (unsigned long)e & ~(unsigned long)(L1_CACHE_BYTES - 1);
	end = ALIGN((unsigned long)e + sizeof(*e), L1_CACHE_BYTES);
	dcache_clean_poc(start, end);
}

/*
 * Publish one round of hang samples to the minidump partition.
 *
 * The samples themselves live in DDR, which this machine's reset takes with
 * it: the black box boot counter reads 1 on every boot, so nothing in DDR
 * survives to be read by the next boot.  The partition does survive, so the
 * last rounds are copied there as plain text, one 4 KiB slot each, rotating.
 * A dump then says where every CPU was in the last second before the
 * machine stopped -- which is the one thing the kmsg window cannot say,
 * because the thread that writes it dies with the machine.
 */
#define ALIOTH_HANGP_SLOTS	8
#define ALIOTH_HANGP_OFF	(ALIOTH_TAIL_OFF + \
				 ALIOTH_TAIL_SLOTS * ALIOTH_BLOCK_SIZE)

/*
 * The last SMC each CPU called, from the per-CPU breadcrumb ring in the hang
 * area.  A CPU whose newest breadcrumb is an ENTER without a matching EXIT
 * went into EL3 and did not come back -- the signature of the old "smc
 * 0x72000101 enter, no exit" dumps, and the only per-CPU proof that a hang
 * was in the secure world rather than in a driver.
 */
static void alioth_hang_publish_marks(const struct alioth_hang_area *a,
				      char *rec, size_t size, unsigned int *len)
{
	unsigned int cpu, j;

	for (cpu = 0; cpu < ALIOTH_HANG_CPUS && *len + 128 < size; cpu++) {
		const struct alioth_mark_rec *ring = a->mark[cpu];
		const struct alioth_mark_rec *last = NULL;

		for (j = 0; j < ALIOTH_MARK_SLOTS; j++) {
			if (!ring[j].tag)
				continue;
			if (!last || ring[j].seq > last->seq)
				last = &ring[j];
		}
		if (!last)
			continue;

		*len += scnprintf(rec + *len, size - *len,
				   "mark cpu=%u tag=%u arg=%#llx t=%llums%s\n",
				   cpu, last->tag,
				   (unsigned long long)last->arg,
				   (unsigned long long)
				   div_u64(last->t_ns, 1000000),
				   (last->tag == ALIOTH_MARK_SMC_ENTER ||
				    last->tag == ALIOTH_MARK_TA_ENTER) ?
				   " OPEN" : "");
	}
}

static void alioth_hang_publish(const struct alioth_hang_area *a, u32 seq,
				 u32 miss_mask)
{
	/* Static: this runs from a kthread whose frame is already deep, and
	 * 4 KiB there trips -Wframe-larger-than. */
	static char rec[ALIOTH_BLOCK_SIZE];
	char hdr[192];
	u8 crc_in[28];
	unsigned int cpu, len = 0, hlen, body_cap;
	u32 crc;
	u32 gen = READ_ONCE(alioth_boot_gen);
	u64 t_ms = div_u64(a->hdr.t_ns, 1000000);
	u32 slot;

	/* The hang slots are part of the full layout: on the degraded 16 MiB
	 * fallback they do not exist, so do not even build a record for them. */
	if (!READ_ONCE(alioth_dump_layout_ok))
		return;

	/* Every round starts from zeroed bytes: a shorter record must not
	 * inherit the previous round's tail. */
	memset(rec, 0, sizeof(rec));
	body_cap = sizeof(rec) - sizeof(hdr);

	for (cpu = 0; cpu < ALIOTH_HANG_CPUS && len + 256 < body_cap; cpu++) {
		const struct alioth_hang_cpu *c = &a->cpu[cpu];
		char comm[TASK_COMM_LEN];

		if (!c->ack && !c->miss)
			continue;
		memcpy(comm, c->comm, TASK_COMM_LEN);
		comm[TASK_COMM_LEN - 1] = '\0';
		len += scnprintf(rec + len, body_cap - len,
				 "cpu%u ack=%u pc=%px sp=%px comm=%s preempt=%u irqoff=%d miss=%u lr=%px\n",
				 cpu, c->ack, (void *)(unsigned long)c->pc,
				 (void *)(unsigned long)c->sp, comm,
				 c->preempt, (int)c->irqoff, c->miss,
				 (void *)(unsigned long)c->lr);
	}

	slot = seq % ALIOTH_HANGP_SLOTS;
	/*
	 * The marks go after the per-CPU lines, so the helper has to see the
	 * start of the record and the length it has written so far.  Passing
	 * the already offset pointer used to write the marks at twice the
	 * offset, which is visible in the dumps as garbage between the last
	 * cpu line and the first mark ("...b310 mark cpu=3 tag=2 amamamark...").
	 */
	alioth_hang_publish_marks(a, rec, body_cap, &len);
	/* Generation AND the whole header are part of the checksum: changing
	 * seq/t/miss/cpus/len/gen alone must invalidate the record. */
	put_unaligned_le32(gen, crc_in + 0);
	put_unaligned_le32(seq, crc_in + 4);
	put_unaligned_le64(t_ms, crc_in + 8);
	put_unaligned_le32(miss_mask, crc_in + 16);
	put_unaligned_le32(a->hdr.ncpu, crc_in + 20);
	put_unaligned_le32(len, crc_in + 24);
	crc = crc32_le(~0U, crc_in, sizeof(crc_in));
	crc = crc32_le(crc, rec, len) ^ ~0U;
	hlen = scnprintf(hdr, sizeof(hdr),
			 "==== hang v2 t=%llums seq=%u boot=%08x miss=0x%x cpus=%u len=%u crc=%08x ====\n",
			 (unsigned long long)t_ms,
			 seq, gen, miss_mask,
			 a->hdr.ncpu, len, crc);
	if (hlen + len > sizeof(rec))
		return;
	memmove(rec + hlen, rec, len);
	memcpy(rec, hdr, hlen);
	len += hlen;
	memset(rec + len, 0, sizeof(rec) - len);
	alioth_submit_block(ALIOTH_HANGP_OFF +
			    (loff_t)slot * ALIOTH_BLOCK_SIZE, rec);
}

/*
 * CPU0's GICv3 redistributor, read from another CPU (ALIOTH_OPT_GICR_READ).
 *
 * The hang sampler has just seen CPU0 stop taking IPIs; these four reads say
 * whether the interrupt controller is still presenting work to it:
 *
 *   GICR_WAKER      (RD_base + 0x0014)  ProcessorSleep/ChildrenAsleep
 *   GICR_ISENABLER0 (SGI_base + 0x0100) which SGIs/PPIs are enabled
 *   GICR_ISPENDR0   (SGI_base + 0x0200) which are pending right now
 *   GICR_ICACTIVER0 (SGI_base + 0x0380) 1 = inactive, 0 = active (acked,
 *                                       EOI not done yet)
 *
 * SGI_base is RD_base + 0x10000 (see gic_data_rdist_sgi_base()), and the DT
 * gives CPU0's RD_base as 0x17a60000 with a 0x20000 stride (kona.dtsi).
 * Steady state on this tree: WAKER = 0x00000000, ISENABLER0 = 0x080000ff
 * (SGIs 0..7 from gic_smp_init() plus PPI 11 = hwirq 16 + 11 = 27, the
 * virtual arch timer: the DT timer interrupts are PPI 13/14/11/12 and
 * arch_timer_select_ppi() picks ARCH_TIMER_VIRT_PPI when there is no EL2;
 * the boot banner says "virt/virt").  So the timer bit is bit27, not bit30.
 * Reading another CPU's redistributor is legal, but a sleeping/off one may
 * read back as zero; record the value, do not assume the expected one.
 *
 * Only the hang kthread calls this (process context), so ioremap() is fine;
 * the mapping is made lazily, and a failure is reported once and given up.
 */
#define ALIOTH_GICR0_PHYS		0x17a60000UL
#define ALIOTH_GICR0_MAP_LEN		0x20000UL	/* RD_base + SGI_base */
#define ALIOTH_GICR0_WAKER_OFF		0x0014
#define ALIOTH_GICR0_SGI_BASE		0x10000
#define ALIOTH_GICR0_ISENABLER0_OFF	0x0100
#define ALIOTH_GICR0_ISPENDR0_OFF	0x0200
#define ALIOTH_GICR0_ICACTIVER0_OFF	0x0380
#define ALIOTH_GICR0_MAX_PRINTS		24

static void __iomem *alioth_gicr0_va;
static bool alioth_gicr0_done;
static unsigned int alioth_gicr0_prints;

static u32 alioth_boot_ms(void);	/* defined further down */

static void alioth_gicr0_probe(u32 seq)
{
	u32 waker, isen, ispend, iact;

	if (alioth_gicr0_done)
		return;
	/* First miss at once, then one sample every 500 ms: the freeze window
	 * is a few seconds wide and the 8 KiB text tail is precious. */
	if (alioth_gicr0_prints && (seq % 5) != 0)
		return;
	if (alioth_gicr0_prints >= ALIOTH_GICR0_MAX_PRINTS)
		return;
	if (!alioth_gicr0_va) {
		alioth_gicr0_va = ioremap(ALIOTH_GICR0_PHYS,
					  ALIOTH_GICR0_MAP_LEN);
		if (!alioth_gicr0_va) {
			alioth_gicr0_done = true;
			pr_err("alioth: gicr0 ioremap failed, giving up\n");
			return;
		}
	}

	waker = readl_relaxed(alioth_gicr0_va + ALIOTH_GICR0_WAKER_OFF);
	isen = readl_relaxed(alioth_gicr0_va + ALIOTH_GICR0_SGI_BASE +
			     ALIOTH_GICR0_ISENABLER0_OFF);
	ispend = readl_relaxed(alioth_gicr0_va + ALIOTH_GICR0_SGI_BASE +
			       ALIOTH_GICR0_ISPENDR0_OFF);
	iact = readl_relaxed(alioth_gicr0_va + ALIOTH_GICR0_SGI_BASE +
			     ALIOTH_GICR0_ICACTIVER0_OFF);
	alioth_gicr0_prints++;
	pr_err("alioth: gicr0 waker=%08x isen=%08x ispend=%08x iact=%08x t=%ums\n",
	       waker, isen, ispend, iact, alioth_boot_ms());
}

/*
 * CPU0 IPI ping (opt bit14, one shot).
 *
 * The GICR reads above say what the interrupt controller is presenting to
 * CPU0; they cannot say whether CPU0 would take an interrupt that reaches
 * it.  Send one asynchronous IPI to CPU0 and watch a flag the callback sets:
 * an ack means CPU0 still takes interrupts, so a freeze with pending timer
 * work is in the timer/clock or delivery path (or CPU0 was in WFI and this
 * IPI woke it); no ack after 200 ms means CPU0 is not taking IPIs at all
 * (IRQ-off spin or a dead core).  Read together with gicr0 ispend/isen.
 *
 * This must be one-shot.  smp_call_function_single(wait=0) queues the
 * caller's per-CPU csd_data and returns; if CPU0 never executes it, that
 * CSD stays queued and every later wait=0 call on the same CPU spins in
 * csd_lock() -- so never call this from a normal path, only from the hang
 * kthread once CPU0 has missed two consecutive beats.
 *
 * The poll is non-blocking: it rides the 100 ms sampler beat and expires at
 * a 200 ms deadline (alioth_boot_ms(), jiffies based), so the sampler
 * neither sleeps (a sleeping thread is never woken on this port) nor adds
 * a long udelay/busy wait.  t= uses alioth_boot_ms() like gicr0/ctx;
 * silent= is CNTVCT-derived time since CPU0's last ack (alioth_hang_now()
 * minus cpu[0].t_ns), i.e. how long CPU0 has been silent at report time.
 */
#define ALIOTH_IPI0_TIMEOUT_MS	200

static atomic_t alioth_ipi0_acked = ATOMIC_INIT(0);
static bool alioth_ipi0_tried;
static bool alioth_ipi0_pending;
static u32 alioth_ipi0_sent_ms;
static u32 alioth_ipi0_deadline_ms;
static u64 alioth_ipi0_sent_cyc;

static void alioth_ipi0_fn(void *unused)
{
	atomic_set(&alioth_ipi0_acked, 1);
}

static u32 alioth_ipi0_silent_ms(void)
{
	struct alioth_hang_area *a = alioth_hang_area();
	u64 last = READ_ONCE(a->cpu[0].t_ns);
	u64 now;

	if (!last)
		return 0;
	now = alioth_hang_now();
	if (now <= last)
		return 0;
	return (u32)div_u64(now - last, 1000000ULL);
}

static void alioth_ipi0_report(int err, bool acked, bool timeout, u32 miss)
{
	u32 now = alioth_boot_ms();
	u64 cyc = read_sysreg(cntvct_el0) - alioth_ipi0_sent_cyc;

	pr_err("alioth: ipi0 sent=%d err=%d acked=%d timeout=%d wait=%ums silent=%ums cntvct_delta=%llu miss=%u t=%ums\n",
	       err == 0, err, acked, timeout, now - alioth_ipi0_sent_ms,
	       alioth_ipi0_silent_ms(), (unsigned long long)cyc, miss, now);
}

static void alioth_ipi0_send(u32 miss)
{
	int ret;

	if (alioth_ipi0_tried)
		return;
	alioth_ipi0_tried = true;
	atomic_set(&alioth_ipi0_acked, 0);
	alioth_ipi0_sent_ms = alioth_boot_ms();
	alioth_ipi0_deadline_ms = alioth_ipi0_sent_ms + ALIOTH_IPI0_TIMEOUT_MS;
	alioth_ipi0_sent_cyc = read_sysreg(cntvct_el0);

	/* wait=0: never block the sampler on a CPU that may not take it. */
	ret = smp_call_function_single(0, alioth_ipi0_fn, NULL, 0);
	if (ret) {
		alioth_ipi0_report(ret, false, false, miss);
		return;
	}
	alioth_ipi0_pending = true;
}

static void alioth_ipi0_poll(u32 miss)
{
	bool acked;

	if (!alioth_ipi0_pending)
		return;
	acked = atomic_read(&alioth_ipi0_acked) != 0;
	if (!acked &&
	    (s32)(alioth_boot_ms() - alioth_ipi0_deadline_ms) < 0)
		return;
	alioth_ipi0_pending = false;
	alioth_ipi0_report(0, acked, !acked, miss);
}

static int alioth_hang_thread(void *unused)
{
	struct alioth_hang_area *a = alioth_hang_area();
	u32 prev[ALIOTH_HANG_CPUS];
	unsigned int cpu;
	u32 seq = 0;

	/* alioth_hang_enable() claimed the area; only the work list is
	 * this thread's business. */
	for_each_possible_cpu(cpu)
		init_irq_work(&per_cpu(alioth_hang_work, cpu), alioth_hang_ack);

	for (;;) {
		u32 miss_mask = 0;

		seq++;
		for_each_online_cpu(cpu) {
			if (cpu >= ALIOTH_HANG_CPUS)
				continue;
			prev[cpu] = READ_ONCE(a->cpu[cpu].ack);
			/* Non-blocking.  false means this CPU still has the
			 * previous tick's work pending, i.e. it has taken no
			 * IPI since then. */
			a->cpu[cpu].flags =
				irq_work_queue_on(&per_cpu(alioth_hang_work, cpu),
						  cpu) ? 0 : ALIOTH_HANG_F_QUEUE_BUSY;
		}

		alioth_spin_ms(ALIOTH_HANG_WAIT_MS);

		for_each_online_cpu(cpu) {
			struct alioth_hang_cpu *c;
			unsigned long line;

			if (cpu >= ALIOTH_HANG_CPUS)
				continue;
			c = &a->cpu[cpu];
			if (READ_ONCE(c->ack) == prev[cpu]) {
				miss_mask |= (u32)BIT(cpu);
				if (!c->miss)
					alioth_hang_anom(ALIOTH_ANOM_ACK_MISS,
							 cpu, seq);
				if (c->miss != U32_MAX)
					c->miss++;
				if (c->miss_total != U32_MAX)
					c->miss_total++;
			} else {
				c->miss = 0;
			}
			c->seq = seq;
			dsb(sy);
			line = (unsigned long)&c->miss;
			line &= ~(unsigned long)(L1_CACHE_BYTES - 1);
			dcache_clean_poc(line, line + L1_CACHE_BYTES);
		}

		/* CPU0 has stopped acknowledging IPIs: sample its redistributor
		 * (opt bit 14) while the hang thread is still alive.  Only this
		 * thread touches the mapping, so no lock is needed.  A miss that
		 * clears (CPU0 answered again) restarts the print budget, so a
		 * transient early miss cannot eat the 24 lines the real freeze
		 * needs. */
		if (alioth_opt(ALIOTH_OPT_GICR_READ)) {
			if (miss_mask & BIT(0)) {
				u32 miss0;

				alioth_gicr0_probe(seq);
				/* One-shot IPI ping after two consecutive
				 * missed beats (~200 ms): a single transient
				 * miss must not consume the CSD slot. */
				miss0 = READ_ONCE(a->cpu[0].miss);
				if (miss0 >= 2)
					alioth_ipi0_send(miss0);
			} else {
				alioth_gicr0_prints = 0;
			}
		}

		a->hdr.seq = seq;
		a->hdr.miss_mask = miss_mask;
		a->hdr.ncpu = num_online_cpus();
		/* Wall clock, not the counter: this thread may call
		 * ktime_get_ns(), and the value has to line up with the
		 * timestamps in the log and on the write ladder. */
		a->hdr.t_ns = ktime_get_ns();
		if (miss_mask && a->hdr.miss_total != U32_MAX)
			a->hdr.miss_total++;
		dsb(sy);
		dcache_clean_poc((unsigned long)a, (unsigned long)a + sizeof(a->hdr));
		/* Cross-reset breadcrumb from this thread, independent of the
		 * heartbeat and of partition writes: if both of those stop at
		 * ~31 s, this still shows whether the sampler kept ticking
		 * and whether CPUs kept taking IPIs until PS_HOLD. */
		/* Hang period is 100 ms.  Refresh the merged SDAM record at
		 * 500 ms (was 1 s) to narrow the blind window before
		 * PS_HOLD.  It carries the SMC in-flight and the exec
		 * milestone as well as the sampler's own progress: it is
		 * written by this thread, which outlives the heartbeat by
		 * ~1.4 s, so the last record is as late as the sampler gets. */
		if ((seq % 5) == 0) {
			alioth_sdam_put_merged(seq, miss_mask, a->hdr.ncpu);
			alioth_sdam_put_ctx();
		}

		/*
		 * Publish the round to the minidump partition.  The samples in
		 * DDR are gone after the reset (measured: the black box boot
		 * counter reads 1 on every boot), but the partition is not, so
		 * this is the only copy that survives to tell us where each
		 * CPU was when the machine stopped.
		 */
		alioth_hang_publish(a, seq, miss_mask);

		/* Report the one-shot CPU0 IPI ping (opt bit14) as soon as
		 * the ack is visible, or at its 200 ms deadline.  The send
		 * happened above; the first poll here is a few ms later (after
		 * the partition write) and later polls ride the 100 ms beat. */
		alioth_ipi0_poll(READ_ONCE(a->cpu[0].miss));

		alioth_spin_ms(ALIOTH_HANG_PERIOD_MS);
	}

	return 0;
}

/*
 * Replay the previous boot's samples.  Runs at core_initcall, i.e. long before
 * anything could have touched the area this boot, and before the sampler thread
 * zeroes it.
 */
static void __init alioth_hang_replay(void)
{
	struct alioth_hang_area *a = alioth_hang_area();
	struct alioth_hang_hdr *h = &a->hdr;
	unsigned int cpu, i, shown = 0;

	BUILD_BUG_ON(sizeof(struct alioth_hang_hdr) != 64);
	BUILD_BUG_ON(sizeof(struct alioth_hang_cpu) != 128);
	BUILD_BUG_ON(sizeof(struct alioth_mark_rec) != 32);
	BUILD_BUG_ON(offsetof(struct alioth_hang_cpu, miss) != L1_CACHE_BYTES);
	BUILD_BUG_ON(sizeof(struct alioth_hang_area) >
		     (ALIOTH_BBL_OFF - ALIOTH_HANG_OFF));

	/* The previous boot's lines may still sit in cache: read DDR. */
	dcache_inval_poc((unsigned long)a, (unsigned long)a + sizeof(*a));

	if (h->magic != ALIOTH_HANG_MAGIC) {
		pr_info("alioth: no hang samples (magic %016llx)\n",
			(unsigned long long)h->magic);
		return;
	}
	if (h->ver != ALIOTH_HANG_VER) {
		pr_info("alioth: hang samples v%u want v%u, ignored\n",
			h->ver, ALIOTH_HANG_VER);
		return;
	}

	pr_info("alioth: hang recap seq=%u ncpu=%u t=%llums miss_ticks=%u last_miss=0x%x\n",
		h->seq, h->ncpu, (unsigned long long)div_u64(h->t_ns, 1000000),
		h->miss_total, h->miss_mask);

	for (i = 0; i < h->n_anom && i < ALIOTH_HANG_ANOM_MAX; i++)
		pr_info("alioth: hang first kind=%u cpu=%u t=%llums arg=%llu\n",
			a->anom[i].kind, a->anom[i].cpu,
			(unsigned long long)div_u64(a->anom[i].t_ns, 1000000),
			(unsigned long long)a->anom[i].arg);

	/* One line per CPU: H1 (who stopped acking) and H2 (where it was). */
	for (cpu = 0; cpu < ALIOTH_HANG_CPUS; cpu++) {
		struct alioth_hang_cpu *c = &a->cpu[cpu];
		char comm[TASK_COMM_LEN];

		if (!c->ack && !c->miss)
			continue;
		memcpy(comm, c->comm, TASK_COMM_LEN);
		comm[TASK_COMM_LEN - 1] = '\0';
		pr_info("alioth: hang cpu=%d ack=%u/seq=%u pc=%pS sp=%px comm=%s preempt=%u irqoff=%d miss=%u lr=%pS flags=%u\n",
			(int)cpu, c->ack, c->seq, (void *)(unsigned long)c->pc,
			(void *)(unsigned long)c->sp, comm, c->preempt,
			(int)c->irqoff, c->miss, (void *)(unsigned long)c->lr,
			c->flags);
	}

	/* Breadcrumbs, oldest first per CPU.  An unmatched ENTER at the end is
	 * the proof that the CPU went into EL3 and did not come back (H3). */
	for (cpu = 0; cpu < ALIOTH_HANG_CPUS; cpu++) {
		struct alioth_mark_rec *ring = a->mark[cpu];
		struct alioth_mark_rec sorted[ALIOTH_MARK_SLOTS];
		unsigned int n = 0, j, k;

		for (j = 0; j < ALIOTH_MARK_SLOTS; j++) {
			if (!ring[j].tag)
				continue;
			k = n++;
			while (k && sorted[k - 1].t_ns > ring[j].t_ns) {
				sorted[k] = sorted[k - 1];
				k--;
			}
			sorted[k] = ring[j];
		}
		for (j = 0; j < n && shown < 32; j++, shown++)
			pr_info("alioth: mark cpu=%u tag=%u arg=%llx t=%llums\n",
				sorted[j].cpu, sorted[j].tag,
				(unsigned long long)sorted[j].arg,
				(unsigned long long)div_u64(sorted[j].t_ns, 1000000));
		if (n && (sorted[n - 1].tag == ALIOTH_MARK_SMC_ENTER ||
			  sorted[n - 1].tag == ALIOTH_MARK_TA_ENTER))
			pr_info("alioth: mark open cpu=%u tag=%u arg=%llx\n",
				sorted[n - 1].cpu, sorted[n - 1].tag,
				(unsigned long long)sorted[n - 1].arg);
	}
}

static int alioth_bb_thread(void *unused)
{
	unsigned long start = (unsigned long)__va(ALIOTH_BB_PHYS);
	struct alioth_bb_hdr *h = (struct alioth_bb_hdr *)start;
	char *text = (char *)start + ALIOTH_BB_HDR;
	struct kmsg_dump_iter iter;
	size_t len;
	u32 seq = 0;

	for (;;) {
		kmsg_dump_rewind(&iter);
		len = 0;
		/* Fills the buffer with the youngest records that fit. */
		kmsg_dump_get_buffer(&iter, true, text, ALIOTH_BB_TEXT, &len);

		h->len = len;
		h->seq = ++seq;
		/* Seconds since boot.  jiffies starts at INITIAL_JIFFIES (negative),
		 * which printed as a huge number, so use the monotonic clock. */
		h->stamp = (u32)ktime_get_seconds();
		dsb(sy);
		h->magic = ALIOTH_BB_MAGIC;
		dsb(sy);

		dcache_clean_inval_poc(start, start + ALIOTH_BB_HDR + len);
		alioth_bbl(ALIOTH_BBL_BB_STORE, len);
		/*
		 * Busy-wait, not msleep(): on this port a thread that sleeps is
		 * not woken again (see the note at the loop dump gate), so the
		 * msleep(200) that used to sit here meant this writer most
		 * likely wrote once and then slept for the rest of the boot --
		 * which is why the black box has never been useful.
		 */
		alioth_spin_ms(200);
	}

	return 0;
}

/*
 * Store one buffer (header + newest log) into the reserved DDR page.  Safe to
 * call from the panic path: it only memcpy()s and cleans the cache, no
 * kmsg_dump re-entrancy.  The next boot's alioth_bb_take() picks it up and
 * gate 69 replays it on a (display-less) screen.
 */
static void alioth_bb_store(const char *buf, size_t len)
{
	unsigned long start = (unsigned long)__va(ALIOTH_BB_PHYS);
	struct alioth_bb_hdr *h = (struct alioth_bb_hdr *)start;
	char *text = (char *)start + ALIOTH_BB_HDR;

	if (len > ALIOTH_BB_TEXT)
		len = ALIOTH_BB_TEXT;

	h->len = len;
	h->seq++;
	h->stamp = (u32)ktime_get_seconds();
	memcpy(text, buf, len);
	dsb(sy);
	h->magic = ALIOTH_BB_MAGIC;
	dsb(sy);
	dcache_clean_inval_poc(start, start + ALIOTH_BB_HDR + len);
}

/*
 * Gate 60: what is actually in the reserved page.
 *
 * A replay that finds nothing cannot tell "the writer never ran" from "DDR did
 * not survive the reset", and a power-key reset may well be a cold one.  Show
 * the header the previous boot left (snap), the header that is there now
 * (live), whether memblock still has the range reserved, and whether a store
 * followed by a cache clean reads back in this boot.
 */
static void alioth_bb_diag(void)
{
	unsigned long start = (unsigned long)__va(ALIOTH_BB_PHYS);
	struct alioth_bb_hdr *live = (struct alioth_bb_hdr *)start;
	struct alioth_bb_hdr *snap = (struct alioth_bb_hdr *)alioth_bb_snap;
	volatile u32 *probe = (volatile u32 *)(start + ALIOTH_BB_BYTES - 4);
	char line[ALIOTH_COLS + 1];
	unsigned int row = 1;
	u32 got;
	bool ok;

	dcache_inval_poc(start, start + ALIOTH_BB_BYTES);

	alioth_screen_fill(ALIOTH_COLOR_BG);
	alioth_text("black box diagnostic", 0, row++, ALIOTH_COLOR_FG);

	snprintf(line, sizeof(line), "snap magic=%08x len=%u seq=%u t=%us",
		 snap->magic, snap->len, snap->seq, snap->stamp);
	alioth_text(line, 0, row++, ALIOTH_COLOR_FG);

	snprintf(line, sizeof(line), "live magic=%08x len=%u seq=%u t=%us",
		 live->magic, live->len, live->seq, live->stamp);
	alioth_text(line, 0, row++, ALIOTH_COLOR_FG);

	snprintf(line, sizeof(line), "now=%us paint=%u", (unsigned int)ktime_get_seconds(),
		 ++alioth_paint_count);
	alioth_text(line, 0, row++, ALIOTH_COLOR_FG);

	snprintf(line, sizeof(line), "reserved=%d snap_len=%u",
		 memblock_is_reserved(ALIOTH_BB_PHYS) ? 1 : 0,
		 (unsigned int)alioth_bb_snap_len);
	alioth_text(line, 0, row++, ALIOTH_COLOR_DIM);

	*probe = 0xa5a5c3c3;
	dsb(sy);
	dcache_clean_inval_poc((unsigned long)probe, (unsigned long)probe + 4);
	dcache_inval_poc((unsigned long)probe, (unsigned long)probe + 4);
	got = *probe;
	ok = got == 0xa5a5c3c3;

	snprintf(line, sizeof(line), "selftest %08x %s", got, ok ? "ok" : "FAIL");
	alioth_text(line, 0, row++, ok ? ALIOTH_COLOR_FG : 0xffff0000);

	alioth_screen_flush();
}

static void alioth_bb_show(int gate)
{
	const char *text = alioth_bb_snap + ALIOTH_BB_HDR;
	char header[ALIOTH_COLS + 1];
	unsigned int lines, first;

	alioth_grep_init();

	if (gate == ALIOTH_BB_DIAG) {
		alioth_bb_diag();
		return;
	}

	alioth_screen_fill(ALIOTH_COLOR_BG);

	if (!alioth_bb_snap_len) {
		alioth_text("black box empty", 0, 1, ALIOTH_COLOR_FG);
		alioth_text("no valid saved log in DDR", 0, 3, ALIOTH_COLOR_DIM);
		alioth_text("gate 60 shows why", 0, 5, ALIOTH_COLOR_DIM);
		alioth_screen_flush();
		return;
	}

	lines = alioth_wrapped_lines(text, alioth_bb_snap_len);
	if (gate < ALIOTH_BB_PAGE || gate >= ALIOTH_BB_LAST) {
		first = lines > ALIOTH_ROWS ? lines - ALIOTH_ROWS : 0;
	} else {
		first = (unsigned int)(gate - ALIOTH_BB_PAGE) * ALIOTH_ROWS;
		if (first > lines)
			first = lines;
	}

	snprintf(header, sizeof(header), "bb%d %u-%u/%u seq=%u t=%us %s", gate,
		 first + 1, min(first + (unsigned int)ALIOTH_ROWS, lines), lines,
		 alioth_bb_snap_seq, alioth_bb_snap_stamp,
		 alioth_grep_active ? alioth_grep_keys : "(all)");

	alioth_text(header, 0, 0, ALIOTH_COLOR_DIM);
	alioth_render_lines(text, alioth_bb_snap_len, first, ALIOTH_ROWS);
	alioth_screen_flush();
}

/*
 * Gate 59: the same tail page, but reset through PSCI once the writer has had
 * a minute to fill the black box.  A power-key reset may be a cold one that
 * reinitialises DDR, while the resets the probe ladder proved retention with
 * were PSCI ones, so make the cycle self-driving instead of asking for a key
 * press.
 */
static int alioth_bb_loop(void *unused)
{
	ssleep(ALIOTH_BB_LOOP_DELAY);
	alioth_probe_reset();
	return 0;
}

/* Render an already collected buffer.  Used by the normal path (which owns
 * alioth_logbuf under alioth_log_lock) and by the panic callback (which owns
 * alioth_panicbuf and must not touch the normal buffer or its lock). */
static void alioth_screen_draw(int gate, const char *buf, size_t len)
{
	char header[ALIOTH_COLS + 1];
	unsigned int lines, first;

	/* Gates 58/59 show the live tail, so the 40 s refresh thread passes their
	 * number here; anything below the card gate means "tail page". */
	if (gate < ALIOTH_SCREEN_CARD)
		gate = ALIOTH_SCREEN_LAST;

	alioth_grep_init();

	if (gate < ALIOTH_SCREEN_CARD + 1) {
		alioth_screen_card();
		return;
	}

	lines = alioth_wrapped_lines(buf, len);
	if (gate >= ALIOTH_SCREEN_LAST) {
		first = lines > ALIOTH_ROWS ? lines - ALIOTH_ROWS : 0;
	} else {
		first = (unsigned int)(gate - ALIOTH_SCREEN_CARD - 1) * ALIOTH_ROWS;
		if (first > lines)
			first = lines;
	}

	if (alioth_grep_active)
		snprintf(header, sizeof(header), "g%d %u-%u/%u %.10s @%us c=%us", gate,
			 first + 1, min(first + (unsigned int)ALIOTH_ROWS, lines),
			 lines, alioth_grep_keys, (unsigned int)ktime_get_seconds(),
			 alioth_counter_sec());
	else
		snprintf(header, sizeof(header), "g%d %u-%u/%u @%us c=%us", gate,
			 first + 1, min(first + (unsigned int)ALIOTH_ROWS, lines),
			 lines, (unsigned int)ktime_get_seconds(),
			 alioth_counter_sec());

	alioth_screen_fill(ALIOTH_COLOR_BG);
	alioth_text(header, 0, 0, ALIOTH_COLOR_DIM);
	alioth_render_lines(buf, len, first, ALIOTH_ROWS);
	alioth_screen_flush();
}

static void alioth_screen_show(int gate)
{
	size_t len;

	if (gate >= ALIOTH_BB_PAGE && gate <= ALIOTH_BB_LAST) {
		alioth_bb_show(gate);
		return;
	}

	/* Gates 53/54/55/56 paint on their own; leave the panel alone. */
	if (gate == ALIOTH_STAGE_GATE || gate == ALIOTH_BLINK_GATE ||
	    gate == ALIOTH_LATE_GATE || gate == ALIOTH_CLOCK_GATE)
		return;

	mutex_lock(&alioth_log_lock);
	memcpy(alioth_logbuf, alioth_hdr, sizeof(alioth_hdr) - 1);
	len = sizeof(alioth_hdr) - 1 + alioth_collect_log();
	alioth_screen_draw(gate, alioth_logbuf, len);
	mutex_unlock(&alioth_log_lock);
}

/*
 * Gate 58: keep the live tail on the panel.
 *
 * Every earlier attempt assumed the 45 s repaint would run, and a boot that
 * stops right after late_initcall silently left the 0 s frame on screen
 * instead.  Repaint often enough early on that the frame left behind is the
 * last moment the kernel was alive, whatever second it died in.
 */
static int alioth_live_loop(void *unused)
{
	unsigned int i;

	for (i = 0; i < ALIOTH_LIVE_FAST; i++) {
		ssleep(1);
		alioth_screen_show(ALIOTH_SCREEN_LAST);
	}

	for (;;) {
		ssleep(5);
		alioth_screen_show(ALIOTH_SCREEN_LAST);
	}

	return 0;
}

/*
 * Gate 57: repaint without ever sleeping.
 *
 * Gate 58 showed that neither the 1 s thread nor the 40 s thread gets to run,
 * so something stops scheduling or the tick shortly after late_initcall.  This
 * one busy-waits on CNTVCT instead of yielding, and prints that counter next to
 * the ktime seconds, so a frame that appears proves the CPU still runs while
 * the clock kept the old value.
 */
static int alioth_busy_loop(void *unused)
{
	for (;;) {
		alioth_spin_ms(1000);
		alioth_screen_show(ALIOTH_SCREEN_LAST);
	}

	return 0;
}

/* Seconds since this boot started, straight from the architected counter. */
static unsigned int alioth_counter_sec(void)
{
	u64 freq = read_sysreg(cntfrq_el0);

	if (!freq)
		return 0;

	return (unsigned int)div_u64(read_sysreg(cntvct_el0) - alioth_counter_base,
				     freq);
}

/*
 * The page above is a snapshot taken from late_initcall.  UFS does its HCI
 * reset, link startup and LUN scan from async_schedule(), i.e. after that
 * point, so a page painted then shows "scsi host0: ufshcd" and nothing else.
 * Repaint once that work has had time to run, so the page shows its outcome.
 */
#define ALIOTH_SCREEN_DELAY	45

static int alioth_log_refresh(void *data)
{
	long gate = (long)data;
	unsigned int i;

	for (i = 0; i < ALIOTH_SCREEN_DELAY; i++)
		msleep(1000);

	alioth_screen_show((int)gate);

	return 0;
}

/*
 * Gate 88: device-tree inspector.
 *
 * Neither a successful probe nor a deferred one prints anything (dev_err_probe
 * drops -EPROBE_DEFER on purpose), so "did the overlay apply, and did the
 * driver bind?" cannot be answered from the log at all.  Walk the live device
 * tree and print every node whose path matches the alioth.grep keywords, with
 * its status, compatible and bound driver, plus where each of its supplies
 * points and whether that supplier got a driver.
 */
static const char *alioth_drv_name(struct device_node *np)
{
	struct platform_device *pdev;
	const char *name = "-";

	pdev = of_find_device_by_node(np);
	if (pdev) {
		if (pdev->dev.driver)
			name = pdev->dev.driver->name;
		platform_device_put(pdev);
	}

	return name;
}

static void alioth_dt_supplies(struct device_node *np, unsigned int *row)
{
	char line[ALIOTH_COLS + 1];
	char name[40];
	struct property *prop;

	for (prop = np->properties; prop && *row < ALIOTH_ROWS; prop = prop->next) {
		struct device_node *supplier;
		size_t len = strlen(prop->name);

		if (len < 8 || len > ARRAY_SIZE(name) - 1 ||
		    strcmp(prop->name + len - 7, "-supply"))
			continue;

		supplier = of_parse_phandle(np, prop->name, 0);
		if (!supplier)
			continue;

		strscpy(name, prop->name, sizeof(name));
		name[len - 7] = '\0';

		snprintf(line, sizeof(line), "  %s -> %s", name,
			 of_node_full_name(supplier));
		alioth_text(line, 0, (*row)++, ALIOTH_COLOR_DIM);
		snprintf(line, sizeof(line), "    drv=%s %s", alioth_drv_name(supplier),
			 of_device_is_available(supplier) ? "ok" : "disabled");
		alioth_text(line, 0, (*row)++, ALIOTH_COLOR_DIM);

		of_node_put(supplier);
	}
}

/*
 * The compatible list is NUL separated and snprintf stops at the first NUL,
 * which hides the rest; render the separators instead.
 */
static void alioth_dt_compat(struct device_node *np, char *out, size_t outlen)
{
	int len = 0;
	const char *raw = of_get_property(np, "compatible", &len);
	size_t n = 0;
	int i;

	for (i = 0; raw && i < len && n + 1 < outlen; i++)
		out[n++] = raw[i] ? raw[i] : '+';
	out[n] = '\0';
}

struct alioth_drv_match {
	struct device_node *np;
	char *out;
	size_t len;
	size_t used;
};

static int alioth_match_one(struct device_driver *drv, void *data)
{
	struct alioth_drv_match *m = data;

	if (!drv->of_match_table || !of_match_node(drv->of_match_table, m->np))
		return 0;
	if (m->used && m->used + 1 < m->len)
		m->out[m->used++] = ',';
	if (m->used + 1 < m->len)
		m->used += snprintf(m->out + m->used, m->len - m->used, "%s",
				    drv->name);
	if (m->used >= m->len)
		m->used = m->len - 1;

	return 0;
}

/* Which registered platform drivers claim this node, if any. */
static void alioth_dt_match_list(struct device_node *np, char *out, size_t len)
{
	struct alioth_drv_match m = { .np = np, .out = out, .len = len, .used = 0 };

	out[0] = '\0';
	bus_for_each_drv(&platform_bus_type, NULL, &m, alioth_match_one);
	if (!out[0])
		strscpy(out, "-", len);
}

/*
 * A device that matches a driver but is never probed is usually held back by
 * fw_devlink: the device links to suppliers that never became ready, and such
 * devices never reach the deferred list, so the log says nothing at all.
 * Print the links and their state.
 */
static void alioth_dt_links(struct platform_device *pdev, unsigned int *row)
{
	struct device_link *link;
	struct device *dev = &pdev->dev;
	char line[ALIOTH_COLS + 1];

	snprintf(line, sizeof(line), "  dev_state=%d", (int)dev->links.status);
	alioth_text(line, 0, (*row)++, ALIOTH_COLOR_DIM);

	list_for_each_entry(link, &dev->links.suppliers, c_node) {
		if (*row >= ALIOTH_ROWS)
			break;
		snprintf(line, sizeof(line), "  sup %s dl=%d",
			 dev_name(link->supplier), (int)link->status);
		alioth_text(line, 0, (*row)++, ALIOTH_COLOR_DIM);
	}
}

static void alioth_dt_node(struct device_node *np, unsigned int *row)
{
	char compat[80];
	char match[60];
	struct platform_device *pdev;
	const char *drv = "-";
	char line[ALIOTH_COLS + 1];

	/* A node with a matching compatible can still have no platform device
	 * (not populated) or no driver (not matched); say which. */
	pdev = of_find_device_by_node(np);
	if (pdev && pdev->dev.driver)
		drv = pdev->dev.driver->name;

	snprintf(line, sizeof(line), "%s", of_node_full_name(np));
	alioth_text(line, 0, (*row)++, ALIOTH_COLOR_FG);
	snprintf(line, sizeof(line), "  st=%s dev=%s drv=%s",
		 of_device_is_available(np) ? "ok" : "disabled",
		 pdev ? "yes" : "no", drv);
	alioth_text(line, 0, (*row)++, ALIOTH_COLOR_FG);

	alioth_dt_compat(np, compat, sizeof(compat));
	snprintf(line, sizeof(line), "  compat=%s", compat);
	alioth_text(line, 0, (*row)++, ALIOTH_COLOR_DIM);

	alioth_dt_match_list(np, match, sizeof(match));
	snprintf(line, sizeof(line), "  match=%s", match);
	alioth_text(line, 0, (*row)++, ALIOTH_COLOR_DIM);

	if (pdev) {
		alioth_dt_links(pdev, row);
		platform_device_put(pdev);
	}

	alioth_dt_supplies(np, row);
}

static void alioth_dt_walk(struct device_node *parent, unsigned int *row)
{
	struct device_node *child;

	for_each_child_of_node(parent, child) {
		const char *path;

		if (*row >= ALIOTH_ROWS)
			break;

		path = of_node_full_name(child);
		if (path && alioth_line_matches(path, strlen(path)))
			alioth_dt_node(child, row);
		alioth_dt_walk(child, row);
	}
}

static void alioth_screen_dt(void)
{
	char header[ALIOTH_COLS + 1];
	unsigned int row = 1;

	alioth_grep_init();
	snprintf(header, sizeof(header), "dt %.20s",
		 alioth_grep_active ? alioth_grep_keys : "(all)");

	alioth_screen_fill(ALIOTH_COLOR_BG);
	alioth_text(header, 0, 0, ALIOTH_COLOR_DIM);
	alioth_dt_walk(of_root, &row);
	alioth_screen_flush();
}

/*
 * Gate 89: platform bus inventory.  Walks the bus instead of the tree, so
 * "no such node", "node but no device" and "device but no driver" can be
 * told apart.
 */
struct alioth_dev_scan {
	unsigned int *row;
};

static int alioth_dev_show(struct device *dev, void *data)
{
	struct alioth_dev_scan *scan = data;
	char line[ALIOTH_COLS + 1];
	const char *name = dev_name(dev);

	if (*scan->row >= ALIOTH_ROWS)
		return 1;
	if (!alioth_line_matches(name, strlen(name)))
		return 0;

	snprintf(line, sizeof(line), "%s", name);
	alioth_text(line, 0, (*scan->row)++, ALIOTH_COLOR_FG);
	snprintf(line, sizeof(line), "  drv=%s",
		 dev->driver ? dev->driver->name : "-");
	alioth_text(line, 0, (*scan->row)++, ALIOTH_COLOR_DIM);

	return 0;
}

static void alioth_screen_devs(void)
{
	char header[ALIOTH_COLS + 1];
	struct alioth_dev_scan scan;
	unsigned int row = 1;

	alioth_grep_init();
	snprintf(header, sizeof(header), "devs %.20s",
		 alioth_grep_active ? alioth_grep_keys : "(all)");

	alioth_screen_fill(ALIOTH_COLOR_BG);
	alioth_text(header, 0, 0, ALIOTH_COLOR_DIM);
	scan.row = &row;
	bus_for_each_dev(&platform_bus_type, NULL, &scan, alioth_dev_show);
	alioth_screen_flush();
}

static void alioth_text_wrapped(const char *s, unsigned int *row, u32 color)
{
	char line[ALIOTH_COLS + 1];

	while (*s && *row < ALIOTH_ROWS) {
		size_t n = strlen(s);

		if (n > ALIOTH_COLS)
			n = ALIOTH_COLS;
		memcpy(line, s, n);
		line[n] = '\0';
		alioth_text(line, 0, (*row)++, color);
		s += n;
	}
}

/*
 * The reason driver core recorded for the last deferral.  Every dev_err_probe()
 * that returns -EPROBE_DEFER stores one, including the "wait for supplier"
 * message device_links_check_suppliers() produces, so an empty field means the
 * deferral came from a plain clk_get()/phy_get()/regulator_get().
 */
static void alioth_dep_reason(struct device *dev, unsigned int *row)
{
	char line[128];

	if (!dev->p || !dev->p->deferred_probe_reason)
		return;

	snprintf(line, sizeof(line), " defer: %s", dev->p->deferred_probe_reason);
	alioth_text_wrapped(line, row, ALIOTH_COLOR_FG);
}

/*
 * Supplier links that are still fwnode links have never become device links,
 * and device_links_check_suppliers() defers on them before any driver code
 * runs.  A leftover link without FWLINK_FLAG_CYCLE/IGNORE is therefore a
 * permanent -EPROBE_DEFER, which no amount of resource probing can explain.
 */
static void alioth_dep_fwnodes(struct device *dev, unsigned int *row)
{
	struct fwnode_link *link;
	char line[ALIOTH_COLS + 1];

	if (!dev->fwnode)
		return;

	list_for_each_entry(link, &dev->fwnode->suppliers, c_hook) {
		struct fwnode_handle *sup = link->supplier;
		struct device_node *np = to_of_node(sup);

		if (*row >= ALIOTH_ROWS)
			return;
		snprintf(line, sizeof(line), " fwn %s fl=%u %s%s",
			 np ? np->name : "?", link->flags,
			 !sup->dev ? "nodev:" :
			 (sup->dev->driver ? "bound:" : "nodrv:"),
			 sup->dev && sup->dev->driver ?
			 sup->dev->driver->name : "");
		alioth_text(line, 0, (*row)++, ALIOTH_COLOR_FG);
	}
}

/*
 * Gate 86: why a driver did not bind.  Ask the driver core for the reason it
 * recorded, for any supplier link that never became a device link, and for the
 * error of each resource request.  Only failures are printed: a node whose
 * dependencies are all fine shows nothing, which keeps the page readable.
 */
static unsigned int alioth_path(const char *name)
{
	struct path path;
	int ret = kern_path(name, 0, &path);

	if (ret)
		return 0;
	path_put(&path);
	return 1;
}

static bool alioth_sda15(void)
{
	return alioth_path("/dev/sda15") || alioth_path("/dev/block/sda15");
}

static void alioth_try_deps(struct platform_device *pdev, unsigned int *row)
{
	struct device *dev = &pdev->dev;
	struct property *prop;
	char line[ALIOTH_COLS + 1];
	const char *name;
	struct phy *phy;

	snprintf(line, sizeof(line), " drv=%s st=%d sda15=%s sysblk=%s",
		 dev->driver ? dev->driver->name : "-",
		 (int)dev->links.status, alioth_sda15() ? "yes" : "no",
		 alioth_path("/sys/block/sda") ? "yes" : "no");
	alioth_text(line, 0, (*row)++, ALIOTH_COLOR_FG);

	alioth_dep_reason(dev, row);
	alioth_dep_fwnodes(dev, row);

	phy = phy_get(dev, "ufsphy");
	if (IS_ERR(phy)) {
		snprintf(line, sizeof(line), " phy err=%d", (int)PTR_ERR(phy));
		alioth_text(line, 0, (*row)++, ALIOTH_COLOR_FG);
	} else {
		phy_put(dev, phy);
	}

	of_property_for_each_string(dev->of_node, "clock-names", prop, name) {
		struct clk *clk;

		if (*row >= ALIOTH_ROWS)
			return;
		clk = clk_get(dev, name);
		if (IS_ERR(clk)) {
			snprintf(line, sizeof(line), " clk %s=%d", name,
				 (int)PTR_ERR(clk));
			alioth_text(line, 0, (*row)++, ALIOTH_COLOR_FG);
		} else {
			clk_put(clk);
		}
	}

	prop = dev->of_node->properties;
	for (; prop && *row < ALIOTH_ROWS; prop = prop->next) {
		struct regulator *reg;
		char supply[40];
		size_t len = strlen(prop->name);

		if (len < 8 || len > ARRAY_SIZE(supply) - 1 ||
		    strcmp(prop->name + len - 7, "-supply"))
			continue;

		strscpy(supply, prop->name, sizeof(supply));
		supply[len - 8] = '\0';
		reg = regulator_get(dev, supply);
		if (IS_ERR(reg)) {
			snprintf(line, sizeof(line), " reg %s=%d", supply,
				 (int)PTR_ERR(reg));
			alioth_text(line, 0, (*row)++, ALIOTH_COLOR_FG);
		} else {
			regulator_put(reg);
		}
	}
}


static void alioth_dt_deps_walk(struct device_node *parent, unsigned int *row)
{
	struct device_node *child;

	for_each_child_of_node(parent, child) {
		struct platform_device *pdev;
		const char *path;

		if (*row >= ALIOTH_ROWS)
			break;

		path = of_node_full_name(child);
		if (path && alioth_line_matches(path, strlen(path))) {
			pdev = of_find_device_by_node(child);
			if (pdev) {
				char line[ALIOTH_COLS + 1];

				snprintf(line, sizeof(line), "%s", path);
				alioth_text(line, 0, (*row)++, ALIOTH_COLOR_FG);
				alioth_try_deps(pdev, row);
				platform_device_put(pdev);
			}
		}
		alioth_dt_deps_walk(child, row);
	}
}

static void alioth_screen_deps(void)
{
	char header[ALIOTH_COLS + 1];
	unsigned int row = 1;

	alioth_grep_init();
	snprintf(header, sizeof(header), "deps %.20s",
		 alioth_grep_active ? alioth_grep_keys : "(all)");

	alioth_screen_fill(ALIOTH_COLOR_BG);
	alioth_text(header, 0, 0, ALIOTH_COLOR_DIM);
	alioth_dt_deps_walk(of_root, &row);
	alioth_screen_flush();
}

/*
 * The page above is painted from late_initcall, which may run before deferred
 * probe has had its first pass, so a driver that only needs a supplier that
 * binds later still shows drv=- there.  Repaint once the same 40s the log
 * pages wait for, so the picture shows the state after every retry.
 */
static int alioth_deps_refresh(void *unused)
{
	unsigned int i;

	for (i = 0; i < ALIOTH_BOOTLOG_TIMEOUT; i++)
		msleep(1000);

	alioth_screen_deps();

	return 0;
}

/*
 * Gate 87: force a retry of the driver probe for the matching nodes.
 * Everything the device needs is ready by now, so this either binds and
 * brings UFS up, or prints the error the automatic path swallowed.
 */
static int alioth_retry_one(struct device_node *np, unsigned int *row)
{
	struct platform_device *pdev;
	char line[ALIOTH_COLS + 1];
	int ret;

	pdev = of_find_device_by_node(np);
	if (!pdev)
		return 0;

	ret = device_attach(&pdev->dev);

	snprintf(line, sizeof(line), "attach %s ret=%d drv=%s", dev_name(&pdev->dev),
		 ret, pdev->dev.driver ? pdev->dev.driver->name : "-");
	alioth_text(line, 0, (*row)++, ALIOTH_COLOR_FG);

	platform_device_put(pdev);

	return 0;
}

static void alioth_dt_retry_walk(struct device_node *parent, unsigned int *row)
{
	struct device_node *child;

	for_each_child_of_node(parent, child) {
		const char *path;

		if (*row >= ALIOTH_ROWS)
			break;
		path = of_node_full_name(child);
		if (path && alioth_line_matches(path, strlen(path)))
			alioth_retry_one(child, row);
		alioth_dt_retry_walk(child, row);
	}
}

static void alioth_screen_retry(void)
{
	char header[ALIOTH_COLS + 1];
	unsigned int row = 1;

	alioth_grep_init();
	snprintf(header, sizeof(header), "retry %.20s",
		 alioth_grep_active ? alioth_grep_keys : "(all)");

	alioth_screen_fill(ALIOTH_COLOR_BG);
	alioth_text(header, 0, 0, ALIOTH_COLOR_DIM);
	alioth_dt_retry_walk(of_root, &row);
	alioth_screen_flush();
}

/* 0 unknown, 1 /init+busybox, 2 /init only, 3 no /init at all. */
static int alioth_rootfs_state;

static bool alioth_log_contains(const char *buf, size_t len,
				const char *needle)
{
	size_t nlen = strlen(needle);
	size_t i;

	if (!len || nlen > len)
		return false;

	for (i = 0; i + nlen <= len; i++) {
		if (buf[i] == needle[0] && !memcmp(buf + i, needle, nlen))
			return true;
	}
	return false;
}

/* Top half: what the rootfs had.  Bottom half: what the panic was. */
static u32 alioth_rootfs_color(void)
{
	switch (alioth_rootfs_state) {
	case 1:  return 0xff00ff00;	/* green   */
	case 2:  return 0xff0000ff;	/* blue    */
	case 3:  return 0xffff00ff;	/* magenta */
	default: return 0xff000000;	/* black: probe never ran */
	}
}

static u32 alioth_panic_color(const char *buf, size_t len)
{
	if (alioth_log_contains(buf, len, "No working init found"))
		return 0xffffffff;	/* white  */
	if (alioth_log_contains(buf, len, "Attempted to kill init"))
		return 0xff00ffff;	/* cyan   */
	if (alioth_log_contains(buf, len, "Unable to handle kernel"))
		return 0xffffff00;	/* yellow */
	if (alioth_log_contains(buf, len, "Initramfs unpacking failed"))
		return 0xff808080;	/* grey   */

	return 0xffff0000;		/* red: unrecognised panic */
}

/*
 * Panic path.  It must not wait on a normal writer's lock or on block I/O:
 * collect into the private panic buffer, preserve that in the DDR black box,
 * and only repaint the panel or splash memory.  Persisting to the partition
 * is deliberately left to the normal-path writers before the panic.
 */
/* The two arm64 nmi_panic() paths (SError and stack overflow) both reach
 * panic() through nmi_panic(), so the caller of panic() is always
 * nmi_panic; the message printed just before it is what tells them apart.
 * Return a small code for the SDAM record. */
static u8 alioth_panic_kind(const char *buf, size_t len)
{
	if (alioth_log_contains(buf, len, "SError Interrupt on CPU") ||
	    alioth_log_contains(buf, len, "Asynchronous SError Interrupt"))
		return 1;
	if (alioth_log_contains(buf, len, "Insufficient stack space") ||
	    alioth_log_contains(buf, len, "kernel stack overflow"))
		return 2;
	if (alioth_log_contains(buf, len, "Hard LOCKUP"))
		return 3;
	return 0;
}

/* ESR/FAR captured directly in arm64_serror_panic() before the machine
 * stops.  Text parsing of the panic log proved unreliable (the panic
 * text never reaches the partition), so the arch hook is the source of
 * truth.  Written once by the faulting CPU, read by the panic dumper. */
static u64 alioth_serror_esr;
static u64 alioth_serror_far;
static u64 alioth_serror_pc;
static u8  alioth_serror_cpu;
static bool alioth_serror_seen;
/* RAS nodes sampled in the SError handler, written to SDAM 0x9c by the
 * panic dumper.  Kept separate from the ESR/FAR globals: the RAS probe is
 * best-effort and a zero rec means "no valid nodes". */
static struct alioth_ras_rec alioth_ras_snapshot;

void alioth_ras_note(const struct alioth_ras_rec *rec)
{
	alioth_ras_snapshot = *rec;
}

void alioth_serror_note(unsigned long esr, unsigned long far,
			unsigned long pc, unsigned long cpu, const char *comm)
{
	WRITE_ONCE(alioth_serror_esr, esr);
	WRITE_ONCE(alioth_serror_far, far);
	WRITE_ONCE(alioth_serror_pc, pc);
	WRITE_ONCE(alioth_serror_cpu, (u8)cpu);
	/* comm is carried in the SError log path, not in the compact SDAM
	 * record (16 B is fully used by pc/esr/cpu/kind/crc). */
	(void)comm;
	/* Set last: the reader treats this as the "values are valid" gate. */
	WRITE_ONCE(alioth_serror_seen, true);
}

/* SError details live only in the panic text, which has no durable channel.
 * Extract the two values arm64_serror_panic() prints and carry them in the
 * SDAM panic record: "SError Interrupt on CPU%d, code 0x%016lx -- %s" and
 * the following "FAR: 0x%016lx".  Returns false if the marker is absent.
 * Parsing is bounded and never touches memory outside buf. */
static bool alioth_panic_serror(u64 *esr, u64 *far, const char *buf, size_t len)
{
	static const char code_key[] = "code 0x";
	static const char far_key[] = "FAR: 0x";
	const char *p;
	size_t i;
	u64 v;
	bool found = false;

	*esr = 0;
	*far = 0;
	/* Only parse when this is an SError panic. */
	p = memchr(buf, 'S', len);
	if (!p || !alioth_log_contains(buf, len, "SError Interrupt on CPU"))
		return false;
	/* ESR. */
	{
		int off = alioth_buf_rfind(buf, len, "SError Interrupt on CPU");

		if (off < 0)
			return false;
		p = buf + off;
		for (i = 0; p + i + sizeof(code_key) - 1 + 16 <= buf + len; i++) {
			if (memcmp(p + i, code_key, sizeof(code_key) - 1))
				continue;
			v = 0;
			for (size_t j = 0; j < 16; j++) {
				char c = p[i + sizeof(code_key) - 1 + j];
				int d;

				if (c >= '0' && c <= '9')
					d = c - '0';
				else if (c >= 'a' && c <= 'f')
					d = c - 'a' + 10;
				else if (c >= 'A' && c <= 'F')
					d = c - 'A' + 10;
				else
					break;
				v = (v << 4) | d;
			}
			*esr = v;
			found = true;
			break;
		}
	}
	/* FAR. */
	if (found && alioth_log_contains(buf, len, "FAR: 0x")) {
		int off = alioth_buf_rfind(buf, len, far_key);

		if (off >= 0) {
			p = buf + off + sizeof(far_key) - 1;
			v = 0;
			for (size_t j = 0; p + j < buf + len && j < 16; j++) {
				char c = p[j];
				int d;

				if (c >= '0' && c <= '9')
					d = c - '0';
				else if (c >= 'a' && c <= 'f')
					d = c - 'a' + 10;
				else if (c >= 'A' && c <= 'F')
					d = c - 'A' + 10;
				else
					break;
				v = (v << 4) | d;
			}
			*far = v;
		}
	}
	return found;
}

/*
 * Capture the last ring window on a kernel-initiated shutdown.
 *
 * This runs from the reboot notifier, not from kmsg_dump(KMSG_DUMP_SHUTDOWN):
 * kernel_restart_prepare() calls device_shutdown() before kmsg_dump(), so by
 * the time the dumper runs the UFS is already shut down and a block write
 * either blocks in submit_bh() or never reaches flash.  Measured on
 * 7fdf29417 (opt ae802440): auto-exit at 75 s hung inside the dumper's
 * submit, machine_restart() was never entered (reset note stayed code 9),
 * and the PMIC watchdog reset the board ~15 s later.
 *
 * reboot_notifier_list is called at the top of kernel_restart_prepare(), with
 * the kernel_restart() cmd as the notifier data, while the block layer is
 * still alive.  The header carries the cmd because "Restarting system with
 * command '...'" is printed after the notifier chain returns.
 */
static void alioth_shutdown_flush(const char *why)
{
	static char rec[ALIOTH_BLOCK_SIZE];
	int hlen, i;
	size_t len;
	loff_t off = ALIOTH_TAIL_OFF + (ALIOTH_TAIL_SLOTS - 1) *
		ALIOTH_BLOCK_SIZE;

	if (alioth_opt(ALIOTH_OPT_NO_PARTITION_IO))
		return;
	if (!alioth_dump_target() || !READ_ONCE(alioth_dump_layout_ok))
		return;

	memset(rec, 0, sizeof(rec));
	hlen = scnprintf(rec, 64, "==== tail t=%ums %s cl=%d ====\n",
			 (unsigned int)div_u64(ktime_get_ns(), 1000000),
			 why, console_loglevel);
	len = alioth_collect_log_buf(rec, sizeof(rec), hlen);
	if (!len)
		return;
	if (alioth_submit_block(off, rec)) {
		for (i = 0; i < 1000 && atomic_read(&alioth_ladder_inflight); i++)
			msleep(1);
	}
}

static int alioth_reboot_notify(struct notifier_block *nb,
				unsigned long action, void *data)
{
	char why[96];

	if (action == SYS_RESTART) {
		const char *cmd = data;

		scnprintf(why, sizeof(why), "shutdown cmd='%s'",
			  cmd ? cmd : "");
	} else if (action == SYS_HALT) {
		scnprintf(why, sizeof(why), "halt");
	} else if (action == SYS_POWER_OFF) {
		scnprintf(why, sizeof(why), "poweroff");
	} else {
		return NOTIFY_DONE;
	}
	alioth_shutdown_flush(why);
	return NOTIFY_DONE;
}

static struct notifier_block alioth_reboot_nb = {
	.notifier_call = alioth_reboot_notify,
	/* Run before any other notifier can quiesce a device we write to. */
	.priority = 1024,
};

static void alioth_bootlog_kmsg_dump(struct kmsg_dumper *dumper,
				     enum kmsg_dump_reason reason)
{
	size_t hlen = sizeof(alioth_hdr) - 1;
	size_t len;

	/* max_reason is KMSG_DUMP_SHUTDOWN, so printk.c lets every reason
	 * from PANIC to SHUTDOWN reach us.  Keep the old PANIC-only behaviour
	 * for the log capture and the splash repaint below: OOPS and EMERG
	 * return without doing anything.
	 *
	 * kernel_restart()/kernel_power_off()/kernel_halt() call
	 * kmsg_dump(KMSG_DUMP_SHUTDOWN) before machine_restart() disables
	 * IRQs and stops the other CPUs, so the SDAM write can still sleep
	 * here.  panic() calls kmsg_dump(KMSG_DUMP_PANIC) after
	 * panic_other_cpus_shutdown(), i.e. with IRQs off and the other CPUs
	 * stopped: that path must not sleep and therefore writes SDAM through
	 * the regmap pointer resolved earlier (never nvmem_device_find()). */
	if (reason == KMSG_DUMP_SHUTDOWN) {
		alioth_sdam_put_shutdown((u8)reason, (u8)system_state);
		return;
	}
	if (reason != KMSG_DUMP_PANIC)
		return;
	/* "Who resets the machine": a panic is the one path that reaches
	 * emergency_restart() and then our restart handler, so note it in the
	 * 8 B slot even if the 16 B records below tear. */
	alioth_reset_note(1);
	if (!alioth_panicbuf) {
		alioth_sdam_put_panic((u8)reason, (u8)system_state,
				      (u32)(unsigned long)__builtin_return_address(2),
				      0, 0, 0, false, 0, 0);
		return;
	}
	/* Collect first: the panic kind is read from the captured text and
	 * stored in the SDAM record. */
	memcpy(alioth_panicbuf, alioth_hdr, hlen);
	len = hlen + alioth_collect_log_buf(alioth_panicbuf, ALIOTH_LOG_MAX,
					    hlen);
	/* panic() -> kmsg_dump() -> here.  __builtin_return_address(2)
	 * is the caller of panic(), i.e. the code that decided to panic
	 * (frame pointers are always on for arm64). */
	{
		u8 kind = alioth_panic_kind(alioth_panicbuf, len);
		bool serror = false;
		u64 esr = 0, far = 0;

		if (READ_ONCE(alioth_serror_seen)) {
			/* The arch hook fired: this IS an SError panic, so
			 * trust its values even if ESR happens to be 0 and
			 * override the text-based kind.  No text parsing:
			 * the panic text never reaches the partition. */
			kind = 1;
			serror = true;
			esr = READ_ONCE(alioth_serror_esr);
			far = READ_ONCE(alioth_serror_far);
		} else if (kind == 1) {
			/* Hook absent (e.g. non-SError build path): fall
			 * back to parsing, last resort. */
			alioth_panic_serror(&esr, &far, alioth_panicbuf, len);
		}

		alioth_sdam_put_panic((u8)reason, (u8)system_state,
				      (u32)(unsigned long)__builtin_return_address(2),
				      kind, (u32)esr, (u32)far, serror,
				      (u32)READ_ONCE(alioth_serror_pc),
				      READ_ONCE(alioth_serror_cpu));
		/* The panic text has no other durable channel: save the part
		 * that matters in IMEM (plain SRAM, survives PS_HOLD) so the
		 * next boot can print it into kmsg, i.e. into the next
		 * minidump. */
		alioth_imem_put_panic(kind, alioth_panicbuf, len);
	}

	/* Stash the panic in the DDR black box: storage may never have come up.
	 * This is only a same-boot/warm-reboot aid on designs where DDR survives;
	 * on this device the observed reset is a PMIC power-cut, so DDR is NOT
	 * retained and this store gives no cross-reset panic-log guarantee. */
	alioth_bb_store(alioth_panicbuf, len);

	/* In screen mode the log is already on the panel; repaint the tail so
	 * the panic message itself is the last thing shown. */
	if (alioth_screen_mode) {
		if (alioth_probe_level != ALIOTH_SCREEN_DT &&
		    alioth_probe_level != ALIOTH_SCREEN_DEVS &&
		    alioth_probe_level != ALIOTH_SCREEN_RETRY &&
		    alioth_probe_level != ALIOTH_SCREEN_DEPS)
			alioth_screen_draw(ALIOTH_SCREEN_LAST,
					   alioth_panicbuf, len);
		return;
	}

	alioth_fill(alioth_rootfs_color(), 0, ALIOTH_SPLASH_BYTES / 2);
	alioth_fill(alioth_panic_color(alioth_panicbuf, len),
		    ALIOTH_SPLASH_BYTES / 2,
		    ALIOTH_SPLASH_BYTES / 2);
}



/*
 * Splash marks, one per initcall level, so the colour left on the panel says
 * how far the boot got.  The panel keeps scanning the splash buffer until a
 * display driver takes over.  Palette:
 *
 *	cyan		postcore_initcall done
 *	yellow		device_initcall done
 *	green		/init and /bin/busybox both exist on the rootfs
 *	blue		only /init exists (busybox missing)
 *	magenta		no /init at all (the initramfs was not unpacked)
 *	red		panic
 */
static int __init alioth_paint_postcore(void)
{
	if (!alioth_paint_enabled())
		return 0;

	alioth_paint(0xff00ffff);	/* cyan */
	return 0;
}
postcore_initcall(alioth_paint_postcore);

static int __init alioth_paint_device(void)
{
	if (!alioth_paint_enabled())
		return 0;

	alioth_paint(0xffffff00);	/* yellow */
	return 0;
}
device_initcall(alioth_paint_device);

/*
 * Runs after the rootfs initcall has unpacked the initramfs, and says whether
 * the two files userspace needs actually made it into the rootfs.  This is
 * the difference between "unpack failed" and "exec of /init failed", neither
 * of which is otherwise visible without a console.
 */
static int __init alioth_paint_rootfs(void)
{
	struct path path;
	bool has_init, has_sh;

	has_init = !kern_path("/init", 0, &path);
	if (has_init)
		path_put(&path);
	has_sh = !kern_path("/bin/busybox", 0, &path);
	if (has_sh)
		path_put(&path);

	if (has_init && has_sh)
		alioth_rootfs_state = 1;
	else if (has_init)
		alioth_rootfs_state = 2;
	else
		alioth_rootfs_state = 3;

	if (alioth_paint_enabled())
		alioth_paint(alioth_rootfs_color());

	return 0;
}
late_initcall(alioth_paint_rootfs);

/*
 * Second attempt: write through the VFS instead of buffer heads.  devtmpfs is
 * mounted by kernel_init_freeable() slightly after the initcalls, so this must
 * run from a thread that waits for /dev/block/sda15 to appear.
 */
static int alioth_write_vfs(const char *buf, size_t len)
{
	static const char *const nodes[] = {
		"/dev/sda15",		/* what devtmpfs actually creates */
		"/dev/block/sda15",	/* what Android's ueventd creates */
	};
	struct file *f;
	loff_t pos = 0;
	ssize_t n;
	int ret = -ENOENT;
	int i;

	for (i = 0; i < ARRAY_SIZE(nodes); i++) {
		f = filp_open(nodes[i], O_WRONLY | O_LARGEFILE, 0);
		if (IS_ERR(f)) {
			ret = PTR_ERR(f);
			continue;
		}

		n = kernel_write(f, buf, len, &pos);
		if (n >= 0)
			vfs_fsync(f, 0);	/* the write is buffered otherwise */
		filp_close(f, NULL);

		return n < 0 ? (int)n : 0;
	}

	return ret;
}

/*
 * Retry thread for the VFS path: devtmpfs is mounted after the initcalls, so
 * wait a moment and then poll for the node.
 */
static int alioth_vfs_writer(void *unused)
{
	size_t len;
	int ret = -ENOENT;
	int i;

	msleep(1500);

	mutex_lock(&alioth_log_lock);
	memcpy(alioth_logbuf, alioth_hdr, sizeof(alioth_hdr) - 1);
	len = sizeof(alioth_hdr) - 1 + alioth_collect_log();
	len = alioth_snapshot_seal(alioth_logbuf, len, ALIOTH_LOG_MAX);

	for (i = 0; i < 20; i++) {
		ret = alioth_write_vfs(alioth_logbuf, len);
		if (!ret || ret != -ENOENT)
			break;
		msleep(250);
	}
	mutex_unlock(&alioth_log_lock);

	if (!ret) {
		alioth_paint(0xffffffff);	/* white: log on disk */
	} else {
		/*
		 * Counting blinks is much easier to read off the panel than a
		 * duration: white flashes once per errno, then the screen stays
		 * red.
		 */
		unsigned int err = -ret;
		unsigned int i;

		if (err < 1 || err > 20)
			err = 1;
		for (i = 0; i < err; i++) {
			alioth_paint(0xffffffff);
			msleep(600);
			alioth_paint(0xff000000);
			msleep(400);
		}
		alioth_paint(0xffff0000);
	}

	return 0;
}

/*
 * Dump the log as soon as the initcalls are done, instead of waiting for a
 * panic or for the 40s thread: the oops partition needs a block device, and
 * whether UFS even probes is one of the open questions.  The colour says
 * which of the three happened, and a white screen means the log is on disk
 * and can be read back from recovery.
 *
 *	white		log written to the oops partition
 *	magenta		no such block device (UFS did not probe)
 *	yellow		block device present, write failed
 */
static int __init alioth_dump_now(void)
{
	struct block_device *bdev;
	size_t len;
	int ret;

	/* Gate 0 (or a missing gate) keeps the probe completely out of the way:
	 * no splash painting and no oops write, so the display driver owns the
	 * panel and its framebuffer alone.  This is both the "clean boot" control
	 * and the default for delivered images (the probe must opt in).
	 */
	if (alioth_probe_level <= 0)
		return 0;

	/* Gates 46/48/49 already have a loop dump thread that owns both the
	 * kmsg collection and the partition writes.  Falling through here would
	 * collect and write a second shared snapshot from late_initcall, racing
	 * the loop and making it look as if it were a normal boot. */
	if (alioth_probe_level == ALIOTH_LOOP_DUMP_GATE ||
	    alioth_probe_level == 46 || alioth_probe_level == 48)
		return 0;

	/* Gate 50 prints every block device that exists. */
	if (alioth_probe_level == ALIOTH_BLOCK_GATE) {
		alioth_screen_mode = true;
		alioth_live_inline();
		alioth_block_map();
		return 0;
	}

	/* Gate 51 watches for a minute and then writes the log to sda15. */
	if (alioth_probe_level == ALIOTH_DUMP_GATE) {
		alioth_screen_mode = true;
		alioth_arm_dump();
		alioth_screen_show(ALIOTH_SCREEN_LAST);
		alioth_dump_after_wait();
		return 0;
	}

	/* Gate 52 repaints the tail from here, without any thread. */
	if (alioth_probe_level == ALIOTH_INLINE_GATE) {
		alioth_screen_mode = true;
		alioth_screen_show(ALIOTH_SCREEN_LAST);
		alioth_live_inline();
		return 0;
	}

	/* Gate 53 measures the tick against CNTVCT, no threads involved. */
	if (alioth_probe_level == ALIOTH_CLOCK_GATE) {
		alioth_screen_mode = true;
		alioth_clock_test();
		return 0;
	}

	/* Gate 54 stays silent for 8 s, then paints, to test the panel itself. */
	if (alioth_probe_level == ALIOTH_LATE_GATE) {
		struct task_struct *t;

		alioth_screen_mode = true;
		t = kthread_run(alioth_late_loop, NULL, "alioth-late");
		if (IS_ERR(t))
			pr_emerg("alioth-bootlog: no late thread\n");
		return 0;
	}

	/* Gate 55 blinks the panel to show the CPU still runs. */
	if (alioth_probe_level == ALIOTH_BLINK_GATE) {
		struct task_struct *t;

		alioth_screen_mode = true;
		t = kthread_run(alioth_blink_loop, NULL, "alioth-blink");
		if (IS_ERR(t))
			pr_emerg("alioth-bootlog: no blink thread\n");
		return 0;
	}

	/* Gate 56 wants nothing but the stage colours coming from init/main.c. */
	if (alioth_probe_level == ALIOTH_STAGE_GATE) {
		alioth_screen_mode = true;
		return 0;
	}

	/* Gate 57 repaints without ever sleeping, in case the tick is gone. */
	if (alioth_probe_level == ALIOTH_BUSY_GATE) {
		struct task_struct *t;

		alioth_screen_mode = true;
		alioth_screen_show(ALIOTH_SCREEN_LAST);
		t = kthread_run(alioth_busy_loop, NULL, "alioth-busy");
		if (IS_ERR(t))
			pr_emerg("alioth-bootlog: no busy thread\n");
		return 0;
	}

	/* Gate 58 keeps repainting the live tail so a hang leaves the last frame. */
	if (alioth_probe_level == ALIOTH_LIVE_GATE) {
		struct task_struct *t;

		alioth_screen_mode = true;
		alioth_screen_show(ALIOTH_SCREEN_LAST);
		t = kthread_run(alioth_live_loop, NULL, "alioth-live");
		if (IS_ERR(t))
			pr_emerg("alioth-bootlog: no live thread\n");
		return 0;
	}

	/* Gate 59 replays the tail and then resets, so each boot shows the log of
	 * the one before it without a key press. */
	if (alioth_probe_level == ALIOTH_BB_LOOP) {
		struct task_struct *t;

		alioth_screen_mode = true;
		alioth_screen_show(ALIOTH_BB_LAST);
		t = kthread_run(alioth_bb_loop, NULL, "alioth-bbloop");
		if (IS_ERR(t))
			pr_emerg("alioth-bootlog: no black box loop thread\n");
		return 0;
	}

	/* Gates 60..69 replay the log the previous boot left in DDR. */
	if (alioth_probe_level >= ALIOTH_BB_PAGE &&
	    alioth_probe_level <= ALIOTH_BB_LAST) {
		alioth_screen_mode = true;
		alioth_screen_show(alioth_probe_level);
		return 0;
	}

	/* Gates 88 and 90..99 show something on the panel instead of trying the
	 * disk. */
	if (alioth_probe_level == ALIOTH_SCREEN_DT) {
		alioth_screen_mode = true;
		alioth_screen_dt();
		return 0;
	}
	if (alioth_probe_level == ALIOTH_SCREEN_DEVS) {
		alioth_screen_mode = true;
		alioth_screen_devs();
		return 0;
	}
	if (alioth_probe_level == ALIOTH_SCREEN_DEPS) {
		struct task_struct *t;

		alioth_screen_mode = true;
		alioth_screen_deps();
		t = kthread_run(alioth_deps_refresh, NULL, "alioth-deps");
		if (IS_ERR(t))
			pr_emerg("alioth-bootlog: no deps thread\n");
		return 0;
	}
	if (alioth_probe_level == ALIOTH_SCREEN_RETRY) {
		alioth_screen_mode = true;
		alioth_screen_retry();
		return 0;
	}
	if (alioth_probe_level >= ALIOTH_SCREEN_CARD) {
		struct task_struct *t;

		alioth_screen_mode = true;
		alioth_screen_show(alioth_probe_level);

		if (alioth_probe_level > ALIOTH_SCREEN_CARD) {
			t = kthread_run(alioth_log_refresh,
					(void *)(long)alioth_probe_level,
					"alioth-log");
			if (IS_ERR(t))
				pr_emerg("alioth-bootlog: no log thread\n");
		}
		return 0;
	}

	/* Resolve outside the snapshot lock: probing scans devices and may
	 * block, which must never happen while the log buffer is locked. */
	bdev = alioth_target_ensure();
	mutex_lock(&alioth_log_lock);
	memcpy(alioth_logbuf, alioth_hdr, sizeof(alioth_hdr) - 1);
	len = sizeof(alioth_hdr) - 1 + alioth_collect_log();
	len = alioth_snapshot_seal(alioth_logbuf, len, ALIOTH_LOG_MAX);

	ret = alioth_write_oops(bdev, alioth_logbuf, len);
	WRITE_ONCE(alioth_write_ret, ret);
	mutex_unlock(&alioth_log_lock);
	if (ret == ALIOTH_WRITE_SKIPPED) {
		pr_emerg("alioth-bootlog: NO_PARTITION_IO, snapshot NOT written\n");
		alioth_paint(0xffff8000);	/* orange: deliberately not on disk */
	} else if (ret < 0) {
		/* Try again through the VFS once devtmpfs is up. */
		struct task_struct *t = kthread_run(alioth_vfs_writer, NULL,
						   "alioth-vfsw");

		if (IS_ERR(t))
			pr_emerg("alioth-bootlog: no vfs thread\n");
		/* Leave the reporting to alioth_vfs_writer, which retries through
		 * the VFS and blinks the errno it ends up with. */
	} else {
		alioth_paint(0xffffffff);	/* white: log is on disk */
	}

	return 0;
}
late_initcall(alioth_dump_now);

static struct kmsg_dumper alioth_dumper = {
	.dump = alioth_bootlog_kmsg_dump,
	/* printk.c skips reasons above max_reason; KMSG_DUMP_PANIC used to
	 * hide KMSG_DUMP_SHUTDOWN (kernel_restart/halt/power_off) and
	 * KMSG_DUMP_EMERG (emergency_restart), so slot F was never written. */
	.max_reason = KMSG_DUMP_SHUTDOWN,
};

/* Repaint the bootloader's splash buffer; the display pipeline keeps scanning
 * it until msm_drm takes over, so this needs no driver.  The linear mapping is
 * cacheable, so the frame has to be pushed to the point of coherency or
 * nothing outside the CPU will ever see it.
 */
static void alioth_paint(u32 color)
{
	alioth_fill(color, 0, ALIOTH_SPLASH_BYTES);
}

/*
 * Same, but through early_ioremap so it also works before paging_init() has
 * built the linear map.  Only the first `bytes' are painted, which shows up as
 * a band at the top of the screen and is enough to tell "setup_arch() was
 * entered" apart from "nothing ran at all".  A NULL return simply means the
 * early fixmap slots cannot hold that much and the paint is skipped.
 */
extern void __iomem *early_ioremap(resource_size_t phys, unsigned long size);
extern void early_iounmap(void __iomem *addr, unsigned long size);

void __init alioth_probe_paint_band(u32 color, unsigned int bytes)
{
	unsigned int done = 0;

	while (done < bytes) {
		unsigned int chunk = min_t(unsigned int, 256 * 1024, bytes - done);
		void __iomem *p = early_ioremap(ALIOTH_SPLASH_PHYS + done, chunk);
		u8 __iomem *q = p;
		unsigned int i;

		if (!p)
			return;
		for (i = 0; i < chunk; i += 4)
			writel(color, q + i);
		dsb(sy);
		dcache_clean_inval_poc((unsigned long)p, (unsigned long)p + chunk);
		early_iounmap(p, chunk);
		done += chunk;
	}
}

/* Wait without relying on the timer framework, which is not up yet. */
static void alioth_spin_ms(unsigned int ms)
{
	u64 freq = read_sysreg(cntfrq_el0);
	u64 start, delta;

	if (!freq)
		return;
	start = read_sysreg(cntvct_el0);
	delta = div_u64(freq, 1000) * ms;
	while (read_sysreg(cntvct_el0) - start < delta)
		cpu_relax();
}

/* PSCI SYSTEM_RESET; a raw smc/hvc needs no reboot framework. */
static void alioth_raw_reset(void)
{
	register u64 x0 asm("x0") = 0x84000009UL;

	asm volatile("smc #0" : "+r"(x0) :: "memory");
	asm volatile("hvc #0" : "+r"(x0) :: "memory");
}

/* Reset the machine right here; see the note above about one probe per build. */
void alioth_probe_reset(void)
{
	alioth_raw_reset();
}

/*
 * Same probe, but repaint the whole screen green and hold it for two seconds
 * first, so that "reached this point" is visible and not just inferred from a
 * reboot.  The wait uses the counter, not mdelay(), because the timer has not
 * been calibrated this early.
 */
void alioth_probe_paint_reset(void)
{
	alioth_paint(0xff00ff00);	/* green */
	alioth_spin_ms(2000);
	alioth_raw_reset();
}

/*
 * Gate 51: watch for a minute, then put the log on the oops partition.
 *
 * With gate 52 the panel can finally be followed past late_initcall, and it
 * shows UFS reaching "scsi host0: ufshcd" but not the end of the scan.  Keep
 * repainting for a minute so the scan has every chance to finish, then hand
 * over to the VFS writer, which only writes when /dev/sda15 is actually there.
 * A white screen means the whole log is on disk and can be read from recovery.
 */
/*
 * Gate 51: put the log on the oops partition.
 *
 * The write has to happen late: opening the block devices two seconds into the
 * boot wedged the machine, so the driver was evidently still not done with them.
 * Watch the panel for a minute first - that also proves the kernel is still
 * alive - and only then write.  A white screen means the whole log is on disk
 * and can be read from recovery.
 */
#define ALIOTH_DUMP_SECS	60

/*
 * Whether the display stack ever got as far as binding is not visible in the
 * log: a driver that probes successfully prints nothing, and the deferred ones
 * only print on their *first* attempt, long before the retries that
 * deferred_probe_initcall() runs.  So ask the driver core directly and put the
 * answer in the dump.
 *
 * dev->links.status is the driver core's own verdict:
 *   0 no driver, 1 probing, 2 driver bound, 3 unbinding.
 */
static const char *const alioth_probe_paths[] = {
	"/firmware/scm",
	"/soc/apps-smmu@15000000",
	"/soc/qcom,dispcc@af00000",
	"/soc/mdss@ae00000",
	"/soc/mdss@ae00000/display-controller@ae01000",
	"/soc/mdss@ae00000/dsi@ae94000",
	"/soc/mdss@ae00000/dsi-phy@ae94400",
	"/soc/mdss@ae00000/dsi@ae94000/panel@0",
};

static int alioth_take_child(struct device *dev, void *data)
{
	struct device **out = data;

	if (*out || !dev->of_node)
		return 0;

	*out = get_device(dev);
	return 1;
}

/*
 * The probe used to print every 200 ms during the first rounds, which is about
 * 45 lines/s and evicts the kmsg history before the minidump writer reads it.
 * Keep the same information but only when a device bound or changed state.
 */
static u32 alioth_probe_last_sig;

static u32 alioth_probe_sig(void)
{
	u32 sig = 0;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(alioth_probe_paths); i++) {
		struct device_node *np;
		struct device *dev = NULL;
		struct platform_device *pdev;
		u32 v;

		np = of_find_node_by_path(alioth_probe_paths[i]);
		if (!np) {
			sig = sig * 33 + 1;
			continue;
		}
		pdev = of_find_device_by_node(np);
		if (pdev)
			dev = &pdev->dev;
		v = dev ? (u32)(uintptr_t)dev->driver * 31 + dev->links.status : 7;
		sig = sig * 33 + v;
		of_node_put(np);
	}

	return sig;
}

static void alioth_probe_state(void)
{
	unsigned int i;
	u32 sig = alioth_probe_sig();

	if (sig == alioth_probe_last_sig)
		return;
	alioth_probe_last_sig = sig;

	for (i = 0; i < ARRAY_SIZE(alioth_probe_paths); i++) {
		const char *path = alioth_probe_paths[i];
		struct platform_device *pdev;
		struct device_node *np;
		struct device *dev = NULL;
		bool borrowed = false;

		np = of_find_node_by_path(path);
		if (!np) {
			pr_info("alioth-probe: %s: no node\n", path);
			continue;
		}

		pdev = of_find_device_by_node(np);
		if (pdev) {
			dev = &pdev->dev;
		} else {
			/* The panel is a mipi-dsi device, which
			 * of_find_device_by_node() cannot see: it is not on the
			 * platform bus.  It is however a child of the DSI host
			 * device (drm_mipi_dsi.c sets dsi->dev.parent to it). */
			struct device_node *host_np = of_get_parent(np);
			struct platform_device *host = NULL;

			if (host_np) {
				host = of_find_device_by_node(host_np);
				of_node_put(host_np);
			}
			if (host) {
				device_for_each_child(&host->dev, &dev,
						      alioth_take_child);
				borrowed = dev != NULL;
			}
		}
		of_node_put(np);

		if (!dev) {
			pr_info("alioth-probe: %s: no device\n", path);
			continue;
		}

		pr_info("alioth-probe: %s: %s status=%d\n", path,
			dev->driver ? dev->driver->name : "(unbound)",
			dev->links.status);

		/* Why a device is still unbound is only recorded while it is on
		 * the deferred list, so print the driver core's own reason. */
		if (!dev->driver && dev->p && dev->p->deferred_probe_reason)
			pr_info("alioth-probe: %s: deferred: %s\n", path,
				dev->p->deferred_probe_reason);

		if (borrowed)
			put_device(dev);
	}
}

static void alioth_dump_after_wait(void)
{
	struct block_device *bdev;
	char line[ALIOTH_COLS + 1];
	char name[sizeof(alioth_oops_name)];
	unsigned int i;
	size_t len;
	int ret;

	for (i = 1; i <= ALIOTH_DUMP_SECS; i++) {
		alioth_spin_ms(1000);
		alioth_screen_show(ALIOTH_SCREEN_LAST);
	}

	alioth_probe_state();

	bdev = alioth_target_ensure();	/* outside alioth_log_lock */
	mutex_lock(&alioth_log_lock);
	memcpy(alioth_logbuf, alioth_hdr, sizeof(alioth_hdr) - 1);
	len = sizeof(alioth_hdr) - 1 + alioth_collect_log();
	len = alioth_snapshot_seal(alioth_logbuf, len, ALIOTH_LOG_MAX);

	ret = alioth_write_oops(bdev, alioth_logbuf, len);
	mutex_unlock(&alioth_log_lock);

	if (ret == ALIOTH_WRITE_SKIPPED) {
		alioth_screen_fill(0xffff8000);	/* orange: not on disk on purpose */
		snprintf(line, sizeof(line),
			 "partition I/O OFF - NOT written len=%u",
			 (unsigned int)len);
		alioth_text(line, 0, 1, 0xffffffff);
	} else {
		alioth_screen_fill(ret ? 0xffff0000 : 0xffffffff);
		alioth_target_name(name, sizeof(name));
		snprintf(line, sizeof(line), "%s %s len=%u ret=%d",
			 ret ? "write FAILED" : "log on disk", name,
			 (unsigned int)len, ret);
		alioth_text(line, 0, 1, ret ? 0xffffffff : 0xff000000);
		if (ret) {
			snprintf(line, sizeof(line), "16MiB parts=%u",
				 alioth_parts_seen);
			alioth_text(line, 0, 3, 0xffffffff);
		}
	}

	alioth_screen_flush();
}

/*
 * Mark the dump partition before the long wait, so the three possible
 * outcomes can be told apart offline:
 *
 *   the previous run's log is still there - this kernel never got to the gate;
 *   only "dump armed ..." plus zeros      - the gate ran, then the kernel died
 *                                           before the 60 s wait was over;
 *   a full log                            - the dump itself worked.
 *
 * The arming write wipes the same 1 MiB window alioth_write_at() uses, so
 * nothing from the previous run survives to be mistaken for this one.
 */
static void alioth_arm_dump(void)
{
	static const int majors[] = { ALIOTH_EXT_MAJOR, 8 };
	char msg[96];
	int ma, minor;

	if (alioth_opt(ALIOTH_OPT_NO_PARTITION_IO))
		return;

	for (ma = 0; ma < (int)ARRAY_SIZE(majors); ma++) {
		for (minor = 0; minor < 256; minor++) {
			struct block_device *bdev;
			const char *label;

			bdev = blkdev_get_by_dev(MKDEV(majors[ma], minor),
						 FMODE_READ, NULL);
			if (IS_ERR(bdev))
				continue;

			label = alioth_part_label(bdev);
			if (!label || strcmp(label, "minidump")) {
				blkdev_put(bdev, FMODE_READ);
				continue;
			}
			blkdev_put(bdev, FMODE_READ);

			snprintf(msg, sizeof(msg), "alioth: dump armed %s\n",
				 utsname()->release);
			alioth_write_at(MKDEV(majors[ma], minor), 0, msg,
					strlen(msg));
			return;
		}
	}
}

/*
 * Gate 52: repaint the live tail from inside late_initcall.
 *
 * The tick turns out to be fine and the panel still updates seconds into the
 * boot, yet no thread that should repaint ever does.  This loop does the same
 * work without any thread: busy-wait a second, paint the tail, repeat, so the
 * last frame shows the newest log the kernel managed to produce.
 */
#define ALIOTH_INLINE_SECS	60

static void alioth_live_inline(void)
{
	unsigned int i;

	for (i = 1; i <= ALIOTH_INLINE_SECS; i++) {
		alioth_spin_ms(1000);
		alioth_screen_show(ALIOTH_SCREEN_LAST);
	}
}

/*
 * Gate 53: is the tick running at all?
 *
 * Every symptom fits a kernel whose jiffies never advance: ktime_get_seconds()
 * stays 0, ssleep() never returns, and a preempted thread is never scheduled
 * again.  Busy-wait three seconds on CNTVCT (which clearly runs, the busy paint
 * loops use it) and show both clocks before and after, so one screen says
 * whether the tick advances while the counter does.
 */
static void alioth_clock_test(void)
{
	unsigned long j0 = jiffies, j1;
	u64 c0 = read_sysreg(cntvct_el0), c1;
	u64 f = read_sysreg(cntfrq_el0);
	char line[ALIOTH_COLS + 1];

	alioth_spin_ms(3000);
	j1 = jiffies;
	c1 = read_sysreg(cntvct_el0);

	alioth_screen_fill(ALIOTH_COLOR_BG);
	alioth_text("clock test", 0, 1, ALIOTH_COLOR_FG);

	snprintf(line, sizeof(line), "jiffies %lu -> %lu hz=%d delta=%lu",
		 j0, j1, HZ, j1 - j0);
	alioth_text(line, 0, 3, ALIOTH_COLOR_FG);

	snprintf(line, sizeof(line), "cnt %llu -> %llu",
		 (unsigned long long)c0, (unsigned long long)c1);
	alioth_text(line, 0, 5, ALIOTH_COLOR_FG);

	snprintf(line, sizeof(line), "cnt delta %llu ms",
		 f ? (unsigned long long)div_u64((c1 - c0) * 1000, f) : 0ULL);
	alioth_text(line, 0, 7, ALIOTH_COLOR_FG);

	alioth_text(j1 != j0 ? "tick ALIVE" : "tick DEAD", 0, 9,
		    j1 != j0 ? ALIOTH_COLOR_FG : 0xffff0000);

	alioth_screen_flush();
}

/*
 * Gate 54: does the panel still show the splash after the first second?
 *
 * Everything painted later than about a second into the boot has never been
 * seen, which is either a machine that stops there or a panel that stops
 * scanning the splash buffer.  Stay silent for eight seconds and only then
 * paint red; if the screen changes, both the CPU and the panel are still alive
 * and the earlier silence was the software's fault.
 */
static int alioth_late_loop(void *unused)
{
	alioth_spin_ms(8000);
	alioth_paint(0xffff0000);	/* red: we got here after 8 s */

	for (;;) {
		alioth_spin_ms(1000);
		alioth_paint(0xff00ff00);	/* green */
		alioth_spin_ms(1000);
		alioth_paint(0xff00ffff);	/* cyan */
	}

	return 0;
}

/*
 * Gate 55: is the machine alive at all?
 *
 * Gate 56 reaches the blue stage, which is either "exec succeeded and init is
 * blocked" or "exec hung", and the log page never repaints either way.  This
 * blinks the panel between two colours using nothing but stores and CNTVCT: no
 * kmsg_dump, no timers, no scheduling.  A blinking panel means the CPU still
 * runs and the log page is what is stuck; a frozen colour means the whole SoC
 * stopped, inside exec.
 */
static int alioth_blink_loop(void *unused)
{
	u32 color = 0xff0000ff;

	for (;;) {
		alioth_spin_ms(500);
		color = (color == 0xff0000ff) ? 0xffff0000 : 0xff0000ff;
		alioth_paint(color);
	}

	return 0;
}

/*
 * Gate 56: stage colours for the tail of kernel_init().
 *
 * Nothing after late_initcall seems to run at all, and a wedged machine cannot
 * print, so each stage fills the whole panel with one colour; the colour left
 * on screen is the last point the boot reached.  The stage list matches the
 * ALIOTH_STAGE() calls in init/main.c:
 *
 *	1 red		after kernel_init_freeable()
 *	2 orange	after async_synchronize_full()
 *	3 yellow	after free_initmem()
 *	4 green		after mark_readonly()
 *	5 cyan		after pti_finalize()
 *	6 blue		after do_sysctl_args()
 *	7 magenta	run_init_process() returned
 */
static const u32 alioth_stage_colors[] = {
	0x00000000,
	0xffff0000,
	0xffff8000,
	0xffffff00,
	0xff00ff00,
	0xff00ffff,
	0xff0000ff,
	0xffff00ff,
	0xff202020,
	0xff404040,
	0xff606060,
	0xff808080,
	0xffa0a0a0,
	0xffc0a000,
	0xff00a060,
	0xff6000c0,
	0xffc00060,
	0xff0060c0,
	0xff60c000,
	0xff00c060,
	0xffa000a0,
};

/* ALIOTH DEBUG (temporary): last ALIOTH_STAGE() reached, printed by the beat
 * thread so that a ring buffer rotation cannot hide the answer. */
static int alioth_last_stage;

void alioth_stage(int stage)
{
	alioth_last_stage = stage;

	if (alioth_probe_level != ALIOTH_STAGE_GATE)
		return;
	if (stage <= 0 || stage >= (int)ARRAY_SIZE(alioth_stage_colors))
		return;

	alioth_paint(alioth_stage_colors[stage]);
}

/* ALIOTH DEBUG (temporary): free_initmem() page-loop progress.  The beat
 * thread prints stage and address, so a stall shows where the loop stopped. */
static void *alioth_free_addr = (void *)1;
static u64 alioth_free_phys;

void alioth_free_tick(unsigned long n, void *addr, u64 phys)
{
	alioth_last_stage = (int)n;
	alioth_free_addr = addr;
	alioth_free_phys = phys;
}

bool alioth_skip_init_poison(void)
{
	/* Gate 48: same dump threads as 49, but leave the pages unpoisoned. */
	return alioth_probe_level == 48;
}

bool alioth_poison_via_image(void)
{
	/* Gate 46: poison through the image alias, not the linear one. */
	return alioth_probe_level == 46;
}

/*
 * Probe gate.
 *
 * The reset probe answers one yes/no question per boot, and every answer used
 * to cost a CI build.  Make the questions selectable at packaging time
 * instead: the string below ends up in .rodata of the (uncompressed) Image,
 * so the build script patches that one digit to choose which site resets.
 * The command line is deliberately not used as the carrier - whether the
 * bootloader forwards the boot image's cmdline has never been confirmed here.
 *
 *	alioth.probe=NN	two digits, the site number (see init/main.c and
 *			arch/arm64/kernel/setup.c for the numbering)
 *
 * Sites 0..10 are in start_kernel() (before setup_arch()), 11..22 inside
 * setup_arch(), 23 before arch_call_rest_init(), 24/25 in kernel_init(),
 * 26..34 one per initcall level, 35 after do_initcalls() and 36 just before
 * the init process is started.  37 is do_execveat_common(), 38
 * search_binary_handler(), 39 finalize_exec() (exec succeeded, user code about
 * to run) and 41 the first page fault seen at all.  Nothing resets
 * unconditionally: a boot that neither reboots nor shows anything means "the
 * gated site was not reached", and that is a readable answer for every value.
 */
static const char alioth_probe_gate[] = "alioth.probe=00";

/*
 * Read the digit back through a volatile pointer: the compiler can see the
 * contents of the array and would otherwise fold every answer to zero.
 */
static int __init alioth_gate_level(void)
{
	const volatile char *p = alioth_probe_gate;
	int value = 0, digits = 0;

	while (*p && !(*p >= '0' && *p <= '9'))
		p++;
	while (*p >= '0' && *p <= '9') {
		value = value * 10 + (*p++ - '0');
		digits++;
	}

	return digits ? value : -1;
}

/*
 * Runtime option bits.
 *
 * Second patchable field, same carrier and same reason as the gate above:
 * six hex digits in .rodata that the packaging step rewrites, so one image
 * can answer several questions (bind the GPU or not, seed the splash or
 * not, ...) instead of costing a CI round each.  The bit assignments live in
 * include/linux/alioth_probe.h.
 *
 * Read through a volatile pointer for the same reason as the gate: the
 * compiler can see the contents of this array and would otherwise fold every
 * answer to zero.
 *
 * Unlike the gate, this must work at any time and from any context: the kgsl
 * trace below is called from drivers/gpu/msm/, including that driver's
 * device_initcall, which runs before alioth_bootlog_init().  Hence no lock,
 * no buffer allocation, no printk and no cached copy - just the field.
 */
static const char alioth_opt_field[] = "alioth.opt=00000000";

unsigned int alioth_opt_bits(void)
{
	const volatile char *p = alioth_opt_field;
	unsigned int bits = 0;
	int digits;

	while (*p && *p != '=')
		p++;
	if (*p == '=')
		p++;

	/* Eight digits, high nibble first (bits 0..31; bit 20 is NO_PSHOLD,
	 * bit 24 is SKIP_LSN).
	 * A digit that is not hex ends the parse, so an unpatched or
	 * truncated field reads back as the digits it does contain (0 for a
	 * field with no digits at all). */
	for (digits = 0; digits < 8; digits++, p++) {
		unsigned int nibble;

		if (*p >= '0' && *p <= '9')
			nibble = (unsigned int)(*p - '0');
		else if (*p >= 'a' && *p <= 'f')
			nibble = (unsigned int)(*p - 'a') + 10;
		else if (*p >= 'A' && *p <= 'F')
			nibble = (unsigned int)(*p - 'A') + 10;
		else
			break;
		bits = (bits << 4) | nibble;
	}

	return bits;
}

bool alioth_opt(unsigned int bit)
{
	return (alioth_opt_bits() & bit) != 0;
}

/*
 * KGSL activity trace.
 *
 * The vendor GL stack reaches the GPU only through /dev/kgsl-3d0 (libgsl.so
 * opens it and never renderD128), so these four calls are the kernel-side
 * evidence for "the display userspace touched the GPU, and where did it
 * stop".  They are called from drivers/gpu/msm/ in process context,
 * including from that driver's device_initcall, i.e. before
 * alioth_bootlog_init() below has run: static arrays and pr_info() only, no
 * lock, no buffer, nothing to initialise first.
 */
#define ALIOTH_KGSL_TRACE_MAX	96
#define ALIOTH_KGSL_FAIL_MAX	8
#define ALIOTH_KGSL_TGID_MAX	4

/* tgid of the processes that opened /dev/kgsl-3d0 successfully; 0 = free. */
static int alioth_kgsl_tgid[ALIOTH_KGSL_TGID_MAX];
static unsigned int alioth_kgsl_trace_nr;
static unsigned int alioth_kgsl_fail_nr;

/*
 * Output budget.  A GL client can issue thousands of ioctls per second, so
 * the trace is bounded twice: 96 lines in total, after which everything is
 * dropped except the first 8 failures (ret != 0) - a failing ioctl is the
 * interesting one, but a client failing in a loop must not be able to fill
 * the log either.  ALIOTH_OPT_KGSL_VERBOSE lifts the 96-line limit and keeps
 * every failure, but still samples successes one in 16 for the same reason.
 *
 * The counters are plain increments on purpose: two CPUs racing can drop or
 * repeat a line, which is irrelevant for a trace budget.  An atomic here
 * would only add a locked instruction to every GPU ioctl.
 */
static bool alioth_kgsl_want_trace(long ret, bool event)
{
	unsigned int n = alioth_kgsl_trace_nr++;

	/* In verbose mode the events (open/close/probe) are never sampled
	 * away - only the ioctl stream is, because that is the one that can
	 * arrive thousands of times per second.  Sampling an event could drop
	 * the "close ret=0" that tells the sequence apart from a leak. */
	if (alioth_opt(ALIOTH_OPT_KGSL_VERBOSE))
		return event || ret != 0 || (n & 0xf) == 0;
	if (n < ALIOTH_KGSL_TRACE_MAX)
		return true;
	if (ret && alioth_kgsl_fail_nr < ALIOTH_KGSL_FAIL_MAX) {
		alioth_kgsl_fail_nr++;
		return true;
	}

	return false;
}

/*
 * Remember which processes hold the GPU, so the task dumper can walk all of
 * their threads: the layer-stitch worker renames itself with
 * prctl(PR_SET_NAME) and is therefore invisible to a comm match.
 */
static void alioth_kgsl_note_tgid(int tgid)
{
	unsigned int i;

	if (tgid <= 0)
		return;

	for (i = 0; i < ARRAY_SIZE(alioth_kgsl_tgid); i++)
		if (READ_ONCE(alioth_kgsl_tgid[i]) == tgid)
			return;

	for (i = 0; i < ARRAY_SIZE(alioth_kgsl_tgid); i++) {
		if (!READ_ONCE(alioth_kgsl_tgid[i])) {
			WRITE_ONCE(alioth_kgsl_tgid[i], tgid);
			return;
		}
	}

	/* Table full: a reopen of a registered tgid is a no-op above, and a
	 * fifth distinct GL client is not expected on this device. */
}

static bool alioth_kgsl_is_tgid(int tgid)
{
	unsigned int i;

	if (tgid <= 0)
		return false;

	for (i = 0; i < ARRAY_SIZE(alioth_kgsl_tgid); i++)
		if (READ_ONCE(alioth_kgsl_tgid[i]) == tgid)
			return true;

	return false;
}

/*
 * A successful open is the anchor the ioctl trace hangs off and happens at
 * most a few times per boot, so it always prints.  A failed open is the one
 * that can be retried in a loop by a client that cannot get the device, so
 * those go through the same budget as everything else and cannot flood the
 * 2 MiB ring.
 */
void alioth_kgsl_open(int tgid, int ret)
{
	unsigned int err = ret < 0 ? (unsigned int)-ret : 0;

	/* Progress code: 37 = success, 100+errno = failure (both survive a
	 * reset even after the partition writer has wedged).  errno used to be
	 * capped at 99 (anything >= 99 came back as 199); 155 is the largest
	 * value that still fits one byte, so -ETIMEDOUT (110) now reads back as
	 * 210.  Since pitfall 7.54 this code goes to the 0xb4 trace bitmap, not
	 * to the 8 B reset-note slot (which is reset-path codes only). */
	if (!ret)
		alioth_reset_note(37);
	else
		alioth_reset_note((u8)(100 + min_t(unsigned int, err, 155)));

	if (ret && !alioth_kgsl_want_trace(ret, true))
		return;

	pr_err("alioth: kgsl open pid=%d tgid=%d comm=%s ret=%d\n",
		task_pid_nr(current), tgid, current->comm, ret);

	if (!ret)
		alioth_kgsl_note_tgid(tgid);
}

void alioth_kgsl_close(int tgid, int ret)
{
	alioth_reset_note(38);

	if (!alioth_kgsl_want_trace(ret, true))
		return;

	pr_info("alioth: kgsl close pid=%d tgid=%d comm=%s ret=%d\n",
		task_pid_nr(current), tgid, current->comm, ret);
}

void alioth_kgsl_ioctl(unsigned int nr, long ret)
{
	if (!alioth_kgsl_want_trace(ret, false))
		return;

	pr_info("alioth: kgsl ioctl nr=%u ret=%ld pid=%d comm=%s\n",
		nr, ret, task_pid_nr(current), current->comm);
}

void alioth_kgsl_probe(const char *stage, long ret)
{
	if (!alioth_kgsl_want_trace(ret, true))
		return;

	pr_info("alioth: kgsl probe %s ret=%ld\n", stage ? stage : "?", ret);
}

/*
 * Stage markers for the kgsl open path.
 *
 * md_g49_7560cc5afbad_opt0000 (2026-12-11): kmsg stops dead 0.03 s after
 * surfaceflinger exec'd, and there is no "alioth: kgsl open" line.  That line
 * is printed when open() *returns*, so "hung inside open" and "never called
 * open" produce the same dump.  These markers are printed unconditionally and
 * before the call they name, so the last one in a dump is the stage that hung.
 * Removed together with the rest of the forensic probes (AGENTS 6.3).
 */
static u8 alioth_kgsl_stage_code(const char *stage)
{
	static const struct {
		const char *name;
		u8 code;
	} map[] = {
		{ "enter", 20 }, { "private-create", 21 },
		{ "device-open", 22 }, { "process-private", 23 },
		{ "ftbl-init", 24 }, { "ftbl-start", 25 },
		{ "adreno-start", 26 }, { "pwr-aware", 27 },
		{ "gbif-halt", 28 }, { "gpu-fault", 29 },
		{ "rb-global", 30 }, { "mmu-start", 31 },
		{ "oob-set", 32 }, { "hfi-start", 33 },
		{ "state-active", 34 }, { "active-count-put", 35 },
		{ "device-open-done", 36 },
	};
	unsigned int i;

	if (!stage)
		return 0;
	for (i = 0; i < ARRAY_SIZE(map); i++)
		if (!strcmp(stage, map[i].name))
			return map[i].code;
	return 0;
}

void alioth_kgsl_open_stage(const char *stage)
{
	u8 code = alioth_kgsl_stage_code(stage);

	/* The kmsg snapshot writer stalls around the time the GPU starts, so
	 * mirror the stage into the SDAM progress bitmap (0xb4) as well: the
	 * next boot prints the union of every stage reached even if nothing
	 * else landed.  The 8 B reset note is for reset-path codes only. */
	if (code)
		alioth_reset_note(code);
	pr_err("alioth: kgsl open-stage %s pid=%d comm=%s\n",
		stage ? stage : "?", task_pid_nr(current), current->comm);
}

/* Called first thing in setup_arch(): read the gate, reset if it names the
 * entry point.  A site other than 0 keeps running, so the same image can be
 * asked about any single point just by patching the digit.
 */
void __init alioth_probe_start(void)
{
	alioth_probe_level = alioth_gate_level();
	if (alioth_probe_level == 0)
		alioth_probe_reset();
}

/* Called at each site inside setup_arch(); resets only for the chosen one.
 * Resetting here means "this point was reached"; a gate that names a point
 * the kernel never gets to is indistinguishable from "no gate", which is why
 * the end of setup_arch() keeps an unconditional probe.
 */
void alioth_probe_site(int level)
{
	if (level != alioth_probe_level)
		return;

	alioth_probe_reset();
}

/*
 * The block layer can block indefinitely if the storage driver is the thing
 * that hung, so the write runs on its own thread and the caller only waits
 * for a bounded time.
 */
static int alioth_writer_thread(void *unused)
{
	struct block_device *bdev;
	size_t len;
	int ret;

	bdev = alioth_target_ensure();	/* outside alioth_log_lock */
	mutex_lock(&alioth_log_lock);
	memcpy(alioth_logbuf, alioth_hdr, sizeof(alioth_hdr) - 1);
	len = sizeof(alioth_hdr) - 1 + alioth_collect_log();
	len = alioth_snapshot_seal(alioth_logbuf, len, ALIOTH_LOG_MAX);

	ret = alioth_write_oops(bdev, alioth_logbuf, len);
	WRITE_ONCE(alioth_write_ret, ret);
	mutex_unlock(&alioth_log_lock);
	complete(&alioth_write_done);

	return 0;
}

static int alioth_bootlog_thread(void *unused)
{
	struct task_struct *writer;

	ssleep(ALIOTH_BOOTLOG_TIMEOUT);

	/* Deferred probes have run by now, so this repaint has the full log. */
	if (alioth_screen_mode) {
		if (alioth_probe_level == ALIOTH_SCREEN_DT)
			alioth_screen_dt();
		else if (alioth_probe_level == ALIOTH_SCREEN_DEVS)
			alioth_screen_devs();
		else if (alioth_probe_level == ALIOTH_SCREEN_RETRY)
			alioth_screen_retry();
		else if (alioth_probe_level == ALIOTH_SCREEN_DEPS)
			alioth_screen_deps();
		else
			alioth_screen_show(alioth_probe_level);
		return 0;
	}

	pr_emerg("alioth-bootlog: saving log (system_state=%d)\n", system_state);

	writer = kthread_run(alioth_writer_thread, NULL, "alioth-logw");
	if (!IS_ERR(writer))
		wait_for_completion_timeout(&alioth_write_done,
					    ALIOTH_WRITE_BUDGET * HZ);

	if (READ_ONCE(alioth_write_ret) == ALIOTH_WRITE_SKIPPED)
		pr_emerg("alioth-bootlog: NO_PARTITION_IO, snapshot NOT written\n");
	pr_emerg("alioth-bootlog: write ret=%d (1=skipped, 0=written, <0=errno)\n",
		 READ_ONCE(alioth_write_ret));

	/*
	 * Stay put instead of resetting: the device is then reachable from
	 * recovery to read the partition back, and a white splash is the
	 * visible mark that this thread ran at all.
	 */
	alioth_paint(ALIOTH_SIGNAL_COLOR);

	return 0;
}

/*
 * Which DT did this boot actually use?
 *
 * DT-only iterations do not change the kernel version string, and a dump left
 * over from the previous run has already been mistaken for a fresh one twice.
 * Stamp every dump with a checksum of the FDT the kernel booted with, so a
 * dump can be tied to the exact DT that produced it.
 */
static u32 alioth_dtb_stamp(void)
{
	const u8 *p = (const u8 *)initial_boot_params;
	u32 total, sum = 0, i;

	if (!p || be32_to_cpup((const __be32 *)p) != 0xd00dfeed)
		return 0;

	total = be32_to_cpup((const __be32 *)(p + 4));
	for (i = 0; i < total; i++)
		sum = sum * 31 + p[i];

	return sum;
}

/*
 * Colour-bar probe for gate 49.
 *
 * The display chain reports itself healthy (panel initialised, pp_done every
 * frame, no underflow) yet the screen shows fast moving colour noise.  Paint
 * eight SMPTE-ish bars straight into the console framebuffer and clean the
 * cache: if the panel shows the bars the whole DPU/DSI/DSC/panel path carries
 * what we write, and the noise is about what was in the buffer before; if it
 * still shows noise the corruption happens between the buffer and the panel.
 */
#if IS_ENABLED(CONFIG_FB)
/*
 * 6.1 keeps registered_fb[] private to drivers/video/fbdev/core (fb_internal.h
 * is not visible here), but this is built-in code, so the symbol is linkable.
 */
extern struct fb_info *registered_fb[FB_MAX];

static const u32 alioth_bar_colors[] = {
	0x00ffffff, 0x00ffff00, 0x0000ffff, 0x0000ff00,
	0x00ff00ff, 0x00ff0000, 0x000000ff, 0x00000000,
};

static bool alioth_fb_bars_done;

/*
 * Whole-screen solid colour.  Memory only, no block I/O: the panel keeps
 * scanning this buffer even if every I/O path is stuck, so the colour on
 * screen is a liveness signal that survives a dead block layer.
 */
static void alioth_fb_fill(u32 color)
{
	struct fb_info *info = registered_fb[0];
	size_t size;
	unsigned int y;

	if (!info || !info->screen_buffer || !info->fix.line_length)
		return;

	for (y = 0; y < info->var.yres; y++) {
		u32 *line = (u32 *)(info->screen_buffer +
				    (size_t)y * info->fix.line_length);

		memset32(line, color, info->var.xres);
	}

	size = (size_t)info->fix.line_length * info->var.yres;
	dcache_clean_inval_poc((unsigned long)info->screen_buffer,
			       (unsigned long)info->screen_buffer + size);
}

/*
 * Gate 46/48/49 are used on a phone that must keep looking like a phone.
 * The panel goes black the moment the display driver takes over, so seed
 * the fbdev buffer with a logo and force a first commit.
 *
 * The vendor 4.19 kernel does NOT read a full-screen framebuffer out of
 * cont_splash_region: it keeps a 113x124 BGR888 charging logo in splash.h
 * and paints it through an MDP pipe at the centre of the panel.  Reading
 * 0x9c000000 as a linear ARGB framebuffer (the previous approach) produced
 * an all-0xFFFFFFFF frame, i.e. a white screen.  Reproduce the vendor logo
 * in the fbdev buffer instead, and keep a scan of the splash region as a
 * probe so a later run can tell whether ABL ever left a full-screen logo
 * there.
 */
void alioth_fbdev_splash(struct fb_info *fbi)
{
	u32 *src = (u32 *)__va(ALIOTH_SPLASH_PHYS);
	unsigned int w, h;
	unsigned long start, bytes;

	if (alioth_paint_enabled())
		return;
	if (!fbi || !fbi->screen_buffer || !fbi->fix.line_length)
		return;

	w = min_t(unsigned int, fbi->var.xres, ALIOTH_SCREEN_W);
	h = min_t(unsigned int, fbi->var.yres, ALIOTH_SCREEN_H);

	/* Probe: is there any non-white content in the ABL splash region? */
	{
		u32 *f = src;
		unsigned int frame = (unsigned int)ALIOTH_SCREEN_W * ALIOTH_SCREEN_H;
		unsigned int nz = 0;
		unsigned int i;

		for (i = 0; i < frame; i += 4096)
			if (f[i])
				nz++;

		pr_info("alioth: splash frame0 %08x %08x ... %08x nz=%u/%u\n",
			f[0], f[1], f[frame - 1], nz, frame / 4096);
		pr_info("alioth: splash frame1 %08x | frame2 %08x | frame3 %08x\n",
			f[frame], f[2 * frame], f[3 * frame]);

		/* 64 KiB scan over the whole 35 MiB region for a non-0xFF pixel. */
		{
			u32 *p = src;
			unsigned int words = ALIOTH_SPLASH_BYTES / sizeof(u32);
			unsigned int found = 0;

			for (i = 0; i < words; i += 16384) {
				if (p[i] != 0xffffffffU) {
					pr_info("alioth: splash scan off=0x%lx val=%08x\n",
						(unsigned long)i * sizeof(u32), p[i]);
					found++;
					if (found >= 8)
						break;
				}
			}
			if (!found)
				pr_info("alioth: splash scan all-white\n");
		}
	}

	/* Background black, then the vendor logo centred (BGR888 -> ARGB8888). */
	{
		u32 *fb = (u32 *)fbi->screen_buffer;
		unsigned int stride = fbi->fix.line_length / sizeof(u32);
		unsigned int x0, y0, lx, ly, lw, lh;
		unsigned int x, y;

		for (y = 0; y < h; y++) {
			u32 *dst = fb + (size_t)y * stride;
			for (x = 0; x < w; x++)
				dst[x] = 0xff000000U;	/* ARGB: opaque black */
		}

		lw = min_t(unsigned int, ALIOTH_LOGO_W, w);
		lh = min_t(unsigned int, ALIOTH_LOGO_H, h);
		x0 = (w - lw) / 2;
		y0 = (h - lh) / 2;
		for (ly = 0; ly < lh; ly++) {
			u32 *dst = fb + (size_t)(y0 + ly) * stride + x0;
			const u8 *row = alioth_splash_logo +
					(size_t)ly * ALIOTH_LOGO_W * 3;
			for (lx = 0; lx < lw; lx++) {
				u8 b = row[lx * 3 + 0];
				u8 g = row[lx * 3 + 1];
				u8 r = row[lx * 3 + 2];
				dst[lx] = 0xff000000U | ((u32)r << 16) |
					  ((u32)g << 8) | (u32)b;
			}
		}
	}

	start = (unsigned long)fbi->screen_buffer;
	bytes = (size_t)fbi->fix.line_length * h;
	dcache_clean_inval_poc(start, start + bytes);

	pr_info("alioth: fbdev seeded with vendor logo %ux%u on %ux%u\n",
		ALIOTH_LOGO_W, ALIOTH_LOGO_H, w, h);
}

static void alioth_fb_bars(void)
{
	struct fb_info *info = registered_fb[0];
	unsigned int x, y, bars = ARRAY_SIZE(alioth_bar_colors);
	size_t size;

	if (!info || !info->screen_buffer || !info->fix.line_length)
		return;

	for (y = 0; y < info->var.yres; y++) {
		u32 *line = (u32 *)(info->screen_buffer +
				    (size_t)y * info->fix.line_length);

		for (x = 0; x < info->var.xres; x++)
			line[x] = alioth_bar_colors[(u64)x * bars / info->var.xres];
	}

	size = (size_t)info->fix.line_length * info->var.yres;
	dcache_clean_inval_poc((unsigned long)info->screen_buffer,
			       (unsigned long)info->screen_buffer + size);

	/*
	 * Read the buffer back a few frames later.  If the DPU's DSC encoder
	 * really compresses and writes its output back into this scanout buffer
	 * the words will no longer be the bars painted above; if they still are,
	 * nothing but us has touched the buffer and the compressed stream never
	 * reaches the pingpong.
	 */
	alioth_spin_ms(50);
	{
		u32 *p0 = (u32 *)info->screen_buffer;
		u32 *p1 = (u32 *)(info->screen_buffer +
				  (size_t)1200 * info->fix.line_length);

		dcache_inval_poc((unsigned long)p0, (unsigned long)p0 + 16);
		dcache_inval_poc((unsigned long)p1, (unsigned long)p1 + 16);
		pr_info("alioth: fb rb %08x %08x %08x %08x | %08x %08x %08x %08x\n",
			p0[0], p0[1], p0[2], p0[3], p1[0], p1[1], p1[2], p1[3]);
	}

	if (!alioth_fb_bars_done) {
		alioth_fb_bars_done = true;
		pr_info("alioth: fb bars %ux%u bpl=%u bpp=%u smem=0x%lx\n",
			info->var.xres, info->var.yres,
			info->fix.line_length, info->var.bits_per_pixel,
			info->fix.smem_start);
	}
}
#else
static void alioth_fb_bars(void) { }
static void alioth_fb_fill(u32 color) { }
#endif

/*
 * Register map probe for gate 49.
 *
 * The vendor 4.19 DSI register map is shifted by four bytes against upstream's
 * dsi.xml.h (vendor: TRIG_CTRL 0x84, ERR_INT_MASK0 0x10c, CLK_CTRL 0x11c;
 * upstream: 0x80, 0x108, 0x118).  If the hardware follows the vendor map then
 * every command-mode stream register we program (WORD_COUNT, stream TOTAL,
 * compression control) lands on the wrong register and the panel decodes
 * nonsense while the DPU side still looks perfectly healthy.
 *
 * The bootloader has already brought this exact panel up, so dump the DSI and
 * DSC blocks before our driver touches them: the stream control register it
 * programmed contains the DCS long-write data type (0x39) in bits 8..13, which
 * tells us unambiguously whether that register sits at 0x54 or 0x58.
 */
#define ALIOTH_DSI0_BASE	0x0ae94000UL
#define ALIOTH_DSI0_PHY_BASE	0x0ae94400UL	/* phy + lane + pll, 0x800 bytes */

static void alioth_reg_dump(const char *name, phys_addr_t base, unsigned int len)
{
	void __iomem *va;
	unsigned int off;

	va = ioremap(base, len);
	if (!va) {
		pr_info("alioth: %s ioremap failed\n", name);
		return;
	}

	for (off = 0; off < len; off += 4) {
		u32 v = readl_relaxed(va + off);

		if (v)
			pr_info("alioth: %s+0x%03x = 0x%08x\n", name, off, v);
	}

	iounmap(va);
}

/*
 * The DSI PHY's analog settings and clock dividers differ from the
 * bootloader's working setup even though the PLL's decimal/frac/outdiv
 * registers are identical.  Snapshot the PHY block before the driver touches
 * it and replay it after the first modeset: if the panel then shows the
 * painted colour bars, the PHY configuration is what corrupts the link.
 */
#define ALIOTH_PHY_SNAP_LEN	0x480

static u32 alioth_phy_snap[ALIOTH_PHY_SNAP_LEN / 4];
static void __iomem *alioth_phy_va;

static void alioth_phy_snapshot(void)
{
	unsigned int i;

	alioth_phy_va = ioremap(ALIOTH_DSI0_PHY_BASE, ALIOTH_PHY_SNAP_LEN);
	if (!alioth_phy_va) {
		pr_info("alioth: phy snapshot ioremap failed\n");
		return;
	}

	for (i = 0; i < ARRAY_SIZE(alioth_phy_snap); i++)
		alioth_phy_snap[i] = readl_relaxed(alioth_phy_va + i * 4);
}

static int alioth_loop_dump_thread(void *unused)
{
	int i;
	int ret;

	for (i = 0; i < ALIOTH_LOOP_DUMP_TIMES; i++) {
		/* Worst case header (gate=-2147483648, opt=ffffffff) is ~92
		 * chars, so 128 leaves room; scnprintf truncates otherwise. */
		char live[128];
		size_t len, hlen;
		struct block_device *bdev;

		/* Busy-wait on CNTVCT rather than msleep(): on this port a thread
		 * that sleeps never comes back (that is also why every thread-based
		 * probe so far produced nothing), while the counter clearly runs.
		 * The first rounds are 200 ms apart: the crash being chased lands
		 * between UFS coming up (~0.7 s) and the first one-second tick. */
		if (i)
			alioth_spin_ms(i < 20 ? 200 : 1000);

		alioth_probe_state();
		pr_info("alioth: dump %d dtb=%08x\n", i, alioth_dtb_stamp());

		/* First round only: the bootloader's own DSI/DSC setup is still in
		 * place, so this is the reference for the register layout.  The DPU
		 * blocks must not be read this early - their power domain is still
		 * off and the read hangs the interconnect (95fdd392c), so those are
		 * only dumped after our own modeset. */
		if (!i) {
			alioth_phy_snapshot();
			alioth_reg_dump("dsi0", ALIOTH_DSI0_BASE, 0x1c0);
			alioth_reg_dump("dsi0b", ALIOTH_DSI0_BASE + 0x2a0, 0x30);
			alioth_reg_dump("phy0", ALIOTH_DSI0_PHY_BASE, 0x800);
		}

		/* Same block once the driver has finished its first modeset, so the
		 * two dumps can be diffed register by register.  The DPU blocks cannot
		 * be read from here: their interconnect access is only alive inside the
		 * DPU driver's own register windows, a read from this thread hangs the
		 * bus (the 17e5f533c boot died in round 5). */
		if (i == 5) {
			alioth_reg_dump("dsi0m", ALIOTH_DSI0_BASE, 0x1c0);
			alioth_reg_dump("dsi0mb", ALIOTH_DSI0_BASE + 0x2a0, 0x30);
			alioth_reg_dump("phy0m", ALIOTH_DSI0_PHY_BASE, 0x800);
		}

		/*
		 * The round number and the monotonic clock come from the writer
		 * itself, not from the log: if printk ever freezes while the
		 * kernel keeps running, the header still advances.
		 */
		hlen = scnprintf(live, sizeof(live),
				 "==== alioth bootlog ==== round=%d t=%us dtb=%08x"
				 " gate=%d opt=%04x\n",
				 i, (unsigned int)ktime_get_seconds(),
				 alioth_dtb_stamp(), alioth_probe_level,
				 ALIOTH_OPT_BITS());
		alioth_bbl(ALIOTH_BBL_ROUND_HDR, i);
		bdev = alioth_target_ensure();	/* outside alioth_log_lock */
		mutex_lock(&alioth_log_lock);
		memcpy(alioth_logbuf, live, hlen);
		len = hlen + alioth_collect_log_at(hlen);
		len = alioth_snapshot_seal(alioth_logbuf, len,
					   ALIOTH_LOG_MAX);
			alioth_bbl(ALIOTH_BBL_ROUND_COLLECT, len);
		alioth_ladder(ALIOTH_BBL_ROUND_COLLECT, len);
		alioth_bbl(ALIOTH_BBL_ROUND_WRITE_IN, len);
		alioth_ladder(ALIOTH_BBL_ROUND_WRITE_IN, len);
		ret = alioth_write_oops(bdev, alioth_logbuf, len);
		WRITE_ONCE(alioth_write_ret, ret);
		alioth_bbl(ALIOTH_BBL_ROUND_WRITE_OUT, ret);
		alioth_ladder(ALIOTH_BBL_ROUND_WRITE_OUT, ret);
		mutex_unlock(&alioth_log_lock);

		/* Last in the round on purpose: fbcon redraws its text on every
		 * printk above, so the bars have to be the final thing written to
		 * the scanout buffer. */
		if (alioth_paint_enabled())
			alioth_fb_bars();
	}

	return 0;
}

/*
 * Independent liveness probe for the gate-49 blind spot.
 *
 * The loop writer used to stop at round 11 (~3.8 s), right after vold and
 * `vdc checkpoint` start, no matter whether the minidump handle is cached
 * or printk is kept off the console.  This thread busy-waits (so it does not
 * depend on timers either) and writes one snapshot per beat into a slot of
 * its own, so the earlier snapshots survive.  If a slot holds only the
 * "start" marker, the kmsg walk under it is what hung; if a slot is missing
 * altogether, the kernel or the block layer was gone by that beat.
 *
 * Layout of the ALIOTH_DUMP_WINDOW (20 MiB) window:
 *
 *	[0, 2 MiB)		live slot, rewritten every round by the loop
 *				writer, so it always holds the newest snapshot
 *	[2 MiB + n * 2 MiB)	beat n, one full snapshot per beat
 *
 * A snapshot is the newest 2 MiB kmsg window (CONFIG_LOG_BUF_SHIFT=21).  A
 * single kmsg_dump_get_buffer() call returns the newest records that fit;
 * the old loop appended further calls, which walk further back and therefore
 * produced the newest text first and older text after it.
 */
static char alioth_latebuf[ALIOTH_LOG_MAX];

/* Seconds after this thread starts: dense early, because the loop writer's
 * own blind spot was 5-15 s, then sparse, because composer execs at ~10 s on
 * a clean /data and ~102 s on a dirty one. */
static const unsigned int alioth_late_at[] = {
	5, 10, 15, 25, 40, 60, 85, 115, 150,
};

#define ALIOTH_LATE_STRIDE	ALIOTH_LOG_MAX
#define ALIOTH_LATE_OFF(i)	(ALIOTH_LOG_MAX + ((i) - 1) * ALIOTH_LATE_STRIDE)

static unsigned int alioth_late_slots(void)
{
	u64 part = READ_ONCE(alioth_dump_bytes);
	u64 slots;

	/* The degraded 16 MiB oops fallback puts live snapshots at 2 MiB,
	 * exactly where late slot 1 would go; it gets no late slots. */
	if (READ_ONCE(alioth_dump_live_off))
		return 0;
	if (!part)
		return ARRAY_SIZE(alioth_late_at);	/* unknown: assume it fits */
	if (part <= ALIOTH_LOG_MAX)
		return 0;

	slots = (part - ALIOTH_LOG_MAX) / ALIOTH_LATE_STRIDE;
	if (slots > ARRAY_SIZE(alioth_late_at))
		slots = ARRAY_SIZE(alioth_late_at);

	return (unsigned int)slots;
}

static int alioth_late_dump_thread(void *unused)
{
	static const u32 beat_colors[] = {
		0x00ff0000,	/* red   */
		0x0000ff00,	/* green */
		0x000000ff,	/* blue  */
	};
	unsigned int start = (unsigned int)ktime_get_seconds();
	unsigned int i;

	/* The live slot ends exactly where the snapshot area starts. */
	BUILD_BUG_ON(ALIOTH_LATE_OFF(1) != ALIOTH_OOPS_OFFSET);

	for (i = 0; i < ARRAY_SIZE(alioth_late_at); i++) {
		/* int, because the header prints it with %d (clang 16 + WERROR
		 * rejects %d against an unsigned int argument). */
		int beat = (int)i + 1;
		unsigned int now, want;
		char hdr[192];
		size_t hlen, len;
		loff_t off = ALIOTH_LATE_OFF(beat);
		struct block_device *bdev;

		if (alioth_opt(ALIOTH_OPT_NO_PARTITION_IO))
			break;

		want = start + alioth_late_at[i];
		now = (unsigned int)ktime_get_seconds();
		if (want > now)
			alioth_spin_ms((want - now) * 1000);

		bdev = alioth_dump_target();
		if (!bdev)
			bdev = alioth_target_ensure();
		if (!bdev)
			continue;
		/* Recomputed every beat: a smaller target must never be
		 * written past its end. */
		if (i >= alioth_late_slots())
			break;

		/* Paint first: the colour proves the CPU still runs even if the
		 * block write below never returns. */
		if (alioth_paint_enabled())
			alioth_fb_fill(beat_colors[i % ARRAY_SIZE(beat_colors)]);
		/*
		 * Marker before the kmsg walk: if only "start" reaches the
		 * partition, the kmsg dump spinlock is what the loop writer
		 * died on; if nothing arrives, the kernel was gone before
		 * this beat.
		 */
		hlen = scnprintf(hdr, sizeof(hdr),
				 "==== late %d start t=%us dtb=%08x"
				 " gate=%d opt=%04x ====\n", beat,
				 (unsigned int)ktime_get_seconds(),
				 alioth_dtb_stamp(), alioth_probe_level,
				 ALIOTH_OPT_BITS());
		alioth_bbl(ALIOTH_BBL_LATE_HDR, beat);
		alioth_write_bdev(bdev, off, hdr, hlen);

		memcpy(alioth_latebuf, hdr, hlen);
		len = hlen + alioth_collect_log_buf(alioth_latebuf,
						    sizeof(alioth_latebuf) - hlen - 96 -
						    ALIOTH_SNAP_SEAL_BYTES,
						    hlen);
		len += scnprintf(alioth_latebuf + len,
				 sizeof(alioth_latebuf) - len,
				 "==== late %d done t=%us ====\n", beat,
				 (unsigned int)ktime_get_seconds());
		len = alioth_snapshot_seal(alioth_latebuf, len,
					   sizeof(alioth_latebuf));
		alioth_bbl(ALIOTH_BBL_LATE_COLLECT, len);
		alioth_ladder(ALIOTH_BBL_LATE_COLLECT, len);
		alioth_bbl(ALIOTH_BBL_LATE_WRITE_IN, len);
		alioth_ladder(ALIOTH_BBL_LATE_WRITE_IN, len);
		alioth_write_bdev(bdev, off, alioth_latebuf, len);
		alioth_bbl(ALIOTH_BBL_LATE_WRITE_OUT, len);
		alioth_ladder(ALIOTH_BBL_LATE_WRITE_OUT, len);
	}

	return 0;
}

/* Wall-clock second and pid of the display composer exec; 0 until then.
 * Set from the exec tracer (fs/exec.c) through alioth_note_exec(). */
static unsigned int alioth_display_exec_t;
static int alioth_display_pid;

void alioth_note_exec(const char *file, int pid)
{
	/* Unconditional progress milestone (snapshotted into SDAM slot D):
	 * counts execs regardless of what they are, so the last cross-reset
	 * record says how far userspace got before the machine stopped. */
	alioth_user_milestone();
	if (file && strstr(file, "composer-service")) {
		WRITE_ONCE(alioth_display_pid, pid);
		WRITE_ONCE(alioth_display_exec_t,
			   (unsigned int)ktime_get_seconds());
		/* The "missing DRM hotplug" theory was tested here (a kick was
		 * fired one second after exec and the composer did not move);
		 * it is dead, so nothing is scheduled any more. */
	}
}

/*
 * alioth 6.1 futex trace for the composer.
 *
 * The composer's main thread and one of its worker threads are both parked in
 * futex_wait() while none of the five HALs it owes ever gets registered, and
 * a kernel stack cannot tell a condvar wait from a mutex wait -- nor whether
 * anyone ever wakes the address.  Log the uaddr together with the 32-bit word
 * the waiter compared against, for the composer and for any task that holds
 * kgsl (the vendor EGL renderer may be another process), and log every wake
 * that targets a recorded address, whoever sends it.
 *
 * How to read the word:
 *   - bionic pthread mutex: bit0 = waiter flag, bits 1.. = owner tid << 1.
 *     owner == the waiter's own tid  => the waiter holds it, i.e. self
 *     deadlock; in that case it is really the owner field to trust.
 *   - pthread condvar: the word is futex_seq/futex_waiters, no owner in it.
 *
 * Volume: the whole trace has a fixed budget so a misbehaving client cannot
 * wash the 2 MiB ring away.
 */
#define ALIOTH_FUTEX_ADDRS	16
static unsigned long alioth_futex_addr[ALIOTH_FUTEX_ADDRS];
static int alioth_futex_nr;
static atomic_t alioth_futex_budget = ATOMIC_INIT(600);

static bool alioth_futex_is_ours(int tgid)
{
	return tgid == READ_ONCE(alioth_display_pid) || alioth_kgsl_is_tgid(tgid);
}

bool alioth_is_display_tgid(int tgid)
{
	return tgid && tgid == READ_ONCE(alioth_display_pid);
}

void alioth_futex_wait(unsigned long uaddr, unsigned int op)
{
	u32 val = 0;
	int tgid = task_tgid_vnr(current);
	int i;

	if (!alioth_futex_is_ours(tgid))
		return;
	if (atomic_dec_if_positive(&alioth_futex_budget) < 0)
		return;

	/* A fault here just loses the word, not the address. */
	if (get_user(val, (u32 __user *)uaddr))
		val = 0;

	for (i = 0; i < alioth_futex_nr; i++)
		if (alioth_futex_addr[i] == uaddr)
			break;
	if (i == alioth_futex_nr && i < ALIOTH_FUTEX_ADDRS)
		alioth_futex_addr[alioth_futex_nr++] = uaddr;

	/*
	 * The address alone only says *which* global; the call site says why the
	 * thread is stuck there.  pt_regs holds the user return address of the
	 * svc, so log pc/lr together with the executable's mapping base
	 * (start_code) -- subtracting it locally recovers the vaddr in the
	 * binary even with ASLR on.
	 */
	{
		struct pt_regs *regs = task_pt_regs(current);
		unsigned long pc = regs ? regs->pc : 0;
		unsigned long lr = regs ? regs->regs[30] : 0;
		unsigned long base = current->mm ? current->mm->start_code : 0;

		char frames[128];
		unsigned long fp = regs ? regs->regs[29] : 0;
		unsigned long sp = regs ? regs->sp : 0;
		int k, off = 0;

		/* Android builds with frame pointers, so the x29 chain from the
		 * syscall frame reaches libc -> libc++ -> libsdm -> composer.
		 * pc/lr only ever point into libc (the svc return site). */
		off += scnprintf(frames + off, sizeof(frames) - off, " pc=0x%lx lr=0x%lx", pc, lr);
		for (k = 0; k < 8 && fp && off < (int)sizeof(frames) - 20; k++) {
			unsigned long nxt, ret;

			if (fp < sp || fp - sp > (1UL << 20) || (fp & 7))
				break;
			if (get_user(nxt, (unsigned long __user *)fp) ||
			    get_user(ret, (unsigned long __user *)(fp + 8)))
				break;
			off += scnprintf(frames + off, sizeof(frames) - off,
					 " u%d=0x%lx", k, ret);
			fp = nxt;
		}

		pr_info("alioth: futex wait uaddr=0x%lx val=0x%08x op=0x%x pid=%d tgid=%d comm=%s code=0x%lx%s\n",
			uaddr, val, op, task_pid_nr(current), tgid, current->comm,
			base, frames);
	}
}

void alioth_futex_wake(unsigned long uaddr, int nwoken)
{
	int tgid = task_tgid_vnr(current);
	int i;

	if (nwoken <= 0)
		return;

	/* Log if this wake targets a recorded address (whoever sends it), or if
	 * the sender itself is one of our tasks (so the whole wake graph of the
	 * composer is visible, not just the wakes aimed at the stuck thread). */
	for (i = 0; i < alioth_futex_nr; i++)
		if (alioth_futex_addr[i] == uaddr)
			break;
	if (i == alioth_futex_nr && !alioth_futex_is_ours(task_tgid_vnr(current)))
		return;
	if (atomic_dec_if_positive(&alioth_futex_budget) < 0)
		return;

	pr_info("alioth: futex wake uaddr=0x%lx nwoken=%d pid=%d tgid=%d comm=%s\n",
		uaddr, nwoken, task_pid_nr(current), tgid, current->comm);
}

/*
 * A thread the composer creates and loses again between two one-second task
 * samples (the SyncTask worker's start-up handshake is the prime suspect for
 * the main thread's condvar wait) never shows up in alioth_show_tasks(), so
 * log births and exits of the composer's threads directly.
 */
void alioth_task_born(struct task_struct *p)
{
	int tgid = task_tgid_vnr(p);

	if (!alioth_futex_is_ours(tgid))
		return;
	if (atomic_dec_if_positive(&alioth_futex_budget) < 0)
		return;
	pr_info("alioth: thread born pid=%d tgid=%d comm=%s\n",
		task_pid_nr(p), tgid, p->comm);
}

void alioth_futex_requeue(unsigned long uaddr1, unsigned long uaddr2, int ret)
{
	int tgid = task_tgid_vnr(current);
	int i;

	for (i = 0; i < alioth_futex_nr; i++)
		if (alioth_futex_addr[i] == uaddr1 || alioth_futex_addr[i] == uaddr2)
			break;
	if (i == alioth_futex_nr && !alioth_futex_is_ours(tgid))
		return;
	if (atomic_dec_if_positive(&alioth_futex_budget) < 0)
		return;

	pr_info("alioth: futex requeue uaddr1=0x%lx uaddr2=0x%lx ret=%d pid=%d tgid=%d comm=%s\n",
		uaddr1, uaddr2, ret, task_pid_nr(current), tgid, current->comm);
}

static atomic_t alioth_drm_event_budget = ATOMIC_INIT(400);

void alioth_drm_event(const char *what, const char *detail)
{
	if (atomic_dec_if_positive(&alioth_drm_event_budget) < 0)
		return;
	pr_info("alioth: drm event %s %s\n", what ? what : "?",
		detail ? detail : "");
}

void alioth_clone_fail(long err)
{
	int tgid = task_tgid_vnr(current);

	if (!alioth_futex_is_ours(tgid))
		return;
	if (atomic_dec_if_positive(&alioth_futex_budget) < 0)
		return;
	pr_info("alioth: clone fail pid=%d tgid=%d err=%ld comm=%s\n",
		task_pid_nr(current), tgid, err, current->comm);
}

void alioth_task_exit(long code)
{
	int tgid = task_tgid_vnr(current);

	if (!alioth_futex_is_ours(tgid))
		return;
	if (atomic_dec_if_positive(&alioth_futex_budget) < 0)
		return;
	pr_info("alioth: thread exit pid=%d tgid=%d code=%ld comm=%s\n",
		task_pid_nr(current), tgid, code, current->comm);
}

/*
 * The composer service stops logging in the middle of HWCSession::Init and
 * never registers any of the five HALs it provides, so SurfaceFlinger sits in
 * getService() for vendor.display.config@2.0 forever.  Whether that is a
 * userspace deadlock or a syscall that never returns cannot be told from the
 * log alone, so print the kernel stack of every vendor display task a few
 * times after composer starts.  Userland start shifts with /data fsck: ~10 s
 * on a clean fs, ~102 s on a dirty one (fsck.f2fs 93 s).  Absolute time
 * windows therefore miss it; sample relative to the exec marker instead.
 */
static void alioth_show_tasks(void)
{
	struct task_struct *g, *p;
	unsigned int n = 0;

	pr_info("alioth: task dump t=%us\n",
		(unsigned int)ktime_get_seconds());

	rcu_read_lock();
	for_each_process_thread(g, p) {
		int composer_pid = READ_ONCE(alioth_display_pid);
		bool want = false;

		/* Every thread of the composer process, including threads that
		 * renamed themselves with prctl(PR_SET_NAME) -- the layer-stitch
		 * SyncTask worker is exactly such a thread and would be missed
		 * by a comm-prefix match. */
		if (composer_pid && task_tgid_vnr(p) == composer_pid)
			want = true;
		/* Same for every thread of a process that holds kgsl: the real
		 * renderer behind /dev/kgsl-3d0 may well be another process
		 * (the GL/EGL blob's own worker), and its tgid is the only
		 * handle we have on it. */
		if (alioth_kgsl_is_tgid(task_tgid_vnr(p)))
			want = true;
		if (!strncmp(p->comm, "surfaceflinger", 14))
			want = true;
		if (!want)
			continue;
		pr_info("alioth: task %s pid=%d tgid=%d state=%ld\n",
			p->comm, task_pid_nr(p), task_tgid_vnr(p),
			(long)READ_ONCE(p->__state));
		sched_show_task(p);
		n++;
	}
	rcu_read_unlock();

	if (!n)
		pr_info("alioth: no display task at t=%us\n",
			(unsigned int)ktime_get_seconds());
}

static int alioth_taskdump_thread(void *unused)
{
	/* Seconds after composer exec to dump the display tasks. */
	static const unsigned int after[] = {
		1, 2, 3, 4, 5, 6, 8, 10, 12, 15, 20, 25,
		30, 45, 60,
	};
	/* Fallback absolute times if the exec marker never appears. */
	static const unsigned int fallback[] = {
		12, 20, 75, 105, 110, 115,
	};
	unsigned int next = 0;
	unsigned int base = 0;
	unsigned int i;

	/* 260 iterations at 500 ms only reach ~130 s, while composer can exec
	 * at ~102 s on a dirty /data; the +30/+45/+60 s samples therefore need
	 * the loop to live ~200 s. */
	for (i = 0; i < 400; i++) {
		unsigned int t, exec_t;

		alioth_spin_ms(500);
		t = (unsigned int)ktime_get_seconds();
		exec_t = READ_ONCE(alioth_display_exec_t);

		if (!base && exec_t) {
			base = exec_t;
			pr_info("alioth: composer exec at t=%us, sampling relative\n",
				base);
		}

		if (base) {
			while (next < ARRAY_SIZE(after) &&
			       t >= base + after[next]) {
				alioth_show_tasks();
				next++;
			}
			if (next >= ARRAY_SIZE(after))
				break;
		} else if (t >= 150) {
			/* Exec marker never seen: use absolute fallback. */
			static unsigned int fb_next;
			while (fb_next < ARRAY_SIZE(fallback) &&
			       t >= fallback[fb_next]) {
				alioth_show_tasks();
				fb_next++;
			}
		}
	}

	return 0;
}

/*
 * Auto-exit for the 31.6 s source A/B: if the SError is gone, a round would
 * otherwise stay alive indefinitely and the host tracker would time out.
 * At 75 s call kernel_restart(), which writes the ver=10 shutdown record to
 * slot F (sdown) -- the next boot then reports "sdown" instead of "spanic".
 */
#define ALIOTH_AUTO_EXIT_MS	75000

/*
 * One line per second: the last beat in the ring is the wall clock at which
 * the machine stopped, without needing the (possibly stuck) dump writer.
 */
static int alioth_beat_thread(void *unused)
{
	int i;

	for (i = 1; i <= 220; i++) {
		alioth_spin_ms(1000);
		pr_info("alioth: hb %d t=%us stage=%d addr=%px phys=%llx\n", i,
			(unsigned int)ktime_get_seconds(), alioth_last_stage,
			alioth_free_addr, (unsigned long long)alioth_free_phys);
		/*
		 * The dedicated auto-exit kthread is a single task; if its CPU
		 * wedges, a healthy round never ends (22ec AE: "auto-exit
		 * armed" present, hb 150, no "auto-exit at").  This thread is
		 * the one that still runs, so check the bound here too using
		 * the architected counter instead of jiffies/ktime.
		 */
		if (alioth_opt(ALIOTH_OPT_AUTO_EXIT) &&
		    alioth_counter_sec() >= ALIOTH_AUTO_EXIT_MS / 1000) {
			pr_err("alioth: auto-exit at %ums, restarting\n",
			       ALIOTH_AUTO_EXIT_MS);
			kernel_restart("alioth-auto");
		}
	}

	return 0;
}

/*
 * Why did the previous boot stop?
 *
 * The vendor kernel read /chosen:pureason (early_init_dt_check_for_powerup_reason)
 * and exposed it as /sys/bootinfo/powerup_reason; 6.1 dropped all of that, so
 * after a hang-and-reset we could only guess.  ABL still supplies the value and
 * alioth_dtb.c now copies it into the built-in tree, so print it first thing:
 * a boot that ends in the watchdog shows the reason on the next attempt.
 */
static void __init alioth_report_powerup_reason(void)
{
	struct device_node *chosen;
	const __be32 *prop;
	int len;

	chosen = of_find_node_by_path("/chosen");
	if (!chosen)
		return;

	prop = of_get_property(chosen, "pureason", &len);
	if (prop && len >= 4)
		pr_info("alioth: pureason=0x%08x (previous reset reason)\n",
			be32_to_cpup(prop));
	else
		pr_info("alioth: no pureason in /chosen\n");

	of_node_put(chosen);
}

/*
 * Who owns the APSS watchdog?  notes/retro-reset.md: the bootloader arms
 * qcom,wdt@17c10000, the vendor kernel pets it from drivers/soc/qcom/
 * watchdog_v2.c, and that file was never ported -- so on this tree a hung
 * kernel is reset ~30 s later with nothing to show for it.  Print whether the
 * node is even bound; deliberately no MMIO here (a read of an unclocked block
 * is what wedged the bus before).
 */
static void __init alioth_report_wdt(void)
{
	struct device_node *np;
	struct platform_device *pdev;
	const char *name = "none";

	np = of_find_compatible_node(NULL, NULL, "qcom,msm-watchdog");
	if (!np)
		return;

	pdev = of_find_device_by_node(np);
	if (pdev) {
		if (pdev->dev.driver)
			name = pdev->dev.driver->name;
		put_device(&pdev->dev);
	}

	pr_info("alioth: wdt %pOFn inserted=%d bound=%s\n", np,
		of_device_is_available(np), name);

	/*
	 * Opt-in register read (alioth.opt=0080).  notes/reset-source2.md:
	 * 0x17c10000 is RST 0x04 / EN 0x08 / STS 0x0C / BARK 0x10 / BITE 0x14,
	 * lives in the always-on domain (no clk/regulator/pm_runtime anywhere in
	 * the vendor driver, the timer block next door is touched every tick),
	 * and STS.bit0 latches "the watchdog bit" -- the one datum that says
	 * whether the previous reset came from the dog.  Kept behind an option
	 * bit anyway: it would be the earliest MMIO this tree touches, and an
	 * unclocked read is a known way to lose a boot.
	 */
	if (ALIOTH_OPT(ALIOTH_OPT_WDT_READ)) {
		struct resource res;
		void __iomem *base;

		if (!of_address_to_resource(np, 0, &res)) {
			base = ioremap(res.start, resource_size(&res));
			if (base) {
				pr_info("alioth: wdt regs base=%pa rst=%08x en=%08x sts=%08x bark=%08x bite=%08x\n",
					&res.start,
					readl_relaxed(base + 0x04),
					readl_relaxed(base + 0x08),
					readl_relaxed(base + 0x0c),
					readl_relaxed(base + 0x10),
					readl_relaxed(base + 0x14));
				iounmap(base);
			} else {
				pr_info("alioth: wdt ioremap failed\n");
			}
		}
	}

	of_node_put(np);
}

/*
 * A black box that survives the reset.
 *
 * The PMIC keeps its SDAM (scratch memory) powered across a PMIC-watchdog
 * power-cycle, while everything in the AP's DDR is lost (measured: the boot
 * counter reads 1 on every boot, notes/reboot-investigation.md 3.9).  A
 * single 16 B record is enough for the one thing no dump could ever tell us:
 * how far the heartbeat got before the machine stopped.  Cheap enough to
 * write once a second -- it is SPMI, not storage, so a stalled block layer
 * cannot hide it.
 *
 * Offsets: qcom-spmi-sdam only accepts offsets from its own SDAM_MEM_START
 * (0x40) upwards; 0x40 is read-only and 0xe0 was past the end.  The two
 * writable slots below (0x50/0x60) are verified on the first write and
 * mirrored onto each other if only one of them is available.
 */
/*
 * SDAM v1: two alternating 16 B slots.  The old 4x u32 "ALOT" record could
 * tear -- a real dump showed gate=57 for a gate-49 image and a random beat
 * word.  Alternating slots plus a CRC let the reader throw away a torn slot
 * and still recover the last good record.
 *
 * [0]=0xA5 [1]=ver=1 [2..3]=seq LE [4..7]=t_ms LE [8..9]=issued_delta
 * [10..11]=completed_delta [12]=out_high [13]=EH/abort nibbles
 * [14]=host_reset/event nibbles [15]=crc8 over 0..14.
 * UFS counters stay zero in this package: it validates the channel first.
 */
#define ALIOTH_SDAM_V1_MAGIC	0xA5
#define ALIOTH_SDAM_V1_VER	1
/*
 * Slot layout.  The PMIC's SDAM is NOT ours alone, and the owner map has
 * to be read off the 4.19 tree that actually runs on this phone:
 *
 *   0x42       tri-led PBS_ARG (drivers/leds/leds-qti-tri-led.c:135),
 *              written by the vendor LED driver on every state change.
 *   0x81-0x94  the fuel gauge's parameter block (fg-gen4:
 *              SDAM_CYCLE_COUNT_OFFSET 0x81 + SDAM_FG_PARAM_LENGTH 20),
 *              which fg_gen4_clear_sdam() ZEROES whenever the cookie is
 *              not set.  0x91-0x92 is the learned capacity.
 *   0x95-0x98  the fuel gauge's 4-byte cookie (SDAM_COOKIE_OFFSET_4BYTE
 *              0x95 = 0x12345678), written by fg_gen4_store_learned_capacity().
 *
 * The fuel gauge is the one that bit us: the slots used to be at 0x85/0x95
 * and the map above was worked out from qpnp-qg.c (the QG, which owns
 * 0x46-0x76) instead of from qpnp-fg-gen4.c (the gauge that actually runs
 * here -- the DT gives pm8150b_fg the nvmem "fg_sdam" = &pm8150_sdam_2,
 * the very node we write).  Measured damage: the next 4.19 boot found an
 * invalid cookie, cleared 0x81-0x94 (our M1 slot) and rewrote the cookie
 * (our M2 slot), so the record we had just written came back holding the
 * gauge's data -- 0x85 read back as all zeros, 0x95 as 78 56 34 12.  We
 * also damaged the phone's own gauge data (cycle count, learned capacity).
 *
 * The QG (0x46-0x76, 0x80-0x84, 0xbc) and the charger (0x54, 0x58) do NOT
 * touch this node: there is no "qcom,qg" device node on alioth at all, and
 * pm8150b_charger has no sdam child for smb5_parse_sdam() to find.
 *
 * So 0x45-0x7f is ours: 59 bytes, room for three 16 B records plus a 7 B
 * one, and clear of every owner above.  That is why the UFS counter record
 * (slots A/B) is gone -- UFS was excluded with the old layout
 * (notes/ufs-diag-design.md §2.4) and there is no room to keep it.
 *
 * M1/M2: the merged continuous record, written alternately by the hang
 * thread so a torn final write still leaves the previous sample readable.
 * F:    the kernel shutdown record.
 * LIVE: a 7 B compact record from the storage-free liveness thread.
 */
#define ALIOTH_SDAM_SLOT_M1	0x45
#define ALIOTH_SDAM_SLOT_M2	0x55
/* Reset-path note (ver=18, 8 B).  It reuses M2: the merged record only ever
 * alternated there to survive a torn write, and naming the side that dropped
 * PS_HOLD is worth more than one sample of it.  8 B is still a single SPMI
 * transaction, so the panic path (IRQs off) cannot tear it. */
#define ALIOTH_SDAM_SLOT_RESET	ALIOTH_SDAM_SLOT_M2
#define ALIOTH_SDAM_RESET_LEN	8
/* Second copy.  0x55 never showed the note in two rounds while 0x65 (slot F)
 * did, so both candidates are written and the reader takes either; 0x5d..0x64
 * is the tail of the old merged slot, which nothing writes now. */
#define ALIOTH_SDAM_SLOT_RESET2	0x5d
#define ALIOTH_SDAM_SLOT_F	0x65
#define ALIOTH_SDAM_SLOT_LIVE	0x75
#define ALIOTH_SDAM_LIVE_LEN	7
/* Last 4 free bytes of the gauge-free range: low 32 bits of the SError
 * FAR, written by the panic path alongside the ver=15 slot F record. */
#define ALIOTH_SDAM_SLOT_SFAR	0x7c
/* RAS error-record nodes (ver=19), 0x9c..0xab.  fm-gen4 owns 0x81..0x98
 * (cycle count 0x81+20, cap-learn 0x91, cookie 0x95..0x98), so 0x99..0xff
 * is free; 0x9c is 16-byte aligned. */
#define ALIOTH_SDAM_SLOT_RAS	0x9c
/* Hit map of the candidate 31.6 s callbacks (ver=21), 8 B at 0xac:
 * [0]=0xA5 [1]=21 [2]=hit mask [3]=last hit id [4..6]=last hit t_ms low 24
 * [7]=crc8.  8 B is one SPMI transaction, so it survives the panic path. */
#define ALIOTH_SDAM_SLOT_HITS	0xac
#define ALIOTH_SDAM_HITS_LEN	8
/* Progress-code trace (12 B at 0xb4..0xbf).  alioth_reset_note() keeps
 * overwriting the same 8 B slot, so the last code (e.g. the kgsl open
 * failure 100+errno at ~26.5 s) erased every stage that came before it and
 * the 78..84/88..99/200..203 markers never showed up in the next boot.
 * Mirror every progress code into one bitmap that is ORed, never replaced.
 * SDAM_SIZE (reg 0x44, read in qcom-spmi-sdam) is 4 -> 128 B, so the SDAM
 * window is 0x40..0xbf; above the HITS slot only 12 bytes remain, which is
 * exactly what fits (a 16 B record at 0xb4 was rejected on read with
 * "Invalid SDAM offset 0xb4 len=16" on the 50797995249 runs):
 *   [0..9]=bitmap bits 0..79 (bit (code-20) for 20..99),
 *   [10]=bits 80..83 (codes 200..203) in the low nibble + 0xA magic nibble,
 *   [11]=crc8 over 0..10. */
#define ALIOTH_SDAM_SLOT_TRACE	0xb4
#define ALIOTH_SDAM_TRACE_LEN	12
#define ALIOTH_SDAM_TRACE_BASE	20
#define ALIOTH_SDAM_TRACE_N	84
/* Spin-idle timeout snapshot: one 7 B record per register value,
 * [0]=0x5C magic [1]=index [2..5]=u32 LE [6]=crc8 over 0..5.  Written by
 * adreno_spin_idle_debug() once the partition writers are wedged.  The slots
 * are the ones unused on a non-panic round with HANG_SAMPLE off: M1 (0x45,
 * 16 B), F (0x65, 16 B), RAS (0x9c, 16 B) and HITS (0xac, 8 B); two 7 B
 * records fit in each 16 B slot.  The reader prints them as "alioth: pdiag". */
#define ALIOTH_SDAM_PDIAG_MAGIC	0x5C
static const u8 alioth_pdiag_off[ALIOTH_PDIAG_NR] = {
	0x45, 0x4d, 0x65, 0x6d, 0x9c, 0xa4, 0xac
};

static struct nvmem_device *alioth_sdam;
static struct regmap *alioth_sdam_regmap;
static u32 alioth_sdam_base;
static bool alioth_sdam_reported;
static unsigned int alioth_sdam_tries;
/* Set once the previous boot's slots have been read (or after we gave up
 * trying).  Every writer waits for it: the hang and liveness threads start
 * writing slots C/D/E at ~0.5 s, but the report only runs at ~1.15 s, so
 * without this gate a boot reads back its OWN early record instead of the
 * previous boot's final one.  Measured: slot C/D came back with hseq=10
 * and enter=9 (this boot at 1 s) while slot A/B correctly held the
 * previous boot's seq=34. */
static bool alioth_sdam_read_done;
/* The merged continuous record alternates between M1 and M2, so a torn
 * final write still leaves the previous sample readable. */
static bool alioth_sdam_slot_m_ok;
static u16 alioth_sdam_slot_m_seq;
static unsigned int alioth_sdam_slot_m_tries;
/* The 7 B live record from the storage-free liveness thread. */
static bool alioth_sdam_slot_live_ok;
static u16 alioth_sdam_slot_live_seq;
static unsigned int alioth_sdam_slot_live_tries;
static bool alioth_sdam_slot_f_ok;
static u16 alioth_sdam_slot_f_seq;
static unsigned int alioth_sdam_slot_f_tries;
/* Union of every progress code passed to alioth_reset_note() this boot; see
 * ALIOTH_SDAM_SLOT_TRACE.  Zeroed by BSS at boot and rewritten to SDAM on
 * every note, so the first note of the boot (code 9, the self-test) also
 * replaces the previous boot's bitmap. */
static unsigned long alioth_trace_bits[BITS_TO_LONGS(ALIOTH_SDAM_TRACE_N)];

/* CRC-8 (poly 0x07, init 0): enough to catch a torn 16-byte SPMI write. */
static u8 alioth_sdam_crc8(const u8 *p, size_t len)
{
	u8 crc = 0;

	while (len--) {
		unsigned int i;

		crc ^= *p++;
		for (i = 0; i < 8; i++)
			crc = (crc & 0x80) ? (crc << 1) ^ 0x07 : (crc << 1);
	}
	return crc;
}

static bool alioth_sdam_resolve(void)
{
	struct device_node *np;
	struct platform_device *pdev;

	if (alioth_sdam && alioth_sdam_regmap)
		return true;

	for_each_compatible_node(np, NULL, "qcom,spmi-sdam") {
		u32 base;

		if (!alioth_sdam) {
			alioth_sdam = nvmem_device_find(np, device_match_of_node);
			if (IS_ERR(alioth_sdam))
				alioth_sdam = NULL;
		}

		/* Always resolve the raw regmap too: the panic path runs in
		 * atomic context and must not call nvmem_device_find() (which
		 * takes a mutex), so it writes through this pointer.
		 *
		 * The base must come from the first cell of "reg", exactly as
		 * qcom-spmi-sdam does (of_property_read_u32).  Do NOT use
		 * of_address_to_resource(): the parent (qcom,pm8150@0) has
		 * #address-cells=2 / #size-cells=0 and the node's reg is
		 * <0xb100 0x100>, so the address comes out as
		 * 0xb100_00000100 and truncates to 0x100 -- the record would
		 * be written to PMIC register 0x165 instead of 0xb165. */
		if (!alioth_sdam_regmap &&
		    !of_property_read_u32(np, "reg", &base)) {
			pdev = of_find_device_by_node(np);
			if (pdev) {
				alioth_sdam_regmap =
					dev_get_regmap(pdev->dev.parent, NULL);
				if (alioth_sdam_regmap)
					alioth_sdam_base = base;
				put_device(&pdev->dev);
			}
		}
		of_node_put(np);
		if (alioth_sdam && alioth_sdam_regmap)
			return true;
	}

	return alioth_sdam || alioth_sdam_regmap;
}

static int alioth_sdam_read_at(u32 off, u8 *buf, size_t len)
{
	if (alioth_sdam)
		return nvmem_device_read(alioth_sdam, off, len, buf);
	if (alioth_sdam_regmap)
		return regmap_bulk_read(alioth_sdam_regmap, alioth_sdam_base + off,
					buf, len);
	return -ENODEV;
}

static int alioth_sdam_write_at(u32 off, const u8 *buf, size_t len)
{
	if (alioth_sdam)
		return nvmem_device_write(alioth_sdam, off, len, (void *)buf);
	if (alioth_sdam_regmap)
		return regmap_bulk_write(alioth_sdam_regmap,
					 alioth_sdam_base + off, buf, len);
	return -ENODEV;
}

/*
 * UFS completion/EH counters (notes/ufs-diag-design.md §2).  The hooks in
 * the UFS paths only bump atomics: no allocation, no wait, no SDAM or
 * partition write.  The 1 Hz SDAM writer snapshots the deltas, so a storage
 * stall is visible even after the block layer stops answering and PS_HOLD
 * wipes DDR.
 */
static atomic_t alioth_ufs_n_issued = ATOMIC_INIT(0);
static atomic_t alioth_ufs_n_completed = ATOMIC_INIT(0);
static atomic_t alioth_ufs_n_outstanding = ATOMIC_INIT(0);
static atomic_t alioth_ufs_n_eh = ATOMIC_INIT(0);
static atomic_t alioth_ufs_n_abort = ATOMIC_INIT(0);
static atomic_t alioth_ufs_n_host_reset = ATOMIC_INIT(0);
static atomic_t alioth_ufs_n_qcom_reset = ATOMIC_INIT(0);

void alioth_ufs_issued(void)
{
	atomic_inc(&alioth_ufs_n_issued);
	atomic_inc(&alioth_ufs_n_outstanding);
}

void alioth_ufs_completed(void)
{
	atomic_inc(&alioth_ufs_n_completed);
	atomic_dec(&alioth_ufs_n_outstanding);
}

void alioth_ufs_eh(void)		{ atomic_inc(&alioth_ufs_n_eh); }
void alioth_ufs_abort(void)		{ atomic_inc(&alioth_ufs_n_abort); }
void alioth_ufs_host_reset(void)	{ atomic_inc(&alioth_ufs_n_host_reset); }
void alioth_ufs_qcom_reset(void)	{ atomic_inc(&alioth_ufs_n_qcom_reset); }

/* Full-coverage SMC in-flight counter (reboot investigation §3.19.10).
 * One pair per SMC instruction at every non-PSCI site (vendor scm.c,
 * qcom_scm smc/legacy).  PSCI is left to the TZ boot table, which already
 * records its entry/exit, and PSCI CPU_SUSPEND would read as in-flight
 * for every suspended CPU.  Retries are pairs, so enter-exit > 0 means an
 * SMC reached EL3 and did not come back.  The hang thread folds the
 * snapshot into SDAM slot D; no hook here allocates, waits or writes SDAM. */
static atomic_t alioth_smc_n_enter = ATOMIC_INIT(0);
static atomic_t alioth_smc_n_exit = ATOMIC_INIT(0);
void alioth_smc_enter(void) { atomic_inc(&alioth_smc_n_enter); }
void alioth_smc_exit(void)  { atomic_inc(&alioth_smc_n_exit); }

/* Userspace exec milestone: bumped from the exec tracer (fs/exec.c). */
static atomic_t alioth_user_milestone_n = ATOMIC_INIT(0);
void alioth_user_milestone(void) { atomic_inc(&alioth_user_milestone_n); }

/*
 * Boot-relative milliseconds.
 *
 * jiffies in this tree is seeded from the raw architected timer, and a warm
 * boot (fastboot boot does not reset that counter) therefore starts it far
 * in the future: measured jiffies_to_msecs(jiffies) = 4294678440 at 11.2 s
 * into the boot, i.e. ~49.7 days of ticks.  The deltas are right, the
 * absolute value is not, so every timestamp we store is relative to a
 * baseline taken in this boot (alioth_bootlog_init()).
 */
static u32 alioth_boot_ms_base;

static u32 alioth_boot_ms(void)
{
	u32 now = jiffies_to_msecs(jiffies);

	if (!alioth_boot_ms_base)
		alioth_boot_ms_base = now;
	return now - alioth_boot_ms_base;
}

/*
 * CPU0 last-context marker (ver=23 in SDAM slot 0x9c).
 *
 * When CPU0 stops taking IPIs, its tick and UFS completion interrupts die
 * with it, so the kmsg window cannot say where it stopped.  Record the last
 * IRQ handler, syscall entry or SMC entry CPU0 entered; the hang thread
 * mirrors the record into SDAM every 500 ms (SPMI still works after the
 * block layer wedges), and the next boot prints "alioth: ctx ...".
 */
struct alioth_ctx_state {
	u32 seq;
	u32 kind;
	u32 arg;
	u32 ip;
	u32 t_ms;
};

static struct alioth_ctx_state alioth_ctx0;
/* Saved interrupted context from the last per-cpu IRQ on CPU0.  Restored
 * after a later IPI / irq_exit so the stall report still shows the code
 * CPU0 was running at the last timer tick (every 4 ms at HZ=250). */
static unsigned long alioth_ctx_sample_pc;
static u32 alioth_ctx_sample_pid;
static u32 alioth_ctx_sample_t;
static bool alioth_ctx_sample_valid;

static const char *alioth_ctx_name(u32 kind)
{
	switch (kind) {
	case ALIOTH_CTX_IRQ_ENTER: return "irq-enter";
	case ALIOTH_CTX_IRQ_EXIT: return "irq-exit";
	case ALIOTH_CTX_SYSCALL_ENTER: return "syscall-enter";
	case ALIOTH_CTX_SYSCALL_EXIT: return "syscall-exit";
	case ALIOTH_CTX_SMC_ENTER: return "smc-enter";
	case ALIOTH_CTX_SMC_EXIT: return "smc-exit";
	case ALIOTH_CTX_PIRQ_ENTER: return "pirq-enter";
	case ALIOTH_CTX_SAMPLE: return "sample";
	case ALIOTH_CTX_IPI_ENTER: return "ipi-enter";
	case ALIOTH_CTX_IRQEXIT: return "irq-exit-rcu";
	case ALIOTH_CTX_IDLE_ENTER: return "idle-enter";
	default: return "?";
	}
}

/* Single writer per CPU0: IRQs are saved so a nested mark cannot tear the
 * seq/fields; the SDAM reader on another CPU still checks the seq. */
static void alioth_ctx_put(u32 kind, u32 arg, unsigned long ip, u32 t_ms)
{
	struct alioth_ctx_state *c = &alioth_ctx0;
	unsigned long flags;
	u32 seq;

	local_irq_save(flags);
	seq = READ_ONCE(c->seq);
	WRITE_ONCE(c->seq, seq + 1);
	smp_wmb();
	WRITE_ONCE(c->kind, kind);
	WRITE_ONCE(c->arg, arg);
	WRITE_ONCE(c->ip, (u32)ip);
	WRITE_ONCE(c->t_ms, t_ms);
	smp_wmb();
	WRITE_ONCE(c->seq, seq + 2);
	local_irq_restore(flags);
}

void alioth_ctx_mark(u32 kind, u32 arg, unsigned long ip)
{
	if (raw_smp_processor_id() != 0 ||
	    !alioth_opt(ALIOTH_OPT_HANG_SAMPLE))
		return;
	alioth_ctx_put(kind, arg, ip, alioth_boot_ms());
}

/*
 * arg field of a SAMPLE record: bit31 marks a user PC.  pid_max is 2^22, so
 * a pid never uses that bit.  The ip field is only 32 bits wide and a user PC
 * (e.g. 0x7d0f71a210) is truncated by it; without this flag the reader
 * re-added the kernel base (0xffffffc0...) and ran %pS on the residue, which
 * printed an unrelated kernel symbol and pointed the investigation at the
 * wrong function (pitfall 7.57).
 */
static u32 alioth_ctx_sample_arg(unsigned long pc, u32 pid)
{
	u32 arg = pid & 0x7fffffffU;

	/* A canonical 48-bit user address has its top 16 bits clear; every
	 * arm64 kernel text/data address lives above that.  pc == 0 (no regs)
	 * stays kernel-style: nothing is known about it. */
	if (pc && !(pc >> 48))
		arg |= 0x80000000U;
	return arg;
}

void alioth_ctx_sample(unsigned long pc, u32 pid)
{
	u32 t;

	if (raw_smp_processor_id() != 0 ||
	    !alioth_opt(ALIOTH_OPT_HANG_SAMPLE))
		return;
	t = alioth_boot_ms();
	alioth_ctx_sample_pc = pc;
	alioth_ctx_sample_pid = pid;
	alioth_ctx_sample_t = t;
	alioth_ctx_sample_valid = true;
	alioth_ctx_put(ALIOTH_CTX_SAMPLE, alioth_ctx_sample_arg(pc, pid), pc, t);
}

void alioth_ctx_restore_sample(u32 only_if_kind)
{
	if (raw_smp_processor_id() != 0 ||
	    !alioth_opt(ALIOTH_OPT_HANG_SAMPLE) ||
	    !alioth_ctx_sample_valid ||
	    READ_ONCE(alioth_ctx0.kind) != only_if_kind)
		return;
	alioth_ctx_put(ALIOTH_CTX_SAMPLE,
		       alioth_ctx_sample_arg(alioth_ctx_sample_pc,
					     alioth_ctx_sample_pid),
		       alioth_ctx_sample_pc, alioth_ctx_sample_t);
}

static void alioth_sdam_put_ctx(void)
{
	u8 buf[16];
	u32 seq, seq2, kind, arg, ip, t_ms;

	if (alioth_opt(ALIOTH_OPT_NO_SDAM) || !alioth_sdam_resolve())
		return;
	if (!alioth_sdam_read_done)
		return;

	seq = READ_ONCE(alioth_ctx0.seq);
	if (seq & 1)
		return;
	smp_rmb();
	kind = READ_ONCE(alioth_ctx0.kind);
	arg = READ_ONCE(alioth_ctx0.arg);
	ip = READ_ONCE(alioth_ctx0.ip);
	t_ms = READ_ONCE(alioth_ctx0.t_ms);
	smp_rmb();
	seq2 = READ_ONCE(alioth_ctx0.seq);
	if (seq != seq2)
		return;

	buf[0] = ALIOTH_SDAM_V1_MAGIC;
	buf[1] = 23;
	buf[2] = 0;		/* CPU0 */
	buf[3] = (u8)kind;
	put_unaligned_le32(arg, buf + 4);
	put_unaligned_le32(ip, buf + 8);
	buf[12] = (u8)t_ms;
	buf[13] = (u8)(t_ms >> 8);
	buf[14] = (u8)(t_ms >> 16);
	buf[15] = alioth_sdam_crc8(buf, 15);
	alioth_sdam_write_at(ALIOTH_SDAM_SLOT_RAS, buf, sizeof(buf));
}

/* Candidate 31.6 s callbacks record their progress here.  The panic and
 * shutdown dumpers write this byte to SDAM, so the answer survives even when
 * the printk lines that follow the hit never make it to the partition. */
static atomic_t alioth_hit_mask = ATOMIC_INIT(0);
static atomic_t alioth_hit_last = ATOMIC_INIT(0);
static atomic_t alioth_hit_last_t = ATOMIC_INIT(0);

void alioth_hit(unsigned int id)
{
	u32 t = alioth_boot_ms();

	if (id < 32)
		atomic_fetch_or(1U << id, &alioth_hit_mask);
	atomic_set(&alioth_hit_last, (int)id);
	atomic_set(&alioth_hit_last_t, (int)t);
}

/*
 * Which side drops PS_HOLD.  Called from three places that all run where a
 * 16 B record can tear: the panic path (IRQs off, other CPUs stopped), the
 * arm64 restart entry, and msm-poweroff's handler right around the write to
 * the PS_HOLD register.  One 8 B SPMI transaction is atomic on this PMIC and
 * the record survives the power cut, so the next boot names the writer:
 *
 *	1 = panic() reached the kmsg dumper
 *	2 = machine_restart() was entered
 *	3 = deassert_pshold() is about to write the PS_HOLD register
 *	4 = that write returned (the PMIC did not power down from it)
 *
 * [0]=0xA5 [1]=18 [2]=code [3]=cpu [4..6]=t_ms (24 bit LE) [7]=crc8 0..6.
 *
 * The slot is written ONLY for the reset-path codes 1/2/3/4/5/9.  The kgsl
 * progress codes (20..99, 100+errno, 200..203) used to go through this same
 * call and kept overwriting the note: the last one before the reset was
 * e.g. 37 (kgsl open success) or 53 (_slumber after disable), so the next
 * boot read a progress code where the reset path should be and the reset
 * note was lost (pitfall 7.54).  Progress codes are recorded in the ORed
 * bitmap at 0xb4 (alioth_sdam_trace) instead, which keeps the union of
 * every code reached.  The 8 B note now names the reset path only.
 */
static bool alioth_reset_note_is_path(u8 code)
{
	return code == 1 || code == 2 || code == 3 || code == 4 ||
	       code == 5 || code == 9;
}

void alioth_reset_note(u8 code)
{
	u8 buf[ALIOTH_SDAM_RESET_LEN];
	u32 t;

	if (alioth_opt(ALIOTH_OPT_NO_SDAM))
		return;
	if (!alioth_sdam_regmap) {
		/* Only an early caller can get here unresolved; the panic path
		 * always has the pointer (resolved by ~0.9 s). */
		alioth_sdam_resolve();
		if (!alioth_sdam_regmap)
			return;
	}

	/* Only a reset-path code may write the 8 B note; progress codes
	 * only update the bitmap below (pitfall 7.54). */
	if (alioth_reset_note_is_path(code)) {
		t = alioth_boot_ms() & 0xffffff;
		buf[0] = ALIOTH_SDAM_V1_MAGIC;
		buf[1] = 18;
		buf[2] = code;
		buf[3] = (u8)smp_processor_id();
		buf[4] = (u8)t;
		buf[5] = (u8)(t >> 8);
		buf[6] = (u8)(t >> 16);
		buf[7] = alioth_sdam_crc8(buf, 7);
		regmap_bulk_write(alioth_sdam_regmap,
				  alioth_sdam_base + ALIOTH_SDAM_SLOT_RESET,
				  buf, sizeof(buf));
		regmap_bulk_write(alioth_sdam_regmap,
				  alioth_sdam_base + ALIOTH_SDAM_SLOT_RESET2,
				  buf, sizeof(buf));
	}

	/* Accumulate the code into the trace bitmap (0xb4).  The single
	 * reset-note slot only ever holds the LAST code, so the open failure
	 * (100+errno) wiped the stage markers that led to it; the bitmap
	 * keeps the union of every code this boot reached. */
	if (code >= ALIOTH_SDAM_TRACE_BASE &&
	    code < ALIOTH_SDAM_TRACE_BASE + 80)
		set_bit(code - ALIOTH_SDAM_TRACE_BASE, alioth_trace_bits);
	else if (code >= 200 && code <= 203)
		set_bit(80 + (code - 200), alioth_trace_bits);
	{
		u8 tb[ALIOTH_SDAM_TRACE_LEN];

		memcpy(tb, alioth_trace_bits, 11);
		tb[10] = (tb[10] & 0x0f) | 0xa0;
		tb[11] = alioth_sdam_crc8(tb, 11);
		regmap_bulk_write(alioth_sdam_regmap,
				  alioth_sdam_base + ALIOTH_SDAM_SLOT_TRACE,
				  tb, sizeof(tb));
	}
}

/*
 * One register value of the spin-idle timeout snapshot, 7 B, single SPMI
 * transaction.  Called from adreno_spin_idle_debug() in process context after
 * the partition writers have wedged, so this is the only channel that carries
 * the timeout registers to the next boot.
 */
void alioth_sdam_put_pdiag(unsigned int idx, u32 val)
{
	u8 buf[7];

	if (idx >= ALIOTH_PDIAG_NR)
		return;
	if (alioth_opt(ALIOTH_OPT_NO_SDAM))
		return;
	if (!alioth_sdam_regmap) {
		alioth_sdam_resolve();
		if (!alioth_sdam_regmap)
			return;
	}

	buf[0] = ALIOTH_SDAM_PDIAG_MAGIC;
	buf[1] = (u8)idx;
	buf[2] = (u8)val;
	buf[3] = (u8)(val >> 8);
	buf[4] = (u8)(val >> 16);
	buf[5] = (u8)(val >> 24);
	buf[6] = alioth_sdam_crc8(buf, 6);
	regmap_bulk_write(alioth_sdam_regmap,
			  alioth_sdam_base + alioth_pdiag_off[idx],
			  buf, sizeof(buf));
}

/* Called once per SDAM write (1 Hz).  xchg hands us the window delta and
 * resets the counter; outstanding is the cumulative issued-completed
 * difference, sampled without taking hba->outstanding_reqs' lock.  Each
 * field saturates independently so a burst cannot corrupt the others. */
/* Merged continuous record: ver=8, 16 B, written by the hang thread every
 * 500 ms.  It replaces the old slot C (hang progress) and slot D (SMC
 * in-flight + exec milestone): the gauge-free part of the SDAM only holds
 * three 16 B records, so the fields share one.
 *
 * [0]=0xA5 [1]=8 [2..3]=seq LE [4..7]=t_ms LE [8..9]=hang tick seq (low)
 * [10]=miss_mask [11]=ncpu [12]=smc_inflight (s8, saturated)
 * [13]=exec milestone (low byte) [14]=0 [15]=crc8 over 0..14.
 *
 * It alternates between M1 and M2, so a torn final write still leaves the
 * previous sample readable. */
static void alioth_sdam_put_merged(u32 hang_seq, u32 miss_mask, u32 ncpu)
{
	u8 buf[16];
	int enter, exit, inflight;

	if (alioth_opt(ALIOTH_OPT_NO_SDAM) || !alioth_sdam_resolve())
		return;
	if (!alioth_sdam_read_done)
		return;

	alioth_sdam_slot_m_seq++;
	enter = atomic_read(&alioth_smc_n_enter);
	exit = atomic_read(&alioth_smc_n_exit);
	/* Signed subtraction is correct across the counter wrap: only the
	 * difference matters; a stuck EL3 leaves a small positive residue. */
	inflight = (s16)(enter - exit);
	if (inflight > 127)
		inflight = 127;
	if (inflight < -128)
		inflight = -128;

	buf[0] = ALIOTH_SDAM_V1_MAGIC;
	buf[1] = 10;
	put_unaligned_le16(alioth_sdam_slot_m_seq, buf + 2);
	put_unaligned_le32(alioth_boot_ms(), buf + 4);
	put_unaligned_le16((u16)hang_seq, buf + 8);
	buf[10] = (u8)miss_mask;
	buf[11] = (u8)READ_ONCE(alioth_live_tick_mask);
	buf[12] = (u8)inflight;
	buf[13] = (u8)min_t(u32, atomic_read(&alioth_user_milestone_n), 0xff);
	buf[14] = (u8)alioth_live_rt_sts_value();
	buf[15] = alioth_sdam_crc8(buf, 15);

	if (!alioth_sdam_slot_m_ok) {
		if (alioth_sdam_slot_m_tries++ >= 20)
			return;
		if (alioth_sdam_write_at(ALIOTH_SDAM_SLOT_M1, buf,
					 sizeof(buf)) < 0) {
			if (alioth_sdam_slot_m_tries == 20)
				pr_info("alioth: sdam merged slot %#x unavailable\n",
					ALIOTH_SDAM_SLOT_M1);
			return;
		}
		alioth_sdam_slot_m_ok = true;
		return;
	}
	/* M1 only: M2 now carries the reset-path note (ver=18, see
	 * alioth_reset_note()).  A torn M1 write loses this one sample;
	 * saying who dropped PS_HOLD is worth more than the alternation. */
	alioth_sdam_write_at(ALIOTH_SDAM_SLOT_M1, buf, sizeof(buf));
}

/* Compact live record: ver=9, 7 B, written by the storage-free liveness
 * thread.  It is the fallback that says whether the machine was still
 * running when the hang thread stopped: the hang thread submits block I/O
 * every round, this thread never touches the block layer.  Seven bytes is
 * all the gauge-free space left, so the timestamp is kept as 24 bits and
 * there is no sequence number of its own.
 *
 * [0]=0xA5 [1]=9 [2..4]=t_ms (24 bit LE) [5]=tick_mask [6]=crc8 over 0..5.
 *
 * The tick mask moves into the merged record (which has room); this slot
 * now carries the PMIC's RT_STS instead, because that is the one signal
 * that cannot be recovered after the fact: it is a LEVEL status, so the
 * KPDPWR window in which the PMIC decides to reset is already over by the
 * time the next boot reads it.  Polling it here is the only way to catch
 * it.
 *
 * [0]=0xA5 [1]=22 [2..4]=t_ms (24 bit LE) [5]=RT_STS [6]=crc8 over 0..5.
 *
 * ver=22: t_ms is ktime_get_ns()/1e6 (not jiffies).  With the jiffies clock a
 * stopped tick freezes the recorded time even while this thread (which spins
 * on CNTVCT) still writes; ktime keeps advancing in that case and tells
 * "jiffies froze" apart from "this thread stopped".  ver=13 is still read. */
static void alioth_sdam_put_live(u32 tick_mask)
{
	u8 buf[ALIOTH_SDAM_LIVE_LEN];
	u32 t_ms = (u32)(div_u64(ktime_get_ns(), NSEC_PER_MSEC));
	int rt_sts = alioth_pon_rt_sts();
	u32 sample = rt_sts < 0 ? 0xff : (u32)rt_sts;

	/* Publish the tick mask and the PMIC sample for the merged record;
	 * the hang thread is the one that writes it, and it must not do
	 * SPMI reads of its own (a stuck read would kill the most reliable
	 * thread we have).
	 *
	 * The published value is the OR of every successful sample, not the
	 * last one.  RT_STS is a level status, but the window in which the
	 * PMIC asks for a KPDPWR reset is short, and one failed read must
	 * not wipe evidence we already have.  0xff (the read-failure
	 * sentinel) is published only while nothing has been read at all,
	 * so "the sampler was blind" stays distinguishable from "nothing
	 * happened". */
	WRITE_ONCE(alioth_live_tick_mask, tick_mask);
	if (sample != 0xff) {
		WRITE_ONCE(alioth_live_rt_sts_ok, true);
		WRITE_ONCE(alioth_live_rt_sts,
			   READ_ONCE(alioth_live_rt_sts) | sample);
	}

	if (alioth_opt(ALIOTH_OPT_NO_SDAM) || !alioth_sdam_resolve())
		return;
	if (!alioth_sdam_read_done)
		return;

	alioth_sdam_slot_live_seq++;
	buf[0] = ALIOTH_SDAM_V1_MAGIC;
	buf[1] = 22;
	buf[2] = (u8)t_ms;
	buf[3] = (u8)(t_ms >> 8);
	buf[4] = (u8)(t_ms >> 16);
	buf[5] = (u8)alioth_live_rt_sts_value();
	buf[6] = alioth_sdam_crc8(buf, 6);

	/* Tell the log what the sampler sees, so a thread that stops
	 * early leaves a trace even when the SDAM write does not reach
	 * the next boot.  Every 10 s. */
	if ((alioth_sdam_slot_live_seq % 40) == 0)
		pr_info("alioth: sdam live seq=%u t=%ums rt_sts=%#x\n",
			alioth_sdam_slot_live_seq, t_ms, buf[5]);

	if (!alioth_sdam_slot_live_ok) {
		if (alioth_sdam_slot_live_tries++ >= 20)
			return;
		if (alioth_sdam_write_at(ALIOTH_SDAM_SLOT_LIVE, buf,
					 sizeof(buf)) < 0) {
			if (alioth_sdam_slot_live_tries == 20)
				pr_info("alioth: sdam live slot %#x unavailable\n",
					ALIOTH_SDAM_SLOT_LIVE);
			return;
		}
		alioth_sdam_slot_live_ok = true;
		return;
	}
	alioth_sdam_write_at(ALIOTH_SDAM_SLOT_LIVE, buf, sizeof(buf));
}

/*
 * apps-SMMU fault latches.
 *
 * apps_smmu is never taken over by Linux on this board: its probe dies at
 * iommu_device_register() with -EBUSY because qsmmuv500 (the GPU SMMU) owns
 * platform_bus_type's iommu_ops first.  The bootloader's stream table is
 * still live at that point -- the handoff log names five firmware mappings
 * (SID 0x4a0/0xc0/0x4e0/0xe0 -> CB0..CB3, SID 0x820 mask 0x402 -> CB4) --
 * so whatever firmware left running keeps being translated by context banks
 * Linux has never programmed, and nobody reads the fault latches when it
 * goes wrong.
 *
 * Those latches are the only record of *which* stream and *which* IOVA were
 * involved at the moment the SError arrives (the SError itself carries no
 * address: ESR=0xbe000011, FAR is IMPLEMENTATION DEFINED and unstable).
 * Sample them from the heartbeat, and once more from the panic path where
 * they are copied into the SDAM record (ver=17) so they survive the reset.
 *
 * Read-only: a context fault is cleared by writing FSR, and this code never
 * writes anything (that is also why it can run while firmware owns the SMMU).
 */
#define ALIOTH_SMMU_NODE	"/soc/apps-smmu@15000000"
/* GR0 IDR1.  It is NOT 0x04: arm-smmu.h has ARM_SMMU_GR0_ID1 = 0x24
 * (IDR0 is 0x20), and reading 0x04 returns 0 forever, which is exactly why
 * the geometry never resolved and no context bank was ever scanned. */
#define ALIOTH_SMMU_IDR1	0x24
#define ALIOTH_SMMU_IDR0	0x20
#define ALIOTH_SMMU_SCR0	0x00
#define ALIOTH_SMMU_SGFSR	0x48
#define ALIOTH_SMMU_SGFSYNR0	0x50
#define ALIOTH_SMMU_SGFSYNR1	0x54
#define ALIOTH_SMMU_CB_FSR	0x58
#define ALIOTH_SMMU_CB_FAR	0x60
#define ALIOTH_SMMU_CB_FSYNR0	0x68
#define ALIOTH_SMMU_CBFRSYNRA	0x400
/* MULTI|SS|UUT|EF|PF|TF|AFF|ASF|TLBMCF|TLBLKF, as in arm-smmu.h */
#define ALIOTH_SMMU_FSR_FAULT	0xc00001feU
#define ALIOTH_SMMU_MAX_CB	96

struct alioth_smmu_latch {
	u32 gfsr;
	u32 gfsynr0;
	u32 gfsynr1;
	int cb;			/* -1: no context fault latched */
	u32 fsr;
	u32 far;
	u32 fsynr0;
	u32 sid;
};

static void __iomem *alioth_smmu_base;
static phys_addr_t alioth_smmu_phys;
static u32 alioth_smmu_map_size;
static u32 alioth_smmu_numpage;
static u32 alioth_smmu_pgshift;
static u32 alioth_smmu_ncb;
static bool alioth_smmu_ready;
/* Geometry that arm-smmu reported while it had the block powered. */
static u32 alioth_smmu_hw_ncb;
static u32 alioth_smmu_hw_pgshift;
static u32 alioth_smmu_hw_numpage;
static bool alioth_smmu_broken;
static bool alioth_smmu_bad_printed;

void alioth_smmu_hw_geom(u32 ncb, u32 pgshift, u32 numpage)
{
	if (!ncb || ncb > ALIOTH_SMMU_MAX_CB || !pgshift || !numpage)
		return;
	alioth_smmu_hw_ncb = ncb;
	alioth_smmu_hw_pgshift = pgshift;
	alioth_smmu_hw_numpage = numpage;
}

static void __iomem *alioth_smmu_cb(u32 cb)
{
	return alioth_smmu_base +
	       ((alioth_smmu_numpage + cb) << alioth_smmu_pgshift);
}

/* Map the register block and read its geometry once.  Called from the
 * heartbeat thread (sleepable context); the panic path only uses the cached
 * result.  A bad IDR1 is retried, not latched: the first beat can come before
 * the SMMU is out of reset. */
static bool alioth_smmu_resolve(void)
{
	struct device_node *np;
	struct resource res;
	u32 idr1, numpage, ncb, pgshift;

	if (alioth_smmu_ready)
		return true;
	if (alioth_smmu_broken)
		return false;

	if (!alioth_smmu_base) {
		np = of_find_node_by_path(ALIOTH_SMMU_NODE);
		if (!np)
			return false;
		if (of_address_to_resource(np, 0, &res) ||
		    resource_size(&res) < 0x1000) {
			of_node_put(np);
			return false;
		}
		of_node_put(np);
		alioth_smmu_phys = res.start;
		alioth_smmu_map_size = resource_size(&res);
		alioth_smmu_base = ioremap(res.start, alioth_smmu_map_size);
		if (!alioth_smmu_base) {
			alioth_smmu_broken = true;
			pr_info("alioth: smmu latch ioremap failed\n");
			return false;
		}
	}

	idr1 = readl(alioth_smmu_base + ALIOTH_SMMU_IDR1);
	pgshift = (idr1 & BIT(31)) ? 16 : 12;
	numpage = 1U << (((idr1 >> 28) & 0x7) + 1);
	ncb = idr1 & 0xff;
	if (!ncb || ncb > ALIOTH_SMMU_MAX_CB || numpage > 512 ||
	    ((numpage + ncb) << pgshift) > alioth_smmu_map_size) {
		/* The block does not answer: measured idr1=0 from 0.4 s to the
		 * end of the boot, while arm-smmu reads the same block fine at
		 * 0.65 s while it has it powered.  Use what it reported. */
		if (!alioth_smmu_hw_ncb)
			return false;
		pgshift = alioth_smmu_hw_pgshift;
		numpage = alioth_smmu_hw_numpage;
		ncb = alioth_smmu_hw_ncb;
		if (!alioth_smmu_bad_printed) {
			alioth_smmu_bad_printed = true;
			pr_info("alioth: smmu latch idr1=%#x silent, geom from arm-smmu ncb=%u numpage=%u pgshift=%u\n",
				idr1, ncb, numpage, pgshift);
		}
	}
	alioth_smmu_pgshift = pgshift;
	alioth_smmu_numpage = numpage;
	alioth_smmu_ncb = ncb;
	alioth_smmu_ready = true;
	pr_info("alioth: smmu latch base=%#x numpage=%u pgshift=%u cb=%u scr0=%#x idr0=%#x idr1=%#x\n",
		(u32)alioth_smmu_phys, alioth_smmu_numpage, alioth_smmu_pgshift,
		alioth_smmu_ncb,
		readl(alioth_smmu_base + ALIOTH_SMMU_SCR0),
		readl(alioth_smmu_base + ALIOTH_SMMU_IDR0), idr1);
	return true;
}

/* Read the global fault register and find the first context bank with a
 * latched fault.  Returns false when the geometry is not known yet. */
static bool alioth_smmu_sample(struct alioth_smmu_latch *out)
{
	u32 cb;

	memset(out, 0, sizeof(*out));
	out->cb = -1;
	if (!alioth_smmu_ready)
		return false;

	out->gfsr = readl(alioth_smmu_base + ALIOTH_SMMU_SGFSR);
	if (out->gfsr) {
		/* sGFSYNR1 holds the StreamID of an unknown stream. */
		out->gfsynr0 = readl(alioth_smmu_base + ALIOTH_SMMU_SGFSYNR0);
		out->gfsynr1 = readl(alioth_smmu_base + ALIOTH_SMMU_SGFSYNR1);
	}

	for (cb = 0; cb < alioth_smmu_ncb; cb++) {
		void __iomem *base = alioth_smmu_cb(cb);
		u32 fsr = readl(base + ALIOTH_SMMU_CB_FSR);

		if (!(fsr & ALIOTH_SMMU_FSR_FAULT))
			continue;
		out->cb = (int)cb;
		out->fsr = fsr;
		out->far = readl(base + ALIOTH_SMMU_CB_FAR);
		out->fsynr0 = readl(base + ALIOTH_SMMU_CB_FSYNR0);
		out->sid = readl(alioth_smmu_base +
				 (1U << alioth_smmu_pgshift) +
				 ALIOTH_SMMU_CBFRSYNRA + (cb << 2)) & 0xffff;
		break;
	}
	return true;
}

/* Print the latch only when it changes, plus one line when the geometry is
 * first known.  Called right before the heartbeat flushes the text tail, so
 * a state change is in the tail even if no kmsg snapshot survives. */
static void alioth_smmu_beat(void)
{
	static struct alioth_smmu_latch last;
	static bool announced;
	static unsigned int beats;
	struct alioth_smmu_latch now;
	bool changed;

	if (!alioth_opt(ALIOTH_OPT_HB))
		return;
	if (!alioth_smmu_resolve())
		return;
	if (!alioth_smmu_sample(&now))
		return;

	beats++;
	changed = !announced || memcmp(&now, &last, sizeof(now));
	/* Every ~10 s say the sweep still runs and is still clean: one clean
	 * line at 0.8 s would otherwise be the only evidence that any context
	 * bank was ever read. */
	if (!changed && (beats % 40) != 0)
		return;
	announced = true;
	last = now;

	pr_info("alioth: smmu latch t=%ums gfsr=%#x gfsynr1=%#x cb=%d fsr=%#x far=%#x fsynr0=%#x sid=%#x\n",
		alioth_boot_ms(), now.gfsr, now.gfsynr1, now.cb, now.fsr,
		now.far, now.fsynr0, now.sid);
}

/* Slot F: ver=10, 16 B.  Written from the kmsg_dump callback on the kernel
 * shutdown path, which kernel_restart() reaches before machine_restart()
 * disables IRQs and stops the other CPUs.  A record here means the kernel
 * itself initiated the shutdown; its absence points at the secure side.
 * [0]=0xA5 [1]=10 [2..3]=seq [4..7]=t_ms [8]=kmsg_dump reason
 * [9]=system_state [10..14]=0 [15]=crc8. */
static void alioth_sdam_put_shutdown(u8 reason, u8 state)
{
	u8 buf[16];

	if (alioth_opt(ALIOTH_OPT_NO_SDAM) || !alioth_sdam_resolve())
		return;
	alioth_sdam_put_hits();
	/* The shutdown record is the one write that must NOT wait for the
	 * report: it happens at the end of this boot, long after the report
	 * has run, and it must not be lost because the read phase was
	 * skipped. */

	alioth_sdam_slot_f_seq++;
	buf[0] = ALIOTH_SDAM_V1_MAGIC;
	buf[1] = 10;
	put_unaligned_le16(alioth_sdam_slot_f_seq, buf + 2);
	put_unaligned_le32(alioth_boot_ms(), buf + 4);
	buf[8] = reason;
	buf[9] = state;
	buf[10] = 0;
	buf[11] = 0;
	buf[12] = 0;
	buf[13] = 0;
	buf[14] = 0;
	buf[15] = alioth_sdam_crc8(buf, 15);

	if (!alioth_sdam_slot_f_ok) {
		if (alioth_sdam_slot_f_tries++ >= 20)
			return;
		if (alioth_sdam_write_at(ALIOTH_SDAM_SLOT_F, buf,
					 sizeof(buf)) < 0) {
			if (alioth_sdam_slot_f_tries == 20)
				pr_info("alioth: sdam shutdown slot %#x unavailable\n",
					ALIOTH_SDAM_SLOT_F);
			return;
		}
		alioth_sdam_slot_f_ok = true;
		return;
	}
	alioth_sdam_write_at(ALIOTH_SDAM_SLOT_F, buf, sizeof(buf));
}

/* Slot F: written from the kmsg_dump callback on the kernel panic path
 * (panic() -> kmsg_dump(KMSG_DUMP_PANIC) after panic_other_cpus_shutdown(),
 * IRQs off / other CPUs stopped).  Must not sleep: raw regmap only.
 *
 * ver=14, 16 B: [0]=0xA5 [1]=14 [2..3]=seq [4..7]=t_ms [8]=reason
 *   [9]=state [10..13]=caller of panic() (low 32) [14]=kind [15]=crc8.
 * ver=15, 16 B (SError only): same, but [10..13]=ESR_EL1 low 32 bits
 *   (EC[31:26] + ISS[24:0], parsed from the panic text) and the FAR low
 *   32 bits go to the 4 free bytes at 0x7c.  The caller of panic() is
 *   always nmi_panic for SError (already known), so nothing is lost. */
/* 8 B, single SPMI transaction: the hit map of the candidate works. */
static void alioth_sdam_put_hits(void)
{
	u8 buf[ALIOTH_SDAM_HITS_LEN];
	u32 t = (u32)atomic_read(&alioth_hit_last_t);

	if (alioth_opt(ALIOTH_OPT_NO_SDAM) || !alioth_sdam_regmap)
		return;
	buf[0] = ALIOTH_SDAM_V1_MAGIC;
	buf[1] = 21;
	buf[2] = (u8)atomic_read(&alioth_hit_mask);
	buf[3] = (u8)atomic_read(&alioth_hit_last);
	buf[4] = (u8)t;
	buf[5] = (u8)(t >> 8);
	buf[6] = (u8)(t >> 16);
	buf[7] = alioth_sdam_crc8(buf, 7);
	regmap_bulk_write(alioth_sdam_regmap,
			  alioth_sdam_base + ALIOTH_SDAM_SLOT_HITS, buf,
			  sizeof(buf));
}

static void alioth_sdam_put_panic(u8 reason, u8 state, u32 caller, u8 kind,
				  u32 esr, u32 far, bool serror,
				  u32 pc, u8 cpu)
{
	u8 buf[16];

	if (alioth_opt(ALIOTH_OPT_NO_SDAM) || !alioth_sdam_regmap)
		return;

	alioth_sdam_put_hits();

	alioth_sdam_slot_f_seq++;
	buf[0] = ALIOTH_SDAM_V1_MAGIC;
	buf[1] = serror ? 15 : 14;
	put_unaligned_le16(alioth_sdam_slot_f_seq, buf + 2);
	put_unaligned_le32(alioth_boot_ms(), buf + 4);
	buf[8] = reason;
	buf[9] = state;
	put_unaligned_le32((buf[1] == 15) ? esr : caller, buf + 10);
	buf[14] = kind;
	buf[15] = alioth_sdam_crc8(buf, 15);

	regmap_bulk_write(alioth_sdam_regmap,
			  alioth_sdam_base + ALIOTH_SDAM_SLOT_F, buf,
			  sizeof(buf));
	if (buf[1] == 15) {
		u8 pcbuf[4];

		/* 0x7c is a single 4 B SPMI transaction (atomic, <=8 B), so
		 * carry the fault PC here instead of FAR: FAR is IMPLEMENTATION
		 * DEFINED for async SError and changed every round (0 /
		 * 0x568c3000 / 0xa7a71000), while PC is the reliable locator.
		 * Gated by slot F's CRC on the read side. */
		put_unaligned_le32(pc, pcbuf);
		regmap_bulk_write(alioth_sdam_regmap,
				  alioth_sdam_base + ALIOTH_SDAM_SLOT_SFAR,
				  pcbuf, sizeof(pcbuf));

		/* SError fault context, ver=17 in M1 (0x45).  Inlined here
		 * (not a separate static fn) so the compiler cannot drop it.
		 * [0]=magic [1]=17 [2]=cpu [3]=kind
		 * [4..5]=apps-SMMU CB (0xffff = none latched)
		 * [6..7]=faulting SID (CBFRSYNRA) [8..11]=CB_FAR low
		 * [12]=CB_FSR low byte [13]=CB_FSYNR0 low byte
		 * [14]=sGFSR low byte [15]=crc8.
		 * PC stays in the 4 B slot at 0x7c and ESR in slot F ver=15,
		 * so nothing that ver=16 carried is lost. */
		struct alioth_smmu_latch latch;

		alioth_smmu_sample(&latch);
		buf[0] = ALIOTH_SDAM_V1_MAGIC;
		buf[1] = 17;
		buf[2] = cpu;
		buf[3] = kind;
		put_unaligned_le16(latch.cb < 0 ? 0xffff : (u16)latch.cb,
				   buf + 4);
		put_unaligned_le16((u16)latch.sid, buf + 6);
		put_unaligned_le32(latch.far, buf + 8);
		buf[12] = (u8)latch.fsr;
		buf[13] = (u8)latch.fsynr0;
		buf[14] = (u8)latch.gfsr;
		buf[15] = alioth_sdam_crc8(buf, 15);
		regmap_bulk_write(alioth_sdam_regmap,
				  alioth_sdam_base + ALIOTH_SDAM_SLOT_M1,
				  buf, sizeof(buf));

		/* RAS error-record nodes, ver=19, 16 B at 0x9c:
		 * [0]=magic [1]=19 [2]=nr_nodes [3]=nr_valid [4]=valid_mask
		 * [5]=index0 [6..9]=status0 [10]=index1 [11..14]=status1
		 * [15]=crc8.  All from the SError handler snapshot. */
		{
			const struct alioth_ras_rec *r = &alioth_ras_snapshot;
			u8 rbuf[16];

			rbuf[0] = ALIOTH_SDAM_V1_MAGIC;
			rbuf[1] = 19;
			rbuf[2] = r->nr_nodes;
			rbuf[3] = r->nr_valid;
			rbuf[4] = r->valid_mask;
			rbuf[5] = r->index[0];
			put_unaligned_le32(r->status[0], rbuf + 6);
			rbuf[10] = r->index[1];
			put_unaligned_le32(r->status[1], rbuf + 11);
			rbuf[15] = alioth_sdam_crc8(rbuf, 15);
			regmap_bulk_write(alioth_sdam_regmap,
					  alioth_sdam_base + ALIOTH_SDAM_SLOT_RAS,
					  rbuf, sizeof(rbuf));
		}
	}
}

/*
 * IMEM panic log.
 *
 * The panic text cannot be written to the minidump partition from here: the
 * panic dumper runs with IRQs off and the other CPUs stopped (panic() calls
 * kmsg_dump(KMSG_DUMP_PANIC) after panic_other_cpus_shutdown()), so a block
 * write cannot get its completion IRQ and the block layer helpers may sleep.
 * IMEM is a 4 KiB SRAM that survives PS_HOLD (the vendor 4.19 tree stores
 * restart_reason in it and the bootloader reads it back) and it is plain
 * memory: writable with interrupts off.
 *
 * Layout inside qcom,msm-imem@146bf000, using the gaps between the nodes the
 * vendor DT lists (diag_dload@c8 size 0xc8 ends at 0x190, restart_reason@65c;
 * display_config_offset@ba4 size 0x10 ends at 0xbb4, end 0x1000):
 *   0x190  16 B header: [0..3]=0x414C4F47 "ALOG" [4]=ver=1 [5]=kind
 *          [6..7]=len [8..11]=t_ms [12..15]=crc32(text)
 *   0x1a0  first min(len, 1212) bytes of text (up to 0x65c)
 *   0xbb4  the remaining bytes (up to 1100, up to 0x1000)
 * The text is the tail of the panic log starting at the first panic marker
 * (SError Interrupt / Insufficient stack space / Kernel panic / PANIC:),
 * capped at 2312 bytes.
 */
#define ALIOTH_IMEM_OFF_HDR	0x190
#define ALIOTH_IMEM_OFF_SEG1	0x1a0
#define ALIOTH_IMEM_OFF_SEG2	0xbb4
#define ALIOTH_IMEM_SEG1_MAX	(0x65c - ALIOTH_IMEM_OFF_SEG1)
#define ALIOTH_IMEM_SEG2_MAX	(0x1000 - ALIOTH_IMEM_OFF_SEG2)
#define ALIOTH_IMEM_MAX		(ALIOTH_IMEM_SEG1_MAX + ALIOTH_IMEM_SEG2_MAX)
#define ALIOTH_IMEM_MAGIC	0x414C4F47U
#define ALIOTH_IMEM_VER		1

static void __iomem *alioth_imem;

static bool alioth_imem_resolve(void)
{
	struct device_node *np;
	struct resource res;

	if (alioth_imem)
		return true;
	np = of_find_compatible_node(NULL, NULL, "qcom,msm-imem");
	if (!np) {
		pr_info("alioth: imem node not found\n");
		return false;
	}
	if (of_address_to_resource(np, 0, &res)) {
		pr_info("alioth: imem address lookup failed\n");
		of_node_put(np);
		return false;
	}
	alioth_imem = ioremap(res.start, resource_size(&res));
	pr_info("alioth: imem res=%pa..%pa map=%d\n", &res.start, &res.end,
		!!alioth_imem);
	of_node_put(np);
	return !!alioth_imem;
}

/* Last occurrence of needle in buf[0..len), or -1. */
static int alioth_buf_rfind(const char *buf, size_t len, const char *needle)
{
	size_t nlen = strlen(needle);
	size_t i;

	if (nlen == 0 || len < nlen)
		return -1;
	for (i = len - nlen + 1; i-- > 0; )
		if (!memcmp(buf + i, needle, nlen))
			return (int)i;
	return -1;
}

static void alioth_imem_put_panic(u8 kind, const char *log, size_t len)
{
	static const char *const marks[] = {
		"SError Interrupt on CPU",
		"Insufficient stack space",
		"Kernel panic - not syncing",
		"PANIC:",
	};
	u8 hdr[16];
	size_t start = len, n, n1, n2;
	unsigned int i;

	if (!alioth_imem || !log || !len)
		return;

	/* Start at the earliest of the last occurrences of the panic
	 * markers; if none is found keep the tail of the log. */
	for (i = 0; i < ARRAY_SIZE(marks); i++) {
		int off = alioth_buf_rfind(log, len, marks[i]);

		if (off >= 0 && (size_t)off < start)
			start = (size_t)off;
	}
	if (start >= len)
		start = len > ALIOTH_IMEM_MAX ? len - ALIOTH_IMEM_MAX : 0;
	n = len - start;
	if (n > ALIOTH_IMEM_MAX)
		n = ALIOTH_IMEM_MAX;
	n1 = min_t(size_t, n, ALIOTH_IMEM_SEG1_MAX);
	n2 = n - n1;

	put_unaligned_le32(ALIOTH_IMEM_MAGIC, hdr);
	hdr[4] = ALIOTH_IMEM_VER;
	hdr[5] = kind;
	put_unaligned_le16((u16)n, hdr + 6);
	put_unaligned_le32(alioth_boot_ms(), hdr + 8);
	put_unaligned_le32(crc32(~0U, log + start, n), hdr + 12);
	memcpy_toio(alioth_imem + ALIOTH_IMEM_OFF_HDR, hdr, sizeof(hdr));
	memcpy_toio(alioth_imem + ALIOTH_IMEM_OFF_SEG1, log + start, n1);
	if (n2)
		memcpy_toio(alioth_imem + ALIOTH_IMEM_OFF_SEG2,
			    log + start + n1, n2);
	/* Make the writes visible before the reset. */
	mb();
}

/* Read the previous boot's IMEM panic log (if any) and print it into kmsg,
 * so it lands in this boot's minidump.  Called once from the init function. */
static void alioth_imem_report_panic(void)
{
	static char buf[ALIOTH_IMEM_MAX + 1];
	u8 hdr[16];
	u32 magic, t_ms, crc;
	u16 len;
	u8 ver, kind;
	size_t n1, n2;
	char *p;

	if (!alioth_imem)
		return;
	memcpy_fromio(hdr, alioth_imem + ALIOTH_IMEM_OFF_HDR, sizeof(hdr));
	magic = get_unaligned_le32(hdr);
	ver = hdr[4];
	kind = hdr[5];
	len = get_unaligned_le16(hdr + 6);
	t_ms = get_unaligned_le32(hdr + 8);
	crc = get_unaligned_le32(hdr + 12);
	if (magic != ALIOTH_IMEM_MAGIC || ver != ALIOTH_IMEM_VER ||
	    len == 0 || len > ALIOTH_IMEM_MAX) {
		pr_info("alioth: imem no panic log (magic=%#x ver=%u len=%u crc=%#x)\n",
			magic, ver, len, crc);
		return;
	}
	n1 = min_t(size_t, len, ALIOTH_IMEM_SEG1_MAX);
	n2 = len - n1;
	memcpy_fromio(buf, alioth_imem + ALIOTH_IMEM_OFF_SEG1, n1);
	if (n2)
		memcpy_fromio(buf + n1, alioth_imem + ALIOTH_IMEM_OFF_SEG2, n2);
	buf[len] = '\0';
	if (crc32(~0U, buf, len) != crc) {
		pr_info("alioth: imem panic log crc mismatch (len=%u crc=%#x got=%#x)\n",
			len, crc, crc32(~0U, buf, len));
		return;
	}

	pr_info("alioth: imem panic log ver=%u kind=%u t=%ums len=%u\n",
		ver, kind, t_ms, len);
	/* One printk record is capped at LOG_LINE_MAX, so print line by line. */
	p = buf;
	while (*p) {
		char *nl = strchr(p, '\n');

		if (nl)
			*nl = '\0';
		if (*p)
			pr_info("alioth: imem| %s\n", p);
		if (!nl)
			break;
		p = nl + 1;
	}
}

/* Storage-free liveness sampler: the hang thread and heartbeat submit block
 * I/O every round, so a storage stall silences them while the machine is
 * still alive.  This thread only reads per-CPU tick counters and the SMC /
 * exec atomics, then writes SDAM slot E; it never touches the block layer
 * and never sleeps (CNTVCT busy-wait, like every probe in this port). */
#define ALIOTH_SDAM_PERIOD_MS	250

static int alioth_sdam_thread(void *unused)
{
	u32 last[NR_CPUS] = { 0 };
	unsigned int cpu;

	for (;;) {
		u32 tick_mask = 0;

		alioth_spin_ms(ALIOTH_SDAM_PERIOD_MS);
		for_each_online_cpu(cpu) {
			u32 now = per_cpu(alioth_ticks, cpu);

			if (cpu < 32 && now != last[cpu])
				tick_mask |= 1u << cpu;
			last[cpu] = now;
		}
		alioth_sdam_put_live(tick_mask);
	}

	return 0;
}

/* What the previous boot left behind; called once, before the first beat
 * overwrites it. */
static void alioth_sdam_report(void)
{
	u8 buf[16], best[16];
	u16 seq, best_seq = 0;
	int best_slot = -1;
	unsigned int i;

	pr_info("alioth: sdam base=%#x nvmem=%d regmap=%d\n",
		alioth_sdam_base, !!alioth_sdam, !!alioth_sdam_regmap);

	/* Raw picture of the whole gauge-free window (0x40..0x7f).  The ver=18
	 * note did not show up at 0x55 in the first two rounds while the panic
	 * record at 0x65 did, so print the bytes instead of guessing. */
	{
		static const u32 dump_off[6] = { 0x40, 0x50, 0x60, 0x70,
						 0x90, 0xa0 };
		u8 raw[16];
		u32 k;

		for (k = 0; k < ARRAY_SIZE(dump_off); k++) {
			if (alioth_sdam_read_at(dump_off[k], raw,
						sizeof(raw)) < 0)
				continue;
			pr_info("alioth: sdam raw %#04x: %*phN\n", dump_off[k],
				16, raw);
		}
	}

	/* SError fault context reused M1 on the previous boot's panic path.
	 * Read it before the merged loop: neither version passes the merged
	 * ver=10 check, so it would otherwise show as raw bytes.
	 *
	 * ver=17 carries the apps-SMMU fault latches (CB/SID/FAR/FSR); the
	 * older ver=16 carried PC+ESR there instead (PC now lives in the 4 B
	 * slot at 0x7c and ESR in slot F ver=15). */
	if (alioth_sdam_read_at(ALIOTH_SDAM_SLOT_M1, buf, sizeof(buf)) >= 0 &&
	    buf[0] == ALIOTH_SDAM_V1_MAGIC && buf[1] == 17 &&
	    alioth_sdam_crc8(buf, 15) == buf[15]) {
		u16 cb = get_unaligned_le16(buf + 4);

		if (cb == 0xffff)
			pr_info("alioth: serror ctx cpu=%u kind=%u smmu=none gfsr=%#x\n",
				buf[2], buf[3], buf[14]);
		else
			pr_info("alioth: serror ctx cpu=%u kind=%u smmu cb=%u sid=%#x far=%#x fsr=%#x fsynr0=%#x gfsr=%#x\n",
				buf[2], buf[3], cb,
				get_unaligned_le16(buf + 6),
				get_unaligned_le32(buf + 8),
				buf[12], buf[13], buf[14]);
	} else if (buf[0] == ALIOTH_SDAM_V1_MAGIC && buf[1] == 17) {
		/* A 16 B SPMI write can tear in the panic path.  Print the
		 * fields even with a bad CRC: the CB/SID/FAR are still useful
		 * for locating the fault, and a torn record beats none. */
		pr_info("alioth: serror ctx torn crc=%#x (calc=%#x) cpu=%u kind=%u smmu cb=%u sid=%#x far=%#x fsr=%#x fsynr0=%#x gfsr=%#x\n",
			buf[15], alioth_sdam_crc8(buf, 15), buf[2], buf[3],
			get_unaligned_le16(buf + 4),
			get_unaligned_le16(buf + 6),
			get_unaligned_le32(buf + 8),
			buf[12], buf[13], buf[14]);
	} else if (buf[0] == ALIOTH_SDAM_V1_MAGIC && buf[1] == 16) {
		pr_info("alioth: serror ctx cpu=%u kind=%u pc=%#x esr=%#x\n",
			buf[2], buf[3], get_unaligned_le32(buf + 4),
			get_unaligned_le32(buf + 8));
	}

	/* Reset-path note (ver=18, 8 B): which side dropped PS_HOLD.  Two
	 * copies are written (0x55 and 0x5d); take whichever validates. */
	{
		static const u32 roff[2] = { ALIOTH_SDAM_SLOT_RESET,
					     ALIOTH_SDAM_SLOT_RESET2 };
		u32 k;

		for (k = 0; k < 2; k++) {
			u8 tmp[ALIOTH_SDAM_RESET_LEN];
			bool b0_bad;

			if (alioth_sdam_read_at(roff[k], buf,
						ALIOTH_SDAM_RESET_LEN) < 0)
				continue;
			/* Another writer has been seen replacing byte 0 of the 0x5d
			 * copy (0xa5 -> 0x68/0x59/...) while bytes 1..7 and the CRC
			 * stayed intact: crc over 0xa5||bytes 1..6 matched every dump
			 * 12-19..12-26.  Re-check with the magic put back, so the note
			 * is not lost to that clobber (pitfall 7.54). */
			b0_bad = buf[0] != ALIOTH_SDAM_V1_MAGIC;
			memcpy(tmp, buf, sizeof(tmp));
			tmp[0] = ALIOTH_SDAM_V1_MAGIC;
			if (tmp[1] == 18 && alioth_sdam_crc8(tmp, 7) == tmp[7]) {
				if (b0_bad)
					pr_info("alioth: sreset code=%u cpu=%u t=%ums slot=%#x b0=%#x\n",
						tmp[2], tmp[3],
						(u32)tmp[4] | ((u32)tmp[5] << 8) |
							((u32)tmp[6] << 16),
						roff[k], (u32)buf[0]);
				else
					pr_info("alioth: sreset code=%u cpu=%u t=%ums slot=%#x\n",
						tmp[2], tmp[3],
						(u32)tmp[4] | ((u32)tmp[5] << 8) |
							((u32)tmp[6] << 16),
						roff[k]);
				break;
			}
			if (tmp[1] == 18)
				pr_info("alioth: sreset torn crc=%#x (calc=%#x) code=%u cpu=%u slot=%#x\n",
					tmp[7], alioth_sdam_crc8(tmp, 7), tmp[2],
					tmp[3], roff[k]);
		}
	}

	/* M1/M2 (ver=8): the merged continuous record.  Take the newer of
	 * the two, so a torn final write still leaves the previous sample
	 * readable.  smc_inflight is the verdict (a positive residue means
	 * an SMC call is stuck in EL3). */
	for (i = 0; i < 2; i++) {
		u32 off = i ? ALIOTH_SDAM_SLOT_M2 : ALIOTH_SDAM_SLOT_M1;

		if (alioth_sdam_read_at(off, buf, sizeof(buf)) < 0)
			continue;
		if (buf[0] != ALIOTH_SDAM_V1_MAGIC || buf[1] != 10 ||
		    alioth_sdam_crc8(buf, 15) != buf[15])
			continue;
		seq = get_unaligned_le16(buf + 2);
		/* Signed 16-bit delta: correct across the u16 wrap. */
		if (best_slot < 0 || (s16)(seq - best_seq) > 0) {
			best_seq = seq;
			memcpy(best, buf, sizeof(best));
			best_slot = (int)i;
		}
	}
	if (best_slot < 0) {
		/* Say what is actually in the slots: an all-zero slot means the
		 * writer never ran, a foreign value means somebody else
		 * wrote there, and a torn record of ours fails the CRC. */
		for (i = 0; i < 2; i++) {
			u32 off = i ? ALIOTH_SDAM_SLOT_M2 : ALIOTH_SDAM_SLOT_M1;

			if (alioth_sdam_read_at(off, buf, sizeof(buf)) < 0) {
				pr_info("alioth: sdam merged slot %#x unreadable\n",
					off);
				continue;
			}
			pr_info("alioth: sdam merged slot %#x raw: %02x %02x %02x %02x "
				"%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
				off, buf[0], buf[1], buf[2], buf[3], buf[4],
				buf[5], buf[6], buf[7], buf[8], buf[9], buf[10],
				buf[11], buf[12], buf[13], buf[14], buf[15]);
		}
		pr_info("alioth: sdam merged no valid record (slots %#x/%#x)\n",
			ALIOTH_SDAM_SLOT_M1, ALIOTH_SDAM_SLOT_M2);
	} else {
		pr_info("alioth: sdam merged seq=%u t=%ums hseq=%u miss=%#x "
			"tick=%#x inflight=%d exec=%u rt_sts=%#x (slot %c)\n",
			best_seq, get_unaligned_le32(best + 4),
			get_unaligned_le16(best + 8),
			best[10], best[11], (s8)best[12], best[13], best[14],
			best_slot == 0 ? '1' : '2');
	}

	/* LIVE (ver=13 jiffies / ver=22 ktime): the liveness thread's last
	 * sample of the PMIC's RT_STS.  bit0 KPDPWR_N_SET means the PMIC was
	 * being asked to reset through KPDPWR when the machine died. */
	if (alioth_sdam_read_at(ALIOTH_SDAM_SLOT_LIVE, buf, ALIOTH_SDAM_LIVE_LEN) >= 0 &&
	    buf[0] == ALIOTH_SDAM_V1_MAGIC && (buf[1] == 13 || buf[1] == 22) &&
	    alioth_sdam_crc8(buf, 6) == buf[6])
		pr_info("alioth: slive t=%ums rt_sts=%#x%s%s%s\n",
			(u32)buf[2] | ((u32)buf[3] << 8) | ((u32)buf[4] << 16),
			buf[5],
			(buf[5] & 0x1) ? " KPDPWR_N_SET" : "",
			(buf[5] & 0x20) ? " KPDPWR_RESIN_BARK_N_SET" : "",
			buf[1] == 22 ? " ktime" : "");

	/* Slot F: ver=10 is the kernel shutdown record (kernel_restart()/
	 * kernel_power_off()/kernel_halt() call kmsg_dump(SHUTDOWN)), ver=14
	 * is the kernel panic record (panic() calls kmsg_dump(PANIC)).  With
	 * max_reason = KMSG_DUMP_SHUTDOWN both reach the dumper.  Say the
	 * absent case explicitly: an empty slot F is the evidence. */
	if (alioth_sdam_read_at(ALIOTH_SDAM_SLOT_F, buf, sizeof(buf)) >= 0) {
		if (buf[0] == ALIOTH_SDAM_V1_MAGIC && buf[1] == 10 &&
		    alioth_sdam_crc8(buf, 15) == buf[15])
			pr_info("alioth: sdown seq=%u t=%ums reason=%u state=%u\n",
				get_unaligned_le16(buf + 2),
				get_unaligned_le32(buf + 4), buf[8], buf[9]);
		else if (buf[0] == ALIOTH_SDAM_V1_MAGIC && buf[1] == 14 &&
			 alioth_sdam_crc8(buf, 15) == buf[15])
			pr_info("alioth: spanic seq=%u t=%ums reason=%u state=%u caller=%#x kind=%u\n",
				get_unaligned_le16(buf + 2),
				get_unaligned_le32(buf + 4), buf[8], buf[9],
				get_unaligned_le32(buf + 10), buf[14]);
		else if (buf[0] == ALIOTH_SDAM_V1_MAGIC && buf[1] == 15 &&
			 alioth_sdam_crc8(buf, 15) == buf[15]) {
			u8 pcbuf[4] = { 0 };

			alioth_sdam_read_at(ALIOTH_SDAM_SLOT_SFAR, pcbuf,
					    sizeof(pcbuf));
			pr_info("alioth: spanic seq=%u t=%ums reason=%u state=%u "
				"esr=%#x kind=%u pc=%#x\n",
				get_unaligned_le16(buf + 2),
				get_unaligned_le32(buf + 4), buf[8], buf[9],
				get_unaligned_le32(buf + 10), buf[14],
				get_unaligned_le32(pcbuf));
		}
		else
			pr_info("alioth: sdown none (magic=%#x ver=%u crc=%#x)\n",
				buf[0], buf[1], buf[15]);
	}

	/* RAS error-record nodes (ver=19 at 0x9c), written by the SError
	 * handler.  A CRC-valid record means the handler ran and sampled the
	 * nodes; nr_valid=0 means all ERR<n>STATUS read back zero (the source
	 * is outside the CPU's RAS coverage). */
	{
		int rrc = alioth_sdam_read_at(ALIOTH_SDAM_SLOT_RAS, buf,
					      sizeof(buf));

		pr_info("alioth: sras raw rc=%d %*phN\n", rrc, 16, buf);
		if (rrc >= 0 && buf[0] == ALIOTH_SDAM_V1_MAGIC &&
		    buf[1] == 23 && alioth_sdam_crc8(buf, 15) == buf[15]) {
			u32 cip = get_unaligned_le32(buf + 8);
			u32 carg = get_unaligned_le32(buf + 4);
			u32 ct = (u32)buf[12] | ((u32)buf[13] << 8) |
				 ((u32)buf[14] << 16);

			/* bit31 of arg = user PC: the ip field is a truncated
			 * user address, so do not re-add the kernel base and do
			 * not run %pS on it (pitfall 7.57). */
			if (buf[3] == ALIOTH_CTX_SAMPLE &&
			    (carg & 0x80000000U))
				pr_info("alioth: ctx cpu=%u kind=%u(%s) arg=%#x(pid %u) user_ip=%#x sym=user t=%ums\n",
					buf[2], buf[3], alioth_ctx_name(buf[3]),
					carg, carg & 0x7fffffffU, cip, ct);
			else
				pr_info("alioth: ctx cpu=%u kind=%u(%s) arg=%#x ip=%#x sym=%pS t=%ums\n",
					buf[2], buf[3], alioth_ctx_name(buf[3]),
					carg, cip,
					(void *)(0xffffffc000000000UL | cip), ct);
		}
		if (rrc >= 0 &&
	    buf[0] == ALIOTH_SDAM_V1_MAGIC && buf[1] == 19 &&
	    alioth_sdam_crc8(buf, 15) == buf[15])
		pr_info("alioth: sras nr_nodes=%u nr_valid=%u mask=%#x "
			"n0=%u s0=%#x n1=%u s1=%#x\n",
			buf[2], buf[3], buf[4], buf[5],
			get_unaligned_le32(buf + 6), buf[10],
			get_unaligned_le32(buf + 11));
	}

	/* Candidate-work hit map (ver=21 at 0xac): which of the two 30 s
	 * delayed works (regulator cleanup / dm-bufio cleanup) and how far
	 * into regulator_late_cleanup this boot got before the SError. */
	{
		int hrc = alioth_sdam_read_at(ALIOTH_SDAM_SLOT_HITS, buf,
					      ALIOTH_SDAM_HITS_LEN);

		if (hrc == ALIOTH_SDAM_HITS_LEN &&
		    buf[0] == ALIOTH_SDAM_V1_MAGIC && buf[1] == 21 &&
		    alioth_sdam_crc8(buf, 7) == buf[7])
			pr_info("alioth: hits mask=%#x last=%u t=%ums\n",
				buf[2], buf[3],
				(u32)buf[4] | ((u32)buf[5] << 8) |
					((u32)buf[6] << 16));
		else if (hrc == ALIOTH_SDAM_HITS_LEN &&
			 buf[0] == ALIOTH_SDAM_V1_MAGIC && buf[1] == 21)
			pr_info("alioth: hits torn crc=%#x (calc=%#x) mask=%#x last=%u\n",
				buf[7], alioth_sdam_crc8(buf, 7), buf[2],
				buf[3]);
	}

	/* Progress-code trace (0xb4): the union of the reset-note codes seen
	 * this boot.  Printed before the self-test below, which rewrites it
	 * for this boot. */
	{
		u8 tb[ALIOTH_SDAM_TRACE_LEN];
		int trc = alioth_sdam_read_at(ALIOTH_SDAM_SLOT_TRACE, tb,
					      sizeof(tb));

		if (trc == ALIOTH_SDAM_TRACE_LEN &&
		    (tb[10] & 0xf0) == 0xa0 &&
		    alioth_sdam_crc8(tb, 11) == tb[11])
			pr_info("alioth: trace bits=%*phN\n", 11, tb);
		else if (trc == ALIOTH_SDAM_TRACE_LEN)
			pr_info("alioth: trace torn %*phN\n",
				ALIOTH_SDAM_TRACE_LEN, tb);
		else
			pr_info("alioth: trace read rc=%d\n", trc);
	}

	/* Spin-idle timeout snapshot (7 B records, magic 0x5C).  Written by
	 * adreno_spin_idle_debug() after the partition writers have wedged. */
	{
		static const char * const pnames[ALIOTH_PDIAG_NR] = {
			"sGFSR", "CP_INT", "RBBM_STATUS", "CP_HW_FAULT",
			"RBBM_INT0", "CP_RPTR", "SPTPRAC_PWR"
		};
		u8 pb[7];
		unsigned int k;

		for (k = 0; k < ALIOTH_PDIAG_NR; k++) {
			int prc = alioth_sdam_read_at(alioth_pdiag_off[k],
						      pb, sizeof(pb));

			if (prc != sizeof(pb) ||
			    pb[0] != ALIOTH_SDAM_PDIAG_MAGIC || pb[1] != k)
				continue;
			if (alioth_sdam_crc8(pb, 6) == pb[6])
				pr_info("alioth: pdiag %s=0x%08x\n", pnames[k],
					(u32)pb[2] | ((u32)pb[3] << 8) |
					((u32)pb[4] << 16) | ((u32)pb[5] << 24));
			else
				pr_info("alioth: pdiag %s torn crc=%#x calc=%#x\n",
					pnames[k], pb[6], alioth_sdam_crc8(pb, 6));
		}
	}

	/* Note self-test.  The panic path writes the ver=18 record to 0x55 and
	 * 0x5d, and three rounds produced no such record while slot F landed
	 * fine.  Write the same record once here, in normal context with the
	 * PMIC awake, and read it back, so the next dump says whether the write
	 * path or the panic context is the problem.  code 9 marks the
	 * self-test, so it cannot be mistaken for a reset. */
	alioth_reset_note(9);
	{
		static const u32 soff[2] = { ALIOTH_SDAM_SLOT_RESET,
					     ALIOTH_SDAM_SLOT_RESET2 };
		u8 rb[ALIOTH_SDAM_RESET_LEN];
		u32 k;

		for (k = 0; k < 2; k++) {
			if (alioth_sdam_read_at(soff[k], rb, sizeof(rb)) < 0) {
				pr_info("alioth: sreset selftest slot=%#x unreadable\n",
					soff[k]);
				continue;
			}
			pr_info("alioth: sreset selftest slot=%#x byte0=%#x ver=%u code=%u t=%ums crc=%s\n",
				soff[k], rb[0], rb[1], rb[2],
				(u32)rb[4] | ((u32)rb[5] << 8) |
					((u32)rb[6] << 16),
				alioth_sdam_crc8(rb, 7) == rb[7] ? "ok" :
								"bad");
		}
	}
}

/*
 * TZ log capture.
 *
 * The reboot investigation ended up with "the secure side pulled PS_HOLD" as
 * the only explanation left (notes/reboot-investigation.md): no panic, no
 * APSS watchdog bite, no "Restarting system", and the kernel's own PS_HOLD
 * writer was never observed.  What the secure side had to say about it is in
 * TZ's log ring, which lives in DRAM and therefore dies with the machine.
 *
 * So the heartbeat (which already runs four times a second and is the one
 * thread that is still alive when the log stops) copies out whatever TZ
 * appended since the last beat and prints it, so the text ends up in the
 * kmsg window and in the 8 KiB tail -- the last thing in the dump.
 */
#define ALIOTH_TZLOG_CHUNK	2048
#define ALIOTH_TZLOG_MAX_PRINTED	(256 * 1024)

static void alioth_tz_log_capture_one(const char *tag,
				      int (*poll)(char *out, size_t max),
				      u32 *printed)
{
	static char buf[ALIOTH_TZLOG_CHUNK];
	int n;

	/*
	 * Poll even after the ring-text budget is spent.  The tzdiag/psci
	 * counter lines ("alioth: tzdiag: ...") are printed by the poller
	 * itself (alioth_tz_log_poll() -> tzdbg_live_scan()), not returned
	 * here, so the old early return cut exactly the window that matters:
	 * measured 2026-12-27, the 256 KiB of ring text ran out at ~115 s
	 * while CPU0 stopped at ~137 s.  The budget now limits only the ring
	 * text, which is what *printed counts; the counters keep coming.
	 */
	n = poll(buf, sizeof(buf) - 1);
	if (n <= 0)
		return;

	if (*printed >= ALIOTH_TZLOG_MAX_PRINTED)
		return;

	if ((u32)n > ALIOTH_TZLOG_MAX_PRINTED - *printed) {
		n = ALIOTH_TZLOG_MAX_PRINTED - *printed;
		if (n <= 0)
			return;
	}
	*printed += n;

	/* One pr_info per chunk: the text is already line terminated. */
	pr_info("alioth: %s: %s", tag, buf);
}

static void alioth_tz_log_capture(void)
{
	static u32 printed_tz, printed_hyp, printed_qsee;

	alioth_tz_log_capture_one("tzlog", alioth_tz_log_poll, &printed_tz);
	alioth_tz_log_capture_one("hyplog", alioth_hyp_log_poll, &printed_hyp);
	alioth_tz_log_capture_one("qseelog", alioth_qsee_log_poll,
				  &printed_qsee);
}

/*
 * Text black box.
 *
 * The kmsg ring cannot say what the machine was printing at the wall: its
 * snapshot is written by a thread that dies with the machine, and a full
 * 2 MiB ring only gives kmsg_dump_get_buffer() the newest window that fits,
 * not prints emitted between the last snapshot and the reset.
 *
 * This console keeps the last 8 KiB of printk in memory we own, and the
 * heartbeat writes that tail to the partition through the same non-blocking
 * submit as the ladder -- four times a second, 4 KiB of text each time, in
 * eight rotating slots after the ladder.  Only the heartbeat flushes it; the
 * panic callback never performs block I/O.
 */
static char alioth_tail_buf[ALIOTH_TAIL_BYTES];
static u32 alioth_tail_len;
static DEFINE_SPINLOCK(alioth_tail_lock);
static u32 alioth_tail_seq;

static void alioth_tail_console_write(struct console *con, const char *s,
				     unsigned int count)
{
	unsigned long flags;
	u32 drop;

	spin_lock_irqsave(&alioth_tail_lock, flags);
	if (count >= ALIOTH_TAIL_BYTES) {
		memcpy(alioth_tail_buf, s + count - ALIOTH_TAIL_BYTES,
		       ALIOTH_TAIL_BYTES);
		alioth_tail_len = ALIOTH_TAIL_BYTES;
	} else {
		if (alioth_tail_len + count > ALIOTH_TAIL_BYTES) {
			drop = alioth_tail_len + count - ALIOTH_TAIL_BYTES;
			memmove(alioth_tail_buf, alioth_tail_buf + drop,
				alioth_tail_len - drop);
			alioth_tail_len -= drop;
		}
		memcpy(alioth_tail_buf + alioth_tail_len, s, count);
		alioth_tail_len += count;
	}
	spin_unlock_irqrestore(&alioth_tail_lock, flags);
}

static struct console alioth_tail_console = {
	.name	= "alioth-tail",
	.write	= alioth_tail_console_write,
	.flags	= CON_ENABLED | CON_PRINTBUFFER,
	.index	= -1,
};

/* Copy the tail into one rotating 4 KiB slot (header: when, and why). */
static void alioth_tail_flush(const char *why)
{
	/* Static, not on the stack: this runs from a kthread whose frame is
	 * already deep, and 4 KiB there trips -Wframe-larger-than.  The heartbeat
	 * is the only caller, and it is the only writer of the sequence and of
	 * these bytes. */
	static char rec[ALIOTH_BLOCK_SIZE];
	unsigned long flags;
	u32 len, seq;
	loff_t off;
	int hlen;

	if (alioth_opt(ALIOTH_OPT_NO_PARTITION_IO))
		return;
	if (!alioth_dump_target())
		return;
	if (!READ_ONCE(alioth_dump_layout_ok))
		return;

	memset(rec, 0, sizeof(rec));
	hlen = scnprintf(rec, 64, "==== tail t=%ums %s cl=%d ====\n",
			 (unsigned int)div_u64(ktime_get_ns(), 1000000), why,
			 console_loglevel);

	spin_lock_irqsave(&alioth_tail_lock, flags);
	len = alioth_tail_len;
	if (len > ALIOTH_BLOCK_SIZE - hlen)
		len = ALIOTH_BLOCK_SIZE - hlen;
	memcpy(rec + hlen, alioth_tail_buf + alioth_tail_len - len, len);
	spin_unlock_irqrestore(&alioth_tail_lock, flags);

	seq = ++alioth_tail_seq;
	off = ALIOTH_TAIL_OFF + (loff_t)(seq & (ALIOTH_TAIL_SLOTS - 1)) *
		ALIOTH_BLOCK_SIZE;
	alioth_submit_block(off, rec);
}

/*
 * Fixed-time event tracer (see include/linux/alioth_evt.h).
 *
 * A fixed failure time needs a fixed arming point, so two things are recorded:
 *
 *	- every timer armed at least ALIOTH_EVT_FAR_MS into the future, printed
 *	  at arming time together with the delay it asked for.  A "30 s later"
 *	  event therefore shows up as `alioth: timer-arm ... +30000ms <fn>`
 *	  before it ever fires, which names the driver that asked for it.
 *	- every timer / hrtimer / workqueue / threaded-IRQ callback that runs
 *	  inside [ALIOTH_EVT_LO_MS, ALIOTH_EVT_HI_MS), the window that brackets
 *	  the SError.  Each distinct callback is printed once with its first
 *	  timestamp (a 10 Hz timer must not flood the ring), and the *last*
 *	  ALIOTH_EVT_RING callbacks are reprinted on every heartbeat from
 *	  ALIOTH_EVT_LAST_MS on, so the text tail holds the immediate sequence
 *	  even when the culprit is a callback that repeats.
 *
 * Both hooks run from any context (hardirq for hrtimers, softirq for timers,
 * worker for workqueues), so the hot path is one READ_ONCE of a flag that the
 * heartbeat thread turns on, and the table is guarded by a raw spinlock.
 */
#define ALIOTH_EVT_MAX		192
#define ALIOTH_EVT_RING		16
#define ALIOTH_EVT_FAR_MS	5000
#define ALIOTH_EVT_LO_MS	24000
#define ALIOTH_EVT_HI_MS	34000
#define ALIOTH_EVT_LAST_MS	30500

struct alioth_evt {
	void *fn;
	u32 first_ms;
	u32 count;
	u16 kind;
};

struct alioth_evt_ring {
	void *fn;
	u32 t_ms;
	u16 kind;
};

static struct alioth_evt alioth_evt_tab[ALIOTH_EVT_MAX];
static atomic_t alioth_evt_n = ATOMIC_INIT(0);
static struct alioth_evt_ring alioth_evt_ring[ALIOTH_EVT_RING];
static atomic_t alioth_evt_ring_n = ATOMIC_INIT(0);
static DEFINE_RAW_SPINLOCK(alioth_evt_lock);
static bool alioth_evt_ready;	/* bootlog init has run */
static bool alioth_evt_on;	/* inside the window */

static const char *alioth_evt_name(unsigned int kind)
{
	switch (kind) {
	case ALIOTH_EVT_TIMER:
		return "timer";
	case ALIOTH_EVT_HRTIMER:
		return "hrtimer";
	case ALIOTH_EVT_WORK:
		return "work";
	case ALIOTH_EVT_IRQ:
		return "irq";
	case ALIOTH_EVT_TIMER_ARM:
		return "timer-arm";
	case ALIOTH_EVT_TASKLET:
		return "tasklet";
	default:
		return "?";
	}
}

/* First time this (fn, kind) is seen?  Counts the repeats either way. */
static bool alioth_evt_new(void *fn, unsigned int kind, u32 t)
{
	unsigned long flags;
	bool fresh = false;
	int i, n;

	raw_spin_lock_irqsave(&alioth_evt_lock, flags);
	n = atomic_read(&alioth_evt_n);
	for (i = 0; i < n; i++) {
		if (alioth_evt_tab[i].fn == fn &&
		    alioth_evt_tab[i].kind == kind) {
			alioth_evt_tab[i].count++;
			break;
		}
	}
	if (i == n && n < ALIOTH_EVT_MAX) {
		alioth_evt_tab[n].fn = fn;
		alioth_evt_tab[n].first_ms = t;
		alioth_evt_tab[n].count = 1;
		alioth_evt_tab[n].kind = kind;
		atomic_set(&alioth_evt_n, n + 1);
		fresh = true;
	}
	raw_spin_unlock_irqrestore(&alioth_evt_lock, flags);
	return fresh;
}

void alioth_evt_note(void *fn, unsigned int kind)
{
	u32 t;
	int slot;

	if (!READ_ONCE(alioth_evt_on) || !fn)
		return;

	t = alioth_boot_ms();
	slot = (int)(atomic_inc_return(&alioth_evt_ring_n) - 1);
	slot &= ALIOTH_EVT_RING - 1;
	alioth_evt_ring[slot].fn = fn;
	alioth_evt_ring[slot].t_ms = t;
	alioth_evt_ring[slot].kind = (u16)kind;

	if (alioth_evt_new(fn, kind, t))
		pr_info("alioth: evt %s t=%ums cpu=%u %ps\n",
			alioth_evt_name(kind), t, raw_smp_processor_id(), fn);
}

/*
 * Every delayed_work shares one timer callback (delayed_work_timer_fn), so the
 * timer function alone cannot say who asked for the delay -- and keying the
 * table on it would report only the very first delayed work of the boot.  The
 * work it stands for is what names the driver, so resolve it here.
 */
void alioth_timer_arm(struct timer_list *timer, void *fn,
		      unsigned long delta_ms)
{
	struct delayed_work *dw;
	void *site = fn;
	u32 t;

	if (!READ_ONCE(alioth_evt_ready) || !fn)
		return;

	if (fn == (void *)delayed_work_timer_fn) {
		dw = from_timer(dw, timer, timer);
		if (dw->work.func)
			site = (void *)dw->work.func;
	}

	t = alioth_boot_ms();
	if (alioth_evt_new(site, ALIOTH_EVT_TIMER_ARM, t))
		pr_info("alioth: timer-arm t=%ums +%lums %ps\n",
			t, delta_ms, site);
}

/* Called once per heartbeat: open the window, then reprint the last events. */
static void alioth_evt_beat(void)
{
	struct alioth_evt_ring *e;
	u32 t;
	int i, idx, cnt;

	if (!READ_ONCE(alioth_evt_ready))
		return;
	t = alioth_boot_ms();
	if (!READ_ONCE(alioth_evt_on)) {
		/* Open only inside [LO, HI).  Without the HI check a closed window
		 * reopened on every beat after HI and printed
		 * `alioth: evt window open t=<真实 ms> (24000ms..34000ms)` for the
		 * rest of the boot (pitfall 7.55). */
		if (t < ALIOTH_EVT_LO_MS || t >= ALIOTH_EVT_HI_MS)
			return;
		WRITE_ONCE(alioth_evt_on, true);
		pr_info("alioth: evt window open t=%ums (%ums..%ums)\n",
			t, ALIOTH_EVT_LO_MS, ALIOTH_EVT_HI_MS);
	}
	if (t >= ALIOTH_EVT_HI_MS) {
		WRITE_ONCE(alioth_evt_on, false);
		return;
	}
	if (t < ALIOTH_EVT_LAST_MS)
		return;

	cnt = atomic_read(&alioth_evt_ring_n);
	for (i = 0; i < ALIOTH_EVT_RING; i++) {
		idx = (cnt - ALIOTH_EVT_RING + i) & (ALIOTH_EVT_RING - 1);
		e = &alioth_evt_ring[idx];
		if (!e->fn || !e->t_ms || e->t_ms < ALIOTH_EVT_LO_MS)
			continue;
		pr_info("alioth: evt-last t=%ums %s %ps\n",
			e->t_ms, alioth_evt_name(e->kind), e->fn);
	}
}

/*
 * Heartbeat with a printk round trip (ALIOTH_OPT_HB).
 *
 * Everything in a dump is either the kmsg ring (which stops when printk
 * stops) or the ladder (which needs no printk).  This thread writes both, in
 * a known order, so one dump can answer "did the last timestamp mean the
 * machine died, or that printing did":
 *
 *	HB-IN     ladder  -- reached the beat (arg low byte = observed tick mask)
 *	          printk  -- one line into the ring and to the console
 *	HB-PRINTK ladder  -- pr_info() returned
 *	          SDAM resolve/report -> HB-SDAM
 *	          tail flush -> HB-TAIL, TZ capture -> HB-TZ
 *	          SDAM put (1 Hz) -> HB-OUT (the whole beat completed)
 *
 * The stage tags name the step that did not return.  In particular a missing
 * HB-OUT alone is not evidence of a printk stall: it can also mean SDAM,
 * tail or TZ stalled after HB-PRINTK, and a dead machine stops all of them.
 * The tick mask only records CPUs on which a scheduler tick was observed
 * since the previous beat; an idle NO_HZ CPU may not tick, so it is not by
 * itself a CPU-liveness measurement (use IPI/ack evidence for that).
 *
 * Busy-waits on CNTVCT for the same reason every other probe here does: on
 * this port a thread that sleeps is not reliably woken again.
 */
#define ALIOTH_HB_PERIOD_MS	250

static int alioth_hb_thread(void *unused)
{
	u32 last[NR_CPUS] = { 0 };
	unsigned int n = 0, cpu;
	unsigned int tick_mask;

	for (;;) {
		alioth_spin_ms(ALIOTH_HB_PERIOD_MS);
		tick_mask = 0;
		for_each_online_cpu(cpu) {
			u32 now = per_cpu(alioth_ticks, cpu);

			if (cpu < 32 && now != last[cpu])
				tick_mask |= 1u << cpu;
			last[cpu] = now;
		}
		n++;
		/* jiffies in the high bits: if the scheduler tick stops while this
		 * thread keeps busy-waiting on CNTVCT, the two clocks disagree and
		 * the record says which one stalled.  The low byte is only the set
		 * of CPUs where a tick was observed in this period. */
		alioth_ladder(ALIOTH_LADDER_HB_IN,
			      ((u64)jiffies << 8) | (tick_mask & 0xff));
		/*
		 * The two extra fields are the only evidence about the block
		 * layer that does not need the block layer: "inflight" is the
		 * number of partition writes that were submitted and never
		 * completed (it grows monotonically once the storage stops
		 * answering), and "wret" is what the last snapshot write
		 * returned.  With ALIOTH_OPT_NO_PARTITION_IO, inflight stays 0
		 * and wret is SKIP(1), not 0: a round with no partition I/O is
		 * recognised by `wret=SKIP(1)` in the log.
		 */
		/* pr_err: Android lowers console_loglevel after init, and the
		 * text-tail console only records what reaches the console.
		 * Keep this line alive there; cl= records the filter value. */
		pr_err("alioth: hb %u j=%lu tick=%02x inflight=%u wret=%s(%d) drops=%u cl=%d\n",
			n, jiffies, tick_mask,
			(u32)atomic_read(&alioth_ladder_inflight),
			alioth_wret_text(READ_ONCE(alioth_write_ret)),
			READ_ONCE(alioth_write_ret),
			(u32)atomic_read(&alioth_submit_drops),
			console_loglevel);
		alioth_ladder(ALIOTH_LADDER_HB_PRINTK, n);
		if (alioth_opt(ALIOTH_OPT_PANIC_TEST) &&
		    alioth_boot_ms() >= 5000) {
			pr_info("alioth: PANIC TEST triggered at %ums\n",
				alioth_boot_ms());
			panic("alioth panic test");
		}
		/* The PMIC may still be probing on the first few beats; keep
		 * trying for a while, then say so once and stop. */
		if (!alioth_sdam_reported && alioth_sdam_tries < 40) {
			alioth_sdam_tries++;
			if (alioth_sdam_resolve()) {
				alioth_sdam_report();
				alioth_sdam_reported = true;
				/* From here on this boot owns slots A/B/C/D/E. */
				alioth_sdam_read_done = true;
			} else if (alioth_sdam_tries == 40) {
				pr_info("alioth: pmic sdam never appeared\n");
				/* Nothing to read back; let the writers run. */
				alioth_sdam_read_done = true;
			}
		}
		alioth_ladder(ALIOTH_LADDER_HB_SDAM, n);
		alioth_evt_beat();
		/* Read-only peek at the firmware-owned apps-SMMU latches; the
		 * print happens before the tail flush so a change is captured. */
		alioth_smmu_beat();
		/* TZ/EL2 counters and logs: also before the tail flush, so a
		 * change on this beat (especially right before the SError) is
		 * not left sitting in the buffer until the next beat. */
		alioth_tz_log_capture();
		alioth_ladder(ALIOTH_LADDER_HB_TZ, n);
		alioth_tail_flush("hb");
		alioth_ladder(ALIOTH_LADDER_HB_TAIL, n);
		alioth_ladder(ALIOTH_LADDER_HB_OUT, n);
	}

	return 0;
}

static int alioth_autoexit_thread(void *unused)
{
	u64 end_ns = ktime_get_ns() +
		     (u64)ALIOTH_AUTO_EXIT_MS * NSEC_PER_MSEC;

	/* ktime, not jiffies: the tick can stop while this thread still
	 * busy-waits on CNTVCT, and then the exit would never fire. */
	while (ktime_get_ns() < end_ns)
		alioth_spin_ms(100);
	pr_err("alioth: auto-exit at %ums, restarting\n",
	       (unsigned int)ALIOTH_AUTO_EXIT_MS);
	kernel_restart("alioth-auto");
	return 0;
}

static int __init alioth_bootlog_init(void)
{
	struct task_struct *task;
	/* ktime_get_ns() is tick-quantized at this point: every dump so far
	 * came out 0x5c68b05a (104 ms) or its 4 ms neighbour, so the
	 * generation was a constant.  Mix in the architected counter, whose
	 * epoch survives a warm boot. */
	u64 gen_stamp = read_sysreg(cntvct_el0) ^ ktime_get_ns();

	/* Per-boot generation for ladder/hang records, so a stale partition
	 * residue cannot be mistaken for this boot's evidence. */
	WRITE_ONCE(alioth_boot_gen, (u32)gen_stamp ^ (u32)(gen_stamp >> 32) ^
		   0x5a5a5a5aU);
	pr_info("alioth: boot_gen=%08x\n", READ_ONCE(alioth_boot_gen));

	/* Record which option mask this boot was packaged with: the line lands
	 * in kmsg, i.e. in the body of the minidump as well, so a dump can
	 * never be mistaken for one from a different gate/opt combination. */
	pr_info("alioth: opt=0x%05x gate=%d\n", ALIOTH_OPT_BITS(),
		alioth_probe_level);

	if (alioth_opt(ALIOTH_OPT_NO_PARTITION_IO))
		pr_info("alioth: partition I/O disabled (no dump in this boot)\n");
	if (alioth_opt(ALIOTH_OPT_NO_SDAM))
		pr_info("alioth: PMIC SDAM writes disabled\n");

	/* Keep the ring, drop the serial console: the GENI console write is a
	 * busy-wait in the tty driver, so a UART that stops draining takes
	 * printk -- and every thread that was printing -- with it.
	 *
	 * Measured, though: in this tree the UART console never registers at
	 * all ("geni_se_qup ...: probe of 9c0000.qcom,qupv3_0_geni_se failed
	 * with error -2", "platform 998000.qcom,qup_uart: deferred probe
	 * pending: ... wait for supplier qupv3_se6_tx"), so the only consoles
	 * are "alioth-tail" and "ramoops".  Muting the loglevel therefore
	 * silences our own tail console as well, and userspace puts the
	 * level back (the only writers of console_printk[0] besides this
	 * line are the /dev/kmsg syslog actions and console_verbose()), which
	 * is why the opt=0c00 round still had tail content at 15.97 s.
	 */
	if (alioth_opt(ALIOTH_OPT_QUIET_CONSOLE)) {
		console_loglevel = 0;
		pr_info("alioth: serial console muted (console_loglevel=0)\n");
	}

	alioth_report_powerup_reason();
	alioth_report_wdt();
	if (alioth_imem_resolve())
		alioth_imem_report_panic();
	/* The SDAM is resolved lazily from the heartbeat thread: at
	 * core_initcall the SPMI bus has not probed the PMIC yet, and a
	 * resolve here would only print "unreachable". */
	alioth_logbuf = vmalloc(ALIOTH_LOG_MAX);
	if (!alioth_logbuf)
		return -ENOMEM;
	alioth_panicbuf = vmalloc(ALIOTH_LOG_MAX);
	if (!alioth_panicbuf) {
		vfree(alioth_logbuf);
		alioth_logbuf = NULL;
		return -ENOMEM;
	}

	init_completion(&alioth_write_done);

	alioth_counter_base = read_sysreg(cntvct_el0);
	/* Baseline for the SDAM timestamps (see alioth_boot_ms()). */
	alioth_boot_ms_base = jiffies_to_msecs(jiffies);
	WRITE_ONCE(alioth_evt_ready, true);

	register_console(&alioth_tail_console);
	kmsg_dump_register(&alioth_dumper);
	register_reboot_notifier(&alioth_reboot_nb);

	/* Read the previous boot's log first: the writer below starts replacing
	 * it with this boot's log immediately. */
	alioth_bb_boot_count();
	alioth_bb_take();
	alioth_bbl_replay();
	/* Same idea as the write ladder: the samples the previous boot left
	 * in DDR are the evidence for "which CPU stopped, and where". */
	alioth_hang_replay();
	alioth_hang_enable();
	task = kthread_run(alioth_bb_thread, NULL, "alioth-bb");
	if (IS_ERR(task))
		pr_emerg("alioth-bootlog: no black box thread\n");

	/* Arming the SMC breadcrumbs is only useful with a sampler to publish
	 * them.  Create it for every gate, not just the loop-dump gates: the
	 * hang option can be enabled on any gate.  If creation fails, disarm
	 * the markers instead of leaving a permanently claimed, unsampled DDR
	 * area behind. */
	if (alioth_mark_on) {
		task = kthread_run(alioth_hang_thread, NULL, "alioth-hang");
		if (IS_ERR(task)) {
			pr_emerg("alioth-bootlog: no hang thread\n");
			WRITE_ONCE(alioth_mark_on, false);
		}
	}



	/* Storage-free liveness sampler: runs whenever the reset investigation
	 * is active (hang sampling or the heartbeat).  It never touches the
	 * block layer, so it keeps reporting after a storage stall silences
	 * the other writers. */
	if (alioth_mark_on || alioth_opt(ALIOTH_OPT_HB)) {
		task = kthread_run(alioth_sdam_thread, NULL, "alioth-sdam");
		if (IS_ERR(task))
			pr_emerg("alioth-bootlog: no sdam thread\n");
	}

	if (alioth_probe_level == ALIOTH_LOOP_DUMP_GATE ||
	    alioth_probe_level == 46 || alioth_probe_level == 48) {
		task = kthread_run(alioth_loop_dump_thread, NULL, "alioth-logw");
		if (IS_ERR(task))
			pr_emerg("alioth-bootlog: no loop dump thread\n");
		task = kthread_run(alioth_late_dump_thread, NULL, "alioth-late");
		if (IS_ERR(task))
			pr_emerg("alioth-bootlog: no late dump thread\n");
		task = kthread_run(alioth_beat_thread, NULL, "alioth-beat");
		if (IS_ERR(task))
			pr_emerg("alioth-bootlog: no beat thread\n");
		if (alioth_opt(ALIOTH_OPT_HB)) {
			task = kthread_run(alioth_hb_thread, NULL, "alioth-hb");
			if (IS_ERR(task))
				pr_emerg("alioth-bootlog: no hb thread\n");
		}
		if (alioth_opt(ALIOTH_OPT_AUTO_EXIT)) {
			task = kthread_run(alioth_autoexit_thread, NULL,
					   "alioth-auto");
			if (IS_ERR(task))
				pr_emerg("alioth-bootlog: no auto-exit thread\n");
			else
				pr_info("alioth: auto-exit armed at %ums\n",
					ALIOTH_AUTO_EXIT_MS);
		}
		if (alioth_opt(ALIOTH_OPT_NO_TASKS)) {
			/* The task dumper busy-waits on a CPU for ~200 s; skip it
			 * when the boot is about something else. */
			pr_info("alioth: task dumper off (opt=0x%05x)\n",
				ALIOTH_OPT_BITS());
		} else {
			task = kthread_run(alioth_taskdump_thread, NULL,
					   "alioth-tasks");
			if (IS_ERR(task))
				pr_emerg("alioth-bootlog: no task dump thread\n");
		}
		return 0;
	}

	task = kthread_run(alioth_bootlog_thread, NULL, "alioth-bootlog");
	if (IS_ERR(task)) {
		kmsg_dump_unregister(&alioth_dumper);
		vfree(alioth_logbuf);
		alioth_logbuf = NULL;
		vfree(alioth_panicbuf);
		alioth_panicbuf = NULL;
		return PTR_ERR(task);
	}

	pr_emerg("alioth-bootlog: core_initcall reached, reset in %ds\n",
		 ALIOTH_BOOTLOG_TIMEOUT);
	return 0;
}
core_initcall(alioth_bootlog_init);
