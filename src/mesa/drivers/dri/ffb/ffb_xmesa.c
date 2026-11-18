/*
 *
 * GLX Hardware Device Driver for Sun Creator/Creator3D
 * Copyright (C) 2000, 2001 David S. Miller
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * DAVID MILLER, OR ANY OTHER CONTRIBUTORS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE
 * OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 *
 *    David S. Miller <davem@redhat.com>
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "drm-uapi/ffb_drm.h"
#include "main/api_exec.h"
#include "main/context.h"
#include "main/extensions.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/renderbuffer.h"
#include "main/state.h"
#include "main/version.h"
#include "main/vtxfmt.h"
#include "util/debug.h"
#include "util/driconf.h"
#include "util/u_memory.h"

#include "swrast/swrast.h"
#include "swrast/s_renderbuffer.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "vbo/vbo.h"
#include "drivers/common/driverfuncs.h"
#include "drivers/common/meta.h"

#include "utils.h"
#include "dri_imaging.h"
#include "GL/internal/dri_interface.h"

#include "ffb_xmesa.h"
#include "ffb_context.h"
#include "ffb_dd.h"
#include "ffb_span.h"
#include "ffb_vb.h"
#include "ffb_tris.h"
#include "ffb_lines.h"
#include "ffb_points.h"
#include "ffb_state.h"
#include "ffb_afb.h"

/* Elite3D: the float processors first, the host pipeline as fallback */
static const struct tnl_pipeline_stage *ffb_afb_pipeline[] = {
	&_ffb_afb_tcl_stage,
	&_tnl_vertex_transform_stage,
	&_tnl_normal_transform_stage,
	&_tnl_lighting_stage,
	&_tnl_fog_coordinate_stage,
	&_tnl_texgen_stage,
	&_tnl_texture_transform_stage,
	&_tnl_point_attenuation_stage,
	&_tnl_render_stage,
	NULL,
};

struct ffb_framebuffer {
	struct gl_framebuffer base;
	struct ffb_renderbuffer *color_rb[2];	/* front, back */
	struct ffb_renderbuffer *depth_rb;
	struct ffb_renderbuffer *stencil_rb;	/* Y of the depth view */
};

static int
ffbGetParam(int fd, uint32_t param, uint64_t *value)
{
	struct drm_ffb_getparam gp;

	memset(&gp, 0, sizeof(gp));
	gp.param = param;
	if (drmIoctl(fd, DRM_IOCTL_FFB_GETPARAM, &gp))
		return -errno;
	*value = gp.value;
	return 0;
}

static const __DRIconfig **
ffbFillInModes(const ffbScreenPrivate *ffbScreen)
{
	/* Swaps flip the WID buffer select, the old back buffer is
	 * undefined afterwards.
	 */
	static const GLenum back_buffer_modes[] = {
		__DRI_ATTRIB_SWAP_NONE, __DRI_ATTRIB_SWAP_UNDEFINED
	};
	/* Z is 28 bits in plane C, Mesa uses the top 24 (Z24X8; GL counts
	 * on depth bits a 32 bit int can shift).  The Elite3D has 4 stencil
	 * bits on top, otherwise stencil and boards without Z buffer are
	 * handled in software.
	 */
	static const uint8_t depth_hw[] = { 0, 24, 24 };
	static const uint8_t depth_sw[] = { 0, 24, 24 };
	static const uint8_t stencil_sw[] = { 0, 0, 8 };
	static const uint8_t stencil_hw[] = { 0, 0, 4 };
	uint8_t msaa_samples_array[1] = { 0 };
	__DRIconfig **configs;
	const bool z = ffbScreen->caps & FFB_CAP_Z_BUFFER;
	const bool db = ffbScreen->caps & FFB_CAP_DOUBLE_BUFFER;
	const bool hws = z && (ffbScreen->caps & FFB_CAP_STENCIL);

	configs = driCreateConfigs(MESA_FORMAT_R8G8B8X8_UNORM,
				   z ? depth_hw : depth_sw,
				   hws ? stencil_hw : stencil_sw,
				   ARRAY_SIZE(stencil_sw),
				   back_buffer_modes,
				   db ? ARRAY_SIZE(back_buffer_modes) : 1,
				   msaa_samples_array,
				   ARRAY_SIZE(msaa_samples_array),
				   GL_TRUE, GL_FALSE);
	if (configs == NULL)
		fprintf(stderr, "[%s:%u] Error creating FBConfig!\n",
			__func__, __LINE__);

	return (const __DRIconfig **) configs;
}

