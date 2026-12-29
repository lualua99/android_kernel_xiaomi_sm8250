// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal IOMMU driver for the Qualcomm "QSMMU-v500" (qcom,qsmmu-v500).
 *
 * The QSMMU is an SMMU-500 derivative that Qualcomm embeds inside a subsystem
 * (GPU, VPU, camera).  Its register map is the architected ARM SMMU-500 one
 * with a compact register block (GR0 in page 0, GR1 in page 1, context banks
 * from the second half of the region), which is why the vendor 4.19 driver
 * could share its register accessors with upstream arm-smmu.  What it does
 * *not* share is the initialisation policy: on a locked device the stream
 * mapping table (SMR/S2CR) and the global config (sCR0/sACR) are owned by the
 * bootloader / trusted firmware, and the kernel must not reprogram them -
 * that is what the qcom,skip-init DT property is about.
 *
 * This driver therefore implements the "skip-init" model only:
 *
 *   - it never writes sCR0, sACR, or the global fault registers,
 *   - it reads the bootloader installed SMR/S2CR table back and uses the
 *     context bank the firmware already routed a stream ID to,
 *   - it only programs the context banks it hands out (CBAR, TCR, TTBR0,
 *     MAIR, SCTLR), which is exactly the register set the vendor kgsl driver
 *     used to program itself through the (now removed) DOMAIN_ATTR_* API,
 *   - it exposes the plain IOMMU API (domain_alloc/attach_device/map/unmap)
 *     so that clients such as drivers/gpu/msm/kgsl_gmu.c work unmodified.
 *
 * Upstream arm-smmu is deliberately not reused: it performs a full global
 * reset (arm_smmu_device_reset() + arm_mmu500_reset() + arm_smmu_test_smr_masks())
 * which destroys the firmware stream table, and its qcom glue refuses to bind
 * without qcom_scm.  Binding it on this platform was measured to hang the
 * kernel before late_initcall.
 */

#include <linux/alioth_probe.h>
#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/io-64-nonatomic-hi-lo.h>
#include <linux/io-pgtable.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/types.h>

/* ------------------------------------------------------------------ */
/* Architected SMMU-500 register map (only what this driver touches)    */
/* ------------------------------------------------------------------ */

#define QSMMU_GR0_sCR0			0x0
#define QSMMU_sCR0_CLIENTPD		BIT(0)
#define QSMMU_sCR0_USFCFG		BIT(10)

#define QSMMU_GR0_ID0			0x20
#define QSMMU_ID0_NUMSMRG		GENMASK(7, 0)

#define QSMMU_GR0_ID1			0x24
#define QSMMU_ID1_PAGESIZE		BIT(31)
#define QSMMU_ID1_NUMPAGENDXB		GENMASK(30, 28)
#define QSMMU_ID1_NUMCB			GENMASK(7, 0)

#define QSMMU_GR0_ID2			0x28
#define QSMMU_ID2_UBS			GENMASK(11, 8)
#define QSMMU_ID2_OAS			GENMASK(7, 4)
#define QSMMU_ID2_IAS			GENMASK(3, 0)

/* Global fault status (architected SMMU-500 GR0).  Read-only here. */
#define QSMMU_GR0_sGFSR			0x48

/* Global TLB maintenance */
#define QSMMU_GR0_TLBIVMID		0x64
#define QSMMU_GR0_TLBIALLNSNH		0x68
#define QSMMU_GR0_sTLBGSYNC		0x70
#define QSMMU_GR0_sTLBGSTATUS		0x74
#define QSMMU_sTLBGSTATUS_GSACTIVE	BIT(0)

/* Stream mapping */
#define QSMMU_GR0_SMR(n)		(0x800 + ((n) << 2))
#define QSMMU_SMR_VALID			BIT(31)
#define QSMMU_SMR_MASK			GENMASK(30, 16)
#define QSMMU_SMR_ID			GENMASK(15, 0)

#define QSMMU_GR0_S2CR(n)		(0xc00 + ((n) << 2))
#define QSMMU_S2CR_PRIVCFG		GENMASK(25, 24)
#define QSMMU_S2CR_TYPE			GENMASK(17, 16)
#define QSMMU_S2CR_TYPE_TRANS		0
#define QSMMU_S2CR_TYPE_BYPASS		1
#define QSMMU_S2CR_TYPE_FAULT		2
#define QSMMU_S2CR_EXIDVALID		BIT(10)
#define QSMMU_S2CR_CBNDX		GENMASK(7, 0)

/*
 * TCU status registers (GR0 window).  4.19 printed these in
 * __arm_smmu_tlb_sync_timeout_SMMUV500() ("SMMUV2 may be deadlocked"):
 * which TBUs are powered, which TBU failed to ack the last
 * sync/invalidate, and whether a TCU sync/invalidation is still in
 * progress.
 */
#define QSMMU_TBU_PWR_STATUS		0x2204
#define QSMMU_STATS_SYNC_INV_TBU_ACK	0x25dc
#define QSMMU_MMU2QSS_SAFE_WAIT_CNTR	0x2670

/* Context bank attribute registers (GR1) */
#define QSMMU_GR1_CBAR(n)		(0x0 + ((n) << 2))
#define QSMMU_CBAR_TYPE			GENMASK(17, 16)
#define QSMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS	1
#define QSMMU_CBAR_S1_MEMATTR		GENMASK(15, 12)
#define QSMMU_CBAR_S1_MEMATTR_WB	0xf
#define QSMMU_CBAR_S1_BPSHCFG		GENMASK(9, 8)
#define QSMMU_CBAR_S1_BPSHCFG_NSH	3

#define QSMMU_GR1_CBA2R(n)		(0x800 + ((n) << 2))
#define QSMMU_CBA2R_VA64		BIT(0)

/* Context bank registers */
#define QSMMU_CB_SCTLR			0x0
#define QSMMU_SCTLR_S1_ASIDPNE		BIT(12)
#define QSMMU_SCTLR_HUPCF		BIT(8)
#define QSMMU_SCTLR_CFCFG		BIT(7)
#define QSMMU_SCTLR_CFIE		BIT(6)
#define QSMMU_SCTLR_CFRE		BIT(5)
#define QSMMU_SCTLR_AFE			BIT(2)
#define QSMMU_SCTLR_TRE			BIT(1)
#define QSMMU_SCTLR_M			BIT(0)

/* Vendor 4.19 arm-smmu-regs.h SCTLR cacheability fields.  With SCTLR.M
 * clear (stage 1 bypass) these govern the memory attributes of the
 * untranslated transaction, so the pass-through CB must carry the same
 * WB/RA/WA attributes as a vendor GFX CB for the GPU to share the LLCC
 * coherency domain with the CPU. */
#define QSMMU_CB_SCTLR_MEM_ATTR_OISH_WB	(0xfU << 16)
#define QSMMU_CB_SCTLR_MTCFG		BIT(20)
#define QSMMU_CB_SCTLR_RACFG_RA		(2U << 24)
#define QSMMU_CB_SCTLR_WACFG_WA		(2U << 26)

#define QSMMU_CB_TCR2			0x10
#define QSMMU_TCR2_SEP			GENMASK(17, 15)
#define QSMMU_TCR2_SEP_UPSTREAM		0x7
#define QSMMU_TCR2_AS			BIT(4)
#define QSMMU_TCR2_PASIZE		GENMASK(3, 0)

#define QSMMU_CB_TTBR0			0x20
#define QSMMU_CB_TTBR1			0x28
#define QSMMU_TTBRn_ASID		GENMASK_ULL(63, 48)

#define QSMMU_CB_TCR			0x30
#define QSMMU_TCR_EPD1			BIT(23)
#define QSMMU_TCR_A1			BIT(22)
#define QSMMU_TCR_TG0			GENMASK(15, 14)
#define QSMMU_TCR_SH0			GENMASK(13, 12)
#define QSMMU_TCR_ORGN0			GENMASK(11, 10)
#define QSMMU_TCR_IRGN0			GENMASK(9, 8)
#define QSMMU_TCR_EPD0			BIT(7)
#define QSMMU_TCR_T0SZ			GENMASK(5, 0)

#define QSMMU_CB_ACTLR			0x4

#define QSMMU_CB_S1_MAIR0		0x38
#define QSMMU_CB_S1_MAIR1		0x3c

#define QSMMU_CB_FSR			0x58
#define QSMMU_FSR_FAULT			(BIT(31) | BIT(30) | BIT(8) | BIT(7) | \
					 BIT(6) | BIT(5) | BIT(4) | BIT(3) | \
					 BIT(2) | BIT(1))
#define QSMMU_CB_FSRRESTORE		0x5c
#define QSMMU_CB_FSYNR0			0x68
#define QSMMU_CB_FAR			0x60
#define QSMMU_CB_RESUME			0x8
#define QSMMU_FSR_SS			BIT(30)
#define QSMMU_FSYNR0_WNR		BIT(4)

#define QSMMU_CB_S1_TLBIASID		0x610
#define QSMMU_CB_TLBSYNC		0x7f0
#define QSMMU_CB_TLBSTATUS		0x7f4

#define QSMMU_MAX_CBS			128
#define QSMMU_MAX_SIDS			64
#define QSMMU_TLB_LOOP_TIMEOUT		1000000	/* 1s */
#define QSMMU_TLB_SPIN_COUNT		10

/* ------------------------------------------------------------------ */

/**
 * struct qsmmu_sid - one stream-mapping entry inherited from the firmware
 * @sid: stream ID (SMR.ID)
 * @mask: stream match mask (SMR.MASK), 1 = bit is ignored
 * @cbndx: context bank the firmware routed this stream to
 * @valid: entry is valid
 */
struct qsmmu_sid {
	u16	sid;
	u16	mask;
	u8	cbndx;
	bool	valid;
};

struct qsmmu_device;

struct qsmmu_domain {
	struct iommu_domain	domain;
	struct qsmmu_device	*qs;
	struct device		*dev;
	struct io_pgtable_ops	*pgtbl_ops;
	struct io_pgtable_cfg	pgtbl_cfg;
	int			cbndx;
	u16			asid;
	bool			stall_on_fault;
};

#define QSMMU_MAX_ACTLR		16

struct qsmmu_actlr {
	u32			sid;
	u32			mask;
	u32			actlr;
};

struct qsmmu_device {
	struct device		*dev;
	void __iomem		*base;
	phys_addr_t		ioaddr;

