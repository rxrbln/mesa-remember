// SPDX-License-Identifier: MIT
/*
 * SGI VPro (Odyssey) command batches
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * A batch is one DRM_ODYSSEY_SUBMIT: the command words, the restore stream
 * (the full state the batch starts from, replayed by the kernel when the
 * board ran another context) and the BOARD objects addressed.  Batches end
 * outside Begin/End and outside PIO pixel transfers.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "main/macros.h"
#include "swrast/swrast.h"
#include "drm-uapi/odyssey_drm.h"

#include "odyssey_context.h"

#define ODY_CMD_INITIAL		8192
#define ODY_CMD_DEFAULT_MAX	65536
/* words a primitive may run past the batch limit (one vertex and End) */
#define ODY_CMD_PRIM_SLACK	64

static bool ody_grow(uint32_t **buf, unsigned *size, unsigned need)
{
	unsigned n = *size ? *size : 256;
	uint32_t *p;

	while (n < need)
		n *= 2;
	p = realloc(*buf, n * sizeof(uint32_t));
	if (!p)
		return false;
	*buf = p;
	*size = n;
	return true;
}

bool ody_cmd_init(struct ody_context *octx)
{
	octx->max_dw = (octx->screen->max_submit_dw ? octx->screen->max_submit_dw
						    : ODY_CMD_DEFAULT_MAX) - ODY_CMD_PRIM_SLACK;
	octx->first_submit = true;
	octx->edgeflag = -1;
	octx->edge_override = -1;
	/* the largest single reservation: one validation (odyssey_state.c) */
	if (octx->max_dw < ODY_CMD_MIN_DW) {
		fprintf(stderr, "odyssey: kernel batch limit %u words below %u\n", octx->max_dw,
			ODY_CMD_MIN_DW);
		return false;
	}
	return ody_grow(&octx->cmd, &octx->cmd_size, MIN2(ODY_CMD_INITIAL, octx->max_dw)) &&
	       ody_grow(&octx->rst, &octx->rst_size, 1024) &&
	       ody_grow(&octx->bos, &octx->bos_size, 16);
}

/* the batch's references: the objects outlive it although their owners drop them */
static void ody_cmd_drop_bos(struct ody_context *octx)
{
	unsigned i;

	for (i = 0; i < octx->nbos; i++)
		ody_bo_reference(&octx->bo_refs[i], NULL);
	octx->nbos = 0;
}

void ody_cmd_fini(struct ody_context *octx)
{
	ody_cmd_drop_bos(octx);
	free(octx->bo_refs);
	octx->bo_refs = NULL;
	octx->bo_refs_size = 0;
	free(octx->cmd);
	free(octx->rst);
	free(octx->bos);
	octx->cmd = octx->rst = octx->bos = NULL;
	octx->cmd_size = octx->rst_size = octx->bos_size = 0;
}

void ody_cmd_use_bo(struct ody_context *octx, struct ody_bo *bo)
{
	unsigned i;

	if (!bo || bo->domain != ODYSSEY_GEM_DOMAIN_BOARD)
		return;
	for (i = 0; i < octx->nbos; i++)
		if (octx->bos[i] == bo->handle)
			return;
	if (octx->nbos == octx->bos_size &&
	    !ody_grow(&octx->bos, &octx->bos_size, octx->nbos + 1))
		return;
	if (octx->nbos == octx->bo_refs_size) {
		const unsigned n = MAX2(16, 2 * octx->bo_refs_size);
		struct ody_bo **p = realloc(octx->bo_refs, n * sizeof(*p));

		if (!p)
			return;
		octx->bo_refs = p;
		octx->bo_refs_size = n;
	}
	octx->bo_refs[octx->nbos] = NULL;
	ody_bo_reference(&octx->bo_refs[octx->nbos], bo);
	octx->bos[octx->nbos++] = bo->handle;
}

/* first word of a batch: the restore stream is the state the board has now */
static void ody_batch_begin(struct ody_context *octx)
{
	/* objects named before the first word (copies into textures) stay listed */
	octx->rst_count = 0;
	ody_serialize_restore(octx);
	if (octx->target)
		ody_cmd_use_bo(octx, octx->target->bo);
	ody_tex_use_bos(octx);
}

