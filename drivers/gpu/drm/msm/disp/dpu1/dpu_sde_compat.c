// SPDX-License-Identifier: GPL-2.0-only
/*
 * SDE compatibility properties for the vendor display HAL.
 *
 * The MIUI display stack (vendor.qti.hardware.display.composer-service ->
 * libsdmcore.so -> libsdedrm.so -> libdrmutils.so -> libdrm) talks to the
 * kernel exclusively through the standard DRM atomic ioctl; it uses no
 * private command.  What it does do is look *property names* up and then
 * dereference the result without a NULL check, which is why
 * sdm::HWCSession::CreatePrimaryDisplay() dies with fault addr 0x0 against a
 * kernel that simply lacks those names.
 *
 * The names come from the vendor 4.19 driver, and which DRM object carries
 * them matters as much as the names themselves:
 *
 *   - colour processing blocks are CRTC properties, installed by
 *     sde_color_processing.c as "<block>_V<major version>" built from the
 *     catalog version;
 *   - capabilities, mode_properties, sde_drm_roi_v1, RETIRE_FENCE,
 *     autorefresh, qsync_mode, frame_trigger_mode, topology_name,
 *     topology_control and LP are CONNECTOR properties, installed by
 *     sde_connector_init(); CreatePrimaryDisplay() starts from the connector,
 *     so the same names on the CRTC do not help it at all;
 *   - plane colour/scaler blobs live on the plane.
 *
 * The values are inert: the upstream DPU path does not program vendor colour
 * processing, so an atomic commit that sets one of these is accepted and
 * ignored rather than rejected.  Only the revision the hardware reports is
 * installed, because libsdedrm builds the name from the version it reads back
 * and the per-object attachment budget (DRM_OBJECT_MAX_PROPERTY, 64, shared
 * with the DRM core and dpu1) does not allow for more.
 */

#include <linux/string.h>

#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_property.h>

#include "dpu_kms.h"
#include "dpu_hw_catalog.h"

/* All bridge properties are read-only placeholders (see rationale below). */
#define ALIOTH_SDE_FLAGS (DRM_MODE_PROP_IMMUTABLE)

/* Colour processing, CRTC.  sm8250 reports pcc.version = 0x40000 -> major 4. */
static const char * const alioth_sde_cp_props[] = {
	"SDE_DSPP_PCC_V4",
	"SDE_DSPP_IGC_V4",
	"SDE_DSPP_GAMUT_V5",
	"SDE_DSPP_GC_V2",
	"SDE_DSPP_PA_HSIC_V2",
	"SDE_DSPP_PA_MEMCOL_SKIN_V2",
	"SDE_DSPP_PA_MEMCOL_SKY_V2",
	"SDE_DSPP_PA_MEMCOL_FOLIAGE_V2",
	"SDE_DSPP_PA_MEMCOL_PROT_V2",
	"SDE_DSPP_PA_SIXZONE_V2",
	"SDE_DSPP_PA_DITHER_V2",
	"SDE_DSPP_VLUT_V1",
	"SDE_DSPP_HIST_CTRL_V1",
	"SDE_DSPP_HIST_IRQ_V1",
	"SDE_DSPP_RC_MASK_V1",
	"SDE_VIG_1D_LUT_IGC_V6",
	"SDE_VIG_3D_LUT_GAMUT_V6",
	"SDE_DGM_1D_LUT_GC_V5",
	"SDE_DGM_1D_LUT_IGC_V5",
	"SDE_PP_DITHER_V2",
};

struct alioth_sde_prop {
	const char *name;
	u32 type;
};

/* Connector blob/range properties, from sde_connector_init(). */
static const struct alioth_sde_prop alioth_sde_conn_props[] = {
	{ "capabilities", DRM_MODE_PROP_BLOB },
	{ "mode_properties", DRM_MODE_PROP_BLOB },
	{ "sde_drm_roi_v1", DRM_MODE_PROP_BLOB },
	{ "RETIRE_FENCE", DRM_MODE_PROP_RANGE },
	{ "autorefresh", DRM_MODE_PROP_RANGE },
};

