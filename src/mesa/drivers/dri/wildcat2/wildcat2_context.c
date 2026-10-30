// SPDX-License-Identifier: MIT
/*
 * 3Dlabs Wildcat II classic DRI driver: contexts and window buffers.
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * Window buffers are __DRIimages of the image loader (GBM surfaces on
 * KMS).  This first stage renders with swrast straight into the buffer
 * objects, which the kernel maps write combined from the aperture.
 */
#include <stdio.h>
#include <stdlib.h>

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
#include "tnl/tnl.h"
#include "vbo/vbo.h"
#include "util/u_memory.h"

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
	default:
		return NULL;
	}
}

static void wc2_delete_renderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
	_mesa_delete_renderbuffer(ctx, rb);
}

static GLboolean wc2_alloc_window_storage(struct gl_context *ctx, struct gl_renderbuffer *rb,
					  GLenum internal_format, GLuint width, GLuint height)
{
	rb->Width = width;
	rb->Height = height;
	rb->InternalFormat = internal_format;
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

static void wc2_map_renderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb,
				 GLuint x, GLuint y, GLuint w, GLuint h, GLbitfield mode,
				 GLubyte **out_map, GLint *out_stride, bool flip_y)
{
	struct wc2_renderbuffer *wrb = wc2_renderbuffer(rb);
	GLubyte *map;
	GLint stride;

	if (rb->ClassID != WC2_RB_CLASS) {
		_swrast_map_soft_renderbuffer(ctx, rb, x, y, w, h, mode, out_map, out_stride, flip_y);
		return;
	}
	if (!wrb->image || !(map = wc2_bo_map(wrb->image->bo))) {
		*out_map = NULL;
		*out_stride = 0;
		return;
	}
	stride = wrb->image->pitch;
	/* window buffers are stored top down */
	if (flip_y) {
		map += (GLsizeiptr)stride * (rb->Height - 1);
		stride = -stride;
	}
	*out_map = map + (GLsizeiptr)y * stride + x * _mesa_get_format_bytes(rb->Format);
	*out_stride = stride;
}

static void wc2_unmap_renderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
	if (rb->ClassID != WC2_RB_CLASS)
		_swrast_unmap_soft_renderbuffer(ctx, rb);
}

static void wc2_update_buffer(struct gl_renderbuffer *rb, __DRIimage *image)
{
	struct wc2_renderbuffer *wrb = wc2_renderbuffer(rb);

	wrb->image = image;
	rb->Width = image->width;
	rb->Height = image->height;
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

	drawable->lastStamp = drawable->dri2.stamp;
	if (!screen->image.loader)
		return;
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
	if (images.image_mask & __DRI_IMAGE_BUFFER_BACK) {
		drawable->w = images.back->width;
		drawable->h = images.back->height;
		wc2_update_buffer(back, images.back);
	}
	_mesa_resize_framebuffer(&wctx->ctx, fb, drawable->w, drawable->h);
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

static void wc2_span_render_start(struct gl_context *ctx)
{
	wc2_check_buffers(ctx);
	_swrast_map_renderbuffers(ctx);
}

static void wc2_span_render_finish(struct gl_context *ctx)
{
	_swrast_unmap_renderbuffers(ctx);
}

static void wc2_update_state(struct gl_context *ctx)
{
	GLuint new_state = ctx->NewState;

	_swrast_InvalidateState(ctx, new_state);
	_swsetup_InvalidateState(ctx, new_state);
	_tnl_InvalidateState(ctx, new_state);
}

static void wc2_flush(struct gl_context *ctx, unsigned gallium_flush_flags)
{
	struct wc2_context *wctx = wc2_context(ctx);
	__DRIdrawable *draw = wctx->dri->driDrawablePriv;
	__DRIscreen *screen = wctx->screen->dri;

	_swrast_flush(ctx);
	if (draw && _mesa_is_front_buffer_drawing(ctx->DrawBuffer) && screen->image.loader &&
	    screen->image.loader->flushFrontBuffer)
		screen->image.loader->flushFrontBuffer(draw, draw->loaderPrivate);
}

static void wc2_finish(struct gl_context *ctx)
{
	wc2_flush(ctx, 0);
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
	if (!wctx) {
		*error = __DRI_CTX_ERROR_NO_MEMORY;
		return GL_FALSE;
	}
	wctx->screen = driScreen->driverPrivate;
	wctx->dri = dri;
	driParseConfigFiles(&wctx->optionCache, &wctx->screen->optionCache, driScreen->myNum,
			    "wildcat2", NULL, NULL, NULL, 0, NULL, 0);

	_mesa_init_driver_functions(&functions);
	_tnl_init_driver_draw_function(&functions);
	functions.GetString = wc2_get_string;
	functions.UpdateState = wc2_update_state;
	functions.MapRenderbuffer = wc2_map_renderbuffer;
	functions.UnmapRenderbuffer = wc2_unmap_renderbuffer;
	functions.Flush = wc2_flush;
	functions.Finish = wc2_finish;

	if (!_mesa_initialize_context(&wctx->ctx, api, visual,
				      share ? &((struct wc2_context *)share)->ctx : NULL, &functions)) {
		driDestroyOptionCache(&wctx->optionCache);
		align_free(wctx);
		*error = __DRI_CTX_ERROR_NO_MEMORY;
		return GL_FALSE;
	}
	ctx = &wctx->ctx;
	dri->driverPrivate = wctx;
	driContextSetFlags(ctx, cfg->flags);
	_mesa_meta_init(ctx);

	_swrast_CreateContext(ctx);
	_vbo_CreateContext(ctx, false);
	_tnl_CreateContext(ctx);
	_swsetup_CreateContext(ctx);
	_swsetup_Wakeup(ctx);
	swdd = _swrast_GetDeviceDriverReference(ctx);
	swdd->SpanRenderStart = wc2_span_render_start;
	swdd->SpanRenderFinish = wc2_span_render_finish;

	_mesa_override_extensions(ctx);
	_mesa_compute_version(ctx);
	if (ctx->Version < cfg->major_version * 10 + cfg->minor_version) {
		wc2_destroy_context(dri);
		*error = __DRI_CTX_ERROR_BAD_VERSION;
		return GL_FALSE;
	}
	_mesa_initialize_dispatch_tables(ctx);
	_mesa_initialize_vbo_vtxfmt(ctx);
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
	_mesa_meta_free(ctx);
	if (cur == ctx)
		_mesa_make_current(NULL, NULL, NULL);
	_swsetup_DestroyContext(ctx);
	_tnl_DestroyContext(ctx);
	_vbo_DestroyContext(ctx);
	_swrast_DestroyContext(ctx);
	_mesa_free_context_data(ctx, true);
	driDestroyOptionCache(&wctx->optionCache);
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
