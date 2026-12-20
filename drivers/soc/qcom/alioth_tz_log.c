// SPDX-License-Identifier: GPL-2.0-only
/*
 * alioth: read the TZ diagnostic area ("qcom,tz-log").
 *
 * Why: the reboot investigation (notes/reboot-investigation.md) ended up with
 * "the secure side pulled PS_HOLD" as the only explanation left: no panic, no
 * APSS watchdog bite (WDT0_STS.bit0 == 0), no "Restarting system", and the
 * kernel PS_HOLD writer was never observed (ladder tag 24).  The remaining
 * question -- what did the secure side say -- can only be answered from TZ's
 * own log ring.
 *
 * This is a deliberately small port of the vendor driver
 * (alioth-4.19/drivers/firmware/qcom/tz_log.c, 1700+ lines).  Everything that
 * needs ION / qtee_shmbridge is dropped, because on this chip the encrypted
 * log path does not exist at all: the stock 4.19 kernel prints
 *
 *	scm_call QUERY_ENCR_LOG_FEATURE failed ret -95
 *
 * (0x3200010B is not implemented by this TZ), so the vendor driver falls back
 * to the plain diagnostic area, which is a plain read-only MMIO window:
 *
 *	DT resource 0x146bf720 -> holds the *physical address* of the
 *	diagnostic area (read it once), map that instead.
 *
 * The diagnostic area is a header (magic, version, cpu_count, offsets) plus
 * tables (vmid / boot / reset / interrupt) and a text ring buffer that TZ
 * appends to.  We read the ring and hand the new bytes to the caller, which
 * prints them into the kernel log (so they land in the minidump's kmsg
 * window and in the 8 KiB text tail).
 *
 * Vendor structures below are copied verbatim from
 * alioth-4.19/drivers/firmware/qcom/tz_log.c so the layout matches what TZ
 * writes; only the fields we use are kept.
 */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/io.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/ctype.h>
#include <linux/dma-mapping.h>
#include <linux/alioth_probe.h>
#include <soc/qcom/scm.h>
#include <soc/qcom/qtee_shmbridge.h>

/* SCM ids, from alioth-4.19/include/soc/qcom/qseecomi.h. */
#define TZ_OWNER_SIP			2
#define TZ_SVC_INFO			6
#define TZ_INFO_GET_FEATURE_VERSION_ID	(((TZ_OWNER_SIP & 0x3f) << 24) | \
					 ((TZ_SVC_INFO & 0xff) << 8) | 0x03)
#define TZ_INFO_GET_FEATURE_VERSION_ID_PARAM_ID	0x00000001	/* 1 x val */

/* Feature ids asked for by the vendor driver. */
#define QCOM_SCM_FEAT_LOG_ID		0x0a
#define QCOM_SCM_FEAT_DIAG_ID		0x06

/* TZ diagnostic area version, decoded like the vendor driver. */
#define TZBSP_FVER_MAJOR_MINOR_MASK	0x3ff
#define TZBSP_FVER_MAJOR_SHIFT		22
#define TZBSP_FVER_MINOR_SHIFT		12
#define TZBSP_DIAG_MAJOR_VERSION_V9	9
#define TZBSP_DIAG_MINOR_VERSION_V2	2
#define TZBSP_DIAG_MINOR_VERSION_V21	3

#define QSEE_VERSION_TZ_3_X		0x800000
#define QSEE_VERSION_TZ_4_X		0x1000000
#define TZBSP_MAX_INT_DESC		16
#define TZBSP_DIAG_INT_NUM		32

#define TZBSP_MAX_CPU_COUNT		0x08

/* QSEE log buffer the vendor tz_log driver registers with TZ (v1 size). */
#define QSEE_LOG_BUF_SIZE		0x8000
#define TZ_QSEE_LOG_REG_ARGINFO		0x22

/* The DT resource is 0x3000 on kona; allow a bit more, never less. */
#define ALIOTH_TZDIAG_MAX_SIZE		0x10000

/* The hypervisor diag area; the vendor driver maps whatever the window
 * points at, so only reject clearly bogus values. */
#define ALIOTH_HYP_MAX_SIZE		0x100000

/*
 * Diagnostic table header, verbatim field order from the vendor
 * struct tzdbg_t (alioth-4.19/drivers/firmware/qcom/tz_log.c:240).  The
 * vendor struct continues with a big union of the per-version tables; we
 * only need the offsets, so we stop here.
 */
struct tzdbg_t {
	uint32_t magic_num;
	uint32_t version;
	uint32_t cpu_count;
	uint32_t vmid_info_off;
	uint32_t boot_info_off;
	uint32_t reset_info_off;
	uint32_t int_info_off;
	uint32_t ring_off;
	uint32_t ring_len;
	uint32_t wakeup_info_off;
};

/* Reset info table entry, verbatim (tz_log.c:125). */
struct tzdbg_reset_info_t {
	uint32_t reset_type;	/* Reset Reason */
	uint32_t reset_cnt;	/* Number of resets occurred/CPU */
};

/* vendor tz_log.c:112 / :162.  The boot table's PSCI entry/exit counters
 * are the one direct TZ-side witness of "an SMC arrived but never came
 * back": reset_type/cnt are all zero on this device, so this is the only
 * remaining TZ registration that can separate a stuck call from no call. */
struct tzdbg_boot_info64_t {
	uint32_t wb_entry_cnt;
	uint32_t wb_exit_cnt;
	uint32_t pc_entry_cnt;
	uint32_t pc_exit_cnt;
	uint32_t psci_entry_cnt;
	uint32_t psci_exit_cnt;
	uint64_t warm_jmp_addr;
	uint32_t warm_jmp_instr;
};