/* Connector enums, member names verbatim from sde_connector.c. */
static const char * const alioth_sde_qsync_mode[] = {
	"none", "continuous", "one_shot",
};
static const char * const alioth_sde_frame_trigger[] = {
	"default", "serialize_frame_trigger", "posted_start",
};
static const char * const alioth_sde_power_mode[] = {
	"ON", "LP1", "LP2", "OFF",
};
static const char * const alioth_sde_topology_control[] = {
	"reserve_lock", "reserve_clear", "dspp", "ds",
};
static const char * const alioth_sde_topology_name[] = {
	"sde_singlepipe", "sde_singlepipe_dsc", "sde_dualpipe",
	"sde_dualpipe_dsc", "sde_dualpipemerge", "sde_dualpipemerge_dsc",
	"sde_dualpipe_dscmerge", "sde_quadpipemerge", "sde_quadpipe_dscmerge",
	"sde_quadpipe_3dmerge_dsc", "sde_ppsplit",
};

static const char * const alioth_sde_plane_blobs[] = {
	"csc_v1", "csc_dma_v1", "scaler_v1", "scaler_v2",
	"smart_dma_v2p5", "sspp_layout", "src_config",
};
static const char * const alioth_sde_security[] = {
	"non_sec", "sec_only", "sec_and_non_sec",
	"non_sec_direct_translation", "sec_direct_translation",
};

/* Vendor 4.19 e_fb_translation_mode, from _sde_plane_install_properties(). */
static const char * const alioth_sde_fb_translation[] = {
	"non_sec", "sec", "non_sec_direct_translation",
	"sec_direct_translation",
};

/*
 * Vendor 4.19 installs the scaler LUT blobs next to the QSEED3 range.  They
 * are containers for userspace LUT data; an empty placeholder is enough for
 * the HAL to find the name.
 */
static const char * const alioth_sde_scaler_luts[] = {
	"lut_ed", "lut_cir", "lut_sep",
};

/* Vendor 4.19 e_multirect_mode: SDE_SSPP_MULTIRECT_NONE/PARALLEL/TIME_MX. */
static const char * const alioth_sde_multirect_mode[] = {
	"none", "parallel", "serial",
};

/*
 * Vendor 4.19 sde_kms_info is a text blob of "key=value\n" lines, built by
 * sde_kms_info_add_keyint().  libsdedrm reads the plane's "capabilities" blob
 * with drmModeGetPropertyBlob() and parses these keys; it looks up
 * max_linewidth/max_upscale/max_downscale/max_horizontal_deci/
 * max_vertical_deci/max_per_pipe_bw/max_per_pipe_bw_high/scaler_step_ver.
 *
 * The values come from the dpu1 catalog rather than a hardcoded table, so
 * they track what this tree actually advertises.  Vendor scales the bandwidth
 * fields by 1000 (sde_hw_catalog.c: sblk->max_per_pipe_bw * 1000LL) and uses
 * DEFAULT_MAX_PER_PIPE_BW = 2400000 kBps when the DT has no override.
 */
#define ALIOTH_MAX_PER_PIPE_BW_KBPS	2400000ULL