static void
ffbDRI2Flush(__DRIdrawable *drawable)
{
	ffbContextPtr fmesa;

	if (!drawable->driContextPriv || !drawable->driContextPriv->driverPrivate)
		return;

	fmesa = (ffbContextPtr) drawable->driContextPriv->driverPrivate;
	fmesa->glCtx.Driver.Flush(&fmesa->glCtx, 0);
	/* a swap may exchange the planes: cleared contents are unknown */
	fmesa->hw_gen++;
	/* back to hardware after a frame without software needs */
	if (!fmesa->sw_used && (fmesa->bad_fragment_attrs & FFB_BADATTR_STICKY))
		FALLBACK(&fmesa->glCtx, FFB_BADATTR_STICKY, GL_FALSE);
	fmesa->sw_used = GL_FALSE;
}

static const struct __DRI2flushExtensionRec ffbFlushExtension = {
	.base = { __DRI2_FLUSH, 3 },

	.flush               = ffbDRI2Flush,
	.invalidate          = dri2InvalidateDrawable,
};

static int
ffbQueryRendererInteger(__DRIscreen *psp, int param, unsigned int *value)
{
	switch (param) {
	case __DRI2_RENDERER_VENDOR_ID:
	case __DRI2_RENDERER_DEVICE_ID:
		/* UPA board without PCI IDs */
		value[0] = 0xffffffff;
		return 0;
	case __DRI2_RENDERER_ACCELERATED:
		value[0] = 1;
		return 0;
	case __DRI2_RENDERER_VIDEO_MEMORY:
		value[0] = 0;
		return 0;
	case __DRI2_RENDERER_UNIFIED_MEMORY_ARCHITECTURE:
		value[0] = 0;
		return 0;
	default:
		return driQueryRendererIntegerCommon(psp, param, value);
	}
}

static int
ffbQueryRendererString(__DRIscreen *psp, int param, const char **value)
{
	ffbScreenPrivate *ffbScreen = psp->driverPrivate;

	switch (param) {
	case __DRI2_RENDERER_VENDOR_ID:
		value[0] = "David S. Miller";
		return 0;
	case __DRI2_RENDERER_DEVICE_ID:
		value[0] = ffbGetRendererString(ffbScreen);
		return 0;
	default:
		return -1;
	}
}

static const __DRI2rendererQueryExtension ffbRendererQueryExtension = {
	.base = { __DRI2_RENDERER_QUERY, 1 },

	.queryInteger        = ffbQueryRendererInteger,
	.queryString         = ffbQueryRendererString
};

/* drirc options: the fast paths are the defaults on this card */
static const driOptionDescription ffb_driconf[] = {
	DRI_CONF_SECTION_PERFORMANCE
		DRI_CONF_OPT_B(ffb_tcl, true,
			       "Transform, light and texture on the Elite3D geometry engine")
		DRI_CONF_OPT_B(ffb_tex_batch, true,
			       "Merge consecutive textured draws into one tile pass")
		DRI_CONF_OPT_B(ffb_tex_strips, true,
			       "Send textured pieces of one tile as strips")
	DRI_CONF_SECTION_END
	DRI_CONF_SECTION_QUALITY
		DRI_CONF_OPT_I(ffb_tex_lod_bias, 1, 0, 4,
			       "Texture levels coarser by this many: fewer tile pieces")
		DRI_CONF_OPT_B(ffb_tex_lod_exact, false,
			       "GL's texture levels for triangles without perspective")
		DRI_CONF_OPT_B(ffb_tex32, false,
			       "8 bit per channel texture tiles for all textures")
		DRI_CONF_OPT_B(ffb_tex_pyramid, false,
			       "Mipmap per pixel inside a tile, downloads the coarser levels")
	DRI_CONF_SECTION_END
};