/*
 * Draw/read drawable and logical draw buffers of the batch: the kernel
 * emits the buffer select and bases for them before it (memory reference
 * 2a.1), so a change starts a new batch.
 */
void ody_cmd_select(struct ody_context *octx, uint32_t draw, uint32_t read, uint32_t buffers)
{
	if (octx->cmd_count && (octx->batch_draw != draw || octx->batch_read != read ||
				octx->batch_buffers != buffers)) {
		ody_prim_end(octx);
		ody_cmd_flush(octx);
	}
	octx->batch_draw = draw;
	octx->batch_read = read;
	octx->batch_buffers = buffers;
}

bool ody_cmd_fits(struct ody_context *octx, unsigned n)
{
	return octx->cmd_count + n <= octx->max_dw;
}

/*
 * Room for n more words; a full batch is submitted first, except inside a
 * primitive: the primitive code sizes its pieces to the limit and the
 * slack below the kernel's maximum takes the rest.
 */
void ody_cmd_space(struct ody_context *octx, unsigned n)
{
	if (octx->cmd_count && octx->cmd_count + n > octx->max_dw && !octx->in_prim)
		ody_cmd_flush(octx);
	if (octx->cmd_count + n > octx->cmd_size &&
	    !ody_grow(&octx->cmd, &octx->cmd_size, octx->cmd_count + n)) {
		fprintf(stderr, "odyssey: out of memory for %u command words\n",
			octx->cmd_count + n);
		abort();
	}
	if (!octx->cmd_count)
		ody_batch_begin(octx);
}

/* restore stream words (odyssey_state.c) */
void ody_rst_out(struct ody_context *octx, const uint32_t *w, unsigned n);

void ody_rst_out(struct ody_context *octx, const uint32_t *w, unsigned n)
{
	if (octx->rst_count + n > octx->rst_size &&
	    !ody_grow(&octx->rst, &octx->rst_size, octx->rst_count + n)) {
		fprintf(stderr, "odyssey: out of memory for the restore stream\n");
		abort();
	}
	memcpy(octx->rst + octx->rst_count, w, n * sizeof(uint32_t));
	octx->rst_count += n;
}

void ody_cmd_flush(struct ody_context *octx)
{
	struct drm_odyssey_submit sub = { 0 };

	if (!octx->cmd_count)
		return;
	assert(!octx->in_prim);
	sub.cmds = (uintptr_t)octx->cmd;
	sub.ndw = octx->cmd_count;
	sub.restore = (uintptr_t)octx->rst;
	sub.restore_ndw = octx->rst_count;
	sub.bos = (uintptr_t)octx->bos;
	sub.nbos = octx->nbos;
	sub.ctx = octx->hwctx;
	sub.flags = octx->first_submit ? ODYSSEY_SUBMIT_FLAG_RESTORE : 0;
	sub.draw_window = octx->batch_draw;
	sub.read_window = octx->batch_read;
	sub.buffers = octx->batch_buffers;
	if (drmIoctl(octx->screen->fd, DRM_IOCTL_ODYSSEY_SUBMIT, &sub)) {
		fprintf(stderr, "odyssey: submit of %u words failed: %s\n", octx->cmd_count,
			strerror(errno));
		/* the board state is unknown: everything again, from the restore stream */
		octx->hw_valid = false;
		octx->first_submit = true;
	} else {
		octx->last_fence = sub.fence;
		octx->first_submit = false;
	}
	octx->st[ODY_ST_WORDS] += octx->cmd_count;
	octx->st[ODY_ST_SUBMITS]++;
	octx->cmd_count = 0;
	octx->vtx_cur = 0;
	ody_cmd_drop_bos(octx);
	octx->clip_clobbered = false;
	/* a context restore between batches sets the edge flag of its stream */
	octx->edgeflag = -1;
}

/*
 * Trace marker (ODYSSEY_SUBMIT_FLAG_MARK): the batch so far goes first, the
 * string becomes a record of the kernel's write trace, nothing reaches the
 * board.
 */
