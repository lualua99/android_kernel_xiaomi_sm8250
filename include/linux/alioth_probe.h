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
 * "alioth.opt=XXXXXXXX" is the second patchable field: eight hex digits of runtime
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
/*
 * Read CPU0's GICv3 redistributor from the hang thread once CPU0 stops
 * acknowledging IPIs, and print one "alioth: gicr0 ..." line (WAKER,
 * ISENABLER0, ISPENDR0, ICACTIVER0).  This is the split between the two
 * remaining mechanisms: an IRQ-off CPU leaves its redistributor awake with
 * the timer PPI pending (P1), while a redistributor that went to sleep or a
 * PPI that got disabled is P2.  Off by default: this is the first MMIO read
 * of the GICR from this file, and a read of a redistributor whose power
 * domain is off is not free.
 */
#define ALIOTH_OPT_GICR_READ		(1U << 14)
/*
 * Bits 13/14 used to be the SMMU_USFCFG0/1 A/B for forcing the GMU off the
 * GPU SMMU through sCR0.USFCFG.  MEASURED: USFCFG is locked at 1 -- a write of
 * 0x230000 reads back 0x230400 -- so both variants ended up in the same place
 * ("physical addresses through bypass" is not a thing on this hardware) and
 * the experiment is closed.  Bit 13 is reclaimed for ALIOTH_OPT_GPU_IOMMU
 * below; bit 14 is reclaimed for ALIOTH_OPT_GICR_READ above.
 */
/* Overwrite the CM3 ITCM with a stub before the release.  The current stub
 * writes its own control word into DTCM, then reads ITCM, DTCM and the GMU
 * log buffer (handed over at gmu_mem_addr(), so IOVA when the SMMU is
 * attached) and parks the results in DTCM, then wfi.  This is the tie-breaker
 * between "the platform never lets the CM3 run", "the CM3 runs but its DDR
 * accesses do not reach the address the host gave it" and "the CM3 runs and
 * only the firmware is broken". */
#define ALIOTH_OPT_CM3_STUB		(1U << 15)
/*
 * Bit 13 (reclaimed from the retired SMMU_USFCFG0 A/B): run the GPU MMU on
 * the qsmmuv500 provider instead of the nommu pass-through.  The provider
 * (drivers/iommu/qcom-qsmmuv500.c) already programs the context banks and
 * owns the stream table; this bit makes kgsl's IOMMU backend use it with a
 * single global pagetable (all processes share one IOVA space, no per-process
 * TTBR0 switch, no preemption), so every GPU buffer -- including scattered
 * dma-buf imports -- is mapped through real S1 page tables.  This is the same
 * model the working 12x-sm870-6.18 tree uses (its kgsl_iommu.c is the
 * standard IOMMU API client, arm-smmu owns the CB).  Off keeps the existing
 * nommu path.  NOTE: it must NOT share bit 16 with NO_PARTITION_IO below.
 */
#define ALIOTH_OPT_GPU_IOMMU		(1U << 13)
/*
 * Bit 20: never write the PS_HOLD register from the restart handler (and
 * skip the 10 s mdelay next to it).  The A/B for "is our own restart path
 * the thing that resets the machine": the panic record says the handler ran
 * at 31.6 s + 5 s, but the device only comes back ~9 s later, exactly the
 * mdelay(10000).  With this bit set, a machine that still resets ~43 s in
 * proves the reset is NOT ours; one that hangs proves it is.
 */
#define ALIOTH_OPT_NO_PSHOLD	(1U << 20)
/*
 * Bits 21..23: first-draw hang diagnostics (2026-12-24).  The old
 * FREEZE_USER_10/20/30 bisect bits lived here; that investigation is
 * closed (2026-12-20) and the bits are reused so alioth.opt keeps its
 * 32-bit width.  Opt values used by older rounds do not set them.
 *
 * Bit 21: send ACTIVE-state DCVS votes through the no-HFI/OOB register
 * path (a6xx_gmu_dcvs_nohfi) instead of dropping them.  Use with bit31
 * (DCVS_NO_ACTIVE): bit31 alone only suppresses the HFI timeout, it does
 * not tell the GMU which frequency/bandwidth to use.
 *
 * Bit 22: keep the GPU out of slumber (idle-timeout 120 s) so the first
 * user submission runs in the initial start state instead of after a
 * slumber->wake transition.
 *
 * Bit 23: first-fault snapshot: extra RBBM/CP/GMU/HFI registers and the
 * first 32 nommu map identities (gpuaddr/sg_phys/size/nents/flags).
 * No effect before the fault.
 */
