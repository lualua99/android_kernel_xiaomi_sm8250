// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2010-2020, The Linux Foundation. All rights reserved.
 *
 * Ported from the vendor 4.19 kernel to the mainline 6.1 tree.  The SMC
 * instruction is issued through arm_smccc_smc() instead of inline asm; the
 * call/return ABI (QTI SCM function IDs and x0..x3 return convention) is
 * unchanged.
 */

#include <linux/slab.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/errno.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/delay.h>
#include <linux/mm.h>
#include <linux/arm-smccc.h>
#include <linux/workqueue.h>
#include <linux/jiffies.h>
#include <linux/sched.h>
#include <linux/alioth_probe.h>	/* ALIOTH_MARK(): SMC breadcrumbs */

#include <asm/cacheflush.h>

#include <soc/qcom/scm.h>
#include <soc/qcom/qtee_shmbridge.h>

#define SCM_ENOMEM		-9
#define SCM_EINVAL_ADDR		-3
#define SCM_EINVAL_ARG		-2
#define SCM_ERROR		-1
#define SCM_INTERRUPTED		1
#define SCM_V2_EBUSY		-12

static DEFINE_MUTEX(scm_lock);

/*
 * MSM8996 V2 requires a lock to protect against
 * concurrent accesses between the limits management
 * driver and the clock controller
 */
DEFINE_MUTEX(scm_lmh_lock);

#define SCM_EBUSY_WAIT_MS 30
#define SCM_EBUSY_MAX_RETRY 67

#define N_EXT_SCM_ARGS 7
#define FIRST_EXT_ARG_IDX 3
#define SMC_ATOMIC_SYSCALL 31
#define N_REGISTER_ARGS (MAX_SCM_ARGS - N_EXT_SCM_ARGS + 1)
#define SMC64_MASK 0x40000000
#define SMC_ATOMIC_MASK 0x80000000
#define IS_CALL_AVAIL_CMD 1

/* Force each inline-asm operand onto the matching physical register. */
#define R0_STR "x0"
#define R1_STR "x1"
#define R2_STR "x2"
#define R3_STR "x3"
#define R4_STR "x4"
#define R5_STR "x5"
#define R6_STR "x6"
#define alioth_asmeq(x, y)  ".ifnc " x "," y " ; .err ; .endif\n\t"

static int scm_remap_error(int err)
{
	switch (err) {
	case SCM_ERROR:
		return -EOPNOTSUPP;
	case SCM_EINVAL_ADDR:
	case SCM_EINVAL_ARG:
		return -EINVAL;
	case SCM_ENOMEM:
		return -ENOMEM;
	case SCM_V2_EBUSY:
		return -EBUSY;
	}
	return -EINVAL;
}

/*
 * Both the SMC32 and the SMC64 convention are encoded in the function ID,
 * so a single call helper is enough for both.
 */
static atomic_t alioth_smc_trace = ATOMIC_INIT(0);

/*
 * Exact copy of the vendor 4.19 legacy SCM (__scm_call_armv8_64), which is
 * the path qseecom actually uses.  r0-r6 are bound to x0-x6 and are *both*
 * inputs and outputs: the secure world overwrites them with its response, and
 * on SCM_INTERRUPTED the loop re-issues the SMC with those *overwritten*
 * registers - not with the original arguments.  That is what "resume" means
 * here.  qcom_scm-64.c keeps desc->args[] and only swaps in cmd = a0, but
 * qseecom does not use that driver, so copying it (as the previous attempt
 * did) leaves the secure world waiting for registers it never gets.
 */