/* vendor tz_log.c:101 (pre-3.x layout). */
struct tzdbg_boot_info_t {
	uint32_t wb_entry_cnt;
	uint32_t wb_exit_cnt;
	uint32_t pc_entry_cnt;
	uint32_t pc_exit_cnt;
	uint32_t warm_jmp_addr;
	uint32_t spare;
};

struct tzdbg_int_t_tz40 {
	uint16_t int_info;
	uint8_t avail;
	uint8_t spare;
	uint32_t int_num;
	uint8_t int_desc[TZBSP_MAX_INT_DESC];
	uint32_t int_count[TZBSP_MAX_CPU_COUNT];
};

/* Ring buffer position, v1 (tz_log.c:182). */
struct tzdbg_log_pos_t {
	uint16_t wrap;
	uint16_t offset;
};

/*
 * Hypervisor diagnostic area, verbatim from the vendor driver
 * (alioth-4.19/drivers/firmware/qcom/tz_log.c:330).  The ring buffer starts
 * at ring_off; log_pos is the next write position inside it, and
 * s2_fault_counter counts stage-2 faults seen by EL2.
 */
struct hypdbg_log_pos_t {
	uint16_t wrap;
	uint16_t offset;
};

struct hypdbg_boot_info_t {
	uint32_t warm_entry_cnt;
	uint32_t warm_exit_cnt;
};

struct hypdbg_hdr_t {
	uint32_t magic_num;
	uint32_t cpu_count;
	uint32_t ring_off;
	struct hypdbg_log_pos_t log_pos;
	uint32_t log_len;
	uint32_t s2_fault_counter;
	struct hypdbg_boot_info_t boot_info[TZBSP_MAX_CPU_COUNT];
};

static void __iomem *tzdiag_base;	/* the diagnostic area itself */
static u32 tzdiag_size;
static struct tzdbg_t tzdiag_hdr;
static bool tzlog_v2;			/* v2 uses u32 positions */
static u32 tzlog_ring_len;
static u32 tzlog_ring_off;
static bool tzdiag_ready;
static u32 tzdiag_version;

/*
 * Absolute read position in the ring: abs = wrap * ring_len + offset.  The
 * ring is read forward from here; everything before it has been printed
 * already.
 */
static u64 tzlog_cur_abs;

/* How often the ring wrapped between two polls (data we did not see). */
static u32 tzlog_truncations;

/* The oldest byte still in the ring: one wrap earlier at the same offset. */
static u64 tzlog_oldest_abs(u32 wrap_end, u32 off_end)
{
	if (!wrap_end)
		return 0;
	return (u64)(wrap_end - 1) * tzlog_ring_len + off_end;
}

/* Copy of the diagnostic area, refreshed by the poller. */
static char tzdiag_copy[ALIOTH_TZDIAG_MAX_SIZE];

/*
 * Ask TZ which feature versions it implements.  The vendor driver does the
 * same to decide whether the log buffer is enlarged (v2 positions).
 */
static int tzdbg_get_tz_version(u32 *tz_version, bool *enlarged)
{
	struct scm_desc desc = { 0 };
	u32 smc_id = TZ_INFO_GET_FEATURE_VERSION_ID;
	u64 version = 0;
	int ret;

	desc.arginfo = TZ_INFO_GET_FEATURE_VERSION_ID_PARAM_ID;
	desc.args[0] = QCOM_SCM_FEAT_LOG_ID;
	ret = scm_call2(smc_id, &desc);
	if (ret) {
		pr_err("alioth: tzlog: scm_call to get tz version failed (%d)\n",
		       ret);
		return ret;
	}

	desc.args[0] = QCOM_SCM_FEAT_DIAG_ID;
	ret = scm_call2(smc_id, &desc);
	if (ret) {
		pr_err("alioth: tzlog: scm_call to get tz diag version failed (%d)\n",
		       ret);
		return ret;
	}
	version = desc.ret[0];

	if (((version >> TZBSP_FVER_MAJOR_SHIFT) &
	      TZBSP_FVER_MAJOR_MINOR_MASK) == TZBSP_DIAG_MAJOR_VERSION_V9 &&
	    (((version >> TZBSP_FVER_MINOR_SHIFT) &
	       TZBSP_FVER_MAJOR_MINOR_MASK) == TZBSP_DIAG_MINOR_VERSION_V2 ||
	     ((version >> TZBSP_FVER_MINOR_SHIFT) &
	       TZBSP_FVER_MAJOR_MINOR_MASK) == TZBSP_DIAG_MINOR_VERSION_V21))
		*enlarged = true;
	else
		*enlarged = false;

	*tz_version = desc.ret[0];
	return 0;
}

/* Print TZ's own view of why it last reset (per CPU reset type + counter). */
static void tzdbg_report_reset_stats(const char *diag)
{
	const struct tzdbg_reset_info_t *ptr;
	u32 i, count;

	if (!tzdiag_hdr.reset_info_off)
		return;

	count = tzdiag_hdr.cpu_count;
	if (count > TZBSP_MAX_CPU_COUNT)
		count = TZBSP_MAX_CPU_COUNT;

	ptr = (const struct tzdbg_reset_info_t *)
		(diag + tzdiag_hdr.reset_info_off);
	for (i = 0; i < count; i++) {
		u32 type = __le32_to_cpu(ptr->reset_type);
		u32 cnt = __le32_to_cpu(ptr->reset_cnt);

		pr_info("alioth: tzlog: reset cpu=%u type=0x%x cnt=0x%x\n",
			i, type, cnt);
		ptr++;
	}
}

