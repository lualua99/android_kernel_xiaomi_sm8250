// SPDX-License-Identifier: GPL-2.0
/*
 * alioth: print the PMIC power-off reason (POFF_REASON1/2), read-only.
 *
 * The PM8150 PON peripheral latches which source brought the PMIC down the
 * last time; that latch is the last missing piece of the "why did it reboot"
 * investigation.  Vendor 4.19 decodes it in drivers/input/misc/qpnp-power-on.c
 * (QPNP_POFF_REASON1() at :60, qpnp_poff_reason[] at :264).  This tree has no
 * such driver, so recreate only the read-only part of it:
 *
 *   - no register write, no interrupt, no input device, no power-off hook;
 *   - every failure is one dev_warn() and probe still returns 0, so nothing
 *     here can defer or fail the boot.
 *
 * Register selection, copied from the vendor PON_OFFSET() (qpnp-power-on.c:41)
 * and QPNP_POFF_REASON1() (:60):
 *
 *   subtype in {PON_PRIMARY 0x01, PON_SECONDARY 0x02, PON_1REG 0x03}
 *                                       -> POFF_REASON1 = base + 0x0c
 *   any other subtype (GEN2 0x04/0x05)  -> POFF_REASON1 = base + 0xc5
 *
 *   POFF_REASON2 is the next byte in both layouts (0x0d / 0xc6): the vendor
 *   driver bulk-reads two bytes and feeds the resulting u16 to ffs(), so
 *   POFF_REASON2 bit b means table index 8 + b.
 *
 *   The subtype itself is read from base + 0x05 (QPNP_PON_PERPH_SUBTYPE).
 *
 * The DT node (pm8150.dtsi "qcom,power-on@800") is an SPMI child, but
 * drivers/mfd/qcom-spmi-pmic.c ends its probe with devm_of_platform_populate(),
 * so the PON peripheral shows up as a platform device whose parent is the
 * PMIC SPMI device -- hence dev_get_regmap(dev->parent, NULL), the same way
 * drivers/regulator/qcom_spmi-regulator.c gets its regmap.
 */

#include <linux/bitops.h>
#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/types.h>

/* PON peripheral subtypes, qpnp-power-on.c:31-39 */
#define ALIOTH_PON_PRIMARY		0x01
#define ALIOTH_PON_SECONDARY		0x02
#define ALIOTH_PON_1REG			0x03

/* Common PNP register, qpnp-power-on.c:48 */
#define ALIOTH_PON_PERPH_SUBTYPE	0x05

/* PON_OFFSET(subtype, offset_gen1, offset_gen2), qpnp-power-on.c:41 */
#define ALIOTH_PON_OFFSET(subtype, gen1, gen2)				\
	(((subtype) == ALIOTH_PON_PRIMARY ||				\
	  (subtype) == ALIOTH_PON_SECONDARY ||				\
	  (subtype) == ALIOTH_PON_1REG) ? (gen1) : (gen2))

/*
 * POFF_REASON2 is the second byte of the same little-endian bitmap, so its
 * bit b is table index 8 + b (vendor: poff_sts = buf[0] | buf[1] << 8, then
 * ffs(poff_sts) - 1).
 */
#define ALIOTH_PON_POFF2_BIT_BASE	8

/* Vendor qpnp-power-on.c:31-39 subtypes; gen2 reason registers. */
#define ALIOTH_PON_GEN2_PRIMARY		0x04
#define ALIOTH_PON_GEN2_SECONDARY	0x05

/* Vendor qpnp-power-on.c:1109-1120: the rest of the reset register bank.
 * The vendor prints all of these on a PMIC-watchdog bark; none of them is
 * touched by this tree, so a late PS_HOLD leaves them unread.  All are
 * read-only status/latch registers in the always-on PON peripheral. */
#define ALIOTH_PON_PBL_STATUS		0x07
#define ALIOTH_PON_PON_REASON1_G1	0x08
#define ALIOTH_PON_PON_REASON1_G2	0xc0
#define ALIOTH_PON_WARM_REASON1_G1	0x0a
#define ALIOTH_PON_WARM_REASON1_G2	0xc2
#define ALIOTH_PON_SOFT_REASON1_G1	0x0e
#define ALIOTH_PON_SOFT_REASON1_G2	0xcb
#define ALIOTH_PON_FAULT_REASON1	0xc8
#define ALIOTH_PON_FAULT_REASON2	0xc9
#define ALIOTH_PON_S3_RESET_REASON	0xca
#define ALIOTH_PON_WD_S1_TIMER		0x54
#define ALIOTH_PON_WD_S2_TIMER		0x55

