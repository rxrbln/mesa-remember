// SPDX-License-Identifier: MIT
/*
 * Command submission of the Trident classic DRI driver.
 * Copyright 2026 René Rebe <rene@exactco.de>  (after the s3v driver)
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

#include "trident_context.h"
#include "trident_ioctl.h"

/* Share of video memory referenced by one submission */
#define TRIDENT_BATCH_VRAM_PERCENT	70

static void
tridentSubmit(tridentContextPtr tmesa)
{
	if (!tmesa->cmdbuf.used)
		return;

	trident_cmdbuf_submit(&tmesa->cmdbuf, tmesa->screen->driScreen->fd);

	/* The kernel does not preserve hardware state across submissions */
	tmesa->dirty |= TRIDENT_UPLOAD_ALL;
}

/*
 * Make room for ndw dwords referencing the given buffers in the current
 * batch, submitting it first if it would exceed the limits.  Returns
 * GL_FALSE if the buffers can never fit together.
 */
static GLboolean
tridentReserveBatch(tridentContextPtr tmesa, struct trident_bo *const *bos,
		    unsigned nr_bos, unsigned ndw)
{
	const uint64_t limit = tmesa->screen->vram_avail *
			       TRIDENT_BATCH_VRAM_PERCENT / 100;
	struct trident_cmdbuf *cb = &tmesa->cmdbuf;

	if (cb->bo_size + trident_cmdbuf_extra_size(cb, bos, nr_bos) > limit ||
	    cb->used + ndw > TRIDENT_CMDBUF_FLUSH_DWORDS)
		tridentSubmit(tmesa);

	return trident_cmdbuf_extra_size(cb, bos, nr_bos) <= limit;
}

/* Emit the dirty state ahead of ndw dwords of triangle data */
static GLboolean
tridentEmitHwState(tridentContextPtr tmesa, unsigned ndw)
{
	struct trident_renderbuffer *rb = tmesa->draw_rb;
	struct trident_renderbuffer *drb = tmesa->depth_rb;
	const GLboolean zbuf = tmesa->depth_test && drb && drb->bo;
	struct trident_bo *bos[4];
	unsigned nr_bos = 0;

	bos[nr_bos++] = rb->bo;
	if (zbuf)
		bos[nr_bos++] = drb->bo;
	if (tmesa->tex_bo)
		bos[nr_bos++] = tmesa->tex_bo;
	if (tmesa->two_pass)
		bos[nr_bos++] = tmesa->strip_bo;

	if (!tridentReserveBatch(tmesa, bos, nr_bos,
				 1 + sizeof(struct drm_trident_pkt_context) / 4 +
				 ndw)) {
		fprintf(stderr, "trident: render target and texture exceed video memory\n");
		return GL_FALSE;
	}

	if (tmesa->dirty & TRIDENT_UPLOAD_CONTEXT) {
		struct drm_trident_pkt_context *c;

		c = (struct drm_trident_pkt_context *)
			trident_cmdbuf_packet(&tmesa->cmdbuf, TRIDENT_PKT_CONTEXT,
					      sizeof(*c) / 4);
		if (!c)
			return GL_FALSE;

		c->color_bo = trident_cmdbuf_add_bo(&tmesa->cmdbuf, rb->bo,
						    TRIDENT_SUBMIT_BO_WRITE);
		c->color_offset = 0;
		c->color_pitch = rb->pitch;
		c->width = rb->base.Base.Width;
		c->height = rb->base.Base.Height;
		c->cpp = rb->cpp;
		c->flags = tmesa->ctx_flags;
		if (zbuf) {
			c->depth_bo = trident_cmdbuf_add_bo(&tmesa->cmdbuf, drb->bo,
				TRIDENT_SUBMIT_BO_READ |
				((tmesa->ctx_flags & TRIDENT_CTX_ZWRITE) ?
				 TRIDENT_SUBMIT_BO_WRITE : 0));
			c->zfunc = tmesa->zfunc;
		} else {
			c->depth_bo = TRIDENT_NO_BO;
			c->zfunc = TRIDENT_ZCMP_ALWAYS;
			c->flags &= ~TRIDENT_CTX_ZWRITE;
		}
		c->depth_offset = 0;
		if (tmesa->tex_bo) {
			c->tex_bo = trident_cmdbuf_add_bo(&tmesa->cmdbuf,
							  tmesa->tex_bo,
							  TRIDENT_SUBMIT_BO_READ);
			c->tex_log2_width = tmesa->CurrentTexObj->log2w;
			c->tex_log2_height = tmesa->CurrentTexObj->log2h;
			c->tex_levels = tmesa->tex_levels;
		} else {
			c->tex_bo = TRIDENT_NO_BO;
			c->tex_log2_width = 0;
			c->tex_log2_height = 0;
			c->tex_levels = 1;
			c->flags &= ~(TRIDENT_CTX_PERSPECTIVE | TRIDENT_CTX_MODULATE |
				      TRIDENT_CTX_BILINEAR | TRIDENT_CTX_MIPMAP |
				      TRIDENT_CTX_CLAMP | TRIDENT_CTX_TEX_KEY);
		}
		c->tex_offset = 0;
		c->blend_src = tmesa->blend_src;
		c->blend_dst = tmesa->blend_dst;
		c->alpha_func = tmesa->alpha_func;
		c->alpha_ref = tmesa->alpha_ref;
		c->tex_key = (c->flags & TRIDENT_CTX_TEX_KEY) ? tmesa->tex_key : 0;
		c->fog_color = tmesa->fog_color;
		c->rop = tmesa->rop;
		c->clip_x0 = tmesa->clip_x0;
		c->clip_y0 = tmesa->clip_y0;
		c->clip_x1 = tmesa->clip_x1;
		c->clip_y1 = tmesa->clip_y1;
	}

	tmesa->dirty = 0;

	if (rb->base.Base.Name == 0 &&
	    tmesa->glCtx.DrawBuffer->_ColorDrawBufferIndexes[0] == BUFFER_FRONT_LEFT)
		tmesa->front_buffer_dirty = GL_TRUE;

	return GL_TRUE;
}

