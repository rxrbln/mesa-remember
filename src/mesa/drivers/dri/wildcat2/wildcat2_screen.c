// SPDX-License-Identifier: MIT
/*
 * 3Dlabs Wildcat II classic DRI driver: screen, configs, DRI images.
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * GBM allocates scanout buffers through the image extension: screens A and
 * B of the frame buffer layout when the size matches the mode, which the
 * engine renders into and the kernel presents through the buffer select
 * planes; other images are buffer objects above the layout.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "main/formats.h"
#include "main/framebuffer.h"
#include "main/teximage.h"
#include "main/texobj.h"
#include "main/renderbuffer.h"
#include "swrast/s_renderbuffer.h"
#include "util/u_memory.h"
#include "utils.h"
#include "GL/internal/dri_interface.h"
#include "drm-uapi/drm_fourcc.h"
#include "drm-uapi/wildcat2_drm.h"

#include "wildcat2_context.h"

static const driOptionDescription wc2_driconf[] = {
	DRI_CONF_SECTION_DEBUG
		DRI_CONF_OPT_B(no_rast, false, "Disable 3D acceleration")
	DRI_CONF_SECTION_END
	DRI_CONF_SECTION_PERFORMANCE
		DRI_CONF_OPT_B(wildcat2_hw_accum, true, "Accumulation buffer on the engine")
		DRI_CONF_OPT_I(wildcat2_vtx_max, 256, 1, 504, "Vertices per GA vertex packet")
		DRI_CONF_OPT_B(wildcat2_blend_eq_separate, true,
			       "Different RGB and alpha blend equations on the engine")
	DRI_CONF_SECTION_END
};

static char *wc2_driconf_get_xml(const char *driver_name)
{
	return driGetOptionsXml(wc2_driconf, ARRAY_SIZE(wc2_driconf));
}

static const __DRIconfigOptionsExtension wc2_config_options = {
	.base = { __DRI_CONFIG_OPTIONS, 2 },
	.xml = NULL,
	.getXml = wc2_driconf_get_xml,
};

static int wc2_getparam(int fd, uint32_t param, uint64_t *value);

/* the kernel allocates it per mode: 0 without one */
uint32_t wc2_accum_location(struct wc2_screen *ws)
{
	uint64_t loc = 0;

	return ws->hw_accum && !wc2_getparam(ws->fd, WILDCAT2_PARAM_ACCUM, &loc) ? loc : 0;
}

static int wc2_getparam(int fd, uint32_t param, uint64_t *value)
{
	struct drm_wildcat2_getparam gp = { .param = param };

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT2_GETPARAM, &gp))
		return -errno;
	*value = gp.value;
	return 0;
}

/* ---- DRI images ---- */

static __DRIimage *wc2_create_image(__DRIscreen *screen, int width, int height, int format,
				    unsigned int use, void *loader_private)
{
	struct wc2_screen *ws = screen->driverPrivate;
	__DRIimage *image;
	uint64_t size = 0;
	int i;

	if (format != __DRI_IMAGE_FORMAT_XRGB8888 && format != __DRI_IMAGE_FORMAT_ARGB8888)
		return NULL;
	if (width <= 0 || height <= 0)
		return NULL;
	image = calloc(1, sizeof(*image));
	if (!image)
		return NULL;
	image->width = width;
	image->height = height;
	/* the display's pitch, so that scanout buffers can be scanned out in place */
	image->pitch = wc2_layout_pitch(width) * 4;
	image->dri_format = format;
	image->fourcc = format == __DRI_IMAGE_FORMAT_XRGB8888 ? DRM_FORMAT_XRGB8888 : DRM_FORMAT_ARGB8888;
	image->format = format == __DRI_IMAGE_FORMAT_XRGB8888 ? WC2_FORMAT_XRGB : WC2_FORMAT_ARGB;
	image->loader_private = loader_private;
	if (use & __DRI_IMAGE_USE_SCANOUT && ws->ucode &&
	    !wc2_getparam(ws->fd, WILDCAT2_PARAM_LAYOUT_SIZE, &size) &&
	    size == ((uint64_t)width << 16 | height)) {
		for (i = 0; i < 2 && !image->bo; i++) {
			if (ws->screen_bo[i])
				continue;
			image->bo = wc2_bo_create_region(ws->fd, i ? WILDCAT2_GEM_SCREEN_B
								   : WILDCAT2_GEM_SCREEN_A);
			if (image->bo) {
				ws->screen_bo[i] = image->bo;
				image->bo->slot = &ws->screen_bo[i];
			}
		}
	}
	if (!image->bo)
		image->bo = wc2_bo_create(ws->fd, (uint64_t)image->pitch * height);
	if (!image->bo) {
		free(image);
		return NULL;
	}
	return image;
}