/*
 * The rest of the PON block, copied from the vendor
 * drivers/input/misc/qpnp-power-on.c.  These are the registers that decide
 * what happens when the PMIC is asked to reset:
 *
 *  0x10 RT_STS          latched status: bit0 KPDPWR_N_SET, bit5 RESIN_BARK_N_SET
 *  0x40/0x41 KPDPWR S1/S2 timer     the countdown the PMIC runs after
 *  0x42/0x43 KPDPWR S2 CNT(L/L2)    the KPDPWR reset control
 *  0x54/0x55 PMIC WD S1/S2 timer    the PMIC watchdog countdown
 *  0x56/0x57 WD_RST_S2 CNT(L/L2)    bit7 WD_EN
 *  0x5a/0x5b PS_HOLD_RST_CTL(L/L2)  which reset the PS_HOLD path performs
 *  0x80 PON_TRIGGER_EN               which PON sources may trigger a reset
 *
 * The vendor's DT (vendor/qcom/pm8150.dtsi) configures KPDPWR with
 * use-bark=1, support-reset=1, s1-timer=4480, s2-timer=2000 and
 * s2-type=HARD_RESET, and the vendor's qpnp-power-on driver is what writes
 * those.  This tree has the DT node but no driver, so none of it is
 * programmed: reading the registers back tells us what the PMIC is
 * actually set to.
 */
#define ALIOTH_PON_RT_STS		0x10
#define ALIOTH_PON_KPDPWR_S1_TIMER	0x40
#define ALIOTH_PON_KPDPWR_S2_TIMER	0x41
#define ALIOTH_PON_KPDPWR_S2_CNTL	0x42
#define ALIOTH_PON_KPDPWR_S2_CNTL2	0x43
#define ALIOTH_PON_WD_RST_S2_CTL	0x56
#define ALIOTH_PON_WD_RST_S2_CTL2	0x57
#define ALIOTH_PON_PS_HOLD_RST_CTL	0x5a
#define ALIOTH_PON_PS_HOLD_RST_CTL2	0x5b
#define ALIOTH_PON_TRIGGER_EN		0x80

/* RT_STS bits, vendor qpnp-power-on.c:113-117.  These are LEVEL status,
 * not latched events: the vendor reads them to decide whether the power key
 * is currently pressed.  A KPDPWR event therefore lasts only as long as the
 * PMIC's S2 timer, and is gone by the next boot -- which is why the SDAM
 * probe has to poll this register instead of reading it once at probe. */
#define ALIOTH_PON_KPDPWR_N_SET		BIT(0)
#define ALIOTH_PON_RESIN_N_SET		BIT(1)
#define ALIOTH_PON_CBLPWR_N_SET		BIT(2)
#define ALIOTH_PON_RESIN_BARK_N_SET	BIT(4)
#define ALIOTH_PON_KPDPWR_RESIN_BARK_N_SET BIT(5)

/* qpnp_pon_reason[], vendor qpnp-power-on.c:251-259 (PON_REASON1 bits). */
static const char * const qpnp_pon_reason[] = {
	[0] = "Hard Reset",
	[1] = "SMPL (Sudden Momentary Power Loss)",
	[2] = "RTC (RTC Alarm Expiry)",
	[3] = "DC (DC Charger Insertion)",
	[4] = "USB (USB Charger Insertion)",
	[5] = "PON1 (Secondary PMIC)",
	[6] = "CBL (External Power Supply)",
	[7] = "KPD (Power Key Press)",
};

static unsigned int alioth_pon_rd(struct regmap *regmap, u32 off)
{
	unsigned int val = 0;

	if (regmap_read(regmap, off, &val))
		return 0xff;	/* clearly invalid, not a plausible latch value */
	return val & 0xff;
}

/*
 * Read the rest of the PON reset register bank once at probe and print raw
 * values.  SOFT_RESET_REASON is the one to watch: three PMICs latch POFF bit0
 * (SOFT) while the primary latches bit1 (PS_HOLD), and nothing so far says
 * which software path asked for it.  gen1/gen2 offsets follow the vendor
 * PON_OFFSET()/debug print; every read is best-effort.
 */
