// SPDX-License-Identifier: MIT
/*
 * Command submission of the DEC TGA / TGA2 classic DRI driver.
 * Copyright 2026 René Rebe <rene@exactco.de>  (after the trident driver)
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "main/mtypes.h"
#include "main/macros.h"
#include "main/dd.h"
#include "main/fbobject.h"
#include "main/format_pack.h"
#include "main/framebuffer.h"
#include "main/image.h"
#include "main/state.h"
#include "main/stencil.h"
#include "swrast/swrast.h"

#include "tga_context.h"

/* Share of video memory referenced by one submission */
#define TGA_BATCH_VRAM_PERCENT	70

static void tgaSubmit(tgaContextPtr tmesa)
{
	if (!tmesa->cmdbuf.used)
		return;
	tga_cmdbuf_submit(&tmesa->cmdbuf, tmesa->screen->driScreen->fd);
	/* the kernel keeps no state across submissions */
	tmesa->dirty |= TGA_UPLOAD_STATE;
}

/* Room for ndw dwords referencing the buffers, submitting the batch first
 * when it would exceed the limits */
static GLboolean tgaReserveBatch(tgaContextPtr tmesa, struct tga_bo *const *bos,
				 unsigned nr_bos, unsigned ndw)
{
	const uint64_t limit = tmesa->screen->vram_avail *
			       TGA_BATCH_VRAM_PERCENT / 100;
	struct tga_cmdbuf *cb = &tmesa->cmdbuf;

	if (cb->bo_size + tga_cmdbuf_extra_size(cb, bos, nr_bos) > limit ||
	    cb->used + ndw > TGA_CMDBUF_FLUSH_DWORDS)
		tgaSubmit(tmesa);
	return tga_cmdbuf_extra_size(cb, bos, nr_bos) <= limit;
}

static GLboolean tgaEmitState(tgaContextPtr tmesa)
{
	struct tga_renderbuffer *rb = tmesa->draw_rb;
	struct tga_renderbuffer *drb = tmesa->depth_rb;
	struct drm_tga_pkt_state *st;

	st = (struct drm_tga_pkt_state *)
		tga_cmdbuf_packet(&tmesa->cmdbuf, TGA_PKT_STATE, sizeof(*st) / 4);
	if (!st)
		return GL_FALSE;
	memset(st, 0, sizeof(*st));
	st->color_bo = tga_cmdbuf_add_bo(&tmesa->cmdbuf, rb->bo,
					 TGA_SUBMIT_BO_WRITE);
	st->color_offset = 0;
	st->color_pitch = rb->pitch;
	st->width = rb->base.Base.Width;
	st->height = rb->base.Base.Height;
	st->format = rb->cpp == 1 ? TGA_FMT_8 : TGA_FMT_32;
	if (tmesa->state_mode & TGA_MODE_Z) {
		st->depth_bo = tga_cmdbuf_add_bo(&tmesa->cmdbuf, drb->bo,
						 TGA_SUBMIT_BO_READ |
						 TGA_SUBMIT_BO_WRITE);
		st->depth_pitch = drb->pitch;
	} else {
		st->depth_bo = TGA_NO_BO;
	}
	st->mode = tmesa->state_mode;
	st->rop = tmesa->rop;
	st->planemask = tmesa->planemask;
	st->stencil = tmesa->stencil;
	st->stencil_ref = tmesa->stencil_ref;
	st->fg = 0;
	st->data = 0xffff;
	tmesa->dirty &= ~TGA_UPLOAD_STATE;
	return GL_TRUE;
}