static void alioth_sde_add_plane_capabilities(struct drm_plane *plane,
					      const struct dpu_mdss_cfg *catalog,
					      const struct dpu_sspp_sub_blks *sblk)
{
	const struct dpu_caps *caps;
	struct drm_property_blob *blob;
	struct drm_property *prop;
	char buf[1024];
	u32 bw_kbps;
	u32 scaler_ver = 0;
	int len = 0;

	caps = catalog ? catalog->caps : NULL;

	if (sblk && sblk->scaler_blk.len)
		scaler_ver = sblk->scaler_blk.version >> 16;

	bw_kbps = (sblk && sblk->max_per_pipe_bw) ?
		   sblk->max_per_pipe_bw : ALIOTH_MAX_PER_PIPE_BW_KBPS;

	len += scnprintf(buf + len, sizeof(buf) - len, "max_linewidth=%u\n",
			 caps ? caps->max_linewidth : 4096);
	len += scnprintf(buf + len, sizeof(buf) - len, "max_upscale=%u\n",
			 sblk ? sblk->maxupscale : 20);
	len += scnprintf(buf + len, sizeof(buf) - len, "max_downscale=%u\n",
			 sblk ? sblk->maxdwnscale : 4);
	len += scnprintf(buf + len, sizeof(buf) - len, "max_horizontal_deci=%u\n",
			 caps ? caps->max_hdeci_exp : 4);
	len += scnprintf(buf + len, sizeof(buf) - len, "max_vertical_deci=%u\n",
			 caps ? caps->max_vdeci_exp : 4);
	len += scnprintf(buf + len, sizeof(buf) - len, "max_per_pipe_bw=%llu\n",
			 (u64)bw_kbps * 1000ULL);
	len += scnprintf(buf + len, sizeof(buf) - len,
			 "max_per_pipe_bw_high=%llu\n", (u64)bw_kbps * 1000ULL);
	len += scnprintf(buf + len, sizeof(buf) - len, "scaler_step_ver=%u\n",
			 scaler_ver ? scaler_ver : 4);

	blob = drm_property_create_blob(plane->dev, len, buf);
	if (IS_ERR(blob)) {
		DRM_ERROR("failed to create plane capabilities blob\n");
		return;
	}

	/* Attach with the real blob id so drmModeGetPropertyBlob() succeeds. */
	prop = drm_property_create(plane->dev,
				   ALIOTH_SDE_FLAGS | DRM_MODE_PROP_BLOB,
				   "capabilities", 0);
	if (!prop) {
		DRM_ERROR("failed to create plane capabilities property\n");
		return;
	}

	drm_object_attach_property(&plane->base, prop, blob->base.id);
}

/*
 * Every bridge property is IMMUTABLE on purpose.
 *
 * 6.1's __drm_object_property_get_value() routes every non-immutable property
 * of an atomic driver through drm_atomic_get_property() -> the object's
 * .atomic_get_property callback.  Vendor 4.19 SDE implements that callback on
 * connector/crtc/plane (sde_connector_atomic_get_property, ...); dpu1 does not,
 * so the DRM core's fallback returns -EINVAL for each of these properties.
 * The vendor composer then fails GETCONNECTOR / OBJ_GETPROPERTIES with -22 and
 * HWInfoDRM::GetDisplaysStatus() reports -19 before it ever sees the panel.
 *
 * IMMUTABLE makes the core read obj->properties->values[] directly instead,
 * which is exactly these inert placeholders' only backing store.  Vendor 4.19
 * already marks capabilities, mode_properties and topology_name IMMUTABLE;
 * marking the rest as well is the smallest change that keeps these names
 * queryable without growing a full SDE property-state machine in dpu1.
 */

/*
 * A blob property with no size still shows up in the property list and can be
 * queried, which is all libsdedrm needs to build its table.  -1 matches vendor
 * 4.19's msm_property_install_blob() default ("no blob attached").
 */
static struct drm_property *alioth_sde_add_blob(struct drm_device *dev,
						struct drm_mode_object *obj,
						const char *name)
{
	struct drm_property *prop;

	prop = drm_property_create(dev, ALIOTH_SDE_FLAGS | DRM_MODE_PROP_BLOB,
				   name, 0);
	if (!prop) {
		DRM_ERROR("failed to create SDE blob '%s'\n", name);
		return NULL;
	}

	drm_object_attach_property(obj, prop, ~0ULL);

	return prop;
}

static void alioth_sde_add_plain(struct drm_device *dev,
				 struct drm_mode_object *obj,
				 const struct alioth_sde_prop *p)
{
	struct drm_property *prop;

	if (p->type & DRM_MODE_PROP_RANGE)
		prop = drm_property_create_range(dev, ALIOTH_SDE_FLAGS,
						 p->name, 0, U32_MAX);
	else
		prop = drm_property_create(dev, ALIOTH_SDE_FLAGS | p->type,
					   p->name, 0);

	if (!prop) {
		DRM_ERROR("failed to create SDE prop '%s'\n", p->name);
		return;
	}

	drm_object_attach_property(obj, prop, 0);
}