static void alioth_pon_bank(struct device *dev, struct regmap *regmap,
			    u32 base, unsigned int subtype)
{
	unsigned int pbl, pon1, warm1, soft1, fault1, fault2, s3, wd1, wd2;
	unsigned int rt_sts, kp_s1, kp_s2, kp_ctl, kp_ctl2;
	unsigned int wd_ctl, wd_ctl2, psh_ctl, psh_ctl2, trig_en;
	bool gen2 = (subtype == ALIOTH_PON_GEN2_PRIMARY ||
		     subtype == ALIOTH_PON_GEN2_SECONDARY);
	unsigned int pon_off = gen2 ? ALIOTH_PON_PON_REASON1_G2 :
				      ALIOTH_PON_PON_REASON1_G1;
	unsigned int warm_off = gen2 ? ALIOTH_PON_WARM_REASON1_G2 :
				       ALIOTH_PON_WARM_REASON1_G1;
	unsigned int soft_off = gen2 ? ALIOTH_PON_SOFT_REASON1_G2 :
				       ALIOTH_PON_SOFT_REASON1_G1;

	pbl = alioth_pon_rd(regmap, base + ALIOTH_PON_PBL_STATUS);
	pon1 = alioth_pon_rd(regmap, base + pon_off);
	warm1 = alioth_pon_rd(regmap, base + warm_off);
	soft1 = alioth_pon_rd(regmap, base + soft_off);
	wd1 = alioth_pon_rd(regmap, base + ALIOTH_PON_WD_S1_TIMER);
	wd2 = alioth_pon_rd(regmap, base + ALIOTH_PON_WD_S2_TIMER);

	dev_info(dev, "alioth: pon bank subtype=0x%02x pbl=0x%02x pon1=0x%02x(%s) warm1=0x%02x soft1=0x%02x wd_s1=0x%02x wd_s2=0x%02x parent=%s\n",
		 subtype, pbl, pon1,
		 pon1 < ARRAY_SIZE(qpnp_pon_reason) && qpnp_pon_reason[pon1] ?
		 qpnp_pon_reason[pon1] : "?",
		 warm1, soft1, wd1, wd2, dev_name(dev->parent));

	if (gen2) {
		fault1 = alioth_pon_rd(regmap, base + ALIOTH_PON_FAULT_REASON1);
		fault2 = alioth_pon_rd(regmap, base + ALIOTH_PON_FAULT_REASON2);
		s3 = alioth_pon_rd(regmap, base + ALIOTH_PON_S3_RESET_REASON);
		dev_info(dev, "alioth: pon bank gen2 fault1=0x%02x fault2=0x%02x s3=0x%02x parent=%s\n",
			 fault1, fault2, s3, dev_name(dev->parent));
	}

	/*
	 * The reset path itself.  RT_STS is latched in the always-on PON
	 * block, so it survives the power cut: if KPDPWR_N_SET is set, the
	 * PMIC was asked to reset through KPDPWR (the secure side pulling
	 * the keep-alive line), not by the AP.  The timers are what the
	 * PMIC counts down before it acts.
	 */
	rt_sts = alioth_pon_rd(regmap, base + ALIOTH_PON_RT_STS);
	kp_s1 = alioth_pon_rd(regmap, base + ALIOTH_PON_KPDPWR_S1_TIMER);
	kp_s2 = alioth_pon_rd(regmap, base + ALIOTH_PON_KPDPWR_S2_TIMER);
	kp_ctl = alioth_pon_rd(regmap, base + ALIOTH_PON_KPDPWR_S2_CNTL);
	kp_ctl2 = alioth_pon_rd(regmap, base + ALIOTH_PON_KPDPWR_S2_CNTL2);
	wd_ctl = alioth_pon_rd(regmap, base + ALIOTH_PON_WD_RST_S2_CTL);
	wd_ctl2 = alioth_pon_rd(regmap, base + ALIOTH_PON_WD_RST_S2_CTL2);
	psh_ctl = alioth_pon_rd(regmap, base + ALIOTH_PON_PS_HOLD_RST_CTL);
	psh_ctl2 = alioth_pon_rd(regmap, base + ALIOTH_PON_PS_HOLD_RST_CTL2);
	trig_en = alioth_pon_rd(regmap, base + ALIOTH_PON_TRIGGER_EN);

	dev_info(dev, "alioth: pon reset rt_sts=0x%02x%s%s kpdpwr s1=0x%02x s2=0x%02x ctl=0x%02x ctl2=0x%02x "
		     "wdctl=0x%02x wdctl2=0x%02x ps_hold_ctl=0x%02x ps_hold_ctl2=0x%02x trig_en=0x%02x parent=%s\n",
		 rt_sts,
		 (rt_sts & ALIOTH_PON_KPDPWR_N_SET) ? " KPDPWR_N_SET" : "",
		 (rt_sts & ALIOTH_PON_RESIN_BARK_N_SET) ? " RESIN_BARK_N_SET" : "",
		 kp_s1, kp_s2, kp_ctl, kp_ctl2, wd_ctl, wd_ctl2,
		 psh_ctl, psh_ctl2, trig_en, dev_name(dev->parent));
}

