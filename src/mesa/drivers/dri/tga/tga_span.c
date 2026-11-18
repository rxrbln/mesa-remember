// SPDX-License-Identifier: MIT
/*
 * Software span access to TGA renderbuffers (swrast fallbacks, readback).
 * Copyright 2026 René Rebe <rene@exactco.de>  (after the trident driver)
 *
 * CPU access flushes the batch that references the buffer and waits for
 * the engine (tgaWaitRenderbuffer); system memory depth buffers are only
 * ever touched by the CPU.
 */
#include <stdlib.h>

#include "main/mtypes.h"
#include "main/formats.h"
#include "main/renderbuffer.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "swrast/swrast.h"
#include "swrast/s_context.h"
#include "swrast/s_renderbuffer.h"
#include "util/u_memory.h"

#include "tga_context.h"

#define TGA_RB_CLASS 0x74676172	/* "tgar" */

static void tga_delete_renderbuffer(struct gl_context *ctx,
				    struct gl_renderbuffer *rb)
{
	tga_bo_reference(&tga_renderbuffer(rb)->bo, NULL);
	_mesa_delete_renderbuffer(ctx, rb);
}

static GLboolean tga_alloc_window_storage(struct gl_context *ctx,
					  struct gl_renderbuffer *rb,
					  GLenum internalFormat,
					  GLuint width, GLuint height)
{
	rb->Width = width;
	rb->Height = height;
	rb->InternalFormat = internalFormat;
	return GL_TRUE;
}

struct tga_renderbuffer *
tga_create_renderbuffer(mesa_format format, __DRIdrawable *driDrawPriv)
{
	struct tga_renderbuffer *trb = CALLOC_STRUCT(tga_renderbuffer);
	struct gl_renderbuffer *rb;

	if (!trb)
		return NULL;
	rb = &trb->base.Base;
	_mesa_init_renderbuffer(rb, 0);
	rb->ClassID = TGA_RB_CLASS;
	rb->Format = format;
	rb->_BaseFormat = _mesa_get_format_base_format(format);
	rb->InternalFormat = _mesa_get_format_base_format(format);
	rb->Delete = tga_delete_renderbuffer;
	rb->AllocStorage = tga_alloc_window_storage;

	trb->cpp = _mesa_get_format_bytes(format);
	trb->dPriv = driDrawPriv;
	return trb;
}

static void tga_map_renderbuffer(struct gl_context *ctx,
				 struct gl_renderbuffer *rb,
				 GLuint x, GLuint y, GLuint w, GLuint h,
				 GLbitfield mode, GLubyte **out_map,
				 GLint *out_stride, bool flip_y)
{
	struct tga_renderbuffer *trb = tga_renderbuffer(rb);
	GLubyte *map;
	GLint stride;

	if (rb->ClassID != TGA_RB_CLASS) {
		_swrast_map_soft_renderbuffer(ctx, rb, x, y, w, h, mode,
					      out_map, out_stride, flip_y);
		return;
	}
	assert((rb->Name == 0) == flip_y);

	if (!trb->bo) {
		*out_map = NULL;
		*out_stride = 0;
		return;
	}

	tgaWaitRenderbuffer(TGA_CONTEXT(ctx), trb);
	/* swrast rendering touches Z only with the depth test (glBitmap text
	 * mapped and resolved the whole buffer every frame) */
	if (!TGA_CONTEXT(ctx)->swrast_rendering || ctx->Depth.Test)
		tgaResolveDepth(trb);

	map = tga_bo_map(trb->bo);
	if (!map) {
		*out_map = NULL;
		*out_stride = 0;
		return;
	}
	stride = trb->pitch;
	if (rb->Name == 0) {
		map += stride * (rb->Height - 1);
		stride = -stride;
	}
	map += x * trb->cpp;
	map += (GLint)y * stride;
	*out_map = map;
	*out_stride = stride;
}

static void tga_unmap_renderbuffer(struct gl_context *ctx,
				   struct gl_renderbuffer *rb)
{
	if (rb->ClassID != TGA_RB_CLASS)
		_swrast_unmap_soft_renderbuffer(ctx, rb);
}

static void tga_span_render_start(struct gl_context *ctx)
{
	tgaContextPtr tmesa = TGA_CONTEXT(ctx);

	tgaFlushCmdBuf(tmesa);
	tmesa->swrast_rendering = GL_TRUE;
	_swrast_span_render_start(ctx);
	tmesa->swrast_rendering = GL_FALSE;
}

static void tga_span_render_finish(struct gl_context *ctx)
{
	tgaContextPtr tmesa = TGA_CONTEXT(ctx);

	_swrast_flush(ctx);
	_swrast_span_render_finish(ctx);

	if (_mesa_is_winsys_fbo(ctx->DrawBuffer) &&
	    _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
		tmesa->front_buffer_dirty = GL_TRUE;
}

void tgaInitRenderbufferFuncs(struct dd_function_table *functions)
{
	functions->MapRenderbuffer = tga_map_renderbuffer;
	functions->UnmapRenderbuffer = tga_unmap_renderbuffer;
}

void tgaDDInitSpanFuncs(struct gl_context *ctx)
{
	struct swrast_device_driver *swdd = _swrast_GetDeviceDriverReference(ctx);

	swdd->SpanRenderStart = tga_span_render_start;
	swdd->SpanRenderFinish = tga_span_render_finish;
}
