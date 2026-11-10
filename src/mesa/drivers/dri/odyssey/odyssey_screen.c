// SPDX-License-Identifier: MIT
/*
 * SGI VPro (Odyssey) classic DRI driver: screen, configs, DRI2
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "main/formats.h"
#include "main/framebuffer.h"
#include "main/renderbuffer.h"
#include "swrast/s_renderbuffer.h"
#include "util/u_memory.h"
#include "utils.h"
#include "GL/internal/dri_interface.h"
#include "drm-uapi/odyssey_drm.h"

#include "odyssey_context.h"

static const driOptionDescription ody_driconf[] = {
	DRI_CONF_SECTION_DEBUG
		DRI_CONF_OPT_B(no_rast, false, "Disable 3D acceleration")
		DRI_CONF_OPT_B(odyssey_no_tcl, false,
			       "Transform in software also where the geometry engine could")
	DRI_CONF_SECTION_END
	DRI_CONF_SECTION_QUALITY
		DRI_CONF_OPT_B(odyssey_tex_reduce, false,
			       "Board-rendered reduced levels of non-mipmapped textures as libGLcore "
			       "(GL_ODY_AUTO_MIPMAP_LEVELS_CUTOFF 5)")
		DRI_CONF_OPT_B(odyssey_tex_downscale, false,
			       "Box filter textures above 256 texels to 256 for faster uploads "
			       "(approximation)")
		/* on by default: GL's FRONT_AND_BACK, select 5 verified on V6 at 16 B (libGLcore: front only) */
		DRI_CONF_OPT_B(odyssey_frontback_octbytes, true,
			       "GL_FRONT_AND_BACK primitives into both buffers in one pass "
			       "(IRIX GL_ODY_FRONTBACK_OCTBYTES)")
		DRI_CONF_OPT_B(odyssey_setprogram_vendor, true,
			       "Re-run the GE SetProgram block whenever libGLcore does "
			       "(off: only when the program, stub or overlay changes)")
	DRI_CONF_SECTION_END
};

static char *ody_driconf_get_xml(const char *driver_name)
{
	return driGetOptionsXml(ody_driconf, ARRAY_SIZE(ody_driconf));
}

static const __DRIconfigOptionsExtension ody_config_options = {
	.base = { __DRI_CONFIG_OPTIONS, 2 },
	.xml = NULL,
	.getXml = ody_driconf_get_xml,
};

static int ody_getparam(int fd, uint32_t param, uint64_t *value)
{
	struct drm_odyssey_getparam gp = { .param = param };

	if (drmIoctl(fd, DRM_IOCTL_ODYSSEY_GETPARAM, &gp))
		return -errno;
	*value = gp.value;
	return 0;
}

/*
 * The loader's context, the current one: drawable->driContextPriv is the
 * last context bound to it, freed once that context was destroyed.
 */
static void ody_dri2_flush_with_flags(__DRIcontext *dri, __DRIdrawable *drawable,
				      unsigned flags, enum __DRI2throttleReason reason)
{
	struct ody_context *octx = dri ? dri->driverPrivate : NULL;

	if (!octx)
		return;
	/* the swapped drawable need not be the current draw buffer */
	if (drawable && (flags & __DRI2_FLUSH_DRAWABLE))
		ody_sync_framebuffer(octx, drawable->driverPrivate, true);
	if (reason != __DRI2_THROTTLE_SWAPBUFFER || !drawable ||
	    !ody_flush_frame_end(octx, drawable->driverPrivate))
		octx->ctx.Driver.Flush(&octx->ctx, 0);
	if (reason == __DRI2_THROTTLE_SWAPBUFFER) {
		ody_mark(octx, "swap");
		/* SIGINT ends demos without a context destroy */
		if (octx->stats_on && !(++octx->stats_swaps % octx->stats_every))
			ody_stats_print(octx, false);
	}
}

static void ody_dri2_flush(__DRIdrawable *drawable)
{
	GET_CURRENT_CONTEXT(ctx);

	if (ctx)
		ody_dri2_flush_with_flags(ody_context(ctx)->dri, drawable, __DRI2_FLUSH_DRAWABLE,
					  __DRI2_THROTTLE_FLUSHFRONT);
}

static const struct __DRI2flushExtensionRec ody_flush_extension = {
	.base = { __DRI2_FLUSH, 4 },
	.flush = ody_dri2_flush,
	.invalidate = dri2InvalidateDrawable,
	.flush_with_flags = ody_dri2_flush_with_flags,
};