/* Print TZ's boot bookkeeping once, at probe time.  Nothing is written. */
static void tzdbg_report_boot_stats(const char *diag)
{
	const struct tzdbg_boot_info64_t *b64;
	u32 i, count = tzdiag_hdr.cpu_count;

	if (!tzdiag_hdr.boot_info_off)
		return;
	if (count > TZBSP_MAX_CPU_COUNT)
		count = TZBSP_MAX_CPU_COUNT;

	if (tzdiag_version >= QSEE_VERSION_TZ_3_X) {
		if (tzdiag_hdr.boot_info_off +
		    count * sizeof(*b64) > tzdiag_size)
			return;
		b64 = (const void *)(diag + tzdiag_hdr.boot_info_off);
		for (i = 0; i < count; i++, b64++)
			pr_info("alioth: tzlog: boot cpu=%u wb=%u/%u pc=%u/%u psci=%u/%u jmp=%llx instr=%x\n",
				i, b64->wb_entry_cnt, b64->wb_exit_cnt,
				b64->pc_entry_cnt, b64->pc_exit_cnt,
				b64->psci_entry_cnt, b64->psci_exit_cnt,
				(unsigned long long)le64_to_cpu(b64->warm_jmp_addr),
				le32_to_cpu(b64->warm_jmp_instr));
	} else {
		const struct tzdbg_boot_info_t *b32 =
			(const void *)(diag + tzdiag_hdr.boot_info_off);

		if (tzdiag_hdr.boot_info_off +
		    count * sizeof(*b32) > tzdiag_size)
			return;
		for (i = 0; i < count; i++, b32++)
			pr_info("alioth: tzlog: boot cpu=%u wb=%u/%u pc=%u/%u psci=-/- jmp=%x\n",
				i, le32_to_cpu(b32->wb_entry_cnt),
				le32_to_cpu(b32->wb_exit_cnt),
				le32_to_cpu(b32->pc_entry_cnt),
				le32_to_cpu(b32->pc_exit_cnt),
				le32_to_cpu(b32->warm_jmp_addr));
	}
}

/* Print TZ's secure-interrupt/exception counts.  The vendor puts num_int
 * in the u32 immediately before the table; keep the same layout. */
static void tzdbg_report_int_stats(const char *diag)
{
	const struct tzdbg_int_t_tz40 *p;
	const u32 *num_int;
	u32 n, i, j;
	char desc[sizeof(p->int_desc) + 1];

	if (!tzdiag_hdr.int_info_off ||
	    tzdiag_hdr.int_info_off < sizeof(u32) ||
	    tzdiag_hdr.int_info_off >= tzdiag_size)
		return;
	num_int = (const void *)(diag + tzdiag_hdr.int_info_off - sizeof(u32));
	n = le32_to_cpu(*num_int);
	if (!n || n > TZBSP_DIAG_INT_NUM)
		n = TZBSP_DIAG_INT_NUM;
	if (tzdiag_hdr.int_info_off +
	    n * sizeof(*p) > tzdiag_size)
		return;

	p = (const void *)(diag + tzdiag_hdr.int_info_off);
	for (i = 0; i < n; i++, p++) {
		if (!le16_to_cpu(p->int_info) && !le32_to_cpu(p->int_num))
			continue;
		memcpy(desc, p->int_desc, sizeof(p->int_desc));
		desc[sizeof(p->int_desc)] = '\0';
		pr_info("alioth: tzlog: int num=%#x info=%#x avail=%u desc=%s\n",
			le32_to_cpu(p->int_num), le16_to_cpu(p->int_info),
			p->avail, desc);
		for (j = 0; j < TZBSP_MAX_CPU_COUNT; j++) {
			u32 c = le32_to_cpu(p->int_count[j]);

			if (c)
				pr_info("alioth: tzlog: int cpu=%u count=%u\n", j, c);
		}
	}
}

/*
 * Copy the new part of TZ's log ring into out[].
 *
 * The ring is read with an absolute byte counter: abs = wrap * ring_len +
 * offset.  The write pointer ("next byte to write") gives the newest byte,
 * and the oldest byte still in the ring is one wrap earlier at the same
 * offset -- so a fresh reader starts at (wrap-1, offset) and walks forward
 * over at most one full ring.  That is what we want: TZ's own startup log,
 * written before we probed, is exactly the interesting part.
 *
 * Returns the number of bytes written (out is NUL terminated).
 */
static int tzdbg_read_new(const char *diag, char *out, size_t max)
{
	const char *ring = diag + tzlog_ring_off;
	u32 wrap_end, off_end, pos_size;
	u64 end_abs, avail;
	size_t len = 0;
	u32 off;

	/* The position sits right in front of the ring bytes (tz_log.c:195). */
	if (tzlog_v2) {
		const u32 *p = (const u32 *)ring;

		wrap_end = __le32_to_cpu(p[0]);
		off_end = __le32_to_cpu(p[1]);
		pos_size = 8;
	} else {
		const struct tzdbg_log_pos_t *p =
			(const struct tzdbg_log_pos_t *)ring;

		wrap_end = le16_to_cpu(p->wrap);
		off_end = le16_to_cpu(p->offset);
		pos_size = sizeof(*p);
	}

	end_abs = (u64)wrap_end * tzlog_ring_len + off_end;

	if (end_abs < tzlog_cur_abs) {
		/* TZ's wrap counter went backwards: resync to the oldest byte
		 * that is still in the ring. */
		tzlog_cur_abs = tzlog_oldest_abs(wrap_end, off_end);
	}

	avail = end_abs - tzlog_cur_abs;
	if (avail > tzlog_ring_len) {
		/* More than one ring of data: the oldest part is gone. */
		if (tzlog_truncations++ == 0)
			pr_warn("alioth: tzlog: ring wrapped between polls, oldest bytes lost\n");
		tzlog_cur_abs = end_abs - tzlog_ring_len;
		avail = tzlog_ring_len;
	}

	off = (u32)(tzlog_cur_abs % tzlog_ring_len);
	while (avail && len + 1 < max) {
		out[len++] = ring[pos_size + off];
		off = (off + 1) % tzlog_ring_len;
		avail--;
		tzlog_cur_abs++;
	}
	out[len] = '\0';

	return (int)len;
}