	unsigned int		pgshift;
	unsigned int		numpages;	/* GR0+GR1 region, in pages */
	unsigned int		num_cb;
	unsigned int		num_smr;
	unsigned int		ias;
	unsigned int		oas;
	bool			coherent_walk;
	unsigned long		pgsize_bitmap;

	/* Context banks inherited from the firmware stream table */
	DECLARE_BITMAP(cb_used, QSMMU_MAX_CBS);
	/* Attached domain per context bank (for fault reporting) */
	struct qsmmu_domain	*domains[QSMMU_MAX_CBS];
	struct qsmmu_sid	sids[QSMMU_MAX_SIDS];
	int			num_sids;

	/* DT "qcom,actlr" triples: per-stream CB ACTLR (vendor parity) */
	struct qsmmu_actlr	actlrs[QSMMU_MAX_ACTLR];
	int			num_actlrs;

	struct clk_bulk_data	*clks;
	int			num_clks;

	/* "vdd" (gpu_cx_gdsc): the TCU lives in the GPU's CX power domain */
	struct regulator_bulk_data	*gdscs;
	int				num_gdscs;

	struct iommu_device	iommu;
	struct mutex		lock;		/* protects cb_used/sids/hw init */
	bool			hw_ready;
};

#define to_qsmmu_domain(d)	container_of(d, struct qsmmu_domain, domain)

static struct qsmmu_device *qsmmu_singleton;

static const struct iommu_ops *qsmmu_ops_ptr(void);
static int qsmmu_hw_init(struct qsmmu_device *qs);
static int qsmmu_power_get(struct qsmmu_device *qs);
static void qsmmu_power_put(struct qsmmu_device *qs);
static int qsmmu_get_gdscs(struct qsmmu_device *qs);

/* ------------------------------------------------------------------ */
/* Register accessors                                                  */
/* ------------------------------------------------------------------ */

static inline void __iomem *qsmmu_gr0(struct qsmmu_device *qs)
{
	return qs->base;
}

static inline void __iomem *qsmmu_gr1(struct qsmmu_device *qs)
{
	return qs->base + (1 << qs->pgshift);
}

static inline void __iomem *qsmmu_cb(struct qsmmu_device *qs, int n)
{
	return qs->base + ((qs->numpages + n) << qs->pgshift);
}

static inline u32 qsmmu_gr0_read(struct qsmmu_device *qs, u32 reg)
{
	return readl_relaxed(qsmmu_gr0(qs) + reg);
}

static inline void qsmmu_gr0_write(struct qsmmu_device *qs, u32 reg, u32 val)
{
	writel_relaxed(val, qsmmu_gr0(qs) + reg);
}

static inline u32 qsmmu_gr1_read(struct qsmmu_device *qs, u32 reg)
{
	return readl_relaxed(qsmmu_gr1(qs) + reg);
}

static inline void qsmmu_gr1_write(struct qsmmu_device *qs, u32 reg, u32 val)
{
	writel_relaxed(val, qsmmu_gr1(qs) + reg);
}

static inline u32 qsmmu_cb_read(struct qsmmu_device *qs, int n, u32 reg)
{
	return readl_relaxed(qsmmu_cb(qs, n) + reg);
}

static inline void qsmmu_cb_write(struct qsmmu_device *qs, int n, u32 reg,
				  u32 val)
{
	writel_relaxed(val, qsmmu_cb(qs, n) + reg);
}

/**
 * qsmmu_tlb_sync_global() - wait for the global TLB sync to drain
 */
static void qsmmu_tlb_sync_global(struct qsmmu_device *qs)
{
	void __iomem *base = qsmmu_gr0(qs);
	unsigned int spin_cnt, delay;

	writel_relaxed(0, base + QSMMU_GR0_sTLBGSYNC);
	for (delay = 1; delay < QSMMU_TLB_LOOP_TIMEOUT; delay *= 2) {
		for (spin_cnt = QSMMU_TLB_SPIN_COUNT; spin_cnt > 0; spin_cnt--) {
			if (!(readl_relaxed(base + QSMMU_GR0_sTLBGSTATUS) &
			      QSMMU_sTLBGSTATUS_GSACTIVE))
				return;
			cpu_relax();
		}
		udelay(delay);
	}
	dev_err_ratelimited(qs->dev, "global TLB sync timed out\n");
}

/**
 * qsmmu_tlb_sync_cb() - wait for a context bank TLB sync to drain
 */
static void qsmmu_tlb_sync_cb(struct qsmmu_device *qs, int cbndx)
{
	void __iomem *base = qsmmu_cb(qs, cbndx);
	unsigned int spin_cnt, delay;

	writel_relaxed(0, base + QSMMU_CB_TLBSYNC);
	for (delay = 1; delay < QSMMU_TLB_LOOP_TIMEOUT; delay *= 2) {
		for (spin_cnt = QSMMU_TLB_SPIN_COUNT; spin_cnt > 0; spin_cnt--) {
			if (!(readl_relaxed(base + QSMMU_CB_TLBSTATUS) & BIT(0)))
				return;
			cpu_relax();
		}
		udelay(delay);
	}
	dev_err_ratelimited(qs->dev, "CB%d TLB sync timed out\n", cbndx);
}

/**
 * qsmmu_tlb_inv_all() - invalidate all stage-1 TLB entries of one CB
 *
 * The GMU never shares a context bank with another client, so a full
 * invalidation is both correct and the least surprising thing to do; per-ASID
 * invalidation would need the firmware's ASID, which we do not know.
 */
static void qsmmu_tlb_inv_all(struct qsmmu_domain *d)
{
	if (d->cbndx < 0)
		return;
	qsmmu_gr0_write(d->qs, QSMMU_GR0_TLBIALLNSNH, 0);
	qsmmu_tlb_sync_global(d->qs);
	qsmmu_tlb_sync_cb(d->qs, d->cbndx);
}

/* io-pgtable flush callbacks; must not sleep */
static void qsmmu_flush_all(void *cookie)
{
	qsmmu_tlb_inv_all(cookie);
}

static void qsmmu_flush_walk(unsigned long iova, size_t size, size_t granule,
			     void *cookie)
{
	qsmmu_tlb_inv_all(cookie);
}

static void qsmmu_flush_add_page(struct iommu_iotlb_gather *gather,
				 unsigned long iova, size_t granule,
				 void *cookie)
{
	/* folded into tlb_sync()/flush_all() */
}

static const struct iommu_flush_ops qsmmu_flush_ops = {
	.tlb_flush_all	= qsmmu_flush_all,
	.tlb_flush_walk	= qsmmu_flush_walk,
	.tlb_add_page	= qsmmu_flush_add_page,
};

/* ------------------------------------------------------------------ */
/* Stream table handling                                               */
/* ------------------------------------------------------------------ */

/**
 * qsmmu_sid_match() - does @sid match the stream-mapping entry @e?
 */
static bool qsmmu_sid_match(const struct qsmmu_sid *e, u16 sid, u16 mask)
{
	u16 combined = e->mask | mask;

	return e->valid && !((e->sid ^ sid) & ~combined);
}

/**
 * qsmmu_actlr_for() - DT "qcom,actlr" value that covers this stream
 *
 * 4.19 matched the attaching device's fwspec SMR against the DT list in
 * qsmmuv500_device_group() and programmed the hit into the CB ACTLR in
 * qsmmuv500_init_cb().  The kona GPU SMMU DT declares 0x32B ("+15 deep
 * PF" per the DT comment) for every GFX stream (SID 0/2/4/5/7).
 */
static u32 qsmmu_actlr_for(const struct qsmmu_device *qs, u16 sid, u16 mask)
{
	int i;

	for (i = 0; i < qs->num_actlrs; i++)
		if (qs->actlrs[i].sid == sid && qs->actlrs[i].mask == mask)
			return qs->actlrs[i].actlr;
	for (i = 0; i < qs->num_actlrs; i++)
		if (qsmmu_sid_match(&(struct qsmmu_sid) {
				.sid = qs->actlrs[i].sid,
				.mask = qs->actlrs[i].mask,
				.valid = true,
			}, sid, mask))
			return qs->actlrs[i].actlr;
	return 0;
}

/**
 * qsmmu_route_sid() - make sure @sid is translated by context bank @cb
 *
 * The bootloader normally already installed the mapping (qcom,skip-init), and
 * in that case nothing is written - the caller only has to program the CB.
 * If the firmware left the stream in bypass, or did not map it at all, the
 * per-stream registers are programmed here.  Those writes are per-stream and
 * are what the vendor arm-smmu driver did on attach as well; the global
 * configuration (sCR0/sACR) is never touched.
 */
static int qsmmu_route_sid(struct qsmmu_device *qs, u16 sid, u16 mask, int cb)
{
	unsigned int i, free_smr = qs->num_smr;
	u32 smr, s2cr;

	for (i = 0; i < qs->num_smr; i++) {
		smr = qsmmu_gr0_read(qs, QSMMU_GR0_SMR(i));
		if (!(smr & QSMMU_SMR_VALID)) {
			if (free_smr == qs->num_smr)
				free_smr = i;
			continue;
		}

		s2cr = qsmmu_gr0_read(qs, QSMMU_GR0_S2CR(i));

		if (!qsmmu_sid_match(&(struct qsmmu_sid) {
				.sid = FIELD_GET(QSMMU_SMR_ID, smr),
				.mask = FIELD_GET(QSMMU_SMR_MASK, smr),
				.valid = true,
			}, sid, mask))
			continue;

		if (FIELD_GET(QSMMU_S2CR_TYPE, s2cr) == QSMMU_S2CR_TYPE_TRANS &&
		    FIELD_GET(QSMMU_S2CR_CBNDX, s2cr) == cb)
			return 0;	/* firmware already routes it */

		/*
		 * Keep everything but TYPE/CBNDX so that a firmware-set
		 * PRIVCFG or EXIDVALID bit is preserved.
		 */
		s2cr &= ~(QSMMU_S2CR_TYPE | QSMMU_S2CR_CBNDX);
		s2cr |= FIELD_PREP(QSMMU_S2CR_TYPE, QSMMU_S2CR_TYPE_TRANS) |
			FIELD_PREP(QSMMU_S2CR_CBNDX, cb);
		dev_dbg(qs->dev, "SID 0x%x: S2CR[%u] -> CB%d (was not routed)\n",
			sid, i, cb);
		qsmmu_gr0_write(qs, QSMMU_GR0_S2CR(i), s2cr);
		qsmmu_tlb_sync_global(qs);
		return 0;
	}

	if (free_smr >= qs->num_smr) {
		dev_err(qs->dev, "SID 0x%x: no free SMR slot\n", sid);
		return -ENOSPC;
	}

	dev_dbg(qs->dev, "SID 0x%x: installing SMR[%u] -> CB%d\n",
		sid, free_smr, cb);
	s2cr = FIELD_PREP(QSMMU_S2CR_TYPE, QSMMU_S2CR_TYPE_TRANS) |
		FIELD_PREP(QSMMU_S2CR_CBNDX, cb);
	qsmmu_gr0_write(qs, QSMMU_GR0_S2CR(free_smr), s2cr);
	smr = FIELD_PREP(QSMMU_SMR_ID, sid) |
		FIELD_PREP(QSMMU_SMR_MASK, mask) | QSMMU_SMR_VALID;
	qsmmu_gr0_write(qs, QSMMU_GR0_SMR(free_smr), smr);
	qsmmu_tlb_sync_global(qs);

	return 0;
}