/* Turn the pending vertices into a triangle packet, after any state */
void
tridentFlushVertices(tridentContextPtr tmesa)
{
	GLuint ndw = tmesa->vb_used;
	uint32_t *pkt;

	if (!ndw)
		return;

	tmesa->vb_used = 0;

	if (!tmesa->draw_rb || !tmesa->draw_rb->bo) {
		tmesa->vb_pass_used[0] = tmesa->vb_pass_used[1] = 0;
		return;
	}

	if (tmesa->vb_kind == TRIDENT_VB_MULTI) {
		const unsigned head = sizeof(struct drm_trident_pkt_multi_tri) / 4;
		const GLuint ns = tmesa->vb_pass_used[0], nf = tmesa->vb_pass_used[1];
		struct drm_trident_pkt_multi_tri *p;

		tmesa->vb_pass_used[0] = tmesa->vb_pass_used[1] = 0;
		if (!tridentEmitHwState(tmesa, 1 + head + ndw + ns + nf))
			return;
		pkt = trident_cmdbuf_packet(&tmesa->cmdbuf, TRIDENT_PKT_MULTI_TRI,
					    head + ndw + ns + nf);
		if (!pkt)
			return;
		p = (struct drm_trident_pkt_multi_tri *)pkt;
		p->tri_dwords = ndw;
		p->specular_dwords = ns;
		p->fog_dwords = nf;
		memcpy(pkt + head, tmesa->vb, ndw * 4);
		memcpy(pkt + head + ndw, tmesa->vb_pass[0], ns * 4);
		memcpy(pkt + head + ndw + ns, tmesa->vb_pass[1], nf * 4);
		return;
	}

	if (!tridentEmitHwState(tmesa, ndw + 1))
		return;

	pkt = trident_cmdbuf_packet(&tmesa->cmdbuf,
				    tmesa->vb_kind == TRIDENT_VB_TRI ? TRIDENT_PKT_TRI :
				    tmesa->vb_kind == TRIDENT_VB_VTX ? TRIDENT_PKT_VTX :
				    TRIDENT_PKT_LINES, ndw);
	if (pkt)
		memcpy(pkt, tmesa->vb, ndw * 4);
}

/* Room for ndw dwords of one kind; a line packet starts with its kind word */
GLboolean
tridentReserveKind(tridentContextPtr tmesa, GLuint kind, GLuint ndw)
{
	if (tmesa->vb_used && tmesa->vb_kind != kind)
		tridentFlushVertices(tmesa);
	if (tmesa->vb_used + ndw + 1 > tmesa->vb_size)
		tridentFlushVertices(tmesa);
	tmesa->vb_kind = kind;
	if (!tmesa->vb_used &&
	    (kind == TRIDENT_VB_LINES || kind == TRIDENT_VB_POINTS))
		tmesa->vb[tmesa->vb_used++] =
			kind == TRIDENT_VB_POINTS ? TRIDENT_LINES_POINTS : 0;
	return tmesa->vb_used + ndw <= tmesa->vb_size;
}