/*
 * Live TZ-internal counters.
 *
 * probe-time dumps only show the state at 0.6 s.  The secure interrupt table
 * (SWDogBark / NSWDogBark / RPMErrI / CB ISR ...) and the PSCI entry/exit
 * counters keep changing while TZ runs, and are the direct witness of a
 * secure watchdog bark or an el3 call in flight at the SError moment.  Poll
 * them at heartbeat rate and print only deltas.
 */
static u32 tzdbg_prev_int_count[TZBSP_DIAG_INT_NUM][TZBSP_MAX_CPU_COUNT];
static u32 tzdbg_prev_psci_entry[TZBSP_MAX_CPU_COUNT];
static u32 tzdbg_prev_psci_exit[TZBSP_MAX_CPU_COUNT];
static u32 tzdbg_prev_reset_type[TZBSP_MAX_CPU_COUNT];
static u32 tzdbg_prev_reset_cnt[TZBSP_MAX_CPU_COUNT];
static bool tzdbg_live_ready;

static void tzdbg_live_scan(const char *diag, bool report)
{
	u32 count = tzdiag_hdr.cpu_count;
	u32 i, j;

	if (count > TZBSP_MAX_CPU_COUNT)
		count = TZBSP_MAX_CPU_COUNT;

	/* secure interrupt counts */
	if (tzdiag_hdr.int_info_off >= sizeof(u32) &&
	    tzdiag_hdr.int_info_off < tzdiag_size) {
		const struct tzdbg_int_t_tz40 *p;
		const u32 *num_int;
		u32 n;

		num_int = (const void *)(diag + tzdiag_hdr.int_info_off -
					 sizeof(u32));
		n = le32_to_cpu(*num_int);
		if (!n || n > TZBSP_DIAG_INT_NUM)
			n = TZBSP_DIAG_INT_NUM;
		if (tzdiag_hdr.int_info_off + n * sizeof(*p) <= tzdiag_size) {
			p = (const void *)(diag + tzdiag_hdr.int_info_off);
			for (i = 0; i < n; i++, p++) {
				for (j = 0; j < count; j++) {
					u32 c = le32_to_cpu(p->int_count[j]);

					if (!tzdbg_live_ready) {
						tzdbg_prev_int_count[i][j] = c;
					} else if (report &&
						   c != tzdbg_prev_int_count[i][j]) {
						pr_info("alioth: tzdiag: int num=%#x cpu=%u count=%u (was %u)\n",
							le32_to_cpu(p->int_num), j,
							c, tzdbg_prev_int_count[i][j]);
						tzdbg_prev_int_count[i][j] = c;
					}
				}
			}
		}
	}

	/* PSCI entry/exit, to notice a call that never returned */
	if (tzdiag_hdr.boot_info_off &&
	    tzdiag_version >= QSEE_VERSION_TZ_3_X &&
	    tzdiag_hdr.boot_info_off +
		    count * sizeof(struct tzdbg_boot_info64_t) <= tzdiag_size) {
		const struct tzdbg_boot_info64_t *b =
			(const void *)(diag + tzdiag_hdr.boot_info_off);

		for (i = 0; i < count; i++, b++) {
			u32 e = le32_to_cpu(b->psci_entry_cnt);
			u32 x = le32_to_cpu(b->psci_exit_cnt);

			if (!tzdbg_live_ready) {
				tzdbg_prev_psci_entry[i] = e;
				tzdbg_prev_psci_exit[i] = x;
			} else if (report &&
				   (e != tzdbg_prev_psci_entry[i] ||
				    x != tzdbg_prev_psci_exit[i])) {
				pr_info("alioth: tzdiag: psci cpu=%u entry=%u exit=%u (was %u/%u)\n",
					i, e, x, tzdbg_prev_psci_entry[i],
					tzdbg_prev_psci_exit[i]);
				tzdbg_prev_psci_entry[i] = e;
				tzdbg_prev_psci_exit[i] = x;
			}
		}
	}

	/* per-CPU TZ reset registration */
	if (tzdiag_hdr.reset_info_off &&
	    tzdiag_hdr.reset_info_off +
		    count * sizeof(struct tzdbg_reset_info_t) <= tzdiag_size) {
		const struct tzdbg_reset_info_t *r =
			(const void *)(diag + tzdiag_hdr.reset_info_off);

		for (i = 0; i < count; i++, r++) {
			u32 type = le32_to_cpu(r->reset_type);
			u32 cnt = le32_to_cpu(r->reset_cnt);

			if (!tzdbg_live_ready) {
				tzdbg_prev_reset_type[i] = type;
				tzdbg_prev_reset_cnt[i] = cnt;
			} else if (report &&
				   (type != tzdbg_prev_reset_type[i] ||
				    cnt != tzdbg_prev_reset_cnt[i])) {
				pr_info("alioth: tzdiag: reset cpu=%u type=%#x cnt=%#x (was %#x/%#x)\n",
					i, type, cnt,
					tzdbg_prev_reset_type[i],
					tzdbg_prev_reset_cnt[i]);
				tzdbg_prev_reset_type[i] = type;
				tzdbg_prev_reset_cnt[i] = cnt;
			}
		}
	}

	tzdbg_live_ready = true;
}