static void wc2_destroy_image(__DRIimage *image)
{
	wc2_bo_reference(&image->bo, NULL);
	free(image);
}

static GLboolean wc2_query_image(__DRIimage *image, int attrib, int *value)
{
	switch (attrib) {
	case __DRI_IMAGE_ATTRIB_STRIDE:
		*value = image->pitch;
		return GL_TRUE;
	case __DRI_IMAGE_ATTRIB_HANDLE:
		*value = image->bo->handle;
		return GL_TRUE;
	case __DRI_IMAGE_ATTRIB_WIDTH:
		*value = image->width;
		return GL_TRUE;
	case __DRI_IMAGE_ATTRIB_HEIGHT:
		*value = image->height;
		return GL_TRUE;
	case __DRI_IMAGE_ATTRIB_FORMAT:
		*value = image->dri_format;
		return GL_TRUE;
	case __DRI_IMAGE_ATTRIB_FOURCC:
		*value = image->fourcc;
		return GL_TRUE;
	case __DRI_IMAGE_ATTRIB_COMPONENTS:
		*value = image->dri_format == __DRI_IMAGE_FORMAT_ARGB8888 ?
			 __DRI_IMAGE_COMPONENTS_RGBA : __DRI_IMAGE_COMPONENTS_RGB;
		return GL_TRUE;
	case __DRI_IMAGE_ATTRIB_NUM_PLANES:
		*value = 1;
		return GL_TRUE;
	case __DRI_IMAGE_ATTRIB_OFFSET:
		*value = 0;
		return GL_TRUE;
	default:
		/* no flink names and no dma-buf export */
		return GL_FALSE;
	}
}

static __DRIimage *wc2_dup_image(__DRIimage *orig, void *loader_private)
{
	__DRIimage *image = calloc(1, sizeof(*image));

	if (!image)
		return NULL;
	*image = *orig;
	image->bo = NULL;
	wc2_bo_reference(&image->bo, orig->bo);
	image->loader_private = loader_private;
	return image;
}

static GLboolean wc2_validate_usage(__DRIimage *image, unsigned int use)
{
	return GL_TRUE;
}

static const __DRIimageExtension wc2_image_extension = {
	.base = { __DRI_IMAGE, 4 },
	.destroyImage = wc2_destroy_image,
	.createImage = wc2_create_image,
	.queryImage = wc2_query_image,
	.dupImage = wc2_dup_image,
	.validateUsage = wc2_validate_usage,
};

/* ---- screen ---- */

static void wc2_dri2_flush(__DRIdrawable *drawable)
{
	struct wc2_context *wctx;

	if (!drawable->driContextPriv || !(wctx = drawable->driContextPriv->driverPrivate))
		return;
	wctx->ctx.Driver.Flush(&wctx->ctx, 0);
}

static const struct __DRI2flushExtensionRec wc2_flush_extension = {
	.base = { __DRI2_FLUSH, 3 },
	.flush = wc2_dri2_flush,
	.invalidate = dri2InvalidateDrawable,
};