void ody_mark_emit(struct ody_context *octx, const char *fmt, ...)
{
	struct drm_odyssey_submit sub = { 0 };
	uint32_t words[64 / 4] = { 0 };
	va_list ap;
	int n;

	ody_prim_end(octx);
	ody_cmd_flush(octx);
	va_start(ap, fmt);
	n = vsnprintf((char *)words, sizeof(words), fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	n = MIN2(n + 1, (int)sizeof(words));
	sub.cmds = (uintptr_t)words;
	sub.ndw = (n + 3) / 4;
	sub.ctx = octx->hwctx;
	sub.flags = ODYSSEY_SUBMIT_FLAG_MARK;
	drmIoctl(octx->screen->fd, DRM_IOCTL_ODYSSEY_SUBMIT, &sub);
}

void ody_cmd_finish(struct ody_context *octx)
{
	ody_cmd_flush(octx);
	ody_fence_wait(octx->screen->fd, octx->last_fence);
}

/* "0x10443 0xfa, 0x10046 x2" before state groups (T) */
void ody_emit_sync(struct ody_context *octx)
{
	ody_cmd_space(octx, 4);
	ody_out(octx, ODY_SYNC_A);
	ody_out(octx, ODY_SYNC_A_LONG);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SEP);
}

/* the preamble of buffer changes (T, every 0x11017 of the traces) */
void ody_emit_sync_long(struct ody_context *octx)
{
	ody_cmd_space(octx, 15);
	ody_out(octx, ODY_SYNC_A);
	ody_out(octx, ODY_SYNC_A_LONG);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SYNC_B);
	ody_out(octx, ODY_SYNC_A);
	ody_out(octx, ODY_SYNC_A_SHORT);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SYNC_A);
	ody_out(octx, ODY_SYNC_A_LONG);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SEP);
}

void ody_emit_sync_after(struct ody_context *octx)
{
	ody_cmd_space(octx, 10);
	ody_out(octx, ODY_SYNC_A);
	ody_out(octx, ODY_SYNC_A_SHORT);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SYNC_A);
	ody_out(octx, ODY_SYNC_A_LONG);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SEP);
}

void ody_prim_begin(struct ody_context *octx, GLenum mode)
{
	ody_cmd_space(octx, 2);
	ody_out(octx, ODY_BEGIN);
	ody_out(octx, mode);
	octx->in_prim = true;
	octx->prim = mode;
}

void ody_prim_end(struct ody_context *octx)
{
	if (!octx->in_prim)
		return;
	ody_cmd_space(octx, 1);
	ody_out(octx, ODY_END);
	octx->in_prim = false;
}

static struct ody_renderbuffer *ody_fb_ds(struct gl_framebuffer *fb, gl_buffer_index i)
{
	struct gl_renderbuffer *rb = fb ? fb->Attachment[i].Renderbuffer : NULL;

	return rb && rb->ClassID == ODY_RB_CLASS ? ody_renderbuffer(rb) : NULL;
}