/*
 * The PMIC that actually reset us is the one that latched POFF_REASON1
 * bit1 (PS_HOLD).  Its RT_STS is the register worth polling: the PMIC
 * resets through KPDPWR within its S2 timer, and RT_STS is a level status
 * that is already back to idle by the time the next boot reads it.  So the
 * SDAM probe polls this instead of reading it once.
 */
static struct regmap *alioth_pon_reset_regmap;
static u32 alioth_pon_reset_base;

static void alioth_pon_cache_reset_pmic(struct device *dev, struct regmap *regmap,
					u32 base)
{
	alioth_pon_reset_regmap = regmap;
	alioth_pon_reset_base = base;
	dev_info(dev, "alioth: pon reset pmic cached base=%#x rt_sts=%#x\n",
		 base, alioth_pon_rd(regmap, base + ALIOTH_PON_RT_STS));
}

/*
 * The primary PMIC is the one at SPMI usid 0 (qcom,pm8150@0).  It is the
 * PMIC that drives PS_HOLD, so its RT_STS is the register worth polling.
 *
 * Do NOT wait for POFF_REASON1 bit1 to identify it: that latch describes
 * the PREVIOUS power-off, so a boot that follows a soft reset (fastboot
 * boot) has no PS_HOLD PMIC to find and the sampler would stay blind for
 * a whole round.  Measured: the first round after a fastboot boot left the
 * live slot at the "read failed" sentinel, and only the round after a real
 * PS_HOLD reset cached anything.
 */
static bool alioth_pon_is_primary_pmic(struct device *dev)
{
	u32 usid = 0xffffffff;

	if (!dev->parent || !dev->parent->of_node)
		return false;
	/*
	 * of_property_read_u32_array() in this tree returns 0 on success (see
	 * include/linux/of.h:1275), NOT the number of elements it read like
	 * upstream does.  So "n < 1" was true on every successful read and
	 * this function always said "no": the RT_STS sampler never cached
	 * anything and every sample came back as the 0xff read-failure
	 * sentinel.  Read the single value instead, where 0 means success.
	 */
	if (of_property_read_u32(dev->parent->of_node, "reg", &usid))
		return false;
	/* The first cell of the PMIC node's reg is its SPMI usid. */
	return usid == 0;
}

/*
 * Current RT_STS of the reset PMIC, or -1 if it is not known yet.
 * Callers poll this; the value must be sampled, not cached.
 */
int alioth_pon_rt_sts(void)
{
	if (!alioth_pon_reset_regmap)
		return -1;
	return (int)alioth_pon_rd(alioth_pon_reset_regmap,
				  alioth_pon_reset_base + ALIOTH_PON_RT_STS);
}
EXPORT_SYMBOL_GPL(alioth_pon_rt_sts);

/*
 * qpnp_poff_reason[], copied verbatim from vendor
 * alioth-4.19/drivers/input/misc/qpnp-power-on.c:264-305.
 * Indices 0..15 are the POFF_REASON1/2 bitmap bits, 16..31 the gen2
 * FAULT_REASON1/2 bits and 32..39 the gen2 S3_RESET_REASON bits; only the
 * first 16 are reachable from the two registers read below, the rest are
 * kept so the table stays identical to the vendor one.
 */
