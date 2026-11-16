// SPDX-License-Identifier: MIT
/*
 * HP VISUALIZE-FX5/FX10 classic DRI driver: screen, configs, DRI2
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "main/context.h"
#include "main/formats.h"
#include "main/framebuffer.h"
#include "main/renderbuffer.h"
#include "swrast/s_renderbuffer.h"
#include "util/debug.h"
#include "util/u_memory.h"
#include "utils.h"
#include "GL/internal/dri_interface.h"

#include "visfx_context.h"

/* off by default where a wrong inferred value could hang the card */
const struct visfx_feature_desc visfx_feature_desc[VISFX_F_COUNT] = {
	[VISFX_F_CLEAR] = { "clear", true, true, NULL },
	[VISFX_F_COPYPIX] = { "copypix", true, true, NULL },
	[VISFX_F_DRAWPIX] = { "drawpix", true, true, NULL },
	[VISFX_F_DRAWDEPTH] = { "drawdepth", false, false, "pixel stream register roles, retargeter unit ring" },
	[VISFX_F_BITMAP] = { "bitmap", false, true, "1 bpp expansion command for 32 bpp targets" },
	[VISFX_F_DRAW] = { "draw", false, true, "3D colour binding, window space y direction, plane mask" },
	[VISFX_F_TNL] = { "tnl", false, true, "window space y direction in the 0xc80340 matrix" },
	[VISFX_F_LIGHT] = { "light", false, true, "light vector roles, material scalars, 0xcb0010 bit 0" },
	[VISFX_F_TEX] = { "tex", false, true, "level index base, texel byte order, 1 / 2 byte writers" },
	[VISFX_F_TEX3D] = { "tex3d", true, true, NULL },
	[VISFX_F_COPYTEX] = { "copytex", false, true, "source command 0x40000000, RGB textures only" },
	[VISFX_F_LODCLAMP] = { "lodclamp", false, true, "integral MIN / MAX_LOD as the levels presented (gl-tex-lod.md)" },
	[VISFX_F_DEPTH] = { "depth", false, true, "Z binding 0x9208a4, Z word layout Z24 << 8 | S" },
	[VISFX_F_FASTCLEAR] = { "fastclear", false, true, "fast Z clears by the tag compare (gl-min-depth.md)" },
	[VISFX_F_SCISSOR] = { "scissor", false, true, "clip rectangle 0xe00900 / 0xe00904 layout" },
	[VISFX_F_CULL] = { "cull", false, true, "0xee231c role, facing under the window y flip" },
	[VISFX_F_STIPPLE] = { "stipple", false, true, "pattern row order and bit order" },
	[VISFX_F_FACEFLIP] = { "faceflip", false, false, "test switch: 0xcb0008 bit 27 inverted" },
	[VISFX_F_FOG] = { "fog", false, true, "fog parameter placement in 0xc80e18..28" },
	[VISFX_F_RETARGET] = { "retarget", false, true, "unit ring allocation of the programs" },
	[VISFX_F_MULTIBUF] = { "multibuf", false, true, "3D multi buffer nibble 0xa00808 bits 15..12, distances 0x921194.." },
	[VISFX_F_OCCLUSION] = { "occlusion", false, false, "0xd21184 mode 1, any nonzero result word as passed" },
	[VISFX_F_PACKED] = { "packed", false, true, "packed colour word 0xee235c channel scale" },
};

/* comma separated feature names, "all" for every one but the faceflip test switch */
static unsigned visfx_feature_list(const char *env)
{
	const char *s = getenv(env);
	unsigned mask = 0, f;

	while (s && *s) {
		const size_t len = strcspn(s, ",");

		if (len == 3 && !strncmp(s, "all", 3))
			mask = ((1u << VISFX_F_COUNT) - 1) & ~(1u << VISFX_F_FACEFLIP);
		for (f = 0; f < VISFX_F_COUNT; f++)
			if (strlen(visfx_feature_desc[f].name) == len &&
			    !strncmp(s, visfx_feature_desc[f].name, len))
				mask |= 1u << f;
		s += len + (s[len] == ',');
	}
	return mask;
}

static unsigned visfx_features_init(void)
{
	unsigned f, mask = 0;

	if (env_var_as_boolean("VISFX_NOHW", false))
		return 0;
	for (f = 0; f < VISFX_F_COUNT; f++)
		if (visfx_feature_desc[f].on)
			mask |= 1u << f;
	mask |= visfx_feature_list("VISFX_ENABLE");
	mask &= ~visfx_feature_list("VISFX_DISABLE");
	for (f = 0; env_var_as_boolean("VISFX_DEBUG", false) && f < VISFX_F_COUNT; f++)
		fprintf(stderr, "visfx: %-9s %s %s%s\n", visfx_feature_desc[f].name,
			mask & (1u << f) ? "on " : "off",
			visfx_feature_desc[f].verified ? "verified" : "inferred: ",
			visfx_feature_desc[f].inferred ? visfx_feature_desc[f].inferred : "");
	return mask;
}

