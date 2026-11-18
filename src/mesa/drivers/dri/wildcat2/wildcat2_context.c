// SPDX-License-Identifier: MIT
/*
 * 3Dlabs Wildcat II classic DRI driver: contexts and window buffers.
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * Window buffers are __DRIimages of the image loader (GBM surfaces on
 * KMS).  A back buffer on one of the layout's screens is rendered by the
 * engine, with the layout's depth/stencil buffer; everything else, and any
 * state without a traced encoding, renders with swrast into the mapped
 * buffer objects.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "main/api_exec.h"
#include "main/context.h"
#include "main/extensions.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "main/renderbuffer.h"
#include "main/state.h"
#include "main/version.h"
#include "main/vtxfmt.h"
#include "drivers/common/driverfuncs.h"
#include "drivers/common/meta.h"
#include "swrast/swrast.h"
#include "swrast/s_renderbuffer.h"
#include "swrast_setup/swrast_setup.h"
#include "util/debug.h"
#include "dri_imaging.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"
#include "vbo/vbo.h"
#include "util/u_memory.h"
#include "drm-uapi/wildcat2_drm.h"

#include "wildcat2_context.h"

#define WC2_RB_CLASS	0x77633272	/* "wc2r" */

/* the display's pitch: a power of two of at least 1024 pixels */
uint32_t wc2_layout_pitch(uint32_t width)
{
	uint32_t pitch;

	for (pitch = 1024; pitch < width; pitch <<= 1)
		;
	return pitch;
}

static const GLubyte *wc2_get_string(struct gl_context *ctx, GLenum name)
{
	switch (name) {
	case GL_VENDOR:
		return (const GLubyte *)"René Rebe";
	case GL_RENDERER:
		return (const GLubyte *)"Mesa DRI 3Dlabs Wildcat II";
	case GL_EXTENSIONS:
		return wc2_context(ctx)->imaging ? (const GLubyte *)dri_imaging_extensions(ctx) : NULL;
	default:
		return NULL;
	}
}

static void wc2_delete_renderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
	struct wc2_renderbuffer *wrb = wc2_renderbuffer(rb);

	wc2_bo_reference(&wrb->bo, NULL);
	free(wrb->soft);
	/* an image of DRI2 buffers belongs to the renderbuffer */
	if (wrb->image && wrb->image->loader_private == wrb) {
		wc2_bo_reference(&wrb->image->bo, NULL);
		free(wrb->image);
	}
	_mesa_delete_renderbuffer(ctx, rb);
}

/* depth/stencil of a window not on a screen lives in system memory */
static GLboolean wc2_alloc_window_storage(struct gl_context *ctx, struct gl_renderbuffer *rb,
					  GLenum internal_format, GLuint width, GLuint height)
{
	struct wc2_renderbuffer *wrb = wc2_renderbuffer(rb);

	rb->Width = width;
	rb->Height = height;
	rb->InternalFormat = internal_format;
	if (rb->Format == WC2_FORMAT_ZS && !wrb->bo) {
		free(wrb->soft);
		wrb->pitch = width * 4;
		wrb->soft = calloc(height, wrb->pitch);
		return wrb->soft || !width || !height;
	}
	return GL_TRUE;
}

struct wc2_renderbuffer *wc2_create_renderbuffer(mesa_format format)
{
	struct wc2_renderbuffer *wrb = CALLOC_STRUCT(wc2_renderbuffer);
	struct gl_renderbuffer *rb;

	if (!wrb)
		return NULL;
	rb = &wrb->base.Base;
	_mesa_init_renderbuffer(rb, 0);
	rb->ClassID = WC2_RB_CLASS;
	rb->Format = format;
	rb->_BaseFormat = _mesa_get_format_base_format(format);
	rb->InternalFormat = rb->_BaseFormat;
	rb->Delete = wc2_delete_renderbuffer;
	rb->AllocStorage = wc2_alloc_window_storage;
	return wrb;
}