static void alioth_sde_add_enum(struct drm_device *dev,
				struct drm_mode_object *obj, const char *name,
				const char * const *members, unsigned int n)
{
	struct drm_property *prop;
	unsigned int i;

	prop = drm_property_create(dev, ALIOTH_SDE_FLAGS | DRM_MODE_PROP_ENUM,
				   name, n);
	if (!prop) {
		DRM_ERROR("failed to create SDE enum '%s'\n", name);
		return;
	}

	for (i = 0; i < n; i++)
		drm_property_add_enum(prop, i, members[i]);

	drm_object_attach_property(obj, prop, 0);
}

/*
 * Range property with the vendor's own bounds and default, as
 * msm_property_install_range() does.  The generic alioth_sde_add_plain()
 * always uses 0..U32_MAX, which is wrong for the fields whose legal range
 * the HAL checks against (input_fence, the decimation exponents).
 */
static void alioth_sde_add_range(struct drm_device *dev,
				 struct drm_mode_object *obj, const char *name,
				 u64 min, u64 max, u64 init)
{
	struct drm_property *prop;

	prop = drm_property_create_range(dev, ALIOTH_SDE_FLAGS, name, min, max);
	if (!prop) {
		DRM_ERROR("failed to create SDE range '%s'\n", name);
		return;
	}

	drm_object_attach_property(obj, prop, init);
}

/*
 * Colour processing on the CRTC, as sde_cp_crtc_init() does.
 *
 * Every entry is created and attached independently: a single failure must
 * not cost the rest of the table, because the HAL dereferences whatever it
 * looks up and the symptom of a missing entry appears far away from here.
 */
/*
 * The CRTC's "capabilities" blob is where sdm reads the core clock and the
 * bandwidth limits from: HWInfoDRM::GetHWResourceInfo prints "MaxSDEClock"
 * and "Max Bw" straight out of it, and with no blob at all it printed
 * "MaxSDEClock = 0 Hz".  DisplayBase::Init then failed right after
 * "ResourceImpl::RegisterDisplay" with
 *
 *   DisplayBase::Init: Display 32 comp manager registration failed!
 *   HWCDisplay::Init: Display create failed. Error = 10
 *   HWCSession::CreatePrimaryDisplay: Primary display creation has failed! -22
 *
 * i.e. the composer got past is_primary (capabilities blob) and then could
 * not register the display with the composition manager.
 *
 * Keys and units mirror sde_crtc_set_info_blob() in vendor 4.19: bandwidth
 * and IB numbers are kbps * 1000, max_mdp_clk is dpu_core_perf's
 * max_core_clk_rate, and core_clk_ff / comp_ratio_* are decimal strings.
 */
static const char *alioth_sde_qseed_name(u32 qseed_type)
{
	switch (qseed_type) {
	case DPU_SSPP_SCALER_QSEED3:
		return "qseed3";
	case DPU_SSPP_SCALER_QSEED3LITE:
		return "qseed3lite";
	case DPU_SSPP_SCALER_QSEED2:
		return "qseed2";
	default:
		return "none";
	}
}