/**
 * qsmmu_setup_bypass_cb() - turn context bank @cb into a pass-through bank
 *
 * The firmware on this SMMU coerces an S2CR.TYPE=BYPASS write into FAULT
 * (measured: writing 0x00010300 reads back 0x00020300, TYPE 1 -> 2; the
 * same "S2CR bypass quirk" arm-smmu-qcom detects on the apps SMMU).  Emulate
 * bypass the way that driver does: give the stream a dedicated context bank
 * whose CBAR selects stage-1 translation with stage 2 bypassed, and leave
 * SCTLR.M clear so stage 1 is disabled as well.  With both stages off the
 * transaction exits the SMMU untranslated.
 */
static void qsmmu_setup_bypass_cb(struct qsmmu_device *qs, int cb)
{
	u32 sctlr, cbar, rsctlr, rcbar;

	/*
	 * 4.19 arm_smmu_init_cb() programs every stage-1 CB with
	 * CBAR_S1_MEMATTR_WB | CBAR_S1_BPSHCFG_NSH (0x1f300 on this SoC)
	 * and the SCTLR cacheability attributes.  Our earlier pass-through
	 * CB4 left SCTLR=0 and CBAR=0x10000, giving the GPU a different
	 * memory-attribute path from the vendor kernel: CPU cache maintenance
	 * to the PoC (LLCC) is not visible if GPU transactions bypass LLCC.
	 * Keep SCTLR.M clear so physical addresses pass through unchanged,
	 * but restore the vendor CB attributes (ACTLR=0x32b is programmed
	 * separately below).
	 */
	sctlr = QSMMU_SCTLR_CFCFG | QSMMU_SCTLR_CFIE |
		QSMMU_SCTLR_CFRE | QSMMU_SCTLR_AFE |
		QSMMU_SCTLR_TRE | QSMMU_CB_SCTLR_MEM_ATTR_OISH_WB |
		QSMMU_CB_SCTLR_MTCFG | QSMMU_CB_SCTLR_RACFG_RA |
		QSMMU_CB_SCTLR_WACFG_WA;
	qsmmu_cb_write(qs, cb, QSMMU_CB_SCTLR, sctlr);
	cbar = FIELD_PREP(QSMMU_CBAR_TYPE, QSMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS) |
		FIELD_PREP(QSMMU_CBAR_S1_MEMATTR, QSMMU_CBAR_S1_MEMATTR_WB) |
		FIELD_PREP(QSMMU_CBAR_S1_BPSHCFG, QSMMU_CBAR_S1_BPSHCFG_NSH);
	qsmmu_gr1_write(qs, QSMMU_GR1_CBAR(cb), cbar);
	qsmmu_tlb_sync_cb(qs, cb);
	rsctlr = qsmmu_cb_read(qs, cb, QSMMU_CB_SCTLR);
	rcbar = qsmmu_gr1_read(qs, QSMMU_GR1_CBAR(cb));
	dev_info(qs->dev,
		 "DIAG bypass cb: CB%d SCTLR=0x%08x (read 0x%08x) CBAR=0x%08x (read 0x%08x)\n",
		 cb, sctlr, rsctlr, cbar, rcbar);
}

/**
 * qsmmu_route_sid_bypass() - route @sid through the pass-through bank @cb
 *
 * The GPU's own stream IDs are never attached when kgsl runs nommu, and
 * sCR0.USFCFG is locked at 1 (unmatched streams abort).  With the GPU handed
 * physical addresses, a pass-through stream entry is exactly the right
 * translation model: the transaction reaches DDR unchanged.  Per-stream
 * registers are the same ones qsmmu_route_sid() writes for the GMU streams;
 * sCR0/sACR stay untouched.
 */
static int qsmmu_route_sid_bypass(struct qsmmu_device *qs, u16 sid, u16 mask,
				  int cb)
{
	unsigned int i, free_smr = qs->num_smr;
	u32 smr, s2cr, rsmr, rs2cr;

	for (i = 0; i < qs->num_smr; i++) {
		smr = qsmmu_gr0_read(qs, QSMMU_GR0_SMR(i));
		if (!(smr & QSMMU_SMR_VALID)) {
			if (free_smr == qs->num_smr)
				free_smr = i;
			continue;
		}
		if (qsmmu_sid_match(&(struct qsmmu_sid) {
				.sid = FIELD_GET(QSMMU_SMR_ID, smr),
				.mask = FIELD_GET(QSMMU_SMR_MASK, smr),
				.valid = true,
			}, sid, mask)) {
			free_smr = i;
			break;
		}
	}
	if (free_smr >= qs->num_smr) {
		dev_err(qs->dev, "bypass SID 0x%x: no free SMR slot\n", sid);
		return -ENOSPC;
	}

	/*
	 * TYPE=TRANS to the pass-through bank: the BYPASS type does not stick
	 * on this firmware.  SHCFG = NSH (3 << 8), privcfg = DEFAULT.
	 */
	s2cr = FIELD_PREP(QSMMU_S2CR_TYPE, QSMMU_S2CR_TYPE_TRANS) |
		FIELD_PREP(QSMMU_S2CR_PRIVCFG, 0) |
		FIELD_PREP(QSMMU_S2CR_CBNDX, cb) |
		(3U << 8);
	qsmmu_gr0_write(qs, QSMMU_GR0_S2CR(free_smr), s2cr);
	smr = FIELD_PREP(QSMMU_SMR_ID, sid) |
		FIELD_PREP(QSMMU_SMR_MASK, mask) | QSMMU_SMR_VALID;
	qsmmu_gr0_write(qs, QSMMU_GR0_SMR(free_smr), smr);
	qsmmu_tlb_sync_global(qs);

	rsmr = qsmmu_gr0_read(qs, QSMMU_GR0_SMR(free_smr));
	rs2cr = qsmmu_gr0_read(qs, QSMMU_GR0_S2CR(free_smr));
	dev_info(qs->dev,
		 "DIAG bypass: SID 0x%x mask 0x%x -> SMR[%u]=0x%08x (read 0x%08x) S2CR=0x%08x (read 0x%08x)\n",
		 sid, mask, free_smr, smr, rsmr, s2cr, rs2cr);
	if (rsmr != smr || rs2cr != s2cr)
		dev_warn(qs->dev, "bypass SID 0x%x did not stick\n", sid);

	return 0;
}

/**
 * qsmmu_read_stream_table() - snapshot the firmware's SMR/S2CR table
 *
 * This is the moral equivalent of arm_smmu_handoff_cbs() in the vendor tree:
 * a stream that the firmware already routes to a translating context bank
 * keeps that context bank, because the S2CR entry is what steers it.
 */
static void qsmmu_read_stream_table(struct qsmmu_device *qs)
{
	unsigned int i;
	u32 smr, s2cr;
	int n = 0;

	for (i = 0; i < qs->num_smr && n < QSMMU_MAX_SIDS; i++) {
		smr = qsmmu_gr0_read(qs, QSMMU_GR0_SMR(i));
		if (!(smr & QSMMU_SMR_VALID))
			continue;

		s2cr = qsmmu_gr0_read(qs, QSMMU_GR0_S2CR(i));
		if (FIELD_GET(QSMMU_S2CR_TYPE, s2cr) != QSMMU_S2CR_TYPE_TRANS)
			continue;

		qs->sids[n].sid = FIELD_GET(QSMMU_SMR_ID, smr);
		qs->sids[n].mask = FIELD_GET(QSMMU_SMR_MASK, smr);
		qs->sids[n].cbndx = FIELD_GET(QSMMU_S2CR_CBNDX, s2cr);
		qs->sids[n].valid = true;

		if (qs->sids[n].cbndx < qs->num_cb)
			set_bit(qs->sids[n].cbndx, qs->cb_used);

		dev_info(qs->dev,
			 "inherit SMR[%u]: SID 0x%x mask 0x%x -> CB%u\n",
			 i, qs->sids[n].sid, qs->sids[n].mask,
			 qs->sids[n].cbndx);
		n++;
	}

	qs->num_sids = n;
}

/**
 * qsmmu_pick_cb() - choose the context bank for a stream
 *
 * Vendor arm_smmu_alloc_cb() pulls from a bitmap starting at
 * num_s2_context_banks (0 on this SMMU: ID1 0x20000005 -> NUMS2CB=0),
 * i.e. the first free normal CB counting from 0.  The SID number is NOT a
 * CB number.  Using sid-as-cbndx made gmu_kernel pick CB5, whose first
 * writel_relaxed wedges the whole attach thread (measured: DIAG cbwr
 * "CB5 SCTLR (0x0)=0x0" with no "done", while CB4 completed all 12 writes).
 * Match the vendor allocator: scan from CB0 upward.
 */
static int qsmmu_pick_cb(struct qsmmu_device *qs, u16 sid, u16 mask)
{
	unsigned int i;
	int cb = -1;

	/* Only honour a firmware-routed CB when the firmware actually handed
	 * this SID off; our DT has 0 inherited SIDs, so this loop is normally
	 * empty. */
	for (i = 0; i < qs->num_sids; i++) {
		if (!qsmmu_sid_match(&qs->sids[i], sid, mask))
			continue;
		if (qs->sids[i].cbndx < qs->num_cb)
			return qs->sids[i].cbndx;
	}

	/* First free CB from the bottom, exactly like
	 * __arm_smmu_alloc_bitmap(context_map, num_s2_context_banks=0, ...). */
	for (i = 0; i < qs->num_cb; i++) {
		if (!test_bit(i, qs->cb_used)) {
			cb = i;
			break;
		}
	}

	if (cb < 0)
		dev_err(qs->dev, "no free context bank for SID 0x%x\n", sid);
	else
		dev_info(qs->dev, "DIAG pick_cb: SID 0x%x -> CB%d (was sid-as-cbndx)\n",
			 sid, cb);
	return cb;
}

