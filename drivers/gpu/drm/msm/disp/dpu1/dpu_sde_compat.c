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

/* Vendor 4.19 e_multirect_mode: SDE_SSPP_MULTIRECT_NONE/PARALLEL/TIME_MX. */
static const char * const alioth_sde_multirect_mode[] = {
	"none", "parallel", "serial",
};

/*
 * Vendor 4.19 sde_kms_info is a text blob of "key=value\n" lines.  The
 * composer's DRMPlane::GetTypeInfo()/ParseProperties() reads the plane's
 * "capabilities" blob with drmModeGetPropertyBlob() and looks up keys such as
 * scaler_step_ver/max_linewidth/max_per_pipe_bw.  A missing or empty blob
 * makes it dereference NULL (fault addr 0x28).  Emit the keys dpu1 can supply
 * so the HAL finds real values instead of crashing.
 */
static void alioth_sde_add_plane_capabilities(struct drm_plane *plane)
{
	struct drm_property_blob *blob;
	char buf[1024];
	int len = 0;

	/* sm8250 SSPP limits; the HAL only uses these to pick pipe types. */
	len += scnprintf(buf + len, sizeof(buf) - len, "max_linewidth=%u\n", 4096);
	len += scnprintf(buf + len, sizeof(buf) - len, "max_upscale=%u\n", 20);
	len += scnprintf(buf + len, sizeof(buf) - len, "max_downscale=%u\n", 4);
	len += scnprintf(buf + len, sizeof(buf) - len,
			 "max_per_pipe_bw=%llu\n", 8000000000ULL);
	len += scnprintf(buf + len, sizeof(buf) - len,
			 "scaler_step_ver=%u\n", 4);

	blob = drm_property_create_blob(plane->dev, len, buf);
	if (IS_ERR(blob)) {
		DRM_ERROR("failed to create plane capabilities blob\n");
		return;
	}

	/* Attach with the real blob id so drmModeGetPropertyBlob() succeeds. */
	{
		struct drm_property *prop;

		prop = drm_property_create(plane->dev,
					   ALIOTH_SDE_FLAGS | DRM_MODE_PROP_BLOB,
					   "capabilities", 0);
		if (prop)
			drm_object_attach_property(&plane->base, prop,
						   blob->base.id);
	}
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
 * Colour processing on the CRTC, as sde_cp_crtc_init() does.
 *
 * Every entry is created and attached independently: a single failure must
 * not cost the rest of the table, because the HAL dereferences whatever it
 * looks up and the symptom of a missing entry appears far away from here.
 */
int alioth_sde_install_crtc_props(struct drm_crtc *crtc)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(alioth_sde_cp_props); i++)
		alioth_sde_add_blob(crtc->dev, &crtc->base,
				    alioth_sde_cp_props[i]);

	BUILD_BUG_ON(ARRAY_SIZE(alioth_sde_cp_props) > 40);

	DRM_INFO("installed %zu SDE properties on crtc\n",
		 ARRAY_SIZE(alioth_sde_cp_props));

	return 0;
}

/*
 * Connector properties, as sde_connector_init() does.  CreatePrimaryDisplay()
 * begins with the connector, so this is where it looks first.
 */
int alioth_sde_install_connector_props(struct drm_connector *conn)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(alioth_sde_conn_props); i++)
		alioth_sde_add_plain(conn->dev, &conn->base,
				     &alioth_sde_conn_props[i]);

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
 * Plane colour and scaler blobs.  dpu1 already attaches zpos, alpha,
 * blend_mode, rotation and the damage clips, so only the vendor-specific
 * names are added here.
 */
int alioth_sde_install_plane_props(struct drm_plane *plane)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(alioth_sde_plane_blobs); i++)
		alioth_sde_add_blob(plane->dev, &plane->base,
				    alioth_sde_plane_blobs[i]);

	/* Vendor installs "capabilities" first, with a real kms_info blob. */
	alioth_sde_add_plane_capabilities(plane);

	alioth_sde_add_enum(plane->dev, &plane->base, "security_level",
			    alioth_sde_security,
			    ARRAY_SIZE(alioth_sde_security));
	/* Vendor 4.19 uses an ENUM (none/parallel/serial), not a RANGE. */
	alioth_sde_add_enum(plane->dev, &plane->base, "multirect_mode",
			    alioth_sde_multirect_mode,
			    ARRAY_SIZE(alioth_sde_multirect_mode));

	return 0;
}