static int wc2_query_renderer_integer(__DRIscreen *psp, int param, unsigned int *value)
{
	struct wc2_screen *ws = psp->driverPrivate;

	switch (param) {
	case __DRI2_RENDERER_VENDOR_ID:
		value[0] = 0x3d3d;
		return 0;
	case __DRI2_RENDERER_DEVICE_ID:
		value[0] = ws->cls == 3 ? 0x07a2 : 0x07a1;
		return 0;
	case __DRI2_RENDERER_ACCELERATED:
		value[0] = ws->build != NULL;
		return 0;
	case __DRI2_RENDERER_VIDEO_MEMORY:
		value[0] = ws->memsize >> 20;
		return 0;
	case __DRI2_RENDERER_UNIFIED_MEMORY_ARCHITECTURE:
		value[0] = 0;
		return 0;
	default:
		return driQueryRendererIntegerCommon(psp, param, value);
	}
}

static int wc2_query_renderer_string(__DRIscreen *psp, int param, const char **value)
{
	switch (param) {
	case __DRI2_RENDERER_VENDOR_ID:
		value[0] = "René Rebe";
		return 0;
	case __DRI2_RENDERER_DEVICE_ID:
		value[0] = "3Dlabs Wildcat II";
		return 0;
	default:
		return -1;
	}
}

static const __DRI2rendererQueryExtension wc2_renderer_query_extension = {
	.base = { __DRI2_RENDERER_QUERY, 1 },
	.queryInteger = wc2_query_renderer_integer,
	.queryString = wc2_query_renderer_string,
};

/* eglBindTexImage: the drawable's colour buffer copied into the base level */
static void wc2_set_tex_buffer2(__DRIcontext *dri, int target, int format, __DRIdrawable *draw)
{
	struct wc2_context *wctx = dri->driverPrivate;
	struct gl_context *ctx = &wctx->ctx;
	struct gl_framebuffer *fb = draw->driverPrivate;
	struct gl_renderbuffer *rb = fb->Attachment[BUFFER_BACK_LEFT].Renderbuffer;
	struct gl_texture_object *tex;
	struct gl_texture_image *img;
	GLubyte *src, *dst;
	GLint sstride, dstride;
	GLuint y;

	wc2_update_buffers(wctx, draw);
	if (!rb || !wc2_renderbuffer(rb)->image)
		rb = fb->Attachment[BUFFER_FRONT_LEFT].Renderbuffer;
	if (!rb || !wc2_renderbuffer(rb)->image)
		return;
	tex = _mesa_get_current_tex_object(ctx, target);
	if (!tex)
		return;
	_mesa_lock_texture(ctx, tex);
	img = _mesa_get_tex_image(ctx, tex, target, 0);
	if (img) {
		ctx->Driver.FreeTextureImageBuffer(ctx, img);
		_mesa_init_teximage_fields(ctx, img, rb->Width, rb->Height, 1, 0,
					   format == __DRI_TEXTURE_FORMAT_RGB ? GL_RGB : GL_RGBA,
					   format == __DRI_TEXTURE_FORMAT_RGB ? WC2_FORMAT_XRGB : WC2_FORMAT_ARGB);
		if (rb->Width && rb->Height && ctx->Driver.AllocTextureImageBuffer(ctx, img)) {
			/* window rows are top down, texture rows bottom up: the map flips */
			ctx->Driver.MapRenderbuffer(ctx, rb, 0, 0, rb->Width, rb->Height, GL_MAP_READ_BIT,
						    &src, &sstride, true);
			ctx->Driver.MapTextureImage(ctx, img, 0, 0, 0, rb->Width, rb->Height,
						    GL_MAP_WRITE_BIT, &dst, &dstride);
			for (y = 0; src && dst && y < rb->Height; y++)
				memcpy(dst + (GLint)y * dstride, src + (GLint)y * sstride, rb->Width * 4);
			ctx->Driver.UnmapTextureImage(ctx, img, 0);
			ctx->Driver.UnmapRenderbuffer(ctx, rb);
		}
	}
	_mesa_dirty_texobj(ctx, tex);
	_mesa_unlock_texture(ctx, tex);
}

static void wc2_set_tex_buffer(__DRIcontext *dri, int target, __DRIdrawable *draw)
{
	wc2_set_tex_buffer2(dri, target, __DRI_TEXTURE_FORMAT_RGBA, draw);
}