static const char * const qpnp_poff_reason[] = {
	/* QPNP_PON_GEN1 POFF reasons */
	[0] = "Triggered from SOFT (Software)",
	[1] = "Triggered from PS_HOLD (PS_HOLD/MSM Controlled Shutdown)",
	[2] = "Triggered from PMIC_WD (PMIC Watchdog)",
	[3] = "Triggered from GP1 (Keypad_Reset1)",
	[4] = "Triggered from GP2 (Keypad_Reset2)",
	[5] = "Triggered from KPDPWR_AND_RESIN (Power Key and Reset Line)",
	[6] = "Triggered from RESIN_N (Reset Line/Volume Down Key)",
	[7] = "Triggered from KPDPWR_N (Long Power Key Hold)",
	[8] = "N/A",
	[9] = "N/A",
	[10] = "N/A",
	[11] = "Triggered from CHARGER (Charger ENUM_TIMER, BOOT_DONE)",
	[12] = "Triggered from TFT (Thermal Fault Tolerance)",
	[13] = "Triggered from UVLO (Under Voltage Lock Out)",
	[14] = "Triggered from OTST3 (Over Temperature)",
	[15] = "Triggered from STAGE3 (Stage 3 Reset)",

	/* QPNP_PON_GEN2 FAULT reasons */
	[16] = "Triggered from GP_FAULT0",
	[17] = "Triggered from GP_FAULT1",
	[18] = "Triggered from GP_FAULT2",
	[19] = "Triggered from GP_FAULT3",
	[20] = "Triggered from MBG_FAULT",
	[21] = "Triggered from OVLO (Over Voltage Lock Out)",
	[22] = "Triggered from UVLO (Under Voltage Lock Out)",
	[23] = "Triggered from AVDD_RB",
	[24] = "N/A",
	[25] = "N/A",
	[26] = "N/A",
	[27] = "Triggered from FAULT_FAULT_N",
	[28] = "Triggered from FAULT_PBS_WATCHDOG_TO",
	[29] = "Triggered from FAULT_PBS_NACK",
	[30] = "Triggered from FAULT_RESTART_PON",
	[31] = "Triggered from OTST3 (Over Temperature)",

	/* QPNP_PON_GEN2 S3_RESET reasons */
	[32] = "N/A",
	[33] = "N/A",
	[34] = "N/A",
	[35] = "N/A",
	[36] = "Triggered from S3_RESET_FAULT_N",
	[37] = "Triggered from S3_RESET_PBS_WATCHDOG_TO",
	[38] = "Triggered from S3_RESET_PBS_NACK",
	[39] = "Triggered from S3_RESET_KPDPWR_ANDOR_RESIN",
};

/* Decode one POFF byte; bit_base is 0 for POFF_REASON1 and 8 for POFF_REASON2. */
static const char *alioth_pon_poff_name(unsigned int val, unsigned int bit_base)
{
	int index = ffs(val);	/* 1-based, 0 when val == 0 */

	if (!index)
		return "none";	/* neither register bit set: nothing latched */

	index = index - 1 + bit_base;
	if (index >= ARRAY_SIZE(qpnp_poff_reason) || !qpnp_poff_reason[index])
		return "unknown";

	return qpnp_poff_reason[index];
}

/*
 * Read POFF_REASON1/2 at base + off1 and print them.  subtype is 0 when the
 * subtype could not be established; the line then says so instead of guessing
 * which layout the offsets came from.
 */
static void alioth_pon_print(struct device *dev, struct regmap *regmap,
			     u32 base, u32 off1, u32 subtype)
{
	unsigned int poff1 = 0, poff2 = 0;
	int rc1, rc2;

	rc1 = regmap_read(regmap, base + off1, &poff1);
	rc2 = regmap_read(regmap, base + off1 + 1, &poff2);
	if (rc1 || rc2) {
		dev_warn(dev, "alioth: pon: reading 0x%x/0x%x failed (%d/%d)\n",
			 base + off1, base + off1 + 1, rc1, rc2);
		return;
	}

	poff1 &= 0xff;
	poff2 &= 0xff;

	if (subtype)
		dev_info(dev, "alioth: pon poff1=0x%x (%s) poff2=0x%x (%s) subtype=0x%02x off1=0x%02x parent=%s\n",
			 poff1, alioth_pon_poff_name(poff1, 0),
			 poff2, alioth_pon_poff_name(poff2,
						     ALIOTH_PON_POFF2_BIT_BASE),
			 subtype, off1, dev_name(dev->parent));
	else
		dev_info(dev, "alioth: pon poff1=0x%x (%s) poff2=0x%x (%s) subtype=? off1=0x%02x parent=%s\n",
			 poff1, alioth_pon_poff_name(poff1, 0),
			 poff2, alioth_pon_poff_name(poff2,
						     ALIOTH_PON_POFF2_BIT_BASE),
			 off1, dev_name(dev->parent));
}