/*
 * Hypervisor (EL2) diagnostic ring.
 *
 * Same idea as the TZ ring, but EL2 owns it: it carries the hypervisor's own
 * log text plus an s2_fault_counter that increments whenever a stage-2
 * translation fault is taken.  Neither is visible from the kernel otherwise.
 * Read-only MMIO; no writes.
 */
static void __iomem *hyp_base;
static u32 hyp_size;
static u32 hyp_ring_off;
static u32 hyp_ring_len;
static u64 hyp_cur_abs;
static u32 hyp_prev_s2fault;
static u32 hyp_prev_warm_in[TZBSP_MAX_CPU_COUNT];
static u32 hyp_prev_warm_out[TZBSP_MAX_CPU_COUNT];
static bool hyp_ready;
static bool hyp_trunc_warned;

static void hyp_hdr_read(struct hypdbg_hdr_t *h)
{
	u32 i;

	memcpy_fromio(h, hyp_base, sizeof(*h));
	h->magic_num = le32_to_cpu(h->magic_num);
	h->cpu_count = le32_to_cpu(h->cpu_count);
	h->ring_off = le32_to_cpu(h->ring_off);
	h->log_pos.wrap = le16_to_cpu(h->log_pos.wrap);
	h->log_pos.offset = le16_to_cpu(h->log_pos.offset);
	h->log_len = le32_to_cpu(h->log_len);
	h->s2_fault_counter = le32_to_cpu(h->s2_fault_counter);
	for (i = 0; i < TZBSP_MAX_CPU_COUNT; i++) {
		h->boot_info[i].warm_entry_cnt =
			le32_to_cpu(h->boot_info[i].warm_entry_cnt);
		h->boot_info[i].warm_exit_cnt =
			le32_to_cpu(h->boot_info[i].warm_exit_cnt);
	}
}

static u64 hyp_oldest_abs(u32 wrap_end, u32 off_end)
{
	if (!wrap_end)
		return 0;
	return (u64)(wrap_end - 1) * hyp_ring_len + off_end;
}

static void hyp_probe(struct platform_device *pdev, void __iomem *iobase,
		      u32 iobase_size)
{
	struct hypdbg_hdr_t h;
	u32 addr_off, size_off, hyp_phys = 0, hsz = 0, count, i;

	if (!of_property_read_bool(pdev->dev.of_node,
				   "qcom,hyplog-enabled")) {
		pr_info("alioth: hyplog: not enabled by DT\n");
		return;
	}
	if (of_property_read_u32(pdev->dev.of_node,
				 "hyplog-address-offset", &addr_off) ||
	    of_property_read_u32(pdev->dev.of_node,
				 "hyplog-size-offset", &size_off)) {
		pr_info("alioth: hyplog: offset properties missing\n");
		return;
	}
	if (addr_off + 4 > iobase_size || size_off + 4 > iobase_size) {
		pr_info("alioth: hyplog: offsets %#x/%#x outside window %#x\n",
			addr_off, size_off, iobase_size);
		return;
	}

	hyp_phys = readl_relaxed(iobase + addr_off);
	hsz = readl_relaxed(iobase + size_off);
	if (!hyp_phys || hsz < sizeof(h) || hsz > ALIOTH_HYP_MAX_SIZE) {
		pr_info("alioth: hyplog: bad phys=0x%x size=0x%x\n",
			hyp_phys, hsz);
		return;
	}

	hyp_base = devm_ioremap(&pdev->dev, hyp_phys, hsz);
	if (!hyp_base) {
		pr_info("alioth: hyplog: ioremap failed (0x%x, 0x%x)\n",
			hyp_phys, hsz);
		return;
	}
	hyp_size = hsz;

	hyp_hdr_read(&h);
	pr_info("alioth: hyplog: phys=0x%x size=0x%x magic=0x%x cpus=%u ring_off=0x%x pos=%u/%u log_len=0x%x s2_fault=%u\n",
		hyp_phys, hsz, h.magic_num, h.cpu_count, h.ring_off,
		h.log_pos.wrap, h.log_pos.offset, h.log_len,
		h.s2_fault_counter);
	count = min_t(u32, h.cpu_count, TZBSP_MAX_CPU_COUNT);
	for (i = 0; i < count; i++)
		pr_info("alioth: hyplog: boot cpu=%u warm=%u/%u\n", i,
			h.boot_info[i].warm_entry_cnt,
			h.boot_info[i].warm_exit_cnt);

	if (h.ring_off >= hsz) {
		pr_info("alioth: hyplog: ring_off %#x does not fit\n",
			h.ring_off);
		return;
	}
	hyp_ring_off = h.ring_off;
	hyp_ring_len = hsz - h.ring_off;
	hyp_cur_abs = hyp_oldest_abs(h.log_pos.wrap, h.log_pos.offset);
	hyp_prev_s2fault = h.s2_fault_counter;
	for (i = 0; i < TZBSP_MAX_CPU_COUNT; i++) {
		hyp_prev_warm_in[i] = h.boot_info[i].warm_entry_cnt;
		hyp_prev_warm_out[i] = h.boot_info[i].warm_exit_cnt;
	}
	hyp_ready = true;
}