/* CPU access waits for the engine */
static void wc2_sync(struct gl_context *ctx)
{
	struct wc2_context *wctx = wc2_context(ctx);

	if (wctx->cmd_count || wctx->hw_pending)
		wc2_cmd_finish(wctx);
}

static void wc2_map_renderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb,
				 GLuint x, GLuint y, GLuint w, GLuint h, GLbitfield mode,
				 GLubyte **out_map, GLint *out_stride, bool flip_y)
{
	struct wc2_renderbuffer *wrb = wc2_renderbuffer(rb);
	GLubyte *map = NULL;
	GLint stride = wrb->pitch;
	GLuint row;

	if (rb->ClassID != WC2_RB_CLASS) {
		_swrast_map_soft_renderbuffer(ctx, rb, x, y, w, h, mode, out_map, out_stride, flip_y);
		return;
	}
	if (wrb->image) {
		wc2_sync(ctx);
		map = wc2_bo_map(wrb->image->bo);
		stride = wrb->image->pitch;
		if (map)
			map += (size_t)wrb->image->y * stride + wrb->image->x * 4;
	} else if (wrb->bo) {
		wc2_sync(ctx);
		map = wc2_bo_map(wrb->bo);
		if (map)
			map += (size_t)wrb->y * stride + wrb->x * 4;
	} else {
		map = wrb->soft;
	}
	if (!map) {
		*out_map = NULL;
		*out_stride = 0;
		return;
	}
	/* window buffers are stored top down */
	row = flip_y ? rb->Height - y - h : y;
#if UTIL_ARCH_BIG_ENDIAN
	/* the engine's depth words are little-endian */
	if (wrb->bo) {
		uint32_t *dst;
		GLuint i, j;

		/* map points at the rectangle: unmap writes back relative to it */
		wrb->swapped = malloc((size_t)h * w * 4);
		if (!wrb->swapped) {
			*out_map = NULL;
			*out_stride = 0;
			return;
		}
		for (i = 0, dst = (uint32_t *)wrb->swapped; i < h; i++) {
			const uint32_t *src = (const uint32_t *)(map + (size_t)(row + i) * stride) + x;

			for (j = 0; j < w; j++)
				*dst++ = util_bswap32(src[j]);
		}
		wrb->map_mode = mode;
		wrb->map_x = x;
		wrb->map_y = row;
		wrb->map_w = w;
		wrb->map_h = h;
		map = wrb->swapped;
		stride = w * 4;
		if (flip_y) {
			map += (size_t)stride * (h - 1);
			stride = -stride;
		}
		*out_map = map;
		*out_stride = stride;
		return;
	}
#endif
	map += (size_t)row * stride + x * _mesa_get_format_bytes(rb->Format);
	if (flip_y) {
		map += (size_t)stride * (h - 1);
		stride = -stride;
	}
	*out_map = map;
	*out_stride = stride;
}

static void wc2_unmap_renderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
	struct wc2_renderbuffer *wrb = wc2_renderbuffer(rb);

	if (rb->ClassID != WC2_RB_CLASS) {
		_swrast_unmap_soft_renderbuffer(ctx, rb);
		return;
	}
	if (!wrb->swapped)
		return;
	if (wrb->map_mode & GL_MAP_WRITE_BIT) {
		GLubyte *map = wc2_bo_map(wrb->bo);
		const uint32_t *src = (const uint32_t *)wrb->swapped;
		GLuint i, j;

		if (map)
			map += (size_t)wrb->y * wrb->pitch + wrb->x * 4;
		for (i = 0; map && i < wrb->map_h; i++) {
			uint32_t *dst = (uint32_t *)(map + (size_t)(wrb->map_y + i) * wrb->pitch) +
					wrb->map_x;

			for (j = 0; j < wrb->map_w; j++)
				dst[j] = util_bswap32(src[j]);
			src += wrb->map_w;
		}
	}
	free(wrb->swapped);
	wrb->swapped = NULL;
}