static const driOptionDescription visfx_driconf[] = {
	DRI_CONF_SECTION_DEBUG
		DRI_CONF_OPT_B(no_rast, false, "Disable 3D acceleration")
	DRI_CONF_SECTION_END
};

static char *visfx_driconf_get_xml(const char *driver_name)
{
	(void)driver_name;
	return driGetOptionsXml(visfx_driconf, ARRAY_SIZE(visfx_driconf));
}

static const __DRIconfigOptionsExtension visfx_config_options = {
	.base = { __DRI_CONFIG_OPTIONS, 2 },
	.xml = NULL,
	.getXml = visfx_driconf_get_xml,
};

static void visfx_dri2_flush_with_flags(__DRIcontext *dri, __DRIdrawable *drawable,
					unsigned flags, enum __DRI2throttleReason reason)
{
	struct visfx_context *vctx = dri ? dri->driverPrivate : NULL;
	GET_CURRENT_CONTEXT(cur);

	(void)reason;
	if (!vctx || cur != &vctx->ctx)
		return;
	if (flags & __DRI2_FLUSH_CONTEXT)
		FLUSH_VERTICES(cur, 0, 0);
	/* the swapped drawable need not be the current draw buffer */
	if (drawable && (flags & __DRI2_FLUSH_DRAWABLE))
		visfx_flush_drawable(vctx, drawable);
	if (flags & __DRI2_FLUSH_CONTEXT)
		cur->Driver.Flush(cur, 0);
}

static void visfx_dri2_flush(__DRIdrawable *drawable)
{
	GET_CURRENT_CONTEXT(ctx);

	if (ctx)
		visfx_dri2_flush_with_flags(visfx_context(ctx)->dri, drawable,
					    __DRI2_FLUSH_DRAWABLE | __DRI2_FLUSH_CONTEXT,
					    __DRI2_THROTTLE_FLUSHFRONT);
}

static const struct __DRI2flushExtensionRec visfx_flush_extension = {
	.base = { __DRI2_FLUSH, 4 },
	.flush = visfx_dri2_flush,
	.invalidate = dri2InvalidateDrawable,
	.flush_with_flags = visfx_dri2_flush_with_flags,
};

static int visfx_query_renderer_integer(__DRIscreen *psp, int param, unsigned int *value)
{
	struct visfx_screen *vs = psp->driverPrivate;

	switch (param) {
	case __DRI2_RENDERER_VENDOR_ID:
		value[0] = 0x103c;
		return 0;
	case __DRI2_RENDERER_DEVICE_ID:
		value[0] = 0x1008;
		return 0;
	case __DRI2_RENDERER_ACCELERATED:
		value[0] = !!(vs->features & ((1u << VISFX_F_DRAW) | (1u << VISFX_F_TNL)));
		return 0;
	case __DRI2_RENDERER_VIDEO_MEMORY:
		value[0] = vs->card_mem >> 20;
		return 0;
	case __DRI2_RENDERER_UNIFIED_MEMORY_ARCHITECTURE:
		value[0] = 0;
		return 0;
	default:
		return driQueryRendererIntegerCommon(psp, param, value);
	}
}

static int visfx_query_renderer_string(__DRIscreen *psp, int param, const char **value)
{
	(void)psp;
	switch (param) {
	case __DRI2_RENDERER_VENDOR_ID:
		value[0] = "HP";
		return 0;
	case __DRI2_RENDERER_DEVICE_ID:
		value[0] = "VISUALIZE-FX5/FX10";
		return 0;
	default:
		return -1;
	}
}

static const __DRI2rendererQueryExtension visfx_renderer_query_extension = {
	.base = { __DRI2_RENDERER_QUERY, 1 },
	.queryInteger = visfx_query_renderer_integer,
	.queryString = visfx_query_renderer_string,
};

static const __DRIextension *visfx_screen_extensions[] = {
	&dri2ConfigQueryExtension.base,
	&visfx_flush_extension.base,
	&visfx_renderer_query_extension.base,
	&dri2NoErrorExtension.base,
	NULL
};