int alioth_hyp_log_poll(char *out, size_t max)
{
	struct hypdbg_hdr_t h;
	u32 wrap_end, off_end, off, count, i;
	u64 end_abs, avail;
	size_t len = 0;

	if (!hyp_ready || !out || max < 2)
		return 0;

	hyp_hdr_read(&h);
	if (h.s2_fault_counter != hyp_prev_s2fault) {
		pr_info("alioth: hyplog: s2_fault %u -> %u\n",
			hyp_prev_s2fault, h.s2_fault_counter);
		hyp_prev_s2fault = h.s2_fault_counter;
	}
	count = min_t(u32, h.cpu_count, TZBSP_MAX_CPU_COUNT);
	for (i = 0; i < count; i++) {
		u32 we = h.boot_info[i].warm_entry_cnt;
		u32 wx = h.boot_info[i].warm_exit_cnt;

		if (we != hyp_prev_warm_in[i] || wx != hyp_prev_warm_out[i]) {
			pr_info("alioth: hyplog: boot cpu=%u warm=%u/%u (was %u/%u)\n",
				i, we, wx, hyp_prev_warm_in[i],
				hyp_prev_warm_out[i]);
			hyp_prev_warm_in[i] = we;
			hyp_prev_warm_out[i] = wx;
		}
	}

	wrap_end = h.log_pos.wrap;
	off_end = h.log_pos.offset;
	end_abs = (u64)wrap_end * hyp_ring_len + off_end;
	if (end_abs < hyp_cur_abs)
		hyp_cur_abs = hyp_oldest_abs(wrap_end, off_end);
	avail = end_abs - hyp_cur_abs;
	if (avail > hyp_ring_len) {
		if (!hyp_trunc_warned) {
			hyp_trunc_warned = true;
			pr_warn("alioth: hyplog: ring wrapped between polls, oldest bytes lost\n");
		}
		hyp_cur_abs = end_abs - hyp_ring_len;
		avail = hyp_ring_len;
	}

	off = (u32)(hyp_cur_abs % hyp_ring_len);
	while (avail && len + 1 < max) {
		out[len++] = readb(hyp_base + hyp_ring_off + off);
		if (++off == hyp_ring_len)
			off = 0;
		avail--;
		hyp_cur_abs++;
	}
	out[len] = '\0';
	if (len && out[len - 1] != '\n' && len + 1 < max) {
		out[len++] = '\n';
		out[len] = '\0';
	}
	return (int)len;
}

/*
 * QSEE log buffer.
 *
 * The vendor tz_log driver hands TZ a shared 32K buffer with
 * scm(SCM_QSEEOS_FNID(1, 6)) right at probe; TZ writes its own plaintext log
 * there (the diag ring above is empty on this firmware -- verified: 0x00 for
 * the first 64 bytes).  Our 6.1 reader never registered one, so the secure
 * side's log was being thrown away.  One coherent buffer + one shmbridge +
 * one SMC, exactly like the vendor driver; the buffer is then polled from
 * the heartbeat thread and printed into kmsg/tail.
 */
static void *qseelog_buf;
static phys_addr_t qseelog_phys;
static size_t qseelog_size;
static u64 qseelog_bridge_handle;
static u64 qseelog_cur_abs;
static bool qseelog_ready;
static bool qseelog_trunc_warned;

static void qseelog_register(struct device *dev)
{
	uint32_t ns_vmids[] = { VMID_HLOS };
	uint32_t ns_vm_perms[] = { PERM_READ | PERM_WRITE };
	struct scm_desc desc = { 0 };
	u64 handle = 0;
	void *buf;
	phys_addr_t phys;
	int ret;

	buf = dma_alloc_coherent(dev, QSEE_LOG_BUF_SIZE, &phys, GFP_KERNEL);
	if (!buf) {
		pr_err("alioth: qseelog: dma_alloc_coherent failed\n");
		return;
	}
	memset(buf, 0, QSEE_LOG_BUF_SIZE);

	ret = qtee_shmbridge_register(phys, QSEE_LOG_BUF_SIZE,
				      ns_vmids, ns_vm_perms, 1,
				      PERM_READ | PERM_WRITE, &handle);
	if (ret) {
		pr_err("alioth: qseelog: shmbridge register failed ret=%d\n",
		       ret);
		dma_free_coherent(dev, QSEE_LOG_BUF_SIZE, buf, phys);
		return;
	}

	desc.args[0] = phys;
	desc.args[1] = QSEE_LOG_BUF_SIZE;
	desc.arginfo = TZ_QSEE_LOG_REG_ARGINFO;
	ret = scm_call2(SCM_QSEEOS_FNID(1, 6), &desc);
	pr_info("alioth: qseelog: buf=%pa size=0x%x bridge=0x%llx scm_ret=%d resp=%lld\n",
		&phys, QSEE_LOG_BUF_SIZE, (unsigned long long)handle,
		ret, (long long)desc.ret[0]);
	if (ret || desc.ret[0] != 0) {	/* QSEOS_RESULT_SUCCESS */
		qtee_shmbridge_deregister(handle);
		dma_free_coherent(dev, QSEE_LOG_BUF_SIZE, buf, phys);
		return;
	}

	qseelog_buf = buf;
	qseelog_phys = phys;
	qseelog_size = QSEE_LOG_BUF_SIZE;
	qseelog_bridge_handle = handle;
	qseelog_cur_abs = 0;
	qseelog_ready = true;
}