static char *
ffb_driconf_get_xml(const char *driver_name)
{
	return driGetOptionsXml(ffb_driconf, ARRAY_SIZE(ffb_driconf));
}

static const __DRIconfigOptionsExtension ffb_config_options = {
	.base = { __DRI_CONFIG_OPTIONS, 2 },
	.xml = NULL,
	.getXml = ffb_driconf_get_xml,
};

static const __DRIextension *ffbScreenExtensions[] = {
	&dri2ConfigQueryExtension.base,
	&ffbFlushExtension.base,
	&ffbRendererQueryExtension.base,
	&dri2NoErrorExtension.base,
	NULL
};

static void
ffbDestroyScreen(__DRIscreen *sPriv)
{
	ffbScreenPrivate *ffbScreen = sPriv->driverPrivate;

	if (!ffbScreen)
		return;

	ffb_bo_manager_fini(&ffbScreen->bom);
	ffbAfbFreeTileCaches(ffbScreen->tilecaches);
	driDestroyOptionInfo(&ffbScreen->optionCache);
	free(ffbScreen);
	sPriv->driverPrivate = NULL;
}

static const __DRIconfig **
ffbInitScreen(__DRIscreen *sPriv)
{
	ffbScreenPrivate *ffbScreen;
	uint64_t board = 0, caps = 0, width = 0, height = 0;

	if (ffbGetParam(sPriv->fd, FFB_PARAM_BOARD, &board) ||
	    ffbGetParam(sPriv->fd, FFB_PARAM_CAPS, &caps) ||
	    ffbGetParam(sPriv->fd, FFB_PARAM_WIDTH, &width) ||
	    ffbGetParam(sPriv->fd, FFB_PARAM_HEIGHT, &height)) {
		fprintf(stderr, "ffb: kernel driver without DRI2 support\n");
		return NULL;
	}

	ffbScreen = calloc(1, sizeof(*ffbScreen));
	if (!ffbScreen)
		return NULL;

	ffbScreen->sPriv = sPriv;
	ffbScreen->board = board;
	ffbScreen->caps = caps;
	ffbScreen->width = width;
	ffbScreen->height = height;
	sPriv->driverPrivate = ffbScreen;

	if (!ffb_bo_manager_init(&ffbScreen->bom, sPriv->fd)) {
		free(ffbScreen);
		sPriv->driverPrivate = NULL;
		return NULL;
	}

	ffbDDLinefuncInit();
	ffbDDPointfuncInit();

	driParseOptionInfo(&ffbScreen->optionCache, ffb_driconf,
			   ARRAY_SIZE(ffb_driconf));

	sPriv->extensions = ffbScreenExtensions;
	sPriv->max_gl_compat_version = 13;

	return ffbFillInModes(ffbScreen);
}

