// SPDX-License-Identifier: GPL-2.0-only
/*
 * SDE compatibility properties for the vendor display HAL.
 *
 * The MIUI display stack (vendor.qti.hardware.display.composer-service ->
 * libsdmcore.so -> libsdedrm.so) talks to the kernel exclusively through the
 * standard DRM atomic ioctl; it uses no private command.  What it does do is
 * look *property names* up and then dereference the result without a NULL
 * check.  The names are the ones the vendor 4.19 SDE driver installed:
 * colour-processing blocks as "<block>_V<major version>" built from the
 * catalog (alioth-4.19/techpack/display/msm/sde/sde_color_processing.c:
 * dspp_pcc_install_property()), plus a set of unversioned CRTC/plane/
 * connector properties with vendor-specific enum members.
 *
 * Upstream msm/dpu1 has none of them, which is what makes
 * sdm::HWCSession::CreatePrimaryDisplay() die on a NULL dereference at fault
 * address 0x0.  Installing the same names here lets libsdedrm build its
 * property table and get past that point.  The values are inert: the upstream
 * DPU path never programs vendor colour processing, so an atomic commit that
 * sets one of these is accepted and ignored instead of being rejected.
 *
 * The names were taken verbatim from the vendor binary (strings of
 * vendor/lib64/libsdedrm.so), which is the ground truth for what has to
 * exist; the enum member names matter as much as the property names, because
 * libsdedrm matches on them too.
 */

#include <drm/drm_crtc.h>
#include <drm/drm_property.h>

#include "dpu_kms.h"
#include "dpu_hw_catalog.h"

/*
 * Colour processing blocks, named "<block>_V<major version>" exactly like
 * sde_color_processing.c builds them.  The sm8250 catalog reports
 * pcc.version = 0x40000 (sm8150_dspp_sblk), i.e. major version 4, so
 * SDE_DSPP_PCC_V4 is the one that will actually be found; the rest are
 * installed because libsdedrm probes several revisions and picks whichever
 * exists.
 */
static const char * const alioth_sde_cp_props[] = {
	"SDE_DSPP_PCC_V1",
	"SDE_DSPP_PCC_V3",
	"SDE_DSPP_PCC_V4",
	"SDE_DSPP_PCC_V5",
	"SDE_DSPP_IGC_V2",
	"SDE_DSPP_IGC_V3",
	"SDE_DSPP_IGC_V4",
	"SDE_DSPP_GAMUT_V3",
	"SDE_DSPP_GAMUT_V4",
	"SDE_DSPP_GAMUT_V5",
	"SDE_DSPP_GC_V1",
	"SDE_DSPP_GC_V2",
	"SDE_DSPP_PA_HSIC_V1",
	"SDE_DSPP_PA_HSIC_V2",
	"SDE_DSPP_PA_MEMCOL_SKIN_V1",
	"SDE_DSPP_PA_MEMCOL_SKIN_V2",
	"SDE_DSPP_PA_MEMCOL_SKY_V1",
	"SDE_DSPP_PA_MEMCOL_SKY_V2",
	"SDE_DSPP_PA_MEMCOL_FOLIAGE_V1",
	"SDE_DSPP_PA_MEMCOL_FOLIAGE_V2",
	"SDE_DSPP_PA_MEMCOL_PROT_V1",
	"SDE_DSPP_PA_MEMCOL_PROT_V2",
	"SDE_DSPP_PA_SIXZONE_V1",
	"SDE_DSPP_PA_SIXZONE_V2",
	"SDE_DSPP_PA_DITHER_V1",
	"SDE_DSPP_PA_DITHER_V2",
	"SDE_DSPP_VLUT_V1",
	"SDE_DSPP_AD_V4_ASSERTIVENESS",
	"SDE_DSPP_AD_V4_BACKLIGHT",
	"SDE_DSPP_AD_V4_CFG",
	"SDE_DSPP_AD_V4_INIT",
	"SDE_DSPP_AD_V4_INPUT",
	"SDE_DSPP_AD_V4_MODE",
	"SDE_DSPP_AD_V4_ROI",
	"SDE_DSPP_AD_V4_STRENGTH",
	"SDE_DSPP_HIST_CTRL_V1",
	"SDE_DSPP_HIST_IRQ_V1",
	"SDE_DSPP_RC_MASK_V1",
	"SDE_DSPP_LTM_V1",
	"SDE_DSPP_LTM_INIT_V1",
	"SDE_DSPP_LTM_ROI_V1",
	"SDE_DSPP_LTM_SET_BUF_V1",
	"SDE_DSPP_LTM_QUEUE_BUF_V1",
	"SDE_DSPP_LTM_QUEUE_BUF2_V1",
	"SDE_DSPP_LTM_QUEUE_BUF3_V1",
	"SDE_DSPP_LTM_VLUT_V1",
	"SDE_DSPP_LTM_HIST_CTRL_V1",
	"SDE_DSPP_LTM_HIST_THRESH_V1",
	"SDE_VIG_1D_LUT_IGC_V5",
	"SDE_VIG_1D_LUT_IGC_V6",
	"SDE_VIG_3D_LUT_GAMUT_V5",
	"SDE_VIG_3D_LUT_GAMUT_V6",
	"SDE_DGM_1D_LUT_GC_V5",
	"SDE_DGM_1D_LUT_IGC_V5",
	"SDE_PP_DITHER_V1",
	"SDE_PP_DITHER_V2",
};