#define ALIOTH_OPT_DCVS_ACTIVE_OOB	(1U << 21)
#define ALIOTH_OPT_KGSL_NO_SLUMBER	(1U << 22)
#define ALIOTH_OPT_FAULT_SNAPSHOT	(1U << 23)
/* Bit 24: refuse every secure listener registration except the ops
 * listener (0xc000, kept by the same rule as alioth_tz_keep_ops).  Used to
 * test whether the QSEECom listener burst at 4.5 s arms the 31.6 s SError. */
#define ALIOTH_OPT_SKIP_LSN		(1U << 24)
/*
 * Bits 25..28: 31.6 s SError source A/B.
 *
 * At HZ=250 the two 30 s delayed works armed during boot (dm-bufio
 * work_fn at t~0.7 s and the regulator core's
 * regulator_init_complete_work_function at t~1.2 s) land in the same
 * timer-wheel bucket, which expires at alioth_boot_ms()==31608 ms -- the
 * exact tick at which the SError fires.  These bits separate them:
 *   bit25  skip queueing regulator_init_complete_work
 *   bit26  skip queueing dm-bufio's cleanup work
 *   bit27  auto-exit at 75 s (kernel_restart -> sdown slot F) so a round
 *          without the SError can be told apart from one that panicked
 *   bit28  run regulator cleanup in log-only mode: enumerate and print
 *          the regulators it would disable, but do not call
 *          _regulator_do_disable()  [retired 2026-12-29; see below]
 */
#define ALIOTH_OPT_NO_REG_CLEANUP	(1U << 25)
#define ALIOTH_OPT_NO_BUFIO_WORK	(1U << 26)
#define ALIOTH_OPT_AUTO_EXIT		(1U << 27)
/*
 * 2026-12-29: the 31.6 s SError root cause is closed (f68943219) and the
 * bit28 A/B (R3 opt=18000400, 12-20) has no remaining users.  bit28 is
 * reclaimed for ALIOTH_OPT_DCVS_ACTIVE_PROBE below; the old macro stays
 * defined as 0 so drivers/regulator/core.c still compiles and its check is
 * dead (ALIOTH_OPT(0) is always false).
 */
#define ALIOTH_OPT_REG_CLEANUP_LOG_ONLY	0U
/*
 * Bit 28 (reclaimed from the retired REG_CLEANUP_LOG_ONLY): one-shot
 * ACTIVE-state DCVS vote probe for the bit31 A/B.
 *
 * Since bit13 (S1 page tables) every dump has zero "DIAG dcvs ... state=2"
 * lines: the simple_ondemand governor never raises the level, so bit31
 * (DCVS_NO_ACTIVE) is dormant and its A/B cannot be judged (gpu-hfi audit
 * §3/§9).  With this bit set, the first _wake() that lands in ACTIVE asks
 * for pwr->max_pwrlevel once; gmu_core_dcvs_set() then emits a state=2 vote
 * that bit31 drops ("DIAG dcvs no-active") or that goes over HFI
 * ("DIAG dcvs ... state=2") in the bit31-off slot.
 *
 * RISK: if the CM3 does not ACK an ACTIVE vote, the 100 ms HFI timeout path
 * (snapshot + ADRENO_GMU_FAULT + dispatcher recovery) runs.  Diagnostic
 * slot only.
 */
#define ALIOTH_OPT_DCVS_ACTIVE_PROBE	(1U << 28)
/*
 * Bit 29: route the GPU's own stream IDs through the qsmmuv500 stream table
 * with S2CR.TYPE=BYPASS (gfx3d_user SID 0 mask 0x401, gfx3d_secure SID 2
 * mask 0x400).
 *
 * kgsl's MMU runs nommu (kgsl_iommu_probe returns -ENODEV because the vendor
 * SMMU register API is gone), so every address the GPU is handed -- CP_RB_BASE,
 * CP_SQE_INSTR_BASE, scratch, pwrup_reglist -- is a physical address.  Only
 * gmu_user (SID 4) and gmu_kernel (SID 5) are attached to the SMMU, and
 * sCR0.USFCFG is locked at 1 (unmatched streams abort), so the CP's first
 * fetch (CP_ME_INIT) hits an unmatched stream and never completes: R14/R15
 * show adreno_spin_idle timing out inside a6xx_send_cp_init with the GPU
 * fault bit clear.  Bypass keeps the physical addresses valid without a
 * page table; the stream table is still per-stream writable (SID 4/5 attach
 * writes SMR[0..1] fine).
 */
