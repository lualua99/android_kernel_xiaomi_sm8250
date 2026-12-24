// SPDX-License-Identifier: GPL-2.0-only
/*
 * Boot the kernel from its own device tree.
 *
 * The alioth bootloader (ABL) always passes a device tree in x0: the base tree
 * embedded in vendor_boot, with one dtbo entry overlaid on top of it
 * (androidboot.dtbo_idx=8).  That merged tree describes the *vendor* display
 * stack -- compatible "qcom,sde-kms", a flat "qcom,mdss_mdp@ae00000" node with
 * 345 qcom,* properties, "qcom,dsi-ctrl-hw-v2.4", "qcom,dsi-phy-v4.1", and the
 * panel hanging off the mdss node as "qcom,mdss_dsi_k11a_38_08_0a_dsc_cmd".
 *
 * This kernel runs the upstream dpu1 stack instead: it wants
 * "qcom,sm8250-mdss", a nested "qcom,sm8250-dpu", "qcom,mdss-dsi-ctrl" and a
 * panel device compatible with "xiaomi,k11a-38-08-0a".  Neither driver can
 * bind to the vendor tree, and making the vendor tree work would mean porting
 * the whole 190k-line vendor display stack.
 *
 * So the kernel carries its own tree (kona.dtb + alioth-sm8250-overlay.dtbo,
 * built by scripts/alioth_builtin_dtb.sh and reachable as __alioth_builtin_begin)
 * and boots from it.  Only two things are taken from the tree the bootloader
 * passed:
 *
 *   /memory   - the real DRAM layout, which only the bootloader knows.  The
 *               built-in tree carries the placeholder "reg = <0 0 0 0>" that
 *               kona.dtsi has.
 *   /chosen   - bootargs, linux,initrd-start/end, rng-seed, kaslr-seed,
 *               stdout-path.  The command line in particular is assembled by
 *               ABL (selinux, dm-verity, vbmeta, dtbo_idx ...) and cannot be
 *               reproduced from the built-in tree.
 *
 * Everything else -- reserved-memory, the display binding, every peripheral --
 * comes from the built-in tree, which is why nothing outside boot has to be
 * reflashed.
 *
 * The assembled tree lives in a static buffer rather than in
 * .dtb.init.rodata, for two reasons:
 *
 *   - it has to be writable, because early_init_dt_scan_chosen() clears
 *     rng-seed in place and /memory and /chosen are filled in here;
 *   - it has to outlive initmem, because /sys/firmware/fdt hands the blob to
 *     userspace long after boot (of_fdt_raw_read() dereferences
 *     initial_boot_params), and .dtb.init.rodata lands in .init.data, which is
 *     freed and can be marked read-only.
 *
 * The blob is copied out of .init.data before that happens: setup_machine_fdt()
 * runs from setup_arch(), well before free_initmem().
 *
 * Ordering: the copy has to happen between early_init_dt_verify() and
 * early_init_dt_scan_nodes(), because verify() is what establishes
 * initial_boot_params and takes the CRC, and scan_nodes() is what reads
 * /chosen (command line, initrd) and /memory into the boot structures.  The
 * bootloader tree is only ever read directly, never through
 * initial_boot_params, so replacing it is safe.
 */

#include <linux/init.h>
#include <linux/libfdt.h>
#include <linux/memblock.h>
#include <linux/of_fdt.h>
#include <linux/printk.h>
#include <linux/sizes.h>
#include <linux/string.h>

#include <asm/boot.h>

/*
 * Written by scripts/alioth_builtin_dtb.sh; placed in .dtb.init.rodata and
 * therefore in .init.data.
 */
extern char __dtb_alioth_builtin_begin[];
extern char __dtb_alioth_builtin_end[];

/*
 * Working copy.  A flat tree has to sit in one contiguous, writable, 8 byte
 * aligned buffer, and MAX_FDT_SIZE is what the rest of arm64 assumes a blob
 * can be.  The built-in tree is roughly 950 KiB, so this leaves room for the
 * bootloader command line and the other /chosen properties.
 */