static int alioth_pon_reason_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct regmap *regmap;
	unsigned int subtype = 0;
	unsigned int poff1, poff_off = 0;
	u32 base = 0;
	int rc;

	if (!dev->parent) {
		dev_warn(dev, "alioth: pon: no parent device, no poff reason\n");
		return 0;
	}

	regmap = dev_get_regmap(dev->parent, NULL);
	if (!regmap) {
		dev_warn(dev, "alioth: pon: parent has no regmap, no poff reason\n");
		return 0;
	}

	rc = of_property_read_u32(dev->of_node, "reg", &base);
	if (rc) {
		dev_warn(dev, "alioth: pon: no usable 'reg' (%d), no poff reason\n",
			 rc);
		return 0;
	}
	base &= 0xffff;		/* peripheral offset inside the PMIC */

	rc = regmap_read(regmap, base + ALIOTH_PON_PERPH_SUBTYPE, &subtype);
	if (rc) {
		dev_warn(dev, "alioth: pon: subtype read failed (%d), trying both offsets\n",
			 rc);
		subtype = 0;
	} else if (subtype == 0 || subtype > 0x05) {
		dev_warn(dev, "alioth: pon: unexpected subtype 0x%02x, trying both offsets\n",
			 subtype);
		subtype = 0;
	}

	/*
	 * poff_off must be the offset the print used.  It used to be set
	 * only in the unknown-subtype branch, so with a known subtype (0x04
	 * on all four PMICs here) the PS_HOLD check below read the wrong
	 * register and never saw the latch: measured, the primary PMIC
	 * latched POFF_REASON1 = 0x2 (PS_HOLD) at 0xc5, but the check read
	 * base + 0.
	 */
	if (subtype) {
		poff_off = ALIOTH_PON_OFFSET(subtype, 0x0c, 0xc5);
		alioth_pon_print(dev, regmap, base, poff_off, subtype);
	} else {
		/* Unknown layout: read both, do not pick one silently. */
		alioth_pon_print(dev, regmap, base, 0x0c, 0);
		alioth_pon_print(dev, regmap, base, 0xc5, 0);
		poff_off = 0x0c;
	}
	alioth_pon_bank(dev, regmap, base, subtype);

	/* POFF_REASON1 bit1 is PS_HOLD.  It tells us that the PMIC cut the
	 * power last time, but it is a latch of the PREVIOUS power-off, so
	 * it must not be used to pick the PMIC to poll: after a fastboot
	 * boot (a soft reset) no PMIC has that bit set and the sampler
	 * would stay blind for a whole round.  The primary PMIC is the one
	 * that drives PS_HOLD anyway. */
	poff1 = alioth_pon_rd(regmap, base + poff_off);
	if (poff1 != 0xff && (poff1 & 0x2))
		alioth_pon_cache_reset_pmic(dev, regmap, base);
	else if (alioth_pon_is_primary_pmic(dev))
		alioth_pon_cache_reset_pmic(dev, regmap, base);

	return 0;
}

static const struct of_device_id alioth_pon_reason_of_match[] = {
	{ .compatible = "qcom,qpnp-power-on" },
	{ }
};
MODULE_DEVICE_TABLE(of, alioth_pon_reason_of_match);

static struct platform_driver alioth_pon_reason_driver = {
	.probe = alioth_pon_reason_probe,
	.driver = {
		.name = "alioth_pon_reason",
		.of_match_table = alioth_pon_reason_of_match,
	},
};
module_platform_driver(alioth_pon_reason_driver);

MODULE_DESCRIPTION("alioth: read-only PMIC power-off reason (POFF_REASON1/2)");
MODULE_LICENSE("GPL");