/*
 * 24 bit TrueColor: 48 image planes, no destination alpha, 24 bit Z (hardware.md); 4 bit
 * stencil as the 0xd21124 / 0xd21120 fields (8 bit host storage); each also with a 16 bit
 * per channel accumulation buffer in host memory, as the HP driver (gl-accum.md)
 */
static const __DRIconfig **visfx_fill_in_modes(bool stereo)
{
	static const GLenum back_buffer_modes[] = { __DRI_ATTRIB_SWAP_UNDEFINED,
						    __DRI_ATTRIB_SWAP_NONE };
	static const uint8_t depth_bits[] = { 0, 24, 24 };
	static const uint8_t stencil_bits[] = { 0, 0, VISFX_STENCIL_BITS };
	static const uint8_t msaa_samples[] = { 0 };
	__DRIconfig **configs;

	configs = driCreateConfigs(VISFX_FORMAT_XRGB, depth_bits, stencil_bits,
				   ARRAY_SIZE(depth_bits), back_buffer_modes,
				   ARRAY_SIZE(back_buffer_modes), msaa_samples,
				   ARRAY_SIZE(msaa_samples), GL_TRUE, GL_FALSE);
	/* quad buffered stereo: the double buffered depth 24 configs with right eye buffers */
	if (configs && stereo) {
		static const uint8_t st_depth[] = { 24, 24 };
		static const uint8_t st_stencil[] = { 0, VISFX_STENCIL_BITS };
		static const GLenum st_db[] = { __DRI_ATTRIB_SWAP_UNDEFINED };
		__DRIconfig **st = driCreateConfigs(VISFX_FORMAT_XRGB, st_depth, st_stencil,
						    ARRAY_SIZE(st_depth), st_db, ARRAY_SIZE(st_db),
						    msaa_samples, ARRAY_SIZE(msaa_samples), GL_TRUE,
						    GL_FALSE);
		unsigned i;

		for (i = 0; st && st[i]; i++)
			st[i]->modes.stereoMode = GL_TRUE;
		configs = driConcatConfigs(configs, st);
	}
	if (!configs)
		fprintf(stderr, "visfx: error creating FBConfigs\n");
	return (const __DRIconfig **)configs;
}

static const __DRIconfig **visfx_init_screen(__DRIscreen *driScreen)
{
	struct visfx_screen *vs;
	drmVersionPtr version;
	uint64_t v;

	version = drmGetVersion(driScreen->fd);
	if (!version || strcmp(version->name, "visfx")) {
		if (version)
			drmFreeVersion(version);
		return NULL;
	}
	drmFreeVersion(version);
	vs = calloc(1, sizeof(*vs));
	if (!vs)
		return NULL;
	vs->dri = driScreen;
	vs->fd = driScreen->fd;
	simple_mtx_init(&vs->submit_lock, mtx_plain);
	if (visfx_getparam(vs->fd, VISFX_PARAM_STI_ID, &vs->sti_id) ||
	    visfx_getparam(vs->fd, VISFX_PARAM_WIDTH, &vs->width) ||
	    visfx_getparam(vs->fd, VISFX_PARAM_HEIGHT, &vs->height) ||
	    visfx_getparam(vs->fd, VISFX_PARAM_MAX_SUBMIT_DW, &vs->max_submit_dw)) {
		fprintf(stderr, "visfx: kernel driver without parameters\n");
		simple_mtx_destroy(&vs->submit_lock);
		free(vs);
		return NULL;
	}
	if (vs->sti_id != 0x35acda30)
		fprintf(stderr, "visfx: STI graphics ID 0x%08llx, not FX5/FX10\n",
			(unsigned long long)vs->sti_id);
	if (visfx_getparam(vs->fd, VISFX_PARAM_CARD_MEM, &vs->card_mem))
		vs->card_mem = 0;
	vs->stereo = !visfx_getparam(vs->fd, VISFX_PARAM_STEREO_BUFFERS, &v) && v;
	if (visfx_getparam(vs->fd, VISFX_PARAM_STATIC_BMAP(2), &vs->clip_bmap))
		vs->clip_bmap = 0;
	if (visfx_getparam(vs->fd, VISFX_PARAM_SCREEN_BMAP, &vs->screen_bmap) ||
	    visfx_getparam(vs->fd, VISFX_PARAM_SCREEN_FMT, &vs->screen_fmt))
		vs->screen_bmap = vs->screen_fmt = 0;
	vs->features = visfx_features_init();
	snprintf(vs->renderer, sizeof(vs->renderer), "Mesa DRI HP VISUALIZE-FX5/FX10 (%u MiB)",
		 (unsigned)(vs->card_mem >> 20));

	driParseOptionInfo(&vs->optionCache, visfx_driconf, ARRAY_SIZE(visfx_driconf));
	driScreen->driverPrivate = vs;
	driScreen->extensions = visfx_screen_extensions;
	/* OpenGL 1.1 of the HP driver, Mesa's base level 1.2 */
	driScreen->max_gl_compat_version = 12;
	return visfx_fill_in_modes(vs->stereo);
}