#define ALIOTH_OPT_SMMU_GPU_BYPASS	(1U << 29)
/*
 * Bit 30 (A): CPU-side RPMh active-only voting for the vendor msm_bus path.
 * Vendor 4.19 msm_bus_commit_data() calls rpmh_invalidate() and
 * rpmh_write_batch(ACTIVE_ONLY) for every bandwidth update; our msm_bus
 * shim is observe-only.  f335feb3f proved real HFI BW tables (ddr_cmds=2,
 * cnoc_cmds=1) do not by themselves fix the ACTIVE-state HFI timeout, so
 * this bit restores the missing CPU-side half of the 4.19 RPMh environment.
 * Reuses the old DCVS_CLAMP bit (freq clamping was falsified in
 * md_g49_b8cf68218970_opt6e000440.bin).
 */
#define ALIOTH_OPT_BUS_RPMH_VOTE	(1U << 30)
/*
 * Bit 31 (B): suppress HFI GX_BW_PERF_VOTE only when device->state is
 * KGSL_STATE_ACTIVE, keeping the INIT and SLUMBER votes that GMU needs to
 * advance its state machine.  Every failing HFI timeout from b8cf68218
 * through f335feb3f starts at the first ACTIVE-state vote after the second
 * gmu_start; this isolates the ACTIVE DCVS message from the HFI startup
 * path.  Replaces the unused DCVS_ENABLE bit.
 */
#define ALIOTH_OPT_DCVS_NO_ACTIVE	(1U << 31)
#define ALIOTH_OPT_ALL		0xffffffffU

/* Hit ids for the SDAM work-progress byte (alioth_hit()). */
#define ALIOTH_HIT_REG_WORK		0
#define ALIOTH_HIT_BUFIO_WORK		1
#define ALIOTH_HIT_REG_DISABLE		2
#define ALIOTH_HIT_REG_LOGONLY		3
#define ALIOTH_HIT_REG_DISABLED		4

/*
 * Bit 16: never touch the minidump partition.  The write ladder, the text
 * tail, the hang samples and the snapshot all go through the block layer,
 * and the block layer is where the boot stops: the first write that did not
 * come back within ALIOTH_WRITE_TIMEOUT_MS used to abort the whole round,
 * so one slow block froze the entire instrument while the kernel kept
 * running (measured: the write ladder's "inflight" count grows
 * monotonically from 0 to 45 between 14.8 s and 18.4 s, and the last
 * ROUND_WRITE_IN is never followed by a ROUND_WRITE_OUT).
 *
 * With this bit the probe does no block I/O at all, which is the one
 * experiment that separates "the machine resets because of something the
 * probe does to the storage" from "the machine resets on its own".
 */
#define ALIOTH_OPT_NO_PARTITION_IO	(1U << 16)

/*
 * Bit 17: never write the PMIC scratch memory.  The heartbeat writes 16
 * bytes to the SDAM four times a second, and one of the five candidate
 * offsets is rejected by the driver every single time ("Invalid write
 * offset 0x40 len=16"), so the PMIC sees SPMI traffic that nobody asked
 * for.  The SDAM is also where the vendor's crash reason lives, so it is
 * worth knowing whether it is our traffic that upsets the PMIC.
 */
#define ALIOTH_OPT_NO_SDAM		(1U << 17)
/* Ported vendor watchdog (alioth_watchdog.c): arm the APSS watchdog and
 * pet it from a dedicated thread, as the stock 4.19 kernel does.  Off by
 * default because the vendor driver arms the dog unconditionally and a
 * broken pet path would bite in ~11 s (bark_time).  Set this bit to A/B
 * whether the missing watchdog is what ends the session ~40 s in. */
#define ALIOTH_OPT_WDT_ENABLE	(1U << 18)

