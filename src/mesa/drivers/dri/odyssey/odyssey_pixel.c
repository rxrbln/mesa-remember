// SPDX-License-Identifier: MIT
/*
 * SGI VPro (Odyssey) CPU access to the colour buffers
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * The board has no CPU-visible frame buffer: ReadPixels and the software
 * rasterizer (DrawPixels, CopyPixels, Bitmap, accumulation and the state
 * fallbacks) work on a host copy that DRM_ODYSSEY_XFER moves between the
 * render target and a SYSTEM object (3D 6/6a, the kernel builds the
 * descriptors).  The copy is fetched when the board drew since and written
 * back before the board draws again.  Depth and stencil are not read back
 * (the board's depth word is a normalized eye distance whose stored format
 * is open, NOTES.md): the software rasterizer has its own depth and stencil
 * buffers, cleared with glClear.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/format_pack.h"
#include "main/framebuffer.h"
#include "main/macros.h"
#include "main/renderbuffer.h"
#include "swrast/swrast.h"
#include "swrast/s_renderbuffer.h"
#include "drm-uapi/odyssey_drm.h"

#include "odyssey_context.h"

#define ODY_RB_CLASS	0x0d550001

static bool ody_rb_is_board(struct gl_renderbuffer *rb)
{
	return rb && rb->ClassID == ODY_RB_CLASS && ody_renderbuffer(rb)->bo;
}

static uint32_t ody_rb_host_pitch(struct ody_renderbuffer *orb)
{
	return orb->base.Base.Width * 4;
}

static bool ody_rb_fetch(struct ody_context *octx, struct ody_renderbuffer *orb)
{
	struct gl_renderbuffer *rb = &orb->base.Base;
	const uint64_t size = (uint64_t)ody_rb_host_pitch(orb) * rb->Height;

	if (!orb->stage || orb->stage->size < size) {
		ody_bo_reference(&orb->stage, NULL);
		orb->stage = ody_bo_create_system(octx->screen->fd, size);
		if (!orb->stage || !ody_bo_map(orb->stage))
			return false;
		orb->host_valid = false;
	}
	if (orb->host_valid)
		return true;
	ody_cmd_finish(octx);
	if (ody_xfer(octx->screen->fd, ODYSSEY_XFER_TO_HOST, ODYSSEY_FMT_RGBA8888, orb->bo->handle,
		     orb->stage, 0, ody_rb_host_pitch(orb), 0, 0, rb->Width, rb->Height, true,
		     NULL)) {
		fprintf(stderr, "odyssey: colour buffer readback failed\n");
		return false;
	}
	orb->host_valid = true;
	orb->board_dirty = false;
	return true;
}

/* CPU writes go to the board before the board draws or the buffer is shown */
void ody_rb_sync_board(struct ody_context *octx, struct ody_renderbuffer *orb)
{
	struct gl_renderbuffer *rb;

	if (!orb || !orb->host_dirty || !orb->bo || !orb->stage)
		return;
	rb = &orb->base.Base;
	ody_cmd_finish(octx);
	if (ody_xfer(octx->screen->fd, ODYSSEY_XFER_TO_BOARD, ODYSSEY_FMT_RGBA8888, orb->bo->handle,
		     orb->stage, 0, ody_rb_host_pitch(orb), 0, 0, rb->Width, rb->Height, true,
		     NULL))
		fprintf(stderr, "odyssey: colour buffer upload failed\n");
	orb->host_dirty = false;
}

void ody_rb_invalidate_host(struct ody_renderbuffer *orb)
{
	if (orb)
		orb->host_valid = false;
}

static void ody_map_renderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb, GLuint x,
				 GLuint y, GLuint w, GLuint h, GLbitfield mode, GLubyte **out_map,
				 GLint *out_stride, bool flip_y)
{
	struct ody_context *octx = ody_context(ctx);
	struct ody_renderbuffer *orb = ody_renderbuffer(rb);
	const GLint pitch = ody_rb_host_pitch(orb);
	GLubyte *base;

	if (!ody_rb_is_board(rb)) {
		_swrast_map_soft_renderbuffer(ctx, rb, x, y, w, h, mode, out_map, out_stride,
					      flip_y);
		return;
	}
	if (!ody_rb_fetch(octx, orb)) {
		*out_map = NULL;
		*out_stride = 0;
		return;
	}
	base = orb->stage->map;
	/* host rows are top down like the board's */
	if (flip_y) {
		*out_map = base + (GLint)(rb->Height - 1 - y) * pitch + x * 4;
		*out_stride = -pitch;
	} else {
		*out_map = base + (GLint)y * pitch + x * 4;
		*out_stride = pitch;
	}
	orb->map_mode = mode;
}