/* ------------------------------------------------------------------ */
/* Context bank programming                                            */
/* ------------------------------------------------------------------ */

static u32 qsmmu_lpae_tcr(const struct io_pgtable_cfg *cfg)
{
	u32 tcr = FIELD_PREP(QSMMU_TCR_TG0, cfg->arm_lpae_s1_cfg.tcr.tg) |
		  FIELD_PREP(QSMMU_TCR_SH0, cfg->arm_lpae_s1_cfg.tcr.sh) |
		  FIELD_PREP(QSMMU_TCR_ORGN0, cfg->arm_lpae_s1_cfg.tcr.orgn) |
		  FIELD_PREP(QSMMU_TCR_IRGN0, cfg->arm_lpae_s1_cfg.tcr.irgn) |
		  FIELD_PREP(QSMMU_TCR_T0SZ, cfg->arm_lpae_s1_cfg.tcr.tsz);

	return tcr | QSMMU_TCR_EPD1;
}

static u32 qsmmu_lpae_tcr2(const struct io_pgtable_cfg *cfg)
{
	return FIELD_PREP(QSMMU_TCR2_PASIZE, cfg->arm_lpae_s1_cfg.tcr.ips) |
	       FIELD_PREP(QSMMU_TCR2_SEP, QSMMU_TCR2_SEP_UPSTREAM) |
	       QSMMU_TCR2_AS;
}

/**
 * qsmmu_cb_program() - program one context bank with our page tables
 * @enable: set SCTLR.M (start translating) when true
 *
 * Only context-bank registers are written.  This is the register set the
 * vendor arm-smmu driver programmed on attach for the same hardware.
 */