/* Create and initialize the Mesa and driver specific context data */
static GLboolean
ffbCreateContext(gl_api api,
		 const struct gl_config *mesaVis,
		 __DRIcontext *driContextPriv,
		 const struct __DriverContextConfig *ctx_config,
		 unsigned *error,
		 void *sharedContextPrivate)
{
	__DRIscreen *sPriv = driContextPriv->driScreenPriv;
	ffbScreenPrivate *ffbScreen = sPriv->driverPrivate;
	struct dd_function_table functions;
	struct gl_context *ctx, *shareCtx;
	struct drm_ffb_ctx kctx;
	ffbContextPtr fmesa;
	char *debug;

	if (ctx_config->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
		*error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
		return GL_FALSE;
	}

	if (ctx_config->attribute_mask) {
		*error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
		return GL_FALSE;
	}

	/* The kernel keeps the register state of each context */
	memset(&kctx, 0, sizeof(kctx));
	if (drmIoctl(sPriv->fd, DRM_IOCTL_FFB_CTX_CREATE, &kctx)) {
		*error = __DRI_CTX_ERROR_NO_MEMORY;
		return GL_FALSE;
	}

	fmesa = align_calloc(sizeof(*fmesa), 16);
	if (!fmesa) {
		drmIoctl(sPriv->fd, DRM_IOCTL_FFB_CTX_DESTROY, &kctx);
		*error = __DRI_CTX_ERROR_NO_MEMORY;
		return GL_FALSE;
	}

	fmesa->ffbScreen = ffbScreen;
	fmesa->driContext = driContextPriv;
	fmesa->kctx = kctx.ctx_id;
	driParseConfigFiles(&fmesa->optionCache, &ffbScreen->optionCache,
			    sPriv->myNum, "ffb", NULL, NULL, NULL, 0, NULL, 0);
	ffb_cmdbuf_init(&fmesa->cmdbuf);

	_mesa_init_driver_functions(&functions);
	_tnl_init_driver_draw_function(&functions);
	ffbDDInitDriverFuncs(&functions);
	ffbInitRenderbufferFuncs(&functions);

	if (sharedContextPrivate)
		shareCtx = &((ffbContextPtr) sharedContextPrivate)->glCtx;
	else
		shareCtx = NULL;

	if (!_mesa_initialize_context(&fmesa->glCtx, api, mesaVis, shareCtx,
				      &functions)) {
		drmIoctl(sPriv->fd, DRM_IOCTL_FFB_CTX_DESTROY, &kctx);
		driDestroyOptionCache(&fmesa->optionCache);
		align_free(fmesa);
		*error = __DRI_CTX_ERROR_NO_MEMORY;
		return GL_FALSE;
	}

	ctx = &fmesa->glCtx;
	driContextPriv->driverPrivate = fmesa;
	driContextSetFlags(ctx, ctx_config->flags);

	_mesa_meta_init(ctx);

	/* Points up to 11 pixels on the Elite3D geometry engine, wide aliased
	 * points and lines as hardware quads, smooth ones in software
	 */
	ctx->Const.MinPointSize = 1.0;
	ctx->Const.MinPointSizeAA = 1.0;
	ctx->Const.MaxPointSize = 11.0;
	ctx->Const.MaxPointSizeAA = 11.0;
	ctx->Const.MinLineWidth = 1.0;
	ctx->Const.MinLineWidthAA = 1.0;
	ctx->Const.MaxLineWidth = 10.0;
	ctx->Const.MaxLineWidthAA = 10.0;
	ctx->Const.LineWidthGranularity = 1.0;

	ctx->Const.MaxDrawBuffers = 1;

	/* One texture unit plus the Elite3D lightmap emulation of a second */
	if (FFB_IS_AFB(ffbScreen) && (ffbScreen->caps & FFB_CAP_FLOATS)) {
		ctx->Const.MaxTextureUnits = 2;
		ctx->Const.MaxTextureCoordUnits = 2;
	}
	ctx->Const.MaxColorAttachments = 1;

	/* textures are rendered by swrast from system memory */
	ctx->Const.Max3DTextureLevels = 9;

	/* Instead of having GCC emit these constants a zillion times
	 * everywhere in the driver, put them here.
	 */
	fmesa->ffb_2_30_fixed_scale           = __FFB_2_30_FIXED_SCALE;
	fmesa->ffb_one_over_2_30_fixed_scale  = (1.0 / __FFB_2_30_FIXED_SCALE);
	fmesa->ffb_16_16_fixed_scale          = __FFB_16_16_FIXED_SCALE;
	fmesa->ffb_one_over_16_16_fixed_scale = (1.0 / __FFB_16_16_FIXED_SCALE);
	fmesa->ffb_ubyte_color_scale          = 255.0f;
	fmesa->ffb_zero			      = 0.0f;

	fmesa->debugFallbacks = GL_FALSE;
	debug = getenv("LIBGL_DEBUG");
	if (debug && strstr(debug, "fallbacks"))
		fmesa->debugFallbacks = GL_TRUE;

	/* Initialize the software rasterizer and helper modules. */
	_swrast_CreateContext(ctx);
	_vbo_CreateContext(ctx, false);
	_tnl_CreateContext(ctx);
	_swsetup_CreateContext(ctx);

	/* The vertex setup uses the projected coordinates */
	_tnl_need_projected_coords(ctx, GL_TRUE);
	/* display list prims in one pipeline run: one texture tile pass */
	TNL_CONTEXT(ctx)->MergeContiguousPrims = GL_TRUE;

	ffbDDInitStateFuncs(ctx);
	ffbDDInitSpanFuncs(ctx);
	ffbDDInitRenderFuncs(ctx);
	ffbInitVB(ctx);
	ffbDDInitContextHwState(ctx);
	ffbAfbInit(ctx);
	if (fmesa->afb.tcl) {
		_tnl_destroy_pipeline(ctx);
		_tnl_install_pipeline(ctx, ffb_afb_pipeline);
	}

	if (!fmesa->verts) {
		*error = __DRI_CTX_ERROR_NO_MEMORY;
		goto fail;
	}

	if (getenv("LIBGL_SOFTWARE_RENDERING"))
		FALLBACK(ctx, FFB_BADATTR_SWONLY, GL_TRUE);

	if (ffbScreen->caps & FFB_CAP_PICK) {
		ctx->Extensions.ARB_occlusion_query = GL_TRUE;
		ctx->Extensions.ARB_occlusion_query2 = GL_TRUE;
	}
	_mesa_override_extensions(ctx);
	_mesa_compute_version(ctx);
	if (ctx->Version < ctx_config->major_version * 10 +
			   ctx_config->minor_version) {
		*error = __DRI_CTX_ERROR_BAD_VERSION;
		goto fail;
	}

	/* Exec table initialization requires the version to be computed */
	_mesa_initialize_dispatch_tables(ctx);
	_mesa_initialize_vbo_vtxfmt(ctx);
	/* the imaging subset of Sun's extension list (FFB_IMAGING=0: off) */
	if (env_var_as_boolean("FFB_IMAGING", true))
		fmesa->imaging = dri_imaging_init(ctx);

	*error = __DRI_CTX_ERROR_SUCCESS;
	return GL_TRUE;

fail:
	driContextPriv->driverPrivate = NULL;
	ffbFreeVB(ctx);
	_swsetup_DestroyContext(ctx);
	_tnl_DestroyContext(ctx);
	_vbo_DestroyContext(ctx);
	_swrast_DestroyContext(ctx);
	_mesa_meta_free(ctx);
	_mesa_free_context_data(ctx, true);
	ffbAfbFini(fmesa);
	ffb_cmdbuf_fini(&fmesa->cmdbuf);
	driDestroyOptionCache(&fmesa->optionCache);
	drmIoctl(sPriv->fd, DRM_IOCTL_FFB_CTX_DESTROY, &kctx);
	align_free(fmesa);
	return GL_FALSE;
}