static void alioth_sde_add_crtc_capabilities(struct drm_crtc *crtc)
{
	struct drm_device *dev = crtc->dev;
	struct msm_drm_private *priv = dev->dev_private;
	struct dpu_kms *dpu_kms = to_dpu_kms(priv->kms);
	const struct dpu_mdss_cfg *catalog = dpu_kms->catalog;
	const struct dpu_caps *caps = catalog->caps;
	const struct dpu_perf_cfg *perf = catalog->perf;
	struct drm_property_blob *blob;
	struct drm_property *prop;
	char buf[1024];
	int len = 0;

	len += scnprintf(buf + len, sizeof(buf) - len, "hw_version=%u\n",
			 dpu_kms->core_rev);
	len += scnprintf(buf + len, sizeof(buf) - len, "max_linewidth=%u\n",
			 caps->max_linewidth);
	len += scnprintf(buf + len, sizeof(buf) - len,
			 "max_blendstages=%u\n", caps->max_mixer_blendstages);
	len += scnprintf(buf + len, sizeof(buf) - len, "has_src_split=%u\n",
			 caps->has_src_split ? 1 : 0);
	len += scnprintf(buf + len, sizeof(buf) - len, "qseed_type=%s\n",
			 alioth_sde_qseed_name(caps->qseed_type));
	if (perf) {
		len += scnprintf(buf + len, sizeof(buf) - len,
				 "max_bandwidth_low=%llu\n",
				 (u64)perf->max_bw_low * 1000ULL);
		len += scnprintf(buf + len, sizeof(buf) - len,
				 "max_bandwidth_high=%llu\n",
				 (u64)perf->max_bw_high * 1000ULL);
		len += scnprintf(buf + len, sizeof(buf) - len,
				 "min_core_ib=%llu\n",
				 (u64)perf->min_core_ib * 1000ULL);
		len += scnprintf(buf + len, sizeof(buf) - len,
				 "min_llcc_ib=%llu\n",
				 (u64)perf->min_llcc_ib * 1000ULL);
		len += scnprintf(buf + len, sizeof(buf) - len,
				 "min_dram_ib=%llu\n",
				 (u64)perf->min_dram_ib * 1000ULL);
		/*
		 * The comp ratios are not a scalar: libsdedrm's
		 * DRMCrtc::ParseCompRatio() splits on spaces and then on '/',
		 * and indexes the resulting vector directly -- a plain "1.0"
		 * throws std::out_of_range and the composer aborts inside
		 * CoreImpl::Init().  Use the exact vendor defaults from
		 * sde_hw_catalog.c (DEFAULT_COMP_RATIO_RT / _NRT) and the
		 * vendor fudge-factor strings.
		 */
		len += scnprintf(buf + len, sizeof(buf) - len,
				 "core_ib_ff=6.0\n");
		len += scnprintf(buf + len, sizeof(buf) - len,
				 "core_clk_ff=1.0\n");
		len += scnprintf(buf + len, sizeof(buf) - len,
				 "comp_ratio_rt=NV12/5/1/1.23 AB24/5/1/1.23 XB24/5/1/1.23\n");
		len += scnprintf(buf + len, sizeof(buf) - len,
				 "comp_ratio_nrt=NV12/5/1/1.25 AB24/5/1/1.25 XB24/5/1/1.25\n");
	}
	len += scnprintf(buf + len, sizeof(buf) - len, "max_mdp_clk=%llu\n",
			 dpu_kms->perf.max_core_clk_rate);

	blob = drm_property_create_blob(dev, len, buf);
	if (IS_ERR(blob)) {
		DRM_ERROR("failed to create crtc capabilities blob\n");
		return;
	}

	prop = drm_property_create(dev, ALIOTH_SDE_FLAGS | DRM_MODE_PROP_BLOB,
				   "capabilities", 0);
	if (!prop) {
		DRM_ERROR("failed to create crtc capabilities property\n");
		return;
	}

	drm_object_attach_property(&crtc->base, prop, blob->base.id);
}

int alioth_sde_install_crtc_props(struct drm_crtc *crtc)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(alioth_sde_cp_props); i++)
		alioth_sde_add_blob(crtc->dev, &crtc->base,
				    alioth_sde_cp_props[i]);

	alioth_sde_add_crtc_capabilities(crtc);

	BUILD_BUG_ON(ARRAY_SIZE(alioth_sde_cp_props) > 40);

	DRM_INFO("installed %zu SDE properties on crtc\n",
		 ARRAY_SIZE(alioth_sde_cp_props));

	return 0;
}