/*
 * Bit 19: deliberate panic self-test.  The heartbeat calls panic() at
 * ~5 s.  The panic path must leave the ver=14 slot F record through the
 * cached regmap; the next boot's alioth_sdam_report() prints "spanic".
 * Use this once to prove the panic -> SDAM channel works before trusting
 * the absence of a spanic record as "no panic".
 */
#define ALIOTH_OPT_PANIC_TEST	(1U << 19)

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

/* UFS completion/EH counters for the reboot investigation
 * (notes/ufs-diag-design.md §2).  Each hook is a single atomic operation in
 * the UFS fast paths; the 1 Hz heartbeat folds the deltas into the SDAM v1
 * record, the only evidence channel that survives PS_HOLD.  No allocation,
 * no waiting and no partition/SDAM write from any of these paths. */
extern void alioth_ufs_issued(void);
extern void alioth_ufs_completed(void);
extern void alioth_ufs_eh(void);
extern void alioth_ufs_abort(void);
extern void alioth_ufs_host_reset(void);
extern void alioth_ufs_qcom_reset(void);

/* Full-coverage SMC enter/exit counters (reboot investigation §3.19.10):
 * the TZ boot table only records PSCI, and the DDR mark only hooks the
 * vendor scm.c path, so neither can answer "did a non-PSCI SMC reach EL3
 * and never come back?".  Two atomic counters at every SMC site let the
 * hang thread publish enter-exit (in-flight) into SDAM slot D, the only
 * channel that survives PS_HOLD.  Retries are pairs: normal SCM_INTERRUPTED
 * bumps both, only a genuinely stuck EL3 leaves enter > exit.  Hooks are a
 * single atomic_inc with no allocation/wait/SDAM write. */
extern void alioth_smc_enter(void);
extern void alioth_smc_exit(void);

/* Userspace progress milestone: bumped from the exec tracer, snapshotted
 * into SDAM slot D so the last record says how far userspace got before
 * the machine stopped (the reset time tracks /data fsck state). */
extern void alioth_user_milestone(void);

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
/* Heartbeat (ALIOTH_OPT_HB).  HB_IN is recorded before the print; HB_OUT is
 * written only after the whole beat (print, SDAM, tail, TZ) completed, so its
 * absence alone does not prove a printk stall.  HB_IN's low byte is the set
 * of CPUs on which a scheduler tick was *observed* since the last beat; it is
 * not a CPU-liveness test (an idle NO_HZ CPU does not tick). */
#define ALIOTH_LADDER_HB_IN		20
#define ALIOTH_LADDER_HB_OUT		21
/* A payload write was skipped on purpose (ALIOTH_OPT_NO_PAYLOAD); arg = the
 * length it would have written. */
#define ALIOTH_LADDER_NO_PAYLOAD	22
/* A payload write gave up at block (arg >> 32) with errno (-arg & 0xffffffff),
 * because the block layer stopped answering. */
#define ALIOTH_LADDER_PAYLOAD_FAIL	23

/* Legacy tag only: old builds wrote this before the PS_HOLD MMIO write.
 * It is no longer emitted -- restart notifiers run in atomic context and the
 * ladder path allocates a bio.  msm-poweroff.c now only prints pr_emerg();
 * that line reaches a dump only if a later snapshot captures it.  The MMIO
 * deassert is followed by mdelay(10000), i.e. 10 seconds, not 10 ms. */
#define ALIOTH_LADDER_PSHOLD		24

/* Stage markers of one heartbeat beat; arg = beat number.  HB_PRINTK is after
 * pr_info(), HB_SDAM after the SDAM resolve/report, HB_TAIL after the tail
 * flush, and HB_TZ after the TZ log capture.  HB_OUT is after the final SDAM
 * put.  A missing marker names the step that did not return. */
#define ALIOTH_LADDER_HB_PRINTK		25
#define ALIOTH_LADDER_HB_SDAM		26
#define ALIOTH_LADDER_HB_TAIL		27
#define ALIOTH_LADDER_HB_TZ		28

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

/*
 * TZ diagnostic area reader (drivers/soc/qcom/alioth_tz_log.c).  Copies the
 * bytes TZ appended to its log ring since the last call into out[], and
 * returns how many bytes that was (0 when TZ wrote nothing new).  Also polls
 * the EL2 (hyp) log ring and the TZ/QSEE log buffer handed to TZ at probe.
 * Defined only when CONFIG_ALIOTH_TZ_LOG is set.
 */