static void
ffbDestroyContext(__DRIcontext *driContextPriv)
{
	ffbContextPtr fmesa = (ffbContextPtr) driContextPriv->driverPrivate;
	__DRIscreen *sPriv = driContextPriv->driScreenPriv;
	GET_CURRENT_CONTEXT(cur);
	struct drm_ffb_ctx kctx;
	struct gl_context *ctx;

	if (!fmesa)
		return;

	ctx = &fmesa->glCtx;

	if (cur == ctx) {
		ffbSyncSoftware(fmesa);
		ffbFlushCmdBuf(fmesa);
	}

	_mesa_meta_free(ctx);

	if (cur == ctx)
		_mesa_make_current(NULL, NULL, NULL);

	ffbFreeVB(ctx);

	_swsetup_DestroyContext(ctx);
	_tnl_DestroyContext(ctx);
	_vbo_DestroyContext(ctx);
	_swrast_DestroyContext(ctx);
	if (fmesa->imaging)
		dri_imaging_destroy(ctx);

	/* free the Mesa context data */
	_mesa_free_context_data(ctx, true);

	ffbAfbFini(fmesa);
	ffb_cmdbuf_fini(&fmesa->cmdbuf);
	driDestroyOptionCache(&fmesa->optionCache);

	memset(&kctx, 0, sizeof(kctx));
	kctx.ctx_id = fmesa->kctx;
	drmIoctl(sPriv->fd, DRM_IOCTL_FFB_CTX_DESTROY, &kctx);

	align_free(fmesa);
	driContextPriv->driverPrivate = NULL;
}