/* A primitive packet of ndw dwords after the current state */
uint32_t *tgaPrimPacket(tgaContextPtr tmesa, unsigned type, unsigned ndw)
{
	struct tga_bo *bos[2];
	unsigned nr_bos = 0;

	bos[nr_bos++] = tmesa->draw_rb->bo;
	if (tmesa->state_mode & TGA_MODE_Z) {
		if (!tmesa->depth_rb || !tmesa->depth_rb->bo)
			return NULL;
		bos[nr_bos++] = tmesa->depth_rb->bo;
	}

	if (!tgaReserveBatch(tmesa, bos, nr_bos,
			     2 + sizeof(struct drm_tga_pkt_state) / 4 + ndw)) {
		fprintf(stderr, "tga: render target and depth buffer exceed video memory\n");
		return NULL;
	}
	if ((tmesa->dirty & TGA_UPLOAD_STATE) && !tgaEmitState(tmesa))
		return NULL;
	return tga_cmdbuf_packet(&tmesa->cmdbuf, type, ndw);
}

void tgaFlushCmdBuf(tgaContextPtr tmesa)
{
	tgaSubmit(tmesa);
}

/* Prepare a renderbuffer for CPU access; system memory buffers have no
 * engine access to wait for */
void tgaWaitRenderbuffer(tgaContextPtr tmesa, struct tga_renderbuffer *rb)
{
	if (!rb->bo)
		return;
	if (rb == tmesa->depth_rb &&
	    tmesa->screen->board != TGA_BOARD_24PLUSZ)
		return;
	if (tga_cmdbuf_references(&tmesa->cmdbuf, rb->bo))
		tgaFlushCmdBuf(tmesa);
	tga_bo_wait(rb->bo, 0);
}

static GLboolean tgaTarget(const struct tga_renderbuffer *rb)
{
	return rb && rb->bo && (rb->cpp == 1 || rb->cpp == 4) && !(rb->pitch % 4) &&
	       rb->base.Base.Width <= TGA_MAX_COORD &&
	       rb->base.Base.Height <= TGA_MAX_COORD;
}

static GLboolean tgaFillBuffer(tgaContextPtr tmesa, struct tga_renderbuffer *rb,
			       GLint x, GLint y, GLint w, GLint h, GLuint value,
			       GLuint planemask)
{
	struct drm_tga_pkt_fill *fill;

	if (!tgaTarget(rb) ||
	    !tgaReserveBatch(tmesa, &rb->bo, 1, 1 + sizeof(*fill) / 4))
		return GL_FALSE;

	fill = (struct drm_tga_pkt_fill *)
		tga_cmdbuf_packet(&tmesa->cmdbuf, TGA_PKT_FILL, sizeof(*fill) / 4);
	if (!fill)
		return GL_FALSE;
	fill->bo = tga_cmdbuf_add_bo(&tmesa->cmdbuf, rb->bo, TGA_SUBMIT_BO_WRITE);
	fill->offset = 0;
	fill->pitch = rb->pitch;
	fill->format = rb->cpp == 1 ? TGA_FMT_8 : TGA_FMT_32;
	fill->x = x;
	fill->y = y;
	fill->width = w;
	fill->height = h;
	fill->color = value;
	fill->planemask = planemask;
	return GL_TRUE;
}

/* Every word in the current clear generation, before CPU access by swrast
 * (which keeps the top byte of the Z24 words it writes) */
void tgaResolveDepth(struct tga_renderbuffer *rb)
{
	const uint32_t tag = rb->zgen << 24, cleared = tag | rb->zclear;
	uint32_t *map;
	GLuint i, j;

	if (!rb->zgen || rb->zresolved == rb->zgen || !(map = tga_bo_map(rb->bo)))
		return;
	for (j = 0; j < rb->base.Base.Height; j++) {
		uint32_t *row = map + (size_t)j * (rb->pitch / 4);

		for (i = 0; i < rb->base.Base.Width; i++)
			if ((row[i] & 0xff000000) != tag)
				row[i] = cleared;
	}
	rb->zresolved = rb->zgen;
}