static char alioth_dtb_buf[MAX_FDT_SIZE] __aligned(SZ_8);

/* console-only pstore region; fs/pstore/ram.c registers the same range. */
#define ALIOTH_RAMOOPS_PHYS	0xb0400000UL
#define ALIOTH_RAMOOPS_SIZE	0x100000UL

/*
 * /chosen properties that carry information the bootloader computed.  A
 * missing one is not an error: an older ABL may omit kaslr-seed, and there is
 * no initrd at all when booting with a ramdisk built into the kernel.
 */
static const char * const alioth_chosen_props[] = {
	"bootargs",
	"linux,initrd-start",
	"linux,initrd-end",
	"rng-seed",
	"kaslr-seed",
	"stdout-path",
	"linux,stdout-path",
	/*
	 * ABL puts the reason for the *previous* reset here (vendor
	 * early_init_dt_check_for_powerup_reason()).  Without it a boot that
	 * hangs and is reset by the watchdog cannot say why it died.
	 */
	"pureason",
};

/*
 * Copy /chosen from the bootloader tree.
 *
 * The built-in tree carries its own bootargs (the value 4.19 shipped:
 * "rcupdate.rcu_expedited=1 rcu_nocbs=0-7 kpti=off"), which stays only when the
 * bootloader supplied none.  Otherwise the bootloader's command line wins,
 * because that is where the Android boot parameters live.
 */
static void __init alioth_copy_chosen(void *fdt, const void *src_fdt)
{
	int node, src, len;
	const void *prop;
	int i;

	src = fdt_path_offset(src_fdt, "/chosen");
	if (src < 0) {
		pr_warn("alioth: the bootloader tree has no /chosen, keeping the built-in bootargs\n");
		return;
	}

	node = fdt_path_offset(fdt, "/chosen");
	if (node < 0) {
		node = fdt_add_subnode(fdt, 0, "chosen");
		if (node < 0) {
			pr_err("alioth: cannot create /chosen in the built-in tree (%s)\n",
			       fdt_strerror(node));
			return;
		}
	}

	for (i = 0; i < ARRAY_SIZE(alioth_chosen_props); i++) {
		const char *name = alioth_chosen_props[i];

		prop = fdt_getprop(src_fdt, src, name, &len);
		if (!prop || len <= 0)
			continue;

		if (fdt_setprop(fdt, node, name, prop, len))
			pr_warn("alioth: cannot copy /chosen:%s into the built-in tree\n", name);
	}

	/* Echo the command line once so the boot log shows which one won. */
	prop = fdt_getprop(fdt, node, "bootargs", &len);
	if (prop && len > 0)
		pr_info("alioth: bootargs: %s\n", (const char *)prop);
}

/*
 * Copy /memory from the bootloader tree.  Without the real layout the kernel
 * would come up with the placeholder bank at physical address 0.
 */