/* only the current context's draw drawable: its batches name the WINDOW object */
static unsigned char ody_copy_sub_buffer2(__DRIdrawable *drawable, int x, int y, int w, int h)
{
	GET_CURRENT_CONTEXT(ctx);

	if (!ctx || ctx->WinSysDrawBuffer != drawable->driverPrivate)
		return false;
	return ody_copy_sub_buffer(ody_context(ctx), drawable->driverPrivate, x, y, w, h);
}

static const __DRIcopySubBufferExtension ody_copy_sub_buffer_extension = {
	.base = { __DRI_COPY_SUB_BUFFER, 2 },
	.copySubBuffer2 = ody_copy_sub_buffer2,
};

static int ody_query_renderer_integer(__DRIscreen *psp, int param, unsigned int *value)
{
	struct ody_screen *os = psp->driverPrivate;

	switch (param) {
	case __DRI2_RENDERER_VENDOR_ID:
		value[0] = 0x10a9;	/* SGI */
		return 0;
	case __DRI2_RENDERER_DEVICE_ID:
		value[0] = (unsigned)(os->board & 0xffff);
		return 0;
	case __DRI2_RENDERER_ACCELERATED:
		value[0] = os->ucode;
		return 0;
	case __DRI2_RENDERER_VIDEO_MEMORY:
		value[0] = os->board_mem >> 20;
		return 0;
	case __DRI2_RENDERER_UNIFIED_MEMORY_ARCHITECTURE:
		value[0] = 0;
		return 0;
	default:
		return driQueryRendererIntegerCommon(psp, param, value);
	}
}

static int ody_query_renderer_string(__DRIscreen *psp, int param, const char **value)
{
	switch (param) {
	case __DRI2_RENDERER_VENDOR_ID:
		value[0] = "SGI";
		return 0;
	case __DRI2_RENDERER_DEVICE_ID:
		value[0] = "VPro (Odyssey)";
		return 0;
	default:
		return -1;
	}
}

static const __DRI2rendererQueryExtension ody_renderer_query_extension = {
	.base = { __DRI2_RENDERER_QUERY, 1 },
	.queryInteger = ody_query_renderer_integer,
	.queryString = ody_query_renderer_string,
};

static const __DRIextension *ody_screen_extensions[] = {
	&dri2ConfigQueryExtension.base,
	&ody_flush_extension.base,
	&ody_renderer_query_extension.base,
	&ody_copy_sub_buffer_extension.base,
	&dri2NoErrorExtension.base,
	NULL
};

/*
 * TrueColor visuals of the X server: pixel values 0xXXBBGGRR, red in bits
 * 7..0 (xf86-video-vpro masks 0x0000ff/0x00ff00/0xff0000, the board's
 * layout); depth 24 / stencil 8 as the board's 0x1041f stencil word has
 * 8 bit fields (T).  Colour index visuals (3D 12d) are not offered.
 */
/*
 * 24-bit accumulation visuals: the double-buffered accumulation configs
 * again with 24 bits, the board path of texture reference 5 (libGLcore
 * picks it by the visual's 24 accumulation bits); only with the ConfigFb
 * extras E3 and E4.
 */
static __DRIconfig **ody_accum24_configs(__DRIconfig **c)
{
	unsigned i, n = 0;

	if (!c)
		return NULL;
	for (i = 0; c[i]; i++) {
		struct gl_config *m = &c[i]->modes;

		if (!m->accumRedBits || !m->doubleBufferMode) {
			free(c[i]);
			continue;
		}
		m->accumRedBits = m->accumGreenBits = m->accumBlueBits = m->accumAlphaBits = 24;
		c[n++] = c[i];
	}
	c[n] = NULL;
	return c;
}

/* quad-buffered stereo: the double-buffered configs with left and right buffers */
static __DRIconfig **ody_stereo_configs(__DRIconfig **c)
{
	unsigned i, n = 0;

	if (!c)
		return NULL;
	for (i = 0; c[i]; i++) {
		if (!c[i]->modes.doubleBufferMode) {
			free(c[i]);
			continue;
		}
		c[i]->modes.stereoMode = GL_TRUE;
		c[n++] = c[i];
	}
	c[n] = NULL;
	return c;
}