static void qsmmu_cb_program(struct qsmmu_domain *d, bool enable)
{
	struct qsmmu_device *qs = d->qs;
	struct io_pgtable_cfg *cfg = &d->pgtbl_cfg;
	u32 sctlr;
	int cb = d->cbndx;

#define CB_WR(qs, cb, reg, val) do {                                    \
		dev_info((qs)->dev, "DIAG cbwr: CB%d %s (0x%x)=0x%x\n",       \
			 (cb), #reg, (u32)(reg), (u32)(val));             \
		qsmmu_cb_write((qs), (cb), (reg), (val));                    \
		dev_info((qs)->dev, "DIAG cbwr: CB%d %s done\n", (cb), #reg); \
	} while (0)
#define GR1_WR(qs, reg, val) do {                                       \
		dev_info((qs)->dev, "DIAG cbwr: GR1 %s (0x%x)=0x%x\n",        \
			 #reg, (u32)(reg), (u32)(val));                    \
		qsmmu_gr1_write((qs), (reg), (val));                         \
		dev_info((qs)->dev, "DIAG cbwr: GR1 %s done\n", #reg);        \
	} while (0)
#define CB_WR64(qs, cb, reg, val) do {                                  \
		dev_info((qs)->dev, "DIAG cbwr: CB%d %s64 (0x%x)=0x%llx\n",   \
			 (cb), #reg, (u32)(reg), (unsigned long long)(val));\
		writeq_relaxed((val), qsmmu_cb((qs), (cb)) + (reg));         \
		dev_info((qs)->dev, "DIAG cbwr: CB%d %s64 done\n", (cb), #reg);\
	} while (0)

	/* Never translate until the whole CB is consistent */
	CB_WR(qs, cb, QSMMU_CB_SCTLR, 0);

	GR1_WR(qs, QSMMU_GR1_CBA2R(cb), QSMMU_CBA2R_VA64);
	GR1_WR(qs, QSMMU_GR1_CBAR(cb),
			FIELD_PREP(QSMMU_CBAR_TYPE,
				   QSMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS) |
			FIELD_PREP(QSMMU_CBAR_S1_MEMATTR, QSMMU_CBAR_S1_MEMATTR_WB) |
			FIELD_PREP(QSMMU_CBAR_S1_BPSHCFG, QSMMU_CBAR_S1_BPSHCFG_NSH));

	CB_WR(qs, cb, QSMMU_CB_TCR2, qsmmu_lpae_tcr2(cfg));
	CB_WR(qs, cb, QSMMU_CB_TCR, qsmmu_lpae_tcr(cfg));
	CB_WR64(qs, cb, QSMMU_CB_TTBR0,
		FIELD_PREP(QSMMU_TTBRn_ASID, d->asid) | cfg->arm_lpae_s1_cfg.ttbr);
	CB_WR64(qs, cb, QSMMU_CB_TTBR1,
		FIELD_PREP(QSMMU_TTBRn_ASID, d->asid));
	CB_WR(qs, cb, QSMMU_CB_S1_MAIR0, (u32)cfg->arm_lpae_s1_cfg.mair);
	CB_WR(qs, cb, QSMMU_CB_S1_MAIR1,
		       (u32)(cfg->arm_lpae_s1_cfg.mair >> 32));

	/* Clear any stale fault state before enabling */
	CB_WR(qs, cb, QSMMU_CB_FSR, QSMMU_FSR_FAULT);

	if (!enable)
		return;

	/*
	 * 4.19 parity: the GPU context banks (gfx3d_user/gfx3d_secure,
	 * compatible qcom,smmu-kgsl-cb) run with stall-on-fault
	 * (SCTLR.CFCFG=1, the 4.19 arm-smmu default when the client has no
	 * qcom,iommu-faults property), while the GMU context banks asked
	 * for FAULT_MODEL_NO_STALL (kgsl_gmu.c).  d->stall_on_fault is set
	 * in qsmmu_attach_dev() from the client's DT compatible.  HUPCF
	 * stays clear as in 4.19.
	 */
	sctlr = QSMMU_SCTLR_CFIE | QSMMU_SCTLR_CFRE | QSMMU_SCTLR_AFE |
		QSMMU_SCTLR_TRE | QSMMU_SCTLR_S1_ASIDPNE | QSMMU_SCTLR_M;
	if (d->stall_on_fault)
		sctlr |= QSMMU_SCTLR_CFCFG;
	CB_WR(qs, cb, QSMMU_CB_SCTLR, sctlr);
	qsmmu_tlb_sync_cb(qs, cb);

#undef CB_WR
#undef GR1_WR
#undef CB_WR64
}

/**
 * qsmmu_setup_identity_cb() - program @cb for 1:1 S1 translation
 * @qs: the SMMU
 * @cb: a free context bank
 *
 * A/B against the pass-through CB4: kgsl runs nommu and hands the GPU
 * physical addresses, so an identity page table (VA == PA) lets SID0/SID2
 * go through a real stage-1 translation with normal WB/IS PTE attributes
 * (4.19 vendor parity) without changing any kgsl or userspace address.
 * Gated on bit29 + bit22 in qsmmu_hw_init().
 */
static int qsmmu_setup_identity_cb(struct qsmmu_device *qs, int cb)
{
	struct qsmmu_domain d = { .qs = qs, .cbndx = cb, .asid = cb + 1 };
	struct io_pgtable_ops *ops;
	struct io_pgtable_cfg cfg;
	u64 size, iova;
	u32 actlr;
	phys_addr_t probe;
	int ret, b0, b2;

	cfg = (struct io_pgtable_cfg) {
		.pgsize_bitmap	= qs->pgsize_bitmap,
		.ias		= qs->ias,
		.oas		= qs->oas,
		.coherent_walk	= qs->coherent_walk,
		.tlb		= &qsmmu_flush_ops,
		.iommu_dev	= qs->dev,
	};
	ops = alloc_io_pgtable_ops(ARM_64_LPAE_S1, &cfg, &d);
	if (!ops) {
		dev_err(qs->dev, "DIAG gpu identity: failed to allocate LPAE page tables\n");
		return -ENOMEM;
	}
	d.pgtbl_cfg = cfg;
	d.pgtbl_ops = ops;

	/*
	 * Cover all physical RAM (up to 64 GiB) with 1 GiB identity blocks.
	 * 6.1's io-pgtable takes one page size per map() call (the range
	 * loop lives in iommu_map()), so a single map of the whole range is
	 * rejected with -EINVAL; map 1 GiB blocks one at a time instead.
	 *
	 * IOMMU_READ|WRITE only: ATTRINDX 0 (MAIR NC/OS), which is what
	 * 4.19 maps non-IOCOHERENT kgsl buffers with.  4.19 adds
	 * IOMMU_CACHE per IOCOHERENT buffer; one static identity table
	 * cannot express that, so this stays the non-coherent default.
	 */
	size = min_t(u64, 1ULL << qs->oas, 64ULL << 30);
	ret = 0;
	for (iova = 0; iova < size; iova += SZ_1G) {
		ret = ops->map(ops, iova, iova, SZ_1G,
			       IOMMU_READ | IOMMU_WRITE, GFP_KERNEL);
		if (ret)
			break;
	}
	if (ret) {
		dev_err(qs->dev,
			"DIAG gpu identity: map failed (%d) at 0x%llx\n",
			ret, iova);
		free_io_pgtable_ops(ops);
		return ret;
	}

	/* Self-check before touching hardware: software walk must be 1:1. */
	probe = ops->iova_to_phys(ops, 0xf70ac000);
	if (probe != 0xf70ac000) {
		dev_err(qs->dev,
			"DIAG gpu identity: self-check failed: iova2phys(0xf70ac000)=0x%llx\n",
			(unsigned long long)probe);
		free_io_pgtable_ops(ops);
		return -EIO;
	}

	qsmmu_cb_program(&d, true);
	if (!(qsmmu_cb_read(qs, cb, QSMMU_CB_SCTLR) & QSMMU_SCTLR_M)) {
		dev_err(qs->dev,
			"DIAG gpu identity: CB%d SCTLR.M did not stick (0x%08x)\n",
			cb, qsmmu_cb_read(qs, cb, QSMMU_CB_SCTLR));
		free_io_pgtable_ops(ops);
		return -EIO;
	}

	actlr = qsmmu_actlr_for(qs, 0x0, 0x401);
	if (actlr)
		qsmmu_cb_write(qs, cb, QSMMU_CB_ACTLR, actlr);
	/* Always invalidate: a retried CB must not keep stale TLB entries. */
	qsmmu_tlb_inv_all(&d);

	b0 = qsmmu_route_sid_bypass(qs, 0x0, 0x401, cb);
	b2 = qsmmu_route_sid_bypass(qs, 0x2, 0x400, cb);
	dev_info(qs->dev,
		 "DIAG gpu identity: cb=%d asid=%u ttbr=0x%llx size=0x%llx "
		 "iova2phys(0xf70ac000)=0x%llx SID0 ret=%d SID2 ret=%d\n",
		 cb, d.asid, cfg.arm_lpae_s1_cfg.ttbr, size,
		 (unsigned long long)probe, b0, b2);
	dev_info(qs->dev,
		 "DIAG gpu identity regs: SCTLR=0x%08x TCR=0x%08x TCR2=0x%08x CBAR=0x%08x ACTLR=0x%08x TTBR0=0x%016llx\n",
		 qsmmu_cb_read(qs, cb, QSMMU_CB_SCTLR),
		 qsmmu_cb_read(qs, cb, QSMMU_CB_TCR),
		 qsmmu_cb_read(qs, cb, QSMMU_CB_TCR2),
		 qsmmu_gr1_read(qs, QSMMU_GR1_CBAR(cb)),
		 qsmmu_cb_read(qs, cb, QSMMU_CB_ACTLR),
		 readq_relaxed(qsmmu_cb(qs, cb) + QSMMU_CB_TTBR0));
	return 0;
}

/* ------------------------------------------------------------------ */
/* iommu_domain_ops                                                    */
/* ------------------------------------------------------------------ */

static int qsmmu_attach_dev(struct iommu_domain *domain, struct device *dev)
{
	struct qsmmu_domain *d = to_qsmmu_domain(domain);
	struct qsmmu_device *qs = d->qs;
	struct iommu_fwspec *fwspec = dev_iommu_fwspec_get(dev);
	struct io_pgtable_ops *ops;
	u32 fwid;
	u16 sid, mask;
	int cb, ret;

	if (!fwspec || fwspec->ops != qsmmu_ops_ptr()) {
		dev_err(dev, "cannot attach to qsmmu, not on this bus\n");
		return -ENXIO;
	}

	if (WARN_ON(d->cbndx >= 0))
		return -EBUSY;

	if (!fwspec->num_ids) {
		dev_err(dev, "no stream ID in firmware node\n");
		return -ENODEV;
	}

	fwid = fwspec->ids[0];
	sid = FIELD_GET(QSMMU_SMR_ID, fwid);
	mask = FIELD_GET(QSMMU_SMR_MASK, fwid);
	d->dev = dev;
	/*
	 * 4.19: gfx3d_user/gfx3d_secure default to stall-on-fault; only the
	 * GMU context banks asked for FAULT_MODEL_NO_STALL (kgsl_gmu.c).
	 */
	d->stall_on_fault = of_device_is_compatible(dev->of_node,
						   "qcom,smmu-kgsl-cb");
	dev_info(dev, "DIAG attach: sid=0x%x mask=0x%x", sid, mask);

	/*
	 * First attach is also the first time the register block is touched, so
	 * that the clock providers have had a chance to register (see
	 * qsmmu_hw_init()).
	 */
	ret = qsmmu_get_gdscs(qs);
	if (ret)
		return ret;
	ret = qsmmu_power_get(qs);
	if (ret) {
		dev_err(dev, "failed to enable SMMU vdd: %d\n", ret);
		return ret;
	}

	mutex_lock(&qs->lock);
	ret = qsmmu_hw_init(qs);
	if (ret) {
		mutex_unlock(&qs->lock);
		qsmmu_power_put(qs);
		return ret;
	}

	dev_info(dev, "DIAG attach: picking a context bank\n");
	cb = qsmmu_pick_cb(qs, sid, mask);
	if (cb < 0) {
		mutex_unlock(&qs->lock);
		qsmmu_power_put(qs);
		return -ENOSPC;
	}
	set_bit(cb, qs->cb_used);
	mutex_unlock(&qs->lock);

	d->pgtbl_cfg = (struct io_pgtable_cfg) {
		.pgsize_bitmap	= qs->pgsize_bitmap,
		.ias		= qs->ias,
		.oas		= qs->oas,
		.coherent_walk	= qs->coherent_walk,
		.tlb		= &qsmmu_flush_ops,
		.iommu_dev	= qs->dev,
	};

	dev_info(dev, "DIAG attach: cb=%d, allocating page tables\n", cb);
	ops = alloc_io_pgtable_ops(ARM_64_LPAE_S1, &d->pgtbl_cfg, d);
	if (!ops) {
		dev_err(dev, "failed to allocate LPAE page tables\n");
		ret = -ENOMEM;
		goto err_cb;
	}

	domain->pgsize_bitmap = d->pgtbl_cfg.pgsize_bitmap;
	domain->geometry.aperture_start = 0;
	domain->geometry.aperture_end = (1UL << d->pgtbl_cfg.ias) - 1;

	d->pgtbl_ops = ops;
	d->cbndx = cb;
	/* The firmware addresses context banks one-based; keep it that way so a
	 * later per-ASID invalidation matches what the stream table expects. */
	d->asid = cb + 1;

	dev_info(dev, "DIAG attach: programming CB%d\n", cb);
	qsmmu_cb_program(d, false);
	dev_info(dev, "DIAG attach: CB%d programmed\n", cb);

	{
		/*
		 * DIAG: the block wedges when qsmmu_route_sid() reads SMR at
		 * GR0 + 0x800, so walk the register map one word at a time
		 * with a marker before each access.  A bus that never answers
		 * only kills this thread, and every offset that answered
		 * before the wedge stays in the ring.
		 */
		static const u16 probe[] = {
			0x000, 0x004, 0x008, 0x00c, 0x010, 0x014, 0x018, 0x01c,
			0x020, 0x024, 0x028, 0x060, 0x064, 0x068, 0x06c, 0x070,
			0x074, 0x078, 0x07c, 0x7f8, 0x7fc,
			0x800, 0x804, 0x808, 0x80c,
			0xbf8, 0xbfc, 0xc00, 0xc04, 0xc08,
			0x1000, 0x1800, 0x2000, 0x8000,
		};
		unsigned int k;

		for (k = 0; k < ARRAY_SIZE(probe); k++) {
			dev_info(dev, "DIAG smmu scan: read 0x%03x\n", probe[k]);
			dev_info(dev, "DIAG smmu scan: 0x%03x = 0x%08x\n",
				 probe[k], qsmmu_gr0_read(qs, probe[k]));
		}
	}
	dev_info(dev, "DIAG attach: routing SID 0x%x\n", sid);
	ret = qsmmu_route_sid(qs, sid, mask, cb);
	dev_info(dev, "DIAG attach: route returned %d\n", ret);
	if (ret) {
		dev_err(dev, "failed to route SID 0x%x to CB%d\n", sid, cb);
		goto err_pgtbl;
	}

	qsmmu_cb_program(d, true);

	/*
	 * Vendor parity: 4.19 wrote the DT "qcom,actlr" value into the CB
	 * ACTLR (qsmmuv500_init_cb()) and flushed the context bank after it,
	 * "to ensure there are no cache entries with stale state".  The kona
	 * GPU SMMU wants 0x32B for every GFX stream.
	 */
	{
		u32 actlr = qsmmu_actlr_for(qs, sid, mask);

		if (actlr) {
			qsmmu_cb_write(qs, cb, QSMMU_CB_ACTLR, actlr);
			qsmmu_tlb_inv_all(d);
			dev_info(dev, "DIAG actlr: SID 0x%x mask 0x%x CB%d ACTLR=0x%03x (read 0x%08x)\n",
				 sid, mask, cb, actlr,
				 readl_relaxed(qsmmu_cb(qs, cb) +
					       QSMMU_CB_ACTLR));
		} else {
			dev_info(dev, "DIAG actlr: SID 0x%x mask 0x%x no DT entry\n",
				 sid, mask);
		}
	}

	dev_info(dev, "attached SID 0x%x mask 0x%x to CB%d (asid %u)\n",
		 sid, mask, cb, d->asid);
	mutex_lock(&qs->lock);
	qs->domains[cb] = d;
	mutex_unlock(&qs->lock);
	/* Drop the vote as soon as the registers are programmed, like the
	 * vendor driver does.  Keeping it held here meant gmu_disable_gdsc()
	 * could never collapse CX on slumber and spun in its 5 s timeout
	 * ("GMU CX gdsc off timeout"), after which the slumber->start HFI
	 * DCVS vote got no ACK.  The earlier attempt at dropping the vote
	 * was unbalanced because qsmmu_power_get() ran before the gdscs
	 * were resolved; qsmmu_attach_dev() now resolves them first. */
	qsmmu_power_put(qs);
	return 0;

err_pgtbl:
	free_io_pgtable_ops(d->pgtbl_ops);
	d->pgtbl_ops = NULL;
	d->cbndx = -1;
err_cb:
	mutex_lock(&qs->lock);
	clear_bit(cb, qs->cb_used);
	mutex_unlock(&qs->lock);
	qsmmu_power_put(qs);
	return ret;
}

static void qsmmu_detach_dev(struct iommu_domain *domain, struct device *dev)
{
	struct qsmmu_domain *d = to_qsmmu_domain(domain);

	if (d->cbndx < 0)
		return;

	if (qsmmu_power_get(d->qs))
		dev_warn(d->qs->dev, "detach: failed to enable vdd\n");
	qsmmu_cb_program(d, false);
	mutex_lock(&d->qs->lock);
	d->qs->domains[d->cbndx] = NULL;
	clear_bit(d->cbndx, d->qs->cb_used);
	mutex_unlock(&d->qs->lock);
	d->cbndx = -1;
	qsmmu_power_put(d->qs);
}

static int qsmmu_map_pages(struct iommu_domain *domain, unsigned long iova,
			   phys_addr_t paddr, size_t pgsize, size_t pgcount,
			   int prot, gfp_t gfp, size_t *mapped)
{
	struct qsmmu_domain *d = to_qsmmu_domain(domain);
	int ret;

	if (!d->pgtbl_ops)
		return -ENODEV;

	ret = qsmmu_power_get(d->qs);
	if (ret)
		return ret;
	ret = d->pgtbl_ops->map_pages(d->pgtbl_ops, iova, paddr, pgsize,
				      pgcount, prot, gfp, mapped);
	qsmmu_power_put(d->qs);
	return ret;
}

static size_t qsmmu_unmap_pages(struct iommu_domain *domain, unsigned long iova,
				size_t pgsize, size_t pgcount,
				struct iommu_iotlb_gather *gather)
{
	struct qsmmu_domain *d = to_qsmmu_domain(domain);
	size_t unmapped;
	int ret;

	if (!d->pgtbl_ops)
		return 0;

	ret = qsmmu_power_get(d->qs);
	if (ret)
		return 0;
	unmapped = d->pgtbl_ops->unmap_pages(d->pgtbl_ops, iova, pgsize, pgcount,
					     gather);
	qsmmu_power_put(d->qs);
	return unmapped;
}

static void qsmmu_flush_iotlb_all(struct iommu_domain *domain)
{
	struct qsmmu_domain *d = to_qsmmu_domain(domain);

	if (qsmmu_power_get(d->qs))
		dev_warn(d->qs->dev, "flush: failed to enable vdd\n");
	qsmmu_tlb_inv_all(d);
	qsmmu_power_put(d->qs);
}

static void qsmmu_iotlb_sync(struct iommu_domain *domain,
			     struct iommu_iotlb_gather *gather)
{
	struct qsmmu_domain *d = to_qsmmu_domain(domain);

	if (qsmmu_power_get(d->qs))
		dev_warn(d->qs->dev, "iotlb sync: failed to enable vdd\n");
	qsmmu_tlb_inv_all(d);
	qsmmu_power_put(d->qs);
}

static phys_addr_t qsmmu_iova_to_phys(struct iommu_domain *domain,
				      dma_addr_t iova)
{
	struct qsmmu_domain *d = to_qsmmu_domain(domain);

	if (!d->pgtbl_ops)
		return 0;

	return d->pgtbl_ops->iova_to_phys(d->pgtbl_ops, iova);
}

static void qsmmu_domain_free(struct iommu_domain *domain)
{
	struct qsmmu_domain *d = to_qsmmu_domain(domain);

	if (d->pgtbl_ops)
		free_io_pgtable_ops(d->pgtbl_ops);
	kfree(d);
}

static const struct iommu_domain_ops qsmmu_domain_ops = {
	.attach_dev	= qsmmu_attach_dev,
	.detach_dev	= qsmmu_detach_dev,
	.map_pages	= qsmmu_map_pages,
	.unmap_pages	= qsmmu_unmap_pages,
	.flush_iotlb_all = qsmmu_flush_iotlb_all,
	.iotlb_sync	= qsmmu_iotlb_sync,
	.iova_to_phys	= qsmmu_iova_to_phys,
	.free		= qsmmu_domain_free,
};

/* ------------------------------------------------------------------ */
/* iommu_ops                                                           */
/* ------------------------------------------------------------------ */

static struct iommu_domain *qsmmu_alloc_domain(unsigned int type)
{
	struct qsmmu_domain *d;

	/*
	 * Only unmanaged domains are supported.  Returning NULL for the DMA
	 * type keeps the core from installing a default domain: clients such
	 * as kgsl allocate and program their own, exactly like they did on
	 * 4.19, and an internally attached DMA domain would fight with them
	 * for the context bank.
	 */
	if (type != IOMMU_DOMAIN_UNMANAGED)
		return NULL;

	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return NULL;

	d->cbndx = -1;
	d->qs = qsmmu_singleton;
	d->domain.ops = &qsmmu_domain_ops;
	/* iommu_domain_alloc() sets this; __iommu_map() requires the flag. */
	d->domain.type = type;
	if (d->qs)
		d->domain.pgsize_bitmap = d->qs->pgsize_bitmap;

	return &d->domain;
}

/*
 * For clients that know they need this provider (the GPS/GMU context banks on
 * the GPU SMMU): platform_bus_type.iommu_ops belongs to apps_smmu, so the
 * generic iommu_domain_alloc(&platform_bus_type) call cannot reach us any
 * more.  Exported for drivers/gpu/msm/kgsl_gmu.c.
 */
struct iommu_domain *qsmmu_domain_alloc(unsigned int type)
{
	return qsmmu_alloc_domain(type);
}
EXPORT_SYMBOL_GPL(qsmmu_domain_alloc);

/**
 * qsmmu_domain_cb_base() - architected CB register block of a domain
 * @domain: domain returned by qsmmu_domain_alloc()
 *
 * Returns the virtual address of the context bank registers (SCTLR, TTBR0,
 * FSR, FAR, ...) that qsmmuv500 assigned to this domain, or NULL when the
 * domain is not attached.  kgsl uses it to set its per-context regbase so
 * kgsl_iommu_fault_handler() can read the CB state in S1 mode (4.19 got the
 * same information from DOMAIN_ATTR_CONTEXT_BANK).
 */
void __iomem *qsmmu_domain_cb_base(struct iommu_domain *domain)
{
	struct qsmmu_domain *d;

	if (!domain || domain->ops != &qsmmu_domain_ops)
		return NULL;

	d = to_qsmmu_domain(domain);
	if (d->cbndx < 0 || !d->qs)
		return NULL;

	return qsmmu_cb(d->qs, d->cbndx);
}
EXPORT_SYMBOL_GPL(qsmmu_domain_cb_base);

static struct iommu_device *qsmmu_probe_device(struct device *dev)
{
	struct iommu_fwspec *fwspec = dev_iommu_fwspec_get(dev);
	struct qsmmu_device *qs = qsmmu_singleton;

	if (!qs || !fwspec || fwspec->ops != qsmmu_ops_ptr())
		return ERR_PTR(-ENODEV);

	if (WARN_ON_ONCE(dev_iommu_priv_get(dev)))
		return ERR_PTR(-EBUSY);

	return &qs->iommu;
}

static void qsmmu_release_device(struct device *dev)
{
}

static struct iommu_group *qsmmu_device_group(struct device *dev)
{
	return iommu_group_alloc();
}

static int qsmmu_of_xlate(struct device *dev, struct of_phandle_args *args)
{
	u32 fwid = 0;

	if (args->args_count > 0)
		fwid |= FIELD_PREP(QSMMU_SMR_ID, args->args[0]);
	if (args->args_count > 1)
		fwid |= FIELD_PREP(QSMMU_SMR_MASK, args->args[1]);

	return iommu_fwspec_add_ids(dev, &fwid, 1);
}

static bool qsmmu_capable(struct device *dev, enum iommu_cap cap)
{
	return false;
}

static const struct iommu_ops qsmmu_iommu_ops = {
	.capable		= qsmmu_capable,
	.domain_alloc		= qsmmu_alloc_domain,
	.probe_device		= qsmmu_probe_device,
	.release_device		= qsmmu_release_device,
	.device_group		= qsmmu_device_group,
	.of_xlate		= qsmmu_of_xlate,
	.pgsize_bitmap		= SZ_4K | SZ_2M | SZ_1G,
	.owner			= THIS_MODULE,
};

/* ------------------------------------------------------------------ */
/* Probe                                                               */
/* ------------------------------------------------------------------ */

static const struct iommu_ops *qsmmu_ops_ptr(void)
{
	return &qsmmu_iommu_ops;
}

static unsigned int qsmmu_id_size_to_bits(unsigned int size)
{
	switch (size) {
	case 0:
		return 32;
	case 1:
		return 36;
	case 2:
		return 40;
	case 3:
		return 42;
	case 4:
		return 44;
	case 5:
		return 48;
	default:
		return 32;
	}
}

/*
 * Resolve the "vdd" supply before the first power_get().  This used to live
 * inside qsmmu_hw_init(), i.e. after attach had already called
 * qsmmu_power_get() while num_gdscs was still zero: that first call did
 * nothing, gpu_cx_gdsc really powered up only in the second attach, and the
 * bypass CB4 + gmu_user CB0 registers written before it read back reset
 * (md_g49_5439d6a82a55_opt2e000440: only CB1, programmed after gdsc_enable,
 * kept ACTLR=0x32b; CB0/CB4 stayed 0x3).  Discover the regulators up front
 * so the CX vote is really held before any CB register is touched.
 */
static int qsmmu_get_gdscs(struct qsmmu_device *qs)
{
	const char *cname;
	struct property *prop;
	int n, i = 0, ret;

	if (qs->gdscs)
		return 0;
	n = of_property_count_strings(qs->dev->of_node, "qcom,regulator-names");
	if (n <= 0 || n > 8)
		return 0;

	qs->gdscs = devm_kcalloc(qs->dev, n, sizeof(*qs->gdscs), GFP_KERNEL);
	if (!qs->gdscs)
		return -ENOMEM;
	of_property_for_each_string(qs->dev->of_node, "qcom,regulator-names",
				     prop, cname)
		qs->gdscs[i++].supply = cname;
	ret = devm_regulator_bulk_get(qs->dev, n, qs->gdscs);
	if (ret) {
		dev_warn(qs->dev, "cannot get SMMU regulators: %d\n", ret);
		qs->gdscs = NULL;
		return 0;
	}
	qs->num_gdscs = n;
	return 0;
}

/*
 * The vdd supply (gpu_cx_gdsc) is the CX power domain the GMU also votes on.
 * Vendor 4.19 arm-smmu enables its regulators around every register access
 * and drops the vote afterwards (arm_smmu_power_on()/arm_smmu_power_off() plus
 * regulator_disable_deferred(); kgsl-smmu sets no defer delay) so the domain
 * can collapse when the GMU stops.  This driver used to enable vdd once in
 * qsmmu_hw_init() and keep the vote for the lifetime of the device.  Then
 * gmu_enable_gdsc() saw enabled_before=1 on every start, gmu_stop()'s
 * gmu_disable_gdsc() sat in its 5 s CX_GDSC_TIMEOUT (md_g49_9bd7ceffc6d0:
 * "GMU CX gdsc off timeout" at 20.37 s, then the slumber->start HFI DCVS vote
 * 0xc0041e timed out), and the GPU faulted.  Hold the vote only while a
 * register access is in flight, like the vendor driver does.
 *
 * Callers must be allowed to sleep; map/unmap/flush ops in this driver are
 * reached from process context (kgsl domain ops), same as vendor's slow path.
 */

static int qsmmu_power_get(struct qsmmu_device *qs)
{
	if (!qs->num_gdscs)
		return 0;
	return regulator_bulk_enable(qs->num_gdscs, qs->gdscs);
}

static void qsmmu_power_put(struct qsmmu_device *qs)
{
	if (qs->num_gdscs)
		regulator_bulk_disable(qs->num_gdscs, qs->gdscs);
}

/**
 * qsmmu_hw_init() - bring the register interface up, once
 *
 * Deliberately *not* done in probe: the GPUCC/GCC clock providers are
 * registered at device_initcall time, i.e. after this driver's
 * subsys_initcall, and a -EPROBE_DEFER there would be retried at
 * late_initcall - long after kgsl has already given up on the IOMMU and
 * fallen back to nommu.  Doing it on first attach keeps the boot path free of
 * any SMMU register access at all and still runs with the clock providers up.
 *
 * Called with qs->lock held.
 */
static int qsmmu_hw_init(struct qsmmu_device *qs)
{
	struct resource *res;
	u32 id;
	int ret;

	if (qs->hw_ready)
		return 0;

	/*
	 * The SMMU's TCU half -- SMR/S2CR and the context banks -- lives in the
	 * GPU's CX power domain; qsmmu_attach_dev() resolves the regulators and
	 * takes the vdd vote before calling this, so CX is already on here.
	 */
	/* The caller holds the vdd vote via qsmmu_power_get(). */
	if (qs->num_gdscs)
		dev_info(qs->dev, "DIAG pwr: %s is_enabled=%d\n",
			 qs->gdscs[0].supply,
			 regulator_is_enabled(qs->gdscs[0].consumer));

	if (!qs->clks) {
		ret = clk_bulk_get_all(qs->dev, &qs->clks);
		if (ret < 0) {
			dev_warn(qs->dev, "no clocks: %d, continuing\n", ret);
			qs->num_clks = 0;
			qs->clks = NULL;
			goto no_clocks;
		}
		qs->num_clks = ret;
	}

	/*
	 * DIAG: enable the clocks one at a time and name the one that fails.
	 * clk_bulk_prepare_enable() stops at the first error and only reports
	 * the errno -- md_g49_4e58a67e18be_opt0450 showed "-16, continuing"
	 * with a "status stuck at 'off'" warning right before it, and the
	 * attach wedged not long after, so which clock it is matters.
	 */
	if (qs->num_clks) {
		int i;
		int failed = 0;

		for (i = 0; i < qs->num_clks; i++) {
			ret = clk_prepare_enable(qs->clks[i].clk);
			dev_info(qs->dev, "DIAG clk[%d] %s: %d\n", i,
				 qs->clks[i].id ? qs->clks[i].id : "?",
				 ret);
			if (ret)
				failed++;
		}
		if (failed) {
			/*
			 * Never program the SMR/CB banks on a partially clocked
			 * TCU: that left gcc_gpu_memnoc_gfx and
			 * gcc_gpu_snoc_dvm_gfx off while the GPU used the SMMU,
			 * producing RBBM_STATUS3.SMMU_STALLED_ON_FAULT with
			 * GFSR=0 at ctx2 ts 4160.  Keep the handles and fail
			 * the attach so the caller can fall back cleanly.
			 */
			dev_err(qs->dev,
				 "failed to enable clocks: %d of %d\n",
				 failed, qs->num_clks);
			return ret ? ret : -EBUSY;
		}
	}

no_clocks:

	res = platform_get_resource_byname(to_platform_device(qs->dev),
					  IORESOURCE_MEM, "base");
	if (!res)
		res = platform_get_resource(to_platform_device(qs->dev),
					    IORESOURCE_MEM, 0);
	if (!res)
		return -ENODEV;

	/* Identify the instance */
	id = qsmmu_gr0_read(qs, QSMMU_GR0_ID1);
	/*
	 * All-zero or all-ones means the register block did not answer (clock
	 * or power domain down); refusing to continue is far better than
	 * programming a context bank on a guess.
	 */
	if (id == 0 || id == 0xffffffffU) {
		dev_err(qs->dev,
			"ID1 reads as 0x%08x, SMMU register block not responding\n",
			id);
		return -ENODEV;
	}

	qs->pgshift = (id & QSMMU_ID1_PAGESIZE) ? 16 : 12;
	/* Number of pages (of pgshift) in the GR0+GR1 region */
	qs->numpages = 1U << (((id & QSMMU_ID1_NUMPAGENDXB) >> 28) + 1);

	/* Bound the context bank count by what actually fits in the region */
	{
		unsigned int region_pages = resource_size(res) >> qs->pgshift;
		unsigned int region_cb = region_pages > qs->numpages ?
			region_pages - qs->numpages : 0;

		qs->num_cb = min_t(unsigned int,
				   FIELD_GET(QSMMU_ID1_NUMCB, id) + 1,
				   QSMMU_MAX_CBS);
		qs->num_cb = min_t(unsigned int, qs->num_cb, region_cb);
	}

	if (!qs->num_cb) {
		dev_err(qs->dev, "no context banks in the mapped region\n");
		return -ENODEV;
	}

	id = qsmmu_gr0_read(qs, QSMMU_GR0_ID2);
	/* Three level tables (qcom,use-3-lvl-tables) cap the IAS at 39 bits. */
	qs->ias = min(qsmmu_id_size_to_bits(FIELD_GET(QSMMU_ID2_UBS, id)), 39U);
	qs->oas = min(qsmmu_id_size_to_bits(FIELD_GET(QSMMU_ID2_OAS, id)), 40U);

	id = qsmmu_gr0_read(qs, QSMMU_GR0_ID0);
	qs->num_smr = FIELD_GET(QSMMU_ID0_NUMSMRG, id);

	qs->pgsize_bitmap = SZ_4K | SZ_2M | SZ_1G;

	/*
	 * Page table memory is handed to the SMMU through the DMA API, so the
	 * walker must be able to reach every page the allocator can return.
	 * If the mask cannot be raised above 32 bits, fall back to assuming a
	 * coherent walker instead of letting swiotlb bounce page tables (a
	 * bounced page table is silently wrong, a shared one merely slow).
	 */
	qs->coherent_walk = false;
	if (dma_set_mask_and_coherent(qs->dev, DMA_BIT_MASK(qs->oas))) {
		dev_warn(qs->dev,
			 "cannot set %u-bit DMA mask for the table walker, assuming a coherent walk\n",
			 qs->oas);
		qs->coherent_walk = true;
	}

	qsmmu_read_stream_table(qs);

	/*
	 * sCR0 is read only - never write it, the bootloader owns it.  It is
	 * worth reporting though: CLIENTPD set means no client transaction
	 * reaches this SMMU at all, and USFCFG set means unmatched streams are
	 * aborted instead of bypassed, which is the difference between "the
	 * GMU faults" and "the GMU sees stale data".
	 */
	id = qsmmu_gr0_read(qs, QSMMU_GR0_sCR0);
	dev_info(qs->dev, "sCR0 = 0x%08x (CLIENTPD=%u USFCFG=%u)\n", id,
		 !!(id & QSMMU_sCR0_CLIENTPD), !!(id & QSMMU_sCR0_USFCFG));
	if (id & QSMMU_sCR0_CLIENTPD)
		dev_warn(qs->dev,
			 "sCR0.CLIENTPD is set: client access is disabled by the bootloader, no mapping can take effect\n");

	dev_info(qs->dev,
		 "qsmmu-v500 at %pa: %u CBs, %u SMRs, %d SIDs inherited, %u-bit VA, %u-bit PA, coherent walk %d\n",
		 &qs->ioaddr, qs->num_cb, qs->num_smr, qs->num_sids,
		 qs->ias, qs->oas, qs->coherent_walk);

	/*
	 * opt bit 29: the GPU's gfx3d_user (SID 0 mask 0x401) and gfx3d_secure
	 * (SID 2 mask 0x400) streams have no page table (kgsl runs nommu), so
	 * route them through a dedicated pass-through context bank.  Done after
	 * read_stream_table() so the firmware handoff snapshot stays untouched,
	 * and before the GMU attach below picks its SMR slots (which allocates
	 * CBs from the bottom, so reserve this one from the top).
	 */
	/*
	 * opt bit 16: the GPU now attaches its own domain to gfx3d_user, so
	 * the pre-routed pass-through/identity CB is not used; skip it to
	 * keep one more context bank free for the real mapping.
	 */
	if (ALIOTH_OPT(ALIOTH_OPT_SMMU_GPU_BYPASS) &&
			!ALIOTH_OPT(ALIOTH_OPT_GPU_IOMMU)) {
		int bcb = -1, b0 = -ENOSPC, b2 = -ENOSPC;
		bool identity = ALIOTH_OPT(ALIOTH_OPT_KGSL_NO_SLUMBER);
		unsigned int i;

		/*
		 * Skip the last CB: CB5 on this SMMU is protected by HYP and
		 * its first write wedges the caller (measured back when
		 * pick_cb still used the SID number as a CB index).
		 */
		for (i = qs->num_cb; i-- > 0; ) {
			if (i == qs->num_cb - 1)
				continue;
			if (!test_bit(i, qs->cb_used)) {
				bcb = i;
				break;
			}
		}
		if (bcb >= 0) {
			u32 bactlr = qsmmu_actlr_for(qs, 0x0, 0x401);

			if (!bactlr)
				bactlr = qsmmu_actlr_for(qs, 0x2, 0x400);

			set_bit(bcb, qs->cb_used);
			/*
			 * bit22 (known-inert NO_SLUMBER) selects the identity S1
			 * CB over the bypass CB.  If the identity CB cannot be
			 * built, fall back to bypass routing: leaving SID0/SID2
			 * unmatched aborts every GPU transaction (sCR0.USFCFG=1),
			 * which wedged the machine in the 22ec12280 AEC slot
			 * before any GPU fault could be reported.
			 */
			if (identity && !qsmmu_setup_identity_cb(qs, bcb)) {
				dev_info(qs->dev,
					 "DIAG gpu identity mode: cb=%d\n", bcb);
			} else {
				if (identity)
					dev_err(qs->dev,
						"DIAG gpu identity: setup failed on CB%d, falling back to bypass\n",
						bcb);

				qsmmu_setup_bypass_cb(qs, bcb);
				if (bactlr) {
					qsmmu_cb_write(qs, bcb, QSMMU_CB_ACTLR, bactlr);
					qsmmu_gr0_write(qs, QSMMU_GR0_TLBIALLNSNH, 0);
					qsmmu_tlb_sync_global(qs);
					dev_info(qs->dev,
						 "DIAG actlr: bypass CB%d ACTLR=0x%03x (read 0x%08x)\n",
						 bcb, bactlr,
						 readl_relaxed(qsmmu_cb(qs, bcb) +
							       QSMMU_CB_ACTLR));
				}
				b0 = qsmmu_route_sid_bypass(qs, 0x0, 0x401, bcb);
				b2 = qsmmu_route_sid_bypass(qs, 0x2, 0x400, bcb);
				dev_info(qs->dev,
					 "DIAG gpu bypass: cb=%d SID0 ret=%d SID2 ret=%d\n",
					 bcb, b0, b2);
			}
		} else {
			dev_err(qs->dev, "gpu bypass: no free context bank\n");
		}
	}

	qs->hw_ready = true;
	return 0;
}

static int qsmmu_parse_actlr(struct qsmmu_device *qs)
{
	struct device *dev = qs->dev;
	const __be32 *cell;
	int len, i;

	cell = of_get_property(dev->of_node, "qcom,actlr", NULL);
	if (!cell)
		return 0;

	len = of_property_count_elems_of_size(dev->of_node, "qcom,actlr",
					      sizeof(u32) * 3);
	if (len <= 0)
		return 0;
	if (len > QSMMU_MAX_ACTLR)
		len = QSMMU_MAX_ACTLR;

	for (i = 0; i < len; i++) {
		qs->actlrs[i].sid = of_read_number(cell++, 1);
		qs->actlrs[i].mask = of_read_number(cell++, 1);
		qs->actlrs[i].actlr = of_read_number(cell++, 1);
	}
	qs->num_actlrs = len;

	dev_info(dev, "DT actlr: %d stream setting(s), value 0x%03x\n",
		 qs->num_actlrs, qs->actlrs[0].actlr);
	return 0;
}

/**
 * qsmmu_report_cb_fault() - report a latched CB fault to the domain client
 *
 * 6.1 has no context-fault IRQ (4.19 used arm-smmu's per-CB interrupt).
 * The kgsl dispatcher calls qsmmu_diag_stall() on its hang path, so that is
 * where a latched CB FSR is turned into the same report_iommu_fault() call
 * 4.19's arm_smmu_context_fault() made.  kgsl_iommu_fault_handler() then
 * decides (per its pagefault policy) whether to set ADRENO_IOMMU_PAGE_FAULT
 * and schedule the normal recovery.
 */
static void qsmmu_report_cb_fault(struct qsmmu_device *qs, int cb,
				  struct qsmmu_domain *d)
{
	u32 fsr, fsynr0;
	u64 far;
	int flags, ret;

	fsr = qsmmu_cb_read(qs, cb, QSMMU_CB_FSR);
	if (!(fsr & QSMMU_FSR_FAULT))
		return;

	fsynr0 = qsmmu_cb_read(qs, cb, QSMMU_CB_FSYNR0);
	far = readq_relaxed(qsmmu_cb(qs, cb) + QSMMU_CB_FAR);
	flags = (fsynr0 & QSMMU_FSYNR0_WNR) ?
		IOMMU_FAULT_WRITE : IOMMU_FAULT_READ;

	dev_err_ratelimited(qs->dev,
		"CB%d context fault: fsr=0x%08x fsynr0=0x%08x far=0x%016llx\n",
		cb, fsr, fsynr0, far);

	ret = report_iommu_fault(&d->domain, d->dev, far, flags);
	if (ret == -EBUSY) {
		/*
		 * The client took ownership: it disabled CFIE and will clear
		 * FSR and write RESUME from its recovery path, like 4.19's
		 * arm-smmu did when the handler returned -EBUSY.
		 */
		return;
	}

	/*
	 * Nobody took ownership (no handler, or the client only logged the
	 * fault).  Clear the fault and terminate a stalled transaction so
	 * the SMMU does not stay wedged; same sequence as the 4.19 handler.
	 */
	qsmmu_cb_write(qs, cb, QSMMU_CB_FSR, fsr);
	wmb();
	if (fsr & QSMMU_FSR_SS)
		qsmmu_cb_write(qs, cb, QSMMU_CB_RESUME, 1);
}

static void qsmmu_report_faults(struct qsmmu_device *qs)
{
	struct qsmmu_domain *domains[QSMMU_MAX_CBS];
	unsigned int i, n = qs->num_cb;

	if (n > QSMMU_MAX_CBS)
		n = QSMMU_MAX_CBS;

	/*
	 * Snapshot the attached domains under the lock; the report call may
	 * take the client's mutexes, so it must not run under qs->lock.
	 */
	mutex_lock(&qs->lock);
	for (i = 0; i < n; i++)
		domains[i] = qs->domains[i];
	mutex_unlock(&qs->lock);

	for (i = 0; i < n; i++)
		if (domains[i])
			qsmmu_report_cb_fault(qs, i, domains[i]);
}

/**
 * qsmmu_diag_stall() - SMMU state dump for the render-stall path
 *
 * Called from dispatcher_do_fault() when RBBM_STATUS3 says
 * SMMU_STALLED_ON_FAULT but no pagefault was latched.  Prints the three
 * TCU status registers 4.19 printed on
 * "SMMUV2 may be deadlocked" (which TBUs are powered / acked the last
 * sync+invalidate / whether a TCU sync or invalidation is still in
 * progress), the full stream table, and the SCTLR/ACTLR/FSR of the
 * context banks in use.  CB5 is HYP-protected and is never touched.
 * A latched CB fault is then reported through report_iommu_fault() so
 * the kgsl fault handler (and its recovery) runs in S1 mode.
 */
void qsmmu_diag_stall(void)
{
	struct qsmmu_device *qs = READ_ONCE(qsmmu_singleton);
	unsigned int i;

	if (!qs || !READ_ONCE(qs->hw_ready))
		return;

	if (qsmmu_power_get(qs)) {
		dev_err(qs->dev, "DIAG stall: vdd enable failed\n");
		return;
	}

	dev_err(qs->dev,
		"DIAG stall: tbu_pwr=0x%08x sync_inv_ack=0x%08x tcu_progress=0x%08x sGFSR=0x%08x\n",
		readl_relaxed(qsmmu_gr0(qs) + QSMMU_TBU_PWR_STATUS),
		readl_relaxed(qsmmu_gr0(qs) + QSMMU_STATS_SYNC_INV_TBU_ACK),
		readl_relaxed(qsmmu_gr0(qs) + QSMMU_MMU2QSS_SAFE_WAIT_CNTR),
		qsmmu_gr0_read(qs, QSMMU_GR0_sGFSR));

	for (i = 0; i < qs->num_smr; i++)
		dev_err(qs->dev, "DIAG stall: SMR[%u]=0x%08x S2CR[%u]=0x%08x\n",
			i, qsmmu_gr0_read(qs, QSMMU_GR0_SMR(i)),
			i, qsmmu_gr0_read(qs, QSMMU_GR0_S2CR(i)));

	for (i = 0; i < qs->num_cb; i++) {
		if (!test_bit(i, qs->cb_used))
			continue;
		dev_err(qs->dev,
			"DIAG stall: CB%u SCTLR=0x%08x ACTLR=0x%08x FSR=0x%08x\n",
			i,
			readl_relaxed(qsmmu_cb(qs, i) + QSMMU_CB_SCTLR),
			readl_relaxed(qsmmu_cb(qs, i) + QSMMU_CB_ACTLR),
			readl_relaxed(qsmmu_cb(qs, i) + QSMMU_CB_FSR));
	}

	qsmmu_report_faults(qs);

	qsmmu_power_put(qs);
}
EXPORT_SYMBOL_GPL(qsmmu_diag_stall);

static int qsmmu_probe(struct platform_device *pdev)
{
	struct qsmmu_device *qs;
	struct resource *res;
	int ret;

	if (qsmmu_singleton)
		return -EBUSY;

	qs = devm_kzalloc(&pdev->dev, sizeof(*qs), GFP_KERNEL);
	if (!qs)
		return -ENOMEM;

	qs->dev = &pdev->dev;
	mutex_init(&qs->lock);

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "base");
	if (!res)
		res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -ENODEV;

	qs->base = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(qs->base))
		return PTR_ERR(qs->base);
	qs->ioaddr = res->start;

	/*
	 * Register as early as possible so that of_iommu_configure() finds the
	 * provider when the GMU child devices are created, but do not touch a
	 * single SMMU register here - that happens in qsmmu_hw_init() on the
	 * first attach (see its comment).
	 */
	qs->pgsize_bitmap = SZ_4K | SZ_2M | SZ_1G;
	qs->ias = 39;
	qs->oas = 40;

	ret = qsmmu_parse_actlr(qs);
	if (ret)
		return ret;

	ret = iommu_device_sysfs_add(&qs->iommu, &pdev->dev, NULL,
				     "qsmmu-v500.%pa", &qs->ioaddr);
	if (ret)
		return ret;

	qsmmu_singleton = qs;

	/*
	 * Secondary registration: this provider is matched per device through
	 * the "iommus" phandle (iommu_ops_from_fwnode), while apps_smmu owns
	 * the bus-wide iommu_ops.  Registering as the bus default here used to
	 * make arm-smmu fail with -EBUSY.
	 */
	ret = iommu_device_register_secondary(&qs->iommu, &qsmmu_iommu_ops,
					      &pdev->dev);
	if (ret) {
		dev_err(&pdev->dev, "failed to register iommu: %d\n", ret);
		qsmmu_singleton = NULL;
		iommu_device_sysfs_remove(&qs->iommu);
		return ret;
	}

	platform_set_drvdata(pdev, qs);
	dev_info(&pdev->dev, "qsmmu-v500 registered\n");

	return 0;
}

static int qsmmu_remove(struct platform_device *pdev)
{
	struct qsmmu_device *qs = platform_get_drvdata(pdev);

	iommu_device_unregister(&qs->iommu);
	iommu_device_sysfs_remove(&qs->iommu);
	if (qs->num_clks)
		clk_bulk_disable_unprepare(qs->num_clks, qs->clks);
	if (qsmmu_singleton == qs)
		qsmmu_singleton = NULL;

	return 0;
}

static const struct of_device_id qsmmu_of_match[] = {
	{ .compatible = "qcom,qsmmu-v500" },
	{ }
};
MODULE_DEVICE_TABLE(of, qsmmu_of_match);

static struct platform_driver qsmmu_driver = {
	.probe		= qsmmu_probe,
	.remove		= qsmmu_remove,
	.driver		= {
		.name	= "qcom-qsmmuv500",
		.of_match_table = qsmmu_of_match,
		.suppress_bind_attrs = true,
	},
};

/*
 * subsys_initcall so the provider exists before any GPU/GMU platform device
 * is probed; of_iommu_configure() defers clients whose provider is missing,
 * but kgsl ignores that return value and would then fail to allocate a domain.
 */
static int __init qsmmu_init(void)
{
	return platform_driver_register(&qsmmu_driver);
}
subsys_initcall(qsmmu_init);

static void __exit qsmmu_exit(void)
{
	platform_driver_unregister(&qsmmu_driver);
}
module_exit(qsmmu_exit);

MODULE_DESCRIPTION("Qualcomm QSMMU-v500 (skip-init) IOMMU driver");
MODULE_LICENSE("GPL v2");