int alioth_qsee_log_poll(char *out, size_t max)
{
	struct tzdbg_log_pos_t pos;
	const u8 *buf;
	u32 wrap_end, off_end, ring_len, off;
	u64 end_abs, avail;
	size_t len = 0;

	if (!qseelog_ready || !out || max < 2)
		return 0;

	memcpy(&pos, qseelog_buf, sizeof(pos));
	wrap_end = le16_to_cpu(pos.wrap);
	off_end = le16_to_cpu(pos.offset);
	ring_len = qseelog_size - sizeof(struct tzdbg_log_pos_t);
	end_abs = (u64)wrap_end * ring_len + off_end;
	if (end_abs < qseelog_cur_abs)
		qseelog_cur_abs = wrap_end ?
			(u64)(wrap_end - 1) * ring_len + off_end : 0;
	avail = end_abs - qseelog_cur_abs;
	if (avail > ring_len) {
		if (!qseelog_trunc_warned) {
			qseelog_trunc_warned = true;
			pr_warn("alioth: qseelog: ring wrapped between polls, oldest bytes lost\n");
		}
		qseelog_cur_abs = end_abs - ring_len;
		avail = ring_len;
	}

	buf = (const u8 *)qseelog_buf + sizeof(struct tzdbg_log_pos_t);
	off = (u32)(qseelog_cur_abs % ring_len);
	while (avail && len + 1 < max) {
		out[len++] = buf[off];
		if (++off == ring_len)
			off = 0;
		avail--;
		qseelog_cur_abs++;
	}
	out[len] = '\0';
	if (len && out[len - 1] != '\n' && len + 1 < max) {
		out[len++] = '\n';
		out[len] = '\0';
	}
	return (int)len;
}

/*
 * Read the diagnostic area and hand the new TZ log bytes to the caller.
 * Called from the heartbeat thread, so it must not sleep.
 */
int alioth_tz_log_poll(char *out, size_t max)
{
	int n;

	if (!tzdiag_ready || !out || max < 2)
		return 0;

	memcpy_fromio(tzdiag_copy, tzdiag_base, tzdiag_size);
	tzdbg_live_scan(tzdiag_copy, true);

	n = tzdbg_read_new(tzdiag_copy, out, max);
	if (n <= 0)
		return 0;

	/* Make sure the text ends on a line boundary so the caller can print
	 * it with a single pr_info(). */
	if (out[n - 1] != '\n' && (size_t)n < max - 1) {
		out[n] = '\n';
		out[n + 1] = '\0';
		n++;
	}
	return n;
}

/* Print the diagnostic header and the reset table once, at probe time. */
static void tzdbg_report_header(const char *diag)
{
	u32 major, minor;

	major = (tzdiag_hdr.version >> TZBSP_FVER_MAJOR_SHIFT) &
		TZBSP_FVER_MAJOR_MINOR_MASK;
	minor = (tzdiag_hdr.version >> TZBSP_FVER_MINOR_SHIFT) &
		TZBSP_FVER_MAJOR_MINOR_MASK;

	pr_info("alioth: tzlog: diag magic=0x%x version=0x%x (major=%u minor=%u) cpus=%u\n",
		tzdiag_hdr.magic_num, tzdiag_hdr.version, major, minor,
		tzdiag_hdr.cpu_count);
	pr_info("alioth: tzlog: offsets vmid=0x%x boot=0x%x reset=0x%x int=0x%x ring=0x%x len=0x%x\n",
		tzdiag_hdr.vmid_info_off, tzdiag_hdr.boot_info_off,
		tzdiag_hdr.reset_info_off, tzdiag_hdr.int_info_off,
		tzdiag_hdr.ring_off, tzdiag_hdr.ring_len);

	tzdbg_report_reset_stats(diag);
	tzdbg_report_boot_stats(diag);
	tzdbg_report_int_stats(diag);
}