/* The CPU clears a system memory Z buffer, the word's other bits kept */
static void tgaClearCpuDepth(tgaContextPtr tmesa, struct tga_renderbuffer *rb,
			     GLint x, GLint y, GLint w, GLint h, GLuint value,
			     GLuint mask)
{
	uint32_t *map = tga_bo_map(rb->bo);
	GLint i, j;

	if (!map)
		return;
	for (j = y; j < y + h; j++) {
		uint32_t *row = map + (size_t)j * (rb->pitch / 4) + x;

		if (mask != 0xffffffff)
			for (i = 0; i < w; i++)
				row[i] = (row[i] & ~mask) | (value & mask);
		else if (value == (value & 0xff) * 0x01010101)
			memset(row, value & 0xff, (size_t)w * 4);
		else
			for (i = 0; i < w; i++)
				row[i] = value;
	}
}

static void tgaClear(struct gl_context *ctx, GLbitfield mask)
{
	tgaContextPtr tmesa = TGA_CONTEXT(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	struct tga_renderbuffer *drb = tmesa->depth_rb;
	GLint cx, cy, cw, ch;
	GLuint i;

	tgaPrepareRender(tmesa);

	if (!_mesa_is_winsys_fbo(fb) || (tmesa->Fallback & TGA_FALLBACK_DISABLE)) {
		_swrast_Clear(ctx, mask);
		return;
	}

	cx = fb->_Xmin;
	cy = fb->_Ymin;
	cw = fb->_Xmax - cx;
	ch = fb->_Ymax - cy;
	if (cw <= 0 || ch <= 0)
		return;
	/* window system buffers are stored top to bottom */
	cy = fb->Height - cy - ch;

	for (i = 0; i < fb->_NumColorDrawBuffers; i++) {
		gl_buffer_index idx = fb->_ColorDrawBufferIndexes[i];
		struct gl_renderbuffer *rb = fb->_ColorDrawBuffers[i];
		const GLuint cmask = GET_COLORMASK(ctx->Color.ColorMask, i);
		GLuint packed = 0;

		if (idx == BUFFER_NONE || !rb || !(mask & BITFIELD_BIT(idx)) ||
		    (ctx->Color.ColorLogicOpEnabled && ctx->Color.LogicOp != GL_COPY))
			continue;

		_mesa_pack_float_rgba_row(rb->Format, 1,
			(const GLfloat (*)[4])ctx->Color.ClearColor.f, &packed);
		if (tgaFillBuffer(tmesa, tga_renderbuffer(rb), cx, cy, cw, ch,
				  tmesa->dither ? packed & 0xff : packed & 0xffffff,
				  tmesa->dither ?
				  ((cmask & 1) ? 0xe0 : 0) | ((cmask & 2) ? 0x1c : 0) |
				  ((cmask & 4) ? 0x03 : 0) :
				  ((cmask & 1) ? 0xff0000 : 0) |
				  ((cmask & 2) ? 0x00ff00 : 0) |
				  ((cmask & 4) ? 0x0000ff : 0))) {
			mask &= ~BITFIELD_BIT(idx);
			if (idx == BUFFER_FRONT_LEFT)
				tmesa->front_buffer_dirty = GL_TRUE;
		}
	}

	/* Z in bits 23:0, stencil in 31:24 of the same word */
	if ((mask & (BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL)) && drb && drb->bo) {
		GLuint value = 0, zmask = 0;

		if (mask & BUFFER_BIT_DEPTH) {
			if (ctx->Depth.Mask)
				zmask |= 0x00ffffff;
			value |= (GLuint)(ctx->Depth.Clear * 0xffffff) & 0xffffff;
		}
		if ((mask & BUFFER_BIT_STENCIL) && fb->Visual.stencilBits) {
			zmask |= (ctx->Stencil.WriteMask[0] & 0xff) << 24;
			value |= (ctx->Stencil.Clear & 0xff) << 24;
		}
		if (tmesa->screen->board == TGA_BOARD_24PLUSZ) {
			if (!zmask ||
			    tgaFillBuffer(tmesa, drb, cx, cy, cw, ch, value, zmask))
				mask &= ~(BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL);
		} else {
			const GLboolean whole = !cx && !cy &&
				cw == (GLint)drb->base.Base.Width &&
				ch == (GLint)drb->base.Base.Height;

			/* without stencil the top byte is the clear generation: a
			 * whole buffer clear only starts the next one (a memset at
			 * the wrap), partial clears store tagged words */
			if (zmask == 0x00ffffff && !fb->Visual.stencilBits && whole) {
				if (!drb->zgen || drb->zgen == 255) {
					tgaClearCpuDepth(tmesa, drb, 0, 0, cw, ch, 0,
							 0xffffffff);
					drb->zgen = 0;
				}
				drb->zgen++;
				drb->zclear = value & 0xffffff;
				drb->zresolved = 0;
				zmask = 0;
			} else if (zmask == 0x00ffffff && !fb->Visual.stencilBits) {
				/* tagged words of the current generation; the
				 * others keep reading as their own clear value */
				zmask = 0xffffffff;
				value = (drb->zgen << 24) | (value & 0xffffff);
			}
			if (zmask)
				tgaClearCpuDepth(tmesa, drb, cx, cy, cw, ch, value,
						 zmask);
			mask &= ~(BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL);
		}
	}

	if (mask)
		_swrast_Clear(ctx, mask);
}

static void tgaFlush(struct gl_context *ctx, unsigned gallium_flush_flags)
{
	tgaContextPtr tmesa = TGA_CONTEXT(ctx);
	__DRIcontext *driContext = tmesa->driContext;

	tgaFlushCmdBuf(tmesa);

	/* Teardown binds the context without a drawable */
	if (tmesa->front_buffer_dirty && ctx->DrawBuffer &&
	    _mesa_is_winsys_fbo(ctx->DrawBuffer)) {
		__DRIscreen *const screen = tmesa->screen->driScreen;

		if (screen->dri2.loader && screen->dri2.loader->base.version >= 2 &&
		    screen->dri2.loader->flushFrontBuffer &&
		    driContext->driDrawablePriv &&
		    driContext->driDrawablePriv->loaderPrivate) {
			/* The loader flushes this context again while copying */
			tmesa->front_buffer_dirty = GL_FALSE;
			(*screen->dri2.loader->flushFrontBuffer)(
				driContext->driDrawablePriv,
				driContext->driDrawablePriv->loaderPrivate);
		}
	}
}

static void tgaFinish(struct gl_context *ctx)
{
	ctx->Driver.Flush(ctx, 0);
	tga_cmdbuf_finish(&TGA_CONTEXT(ctx)->cmdbuf);
}

/* Engine copy between renderbuffers, buffer relative coordinates; the
 * kernel refuses overlapping rectangles, those go to swrast */
static GLboolean tgaBlit(tgaContextPtr tmesa,
			 struct tga_renderbuffer *src, GLint srcx, GLint srcy,
			 struct tga_renderbuffer *dst, GLint dstx, GLint dsty,
			 GLsizei width, GLsizei height)
{
	struct drm_tga_pkt_copy *copy;
	struct tga_bo *bos[2] = { src->bo, dst->bo };

	if (!tgaTarget(src) || !tgaTarget(dst) || src->bo == dst->bo)
		return GL_FALSE;
	if (!tgaReserveBatch(tmesa, bos, 2, 1 + sizeof(*copy) / 4))
		return GL_FALSE;

	copy = (struct drm_tga_pkt_copy *)
		tga_cmdbuf_packet(&tmesa->cmdbuf, TGA_PKT_COPY, sizeof(*copy) / 4);
	if (!copy)
		return GL_FALSE;
	copy->src_bo = tga_cmdbuf_add_bo(&tmesa->cmdbuf, src->bo,
					 TGA_SUBMIT_BO_READ);
	copy->src_offset = 0;
	copy->src_pitch = src->pitch;
	copy->dst_bo = tga_cmdbuf_add_bo(&tmesa->cmdbuf, dst->bo,
					 TGA_SUBMIT_BO_WRITE);
	copy->dst_offset = 0;
	copy->dst_pitch = dst->pitch;
	copy->format = dst->cpp == 1 ? TGA_FMT_8 : TGA_FMT_32;
	copy->src_x = srcx;
	copy->src_y = srcy;
	copy->dst_x = dstx;
	copy->dst_y = dsty;
	copy->width = width;
	copy->height = height;
	return GL_TRUE;
}

/* CopyPixels with the engine, without zoom, transfer or fragment ops */
static GLboolean tgaTryCopyPixels(struct gl_context *ctx, GLint srcx, GLint srcy,
				  GLsizei width, GLsizei height,
				  GLint dstx, GLint dsty, GLenum type)
{
	tgaContextPtr tmesa = TGA_CONTEXT(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	struct gl_framebuffer *read_fb = ctx->ReadBuffer;
	struct tga_renderbuffer *src, *dst;
	GLint orig_dstx, orig_dsty, orig_srcx, orig_srcy;

	if (type != GL_COLOR ||
	    !_mesa_is_winsys_fbo(fb) || !_mesa_is_winsys_fbo(read_fb) ||
	    fb->_NumColorDrawBuffers != 1 || !fb->_ColorDrawBuffers[0] ||
	    !read_fb->_ColorReadBuffer || ctx->_ImageTransferState ||
	    ctx->Depth.Test || _mesa_stencil_is_enabled(ctx) ||
	    ctx->Fog.Enabled || ctx->Texture._MaxEnabledTexImageUnit != -1 ||
	    ctx->Color.AlphaEnabled || ctx->Color.BlendEnabled ||
	    ctx->Color.ColorLogicOpEnabled ||
	    GET_COLORMASK(ctx->Color.ColorMask, 0) != 0xf ||
	    ctx->Pixel.ZoomX != 1.0F || ctx->Pixel.ZoomY != 1.0F)
		return GL_FALSE;

	dst = tga_renderbuffer(fb->_ColorDrawBuffers[0]);
	src = tga_renderbuffer(read_fb->_ColorReadBuffer);
	if (!src->bo || !dst->bo || src->bo == dst->bo)
		return GL_FALSE;

	tgaPrepareRender(tmesa);
	_mesa_update_state(ctx);

	orig_dstx = dstx;
	orig_dsty = dsty;
	if (!_mesa_clip_to_region(fb->_Xmin, fb->_Ymin, fb->_Xmax, fb->_Ymax,
				  &dstx, &dsty, &width, &height))
		return GL_TRUE;
	srcx += dstx - orig_dstx;
	srcy += dsty - orig_dsty;

	orig_srcx = srcx;
	orig_srcy = srcy;
	if (!_mesa_clip_to_region(0, 0, read_fb->Width, read_fb->Height,
				  &srcx, &srcy, &width, &height))
		return GL_TRUE;
	dstx += srcx - orig_srcx;
	dsty += srcy - orig_srcy;

	if (!tgaBlit(tmesa, src, srcx, read_fb->Height - srcy - height,
		     dst, dstx, fb->Height - dsty - height, width, height))
		return GL_FALSE;

	if (_mesa_is_front_buffer_drawing(fb))
		tmesa->front_buffer_dirty = GL_TRUE;
	return GL_TRUE;
}

static void tgaCopyPixels(struct gl_context *ctx, GLint srcx, GLint srcy,
			  GLsizei width, GLsizei height,
			  GLint dstx, GLint dsty, GLenum type)
{
	if (!tgaTryCopyPixels(ctx, srcx, srcy, width, height, dstx, dsty, type))
		_swrast_CopyPixels(ctx, srcx, srcy, width, height, dstx, dsty,
				   type);
}

void tgaInitIoctlFuncs(struct dd_function_table *functions)
{
	functions->Clear = tgaClear;
	functions->Flush = tgaFlush;
	functions->Finish = tgaFinish;
	functions->CopyPixels = tgaCopyPixels;
}
