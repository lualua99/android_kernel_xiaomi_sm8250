/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __LINUX_ALIOTH_PROBE_H
#define __LINUX_ALIOTH_PROBE_H

struct task_struct;

#include <linux/stddef.h>	/* false, for the stubs below */
#include <linux/types.h>	/* bool, u64 */

/*
 * Boot progress probes for the alioth port.  The image carries a gate value
 * ("alioth.probe=NN", two digits) that selects which site resets the machine,
 * so one build can be asked about any single point without rebuilding.  See
 * drivers/soc/qcom/alioth_bootlog.c for the gate itself.
 *
 * "alioth.opt=XXXX" is the second patchable field: four hex digits of runtime
 * option bits.  One image can therefore also be asked several different
 * questions (bind the GPU or not, seed the splash or not, ...) instead of
 * costing a CI round each.  tools/alioth/pack2.py writes both fields.
 */
#define ALIOTH_OPT_NO_KGSL	(1U << 0)	/* never bind the vendor GPU */
#define ALIOTH_OPT_NO_SPLASH	(1U << 1)	/* skip the vendor logo seed */
/* Lift the kgsl trace budget: every failure, one success in 16 (a GL client
 * can issue thousands of ioctls per second, so "every call" would flood). */
#define ALIOTH_OPT_KGSL_VERBOSE	(1U << 2)
#define ALIOTH_OPT_NO_TASKS	(1U << 3)	/* do not start the task dumper */
/* Exercise the kgsl open path from the kernel ~3 s into the boot, by calling
 * kgsl_open_device() directly (see drivers/gpu/msm/kgsl.c).  The path is
 * otherwise only reached when Android's composer/SurfaceFlinger gets that far,
 * and the run usually ends before it does -- outright filp_open() is no use
 * here: SELinux is enforcing by 1.6 s and the "kernel" domain is denied the
 * gpu_device node (-EACCES, measured md_g49_d7a1e1c9ad13_opt0010). */
#define ALIOTH_OPT_KGSL_SELF_OPEN	(1U << 4)
/* Load every TEE app as stock instead of honouring alioth_skip_ta (see
 * drivers/misc/qseecom.c).  A/B switch for the TA-load hang. */
#define ALIOTH_OPT_TA_KEEP_ALL	(1U << 5)
/* Refuse *every* first-time TEE app load, to see whether a boot without any
 * TA load gets all the way through (diagnostic; breaks TA-backed services). */
#define ALIOTH_OPT_TA_SKIP_ALL	(1U << 6)
/* Read the APSS watchdog's EN/STS once at boot (see alioth_bootlog.c).
 * Opt-in because it is the first MMIO this tree would touch this early,
 * and "a read of an unclocked block wedges the bus" is a known failure. */
#define ALIOTH_OPT_WDT_READ	(1U << 7)
/* Start the per-CPU hang sampler (drivers/soc/qcom/alioth_bootlog.c) and
 * the SMC/TA breadcrumbs.  Independent of the dump gate: this is what
 * turns "the log stopped" into "CPU N stopped at symbol S".  See
 * notes/reset-hangdump.md. */
#define ALIOTH_OPT_HANG_SAMPLE	(1U << 8)
/* Stop net/unix from mirroring Android userspace log lines into kmsg.
 * At the composer/SurfaceFlinger phase that is hundreds of lines a
 * second, and the printer is an 115200-baud UART. */
#define ALIOTH_OPT_NO_LOGW	(1U << 9)
/* Heartbeat with a printk round trip: every 250 ms record HB-IN on the
 * minidump partition, print one line, record HB-OUT.  A dump that ends with
 * HB-IN and no HB-OUT says printk itself stopped -- which is the difference
 * between "the machine died at the last timestamp" and "the ring froze while
 * the kernel kept running".  The argument carries a mask of the CPUs that
 * took a timer tick since the previous beat, so "one CPU stopped" and
 * "everything stopped" are told apart by the same record. */
#define ALIOTH_OPT_HB		(1U << 10)
/* Keep every print in the ring but off the 115200-baud serial console
 * (console_loglevel = 0).  The GENI console write is a busy-wait inside the
 * tty driver: if the UART stops draining, printk stops with it, and so does
 * every thread that was printing. */