static void ody_unmap_renderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
	struct ody_renderbuffer *orb = ody_renderbuffer(rb);

	if (!ody_rb_is_board(rb)) {
		_swrast_unmap_soft_renderbuffer(ctx, rb);
		return;
	}
	if (orb->map_mode & GL_MAP_WRITE_BIT)
		orb->host_dirty = true;
	orb->map_mode = 0;
}

/* first software depth/stencil use: start from the clear values */
static void ody_soft_ds_init(struct gl_context *ctx)
{
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	struct gl_renderbuffer *rb;
	GLubyte *map;
	GLint stride;
	GLuint y;

	if (!fb)
		return;
	rb = fb->Attachment[BUFFER_DEPTH].Renderbuffer;
	if (rb && rb->Width && rb->Height) {
		_swrast_map_soft_renderbuffer(ctx, rb, 0, 0, rb->Width, rb->Height, GL_MAP_WRITE_BIT,
					      &map, &stride, false);
		for (y = 0; map && y < rb->Height; y++) {
			GLfloat *z = malloc(rb->Width * sizeof(GLfloat));
			GLuint i;

			if (!z)
				break;
			for (i = 0; i < rb->Width; i++)
				z[i] = (GLfloat)ctx->Depth.Clear;
			_mesa_pack_float_z_row(rb->Format, rb->Width, z, map + (GLint)y * stride);
			free(z);
		}
		_swrast_unmap_soft_renderbuffer(ctx, rb);
	}
	rb = fb->Attachment[BUFFER_STENCIL].Renderbuffer;
	if (rb && rb != fb->Attachment[BUFFER_DEPTH].Renderbuffer && rb->Width && rb->Height) {
		GLubyte *s = malloc(rb->Width);

		_swrast_map_soft_renderbuffer(ctx, rb, 0, 0, rb->Width, rb->Height, GL_MAP_WRITE_BIT,
					      &map, &stride, false);
		if (s) {
			memset(s, ctx->Stencil.Clear & 0xff, rb->Width);
			for (y = 0; map && y < rb->Height; y++)
				_mesa_pack_ubyte_stencil_row(rb->Format, rb->Width, s,
							     map + (GLint)y * stride);
			free(s);
		}
		_swrast_unmap_soft_renderbuffer(ctx, rb);
	}
}

void ody_span_render_start(struct gl_context *ctx)
{
	struct ody_context *octx = ody_context(ctx);

	ody_prim_end(octx);
	ody_cmd_flush(octx);
	if (!octx->soft_depth_used) {
		octx->soft_depth_used = true;
		ody_soft_ds_init(ctx);
	}
	_swrast_span_render_start(ctx);
}

void ody_span_render_finish(struct gl_context *ctx)
{
	_swrast_span_render_finish(ctx);
}

void ody_init_pixel_funcs(struct dd_function_table *functions)
{
	functions->MapRenderbuffer = ody_map_renderbuffer;
	functions->UnmapRenderbuffer = ody_unmap_renderbuffer;
}

static void ody_delete_renderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
	struct ody_renderbuffer *orb = ody_renderbuffer(rb);

	ody_bo_reference(&orb->stage, NULL);
	ody_bo_reference(&orb->bo, NULL);
	_mesa_delete_renderbuffer(ctx, rb);
}

/* window buffers: the storage is the DRI2 buffer, only the size follows */
static GLboolean ody_alloc_window_storage(struct gl_context *ctx, struct gl_renderbuffer *rb,
					  GLenum internalFormat, GLuint width, GLuint height)
{
	(void)ctx;
	(void)internalFormat;
	if (rb->Width != width || rb->Height != height)
		ody_renderbuffer(rb)->host_valid = false;
	rb->Width = width;
	rb->Height = height;
	return GL_TRUE;
}

/* colour buffer of a window, backed by a DRI2 buffer of the X server */
struct ody_renderbuffer *ody_create_renderbuffer(mesa_format format, bool soft)
{
	struct ody_renderbuffer *orb = calloc(1, sizeof(*orb));
	struct gl_renderbuffer *rb;

	(void)soft;
	if (!orb)
		return NULL;
	rb = &orb->base.Base;
	_mesa_init_renderbuffer(rb, 0);
	rb->ClassID = ODY_RB_CLASS;
	rb->_BaseFormat = _mesa_get_format_base_format(format);
	rb->Format = format;
	rb->InternalFormat = rb->_BaseFormat;
	rb->Delete = ody_delete_renderbuffer;
	rb->AllocStorage = ody_alloc_window_storage;
	return orb;
}