/*
 * Unversioned SDE CRTC properties.  format, max, initial: 0 is the neutral
 * value for all of them in this port, because none of them is consumed by the
 * DPU code path any more.
 */
struct alioth_sde_plain_prop {
	const char *name;
	u32 type;
	u64 initial;
};

static const struct alioth_sde_plain_prop alioth_sde_crtc_plain[] = {
	{ "dspp_caps", DRM_MODE_PROP_IMMUTABLE | DRM_MODE_PROP_BLOB, 0 },
	{ "excl_rect_v1", DRM_MODE_PROP_BLOB, 0 },
	{ "sde_drm_roi_v1", DRM_MODE_PROP_BLOB, 0 },
	{ "dest_scaler", DRM_MODE_PROP_BLOB, 0 },
	{ "capabilities", DRM_MODE_PROP_IMMUTABLE | DRM_MODE_PROP_BLOB, 0 },
	{ "hdr_metadata", DRM_MODE_PROP_BLOB, 0 },
	{ "hdr_properties", DRM_MODE_PROP_IMMUTABLE | DRM_MODE_PROP_BLOB, 0 },
	{ "ext_hdr_properties", DRM_MODE_PROP_IMMUTABLE | DRM_MODE_PROP_BLOB, 0 },
	{ "mode_properties", DRM_MODE_PROP_IMMUTABLE | DRM_MODE_PROP_BLOB, 0 },
	{ "topology_control", 0, 0 },
	{ "frame_trigger_mode", 0, 0 },
	{ "qsync_mode", DRM_MODE_PROP_RANGE, 0 },
	{ "autorefresh", DRM_MODE_PROP_RANGE, 0 },
	{ "core_ib", DRM_MODE_PROP_RANGE, 0 },
	{ "core_ab", DRM_MODE_PROP_RANGE, 0 },
	{ "dram_ib", DRM_MODE_PROP_RANGE, 0 },
	{ "dram_ab", DRM_MODE_PROP_RANGE, 0 },
	{ "llcc_ib", DRM_MODE_PROP_RANGE, 0 },
	{ "llcc_ab", DRM_MODE_PROP_RANGE, 0 },
	{ "rot_prefill_bw", DRM_MODE_PROP_RANGE, 0 },
	{ "rot_clk", DRM_MODE_PROP_RANGE, 0 },
	{ "core_clk", DRM_MODE_PROP_RANGE, 0 },
	{ "idle_time", DRM_MODE_PROP_RANGE, 0 },
	{ "idle_pc_state", DRM_MODE_PROP_RANGE, 0 },
	{ "idle_pc_disable", 0, 0 },
	{ "idle_pc_enable", 0, 0 },
	{ "idle_pc_none", 0, 0 },
	{ "capture_mode", 0, 0 },
	{ "capture_mixer_out", 0, 0 },
	{ "capture_pp_out", 0, 0 },
	{ "mi_fod_sync_info", DRM_MODE_PROP_BLOB, 0 },
	{ "mi_layer_info", DRM_MODE_PROP_BLOB, 0 },
	{ "serilize_frame_trigger", 0, 0 },
	{ "posted_start", DRM_MODE_PROP_RANGE, 0 },
};