/* One triangle in two passes (TRIDENT_PKT_STRIP_TRI), after the state */
void tridentEmitStrip(tridentContextPtr tmesa, const struct tr_setup_strip *k,
		      const uint32_t *w)
{
	const unsigned head = sizeof(struct drm_trident_pkt_strip_tri) / 4;
	struct drm_trident_pkt_strip_tri *p;
	uint32_t *pkt;

	tridentFlushVertices(tmesa);
	if (!tmesa->draw_rb || !tmesa->draw_rb->bo ||
	    !tridentEmitHwState(tmesa, 1 + head + k->n1 + k->n2))
		return;
	pkt = trident_cmdbuf_packet(&tmesa->cmdbuf, TRIDENT_PKT_STRIP_TRI,
				    head + k->n1 + k->n2);
	if (!pkt)
		return;
	p = (struct drm_trident_pkt_strip_tri *)pkt;
	p->strip_bo = trident_cmdbuf_add_bo(&tmesa->cmdbuf, tmesa->strip_bo,
					    TRIDENT_SUBMIT_BO_READ |
					    TRIDENT_SUBMIT_BO_WRITE);
	p->strip_offset = 0;
	p->x = k->x;
	p->y = k->y;
	p->log2_width = k->log2w;
	p->pass1_dwords = k->n1;
	p->pass2_dwords = k->n2;
	memcpy(pkt + head, w, (k->n1 + k->n2) * 4);
}

/* Room for n more dwords in a growing pass buffer */
static GLboolean
trident_pass_room(GLuint **buf, GLuint *size, GLuint used, GLuint n)
{
	GLuint want = MAX2(*size * 2, used + n);
	GLuint *p;

	if (used + n <= *size)
		return GL_TRUE;
	p = realloc(*buf, want * sizeof(GLuint));
	if (!p)
		return GL_FALSE;
	*buf = p;
	*size = want;
	return GL_TRUE;
}

/* A textured triangle with its specular and fog passes into the batch */
void tridentQueueMulti(tridentContextPtr tmesa, const uint32_t *w1, unsigned n1,
		       const uint32_t *ws, unsigned ns, const uint32_t *wf,
		       unsigned nf)
{
	const uint32_t *w[2] = { ws, wf };
	const unsigned n[2] = { ns, nf };
	unsigned i;

	/* a packet holds at most 0xffff dwords, header struct included */
	if (tmesa->vb_kind == TRIDENT_VB_MULTI &&
	    sizeof(struct drm_trident_pkt_multi_tri) / 4 + tmesa->vb_used +
	    tmesa->vb_pass_used[0] + tmesa->vb_pass_used[1] + n1 + ns + nf >
	    0xffff)
		tridentFlushVertices(tmesa);
	if (!tmesa->draw_rb || !tridentReserveKind(tmesa, TRIDENT_VB_MULTI, n1))
		return;
	for (i = 0; i < 2; i++)
		if (!trident_pass_room(&tmesa->vb_pass[i], &tmesa->vb_pass_size[i],
				       tmesa->vb_pass_used[i], n[i]))
			return;
	memcpy(tmesa->vb + tmesa->vb_used, w1, n1 * 4);
	tmesa->vb_used += n1;
	for (i = 0; i < 2; i++) {
		memcpy(tmesa->vb_pass[i] + tmesa->vb_pass_used[i], w[i], n[i] * 4);
		tmesa->vb_pass_used[i] += n[i];
	}
}

/* Room for ndw more vertex dwords, flushing the full buffer */
GLboolean
tridentReserveVertices(tridentContextPtr tmesa, GLuint ndw)
{
	return tridentReserveKind(tmesa, TRIDENT_VB_TRI, ndw);
}

void
tridentFlushCmdBuf(tridentContextPtr tmesa)
{
	FLUSH_BATCH(tmesa);
	tridentSubmit(tmesa);
}

/* Prepare a renderbuffer for CPU access */
void
tridentWaitRenderbuffer(tridentContextPtr tmesa,
			struct trident_renderbuffer *rb, GLbitfield mode)
{
	if (!rb->bo)
		return;