static int tz_log_probe(struct platform_device *pdev)
{
	struct resource *resource;
	void __iomem *iobase;
	phys_addr_t diag_phys;
	u32 tz_version = 0;
	bool enlarged = false;
	int ret;

	ret = tzdbg_get_tz_version(&tz_version, &enlarged);
	if (ret)
		return ret;
	tzdiag_version = tz_version;
	pr_info("alioth: tzlog: tz_version=0x%x enlarged=%d\n",
		tz_version, enlarged);

	resource = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!resource) {
		dev_err(&pdev->dev, "alioth: tzlog: no MEM resource\n");
		return -ENXIO;
	}

	tzdiag_size = resource_size(resource);
	if (!tzdiag_size || tzdiag_size > ALIOTH_TZDIAG_MAX_SIZE) {
		dev_err(&pdev->dev, "alioth: tzlog: bad size %u\n", tzdiag_size);
		return -EINVAL;
	}

	/* This window only holds the physical address of the diag area. */
	iobase = devm_ioremap(&pdev->dev, resource->start,
				       tzdiag_size);
	if (!iobase) {
		dev_err(&pdev->dev, "alioth: tzlog: ioremap failed\n");
		return -ENXIO;
	}

	diag_phys = readl_relaxed(iobase);
	pr_info("alioth: tzlog: diag area at %pa\n", &diag_phys);

	tzdiag_base = devm_ioremap(&pdev->dev, diag_phys, tzdiag_size);
	if (!tzdiag_base) {
		dev_err(&pdev->dev, "alioth: tzlog: diag ioremap failed (%pa)\n",
			&diag_phys);
		return -ENXIO;
	}

	memcpy_fromio(tzdiag_copy, tzdiag_base, tzdiag_size);
	memcpy(&tzdiag_hdr, tzdiag_copy, sizeof(tzdiag_hdr));
	tzdiag_hdr.magic_num = le32_to_cpu(tzdiag_hdr.magic_num);
	tzdiag_hdr.version = le32_to_cpu(tzdiag_hdr.version);
	tzdiag_hdr.cpu_count = le32_to_cpu(tzdiag_hdr.cpu_count);
	tzdiag_hdr.vmid_info_off = le32_to_cpu(tzdiag_hdr.vmid_info_off);
	tzdiag_hdr.boot_info_off = le32_to_cpu(tzdiag_hdr.boot_info_off);
	tzdiag_hdr.reset_info_off = le32_to_cpu(tzdiag_hdr.reset_info_off);
	tzdiag_hdr.int_info_off = le32_to_cpu(tzdiag_hdr.int_info_off);
	tzdiag_hdr.ring_off = le32_to_cpu(tzdiag_hdr.ring_off);
	tzdiag_hdr.ring_len = le32_to_cpu(tzdiag_hdr.ring_len);

	if (!tzdiag_hdr.ring_len ||
	    tzdiag_hdr.ring_off + 4 + tzdiag_hdr.ring_len > tzdiag_size) {
		/* The vendor reader copies the whole resource and indexes the
		 * ring inside it, so a ring that does not fit means we would
		 * read past the mapping.  Clamp instead of giving up: a short
		 * ring still shows us what TZ said. */
		u32 avail;

		if (tzdiag_hdr.ring_off + 4 >= tzdiag_size) {
			dev_err(&pdev->dev,
				"alioth: tzlog: ring off=0x%x does not fit in 0x%x\n",
				tzdiag_hdr.ring_off, tzdiag_size);
			return -EINVAL;
		}
		avail = tzdiag_size - tzdiag_hdr.ring_off - 4;
		pr_warn("alioth: tzlog: ring off=0x%x len=0x%x does not fit in 0x%x, clamping to 0x%x\n",
			tzdiag_hdr.ring_off, tzdiag_hdr.ring_len, tzdiag_size,
			avail);
		tzdiag_hdr.ring_len = avail;
	}

	tzlog_ring_off = tzdiag_hdr.ring_off;
	tzlog_ring_len = tzdiag_hdr.ring_len;
	tzlog_v2 = enlarged;

	/*
	 * Start reading at the *oldest* byte still in the ring, not at the
	 * write pointer: TZ wrote its startup log before we probed, and that
	 * log is the whole point.  Reading from the write pointer instead
	 * would skip exactly the interesting part (measured: an empty ring on
	 * the first attempt).
	 */
	if (tzlog_v2) {
		const u32 *p = (const u32 *)(tzdiag_copy + tzlog_ring_off);

		tzlog_cur_abs = tzlog_oldest_abs(le32_to_cpu(p[0]),
						 le32_to_cpu(p[1]));
	} else {
		const struct tzdbg_log_pos_t *p =
			(const struct tzdbg_log_pos_t *)
			(tzdiag_copy + tzlog_ring_off);

		tzlog_cur_abs = tzlog_oldest_abs(le16_to_cpu(p->wrap),
						 le16_to_cpu(p->offset));
	}

	tzdiag_ready = true;
	tzdbg_report_header(tzdiag_copy);

	/* Seed the live counter snapshot from the probe-time copy so the first
	 * heartbeat only prints real changes. */
	tzdbg_live_scan(tzdiag_copy, false);

	/* Ground truth: the first bytes of the ring, and its write position.
	 * A zero position means TZ never wrote to the diag ring on this
	 * firmware; the QSEE log buffer registered below is where it logs. */
	if (tzlog_v2) {
		const u32 *p = (const u32 *)(tzdiag_copy + tzlog_ring_off);

		pr_info("alioth: tzlog: ring pos wrap=%u offset=%u\n",
			le32_to_cpu(p[0]), le32_to_cpu(p[1]));
	} else {
		const struct tzdbg_log_pos_t *p =
			(const struct tzdbg_log_pos_t *)
			(tzdiag_copy + tzlog_ring_off);

		pr_info("alioth: tzlog: ring pos wrap=%u offset=%u\n",
			le16_to_cpu(p->wrap), le16_to_cpu(p->offset));
	}
	{
		const char *ring = tzdiag_copy + tzlog_ring_off;
		u32 i;

		pr_info("alioth: tzlog: ring head:");
		for (i = 0; i < 64 && i < tzdiag_size - tzlog_ring_off; i++)
			pr_info(" %02x", (u8)ring[i]);
		pr_info("\n");
	}

	/* EL2 diag area (read-only) and the TZ/QSEE log buffer (one SMC, same
	 * as the vendor tz_log driver).  Both are best-effort: a failure here
	 * must never stop boot. */
	hyp_probe(pdev, iobase, tzdiag_size);
	qseelog_register(&pdev->dev);
	return 0;
}

static const struct of_device_id tz_log_of_match[] = {
	{ .compatible = "qcom,tz-log", },
	{}
};
MODULE_DEVICE_TABLE(of, tz_log_of_match);

static struct platform_driver tz_log_driver = {
	.probe = tz_log_probe,
	.driver = {
		.name = "alioth-tz-log",
		.of_match_table = of_match_ptr(tz_log_of_match),
	},
};

static int __init tz_log_init(void)
{
	return platform_driver_register(&tz_log_driver);
}
device_initcall(tz_log_init);

MODULE_DESCRIPTION("alioth: read-only TZ diagnostic area reader");
MODULE_LICENSE("GPL");
