// SPDX-License-Identifier: MIT
/*
 * Software span access to Trident renderbuffers (swrast fallbacks + readback).
 * Copyright 2026 René Rebe <rene@exactco.de>  (adapted from mach64 by G. Hughes)
 *
 * SUBMIT is synchronous, so flushing the command buffer is a full wait for
 * rendering; no separate BO wait is needed before CPU access.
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

#include "trident_context.h"
#include "trident_span.h"
#include "trident_swap.h"

#define TRIDENT_RB_CLASS 0x74726472	/* "trdr" */

static void trident_delete_renderbuffer(struct gl_context *ctx,
					struct gl_renderbuffer *rb)
{
	free(trident_renderbuffer(rb)->map_buffer);
	trident_bo_reference(&trident_renderbuffer(rb)->bo, NULL);
	_mesa_delete_renderbuffer(ctx, rb);
}

static GLboolean trident_alloc_window_storage(struct gl_context *ctx,
					      struct gl_renderbuffer *rb,
					      GLenum internalFormat,
					      GLuint width, GLuint height)
{
	rb->Width = width;
	rb->Height = height;
	rb->InternalFormat = internalFormat;
	return GL_TRUE;
}

struct trident_renderbuffer *
trident_create_renderbuffer(mesa_format format, __DRIdrawable *driDrawPriv)
{
	struct trident_renderbuffer *trb = CALLOC_STRUCT(trident_renderbuffer);
	struct gl_renderbuffer *rb;

	if (!trb)
		return NULL;
	rb = &trb->base.Base;
	_mesa_init_renderbuffer(rb, 0);
	rb->ClassID = TRIDENT_RB_CLASS;
	rb->Format = format;
	rb->_BaseFormat = _mesa_get_format_base_format(format);
	rb->InternalFormat = _mesa_get_format_base_format(format);
	rb->Delete = trident_delete_renderbuffer;
	rb->AllocStorage = trident_alloc_window_storage;

	trb->cpp = _mesa_get_format_bytes(format);
	trb->dPriv = driDrawPriv;
	return trb;
}

static void trident_map_renderbuffer(struct gl_context *ctx,
				     struct gl_renderbuffer *rb,
				     GLuint x, GLuint y, GLuint w, GLuint h,
				     GLbitfield mode, GLubyte **out_map,
				     GLint *out_stride, bool flip_y)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	struct trident_renderbuffer *trb = trident_renderbuffer(rb);
	GLubyte *map;
	GLint stride;

	if (rb->ClassID != TRIDENT_RB_CLASS) {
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

	/* synchronous submit: flushing is a full wait for rendering */
	tridentFlushCmdBuf(tmesa);

	map = trident_bo_map(trb->bo);
	if (!map) {
		*out_map = NULL;
		*out_stride = 0;
		return;
	}
	stride = trb->pitch;

	if (trident_swap_needed(trb->cpp)) {
		const GLuint row = (rb->Name == 0) ? rb->Height - y - h : y;

		trb->map_buffer = malloc((size_t)h * stride);
		if (!trb->map_buffer) {
			*out_map = NULL;
			*out_stride = 0;
			return;
		}
		trident_copy_swapped(trb->map_buffer, map + (size_t)row * stride,
				     (size_t)h * stride, trb->cpp);
		trb->map_mode = mode;
		trb->map_row = row;
		trb->map_rows = h;

		map = trb->map_buffer;
		if (rb->Name == 0) {
			map += stride * (h - 1);
			stride = -stride;
		}
		*out_map = map + x * trb->cpp;
		*out_stride = stride;
		return;
	}

	if (rb->Name == 0) {
		map += stride * (rb->Height - 1);
		stride = -stride;
	}
	map += x * trb->cpp;
	map += (GLint)y * stride;
	*out_map = map;
	*out_stride = stride;
}

static void trident_unmap_renderbuffer(struct gl_context *ctx,
				       struct gl_renderbuffer *rb)
{
	struct trident_renderbuffer *trb = trident_renderbuffer(rb);

	if (rb->ClassID != TRIDENT_RB_CLASS) {
		_swrast_unmap_soft_renderbuffer(ctx, rb);
		return;
	}
	if (!trb->map_buffer)
		return;

	if (trb->map_mode & GL_MAP_WRITE_BIT) {
		GLubyte *map = trident_bo_map(trb->bo);
		if (map)
			trident_copy_swapped(
				map + (size_t)trb->map_row * trb->pitch,
				trb->map_buffer,
				(size_t)trb->map_rows * trb->pitch, trb->cpp);
	}
	free(trb->map_buffer);
	trb->map_buffer = NULL;
}

static void trident_span_render_start(struct gl_context *ctx)
{
	tridentFlushCmdBuf(TRIDENT_CONTEXT(ctx));
	_swrast_span_render_start(ctx);
}

static void trident_span_render_finish(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);

	_swrast_flush(ctx);
	_swrast_span_render_finish(ctx);

	if (_mesa_is_winsys_fbo(ctx->DrawBuffer) &&
	    _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
		tmesa->front_buffer_dirty = GL_TRUE;
}

void tridentInitRenderbufferFuncs(struct dd_function_table *functions)
{
	functions->MapRenderbuffer = trident_map_renderbuffer;
	functions->UnmapRenderbuffer = trident_unmap_renderbuffer;
}

void tridentDDInitSpanFuncs(struct gl_context *ctx)
{
	struct swrast_device_driver *swdd = _swrast_GetDeviceDriverReference(ctx);

	swdd->SpanRenderStart = trident_span_render_start;
	swdd->SpanRenderFinish = trident_span_render_finish;
}