/*
 * The connector's "capabilities" blob has to carry the vendor key=value text,
 * not an empty placeholder.
 *
 * libsdedrm's sde_drm::DRMConnector::ParseCapabilities() walks this blob and
 * sets DRMConnectorInfo::is_primary only when it finds the value "primary"
 * (it compares a 7-char string, see 0x22304 in libsdedrm.so).  With an empty
 * blob is_primary stayed false, sdm::HWCSession::CreatePrimaryDisplay()
 * therefore returned -22 *without logging anything* (its only silent exit is
 * "walked the display map and found no primary"), and HWCSession::Init()
 * jumped into its Deinit() error path, which locks DisplayLocker[0] a second
 * time while Init still holds it -- the composer deadlock.
 *
 * Keys and order mirror dsi_conn_set_info_blob() in the vendor 4.19 tree;
 * only the keys libsdedrm actually reads are emitted (display type, panel
 * name, panel mode, qsync/dfps/dyn bitclk support, mdp_transfer_time_us,
 * panel orientation).  Values come from the k11a panel dtsi: command mode,
 * DSC, no qsync/dfps, first timing's mdp-transfer-time-us = 14000.
 */
#define ALIOTH_PANEL_NAME "xiaomi 38 08 0a cmd mode dsc dsi panel"
#define ALIOTH_CONN_CAPABILITIES			\
	"display type=primary\n"			\
	"panel name=" ALIOTH_PANEL_NAME "\n"		\
	"panel mode=command\n"				\
	"qsync support=false\n"			\
	"dfps support=false\n"				\
	"dyn bitclk support=false\n"			\
	"mdp_transfer_time_us=14000\n"			\
	"panel orientation=0\n"

static void alioth_sde_add_conn_capabilities(struct drm_connector *conn)
{
	struct drm_property_blob *blob;
	struct drm_property *prop;
	int len = (int)strlen(ALIOTH_CONN_CAPABILITIES);

	blob = drm_property_create_blob(conn->dev, len,
					ALIOTH_CONN_CAPABILITIES);
	if (IS_ERR(blob)) {
		DRM_ERROR("failed to create connector capabilities blob\n");
		return;
	}

	prop = drm_property_create(conn->dev,
				   ALIOTH_SDE_FLAGS | DRM_MODE_PROP_BLOB,
				   "capabilities", 0);
	if (!prop) {
		DRM_ERROR("failed to create connector capabilities property\n");
		return;
	}

	/* Real blob id: libsdedrm reads it back with drmModeGetPropertyBlob. */
	drm_object_attach_property(&conn->base, prop, blob->base.id);
}

/*
 * Connector properties, as sde_connector_init() does.  CreatePrimaryDisplay()
 * begins with the connector, so this is where it looks first.
 */
int alioth_sde_install_connector_props(struct drm_connector *conn)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(alioth_sde_conn_props); i++) {
		/* capabilities is built with real content just below */
		if (!strcmp(alioth_sde_conn_props[i].name, "capabilities"))
			continue;
		alioth_sde_add_plain(conn->dev, &conn->base,
				     &alioth_sde_conn_props[i]);
	}

	/*
	 * Only the DSI connector is the primary display.  A second connector
	 * claiming "display type=primary" would make sdm's display map
	 * ambiguous, so the others keep an empty blob.
	 */
	if (conn->connector_type == DRM_MODE_CONNECTOR_DSI)
		alioth_sde_add_conn_capabilities(conn);
	else
		alioth_sde_add_plain(conn->dev, &conn->base,
				     &alioth_sde_conn_props[0]);

	alioth_sde_add_enum(conn->dev, &conn->base, "qsync_mode",
			    alioth_sde_qsync_mode,
			    ARRAY_SIZE(alioth_sde_qsync_mode));
	alioth_sde_add_enum(conn->dev, &conn->base, "frame_trigger_mode",
			    alioth_sde_frame_trigger,
			    ARRAY_SIZE(alioth_sde_frame_trigger));
	alioth_sde_add_enum(conn->dev, &conn->base, "LP",
			    alioth_sde_power_mode,
			    ARRAY_SIZE(alioth_sde_power_mode));
	alioth_sde_add_enum(conn->dev, &conn->base, "topology_control",
			    alioth_sde_topology_control,
			    ARRAY_SIZE(alioth_sde_topology_control));
	alioth_sde_add_enum(conn->dev, &conn->base, "topology_name",
			    alioth_sde_topology_name,
			    ARRAY_SIZE(alioth_sde_topology_name));

	BUILD_BUG_ON(ARRAY_SIZE(alioth_sde_conn_props) + 5 > 40);

	DRM_INFO("installed %zu SDE properties on connector\n",
		 ARRAY_SIZE(alioth_sde_conn_props) + 5);

	return 0;
}