static int __scm_call_armv8(u64 x0, u64 x1, u64 x2, u64 x3, u64 x4, u64 x5,
			    u64 *ret1, u64 *ret2, u64 *ret3)
{
	register u64 r0 asm("x0") = x0;
	register u64 r1 asm("x1") = x1;
	register u64 r2 asm("x2") = x2;
	register u64 r3 asm("x3") = x3;
	register u64 r4 asm("x4") = x4;
	register u64 r5 asm("x5") = x5;
	register u64 r6 asm("x6") = 0;
	u64 fn = x0;			/* kept in a normal var for the trace */
	bool trace = atomic_inc_return(&alioth_smc_trace) < 400;
	unsigned int interrupted = 0;

	if (trace)
		pr_info("alioth: smc %#llx enter %s:%d a=%#llx,%#llx,%#llx,%#llx\n",
			fn, current->comm, current->pid,
			x1, x2, x3, x4);

	/*
	 * Breadcrumb, not printk: this goes to the DDR black box, which is
	 * still there after the reset that kills the log (see
	 * notes/reset-hangdump.md 0.4).  Playback rule: an SMC_ENTER with no
	 * matching SMC_EXIT means that call never came back from EL3.
	 *
	 * Outside the asm block, and immediately in front of it on purpose: a
	 * call here only forces the compiler to reload x0-x6 from their spill
	 * slots, so the "=r"/"r" contract and the .ifnc checks are untouched;
	 * and nothing that can block sits between the mark and the "smc #0"
	 * (moving it above the trace pr_info() would let a printk stall
	 * replay as "EL3 did not return").
	 */
	ALIOTH_MARK(ALIOTH_MARK_SMC_ENTER, fn);
	ALIOTH_SMC_ENTER();
	ALIOTH_CTX_MARK(ALIOTH_CTX_SMC_ENTER, (u32)fn,
			(unsigned long)__builtin_return_address(0));

	/*
	 * Keep the loop body identical to the vendor: only the SMC and the
	 * register-dependent branch.  Any pr_info() here would call out to C
	 * and could clobber the x0-x6 contract that register-asm relies on.
	 */
	do {
		asm volatile(
			alioth_asmeq("%0", R0_STR)
			alioth_asmeq("%1", R1_STR)
			alioth_asmeq("%2", R2_STR)
			alioth_asmeq("%3", R3_STR)
			alioth_asmeq("%4", R4_STR)
			alioth_asmeq("%5", R5_STR)
			alioth_asmeq("%6", R6_STR)
			alioth_asmeq("%7", R0_STR)
			alioth_asmeq("%8", R1_STR)
			alioth_asmeq("%9", R2_STR)
			alioth_asmeq("%10", R3_STR)
			alioth_asmeq("%11", R4_STR)
			alioth_asmeq("%12", R5_STR)
			alioth_asmeq("%13", R6_STR)
			"smc #0\n"
			: "=r" (r0), "=r" (r1), "=r" (r2), "=r" (r3),
			  "=r" (r4), "=r" (r5), "=r" (r6)
			: "r" (r0), "r" (r1), "r" (r2), "r" (r3),
			  "r" (r4), "r" (r5), "r" (r6)
			: "x7", "x8", "x9", "x10", "x11", "x12", "x13",
			  "x14", "x15", "x16", "x17");

		if (r0 == SCM_INTERRUPTED) {
			interrupted++;
			/* Pure C: no call, x0-x6 stay untouched. */
			if (interrupted > 200)
				break;
		}
	} while (r0 == SCM_INTERRUPTED);

	/*
	 * The SMC returned, retries included: giving up on SCM_INTERRUPTED
	 * falls through to here too, so every SMC_ENTER gets exactly one
	 * SMC_EXIT.  The argument is r0 as the tag documents -- 1
	 * (SCM_INTERRUPTED) on the give-up path, where the caller gets -EIO.
	 * Marked ahead of the pr_info()s for the same reason as the enter.
	 */
	ALIOTH_MARK(ALIOTH_MARK_SMC_EXIT, (u64)r0);
	ALIOTH_SMC_EXIT();
	ALIOTH_CTX_MARK(ALIOTH_CTX_SMC_EXIT, (u32)r0,
			(unsigned long)__builtin_return_address(0));

	/* Report the resumes after the asm loop, when C is safe again. */
	if (interrupted)
		pr_info("alioth: smc %#llx resumed %u times\n", fn, interrupted);
	if (r0 == SCM_INTERRUPTED) {
		pr_err("alioth: smc %#llx interrupted %u times, giving up\n",
			fn, interrupted);
		return -EIO;
	}

	if (trace)
		pr_info("alioth: smc %#llx exit %#llx r=%#llx,%#llx,%#llx\n",
			fn, (u64)r0, (u64)r1, (u64)r2, (u64)r3);

	if (ret1)
		*ret1 = r1;
	if (ret2)
		*ret2 = r2;
	if (ret3)
		*ret3 = r3;

	return r0;
}