#define ALIOTH_OPT_QUIET_CONSOLE	(1U << 11)
/* Ladder only: keep every breadcrumb and heartbeat on the partition but never
 * write the 2 MiB snapshot payload.  Measured 2026-12-12: the payload write is
 * the one that stops completing (WRITE-IN with no write-out) while the 4 KiB
 * ladder records right after it still land, so this bit is the A/B for "is the
 * instrument what kills the boot". */
#define ALIOTH_OPT_NO_PAYLOAD		(1U << 12)
/* Set the GPU SMMU's stream table entries for the GMU's stream ids to
 * BYPASS before the CM3 is released.  The CM3 executes (proven by the TCM
 * fetch contention signature in md_g49_024abb47fb8c_opt8450) but its DDR
 * accesses never land, and the kernel never programs the GPU SMMU (kgsl is
 * nommu here), so the stream table is whatever the boot chain left behind.
 * With those entries bypassed, a physical address is a physical address and
 * the stub's store Must land.  Replaces the falsified reset-pulse switch. */
#define ALIOTH_OPT_GMU_SMMU_BYPASS	(1U << 13)
/* Deassert the GPU_CC GMU AHB reset (GPUCC_GPU_CC_GMU_BCR, 0x3d9111c) before
 * releasing the CM3.  Nothing in either tree asserts it, so this only matters
 * if the boot chain left it asserted -- but if it is asserted, the core is
 * held while the GMU CSR window keeps answering, which is exactly the shape
 * md_g49_64f6cbb60a70_opt0450 shows.  A/B switch for the same question. */
#define ALIOTH_OPT_GMU_BCR_DEASSERT	(1U << 14)
/* Overwrite the CM3 ITCM with a 12-instruction stub before the release:
 * store 0xDEADBEEF into the GMU log (DDR), the HFI queue (DDR) and DTCM, then
 * loop.  Nothing about power, clock or firmware is involved any more -- either
 * the core executes, or it does not.  This is the tie-breaker between "the
 * platform never lets the CM3 run" and "the CM3 runs and dies inside the
 * firmware" (the poisoned log only proves the latter's absence, not the
 * former). */
#define ALIOTH_OPT_CM3_STUB		(1U << 15)
#define ALIOTH_OPT_ALL		0xffffU

/*
 * KGSL activity trace.  The vendor GL stack reaches the GPU only through
 * /dev/kgsl-3d0 (libgsl.so opens it, never renderD128), so this is the one
 * place where "did the display userspace touch the GPU, and where did it
 * stop" is observable from the kernel side.  Implemented in
 * drivers/soc/qcom/alioth_bootlog.c, called from drivers/gpu/msm/.
 */
#ifdef CONFIG_ALIOTH_BOOTLOG
extern void alioth_probe_reset(void);
extern void alioth_probe_start(void);
extern void alioth_probe_site(int level);
extern void alioth_stage(int stage);
/* Progress tick for free_initmem()'s page loop (temporary diagnostic). */
extern void alioth_free_tick(unsigned long n, void *addr, u64 phys);
/* Gate 48: same dump threads as 49, but leave the init pages unpoisoned. */
extern bool alioth_skip_init_poison(void);
/* Gate 46: poison the init pages through the image alias instead of the
 * linear one, and read the linear alias first. */
extern bool alioth_poison_via_image(void);
/* Record the boot time at which the display composer exec'd, so the task
 * dumper can sample relative to it instead of absolute wall-clock seconds
 * (userland start shifts by ~90s depending on how long /data fsck takes). */
extern void alioth_note_exec(const char *file, int pid);

/* Runtime option bits from "alioth.opt=XXXX" in the Image. */
extern unsigned int alioth_opt_bits(void);
extern bool alioth_opt(unsigned int bit);

/* KGSL activity trace; each call is rate limited inside bootlog.c. */
extern void alioth_kgsl_open(int tgid, int ret);
extern void alioth_kgsl_close(int tgid, int ret);
extern void alioth_kgsl_ioctl(unsigned int nr, long ret);
extern void alioth_kgsl_probe(const char *stage, long ret);
/* Stage markers for the kgsl open path.  "alioth: kgsl open" is printed only
 * when open() returns, so a hang inside open() and a userland that never
 * opened the device look identical in a dump; these markers separate them. */