/*
 * Plane properties, as _sde_plane_install_properties() installs them in
 * vendor 4.19.
 *
 * libsdedrm collects the plane property set into a
 * std::map<DRMProperty, tuple<uint64_t, drmModeProperty*>>.  It calls
 * drmModeGetProperty() for each name it knows about and stores the result
 * *without* a NULL check, then dereferences the stored pointer while parsing
 * (DRMPlane::ParseProperties -> DRMPlane::GetTypeInfo, fault addr 0x28 which
 * is the offset of drmModeProperty::count).  A single name that the kernel
 * does not expose is therefore fatal, and the crash reports the same pc no
 * matter which name is missing - which is why several rounds of guessing at
 * blob *contents* could not move it.
 *
 * Order matters for diagnosis, not correctness: the first name in vendor's
 * install sequence that we fail to expose is the one that crashes.
 */
int alioth_sde_install_plane_props(struct drm_plane *plane,
				   const struct dpu_mdss_cfg *catalog,
				   const struct dpu_sspp_sub_blks *sblk)
{
	struct drm_device *dev = plane->dev;
	unsigned int i;

	/*
	 * excl_rect_v1 is installed unconditionally by vendor 4.19 when the
	 * SSPP has SDE_SSPP_EXCL_RECT.  This is the first name in libsdedrm's
	 * plane table, so it is the one the current crash is stuck on.
	 */
	alioth_sde_add_range(dev, &plane->base, "excl_rect_v1", 0, ~0ULL, 0);

	/* Vendor bounds these by the SSPP's decimation exponent. */
	alioth_sde_add_range(dev, &plane->base, "h_decimate", 0,
			     (catalog && catalog->caps) ?
			     catalog->caps->max_hdeci_exp : 4, 0);
	alioth_sde_add_range(dev, &plane->base, "v_decimate", 0,
			     (catalog && catalog->caps) ?
			     catalog->caps->max_vdeci_exp : 4, 0);

	/* Vendor: msm_property_install_range(..., 0, INR_OPEN_MAX, 0, ...). */
	alioth_sde_add_range(dev, &plane->base, "input_fence", 0, 4096, 0);

	/* Vendor: the QSEED3 scaler LUT blobs. */
	for (i = 0; i < ARRAY_SIZE(alioth_sde_scaler_luts); i++)
		alioth_sde_add_blob(dev, &plane->base,
				    alioth_sde_scaler_luts[i]);

	/* Vendor: the rest of the colour/scaler/multirect blobs. */
	for (i = 0; i < ARRAY_SIZE(alioth_sde_plane_blobs); i++)
		alioth_sde_add_blob(dev, &plane->base,
				    alioth_sde_plane_blobs[i]);

	alioth_sde_add_plane_capabilities(plane, catalog, sblk);

	alioth_sde_add_enum(dev, &plane->base, "security_level",
			    alioth_sde_security,
			    ARRAY_SIZE(alioth_sde_security));

	alioth_sde_add_enum(dev, &plane->base, "fb_translation_mode",
			    alioth_sde_fb_translation,
			    ARRAY_SIZE(alioth_sde_fb_translation));

	/* Vendor 4.19 uses an ENUM (none/parallel/serial), not a RANGE. */
	alioth_sde_add_enum(dev, &plane->base, "multirect_mode",
			    alioth_sde_multirect_mode,
			    ARRAY_SIZE(alioth_sde_multirect_mode));

	return 0;
}