/* Create and initialize the Mesa and driver specific pixmap buffer data */
static GLboolean
ffbCreateBuffer(__DRIscreen *driScrnPriv,
		__DRIdrawable *driDrawPriv,
		const struct gl_config *mesaVis,
		GLboolean isPixmap)
{
	ffbScreenPrivate *ffbScreen = driScrnPriv->driverPrivate;
	const GLboolean hwDepth = mesaVis->depthBits > 0 &&
				  (ffbScreen->caps & FFB_CAP_Z_BUFFER);
	const GLboolean hwStencil = hwDepth && mesaVis->stencilBits > 0 &&
				    (ffbScreen->caps & FFB_CAP_STENCIL);
	struct ffb_framebuffer *ffb;

	/* Rendering is limited to window IDs, pixmaps have none */
	if (isPixmap)
		return GL_FALSE;

	ffb = CALLOC_STRUCT(ffb_framebuffer);
	if (!ffb)
		return GL_FALSE;

	_mesa_initialize_window_framebuffer(&ffb->base, mesaVis);

	ffb->color_rb[0] = ffb_create_renderbuffer(MESA_FORMAT_R8G8B8X8_UNORM,
						   driDrawPriv);
	_mesa_attach_and_own_rb(&ffb->base, BUFFER_FRONT_LEFT,
				&ffb->color_rb[0]->base.Base);

	if (mesaVis->doubleBufferMode) {
		ffb->color_rb[1] =
			ffb_create_renderbuffer(MESA_FORMAT_R8G8B8X8_UNORM,
						driDrawPriv);
		_mesa_attach_and_own_rb(&ffb->base, BUFFER_BACK_LEFT,
					&ffb->color_rb[1]->base.Base);
	}

	if (hwDepth) {
		ffb->depth_rb = ffb_create_renderbuffer(MESA_FORMAT_Z24_UNORM_X8_UINT,
							driDrawPriv);
		_mesa_attach_and_own_rb(&ffb->base, BUFFER_DEPTH,
					&ffb->depth_rb->base.Base);
	}

	if (hwStencil) {
		ffb->stencil_rb = ffb_create_renderbuffer(MESA_FORMAT_S_UINT8,
							  driDrawPriv);
		_mesa_attach_and_own_rb(&ffb->base, BUFFER_STENCIL,
					&ffb->stencil_rb->base.Base);
	}

	_swrast_add_soft_renderbuffers(&ffb->base,
				       GL_FALSE, /* color */
				       mesaVis->depthBits > 0 && !hwDepth,
				       mesaVis->stencilBits > 0 && !hwStencil,
				       mesaVis->accumRedBits > 0,
				       GL_FALSE /* alpha */);

	driDrawPriv->driverPrivate = ffb;
	return GL_TRUE;
}

static void
ffbDestroyBuffer(__DRIdrawable *driDrawPriv)
{
	_mesa_reference_framebuffer((struct gl_framebuffer **)
				    (&(driDrawPriv->driverPrivate)), NULL);
}

static void
ffb_attach_view(ffbScreenPrivate *ffbScreen, struct ffb_renderbuffer *rb,
		uint32_t name)
{
	struct ffb_bo *bo;

	if (!rb->bo || rb->bo->name != name) {
		bo = ffb_bo_open_name(&ffbScreen->bom, name);
		ffb_bo_reference(&rb->bo, bo);
		ffb_bo_unref(bo);
	}
	if (rb->bo && ffb_bo_query(rb->bo))
		ffb_bo_reference(&rb->bo, NULL);
}

/**
 * Fetch the views of the drawable from the window system and their current
 * screen position.  Moves of the window are signalled by invalidation.
 */