extern void alioth_kgsl_open_stage(const char *stage);
/* Defined in drivers/gpu/msm/kgsl.c when ALIOTH_OPT_KGSL_SELF_OPEN is set;
 * called from adreno_probe() to schedule the self-start. */
struct kgsl_device;
extern int alioth_kgsl_selfstart(struct kgsl_device *device);

/*
 * Breadcrumbs for the reboot investigation (notes/reboot-investigation.md,
 * notes/reset-hangdump.md): a tag plus one argument, written to a per-CPU ring
 * in the DDR black box page, so the next boot can say which call was in flight
 * when this one stopped.  Cheap enough to put around an SMC.
 */
enum alioth_mark_tag {
	ALIOTH_MARK_SMC_ENTER = 1,	/* arg = SMC function id */
	ALIOTH_MARK_SMC_EXIT,		/* arg = r0 */
	ALIOTH_MARK_TA_ENTER,		/* arg = TA name hash */
	ALIOTH_MARK_TA_EXIT,		/* arg = return code */
};
extern void alioth_mark(u32 tag, u64 arg);

/*
 * The same breadcrumb idea, but written to the minidump partition instead of
 * DDR: the reset that ends these boots is a PMIC watchdog power-cycle, so DDR
 * is empty afterwards (notes/reboot-investigation.md 3.9).  Cheap enough for a
 * TA load, which happens a handful of times per boot.
 */
extern void alioth_ladder_mark(u32 tag, u64 arg);
#define ALIOTH_LADDER(t, a)		alioth_ladder_mark(t, a)
/* One per-CPU timer tick, only to feed the heartbeat's aliveness mask. */
extern void alioth_tick(void);

/* Tag values shared with drivers/soc/qcom/qseecom.c and reset-report.py. */
#define ALIOTH_LADDER_TA_ENTER		16
#define ALIOTH_LADDER_TA_EXIT		17
/* Heartbeat pair (ALIOTH_OPT_HB): HB_IN is recorded before the print, HB_OUT
 * after it returns, arg = mask of CPUs that ticked since the last beat. */
#define ALIOTH_LADDER_HB_IN		20
#define ALIOTH_LADDER_HB_OUT		21
/* A payload write was skipped on purpose (ALIOTH_OPT_NO_PAYLOAD); arg = the
 * length it would have written. */
#define ALIOTH_LADDER_NO_PAYLOAD	22
/* A payload write gave up at block (arg >> 32) with errno (-arg & 0xffffffff),
 * because the block layer stopped answering. */
#define ALIOTH_LADDER_PAYLOAD_FAIL	23

/* Futex tracing for the display composer (and anything holding kgsl), used to
 * tell a condvar wait from a mutex wait and to see who, if anyone, wakes it. */
extern void alioth_futex_wait(unsigned long uaddr, unsigned int op);
extern void alioth_futex_wake(unsigned long uaddr, int nwoken);
/* Thread birth/exit for the composer (transient SyncTask workers are missed
 * by the once-per-second task sampler). */
extern void alioth_task_born(struct task_struct *p);
extern void alioth_task_exit(long code);
/* clone()/pthread_create() failures for the composer: a worker that was
 * never created looks exactly like a worker that never notified. */
extern void alioth_clone_fail(long err);
/* Requeue is the one futex operation that moves a waiter without calling
 * futex_wake(), so a condvar broadcast done this way is invisible to the
 * wait/wake pair above. */
extern void alioth_futex_requeue(unsigned long uaddr1, unsigned long uaddr2, int ret);
/* Every DRM uevent (hotplug / connector status) the kernel emits.  The
 * composer's uevent thread is the only thing that can wake the wait that
 * follows GetMaxDisplaysSupported, so we need to know if it ever fires. */
extern void alioth_drm_event(const char *what, const char *detail);
/* Is this tgid the display composer?  Needed where a probe cannot rely on
 * current->comm: the composer renames its threads (uevent, binder). */
extern bool alioth_is_display_tgid(int tgid);