/* Topology enum members, matched by name by the vendor HAL. */
static const char * const alioth_sde_topology[] = {
	"sde_singlepipe",
	"sde_singlepipe_dsc",
	"sde_dualpipe",
	"sde_dualpipe_dsc",
	"sde_dualpipemerge",
	"sde_dualpipemerge_dsc",
	"sde_dualpipe_dscmerge",
	"sde_quadpipemerge",
	"sde_quadpipe_dscmerge",
	"sde_quadpipe_3dmerge_dsc",
	"sde_ppsplit",
};

/* Plane security-level enum members. */
static const char * const alioth_sde_security[] = {
	"non_sec",
	"sec_only",
	"sec_and_non_sec",
	"non_sec_direct_translation",
	"sec_direct_translation",
};

/*
 * DRM properties are per-object once attached, so every CRTC needs its own
 * attachment, but the property objects themselves are device wide and must
 * not be created twice under the same name.  Cache the ones made for this
 * device and attach the same objects to each CRTC.
 */
#define ALIOTH_SDE_MAX_PROPS	(ARRAY_SIZE(alioth_sde_cp_props) + \
				 ARRAY_SIZE(alioth_sde_crtc_plain) + 1)
#define ALIOTH_SDE_MAX_PLANE_PROPS	24

static struct drm_property *alioth_sde_props[ALIOTH_SDE_MAX_PROPS];
static unsigned int alioth_sde_num_props;
static struct drm_property *alioth_sde_plane_props[ALIOTH_SDE_MAX_PLANE_PROPS];
static unsigned int alioth_sde_num_plane_props;
static struct drm_device *alioth_sde_dev;	/* whose tables are cached */
static bool alioth_sde_crtc_done;
static bool alioth_sde_plane_done;

static struct drm_property *alioth_sde_prop_create(struct drm_device *dev,
						   u32 flags,
						   const char *name, int nvals)
{
	struct drm_property *prop;

	prop = drm_property_create(dev, flags, name, nvals);
	if (!prop)
		DRM_ERROR("failed to create SDE prop '%s'\n", name);

	return prop;
}

static int alioth_sde_add_blobs(struct drm_crtc *crtc,
				const char * const *names, unsigned int count)
{
	unsigned int i;

	for (i = 0; i < count; i++) {
		struct drm_property *prop;

		if (alioth_sde_num_props >= ALIOTH_SDE_MAX_PROPS)
			return -ENOSPC;

		prop = alioth_sde_prop_create(crtc->dev, DRM_MODE_PROP_BLOB,
					      names[i], 0);
		if (!prop)
			return -ENOMEM;

		alioth_sde_props[alioth_sde_num_props++] = prop;
		drm_object_attach_property(&crtc->base, prop, 0);
	}

	return 0;
}

static int alioth_sde_add_plain(struct drm_crtc *crtc)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(alioth_sde_crtc_plain); i++) {
		const struct alioth_sde_plain_prop *p = &alioth_sde_crtc_plain[i];
		struct drm_property *prop;

		if (alioth_sde_num_props >= ALIOTH_SDE_MAX_PROPS)
			return -ENOSPC;

		/*
		 * Blobs take their type bits and no value; ranges need an
		 * explicit min/max pair, which the plain creator does not
		 * accept.
		 */
		if (p->type & DRM_MODE_PROP_RANGE)
			prop = drm_property_create_range(crtc->dev,
							 p->type & ~DRM_MODE_PROP_RANGE,
							 p->name, 0, U32_MAX);
		else
			prop = alioth_sde_prop_create(crtc->dev, p->type,
						      p->name, 0);

		if (!prop)
			return -ENOMEM;

		alioth_sde_props[alioth_sde_num_props++] = prop;
		drm_object_attach_property(&crtc->base, prop, p->initial);
	}

	return 0;
}

/*
 * topology_control has to be an enum, not a plain value: libsdedrm looks up
 * the member by name and would find nothing in a range or bitmask property.
 */
static int alioth_sde_add_topology(struct drm_crtc *crtc)
{
	struct drm_property *prop;
	unsigned int i;

	/*
	 * The members are added one by one instead of through
	 * drm_property_create_enum() so that the names match the vendor
	 * strings byte for byte; libsdedrm matches on those strings.
	 */
	if (alioth_sde_num_props >= ALIOTH_SDE_MAX_PROPS)
		return -ENOSPC;

	prop = drm_property_create(crtc->dev, DRM_MODE_PROP_ENUM,
				   "topology_control",
				   ARRAY_SIZE(alioth_sde_topology));
	if (!prop)
		return -ENOMEM;

	for (i = 0; i < ARRAY_SIZE(alioth_sde_topology); i++)
		drm_property_add_enum(prop, i, alioth_sde_topology[i]);

	alioth_sde_props[alioth_sde_num_props++] = prop;
	drm_object_attach_property(&crtc->base, prop, 0);

	return 0;
}