void
ffb_update_renderbuffers(__DRIcontext *context, __DRIdrawable *drawable)
{
	__DRIscreen *screen = context->driScreenPriv;
	ffbContextPtr fmesa = (ffbContextPtr) context->driverPrivate;
	ffbScreenPrivate *ffbScreen = fmesa->ffbScreen;
	struct ffb_framebuffer *ffb = drawable->driverPrivate;
	unsigned int attachments[3 * 2];
	struct ffb_renderbuffer *pos = NULL;
	__DRIbuffer *buffers;
	int i = 0, count;

	/* Set this up front, so that in case our buffers get invalidated
	 * while we're getting new buffers, we don't clobber the stamp and
	 * thus ignore the invalidate.
	 */
	drawable->lastStamp = drawable->dri2.stamp;

	if (!screen->dri2.loader || screen->dri2.loader->base.version < 3 ||
	    !screen->dri2.loader->getBuffersWithFormat)
		return;

	/* Rendering so far goes to the old views; the server fills a fake
	 * front from the real front, pending front rendering goes there first
	 */
	if (&fmesa->glCtx == _mesa_get_current_context()) {
		if (fmesa->front_buffer_dirty)
			fmesa->glCtx.Driver.Flush(&fmesa->glCtx, 0);
		ffbSyncSoftware(fmesa);
		ffbFlushCmdBuf(fmesa);
	}

	if (_mesa_is_front_buffer_drawing(&ffb->base) ||
	    _mesa_is_front_buffer_reading(&ffb->base) || !ffb->color_rb[1]) {
		attachments[i++] = __DRI_BUFFER_FRONT_LEFT;
		attachments[i++] = 32;
	}
	if (ffb->color_rb[1]) {
		attachments[i++] = __DRI_BUFFER_BACK_LEFT;
		attachments[i++] = 32;
	}
	if (ffb->depth_rb) {
		attachments[i++] = __DRI_BUFFER_DEPTH;
		attachments[i++] = 32;
	}

	buffers = screen->dri2.loader->getBuffersWithFormat(drawable,
							    &drawable->w,
							    &drawable->h,
							    attachments, i / 2,
							    &count,
							    drawable->loaderPrivate);
	if (buffers == NULL)
		return;

	for (i = 0; i < count; i++) {
		struct ffb_renderbuffer *rb;

		switch (buffers[i].attachment) {
		case __DRI_BUFFER_FRONT_LEFT:
		case __DRI_BUFFER_FAKE_FRONT_LEFT:
			rb = ffb->color_rb[0];
			break;
		case __DRI_BUFFER_BACK_LEFT:
			rb = ffb->color_rb[1];
			break;
		case __DRI_BUFFER_DEPTH:
			rb = ffb->depth_rb;
			break;
		default:
			fprintf(stderr, "ffb: unhandled buffer attachment %d\n",
				buffers[i].attachment);
			continue;
		}

		if (rb == NULL)
			continue;

		ffb_attach_view(ffbScreen, rb, buffers[i].name);
		if (rb->bo && !pos)
			pos = rb;
		/* The stencil is the Y part of the depth view */
		if (rb == ffb->depth_rb && ffb->stencil_rb)
			ffb_attach_view(ffbScreen, ffb->stencil_rb,
					buffers[i].name);
	}

	if (pos && drawable == context->driDrawablePriv) {
		fmesa->draw_x = pos->bo->x;
		fmesa->draw_y = pos->bo->y;
	}

	fmesa->bind_dirty = GL_TRUE;
	driUpdateFramebufferSize(&fmesa->glCtx, drawable);
	/* Before the first bind ffbMakeCurrent recomputes them */
	if (fmesa->glCtx.DrawBuffer != &ffb->base)
		return;
	ffbCalcViewport(&fmesa->glCtx);
	if (fmesa->glCtx.Polygon.StippleFlag)
		ffbXformAreaPattern(fmesa,
				    (const GLubyte *) fmesa->glCtx.PolygonStipple);
}

/*
 * Check if drawable has been invalidated by dri2InvalidateDrawable().
 * Update renderbuffers if so. This prevents a client from accessing
 * a backbuffer that has a swap pending but not yet completed.
 */