	if (trident_cmdbuf_references(&tmesa->cmdbuf, rb->bo) ||
	    (tmesa->vb_used && (rb == tmesa->draw_rb || rb == tmesa->depth_rb)))
		tridentFlushCmdBuf(tmesa);

	trident_bo_wait(rb->bo, 0);
}

/* The 2D engine limits of the kernel interface */
static GLboolean
tridentBlitTarget(const struct trident_renderbuffer *rb)
{
	return rb->bo && (rb->cpp == 1 || rb->cpp == 2 || rb->cpp == 4) &&
	       !(rb->pitch % 8) && !(rb->pitch % rb->cpp) &&
	       rb->pitch / rb->cpp <= 4096 && rb->base.Base.Width <= 2048 &&
	       rb->base.Base.Height <= 2048;
}

/* Screen to screen copy between renderbuffers of the same format, buffer
 * relative coordinates
 */
static GLboolean
tridentBlit(tridentContextPtr tmesa,
	    struct trident_renderbuffer *src, GLint srcx, GLint srcy,
	    struct trident_renderbuffer *dst, GLint dstx, GLint dsty,
	    GLsizei width, GLsizei height)
{
	struct drm_trident_pkt_blit *blit;
	struct trident_bo *bos[2] = { src->bo, dst->bo };

	if (!tridentBlitTarget(src) || !tridentBlitTarget(dst) ||
	    src->cpp != dst->cpp)
		return GL_FALSE;

	FLUSH_BATCH(tmesa);

	if (!tridentReserveBatch(tmesa, bos, 2, 1 + sizeof(*blit) / 4))
		return GL_FALSE;

	blit = (struct drm_trident_pkt_blit *)
		trident_cmdbuf_packet(&tmesa->cmdbuf, TRIDENT_PKT_BLIT,
				      sizeof(*blit) / 4);
	if (!blit)
		return GL_FALSE;

	blit->src_bo = trident_cmdbuf_add_bo(&tmesa->cmdbuf, src->bo,
					     TRIDENT_SUBMIT_BO_READ);
	blit->src_offset = 0;
	blit->src_pitch = src->pitch;
	blit->dst_bo = trident_cmdbuf_add_bo(&tmesa->cmdbuf, dst->bo,
					     TRIDENT_SUBMIT_BO_WRITE);
	blit->dst_offset = 0;
	blit->dst_pitch = dst->pitch;
	blit->cpp = dst->cpp;
	blit->src_x = srcx;
	blit->src_y = srcy;
	blit->dst_x = dstx;
	blit->dst_y = dsty;
	blit->width = width;
	blit->height = height;

	/* Restore the 3D state before the next primitive */
	tmesa->dirty |= TRIDENT_UPLOAD_ALL;
	return GL_TRUE;
}

static GLboolean
tridentFillBuffer(tridentContextPtr tmesa, struct trident_renderbuffer *rb,
		  GLint x, GLint y, GLint w, GLint h, GLuint value)
{
	struct drm_trident_pkt_fill *fill;

	if (!tridentBlitTarget(rb))
		return GL_FALSE;

	if (!tridentReserveBatch(tmesa, &rb->bo, 1, 1 + sizeof(*fill) / 4))
		return GL_FALSE;

	fill = (struct drm_trident_pkt_fill *)
		trident_cmdbuf_packet(&tmesa->cmdbuf, TRIDENT_PKT_FILL,
				      sizeof(*fill) / 4);
	if (!fill)
		return GL_FALSE;

	fill->bo = trident_cmdbuf_add_bo(&tmesa->cmdbuf, rb->bo,
					 TRIDENT_SUBMIT_BO_WRITE);
	fill->offset = 0;
	fill->pitch = rb->pitch;
	fill->cpp = rb->cpp;
	fill->x = x;
	fill->y = y;
	fill->width = w;
	fill->height = h;
	fill->color = value;

	tmesa->dirty |= TRIDENT_UPLOAD_ALL;
	return GL_TRUE;
}