static int wc2_screen_index(const __DRIimage *image)
{
	if (!image || !image->bo)
		return -1;
	switch (image->bo->region) {
	case WILDCAT2_GEM_SCREEN_A: return 0;
	case WILDCAT2_GEM_SCREEN_B: return 1;
	default: return -1;
	}
}

static void wc2_update_buffer(struct gl_renderbuffer *rb, __DRIimage *image)
{
	struct wc2_renderbuffer *wrb = wc2_renderbuffer(rb);

	wrb->image = image;
	rb->Width = image->width;
	rb->Height = image->height;
}

/* the depth/stencil of a window on a screen is the layout's buffer */
static void wc2_update_depth(struct wc2_context *wctx, struct gl_framebuffer *fb)
{
	struct gl_renderbuffer *rb = fb->Attachment[BUFFER_DEPTH].Renderbuffer;
	struct wc2_screen *ws = wctx->screen;
	struct wc2_renderbuffer *wrb;
	struct wc2_bo *bo = NULL;

	if (!rb || rb->ClassID != WC2_RB_CLASS)
		return;
	wrb = wc2_renderbuffer(rb);
	if (wctx->target < 0) {
		if (wrb->bo) {
			wc2_bo_reference(&wrb->bo, NULL);
			rb->Width = rb->Height = 0;	/* storage allocated by the resize */
		}
		return;
	}
	if (wrb->bo)
		return;
	bo = wc2_bo_create_region(ws->fd, WILDCAT2_GEM_DEPTH);
	if (!bo) {
		wctx->target = -1;
		return;
	}
	free(wrb->soft);
	wrb->soft = NULL;
	wrb->bo = bo;
	wrb->pitch = wc2_layout_pitch(fb->Width) * 4;
}

/*
 * GLX DRI2: the X driver hands out the back buffer and depth/stencil as
 * rectangles of screen B and of the layout's depth buffer, the origin in the
 * buffer flags (y << 16 | x); SwapBuffers copies the rectangle to the window.
 */
/* a window buffer of the X driver as the renderbuffer's image */
static bool wc2_set_dri2_image(struct gl_renderbuffer *rb, struct wc2_bo *bo, __DRIdrawable *drawable,
			       const __DRIbuffer *buf)
{
	struct wc2_renderbuffer *wrb = wc2_renderbuffer(rb);
	__DRIimage *img = wrb->image && wrb->image->loader_private == wrb ? wrb->image
									 : calloc(1, sizeof(*img));

	if (!img)
		return false;
	wc2_bo_reference(&img->bo, NULL);
	img->bo = bo;
	img->width = drawable->w;
	img->height = drawable->h;
	img->pitch = buf->pitch;
	img->x = buf->flags & 0xffff;
	img->y = buf->flags >> 16;
	img->format = rb->Format;
	img->loader_private = wrb;
	wrb->image = img;
	return true;
}

/* front buffer access goes to a fake front the X driver copies to the window */
static bool wc2_front_used(struct gl_context *ctx, struct gl_framebuffer *fb)
{
	return (fb == ctx->DrawBuffer && _mesa_is_front_buffer_drawing(fb)) ||
	       (fb == ctx->ReadBuffer && _mesa_is_front_buffer_reading(fb));
}