struct scm_extra_arg {
	union {
		u32 args32[N_EXT_SCM_ARGS];
		u64 args64[N_EXT_SCM_ARGS];
	};
};

static enum scm_interface_version {
	SCM_UNKNOWN,
	SCM_LEGACY,
	SCM_ARMV8_32,
	SCM_ARMV8_64,
} scm_version = SCM_UNKNOWN;

/* This will be set to specify SMC32 or SMC64 */
static u32 scm_version_mask;

bool is_scm_armv8(void)
{
	int ret;
	u64 ret1, x0;

	if (likely(scm_version != SCM_UNKNOWN))
		return (scm_version == SCM_ARMV8_32) ||
			(scm_version == SCM_ARMV8_64);
	/*
	 * This is a one time check that runs on the first ever
	 * invocation of is_scm_armv8. We might be called in atomic
	 * context so no mutexes etc. Also, we can't use the scm_call2
	 * or scm_call2_APIs directly since they depend on this init.
	 */

	/* First try a SMC64 call */
	scm_version = SCM_ARMV8_64;
	ret1 = 0;
	x0 = SCM_SIP_FNID(SCM_SVC_INFO, IS_CALL_AVAIL_CMD) | SMC_ATOMIC_MASK;
	ret = __scm_call_armv8(x0 | SMC64_MASK, SCM_ARGS(1), x0, 0, 0, 0,
			       &ret1, NULL, NULL);
	if (ret || !ret1) {
		/* Try SMC32 call */
		ret1 = 0;
		ret = __scm_call_armv8(x0, SCM_ARGS(1), x0, 0, 0, 0,
				       &ret1, NULL, NULL);
		if (ret || !ret1)
			scm_version = SCM_LEGACY;
		else
			scm_version = SCM_ARMV8_32;
	} else
		scm_version_mask = SMC64_MASK;

	pr_debug("scm_call: scm version is %x, mask is %x\n", scm_version,
		  scm_version_mask);

	return (scm_version == SCM_ARMV8_32) ||
			(scm_version == SCM_ARMV8_64);
}

/*
 * If there are more than N_REGISTER_ARGS, allocate a buffer and place
 * the additional arguments in it. The extra argument buffer will be
 * pointed to by X5.
 */
static int allocate_extra_arg_buffer(struct scm_desc *desc, gfp_t flags)
{
	int i, j;
	int rc;
	struct scm_extra_arg *argbuf;
	int arglen = desc->arginfo & 0xf;
	struct qtee_shm shm;
	size_t argbuflen = PAGE_ALIGN(sizeof(struct scm_extra_arg));

	desc->x5 = desc->args[FIRST_EXT_ARG_IDX];

	if (likely(arglen <= N_REGISTER_ARGS))
		return 0;

	rc = qtee_shmbridge_allocate_shm(argbuflen, &shm);
	if (rc)
		return rc;

	desc->shm = shm;
	argbuf = shm.vaddr;

	j = FIRST_EXT_ARG_IDX;
	if (scm_version == SCM_ARMV8_64)
		for (i = 0; i < N_EXT_SCM_ARGS; i++)
			argbuf->args64[i] = desc->args[j++];
	else
		for (i = 0; i < N_EXT_SCM_ARGS; i++)
			argbuf->args32[i] = desc->args[j++];

	desc->x5 = shm.paddr;
	dcache_clean_poc((unsigned long)argbuf,
			 (unsigned long)argbuf + argbuflen);
	pr_info("alioth: scm extra args arglen=%d paddr=%#llx len=%zu"
		" x=%#llx,%#llx,%#llx,%#llx\n",
		arglen, (u64)shm.paddr, argbuflen,
		argbuf->args64[0], argbuf->args64[1],
		argbuf->args64[2], argbuf->args64[3]);
	if (desc->args[1] && desc->args[1] < 0x100000000ULL &&
	    pfn_valid(desc->args[1] >> PAGE_SHIFT)) {
		const u32 *q = (const u32 *)__va(desc->args[1]);

		pr_info("alioth: scm req %#llx: %#x %#x %#x %#x\n",
			(u64)desc->args[1], q[0], q[1], q[2], q[3]);
	}

	return 0;
}