static const __DRItexBufferExtension wc2_tex_buffer_extension = {
	.base = { __DRI_TEX_BUFFER, 2 },
	.setTexBuffer = wc2_set_tex_buffer,
	.setTexBuffer2 = wc2_set_tex_buffer2,
};

static const __DRIextension *wc2_screen_extensions[] = {
	&dri2ConfigQueryExtension.base,
	&wc2_tex_buffer_extension.base,
	&wc2_flush_extension.base,
	&wc2_image_extension.base,
	&wc2_renderer_query_extension.base,
	&dri2NoErrorExtension.base,
	NULL
};

/* 96 planes per pixel store no alpha (DISPLAY-NOTES 7): no destination alpha visuals */
static const __DRIconfig **wc2_fill_in_modes(bool alpha)
{
	/*
	 * Channel layouts for EGL (GBM XRGB8888) and GLX (the X driver's visual)
	 * matching; storage is WC2_FORMAT_*, the display's B, G, R, X bytes.
	 */
	static const mesa_format formats[] = {
		MESA_FORMAT_B8G8R8X8_UNORM, MESA_FORMAT_B8G8R8A8_UNORM,
#if UTIL_ARCH_BIG_ENDIAN
		/* the X driver's BGRX visual: the board's bytes as big-endian words */
		MESA_FORMAT_X8R8G8B8_UNORM, MESA_FORMAT_A8R8G8B8_UNORM,
#endif
	};
	static const GLenum back_buffer_modes[] = { __DRI_ATTRIB_SWAP_UNDEFINED, __DRI_ATTRIB_SWAP_NONE };
	/* depth and stencil in software for now */
	static const uint8_t depth_bits[] = { 0, 24, 24 };
	static const uint8_t stencil_bits[] = { 0, 0, 8 };
	uint8_t msaa_samples[1] = { 0 };
	__DRIconfig **configs = NULL;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(formats); i++) {
		/* 96 planes: no destination alpha */
		if (!alpha && _mesa_get_format_bits(formats[i], GL_ALPHA_BITS))
			continue;
		configs = driConcatConfigs(configs,
			driCreateConfigs(formats[i], depth_bits, stencil_bits, ARRAY_SIZE(depth_bits),
					 back_buffer_modes, ARRAY_SIZE(back_buffer_modes),
					 msaa_samples, ARRAY_SIZE(msaa_samples), GL_TRUE, GL_FALSE));
	}
	if (!configs)
		fprintf(stderr, "wildcat2: error creating FBConfig\n");
	return (const __DRIconfig **)configs;
}

static const __DRIconfig **wc2_init_screen(__DRIscreen *driScreen)
{
	struct wc2_screen *ws;
	drmVersionPtr version;
	uint64_t ucode = 0, words = 0;

	version = drmGetVersion(driScreen->fd);
	if (!version || strcmp(version->name, "wildcat2") || version->version_major != 1) {
		if (version)
			drmFreeVersion(version);
		return NULL;
	}
	drmFreeVersion(version);
	ws = calloc(1, sizeof(*ws));
	if (!ws)
		return NULL;
	ws->dri = driScreen;
	ws->fd = driScreen->fd;
	if (wc2_getparam(ws->fd, WILDCAT2_PARAM_FAMILY, &ws->family) ||
	    wc2_getparam(ws->fd, WILDCAT2_PARAM_CLASS, &ws->cls) ||
	    wc2_getparam(ws->fd, WILDCAT2_PARAM_MEMSIZE, &ws->memsize) ||
	    wc2_getparam(ws->fd, WILDCAT2_PARAM_UNITS, &ws->units) ||
	    wc2_getparam(ws->fd, WILDCAT2_PARAM_UCODE, &ucode)) {
		free(ws);
		return NULL;
	}
	ws->ucode = ucode;
	/* older kernels: 128 planes */
	if (wc2_getparam(ws->fd, WILDCAT2_PARAM_PLANES, &ws->planes))
		ws->planes = 128;
	if (ucode && !wc2_getparam(ws->fd, WILDCAT2_PARAM_UCODE_WORDS, &words))
		ws->build = wc2_find_build(words);
	if (ucode && !ws->build)
		fprintf(stderr, "wildcat2: no GA tables for the %u word microcode, 3D in software\n",
			(unsigned)words);
	driParseOptionInfo(&ws->optionCache, wc2_driconf, ARRAY_SIZE(wc2_driconf));
	ws->hw_accum = ws->build && driQueryOptionb(&ws->optionCache, "wildcat2_hw_accum");
	driScreen->driverPrivate = ws;
	driScreen->extensions = wc2_screen_extensions;
	driScreen->max_gl_compat_version = 21;
	return wc2_fill_in_modes(ws->planes != 96);
}