static void wc2_update_dri2_buffers(struct wc2_context *wctx, __DRIdrawable *drawable)
{
	struct gl_framebuffer *fb = drawable->driverPrivate;
	__DRIscreen *screen = wctx->screen->dri;
	struct gl_renderbuffer *front = fb->Attachment[BUFFER_FRONT_LEFT].Renderbuffer;
	struct gl_renderbuffer *back = fb->Attachment[BUFFER_BACK_LEFT].Renderbuffer;
	struct gl_renderbuffer *depth = fb->Attachment[BUFFER_DEPTH].Renderbuffer;
	unsigned int att[6];
	__DRIbuffer *buf;
	int i, n = 0, count = 0, target = -1;

	/* single buffered windows draw into the fake front, with depth in system memory */
	if (back) {
		att[n++] = __DRI_BUFFER_BACK_LEFT;
		att[n++] = 32;
	}
	if (front && (!back || wc2_front_used(&wctx->ctx, fb))) {
		att[n++] = __DRI_BUFFER_FAKE_FRONT_LEFT;
		att[n++] = 32;
	}
	if (back && depth) {
		att[n++] = __DRI_BUFFER_DEPTH_STENCIL;
		att[n++] = 32;
	}
	if (!n)
		return;
	buf = screen->dri2.loader->getBuffersWithFormat(drawable, &drawable->w, &drawable->h,
							att, n / 2, &count, drawable->loaderPrivate);
	if (!buf)
		return;
	for (i = 0; i < count; i++) {
		struct wc2_bo *bo = wc2_bo_open(wctx->screen->fd, buf[i].name);
		int x = buf[i].flags & 0xffff, y = buf[i].flags >> 16;

		if (!bo)
			continue;
		if (buf[i].attachment == __DRI_BUFFER_FAKE_FRONT_LEFT && front) {
			if (!wc2_set_dri2_image(front, bo, drawable, &buf[i]))
				wc2_bo_reference(&bo, NULL);
		} else if (buf[i].attachment == __DRI_BUFFER_BACK_LEFT) {
			if (!wc2_set_dri2_image(back, bo, drawable, &buf[i])) {
				wc2_bo_reference(&bo, NULL);
				continue;
			}
			if (bo->region == WILDCAT2_GEM_SCREEN_A || bo->region == WILDCAT2_GEM_SCREEN_B) {
				target = bo->region == WILDCAT2_GEM_SCREEN_B;
				wctx->ox = x;
				wctx->oy = y;
			}
		} else if (depth) {
			struct wc2_renderbuffer *wrb = wc2_renderbuffer(depth);

			free(wrb->soft);
			wrb->soft = NULL;
			wc2_bo_reference(&wrb->bo, NULL);
			wrb->bo = bo;
			wrb->pitch = buf[i].pitch;
			wrb->x = x;
			wrb->y = y;
		} else {
			wc2_bo_reference(&bo, NULL);
		}
	}
	if (drawable == wctx->dri->driDrawablePriv)
		wctx->target = wctx->screen->build ? target : -1;
	_mesa_resize_framebuffer(&wctx->ctx, fb, drawable->w, drawable->h);
	wctx->ctx.NewState |= _NEW_BUFFERS;
}

/* the image loader's front and back buffers (intel_update_image_buffers) */
void wc2_update_buffers(struct wc2_context *wctx, __DRIdrawable *drawable)
{
	struct gl_framebuffer *fb = drawable->driverPrivate;
	__DRIscreen *screen = wctx->screen->dri;
	struct gl_renderbuffer *front = fb->Attachment[BUFFER_FRONT_LEFT].Renderbuffer;
	struct gl_renderbuffer *back = fb->Attachment[BUFFER_BACK_LEFT].Renderbuffer;
	struct __DRIimageList images;
	uint32_t mask = 0;
	int target;

	drawable->lastStamp = drawable->dri2.stamp;
	if (!screen->image.loader) {
		if (screen->dri2.loader && screen->dri2.loader->base.version >= 3 &&
		    screen->dri2.loader->getBuffersWithFormat)
			wc2_update_dri2_buffers(wctx, drawable);
		return;
	}
	if (front && (_mesa_is_front_buffer_drawing(fb) || _mesa_is_front_buffer_reading(fb) || !back))
		mask |= __DRI_IMAGE_BUFFER_FRONT;
	if (back)
		mask |= __DRI_IMAGE_BUFFER_BACK;
	if (!screen->image.loader->getBuffers(drawable,
					      fb->Visual.alphaBits ? __DRI_IMAGE_FORMAT_ARGB8888
								   : __DRI_IMAGE_FORMAT_XRGB8888,
					      &drawable->dri2.stamp, drawable->loaderPrivate, mask,
					      &images))
		return;
	if (images.image_mask & __DRI_IMAGE_BUFFER_FRONT) {
		drawable->w = images.front->width;
		drawable->h = images.front->height;
		wc2_update_buffer(front, images.front);
	}
	target = -1;
	if (images.image_mask & __DRI_IMAGE_BUFFER_BACK) {
		drawable->w = images.back->width;
		drawable->h = images.back->height;
		wc2_update_buffer(back, images.back);
		target = wc2_screen_index(images.back);
	}
	/* the engine renders only into the draw drawable's screen */
	if (drawable == wctx->dri->driDrawablePriv) {
		wctx->target = wctx->screen->build ? target : -1;
		wctx->ox = wctx->oy = 0;
		wc2_update_depth(wctx, fb);
	}
	_mesa_resize_framebuffer(&wctx->ctx, fb, drawable->w, drawable->h);
	wctx->ctx.NewState |= _NEW_BUFFERS;
}