static int __scm_call2(u32 fn_id, struct scm_desc *desc, bool retry)
{
	int arglen = desc->arginfo & 0xf;
	int ret, retry_count = 0;
	u64 x0;

	if (unlikely(!is_scm_armv8()))
		return -ENODEV;

	ret = allocate_extra_arg_buffer(desc, GFP_NOIO);
	if (ret)
		return ret;

	x0 = fn_id | scm_version_mask;

	do {
		mutex_lock(&scm_lock);

		if (SCM_SVC_ID(fn_id) == SCM_SVC_LMH)
			mutex_lock(&scm_lmh_lock);

		desc->ret[0] = desc->ret[1] = desc->ret[2] = 0;

		ret = __scm_call_armv8(x0, desc->arginfo,
				       desc->args[0], desc->args[1],
				       desc->args[2], desc->x5,
				       &desc->ret[0], &desc->ret[1],
				       &desc->ret[2]);

		if (SCM_SVC_ID(fn_id) == SCM_SVC_LMH)
			mutex_unlock(&scm_lmh_lock);

		mutex_unlock(&scm_lock);
		if (!retry)
			goto out;

		if (ret == SCM_V2_EBUSY)
			msleep(SCM_EBUSY_WAIT_MS);
		if (retry_count == 33)
			pr_warn("scm: secure world has been busy for 1 second!\n");
	} while (ret == SCM_V2_EBUSY && (retry_count++ < SCM_EBUSY_MAX_RETRY));
out:
	if (ret < 0)
		pr_err("scm_call failed: func id %#llx, ret: %d, syscall returns: %#llx, %#llx, %#llx\n",
			x0, ret, desc->ret[0], desc->ret[1], desc->ret[2]);

	if (arglen > N_REGISTER_ARGS)
		qtee_shmbridge_free_shm(&desc->shm);
	/* A leftover SCM_INTERRUPTED must never look like success. */
	if (ret == SCM_INTERRUPTED)
		return -EIO;
	if (ret < 0)
		return scm_remap_error(ret);
	return 0;
}

/**
 * scm_call2() - Invoke a syscall in the secure world
 * @fn_id: The function ID for this syscall
 * @desc: Descriptor structure containing arguments and return values
 *
 * Sends a command to the SCM and waits for the command to finish processing.
 * This should *only* be called in pre-emptible context.
 *
 * A note on cache maintenance:
 * Note that any buffers that are expected to be accessed by the secure world
 * must be flushed before invoking scm_call and invalidated in the cache
 * immediately after scm_call returns. An important point that must be noted
 * is that on ARMV8 architectures, invalidation actually also causes a dirty
 * cache line to be cleaned (flushed + unset-dirty-bit). Therefore it is of
 * paramount importance that the buffer be flushed before invoking scm_call2,
 * even if you don't care about the contents of that buffer.
 *
 * Note that cache maintenance on the argument buffer (desc->args) is taken care
 * of by scm_call2; however, callers are responsible for any other cached
 * buffers passed over to the secure world.
 */
int scm_call2(u32 fn_id, struct scm_desc *desc)
{
	return __scm_call2(fn_id, desc, true);
}
EXPORT_SYMBOL(scm_call2);