#define ALIOTH_PROBE_START()	alioth_probe_start()
#define ALIOTH_PROBE(n)		alioth_probe_site(n)
/* Paint the whole panel in a stage colour; the last colour reached is where
 * the boot stopped.  Inactive unless the gate is 56. */
#define ALIOTH_STAGE(n)		alioth_stage(n)
#define ALIOTH_FREE_TICK(n, a, p)	alioth_free_tick(n, a, p)
#define ALIOTH_SKIP_POISON()	alioth_skip_init_poison()
#define ALIOTH_POISON_VIA_IMAGE()	alioth_poison_via_image()
#define ALIOTH_NOTE_EXEC(f, p)		alioth_note_exec(f, p)
#define ALIOTH_OPT_BITS()		alioth_opt_bits()
#define ALIOTH_OPT(b)			alioth_opt(b)
#define ALIOTH_KGSL_OPEN(t, r)		alioth_kgsl_open(t, r)
#define ALIOTH_KGSL_CLOSE(t, r)		alioth_kgsl_close(t, r)
#define ALIOTH_KGSL_IOCTL(n, r)		alioth_kgsl_ioctl(n, r)
#define ALIOTH_KGSL_PROBE(s, r)		alioth_kgsl_probe(s, r)
#define ALIOTH_KGSL_OPEN_STAGE(s)	alioth_kgsl_open_stage(s)
#define ALIOTH_MARK(t, a)		alioth_mark(t, a)
#define ALIOTH_NOTE_TICK()		alioth_tick()
#define ALIOTH_FUTEX_WAIT(u, o)		alioth_futex_wait(u, o)
#define ALIOTH_FUTEX_WAKE(u, n)		alioth_futex_wake(u, n)
#define ALIOTH_TASK_BORN(p)		alioth_task_born(p)
#define ALIOTH_TASK_EXIT(c)		alioth_task_exit(c)
#define ALIOTH_CLONE_FAIL(e)		alioth_clone_fail(e)
#define ALIOTH_FUTEX_REQUEUE(a, b, r)	alioth_futex_requeue(a, b, r)
#define ALIOTH_DRM_EVENT(w, d)		alioth_drm_event(w, d)
#define ALIOTH_IS_DISPLAY_TGID(t)	alioth_is_display_tgid(t)
#else
#define ALIOTH_PROBE_START()	do { } while (0)
#define ALIOTH_PROBE(n)		do { } while (0)
#define ALIOTH_STAGE(n)		do { } while (0)
#define ALIOTH_FREE_TICK(n, a, p)	do { } while (0)
#define ALIOTH_SKIP_POISON()		false
#define ALIOTH_POISON_VIA_IMAGE()	false
#define ALIOTH_NOTE_EXEC(f, p)		do { } while (0)
#define ALIOTH_OPT_BITS()		0U
#define ALIOTH_OPT(b)			false
#define ALIOTH_KGSL_OPEN(t, r)		do { } while (0)
#define ALIOTH_KGSL_CLOSE(t, r)		do { } while (0)
#define ALIOTH_KGSL_IOCTL(n, r)		do { } while (0)
#define ALIOTH_KGSL_PROBE(s, r)		do { } while (0)
#define ALIOTH_KGSL_OPEN_STAGE(s)	do { } while (0)
#define ALIOTH_MARK(t, a)		do { } while (0)
#define ALIOTH_LADDER(t, a)		do { } while (0)
#define ALIOTH_NOTE_TICK()		do { } while (0)
#define ALIOTH_FUTEX_WAIT(u, o)		do { } while (0)
#define ALIOTH_FUTEX_WAKE(u, n)		do { } while (0)
#define ALIOTH_TASK_BORN(p)		do { } while (0)
#define ALIOTH_TASK_EXIT(c)		do { } while (0)
#define ALIOTH_CLONE_FAIL(e)		do { } while (0)
#define ALIOTH_FUTEX_REQUEUE(a, b, r)	do { } while (0)
#define ALIOTH_DRM_EVENT(w, d)		do { } while (0)
#define ALIOTH_IS_DISPLAY_TGID(t)	false
#endif

#endif /* __LINUX_ALIOTH_PROBE_H */