/*
 * Add the SDE-named properties the vendor HAL looks for.
 *
 * Called once per CRTC from dpu_crtc_init().  Everything the vendor driver
 * installs through sde_cp_crtc_init() lives on the CRTC, including the VIG
 * (plane colour) and DGM (mixer) ones, so a single pass here is enough.
 */
int alioth_sde_install_crtc_props(struct drm_crtc *crtc)
{
	unsigned int i;
	int ret;

	/*
	 * The property objects are device wide, the attachment is per CRTC.
	 * Build the table on the first CRTC and just re-attach it afterwards,
	 * so that a second CRTC does not create duplicate names.
	 */
	if (alioth_sde_dev && alioth_sde_dev != crtc->dev)
		return 0;	/* a second DRM device would need its own table */

	if (alioth_sde_crtc_done) {
		for (i = 0; i < alioth_sde_num_props; i++)
			drm_object_attach_property(&crtc->base,
						   alioth_sde_props[i], 0);
		return 0;
	}

	ret = alioth_sde_add_blobs(crtc, alioth_sde_cp_props,
				   ARRAY_SIZE(alioth_sde_cp_props));
	if (ret)
		return ret;

	ret = alioth_sde_add_plain(crtc);
	if (ret)
		return ret;

	ret = alioth_sde_add_topology(crtc);
	if (ret)
		return ret;

	alioth_sde_dev = crtc->dev;
	alioth_sde_crtc_done = true;

	DRM_INFO("installed %u SDE compatibility properties for the vendor HAL\n",
		 alioth_sde_num_props);

	return 0;
}

/*
 * Planes need the vendor security-level enum and the multi-rect mode, both of
 * which libsdedrm matches by name.
 */
int alioth_sde_install_plane_props(struct drm_plane *plane)
{
	static const char * const blob_props[] = {
		"csc_v1", "csc_dma_v1", "scaler_v1", "scaler_v2",
		"smart_dma_v1", "smart_dma_v2", "smart_dma_v2p5",
		"rot_caps_v1", "dim_layer_v1", "sspp_layout", "src_config",
		"qseed2", "qseed3", "qseed3lite",
	};
	struct drm_property *prop;
	unsigned int i;

	/* Same object-per-device, attachment-per-plane rule as the CRTCs. */
	if (alioth_sde_dev && alioth_sde_dev != plane->dev)
		return 0;

	if (alioth_sde_plane_done) {
		for (i = 0; i < alioth_sde_num_plane_props; i++)
			drm_object_attach_property(&plane->base,
						   alioth_sde_plane_props[i], 0);
		return 0;
	}

	for (i = 0; i < ARRAY_SIZE(blob_props); i++) {
		if (alioth_sde_num_plane_props >= ALIOTH_SDE_MAX_PLANE_PROPS)
			return -ENOSPC;

		prop = alioth_sde_prop_create(plane->dev, DRM_MODE_PROP_BLOB,
					      blob_props[i], 0);
		if (!prop)
			return -ENOMEM;

		alioth_sde_plane_props[alioth_sde_num_plane_props++] = prop;
		drm_object_attach_property(&plane->base, prop, 0);
	}

	prop = drm_property_create(plane->dev, DRM_MODE_PROP_ENUM,
				   "security_level",
				   ARRAY_SIZE(alioth_sde_security));
	if (!prop)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(alioth_sde_security); i++)
		drm_property_add_enum(prop, i, alioth_sde_security[i]);
	alioth_sde_plane_props[alioth_sde_num_plane_props++] = prop;
	drm_object_attach_property(&plane->base, prop, 0);

	prop = drm_property_create_range(plane->dev, 0, "multirect_mode", 0, 3);
	if (!prop)
		return -ENOMEM;
	alioth_sde_plane_props[alioth_sde_num_plane_props++] = prop;
	drm_object_attach_property(&plane->base, prop, 0);

	alioth_sde_dev = plane->dev;
	alioth_sde_plane_done = true;

	return 0;
}