/**
 * scm_call2_noretry() - Invoke a syscall in the secure world
 *
 * Similar to scm_call2 except that there is no retry mechanism
 * implemented.
 */
int scm_call2_noretry(u32 fn_id, struct scm_desc *desc)
{
	return __scm_call2(fn_id, desc, false);
}
EXPORT_SYMBOL(scm_call2_noretry);

/**
 * scm_call2_atomic() - Invoke a syscall in the secure world
 *
 * Similar to scm_call2 except that this can be invoked in atomic context.
 * There is also no retry mechanism implemented. Please ensure that the
 * secure world syscall can be executed in such a context and can complete
 * in a timely manner.
 */
int scm_call2_atomic(u32 fn_id, struct scm_desc *desc)
{
	int arglen = desc->arginfo & 0xf;
	int ret;
	u64 x0;

	if (unlikely(!is_scm_armv8()))
		return -ENODEV;

	ret = allocate_extra_arg_buffer(desc, GFP_ATOMIC);
	if (ret)
		return ret;

	x0 = fn_id | BIT(SMC_ATOMIC_SYSCALL) | scm_version_mask;

	ret = __scm_call_armv8(x0, desc->arginfo, desc->args[0],
			       desc->args[1], desc->args[2],
			       desc->x5, &desc->ret[0],
			       &desc->ret[1], &desc->ret[2]);
	if (ret < 0)
		pr_err("scm_call failed: func id %#llx, ret: %d, syscall returns: %#llx, %#llx, %#llx\n",
			x0, ret, desc->ret[0],
			desc->ret[1], desc->ret[2]);

	if (arglen > N_REGISTER_ARGS)
		qtee_shmbridge_free_shm(&desc->shm);
	if (ret < 0)
		return scm_remap_error(ret);
	return ret;
}
EXPORT_SYMBOL(scm_call2_atomic);

u32 scm_get_version(void)
{
	int context_id;
	static u32 version = -1;
	struct arm_smccc_res res;

	if (version != -1)
		return version;

	mutex_lock(&scm_lock);

	do {
		arm_smccc_smc(0x1 << 8, (uintptr_t)&context_id, 0, 0, 0, 0, 0,
			      0, &res);
	} while (res.a0 == SCM_INTERRUPTED);

	version = res.a1;
	mutex_unlock(&scm_lock);

	return version;
}
EXPORT_SYMBOL(scm_get_version);

#define SCM_IO_READ	0x1
#define SCM_IO_WRITE	0x2

int scm_io_read(phys_addr_t address, u32 *val)
{
	struct scm_desc desc = {
		.args[0] = address,
		.arginfo = SCM_ARGS(1),
	};
	int ret;

	/*
	 * 4.19 returned desc.ret[0] without looking at the SMC result, so a
	 * failed read came back as 0 and the camera CPAS TCSR errata
	 * workaround then wrote a bogus read-modify-write value.  Keep the
	 * error visible to the caller: return the SMC status and only fill
	 * *val on success.
	 */
	ret = scm_call2_atomic(SCM_SIP_FNID(SCM_SVC_IO, SCM_IO_READ), &desc);
	if (ret) {
		pr_warn_ratelimited("alioth: scm_io_read(%pa) failed: %d\n",
				    &address, ret);
		return ret;
	}

	if (val)
		*val = desc.ret[0];

	return 0;
}
EXPORT_SYMBOL(scm_io_read);

int scm_io_write(phys_addr_t address, u32 val)
{
	int ret;
	struct scm_desc desc = {
		.args[0] = address,
		.args[1] = val,
		.arginfo = SCM_ARGS(2),
	};

	ret = scm_call2_atomic(SCM_SIP_FNID(SCM_SVC_IO, SCM_IO_WRITE),
					&desc);
	return ret;
}
EXPORT_SYMBOL(scm_io_write);