static void wc2_check_buffers(struct gl_context *ctx)
{
	struct wc2_context *wctx = wc2_context(ctx);
	__DRIcontext *dri = wctx->dri;
	__DRIdrawable *draw = dri->driDrawablePriv, *read = dri->driReadablePriv;

	if (draw && draw->dri2.stamp != dri->dri2.draw_stamp) {
		wc2_update_buffers(wctx, draw);
		dri->dri2.draw_stamp = draw->dri2.stamp;
	}
	if (read && read != draw && read->dri2.stamp != dri->dri2.read_stamp) {
		wc2_update_buffers(wctx, read);
		dri->dri2.read_stamp = read->dri2.stamp;
	}
}

/* before a draw or clear: the current back buffer and the state for it */
void wc2_validate(struct gl_context *ctx)
{
	wc2_check_buffers(ctx);
	if (ctx->NewState)
		_mesa_update_state(ctx);
}

static void wc2_run_pipeline(struct gl_context *ctx)
{
	wc2_validate(ctx);
	_tnl_run_pipeline(ctx);
}

static void wc2_span_render_start(struct gl_context *ctx)
{
	wc2_check_buffers(ctx);
	wc2_sync(ctx);
	_swrast_map_renderbuffers(ctx);
}

static void wc2_span_render_finish(struct gl_context *ctx)
{
	_swrast_unmap_renderbuffers(ctx);
}

static void wc2_update_state(struct gl_context *ctx)
{
	GLuint new_state = ctx->NewState;

	if (new_state & (_NEW_BUFFERS | _NEW_SCISSOR))
		_mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);
	_swrast_InvalidateState(ctx, new_state);
	_swsetup_InvalidateState(ctx, new_state);
	_tnl_InvalidateState(ctx, new_state);
	wc2_update_hw_state(ctx);
}

/* a new back buffer after a swap: the window size and screen may change */
static void wc2_viewport(struct gl_context *ctx)
{
	wc2_check_buffers(ctx);
}

static void wc2_flush(struct gl_context *ctx, unsigned gallium_flush_flags)
{
	struct wc2_context *wctx = wc2_context(ctx);
	__DRIdrawable *draw = wctx->dri->driDrawablePriv;
	__DRIscreen *screen = wctx->screen->dri;

	/* teardown flushes once more after swrast is gone */
	if (ctx->swrast_context)
		_swrast_flush(ctx);
	wc2_cmd_flush(wctx);
	if (!draw || wctx->destroying || !_mesa_is_front_buffer_drawing(ctx->DrawBuffer))
		return;
	if (screen->image.loader && screen->image.loader->flushFrontBuffer)
		screen->image.loader->flushFrontBuffer(draw, draw->loaderPrivate);
	else if (screen->dri2.loader && screen->dri2.loader->flushFrontBuffer)
		screen->dri2.loader->flushFrontBuffer(draw, draw->loaderPrivate);
}