static const __DRIconfig **ody_fill_in_modes(const struct ody_screen *os)
{
	static const mesa_format formats[] = {
		MESA_FORMAT_R8G8B8X8_UNORM, MESA_FORMAT_R8G8B8A8_UNORM,
	};
	static const GLenum back_buffer_modes[] = { __DRI_ATTRIB_SWAP_UNDEFINED,
						    __DRI_ATTRIB_SWAP_NONE };
	static const uint8_t depth_bits[] = { 0, 24, 24 };
	static const uint8_t stencil_bits[] = { 0, 0, 8 };
	uint8_t msaa_samples[1] = { 0 };
	__DRIconfig **configs = NULL;
	unsigned int i;

	/*
	 * 8-byte layer (variants reference 5c, T): RGBA8 double without depth,
	 * single with depth 24 and stencil 0 / 8, RGBA4 double with depth 24 and
	 * stencil 0 / 8, 16-bit accumulation in software
	 */
	if (os->main_depth == 8) {
		static const GLenum db_mode[] = { __DRI_ATTRIB_SWAP_UNDEFINED };
		static const GLenum sb_mode[] = { __DRI_ATTRIB_SWAP_NONE };
		static const uint8_t db_depth[] = { 0 }, db_stencil[] = { 0 };

		for (i = 0; i < ARRAY_SIZE(formats); i++) {
			configs = driConcatConfigs(configs,
				driCreateConfigs(formats[i], db_depth, db_stencil, 1, db_mode, 1,
						 msaa_samples, ARRAY_SIZE(msaa_samples), GL_TRUE, GL_FALSE));
			configs = driConcatConfigs(configs,
				driCreateConfigs(formats[i], depth_bits + 1, stencil_bits + 1, 2, sb_mode,
						 1, msaa_samples, ARRAY_SIZE(msaa_samples), GL_TRUE,
						 GL_FALSE));
		}
		configs = driConcatConfigs(configs,
			driCreateConfigs(MESA_FORMAT_R4G4B4A4_UNORM, depth_bits + 1, stencil_bits + 1, 2,
					 db_mode, 1, msaa_samples, ARRAY_SIZE(msaa_samples), GL_TRUE,
					 GL_FALSE));
		if (!configs)
			fprintf(stderr, "odyssey: error creating FBConfig\n");
		return (const __DRIconfig **)configs;
	}
	for (i = 0; i < ARRAY_SIZE(formats); i++)
		configs = driConcatConfigs(configs,
			driCreateConfigs(formats[i], depth_bits, stencil_bits, ARRAY_SIZE(depth_bits),
					 back_buffer_modes, ARRAY_SIZE(back_buffer_modes),
					 msaa_samples, ARRAY_SIZE(msaa_samples), GL_TRUE, GL_FALSE));
	for (i = 0; os->extra_code >= 1 && i < ARRAY_SIZE(formats); i++)
		configs = driConcatConfigs(configs, ody_accum24_configs(
			driCreateConfigs(formats[i], depth_bits, stencil_bits, ARRAY_SIZE(depth_bits),
					 back_buffer_modes, ARRAY_SIZE(back_buffer_modes),
					 msaa_samples, ARRAY_SIZE(msaa_samples), GL_TRUE, GL_FALSE)));
	/* only while the CRTC runs a stereo video format (STEREO windows) */
	for (i = 0; os->stereo && i < ARRAY_SIZE(formats); i++)
		configs = driConcatConfigs(configs, ody_stereo_configs(
			driCreateConfigs(formats[i], depth_bits, stencil_bits, ARRAY_SIZE(depth_bits),
					 back_buffer_modes, ARRAY_SIZE(back_buffer_modes),
					 msaa_samples, ARRAY_SIZE(msaa_samples), GL_TRUE, GL_FALSE)));
	if (!configs)
		fprintf(stderr, "odyssey: error creating FBConfig\n");
	return (const __DRIconfig **)configs;
}