void
ffbPrepareRender(ffbContextPtr fmesa)
{
	__DRIcontext *driContext = fmesa->driContext;
	__DRIdrawable *drawable;
	__DRIscreen *screen = driContext->driScreenPriv;

	if (!screen->dri2.loader)
		return;

	drawable = driContext->driDrawablePriv;
	if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
		if (drawable->lastStamp != drawable->dri2.stamp)
			ffb_update_renderbuffers(driContext, drawable);
		fmesa->hw_gen++;

		ffbUpdateDrawBuffer(&fmesa->glCtx);
		driContext->dri2.draw_stamp = drawable->dri2.stamp;
	}

	drawable = driContext->driReadablePriv;
	if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
		if (drawable->lastStamp != drawable->dri2.stamp)
			ffb_update_renderbuffers(driContext, drawable);
		driContext->dri2.read_stamp = drawable->dri2.stamp;
	}
}

static GLboolean
ffbUnbindContext(__DRIcontext *driContextPriv)
{
	_mesa_make_current(NULL, NULL, NULL);
	return GL_TRUE;
}

static GLboolean
ffbMakeCurrent(__DRIcontext *driContextPriv,
	       __DRIdrawable *driDrawPriv,
	       __DRIdrawable *driReadPriv)
{
	GET_CURRENT_CONTEXT(curCtx);
	struct gl_framebuffer *drfb, *readfb;
	ffbContextPtr fmesa;

	fmesa = driContextPriv ? (ffbContextPtr) driContextPriv->driverPrivate
			       : NULL;

	/* Pending commands to the previous context are flushed before it is
	 * released.
	 */
	if (curCtx && (ffbContextPtr) curCtx != fmesa)
		_mesa_flush(curCtx);

	if (!fmesa) {
		_mesa_make_current(NULL, NULL, NULL);
		return GL_TRUE;
	}

	if (curCtx == &fmesa->glCtx) {
		ffbSyncSoftware(fmesa);
		ffbFlushCmdBuf(fmesa);
	}

	if (driDrawPriv == NULL && driReadPriv == NULL) {
		drfb = _mesa_get_incomplete_framebuffer();
		readfb = drfb;
	} else {
		drfb = driDrawPriv->driverPrivate;
		readfb = driReadPriv->driverPrivate;
	}

	/* The drawable size must be known when the initial viewport is set */
	if (driDrawPriv) {
		ffb_update_renderbuffers(driContextPriv, driDrawPriv);
		driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
	}
	if (driReadPriv && driDrawPriv != driReadPriv) {
		ffb_update_renderbuffers(driContextPriv, driReadPriv);
		driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
	}

	_mesa_make_current(&fmesa->glCtx, drfb, readfb);
	_mesa_update_state(&fmesa->glCtx);
	ffbUpdateDrawBuffer(&fmesa->glCtx);
	if (fmesa->glCtx.Polygon.StippleFlag)
		ffbXformAreaPattern(fmesa,
				    (const GLubyte *) fmesa->glCtx.PolygonStipple);

	return GL_TRUE;
}

static const struct __DriverAPIRec ffb_driver_api = {
	.InitScreen      = ffbInitScreen,
	.DestroyScreen   = ffbDestroyScreen,
	.CreateContext   = ffbCreateContext,
	.DestroyContext  = ffbDestroyContext,
	.CreateBuffer    = ffbCreateBuffer,
	.DestroyBuffer   = ffbDestroyBuffer,
	.MakeCurrent     = ffbMakeCurrent,
	.UnbindContext   = ffbUnbindContext,
};

static const struct __DRIDriverVtableExtensionRec ffb_vtable = {
	.base = { __DRI_DRIVER_VTABLE, 1 },
	.vtable = &ffb_driver_api,
};

/* This is the table of extensions that the loader will dlsym() for. */
static const __DRIextension *ffb_driver_extensions[] = {
	&driCoreExtension.base,
	&driDRI2Extension.base,
	&ffb_vtable.base,
	&ffb_config_options.base,
	NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_ffb(void)
{
	globalDriverAPI = &ffb_driver_api;

	return ffb_driver_extensions;
}