static bool __init alioth_copy_memory(void *fdt, const void *src_fdt)
{
	int src, node, len, ret;
	const void *prop;

	src = fdt_path_offset(src_fdt, "/memory");
	if (src < 0) {
		pr_err("alioth: the bootloader tree has no /memory node\n");
		return false;
	}

	prop = fdt_getprop(src_fdt, src, "reg", &len);
	if (!prop || len <= 0) {
		pr_err("alioth: the bootloader /memory node has no usable reg\n");
		return false;
	}

	node = fdt_path_offset(fdt, "/memory");
	if (node < 0) {
		node = fdt_add_subnode(fdt, 0, "memory");
		if (node < 0) {
			pr_err("alioth: cannot create /memory in the built-in tree (%s)\n",
			       fdt_strerror(node));
			return false;
		}
		ret = fdt_setprop_string(fdt, node, "device_type", "memory");
		if (ret)
			pr_warn("alioth: cannot set /memory:device_type (%s)\n",
				fdt_strerror(ret));
	}

	ret = fdt_setprop(fdt, node, "reg", prop, len);
	if (ret) {
		pr_err("alioth: cannot install /memory:reg from the bootloader (%s)\n",
			fdt_strerror(ret));
		return false;
	}

	/*
	 * The bootloader /memory also carries the DDR type and the UBWC
	 * bank-bit properties.  a6xx_init() (LPDDR4 override) and
	 * kgsl_get_bus_scale_table() (qcom,gpu-bus-table-ddrN) read them via
	 * initial_boot_params.  Without the copy the DDR type lookup fails
	 * and the first gpu-bus-table node (ddr7) is selected on an LPDDR5
	 * part.
	 */
	{
		static const char *const ddr_props[2] = {
			"ddr_device_type",
			"ddr_device_hbb_ch0_rank0",
		};
		int i;

		for (i = 0; i < 2; i++) {
			prop = fdt_getprop(src_fdt, src, ddr_props[i], &len);
			if (!prop || len <= 0)
				continue;
			ret = fdt_setprop(fdt, node, ddr_props[i], prop, len);
			if (ret)
				pr_warn("alioth: cannot copy /memory:%s (%s)\n",
					ddr_props[i], fdt_strerror(ret));
		}
	}

	pr_info("alioth: /memory:reg taken from the bootloader tree (%d byte(s))\n", len);
	return true;
}

/*
 * Assemble the tree the kernel boots from.
 *
 * @bootloader_fdt is the fixmap mapping of the blob passed in x0.  Returns a
 * pointer to the assembled tree, or NULL to keep using the bootloader's tree
 * unchanged (a broken built-in tree degrades to the previous behaviour instead
 * of panicking).  The returned blob is a valid FDT but not yet verified: the
 * caller feeds it to early_init_dt_scan(), which verifies it and scans it.
 */
void *__init alioth_dt_assemble(const void *bootloader_fdt)
{
	unsigned int size;

	if (!bootloader_fdt)
		return NULL;

	size = __dtb_alioth_builtin_end - __dtb_alioth_builtin_begin;
	if (size < sizeof(struct fdt_header) || size > MAX_FDT_SIZE) {
		pr_err("alioth: built-in tree size %u is out of range, keeping the bootloader's\n",
		       size);
		return NULL;
	}

	if (fdt_check_header(__dtb_alioth_builtin_begin)) {
		pr_err("alioth: the built-in tree is not a valid FDT, keeping the bootloader's\n");
		return NULL;
	}

	/* Move and expand: the /chosen copy needs room for a full command line. */
	if (fdt_open_into(__dtb_alioth_builtin_begin, alioth_dtb_buf, MAX_FDT_SIZE)) {
		pr_err("alioth: cannot unpack the built-in tree, keeping the bootloader's\n");
		return NULL;
	}

	if (!alioth_copy_memory(alioth_dtb_buf, bootloader_fdt)) {
		pr_err("alioth: keeping the bootloader's tree, it has the only valid /memory\n");
		return NULL;
	}

	alioth_copy_chosen(alioth_dtb_buf, bootloader_fdt);

	/*
	 * Reserve the pstore console region here, not in arm64_memblock_init():
	 * that function is generic arm64 and this address is alioth's.  This
	 * runs from setup_machine_fdt(), i.e. long before mem_init() hands the
	 * page to the buddy allocator; fs/pstore/ram.c later registers the same
	 * range from parameters (a DT node must not be used, see kona.dtsi:385).
	 *
	 * 0xb0400000+1M sits right after the 4 MiB the vendor 4.19 kernel keeps
	 * at 0xb0000000, clear of the black box at 0xb0500000.
	 */
	memblock_reserve(ALIOTH_RAMOOPS_PHYS, ALIOTH_RAMOOPS_SIZE);

	/* Drop the space the added properties left behind. */
	fdt_pack(alioth_dtb_buf);

	pr_info("alioth: booting from the built-in tree (%u bytes)\n",
		fdt_totalsize(alioth_dtb_buf));

	return alioth_dtb_buf;
}