static const __DRIconfig **ody_init_screen(__DRIscreen *driScreen)
{
	struct ody_screen *os;
	drmVersionPtr version;
	uint64_t ucode = 0;

	version = drmGetVersion(driScreen->fd);
	if (!version || strcmp(version->name, "odyssey")) {
		if (version)
			drmFreeVersion(version);
		return NULL;
	}
	drmFreeVersion(version);
	os = calloc(1, sizeof(*os));
	if (!os)
		return NULL;
	os->dri = driScreen;
	os->fd = driScreen->fd;
	simple_mtx_init(&os->lru_lock, mtx_plain);
	list_inithead(&os->lru);
	if (ody_getparam(os->fd, ODYSSEY_PARAM_BOARD, &os->board) ||
	    ody_getparam(os->fd, ODYSSEY_PARAM_BOARD_MEM, &os->board_mem)) {
		fprintf(stderr, "odyssey: kernel driver without parameters\n");
		simple_mtx_destroy(&os->lru_lock);
		free(os);
		return NULL;
	}
	if (ody_getparam(os->fd, ODYSSEY_PARAM_TEX_MEM, &os->tex_mem))
		os->tex_mem = os->board_mem;
	if (ody_getparam(os->fd, ODYSSEY_PARAM_MAX_SUBMIT_DW, &os->max_submit_dw))
		os->max_submit_dw = 0;
	if (ody_getparam(os->fd, ODYSSEY_PARAM_FC_CPU, &os->fc_cpu))
		os->fc_cpu = ~0ull;
	if (ody_getparam(os->fd, ODYSSEY_PARAM_SUBMIT_FLAGS, &os->submit_flags))
		os->submit_flags = ODYSSEY_SUBMIT_FLAG_RESTORE | ODYSSEY_SUBMIT_FLAG_MARK;
	/* a kernel without the parameter: the traced default, Buzz A minor 1 */
	{
		uint64_t buzz = 0;

		os->buzz = ody_getparam(os->fd, ODYSSEY_PARAM_BUZZ, &buzz) ? 0x001 : (uint32_t)buzz;
		/* the kernel splits the strips per visible rectangle (DID compare clip); ODYSSEY_FAST_CLEAR=0: off */
		os->fast_clear_off = getenv("ODYSSEY_FAST_CLEAR") && !atoi(getenv("ODYSSEY_FAST_CLEAR"));
	}
	if (!ody_getparam(os->fd, ODYSSEY_PARAM_UCODE, &ucode))
		os->ucode = ucode == 1;
	{
		struct drm_odyssey_screen sc = { 0 };

		/* the main layer's ConfigFb depth picks the window buffer words */
		if (!drmIoctl(os->fd, DRM_IOCTL_ODYSSEY_SCREEN, &sc)) {
			os->main_depth = sc.depth;
			os->stereo = sc.flags & ODYSSEY_SCREEN_STEREO;
			os->extra_code = sc.extra_code;
			memcpy(os->extra_base, sc.extra_base, sizeof(os->extra_base));
			memcpy(os->extra_pitch16, sc.extra_pitch16, sizeof(os->extra_pitch16));
			/* E3 and E4 must be there for the 24-bit accumulation */
			if (!os->extra_base[0] || !os->extra_base[1])
				os->extra_code = 0;
		}
		if (os->main_depth != 32 && os->main_depth != 16 && os->main_depth != 8)
			fprintf(stderr, "odyssey: display set depth %u: GL windows in software\n",
				os->main_depth);
	}
	if (!os->ucode)
		fprintf(stderr, "odyssey: no Buzz microcode loaded, rendering in software\n");
	driParseOptionInfo(&os->optionCache, ody_driconf, ARRAY_SIZE(ody_driconf));
	driScreen->driverPrivate = os;
	driScreen->extensions = ody_screen_extensions;
	driScreen->max_gl_compat_version = 13;
	return ody_fill_in_modes(os);
}

static void ody_destroy_screen(__DRIscreen *driScreen)
{
	struct ody_screen *os = driScreen->driverPrivate;

	if (!os)
		return;
	simple_mtx_destroy(&os->lru_lock);
	driDestroyOptionInfo(&os->optionCache);
	free(os);
	driScreen->driverPrivate = NULL;
}