#ifdef CONFIG_ALIOTH_TZ_LOG
extern int alioth_tz_log_poll(char *out, size_t max);
extern int alioth_hyp_log_poll(char *out, size_t max);
extern int alioth_qsee_log_poll(char *out, size_t max);
#else
static inline int alioth_tz_log_poll(char *out, size_t max)
{
	return 0;
}
static inline int alioth_hyp_log_poll(char *out, size_t max)
{
	return 0;
}
static inline int alioth_qsee_log_poll(char *out, size_t max)
{
	return 0;
}
#endif

/*
 * Record who drops PS_HOLD (drivers/soc/qcom/alioth_bootlog.c).  One 8 B SPMI
 * transaction, so the panic path (IRQs off, other CPUs stopped) cannot tear
 * it: 1 = panic, 2 = machine_restart(), 3 = deassert_pshold() before the
 * write, 4 = after the write returned (the write did not power the PMIC
 * down), 5 = NO_PSHOLD skip, 9 = boot self-test.  The next boot reads the
 * note back and names the writer.
 *
 * The same slot doubles as a progress note once the kmsg snapshot writer has
 * wedged: 20..36 = kgsl open-stage steps, 37 = kgsl open success, 38 = kgsl
 * close, 41 = kgsl snapshot (gpu fault), 42 = gpu fault bit set, 43..49 =
 * kgsl power state INIT/AWARE/ACTIVE/NAP/SLUMBER/SUSPEND/RESET, 50..53 =
 * _slumber steps, 54..58 = kgsl_adreno_idle/adreno_spin_idle steps, 59 = HFI
 * timeout, 60..70 = adreno_stop steps, 71..77 = gmu_stop steps, 78..84 = HFI
 * send/poll steps, 88..99 = _adreno_start steps after hfi_start, 200..203 =
 * a6xx_start steps, 100+errno = kgsl open failed.
 */
extern void alioth_reset_note(u8 code);

/*
 * Spin-idle timeout register snapshot (drivers/soc/qcom/alioth_bootlog.c).
 * By the time adreno_spin_idle_debug() runs the partition writers are already
 * wedged, so the registers it reads cannot reach a dump through printk.
 * Mirror the ones that separate "CP never fetched" (GPU SMMU stream fault /
 * GX off) from "CP ran but did not finish" into SDAM slots that are unused on
 * a non-panic round, one 7 B record each (magic 0x5C, index, u32 LE, crc8).
 * The next boot prints "alioth: pdiag <name>=0x...".
 */
enum alioth_pdiag_idx {
	ALIOTH_PDIAG_SGFSR = 0,		/* GPU SMMU sGFSR (0x3da0048) */
	ALIOTH_PDIAG_CP_INT = 1,	/* CP_INTERRUPT_STATUS (0x823) */
	ALIOTH_PDIAG_RBBM_STATUS = 2,
	ALIOTH_PDIAG_CP_HW_FAULT = 3,
	ALIOTH_PDIAG_RBBM_INT0 = 4,
	ALIOTH_PDIAG_CP_RPTR = 5,	/* scratch rptr the spin loop compares */
	ALIOTH_PDIAG_SPTPRAC_PWR = 6,	/* GMU SPTPRAC_PWR_CLK_STATUS (gx_on) */
	ALIOTH_PDIAG_NR = 7,
};
extern void alioth_sdam_put_pdiag(unsigned int idx, u32 val);

/*
 * Hand the boot-log latch sampler the apps-SMMU geometry arm-smmu read while
 * it had the block powered (drivers/iommu/arm/arm-smmu/arm-smmu.c).
 * Measured: reading IDR1 from the heartbeat returns 0 for the whole boot, so
 * the sampler cannot discover the 74 banks on its own.
 */
extern void alioth_smmu_hw_geom(u32 ncb, u32 pgshift, u32 numpage);

/*
 * Record that a candidate 31.6 s callback reached a point of interest.  Kept
 * as an atomic bitmask (plus last hit time) and written to SDAM by the panic
 * and shutdown dumpers, so it survives even when the last printk never
 * reaches the partition.
 */
extern void alioth_hit(unsigned int id);