static void visfx_destroy_screen(__DRIscreen *driScreen)
{
	struct visfx_screen *vs = driScreen->driverPrivate;

	if (!vs)
		return;
	driDestroyOptionInfo(&vs->optionCache);
	simple_mtx_destroy(&vs->submit_lock);
	free(vs);
	driScreen->driverPrivate = NULL;
}

static GLboolean visfx_create_buffer(__DRIscreen *driScreen, __DRIdrawable *drawable,
				     const struct gl_config *visual, GLboolean is_pixmap)
{
	struct gl_framebuffer *fb;
	struct visfx_renderbuffer *vrb;

	/* GLX pixmaps: the DDX hands out their CARD object as the DRI2 front */
	(void)driScreen;
	(void)is_pixmap;
	fb = CALLOC_STRUCT(gl_framebuffer);
	if (!fb)
		return GL_FALSE;
	_mesa_initialize_window_framebuffer(fb, visual);

	vrb = visfx_create_winsys_renderbuffer(VISFX_FORMAT_XRGB);
	if (!vrb)
		goto fail;
	_mesa_attach_and_own_rb(fb, BUFFER_FRONT_LEFT, &vrb->base.Base);
	if (visual->doubleBufferMode) {
		vrb = visfx_create_winsys_renderbuffer(VISFX_FORMAT_XRGB);
		if (!vrb)
			goto fail;
		_mesa_attach_and_own_rb(fb, BUFFER_BACK_LEFT, &vrb->base.Base);
	}
	/* right eye: DRI2 FrontRight / BackRight like the left ones */
	if (visual->stereoMode) {
		vrb = visfx_create_winsys_renderbuffer(VISFX_FORMAT_XRGB);
		if (!vrb)
			goto fail;
		_mesa_attach_and_own_rb(fb, BUFFER_FRONT_RIGHT, &vrb->base.Base);
		if (visual->doubleBufferMode) {
			vrb = visfx_create_winsys_renderbuffer(VISFX_FORMAT_XRGB);
			if (!vrb)
				goto fail;
			_mesa_attach_and_own_rb(fb, BUFFER_BACK_RIGHT, &vrb->base.Base);
		}
	}
	if (visual->depthBits) {
		vrb = visfx_create_ds_renderbuffer(visual->stencilBits ? GL_DEPTH24_STENCIL8_EXT
								       : GL_DEPTH_COMPONENT24);
		if (!vrb)
			goto fail;
		_mesa_attach_and_own_rb(fb, BUFFER_DEPTH, &vrb->base.Base);
		if (visual->stencilBits)
			_mesa_attach_and_reference_rb(fb, BUFFER_STENCIL, &vrb->base.Base);
	}
	/* glAccum by Mesa on the host: read back / written through the mapped colour buffers */
	if (visual->accumRedBits)
		_swrast_add_soft_renderbuffers(fb, GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE, GL_FALSE);
	drawable->driverPrivate = fb;
	return GL_TRUE;
fail:
	_mesa_reference_framebuffer(&fb, NULL);
	return GL_FALSE;
}

static void visfx_destroy_buffer(__DRIdrawable *drawable)
{
	_mesa_reference_framebuffer((struct gl_framebuffer **)&drawable->driverPrivate, NULL);
}

static const struct __DriverAPIRec visfx_driver_api = {
	.InitScreen = visfx_init_screen,
	.DestroyScreen = visfx_destroy_screen,
	.CreateContext = visfx_create_context,
	.DestroyContext = visfx_destroy_context,
	.CreateBuffer = visfx_create_buffer,
	.DestroyBuffer = visfx_destroy_buffer,
	.MakeCurrent = visfx_make_current,
	.UnbindContext = visfx_unbind_context,
};

static const struct __DRIDriverVtableExtensionRec visfx_vtable = {
	.base = { __DRI_DRIVER_VTABLE, 1 },
	.vtable = &visfx_driver_api,
};

static const __DRIextension *visfx_driver_extensions[] = {
	&driCoreExtension.base,
	&driDRI2Extension.base,
	&visfx_config_options.base,
	&visfx_vtable.base,
	NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_visfx(void)
{
	globalDriverAPI = &visfx_driver_api;
	return visfx_driver_extensions;
}