static void wc2_destroy_screen(__DRIscreen *driScreen)
{
	struct wc2_screen *ws = driScreen->driverPrivate;

	if (!ws)
		return;
	driDestroyOptionInfo(&ws->optionCache);
	free(ws);
	driScreen->driverPrivate = NULL;
}

static GLboolean wc2_create_buffer(__DRIscreen *driScreen, __DRIdrawable *drawable,
				   const struct gl_config *visual, GLboolean is_pixmap)
{
	struct gl_framebuffer *fb;
	mesa_format format = visual->alphaBits ? WC2_FORMAT_ARGB : WC2_FORMAT_XRGB;
	struct wc2_renderbuffer *rb;

	if (is_pixmap)
		return GL_FALSE;
	fb = CALLOC_STRUCT(gl_framebuffer);
	if (!fb)
		return GL_FALSE;
	_mesa_initialize_window_framebuffer(fb, visual);
	rb = wc2_create_renderbuffer(format);
	if (!rb)
		goto fail;
	_mesa_attach_and_own_rb(fb, BUFFER_FRONT_LEFT, &rb->base.Base);
	if (visual->doubleBufferMode) {
		rb = wc2_create_renderbuffer(format);
		if (!rb)
			goto fail;
		_mesa_attach_and_own_rb(fb, BUFFER_BACK_LEFT, &rb->base.Base);
	}
	/* depth and stencil share the engine's 32 bit word */
	if (visual->depthBits || visual->stencilBits) {
		rb = wc2_create_renderbuffer(WC2_FORMAT_ZS);
		if (!rb)
			goto fail;
		_mesa_attach_and_own_rb(fb, BUFFER_DEPTH, &rb->base.Base);
		if (visual->stencilBits)
			_mesa_attach_and_reference_rb(fb, BUFFER_STENCIL, &rb->base.Base);
	}
	_swrast_add_soft_renderbuffers(fb, GL_FALSE, GL_FALSE, GL_FALSE,
				       visual->accumRedBits > 0, GL_FALSE);
	drawable->driverPrivate = fb;
	return GL_TRUE;
fail:
	_mesa_reference_framebuffer(&fb, NULL);
	return GL_FALSE;
}

static void wc2_destroy_buffer(__DRIdrawable *drawable)
{
	_mesa_reference_framebuffer((struct gl_framebuffer **)&drawable->driverPrivate, NULL);
}

static const struct __DriverAPIRec wc2_driver_api = {
	.InitScreen = wc2_init_screen,
	.DestroyScreen = wc2_destroy_screen,
	.CreateContext = wc2_create_context,
	.DestroyContext = wc2_destroy_context,
	.CreateBuffer = wc2_create_buffer,
	.DestroyBuffer = wc2_destroy_buffer,
	.MakeCurrent = wc2_make_current,
	.UnbindContext = wc2_unbind_context,
};

static const struct __DRIDriverVtableExtensionRec wc2_vtable = {
	.base = { __DRI_DRIVER_VTABLE, 1 },
	.vtable = &wc2_driver_api,
};

static const __DRIextension *wc2_driver_extensions[] = {
	&driCoreExtension.base,
	&driImageDriverExtension.base,
	&driDRI2Extension.base,
	&wc2_config_options.base,
	&wc2_vtable.base,
	NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_wildcat2(void)
{
	globalDriverAPI = &wc2_driver_api;
	return wc2_driver_extensions;
}