static GLboolean ody_create_buffer(__DRIscreen *driScreen, __DRIdrawable *drawable,
				   const struct gl_config *visual, GLboolean is_pixmap)
{
	const mesa_format format = visual->alphaBits ? ODY_FORMAT_RGBA : ODY_FORMAT_RGBX;
	/* host copies of 4/4/4/4 windows are RGBA8 as the staged reads (odyssey_tex.c) */
	const bool rgba4 = visual->redBits == 4;
	struct gl_framebuffer *fb;
	struct ody_renderbuffer *rb;

	if (is_pixmap)
		return GL_FALSE;
	fb = CALLOC_STRUCT(gl_framebuffer);
	if (!fb)
		return GL_FALSE;
	_mesa_initialize_window_framebuffer(fb, visual);
	rb = ody_create_renderbuffer(format, false);
	if (!rb)
		goto fail;
	rb->logical = ODYSSEY_BUF_FRONT_LEFT;
	rb->double_buffered = visual->doubleBufferMode;
	rb->zpixel = visual->depthBits > 0;
	rb->rgba4 = rgba4;
	_mesa_attach_and_own_rb(fb, BUFFER_FRONT_LEFT, &rb->base.Base);
	if (visual->doubleBufferMode) {
		rb = ody_create_renderbuffer(format, false);
		if (!rb)
			goto fail;
		rb->logical = ODYSSEY_BUF_BACK_LEFT;
		rb->double_buffered = true;
		rb->zpixel = visual->depthBits > 0;
		rb->rgba4 = rgba4;
		_mesa_attach_and_own_rb(fb, BUFFER_BACK_LEFT, &rb->base.Base);
	}
	/* stereo: the right eye of the same WINDOW object, logical FR 2 / BR 8 */
	if (visual->stereoMode) {
		rb = ody_create_renderbuffer(format, false);
		if (!rb)
			goto fail;
		rb->logical = ODYSSEY_BUF_FRONT_RIGHT;
		rb->double_buffered = visual->doubleBufferMode;
		rb->zpixel = visual->depthBits > 0;
		rb->rgba4 = rgba4;
		_mesa_attach_and_own_rb(fb, BUFFER_FRONT_RIGHT, &rb->base.Base);
		if (visual->doubleBufferMode) {
			rb = ody_create_renderbuffer(format, false);
			if (!rb)
				goto fail;
			rb->logical = ODYSSEY_BUF_BACK_RIGHT;
			rb->double_buffered = true;
			rb->zpixel = visual->depthBits > 0;
			rb->rgba4 = rgba4;
			_mesa_attach_and_own_rb(fb, BUFFER_BACK_RIGHT, &rb->base.Base);
		}
	}
	/* depth and stencil in the window's main pixel (odyssey_depth.c) */
	if (visual->depthBits) {
		rb = ody_create_ds_renderbuffer(ODY_RB_DEPTH);
		if (!rb)
			goto fail;
		rb->double_buffered = visual->doubleBufferMode;
		rb->zpixel = visual->depthBits > 0;
		_mesa_attach_and_own_rb(fb, BUFFER_DEPTH, &rb->base.Base);
	}
	if (visual->stencilBits) {
		rb = ody_create_ds_renderbuffer(ODY_RB_STENCIL);
		if (!rb)
			goto fail;
		rb->double_buffered = visual->doubleBufferMode;
		rb->zpixel = visual->depthBits > 0;
		_mesa_attach_and_own_rb(fb, BUFFER_STENCIL, &rb->base.Base);
	}
	/*
	 * accumulation: the board's 24-bit path (odyssey_accum.c) or the
	 * host's 16-bit storage; swrast's helper refuses 24-bit visuals
	 */
	if (visual->accumRedBits > 0) {
		struct gl_renderbuffer *acc = _swrast_new_soft_renderbuffer(NULL, 0);

		if (!acc)
			goto fail;
		acc->InternalFormat = GL_RGBA16_SNORM;
		_mesa_attach_and_own_rb(fb, BUFFER_ACCUM, acc);
	}
	drawable->driverPrivate = fb;
	return GL_TRUE;
fail:
	_mesa_reference_framebuffer(&fb, NULL);
	return GL_FALSE;
}

static void ody_destroy_buffer(__DRIdrawable *drawable)
{
	_mesa_reference_framebuffer((struct gl_framebuffer **)&drawable->driverPrivate, NULL);
}

static const struct __DriverAPIRec ody_driver_api = {
	.InitScreen = ody_init_screen,
	.DestroyScreen = ody_destroy_screen,
	.CreateContext = ody_create_context,
	.DestroyContext = ody_destroy_context,
	.CreateBuffer = ody_create_buffer,
	.DestroyBuffer = ody_destroy_buffer,
	.MakeCurrent = ody_make_current,
	.UnbindContext = ody_unbind_context,
};

static const struct __DRIDriverVtableExtensionRec ody_vtable = {
	.base = { __DRI_DRIVER_VTABLE, 1 },
	.vtable = &ody_driver_api,
};

static const __DRIextension *ody_driver_extensions[] = {
	&driCoreExtension.base,
	&driDRI2Extension.base,
	&ody_config_options.base,
	&ody_vtable.base,
	NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_odyssey(void)
{
	globalDriverAPI = &ody_driver_api;
	return ody_driver_extensions;
}