int scm_is_call_available(u32 svc_id, u32 cmd_id)
{
	int ret;
	struct scm_desc desc = {0};

	desc.arginfo = SCM_ARGS(1);
	desc.args[0] = SCM_SIP_FNID(svc_id, cmd_id);
	ret = scm_call2(SCM_SIP_FNID(SCM_SVC_INFO, IS_CALL_AVAIL_CMD), &desc);
	if (ret)
		return ret;

	return desc.ret[0];
}
EXPORT_SYMBOL(scm_is_call_available);

#define GET_FEAT_VERSION_CMD	3
int scm_get_feat_version(u32 feat)
{
	struct scm_desc desc = {0};
	int ret;

	ret = scm_is_call_available(SCM_SVC_INFO, GET_FEAT_VERSION_CMD);
	if (ret <= 0)
		return 0;

	desc.args[0] = feat;
	desc.arginfo = SCM_ARGS(1);
	ret = scm_call2(SCM_SIP_FNID(SCM_SVC_INFO, GET_FEAT_VERSION_CMD),
			&desc);
	if (!ret)
		return desc.ret[0];

	return 0;
}
EXPORT_SYMBOL(scm_get_feat_version);

#define RESTORE_SEC_CFG    2
int scm_restore_sec_cfg(u32 device_id, u32 spare, int *scm_ret)
{
	struct scm_desc desc = {0};
	int ret;

	if (IS_ERR_OR_NULL(scm_ret))
		return -EINVAL;

	desc.args[0] = device_id;
	desc.args[1] = spare;
	desc.arginfo = SCM_ARGS(2);

	ret = scm_call2(SCM_SIP_FNID(SCM_SVC_MP, RESTORE_SEC_CFG), &desc);
	if (ret)
		return ret;

	*scm_ret = desc.ret[0];
	return 0;
}
EXPORT_SYMBOL(scm_restore_sec_cfg);

/*
 * SCM call command ID to check secure mode
 * Return zero for secure device.
 * Return one for non secure device or secure
 * device with debug enabled device.
 */
#define TZ_INFO_GET_SECURE_STATE	0x4
bool scm_is_secure_device(void)
{
	struct scm_desc desc = {0};
	int ret = 0, resp;

	desc.args[0] = 0;
	desc.arginfo = 0;
	ret = scm_call2(SCM_SIP_FNID(SCM_SVC_INFO,
			TZ_INFO_GET_SECURE_STATE),
			&desc);
	resp = desc.ret[0];

	if (ret) {
		pr_err("%s: SCM call failed\n", __func__);
		return false;
	}

	if ((resp & BIT(0)) || (resp & BIT(2)))
		return true;
	else
		return false;
}
EXPORT_SYMBOL(scm_is_secure_device);

/*
 * One-shot bring-up probe: make sure the secure world answers before any
 * QSEECOM code depends on it, and check the shmbridge pool that carries the
 * extra SCM arguments.  The early report is normally evicted from the kmsg
 * ring by the DSI debug spam before the minidump thread's last write, so the
 * same report is repeated from a delayed work once userspace is up.
 */
static void alioth_scm_report(struct work_struct *work)
{
	struct qtee_shm shm;
	bool armv8 = is_scm_armv8();
	int avail = -ENODEV;
	int shm_rc = -ENODEV;
	u32 ver = 0;

	if (armv8) {
		ver = scm_get_version();
		avail = scm_is_call_available(SCM_SVC_INFO, IS_CALL_AVAIL_CMD);
	}

	if (qtee_shmbridge_allocate_shm(PAGE_SIZE, &shm) == 0) {
		shm_rc = 0;
		qtee_shmbridge_free_shm(&shm);
	}

	pr_info("alioth: scm armv8=%d version=%#x is_call_avail=%d shmbridge=%d shm_alloc=%d\n",
		armv8, ver, avail, qtee_shmbridge_is_enabled(), shm_rc);
}

static DECLARE_DELAYED_WORK(alioth_scm_dwork, alioth_scm_report);

static int __init alioth_scm_selftest(void)
{
	alioth_scm_report(NULL);
	schedule_delayed_work(&alioth_scm_dwork, HZ);
	return 0;
}
late_initcall(alioth_scm_selftest);