/* the first front access fetches the fake front */
static void wc2_draw_buffer(struct gl_context *ctx)
{
	__DRIcontext *dri = wc2_context(ctx)->dri;

	if (dri->driDrawablePriv && _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
		dri->dri2.draw_stamp = dri->driDrawablePriv->dri2.stamp - 1;
}

static void wc2_read_buffer(struct gl_context *ctx, GLenum buffer)
{
	__DRIcontext *dri = wc2_context(ctx)->dri;

	if (!dri->driReadablePriv || !_mesa_is_front_buffer_reading(ctx->ReadBuffer))
		return;
	/* the buffers of one drawable are fetched once, with the draw stamp */
	if (dri->driReadablePriv == dri->driDrawablePriv)
		dri->dri2.draw_stamp = dri->driDrawablePriv->dri2.stamp - 1;
	else
		dri->dri2.read_stamp = dri->driReadablePriv->dri2.stamp - 1;
}

static void wc2_finish(struct gl_context *ctx)
{
	wc2_flush(ctx, 0);
	wc2_cmd_finish(wc2_context(ctx));
}

/*
 * Occlusion queries as on the Elite3D: the units only flag that a fragment
 * passed (FEATURES-NOTES 10), so a hardware hit counts 1; spans swrast draws
 * meanwhile are counted exactly into q->Result.
 */
static void wc2_begin_query(struct gl_context *ctx, struct gl_query_object *q)
{
	struct wc2_context *wctx = wc2_context(ctx);
	struct drm_wildcat2_query wq = { .op = WILDCAT2_QUERY_BEGIN };

	ctx->NewState |= _NEW_DEPTH;
	wc2_flush(ctx, 0);
	if (drmIoctl(wctx->screen->fd, DRM_IOCTL_WILDCAT2_QUERY, &wq))
		return;
	/* the ICD's begin block: g3[7] with bits 20..23 clears the flags (0x1c17c1b0) */
	wc2_validate(ctx);
	wc2_cmd_space(wctx, 8);
	wc2_prim_end(wctx);
	wc2_out(wctx, WC2_RAST(7));
	wc2_out(wctx, 0x5b000002);
	wc2_out(wctx, 0x5a000000);
	wc2_out(wctx, 0x63000080);
	wc2_out(wctx, wctx->hw.g3[7] | WC2_G3_7_IMAGE);
	wc2_out(wctx, 0x00400002);
	wc2_out(wctx, 0x5a000001);
	wc2_out(wctx, 0x5b000001);
}

static void wc2_end_query(struct gl_context *ctx, struct gl_query_object *q)
{
	struct wc2_context *wctx = wc2_context(ctx);
	struct drm_wildcat2_query wq = { .op = WILDCAT2_QUERY_END };

	ctx->NewState |= _NEW_DEPTH;
	/* the submit reads the flags of its buffer */
	wc2_flush(ctx, 0);
	if (!drmIoctl(wctx->screen->fd, DRM_IOCTL_WILDCAT2_QUERY, &wq) && wq.result && !q->Result)
		q->Result = 1;
	if (q->Target != GL_SAMPLES_PASSED)
		q->Result = q->Result != 0;
	q->Ready = GL_TRUE;
}

GLboolean wc2_create_context(gl_api api, const struct gl_config *visual, __DRIcontext *dri,
			     const struct __DriverContextConfig *cfg, unsigned *error, void *share)
{
	__DRIscreen *driScreen = dri->driScreenPriv;
	struct dd_function_table functions;
	struct swrast_device_driver *swdd;
	struct wc2_context *wctx;
	struct gl_context *ctx;

	if (cfg->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
		*error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
		return GL_FALSE;
	}
	if (cfg->attribute_mask) {
		*error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
		return GL_FALSE;
	}
	wctx = align_calloc(sizeof(*wctx), 16);
	if (!wctx || !wc2_cmd_init(wctx)) {
		align_free(wctx);
		*error = __DRI_CTX_ERROR_NO_MEMORY;
		return GL_FALSE;
	}
	wctx->screen = driScreen->driverPrivate;
	wctx->dri = dri;
	wctx->alpha_buffer = visual->alphaBits > 0;
	wc2_init_state(wctx);
	driParseConfigFiles(&wctx->optionCache, &wctx->screen->optionCache, driScreen->myNum,
			    "wildcat2", NULL, NULL, NULL, 0, NULL, 0);

	_mesa_init_driver_functions(&functions);
	_tnl_init_driver_draw_function(&functions);
	functions.GetString = wc2_get_string;
	functions.UpdateState = wc2_update_state;
	functions.Viewport = wc2_viewport;
	functions.MapRenderbuffer = wc2_map_renderbuffer;
	functions.UnmapRenderbuffer = wc2_unmap_renderbuffer;
	functions.Clear = wc2_clear;
	functions.Flush = wc2_flush;
	functions.Finish = wc2_finish;
	functions.BeginQuery = wc2_begin_query;
	functions.DrawBuffer = wc2_draw_buffer;
	functions.ReadBuffer = wc2_read_buffer;
	functions.EndQuery = wc2_end_query;
	wc2_init_texture_funcs(&functions);
	wc2_init_pixel_funcs(&functions);

	if (!_mesa_initialize_context(&wctx->ctx, api, visual,
				      share ? &((struct wc2_context *)share)->ctx : NULL, &functions)) {
		driDestroyOptionCache(&wctx->optionCache);
		wc2_cmd_fini(wctx);
		align_free(wctx);
		*error = __DRI_CTX_ERROR_NO_MEMORY;
		return GL_FALSE;
	}
	ctx = &wctx->ctx;
	dri->driverPrivate = wctx;
	driContextSetFlags(ctx, cfg->flags);
	/* one texture unit; a level fits a bank of the 16 MiB texture memory */
	ctx->Const.MaxTextureUnits = 1;
	ctx->Const.MaxTextureCoordUnits = 1;
	ctx->Const.MaxCombinedTextureImageUnits = 1;
	ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits = 1;
	ctx->Const.MaxTextureSize = 1024;
	_mesa_meta_init(ctx);

	_swrast_CreateContext(ctx);
	_vbo_CreateContext(ctx, false);
	_tnl_CreateContext(ctx);
	_swsetup_CreateContext(ctx);
	swdd = _swrast_GetDeviceDriverReference(ctx);
	swdd->SpanRenderStart = wc2_span_render_start;
	swdd->SpanRenderFinish = wc2_span_render_finish;
	wc2_init_tri_funcs(ctx);
	TNL_CONTEXT(ctx)->Driver.RunPipeline = wc2_run_pipeline;

	wctx->vtx_max = CLAMP(driQueryOptioni(&wctx->optionCache, "wildcat2_vtx_max"), 1,
			      WC2_VTX_MAX_LIMIT);
	if (!wctx->screen->build || driQueryOptionb(&wctx->optionCache, "no_rast")) {
		if (wctx->screen->build)
			fprintf(stderr, "wildcat2: 3D acceleration disabled\n");
		wc2_fallback(wctx, WC2_FALLBACK_DISABLE, true);
	}

	/* blend factors, constant colour and equations in g3[10]/g3[11] (FEATURES-NOTES 2) */
	ctx->Extensions.EXT_blend_color = true;
	ctx->Extensions.EXT_blend_func_separate = true;
	ctx->Extensions.EXT_blend_minmax = true;
	ctx->Extensions.EXT_blend_equation_separate = true;
	ctx->Extensions.ARB_occlusion_query = true;
	ctx->Extensions.ARB_occlusion_query2 = true;
	/* wrap code 3 with the g2[1] border colour; the g2[23] LOD bias range */
	ctx->Extensions.ARB_texture_border_clamp = true;
	ctx->Const.MaxTextureLodBias = 127.0f / 16;
	/* the vendor's ranges (FEATURES-NOTES 11.2): aliased points 1..255, smooth 1..3 */
	ctx->Const.MaxPointSize = 255.0f;
	ctx->Const.MaxPointSizeAA = 3.0f;
	ctx->Const.PointSizeGranularity = 0.01f;
	/* smooth lines 1..1: the board has no antialiased width (FEATURES-NOTES 11.3) */
	ctx->Const.MaxLineWidthAA = 1.0f;
	/* attenuation and sprites as hardware points and quads (wildcat2_tris.c) */
	ctx->Extensions.EXT_point_parameters = true;
	ctx->Extensions.ARB_point_sprite = true;

	_mesa_override_extensions(ctx);
	_mesa_compute_version(ctx);
	if (ctx->Version < cfg->major_version * 10 + cfg->minor_version) {
		wc2_destroy_context(dri);
		*error = __DRI_CTX_ERROR_BAD_VERSION;
		return GL_FALSE;
	}
	_mesa_initialize_dispatch_tables(ctx);
	_mesa_initialize_vbo_vtxfmt(ctx);
	/* the ICD's ARB_imaging (WILDCAT2_IMAGING=0: off) */
	if (env_var_as_boolean("WILDCAT2_IMAGING", true))
		wctx->imaging = dri_imaging_init(ctx);
	wctx->imaging_board = wctx->imaging && env_var_as_boolean("WILDCAT2_IMAGING_BOARD", true);
	*error = __DRI_CTX_ERROR_SUCCESS;
	return GL_TRUE;
}

void wc2_destroy_context(__DRIcontext *dri)
{
	struct wc2_context *wctx = dri->driverPrivate;
	GET_CURRENT_CONTEXT(cur);
	struct gl_context *ctx;

	if (!wctx)
		return;
	ctx = &wctx->ctx;
	/* libGL destroys contexts after closing the display: no loader calls from here on */
	wctx->destroying = true;
	wc2_cmd_flush(wctx);
	_mesa_meta_free(ctx);
	if (cur == ctx)
		_mesa_make_current(NULL, NULL, NULL);
	_swsetup_DestroyContext(ctx);
	_tnl_DestroyContext(ctx);
	_vbo_DestroyContext(ctx);
	_swrast_DestroyContext(ctx);
	if (wctx->imaging)
		dri_imaging_destroy(ctx);
	_mesa_free_context_data(ctx, true);
	driDestroyOptionCache(&wctx->optionCache);
	wc2_cmd_fini(wctx);
	align_free(wctx);
	dri->driverPrivate = NULL;
}

GLboolean wc2_make_current(__DRIcontext *dri, __DRIdrawable *draw, __DRIdrawable *read)
{
	struct wc2_context *wctx = dri ? dri->driverPrivate : NULL;
	struct gl_framebuffer *drawfb, *readfb;
	GET_CURRENT_CONTEXT(cur);

	if (cur && (!wctx || cur != &wctx->ctx))
		_mesa_flush(cur);
	if (!wctx) {
		_mesa_make_current(NULL, NULL, NULL);
		return GL_TRUE;
	}
	if (!draw && !read) {
		drawfb = readfb = _mesa_get_incomplete_framebuffer();
	} else {
		drawfb = draw->driverPrivate;
		readfb = read->driverPrivate;
	}
	if (draw) {
		wc2_update_buffers(wctx, draw);
		dri->dri2.draw_stamp = draw->dri2.stamp;
	}
	if (read && read != draw) {
		wc2_update_buffers(wctx, read);
		dri->dri2.read_stamp = read->dri2.stamp;
	}
	_mesa_make_current(&wctx->ctx, drawfb, readfb);
	return GL_TRUE;
}

GLboolean wc2_unbind_context(__DRIcontext *dri)
{
	_mesa_make_current(NULL, NULL, NULL);
	return GL_TRUE;
}