static void
tridentClear(struct gl_context *ctx, GLbitfield mask)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	GLint cx, cy, cw, ch;
	GLuint i;

	tridentPrepareRender(tmesa);
	FLUSH_BATCH(tmesa);

	if (!_mesa_is_winsys_fbo(fb) || (tmesa->Fallback & TRIDENT_FALLBACK_DISABLE)) {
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
		GLuint packed = 0;

		if (idx == BUFFER_NONE || !rb || !(mask & BITFIELD_BIT(idx)) ||
		    GET_COLORMASK(ctx->Color.ColorMask, i) != 0xf ||
		    (ctx->Color.ColorLogicOpEnabled &&
		     ctx->Color.LogicOp != GL_COPY))
			continue;

		_mesa_pack_float_rgba_row(rb->Format, 1,
			(const GLfloat (*)[4])ctx->Color.ClearColor.f, &packed);
		if (tridentFillBuffer(tmesa, trident_renderbuffer(rb), cx, cy,
				      cw, ch, packed)) {
			mask &= ~BITFIELD_BIT(idx);
			if (idx == BUFFER_FRONT_LEFT)
				tmesa->front_buffer_dirty = GL_TRUE;
		}
	}

	/* 16 bit depth, cleared by a fill like a colour buffer */
	if ((mask & BUFFER_BIT_DEPTH) && tmesa->depth_rb) {
		if (!ctx->Depth.Mask ||
		    tridentFillBuffer(tmesa, tmesa->depth_rb, cx, cy, cw, ch,
				      (GLuint)(ctx->Depth.Clear * 0xffff)))
			mask &= ~BUFFER_BIT_DEPTH;
	}

	if (mask)
		_swrast_Clear(ctx, mask);
}

static void
tridentFlush(struct gl_context *ctx, unsigned gallium_flush_flags)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	__DRIcontext *driContext = tmesa->driContext;

	tridentFlushCmdBuf(tmesa);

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

static void
tridentFinish(struct gl_context *ctx)
{
	ctx->Driver.Flush(ctx, 0);
	trident_cmdbuf_finish(&TRIDENT_CONTEXT(ctx)->cmdbuf);
}

/* CopyPixels with the blitter, without zoom, transfer or fragment ops */
static GLboolean
tridentTryCopyPixels(struct gl_context *ctx, GLint srcx, GLint srcy,
		     GLsizei width, GLsizei height,
		     GLint dstx, GLint dsty, GLenum type)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	struct gl_framebuffer *read_fb = ctx->ReadBuffer;
	struct trident_renderbuffer *src, *dst;
	GLint orig_dstx, orig_dsty, orig_srcx, orig_srcy;

	if (type != GL_COLOR ||
	    !_mesa_is_winsys_fbo(fb) || !_mesa_is_winsys_fbo(read_fb) ||
	    fb->_NumColorDrawBuffers != 1 || !fb->_ColorDrawBuffers[0] ||
	    !read_fb->_ColorReadBuffer ||
	    ctx->_ImageTransferState ||
	    ctx->Depth.Test || _mesa_stencil_is_enabled(ctx) ||
	    ctx->Fog.Enabled || ctx->Texture._MaxEnabledTexImageUnit != -1 ||
	    ctx->Color.AlphaEnabled || ctx->Color.BlendEnabled ||
	    ctx->Color.ColorLogicOpEnabled ||
	    GET_COLORMASK(ctx->Color.ColorMask, 0) != 0xf ||
	    ctx->Pixel.ZoomX != 1.0F || ctx->Pixel.ZoomY != 1.0F)
		return GL_FALSE;

	dst = trident_renderbuffer(fb->_ColorDrawBuffers[0]);
	src = trident_renderbuffer(read_fb->_ColorReadBuffer);
	if (!src->bo || !dst->bo)
		return GL_FALSE;

	tridentPrepareRender(tmesa);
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

	if (!tridentBlit(tmesa, src, srcx, read_fb->Height - srcy - height,
			 dst, dstx, fb->Height - dsty - height, width, height))
		return GL_FALSE;

	if (_mesa_is_front_buffer_drawing(fb))
		tmesa->front_buffer_dirty = GL_TRUE;
	return GL_TRUE;
}

static void
tridentCopyPixels(struct gl_context *ctx, GLint srcx, GLint srcy,
		  GLsizei width, GLsizei height,
		  GLint dstx, GLint dsty, GLenum type)
{
	if (!tridentTryCopyPixels(ctx, srcx, srcy, width, height, dstx, dsty,
				  type))
		_swrast_CopyPixels(ctx, srcx, srcy, width, height, dstx, dsty,
				   type);
}

void
tridentInitIoctlFuncs(struct dd_function_table *functions)
{
	functions->Clear = tridentClear;
	functions->Flush = tridentFlush;
	functions->Finish = tridentFinish;
	functions->CopyPixels = tridentCopyPixels;
}