/* the clear rectangle of one pass into the selected buffers */
static void ody_clear_pass(struct gl_context *ctx, uint32_t masks)
{
	struct ody_context *octx = ody_context(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	const GLfloat *c = ctx->Color.ClearColor.f;
	struct ody_hw *s;
	float z;
	int ox, oy;

	ody_validate(ctx);
	/* after the validation: it would take the mark back */
	s = ody_hw_oob(octx);
	z = (float)((double)ody_window_to_norm_eye_z(&octx->xf, (float)ctx->Depth.Clear) *
		    ODY_DEPTH_SCALE);
	ody_window_origin(octx, octx->target, &ox, &oy);

	ody_emit_sync(octx);
	ody_cmd_space(octx, 10);
	s->depthfunc = 7;
	s->stencil = (7u << 25) | (2u << 22) | (2u << 19) | (2u << 16) | (0xffu << 8) |
		     (ctx->Stencil.Clear & 0xff);
	s->polymode = 0xa;
	s->enables = 0x0201b200;
	s->enables2 = 0x00002000;
	ody_out(octx, ODY_R_DEPTHFUNC);
	ody_out(octx, s->depthfunc);
	ody_out(octx, ODY_R_STENCIL);
	ody_out(octx, s->stencil);
	ody_out(octx, ODY_R_POLYMODE);
	ody_out(octx, s->polymode);
	ody_out(octx, ODY_R_ENABLES);
	ody_out(octx, s->enables);
	ody_out(octx, ODY_R_ENABLES2);
	ody_out(octx, s->enables2);
	ody_emit_sync_long(octx);
	ody_cmd_space(octx, 6);
	ody_out(octx, ODY_PRE_BUFFER);
	ody_out(octx, ODY_R_BUFFER);
	ody_out(octx, s->buffer[0]);
	ody_out(octx, s->buffer[1]);
	ody_out(octx, s->buffer[2]);
	ody_out(octx, s->buffer[3]);
	ody_emit_sync_after(octx);
	ody_cmd_space(octx, 2 + 2 + 11 + 1);
	s->masks = masks;
	ody_out(octx, ODY_R_MASKS);
	ody_out(octx, s->masks);
	ody_prim_begin(octx, GL_QUADS);
	ody_out(octx, ODY_CLEAR_RECT);
	ody_outf(octx, CLAMP(c[0], 0.0f, 1.0f));
	ody_outf(octx, CLAMP(c[1], 0.0f, 1.0f));
	ody_outf(octx, CLAMP(c[2], 0.0f, 1.0f));
	ody_outf(octx, CLAMP(c[3], 0.0f, 1.0f));
	ody_outf(octx, (float)ox);
	ody_outf(octx, (float)oy);
	ody_outf(octx, z);
	ody_outf(octx, (float)(ox + (int)fb->Width));
	ody_outf(octx, (float)(oy + (int)fb->Height));
	ody_outf(octx, z);
	ody_prim_end(octx);
	ody_emit_sync(octx);
}

/*
 * glClear (3D 9 "Clear", T): depth func ALWAYS, stencil REPLACE with the
 * clear value, the clear masks, then Begin(QUADS) and the clear rectangle
 * with the depth as normalized eye distance (libGLcore __glOdyim_Clear
 * 0xd96702c: WindowToNormalizedEyeZ(ClearDepth) * 8589901824.0, S + T).
 * The scissor register clips the rectangle.  Windows: one pass per logical
 * colour buffer (FRONT_AND_BACK clears both, memory reference 2a.1; one pass
 * with select 5 under ody_frontback_one_pass, variants reference 5c), depth
 * and stencil with the first pass (their main pixel, 2b.4).  The software
 * rasterizer's depth/stencil is cleared too once fallbacks used it.
 */
void ody_clear(struct gl_context *ctx, GLbitfield mask)
{
	struct ody_context *octx = ody_context(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	struct ody_renderbuffer *t;
	GLbitfield hw = 0, soft;
	uint32_t cmask, dsmask = 0;
	unsigned i;

	/* the GL mask, as the IRIX references name the cases */
	ody_mark(octx, "clear 0x%x",
		 (mask & BUFFER_BITS_COLOR ? GL_COLOR_BUFFER_BIT : 0) |
		 (mask & BUFFER_BIT_DEPTH ? GL_DEPTH_BUFFER_BIT : 0) |
		 (mask & BUFFER_BIT_STENCIL ? GL_STENCIL_BUFFER_BIT : 0) |
		 (mask & BUFFER_BIT_ACCUM ? GL_ACCUM_BUFFER_BIT : 0));
	ody_prepare_render(octx);
	/* a full colour clear makes a render-to-texture board copy valid */
	if (fb && _mesa_is_user_fbo(fb) && fb->_NumColorDrawBuffers == 1 &&
	    fb->_ColorDrawBuffers[0] && fb->_ColorDrawBuffers[0]->ClassID == ODY_RB_CLASS &&
	    fb->_ColorDrawBufferIndexes[0] >= 0 &&
	    (mask & (1u << fb->_ColorDrawBufferIndexes[0]))) {
		struct ody_renderbuffer *orb = ody_renderbuffer(fb->_ColorDrawBuffers[0]);

		if (orb->rtt_image && orb->bo && !orb->board_valid && fb->_Xmin == 0 &&
		    fb->_Ymin == 0 && fb->_Xmax == (int)fb->Width && fb->_Ymax == (int)fb->Height &&
		    GET_COLORMASK(ctx->Color.ColorMask, 0) == 0xf) {
			orb->board_valid = true;
			ody_update_target(octx);
		}
	}
	ody_update_fallbacks(ctx);
	t = octx->target;
	cmask = (ctx->Color.ColorMask & 0x1 ? 1u << 20 : 0) |
		(ctx->Color.ColorMask & 0x2 ? 1u << 21 : 0) |
		(ctx->Color.ColorMask & 0x4 ? 1u << 22 : 0) |
		(ctx->Color.ColorMask & 0x8 ? 1u << 23 : 0);
	if (t && !(octx->fallback & ODY_FALLBACK_NO_BOARD)) {
		for (i = 0; i < fb->_NumColorDrawBuffers; i++) {
			struct gl_renderbuffer *rb = fb->_ColorDrawBuffers[i];
			const int idx = fb->_ColorDrawBufferIndexes[i];

			if (!rb || idx < 0 || !(mask & (1u << idx)))
				continue;
			if (ody_renderbuffer(rb) == t ||
			    (ody_rb_window(t) && ody_renderbuffer(rb)->bo == t->bo))
				hw |= 1u << idx;
		}
		/* FBOs: their depth/stencil attachments are swrast buffers */
		if ((mask & BUFFER_BIT_DEPTH) && fb->Visual.depthBits && !t->fbo) {
			hw |= BUFFER_BIT_DEPTH;
			dsmask |= ctx->Depth.Mask ? 1u << 24 : 0;
		}
		if ((mask & BUFFER_BIT_STENCIL) && fb->Visual.stencilBits && !t->fbo) {
			hw |= BUFFER_BIT_STENCIL;
			dsmask |= (ctx->Stencil.WriteMask[0] & 0xff) << 12;
		}
	}
	/* 24-bit accumulation on the board (odyssey_accum.c) */
	if ((mask & BUFFER_BIT_ACCUM) && ody_accum_clear(ctx))
		mask &= ~BUFFER_BIT_ACCUM;
	/* other colour buffers and the host-only depth/stencil */
	soft = mask & ~hw;
	if (octx->soft_depth_used) {
		if (!ody_rb_ds_board(octx, ody_fb_ds(fb, BUFFER_DEPTH)))
			soft |= mask & BUFFER_BIT_DEPTH;
		if (!ody_rb_ds_board(octx, ody_fb_ds(fb, BUFFER_STENCIL)))
			soft |= mask & BUFFER_BIT_STENCIL;
	}

	if (hw) {
		GLbitfield todo = hw & BUFFER_BITS_COLOR;
		bool first = true;

		ody_sync_framebuffer(octx, fb, false);
		for (i = 0; i < BUFFER_COUNT; i++) {
			struct ody_renderbuffer *rb;
			uint32_t sel;
			unsigned j;

			if (!(todo & (1u << i)))
				continue;
			rb = ody_renderbuffer(fb->Attachment[i].Renderbuffer);
			sel = ody_rb_window(t) ? rb->logical : octx->draw_buffers;
			/* stereo windows: both eyes of the front or the back in one pass (3D 12) */
			for (j = i; j < BUFFER_COUNT; j++) {
				struct ody_renderbuffer *o;

				if (!(todo & (1u << j)))
					continue;
				o = ody_renderbuffer(fb->Attachment[j].Renderbuffer);
				/* front and back in one pass where FRONT_AND_BACK primitives are */
				if (j != i && (!ody_rb_window(t) ||
					       (!ody_frontback_one_pass(octx, t) &&
						!(o->logical & ODY_BUF_FRONT) != !(rb->logical & ODY_BUF_FRONT))))
					continue;
				sel |= ody_rb_window(t) ? o->logical : 0;
				ody_rb_sync_board(octx, o);
				o->board_dirty = true;
				ody_rb_invalidate_host(o);
				todo &= ~(1u << j);
			}
			ody_cmd_select(octx, octx->draw_handle, octx->read_handle, sel);
			ody_clear_pass(ctx, cmask | (first ? dsmask : 0));
			first = false;
		}
		/* depth/stencil without colour */
		if (first) {
			ody_cmd_select(octx, octx->draw_handle, octx->read_handle, octx->draw_buffers);
			ody_clear_pass(ctx, dsmask);
		}
		if (hw & BUFFER_BIT_DEPTH)
			ody_rb_invalidate_host(ody_fb_ds(fb, BUFFER_DEPTH));
		if (hw & BUFFER_BIT_STENCIL)
			ody_rb_invalidate_host(ody_fb_ds(fb, BUFFER_STENCIL));
	}
	if (soft)
		_swrast_Clear(ctx, soft);
}