/*
 * CPU0 last-context breadcrumbs for the "CPU0 stops taking IPIs" stall
 * (runsheet ㊴/㊵).  Record the last IRQ handler / syscall / SMC context
 * entered on CPU0 in RAM; the hang thread mirrors it into SDAM (slot RAS
 * 0x9c, ver=23) every 500 ms so it survives the reset.  Gated by
 * ALIOTH_OPT_HANG_SAMPLE; the boot log prints it as "alioth: ctx ...".
 */
enum alioth_ctx_kind {
	ALIOTH_CTX_IRQ_ENTER = 1,
	ALIOTH_CTX_IRQ_EXIT,
	ALIOTH_CTX_SYSCALL_ENTER,
	ALIOTH_CTX_SYSCALL_EXIT,
	ALIOTH_CTX_SMC_ENTER,
	ALIOTH_CTX_SMC_EXIT,
	ALIOTH_CTX_PIRQ_ENTER,	/* per-cpu IRQ handler entered */
	ALIOTH_CTX_SAMPLE,		/* interrupted PC/pid after a per-cpu IRQ */
	ALIOTH_CTX_IPI_ENTER,		/* do_handle_IPI: arg = IPI number */
	ALIOTH_CTX_IRQEXIT,		/* irq_exit_rcu entered (restored on return) */
	ALIOTH_CTX_IDLE_ENTER,		/* default_idle_call about to WFI */
};
extern void alioth_ctx_mark(u32 kind, u32 arg, unsigned long ip);
extern void alioth_ctx_sample(unsigned long pc, u32 pid);
extern void alioth_ctx_restore_sample(u32 only_if_kind);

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
#define ALIOTH_UFS_ISSUED()		alioth_ufs_issued()
#define ALIOTH_UFS_COMPLETED()		alioth_ufs_completed()
#define ALIOTH_UFS_EH()			alioth_ufs_eh()
#define ALIOTH_UFS_ABORT()		alioth_ufs_abort()
#define ALIOTH_UFS_HOST_RESET()		alioth_ufs_host_reset()
#define ALIOTH_UFS_QCOM_RESET()		alioth_ufs_qcom_reset()
#define ALIOTH_SMC_ENTER()		alioth_smc_enter()
#define ALIOTH_SMC_EXIT()		alioth_smc_exit()
#define ALIOTH_USER_MILESTONE()		alioth_user_milestone()
#define ALIOTH_MARK(t, a)		alioth_mark(t, a)
#define ALIOTH_RESET_NOTE(c)		alioth_reset_note(c)
#define ALIOTH_PDIAG(i, v)		alioth_sdam_put_pdiag((i), (v))
#define ALIOTH_SMMU_HW_GEOM(n, p, u)	alioth_smmu_hw_geom(n, p, u)
#define ALIOTH_HIT(i)			alioth_hit(i)
#define ALIOTH_CTX_MARK(k, a, i)	alioth_ctx_mark((k), (a), (i))
#define ALIOTH_CTX_SAMPLE(pc, pid)	alioth_ctx_sample((pc), (pid))
#define ALIOTH_CTX_RESTORE_SAMPLE(k)	alioth_ctx_restore_sample((k))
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
#define ALIOTH_UFS_ISSUED()		do { } while (0)
#define ALIOTH_UFS_COMPLETED()		do { } while (0)
#define ALIOTH_UFS_EH()			do { } while (0)
#define ALIOTH_UFS_ABORT()		do { } while (0)
#define ALIOTH_UFS_HOST_RESET()		do { } while (0)
#define ALIOTH_UFS_QCOM_RESET()		do { } while (0)
#define ALIOTH_SMC_ENTER()		do { } while (0)
#define ALIOTH_SMC_EXIT()		do { } while (0)
#define ALIOTH_USER_MILESTONE()		do { } while (0)
#define ALIOTH_MARK(t, a)		do { } while (0)
#define ALIOTH_RESET_NOTE(c)		do { } while (0)
#define ALIOTH_PDIAG(i, v)		do { } while (0)
#define ALIOTH_SMMU_HW_GEOM(n, p, u)	do { } while (0)
#define ALIOTH_HIT(i)			do { } while (0)
#define ALIOTH_CTX_MARK(k, a, i)	do { } while (0)
#define ALIOTH_CTX_SAMPLE(pc, pid)	do { } while (0)
#define ALIOTH_CTX_RESTORE_SAMPLE(k)	do { } while (0)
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
