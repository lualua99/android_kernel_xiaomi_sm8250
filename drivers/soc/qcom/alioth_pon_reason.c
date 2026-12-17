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
}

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

	if (subtype)
		alioth_pon_print(dev, regmap, base,
				 ALIOTH_PON_OFFSET(subtype, 0x0c, 0xc5), subtype);
	else {
		/* Unknown layout: read both, do not pick one silently. */
		alioth_pon_print(dev, regmap, base, 0x0c, 0);
		alioth_pon_print(dev, regmap, base, 0xc5, 0);
	}
	alioth_pon_bank(dev, regmap, base, subtype);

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
