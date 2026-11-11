// SPDX-License-Identifier: MIT
/*
 * SGI VPro (Odyssey) pixel paths
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * The board has no CPU-visible frame buffer.  Windows: ReadPixels by
 * DRM_ODYSSEY_XFER with the logical front bit of the descriptor (memory
 * reference 2a.2), DrawPixels by XFER after the pixel path state of the
 * DMA DrawPixels trace, CopyPixels by 0x2031 tiles (3D 12b, T).  The
 * software rasterizer (Bitmap, accumulation, state fallbacks) works on a
 * host copy that XFER fetches and writes back.  Transfers of the GL pixel
 * formats carry rows in GL order, bottom row first, as IRIX hands the
 * application's image to the DMA (I).  Window depth and stencil: EyeZ24 and
 * STENCIL8 transfers (odyssey_depth.c).  Bitmaps are polygon-stippled
 * rectangles (texture reference 4).
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/format_pack.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "main/teximage.h"
#include "main/image.h"
#include "main/macros.h"
#include "main/format_utils.h"
#include "main/glformats.h"
#include "main/pack.h"
#include "main/pbo.h"
#include "main/pixeltransfer.h"
#include "main/renderbuffer.h"
#include "main/state.h"
#include "main/stencil.h"
#include "swrast/swrast.h"
#include "swrast/s_renderbuffer.h"
#include "drm-uapi/odyssey_drm.h"

#include "odyssey_context.h"
#include "dri_imaging.h"
#include "util/bitscan.h"

/*
 * Where a window's origin would enter the board coordinates of the command
 * stream and of transfers: none, libGL is window relative and the kernel
 * writes the origin (0x10841, 0x60a/0x60b) with the clip (memory reference
 * 2b.2, T).
 */
void ody_window_origin(struct ody_context *octx, const struct ody_renderbuffer *rb, int *x,
		       int *y)
{
	(void)octx;
	(void)rb;
	*x = 0;
	*y = 0;
}

/* 0x11017 w2 of a drawable; 0: no traced word for the window's main layer */
uint32_t ody_buffer_mode(const struct ody_context *octx, const struct ody_renderbuffer *rb)
{
	if (!ody_rb_window(rb))
		return octx->screen->main_depth == 32 ? 0 : ODY_BUF_PBUFFER;
	switch (octx->screen->main_depth) {
	case 32:
		return rb->double_buffered ? ODY_BUF_WINDOW32_DOUBLE : ODY_BUF_WINDOW32_SINGLE;
	case 16:
		return rb->double_buffered ? ODY_BUF_WINDOW16_DOUBLE : ODY_BUF_WINDOW16_SINGLE;
	case 8:
		/* the layer offers RGBA8 double without depth or single with it, RGBA4 double with it */
		if (rb->rgba4)
			return rb->double_buffered && rb->zpixel ? ODY_BUF_WINDOW8_RGBA4 : 0;
		if (rb->double_buffered != rb->zpixel)
			return rb->double_buffered ? ODY_BUF_WINDOW8_DOUBLE : ODY_BUF_WINDOW8_DEPTH;
		return 0;
	default:
		return 0;
	}
}

/*
 * libGLcore's FRONT_AND_BACK rule (memory reference 2a.1, S + T): one pass
 * with both buffers unless w2 field 12..10 is 3 and octbytes is off
 */
bool ody_frontback_one_pass(const struct ody_context *octx, const struct ody_renderbuffer *rb)
{
	return octx->frontback_octbytes || ((ody_buffer_mode(octx, rb) >> 10) & 7) != 3;
}

/* 0x2031 w4 of a window source (3D 12b; 8 and 16-byte layers: variants reference 5c, T); 0: not traced */
uint32_t ody_copy_src_fmt(const struct ody_context *octx, const struct ody_renderbuffer *r)
{
	const uint32_t front = r->logical & ODY_BUF_FRONT ? ODY_COPY_FRONT : 0;

	if (!ody_rb_window(r))
		return ody_buffer_mode(octx, r) ? ODY_COPY_SRC_PBUFFER | front : 0;
	switch (octx->screen->main_depth) {
	case 8:
		return (r->rgba4 ? ODY_COPY_SRC_FMT8_RGBA4 : ODY_COPY_SRC_FMT8) |
		       (r->zpixel ? ODY_COPY_SRC_DEPTH8 : 0) | front;
	case 16:
		return r->double_buffered ? ODY_COPY_SRC_FMT16 | front : 0;
	default:
		return (r->double_buffered ? ODY_COPY_SRC_FMT : ODY_COPY_SRC_FMT_SINGLE) | front;
	}
}

/* 0x2031 w7 of a window destination; 0: not traced */
static uint32_t ody_copy_dst_fmt(const struct ody_context *octx, const struct ody_renderbuffer *t)
{
	switch (octx->screen->main_depth) {
	case 8:
		return t->rgba4 ? ODY_COPY_DST_FMT8_RGBA4 : ODY_COPY_DST_FMT8;
	case 16:
		return t->double_buffered ? ODY_COPY_DST_FMT16 : 0;
	default:
		return t->double_buffered ? ODY_COPY_DST_FMT : ODY_COPY_DST_FMT_SINGLE;
	}
}

static bool ody_rb_is_board(struct gl_renderbuffer *rb)
{
	return rb && rb->ClassID == ODY_RB_CLASS && ody_renderbuffer(rb)->bo;
}

static uint32_t ody_rb_host_pitch(struct ody_renderbuffer *orb)
{
	return orb->base.Base.Width * 4;
}

/* the 8-byte layer's colour descriptors depend on depth and the colour format in the window pixel */
static uint32_t ody_xfer_depth_flag(const struct ody_context *octx,
				    const struct ody_renderbuffer *orb)
{
	if (octx->screen->main_depth != 8 || !ody_rb_window(orb))
		return 0;
	return (orb->zpixel ? ODYSSEY_XFER_FLAG_DEPTH : 0) | (orb->rgba4 ? ODYSSEY_XFER_FLAG_RGBA4 : 0);
}

static uint32_t ody_xfer_flags(const struct ody_context *octx, const struct ody_renderbuffer *orb)
{
	/* the right eye: refused (-EINVAL) until its descriptor is traced; host storage then */
	return ODYSSEY_XFER_FLAG_WAIT | ody_xfer_depth_flag(octx, orb) |
	       (orb->logical & ODY_BUF_FRONT ? ODYSSEY_XFER_FLAG_FRONT : 0) |
	       (orb->logical & ODY_BUF_RIGHT ? ODYSSEY_XFER_FLAG_RIGHT : 0);
}

/*
 * Rows y0..y0+h-1 (GL) of the buffer into the host copy, whole rows: the
 * vendor never reads with a host gap (descriptor +0x14 / 0x73010000)
 */
static bool ody_rb_fetch_rows(struct ody_context *octx, struct ody_renderbuffer *orb, GLuint y0,
			      GLuint h)
{
	struct gl_renderbuffer *rb = &orb->base.Base;
	const GLuint x = 0, w = rb->Width;
	const uint64_t size = (uint64_t)ody_rb_host_pitch(orb) * rb->Height;
	int ox, oy;

	if (!orb->stage || orb->stage->size < size) {
		ody_bo_reference(&orb->stage, NULL);
		orb->stage = ody_bo_create_system(octx->screen->fd, size);
		if (!orb->stage || !ody_bo_map(orb->stage))
			return false;
		orb->host_valid = false;
	}
	if (!w || !h)
		return true;
	/* 4/4/4/4 windows: staged through an RGBA8 level as libGLcore (variants reference 5c) */
	if (ody_rb_window(orb) && orb->rgba4) {
		if (!ody_rgba4_read(octx, orb, y0, h, orb->stage,
				    (uint64_t)y0 * ody_rb_host_pitch(orb))) {
			fprintf(stderr, "odyssey: colour buffer readback failed\n");
			return false;
		}
		return true;
	}
	ody_window_origin(octx, orb, &ox, &oy);
	ody_emit_read_drain(octx);
	ody_cmd_finish(octx);
	/* X images: host rows top first like the board's */
	if (ody_rb_ximage(orb)) {
		const uint32_t top = rb->Height - y0 - h;

		if (ody_xfer(octx->screen->fd, ODYSSEY_XFER_TO_HOST, ODYSSEY_FMT_XBGR8888,
			     orb->bo->handle, orb->stage,
			     (uint64_t)top * ody_rb_host_pitch(orb) + x * 4, ody_rb_host_pitch(orb),
			     x, top, w, h, ODYSSEY_XFER_FLAG_WAIT, NULL)) {
			fprintf(stderr, "odyssey: X image readback failed\n");
			return false;
		}
		return true;
	}
	if (ody_xfer(octx->screen->fd, ODYSSEY_XFER_TO_HOST, ODYSSEY_FMT_RGBA8888, orb->bo->handle,
		     orb->stage, (uint64_t)y0 * ody_rb_host_pitch(orb) + x * 4,
		     ody_rb_host_pitch(orb), x + ox, rb->Height - y0 - h + oy, w, h,
		     ody_xfer_flags(octx, orb), NULL)) {
		fprintf(stderr, "odyssey: colour buffer readback failed\n");
		return false;
	}
	return true;
}

static bool ody_rb_fetch(struct ody_context *octx, struct ody_renderbuffer *orb)
{
	struct gl_renderbuffer *rb = &orb->base.Base;

	if (orb->host_valid && orb->stage)
		return true;
	if (!ody_rb_fetch_rows(octx, orb, 0, rb->Height))
		return false;
	orb->host_valid = true;
	orb->board_dirty = false;
	return true;
}

static struct ody_bo *ody_scratch(struct ody_context *octx, uint64_t size)
{
	if (!octx->scratch || octx->scratch->size < size) {
		ody_bo_reference(&octx->scratch, NULL);
		octx->scratch = ody_bo_create_system(octx->screen->fd, size);
		if (octx->scratch && !ody_bo_map(octx->scratch))
			ody_bo_reference(&octx->scratch, NULL);
	}
	return octx->scratch;
}

static const uint32_t ody_sync_short[] = { ODY_SYNC_A, ODY_SYNC_A_LONG, ODY_SEP, ODY_SEP };

static void ody_out_words(struct ody_context *octx, const uint32_t *w, unsigned n)
{
	ody_cmd_space(octx, n);
	memcpy(octx->cmd + octx->cmd_count, w, n * sizeof(uint32_t));
	octx->cmd_count += n;
}

/*
 * The pixel path state of the DMA DrawPixels and the CopyPixels traces
 * (gl-pixels x-drawpixels-rgba-256, x-copypixels-64, T): enables without
 * dither and the polygon/line/point bits that do not apply to pixel
 * rectangles, the drawable word with w2 bit 29 clear and
 * w3 0, identity pixel transfer words.  scissor NULL: the current one.
 * The state, the rectangles or transfer and the end stay in one batch.
 */
void ody_emit_pixel_state(struct ody_context *octx, uint32_t enables, uint32_t masks,
			  uint32_t texsetup4, uint32_t pixfmt, const uint32_t *scissor)
{
	struct ody_hw *s = ody_hw_oob(octx);
	const bool words = pixfmt == ODY_PIXFMT_WORDS;
	unsigned i;

	ody_cmd_space(octx, ODY_PIX_STATE_DW);
	ody_emit_sync(octx);
	ody_cmd_space(octx, 2 + 3 + 6);
	/* depth/stencil words: image mode 6, no unit select ahead (px-draw256-depth/stencil, T) */
	if (!words) {
		ody_out(octx, ODY_R_UNIT);
		ody_out(octx, 0x00120000);
	}
	for (i = 0; i < 3; i++)
		ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_R_PIXMODE);
	ody_out(octx, words ? 6 : 2);
	for (i = 0; i < 4; i++)
		ody_out(octx, 0);
	ody_emit_sync(octx);
	s->enables = enables;
	/* bit 10 only for colour data; depth/stencil words (0x4b0 0x13c10) keep it clear (gl-pix, T) */
	s->enables2 = words ? 0x00002000 : 0x00002400;
	ody_cmd_space(octx, 6);
	ody_out(octx, ODY_R_PIXFMT);
	ody_out(octx, pixfmt);
	ody_out(octx, ODY_R_ENABLES);
	ody_out(octx, s->enables);
	ody_out(octx, ODY_R_ENABLES2);
	ody_out(octx, s->enables2);
	ody_emit_sync_long(octx);
	s->buffer[2] &= ~ODY_BUF_PIXEL_PATH;
	s->buffer[3] = 0;
	ody_cmd_space(octx, 6);
	ody_out(octx, ODY_PRE_BUFFER);
	ody_out(octx, ODY_R_BUFFER);
	for (i = 0; i < 4; i++)
		ody_out(octx, s->buffer[i]);
	ody_emit_sync_after(octx);
	memset(s->texsetup, 0, sizeof(s->texsetup));
	s->texsetup[4] = texsetup4;
	memset(s->texenv, 0, sizeof(s->texenv));
	s->texenv[0] = 1;
	ody_cmd_space(octx, 8 + 4 + 6 + 4 + 9 + 17);
	ody_out(octx, ODY_R_TEXSETUP);
	for (i = 0; i < 7; i++)
		ody_out(octx, s->texsetup[i]);
	ody_out(octx, ODY_R_BLEND);
	for (i = 0; i < 3; i++)
		ody_out(octx, s->blend[i]);
	ody_out(octx, ODY_R_TEXENV);
	for (i = 0; i < 5; i++)
		ody_out(octx, s->texenv[i]);
	ody_out(octx, ODY_R_3E);
	for (i = 0; i < 3; i++)
		ody_out(octx, 0);
	ody_out(octx, ODY_R_3B);
	for (i = 0; i < 4; i++) {
		ody_out(octx, 0x1000);
		ody_out(octx, 0);
	}
	ody_out(octx, ODY_R_38);
	for (i = 0; i < 16; i++)
		ody_out(octx, 0);
	ody_out_words(octx, ody_sync_short, 4);
	ody_cmd_space(octx, 1);
	ody_out(octx, ODY_R_18);
	ody_out_words(octx, ody_sync_short, 4);
	s->masks = masks;
	s->polymode = 0xa;
	ody_cmd_space(octx, 2 + 3 + 2 + 2 + 1);
	ody_out(octx, ODY_R_MASKS);
	ody_out(octx, s->masks);
	if (scissor) {
		s->scissor[0] = scissor[0];
		s->scissor[1] = scissor[1];
		ody_out(octx, ODY_R_SCISSOR);
		ody_out(octx, s->scissor[0]);
		ody_out(octx, s->scissor[1]);
	}
	ody_out(octx, ODY_R_51);
	ody_out(octx, 1);
	ody_out(octx, ODY_R_POLYMODE);
	ody_out(octx, s->polymode);
	ody_out(octx, 0x2900812f);
}

/*
 * End of a pixel path sequence: the drawing program and the pixel mode
 * back, in the user stream after the transfer it belongs to: MMxfr runs
 * between 0x2900812f and 0x290080d6 (x-drawpixels-rgba-256, gl-pix, T);
 * callers submit it at once so no batch ends inside the pixel program.
 */
static unsigned ody_sync_words(uint32_t *w)
{
	w[0] = ODY_SYNC_A;
	w[1] = ODY_SYNC_A_LONG;
	w[2] = ODY_SEP;
	w[3] = ODY_SEP;
	return 4;
}

/*
 * The words that end a pixel transfer, at most ODY_PIXEL_END_DW: the
 * section of the current GE program again (0x290080d6 unlit, T), the
 * separators and pixel mode 0, syncs.  PIO transfers sync once more after
 * the section (SendPixelsAsUserPIO callers, T); texture uploads lead with a
 * sync and sync after the section (x-teximage-*, T).
 */
unsigned ody_pixel_end_words(const struct ody_context *octx, enum ody_pixel_end kind, bool unit,
			     uint32_t *w)
{
	unsigned n = 0, i;

	if (unit) {
		w[n++] = ODY_R_UNIT;
		w[n++] = 0x00120000;
	}
	if (kind == ODY_END_TEX)
		n += ody_sync_words(w + n);
	w[n++] = ODY_GE_CTL(ODY_GE_OP_SECTION, octx->hw.ge.entry[0]);
	if (kind != ODY_END_PIXEL)
		n += ody_sync_words(w + n);
	for (i = 0; i < 3; i++)
		w[n++] = ODY_SEP;
	w[n++] = ODY_R_PIXMODE;
	for (i = 0; i < 5; i++)
		w[n++] = 0;
	n += ody_sync_words(w + n);
	assert(n <= ODY_PIXEL_END_DW);
	return n;
}

void ody_emit_pixel_end_kind(struct ody_context *octx, enum ody_pixel_end kind, bool unit)
{
	uint32_t w[ODY_PIXEL_END_DW];
	unsigned n = ody_pixel_end_words(octx, kind, unit, w), i;

	ody_cmd_space(octx, n);
	for (i = 0; i < n; i++)
		ody_out(octx, w[i]);
}

static void ody_emit_pixel_close(struct ody_context *octx, bool unit, bool pio)
{
	ody_emit_pixel_end_kind(octx, pio ? ODY_END_PIXEL_PIO : ODY_END_PIXEL, unit);
}

void ody_emit_pixel_end(struct ody_context *octx, bool unit)
{
	ody_emit_pixel_close(octx, unit, false);
}

void ody_emit_pixel_end_pio(struct ody_context *octx)
{
	ody_emit_pixel_close(octx, false, true);
}

/*
 * The user stream ahead of every board -> host transfer: flush preamble and
 * 0x10658 0x120000 (gl-scene readpixels-rgba-16, p-read-* sweeps, T); without
 * it the transfer overtakes the rasterization of the last primitives.
 */
void ody_emit_read_drain(struct ody_context *octx)
{
	ody_prim_end(octx);
	ody_emit_sync_long(octx);
	ody_cmd_space(octx, 2);
	ody_out(octx, ODY_R_UNIT);
	ody_out(octx, 0x00120000);
}

/* GL enables that apply to pixel rectangles (0x10404, 3D 9) */
uint32_t ody_pixel_enables(uint32_t e)
{
	return e & ~((1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 7) |
		     (1u << 8) | (1u << 12) | (1u << 18) | (1u << 23));
}

/*
 * CPU writes go to the board before the board draws or the buffer is
 * shown: windows through the DrawPixels path with no fragment operation
 * but the colour write enables, other buffers by plain transfers.
 */
void ody_rb_sync_board(struct ody_context *octx, struct ody_renderbuffer *orb)
{
	struct gl_renderbuffer *rb;
	uint32_t flags = ODYSSEY_XFER_FLAG_WAIT;
	bool pixel_path = false;
	int ox, oy;

	if (orb && orb->kind != ODY_RB_COLOR) {
		ody_ds_sync_board(octx, orb);
		return;
	}
	if (!orb || !orb->host_dirty || !orb->bo || !orb->stage)
		return;
	rb = &orb->base.Base;
	/* the board refused this buffer's transfers: the host copy is all there is */
	if (orb->noxfer) {
		orb->host_dirty = false;
		return;
	}
	ody_prim_end(octx);
	if (ody_rb_ximage(orb)) {
		ody_cmd_finish(octx);
		if (ody_xfer(octx->screen->fd, ODYSSEY_XFER_TO_BOARD, ODYSSEY_FMT_XBGR8888,
			     orb->bo->handle, orb->stage, 0, ody_rb_host_pitch(orb), 0, 0, rb->Width,
			     rb->Height, ODYSSEY_XFER_FLAG_WAIT, NULL))
			fprintf(stderr, "odyssey: X image upload failed\n");
		orb->host_dirty = false;
		return;
	}
	if (ody_rb_window(orb) && ody_layer_pixel_words(octx->screen)) {
		const uint32_t sc[2] = { ody_scissor_word(0, rb->Width - 1),
					 ody_scissor_word(0, rb->Height - 1) };
		struct ody_hw *hs = ody_hw_oob(octx);

		ody_cmd_select(octx, orb->bo, orb->bo, orb->logical);
		ody_cmd_space(octx, ODY_PIX_STATE_DW);
		hs->buffer[0] = orb->bo->board_base;
		hs->buffer[1] = orb->bo->pitch16;
		hs->buffer[2] = ody_buffer_mode(octx, orb);
		hs->buffer[3] = orb->bo->board_base;
		ody_emit_pixel_state(octx, ody_pixel_enables(0x02002200), 0x00f00000, ODY_PIX_DRAW,
				     ODY_PIXFMT_8, sc);
		flags = ody_xfer_flags(octx, orb);
		pixel_path = true;
	}
	ody_window_origin(octx, orb, &ox, &oy);
	if (pixel_path)
		ody_cmd_finish_hold(octx, ODY_END_PIXEL);
	else
		ody_cmd_finish(octx);
	if (ody_xfer(octx->screen->fd, ODYSSEY_XFER_TO_BOARD, ODYSSEY_FMT_RGBA8888, orb->bo->handle,
		     orb->stage, 0, ody_rb_host_pitch(orb), ox, oy, rb->Width, rb->Height, flags,
		     NULL) && !octx->warned_upload) {
		/* e.g. no traced DrawPixels descriptor for the window's layout */
		fprintf(stderr, "odyssey: software rendering not written back to the board\n");
		octx->warned_upload = true;
	}
	if (pixel_path) {
		ody_emit_pixel_end(octx, false);
		ody_cmd_flush(octx);
	}
	orb->host_dirty = false;
}

void ody_rb_invalidate_host(struct ody_renderbuffer *orb)
{
	if (!orb)
		return;
	if (orb->kind != ODY_RB_COLOR)
		ody_ds_invalidate(orb);
	else if (!orb->noxfer)
		orb->host_valid = false;
}

static struct ody_renderbuffer *ody_fb_ody_rb(struct gl_framebuffer *fb, gl_buffer_index i)
{
	struct gl_renderbuffer *rb = fb->Attachment[i].Renderbuffer;

	return rb && rb->ClassID == ODY_RB_CLASS ? ody_ds_part(ody_renderbuffer(rb), i) : NULL;
}

/* CPU writes of a window's colour buffers, depth and stencil to the board; invalidate: drop the copies */
void ody_sync_framebuffer(struct ody_context *octx, struct gl_framebuffer *fb, bool invalidate)
{
	static const gl_buffer_index idx[] = {
		BUFFER_FRONT_LEFT, BUFFER_BACK_LEFT, BUFFER_FRONT_RIGHT, BUFFER_BACK_RIGHT,
		BUFFER_DEPTH, BUFFER_STENCIL,
	};
	unsigned i;

	if (!fb)
		return;
	for (i = 0; i < ARRAY_SIZE(idx); i++) {
		struct ody_renderbuffer *orb = ody_fb_ody_rb(fb, idx[i]);

		if (!orb)
			continue;
		ody_rb_sync_board(octx, orb);
		if (invalidate)
			ody_rb_invalidate_host(orb);
	}
}

/*
 * The board drew into the target: its host copies (both logical buffers
 * of a window with FRONT_AND_BACK octbytes) and the depth/stencil copies
 * the state may have written are stale.
 */
void ody_target_drawn(struct ody_context *octx)
{
	struct gl_context *ctx = &octx->ctx;
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	struct ody_renderbuffer *t = octx->target;
	unsigned i;

	if (!t)
		return;
	t->board_dirty = true;
	ody_rb_invalidate_host(t);
	if (fb && t->fbo) {
		if (ctx->Depth.Test && ctx->Depth.Mask &&
		    ody_rb_ds_board(octx, ody_fb_ody_rb(fb, BUFFER_DEPTH)))
			ody_rb_invalidate_host(ody_fb_ody_rb(fb, BUFFER_DEPTH));
		if (_mesa_stencil_is_enabled(ctx) &&
		    ody_rb_ds_board(octx, ody_fb_ody_rb(fb, BUFFER_STENCIL)))
			ody_rb_invalidate_host(ody_fb_ody_rb(fb, BUFFER_STENCIL));
	}
	if (!fb || !ody_rb_window(t))
		return;
	for (i = 0; i < fb->_NumColorDrawBuffers; i++) {
		struct gl_renderbuffer *rb = fb->_ColorDrawBuffers[i];

		if (rb && rb->ClassID == ODY_RB_CLASS && ody_renderbuffer(rb)->bo == t->bo) {
			ody_renderbuffer(rb)->board_dirty = true;
			ody_rb_invalidate_host(ody_renderbuffer(rb));
		}
	}
	if (ctx->Depth.Test && ctx->Depth.Mask)
		ody_rb_invalidate_host(ody_fb_ody_rb(fb, BUFFER_DEPTH));
	if (_mesa_stencil_is_enabled(ctx))
		ody_rb_invalidate_host(ody_fb_ody_rb(fb, BUFFER_STENCIL));
}

/* host storage of a colour buffer the board cannot transfer (no storage, refused transfers) */
static bool ody_rb_soft_host(struct ody_context *octx, struct ody_renderbuffer *orb)
{
	struct gl_renderbuffer *rb = &orb->base.Base;

	if (!orb->base.Buffer) {
		orb->base.Buffer = calloc(1, MAX2((size_t)rb->Width * rb->Height * 4, 1));
		orb->base.RowStride = rb->Width * 4;
		if (!octx->warned_upload)
			fprintf(stderr, "odyssey: %ux%u colour buffer without board transfers, "
				"software storage\n", rb->Width, rb->Height);
		octx->warned_upload = true;
	}
	return orb->base.Buffer != NULL;
}

static void ody_rb_to_soft(struct gl_context *ctx, struct ody_renderbuffer *orb);

static void ody_map_renderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb, GLuint x,
				 GLuint y, GLuint w, GLuint h, GLbitfield mode, GLubyte **out_map,
				 GLint *out_stride, bool flip_y)
{
	struct ody_context *octx = ody_context(ctx);
	struct ody_renderbuffer *orb = ody_renderbuffer(rb);
	const GLint pitch = ody_rb_host_pitch(orb);
	bool ok;

	(void)flip_y;
	if (rb->ClassID == ODY_RB_CLASS && orb->kind == ODY_RB_PACKED) {
		ody_ds_packed_map(ctx, orb, x, y, w, h, mode, out_map, out_stride);
		return;
	}
	if (rb->ClassID == ODY_RB_CLASS && orb->kind != ODY_RB_COLOR) {
		ody_ds_map(ctx, orb, x, y, w, h, mode, out_map, out_stride);
		return;
	}
	/* CPU writes into an FBO colour buffer, reads of a level the board never got: swrast storage */
	if (ody_rb_is_board(rb) && orb->fbo &&
	    ((mode & GL_MAP_WRITE_BIT) || (orb->rtt_image && !orb->board_valid)))
		ody_rb_to_soft(ctx, orb);
	if (!ody_rb_is_board(rb)) {
		/* window buffers without a DRI2 buffer (yet) */
		if (rb->ClassID == ODY_RB_CLASS && !orb->fbo && !orb->soft &&
		    !ody_rb_soft_host(octx, orb)) {
			*out_map = NULL;
			*out_stride = 0;
			return;
		}
		_swrast_map_soft_renderbuffer(ctx, rb, x, y, w, h, mode, out_map, out_stride,
					      flip_y);
		return;
	}
	ody_rb_sync_board(octx, orb);
	/* reads of a region (ReadPixels) fetch only its rows */
	if (orb->noxfer)
		ok = true;
	else if (mode == GL_MAP_READ_BIT && !orb->host_valid)
		ok = ody_rb_fetch_rows(octx, orb, y, h);
	else
		ok = ody_rb_fetch(octx, orb);
	if (!ok) {
		/* refused transfers: the host copy is the buffer from now on, not written back */
		orb->noxfer = true;
		orb->host_valid = true;
	}
	if (!orb->stage) {
		if (!ody_rb_soft_host(octx, orb)) {
			*out_map = NULL;
			*out_stride = 0;
			return;
		}
		*out_map = (GLubyte *)orb->base.Buffer + (GLint)y * pitch + x * 4;
		*out_stride = pitch;
		orb->map_mode = mode;
		return;
	}
	if (ody_rb_ximage(orb)) {
		/* top first: GL rows flipped */
		*out_map = (GLubyte *)orb->stage->map + (GLint)(rb->Height - 1 - y) * pitch + x * 4;
		*out_stride = -pitch;
	} else {
		/* GL pixel path transfers: host rows in GL order */
		*out_map = (GLubyte *)orb->stage->map + (GLint)y * pitch + x * 4;
		*out_stride = pitch;
	}
	orb->map_mode = mode;
}

static void ody_unmap_renderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
	struct ody_renderbuffer *orb = ody_renderbuffer(rb);

	if (rb->ClassID == ODY_RB_CLASS && orb->kind == ODY_RB_PACKED) {
		ody_ds_packed_unmap(ctx, orb);
		return;
	}
	if (rb->ClassID == ODY_RB_CLASS && orb->kind != ODY_RB_COLOR) {
		ody_ds_unmap(ctx, orb);
		return;
	}
	if (!ody_rb_is_board(rb)) {
		_swrast_unmap_soft_renderbuffer(ctx, rb);
		return;
	}
	if (orb->map_mode & GL_MAP_WRITE_BIT)
		orb->host_dirty = true;
	orb->map_mode = 0;
}

static bool ody_ds_soft(struct ody_context *octx, struct gl_renderbuffer *rb)
{
	return rb && rb->Width && rb->Height &&
	       !(rb->ClassID == ODY_RB_CLASS && ody_rb_ds_board(octx, ody_renderbuffer(rb)));
}

/* first software depth/stencil use of host-only buffers: start from the clear values */
static void ody_soft_ds_init(struct gl_context *ctx)
{
	struct ody_context *octx = ody_context(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	struct gl_renderbuffer *rb;
	GLubyte *map;
	GLint stride;
	GLuint y;

	if (!fb)
		return;
	rb = fb->Attachment[BUFFER_DEPTH].Renderbuffer;
	if (ody_ds_soft(octx, rb)) {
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
	if (rb != fb->Attachment[BUFFER_DEPTH].Renderbuffer && ody_ds_soft(octx, rb)) {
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
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	unsigned i;

	ody_prim_end(octx);
	/* swrast draws into texture attachments through the image: the board copy goes */
	for (i = 0; fb && i < fb->_NumColorDrawBuffers; i++) {
		struct gl_renderbuffer *rb = fb->_ColorDrawBuffers[i];

		if (rb && rb->ClassID == ODY_RB_CLASS && ody_renderbuffer(rb)->rtt_image &&
		    ody_renderbuffer(rb)->bo)
			ody_rb_to_soft(ctx, ody_renderbuffer(rb));
	}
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

/*
 * Host layout the kernel transfers for a GL format/type as it is (texture
 * reference 3.4, uAPI); 0: host conversion to 16-bit components first.
 * Multi-byte types on this big-endian host are GL's memory order.
 */
static uint32_t ody_pixel_format(GLenum format, GLenum type, unsigned *bpp)
{
	switch (type) {
	case GL_UNSIGNED_BYTE:
		switch (format) {
		case GL_RGBA: *bpp = 4; return ODYSSEY_FMT_RGBA8888;
		case GL_BGRA: *bpp = 4; return ODYSSEY_FMT_BGRA8888;
		case GL_ABGR_EXT: *bpp = 4; return ODYSSEY_FMT_ABGR8888;
		case GL_RGB: *bpp = 3; return ODYSSEY_FMT_RGB888;
		case GL_LUMINANCE: *bpp = 1; return ODYSSEY_FMT_L8;
		case GL_LUMINANCE_ALPHA: *bpp = 2; return ODYSSEY_FMT_LA88;
		case GL_ALPHA: *bpp = 1; return ODYSSEY_FMT_A8;
		case GL_RED: *bpp = 1; return ODYSSEY_FMT_R8;
		case GL_GREEN: *bpp = 1; return ODYSSEY_FMT_G8;
		case GL_BLUE: *bpp = 1; return ODYSSEY_FMT_B8;
		default: return 0;
		}
	case GL_UNSIGNED_INT_8_8_8_8:
		if (!UTIL_ARCH_BIG_ENDIAN)
			return 0;
		*bpp = 4;
		switch (format) {
		case GL_RGBA: return ODYSSEY_FMT_RGBA8888;
		case GL_BGRA: return ODYSSEY_FMT_BGRA8888;
		case GL_ABGR_EXT: return ODYSSEY_FMT_ABGR8888;
		default: return 0;
		}
	case GL_UNSIGNED_INT_8_8_8_8_REV:
		if (!UTIL_ARCH_BIG_ENDIAN)
			return 0;
		*bpp = 4;
		switch (format) {
		case GL_RGBA: return ODYSSEY_FMT_ABGR8888;
		case GL_ABGR_EXT: return ODYSSEY_FMT_RGBA8888;
		default: return 0;
		}
	case GL_UNSIGNED_SHORT_4_4_4_4:
		*bpp = 2;
		switch (format) {
		case GL_RGBA: return ODYSSEY_FMT_RGBA4444;
		case GL_BGRA: return ODYSSEY_FMT_BGRA4444;
		case GL_ABGR_EXT: return ODYSSEY_FMT_ABGR4444;
		default: return 0;
		}
	case GL_UNSIGNED_SHORT_5_5_5_1:
		*bpp = 2;
		switch (format) {
		case GL_RGBA: return ODYSSEY_FMT_RGBA5551;
		case GL_BGRA: return ODYSSEY_FMT_BGRA5551;
		default: return 0;
		}
	case GL_UNSIGNED_BYTE_3_3_2:
		*bpp = 1;
		return format == GL_RGB ? ODYSSEY_FMT_RGB332 : 0;
	case GL_UNSIGNED_INT_10_10_10_2:
		*bpp = 4;
		switch (format) {
		case GL_RGBA: return ODYSSEY_FMT_RGBA1010102;
		case GL_BGRA: return ODYSSEY_FMT_BGRA1010102;
		default: return 0;
		}
	case GL_UNSIGNED_SHORT:
		switch (format) {
		case GL_RGBA: *bpp = 8; return ODYSSEY_FMT_RGBA16;
		case GL_RGB: *bpp = 6; return ODYSSEY_FMT_RGB16;
		default: return 0;
		}
	case GL_UNSIGNED_INT:
		switch (format) {
		case GL_RGBA: *bpp = 16; return ODYSSEY_FMT_RGBA32;
		case GL_RGB: *bpp = 12; return ODYSSEY_FMT_RGB32;
		default: return 0;
		}
	default:
		return 0;
	}
}

/* 0x4b0 of a DrawPixels host layout: 16-bit, 32-bit and 10/10/10/2 components (gl-pix, T) */
static uint32_t ody_pixfmt_of(uint32_t fmt)
{
	switch (fmt) {
	case ODYSSEY_FMT_RGBA16:
	case ODYSSEY_FMT_RGB16:
	case ODYSSEY_FMT_RGBA32:
	case ODYSSEY_FMT_RGB32:
	case ODYSSEY_FMT_RGBA1010102:
	case ODYSSEY_FMT_BGRA1010102:
		return ODY_PIXFMT_16;
	default:
		return ODY_PIXFMT_8;
	}
}

/* fragment state the pixel rectangle path takes from the board's words */
static bool ody_pixel_rect_ok(struct gl_context *ctx)
{
	struct ody_context *octx = ody_context(ctx);
	const struct ody_renderbuffer *t = octx->target;

	/* windows, and FBO colour objects by the pbuffer descriptors (3D 12n: write w4 82223000) */
	return t && (ody_rb_window(t) || (t->fbo && t->bo && !t->soft)) && !octx->fallback &&
	       ody_layer_pixel_words(octx->screen) &&
	       ctx->Pixel.ZoomX == 1.0f && ctx->Pixel.ZoomY == 1.0f &&
	       !ctx->Texture._EnabledCoordUnits && !ctx->Fog.Enabled &&
	       ctx->Current.RasterPosValid;
}

/* z of pixel rectangles: the raster position's EyeZ24 with the depth test, else 0 (3D 12m, S + T) */
static float ody_pixel_rect_z(struct gl_context *ctx)
{
	struct ody_context *octx = ody_context(ctx);

	if (!(ody_pixel_enables(octx->hw.enables) & (1u << 16)))
		return 0.0f;
	return (float)((double)ody_window_to_norm_eye_z(&octx->xf, ctx->Current.RasterPos[2]) *
		       ODY_DEPTH_SCALE);
}

/* libGLcore's direct DMA test: any fragment operation or a partial colour mask (3D 12m, S) */
static bool ody_pixel_fragment_ops(const struct ody_context *octx)
{
	return (ody_pixel_enables(octx->hw.enables) & 0x0013c010) ||
	       ((octx->hw.masks >> 20) & 0xf) != 0xf;
}

/*
 * The image as host rows the kernel takes: in place (one block, row gap
 * as host pitch) for the layouts of ody_pixel_format without transfer
 * operations, else converted by Mesa's unpack (transfer operations, colour
 * index, byte swapping) to 16-bit components as libGLcore does (3.4).
 */
static struct ody_bo *ody_draw_pixels_stage(struct gl_context *ctx, GLsizei w, GLsizei h,
					    GLenum format, GLenum type,
					    const struct gl_pixelstore_attrib *unpack,
					    const GLvoid *pixels, uint32_t *fmt, uint32_t *pitch)
{
	struct ody_context *octx = ody_context(ctx);
	GLbitfield ops = ctx->_ImageTransferState | IMAGE_CLAMP_BIT;
	unsigned bpp = 0;
	struct ody_bo *stage;
	void *temp = NULL;
	GLint row, stride, i;
	float *rgba;
	bool rgba8;

	/*
	 * UNPACK_SWAP_BYTES: 8_8_8_8 is the other byte order; the board swap
	 * (host layout bit 10) is traced only for RGBA bytes, where GL swaps
	 * nothing, so other multi-byte types are swapped by the host
	 */
	if (unpack->SwapBytes && _mesa_sizeof_packed_type(type) > 1) {
		if (type == GL_UNSIGNED_INT_8_8_8_8 || type == GL_UNSIGNED_INT_8_8_8_8_REV)
			*fmt = ody_pixel_format(format, type == GL_UNSIGNED_INT_8_8_8_8 ?
						GL_UNSIGNED_INT_8_8_8_8_REV :
						GL_UNSIGNED_INT_8_8_8_8, &bpp);
		else
			*fmt = 0;
	} else {
		*fmt = ody_pixel_format(format, type, &bpp);
	}
	/* 16-byte layer: only the RGBA8 draw descriptor is traced (gl-pix-targets) */
	if (octx->screen->main_depth == 16 && *fmt != ODYSSEY_FMT_RGBA8888)
		*fmt = 0;
	if (*fmt && !ctx->_ImageTransferState) {
		stride = _mesa_image_row_stride(unpack, w, format, type);
		if (stride < 0 || (uint32_t)stride < w * bpp)
			return NULL;
		stage = ody_scratch(octx, (uint64_t)stride * (h - 1) + w * bpp);
		if (!stage)
			return NULL;
		memcpy(stage->map, _mesa_image_address2d(unpack, pixels, w, h, format, type, 0, 0),
		       (size_t)stride * (h - 1) + w * bpp);
		*pitch = stride;
		return stage;
	}
	if (format == GL_COLOR_INDEX) {
		temp = _mesa_unpack_color_index_to_rgba_ubyte(ctx, 2, pixels, format, type, w, h, 1,
							      unpack, ctx->_ImageTransferState);
		if (!temp)
			return NULL;
		stage = ody_scratch(octx, (uint64_t)w * h * 4);
		if (stage)
			memcpy(stage->map, temp, (size_t)w * h * 4);
		free(temp);
		*fmt = ODYSSEY_FMT_RGBA8888;
		*pitch = w * 4;
		return stage;
	}
	if (unpack->SwapBytes && (_mesa_sizeof_packed_type(type) == 2 ||
				  _mesa_sizeof_packed_type(type) == 4)) {
		temp = malloc(_mesa_image_image_stride(unpack, w, h, format, type));
		if (!temp)
			return NULL;
		_mesa_swap_bytes_2d_image(format, type, unpack, w, h, temp, pixels);
		pixels = temp;
	}
	rgba8 = octx->screen->main_depth == 16;
	stage = ody_scratch(octx, (uint64_t)w * h * (rgba8 ? 4 : 8));
	rgba = malloc((size_t)w * 4 * sizeof(float));
	if (!stage || !rgba) {
		free(rgba);
		free(temp);
		return NULL;
	}
	stride = _mesa_image_row_stride(unpack, w, format, type);
	for (row = 0; row < h; row++) {
		uint16_t *out = (uint16_t *)((GLubyte *)stage->map + (size_t)row * w * 8);
		GLubyte *out8 = (GLubyte *)stage->map + (size_t)row * w * 4;

		_mesa_format_convert(rgba, RGBA32_FLOAT, w * 4 * sizeof(float),
				     (void *)_mesa_image_address2d(unpack, pixels, w, h, format, type,
								   row, 0),
				     _mesa_format_from_format_and_type(format, type), stride, w, 1,
				     NULL);
		_mesa_apply_rgba_transfer_ops(ctx, ops, w, (GLfloat (*)[4])rgba);
		for (i = 0; i < 4 * w; i++) {
			if (rgba8)
				out8[i] = (GLubyte)(CLAMP(rgba[i], 0.0f, 1.0f) * 255.0f + 0.5f);
			else
				out[i] = (uint16_t)(CLAMP(rgba[i], 0.0f, 1.0f) * 65535.0f + 0.5f);
		}
	}
	free(rgba);
	free(temp);
	*fmt = rgba8 ? ODYSSEY_FMT_RGBA8888 : ODYSSEY_FMT_RGBA16;
	*pitch = w * (rgba8 ? 4 : 8);
	return stage;
}

/*
 * DrawPixels into a window: the pixel path state, then the DMA of the
 * traced DrawPixels descriptors (kernel, ODYSSEY_XFER_FLAG_FRONT for the
 * logical front; gl-drawbuffer and gl-drawbuffer-single, T).  Depth and
 * stencil images go as EyeZ24 / index words (odyssey_depth.c).
 */
/*
 * Imaging with colour tables only on the board (default, verified on a V6;
 * ODYSSEY_IMAGING_BOARD=0: host): RGBA / RGB unsigned byte images without pixel transfer
 * operations, zoom or fragment operations into one window buffer; the
 * tables as one LUT (each 8-bit value is GL's table index), the image
 * through ody_tex_lut_draw.  false: the host pipeline.
 */
static bool ody_draw_pixels_lut(struct gl_context *ctx, GLint x, GLint y, GLsizei w, GLsizei h,
				GLenum format, GLenum type, const struct gl_pixelstore_attrib *unpack,
				const GLvoid *pixels)
{
	struct ody_context *octx = ody_context(ctx);
	struct gl_pixelstore_attrib clip = *unpack;
	static GLfloat lut[256][4];
	const GLvoid *src;
	GLubyte *rgba;
	GLint j;
	bool ok;

	if (!octx->imaging_board || type != GL_UNSIGNED_BYTE || (format != GL_RGBA && format != GL_RGB) ||
	    clip.SwapBytes || clip.LsbFirst || ctx->_ImageTransferState ||
	    ctx->Pixel.ZoomX != 1.0f || ctx->Pixel.ZoomY != 1.0f || ctx->Color.BlendEnabled ||
	    ctx->Depth.Test || _mesa_stencil_is_enabled(ctx) || ctx->Color.AlphaEnabled ||
	    ctx->Color.ColorLogicOpEnabled || ctx->Fog.Enabled ||
	    GET_COLORMASK(ctx->Color.ColorMask, 0) != 0xf ||
	    util_bitcount(octx->draw_buffers) != 1 || !ody_pixel_rect_ok(ctx))
		return false;
	ody_prepare_render(octx);
	if (ctx->NewState)
		_mesa_update_state(ctx);
	ody_update_fallbacks(ctx);
	if (octx->fallback || !octx->target || !ody_rb_window(octx->target) ||
	    !dri_imaging_tables_lut(ctx, 256, lut))
		return false;
	if (!_mesa_clip_drawpixels(ctx, &x, &y, &w, &h, &clip))
		return true;
	rgba = malloc((size_t)w * h * 4);
	if (!rgba)
		return false;
	src = _mesa_map_pbo_source(ctx, &clip, pixels);
	if (!src) {
		free(rgba);
		return true;
	}
	for (j = 0; j < h; j++) {
		const GLubyte *row = _mesa_image_address2d(&clip, src, w, h, format, type, j, 0);
		GLubyte *d = rgba + (size_t)j * w * 4;
		GLint i;

		if (format == GL_RGBA) {
			memcpy(d, row, (size_t)w * 4);
		} else {
			for (i = 0; i < w; i++) {
				memcpy(d + 4 * i, row + 3 * i, 3);
				d[4 * i + 3] = 0xff;
			}
		}
	}
	_mesa_unmap_pbo_source(ctx, &clip);
	ody_mark(octx, "drawpixels %dx%d colour-table LUT", w, h);
	ody_sync_framebuffer(octx, ctx->DrawBuffer, false);
	ody_cmd_select(octx, octx->draw_bo, octx->read_bo, octx->draw_buffers);
	ok = ody_tex_lut_draw(octx, x, y, w, h, rgba, lut);
	free(rgba);
	return ok;
}

static void ody_draw_pixels(struct gl_context *ctx, GLint x, GLint y, GLsizei w, GLsizei h,
			    GLenum format, GLenum type, const struct gl_pixelstore_attrib *unpack,
			    const GLvoid *pixels)
{
	struct ody_context *octx = ody_context(ctx);
	struct gl_pixelstore_attrib clip = *unpack;
	const GLvoid *src;
	struct ody_renderbuffer *t;
	struct ody_bo *stage;
	const GLint x0 = x, y0 = y;
	const GLsizei w0 = w, h0 = h;
	uint32_t fmt, pitch, flags;
	unsigned e;
	int ox, oy, k;
	bool fragment;

	/* imaging: the host pipeline, the result drawn through this path again */
	if (octx->imaging && _mesa_is_color_format(format) && dri_imaging_active(ctx)) {
		if (ody_draw_pixels_lut(ctx, x, y, w, h, format, type, unpack, pixels))
			return;
		ody_mark(octx, "drawpixels %dx%d imaging", w, h);
		dri_imaging_draw_pixels(ctx, x, y, w, h, format, type, unpack, pixels);
		return;
	}
	float rz;

	ody_mark(octx, "drawpixels %dx%d 0x%x 0x%x", w, h, format, type);
	ody_prepare_render(octx);
	if (ctx->NewState)
		_mesa_update_state(ctx);
	ody_update_fallbacks(ctx);
	if (format == GL_DEPTH_COMPONENT || format == GL_STENCIL_INDEX) {
		if (!ody_draw_pixels_ds(ctx, x, y, w, h, format, type, unpack, pixels))
			_swrast_DrawPixels(ctx, x, y, w, h, format, type, unpack, pixels);
		return;
	}
	if (!ody_pixel_rect_ok(ctx) ||
	    (!_mesa_is_color_format(format) && format != GL_COLOR_INDEX) ||
	    _mesa_is_enum_format_integer(format)) {
		_swrast_DrawPixels(ctx, x, y, w, h, format, type, unpack, pixels);
		return;
	}
	t = octx->target;
	if (!octx->draw_buffers ||
	    !_mesa_clip_drawpixels(ctx, &x, &y, &w, &h, &clip))
		return;
	src = _mesa_map_pbo_source(ctx, &clip, pixels);
	if (!src)
		return;
	flags = ODYSSEY_XFER_FLAG_WAIT | ody_xfer_depth_flag(octx, t);
	stage = ody_draw_pixels_stage(ctx, w, h, format, type, &clip, src, &fmt, &pitch);
	_mesa_unmap_pbo_source(ctx, &clip);
	if (!stage) {
		_swrast_DrawPixels(ctx, x0, y0, w0, h0, format, type, unpack, pixels);
		return;
	}

	ody_sync_framebuffer(octx, ctx->DrawBuffer, false);
	ody_cmd_select(octx, octx->draw_bo, octx->read_bo, octx->draw_buffers);
	ody_validate(ctx);
	ody_emit_pixel_state(octx, ody_pixel_enables(octx->hw.enables), octx->hw.masks,
			     ODY_PIX_DRAW, ody_pixfmt_of(fmt), octx->px_scissor);
	fragment = ody_pixel_fragment_ops(octx);
	rz = ody_pixel_rect_z(ctx);
	ody_window_origin(octx, t, &ox, &oy);
	ody_cmd_finish_hold(octx, ODY_END_PIXEL);
	/*
	 * the eye by the kernel's XFER_FLAG_RIGHT select; two-eye buffers are
	 * one DMA with select 3 / c in libGLcore, here one per eye; a
	 * one-pass FRONT_AND_BACK one per buffer (the select of a transfer)
	 */
	k = 0;
	for (e = 0; !k && e < 4; e++) {
		static const uint32_t bufs[4] = {
			ODYSSEY_BUF_FRONT_LEFT, ODYSSEY_BUF_FRONT_RIGHT,
			ODYSSEY_BUF_BACK_LEFT, ODYSSEY_BUF_BACK_RIGHT,
		};
		const uint32_t b = bufs[e];

		if (!(octx->draw_buffers & b))
			continue;
		const uint32_t f = flags | (b & ODY_BUF_FRONT ? ODYSSEY_XFER_FLAG_FRONT : 0) |
				   (b & ODY_BUF_RIGHT ? ODYSSEY_XFER_FLAG_RIGHT : 0);
		const uint32_t ty = t->base.Base.Height - y - h + oy;

		k = fragment ? ody_xfer_fragment(octx->screen->fd, fmt, t->bo->handle, stage, pitch,
						 x + ox, ty, w, h, f, ody_fui(rz)) :
			       ody_xfer(octx->screen->fd, ODYSSEY_XFER_TO_BOARD, fmt, t->bo->handle,
					stage, 0, pitch, x + ox, ty, w, h, f, NULL);
	}
	ody_emit_pixel_end(octx, false);
	ody_cmd_flush(octx);
	ody_target_drawn(octx);
	/* descriptors the kernel has no trace for: the software path */
	if (k == -EINVAL)
		_swrast_DrawPixels(ctx, x0, y0, w0, h0, format, type, unpack, pixels);
	else if (k)
		fprintf(stderr, "odyssey: DrawPixels transfer failed: %d\n", k);
}

#define ODY_COPY_TILE_DW	(8 + 2 + 11 + 3 + 9 + 1 + 4)

/* raster transform blocks zero and the pixel path state of CopyPixels (x-copypixels-64, T) */
static void ody_copy_state(struct ody_context *octx, uint32_t enables, uint32_t masks,
			   const uint32_t sc[2])
{
	unsigned i, j;

	ody_cmd_space(octx, 4 * 17 + ODY_PIX_STATE_DW + ODY_COPY_TILE_DW);
	for (i = 0; i < 4; i++) {
		ody_out(octx, ODY_R_RASTER_XF(i));
		for (j = 0; j < 16; j++)
			ody_out(octx, 0);
	}
	ody_emit_pixel_state(octx, enables, masks, ODY_PIX_COPY, ODY_PIXFMT_8, sc);
}

/*
 * 0x2031 copies in tiles (ody_copy_tile) after the pixel path state with
 * the scissor on the destination (3D 12b, x-copypixels-64, T); board
 * positions from the top, overlapping copies (rtl / btt in w7) run right to
 * left / bottom to top; rz the z of the rectangles.
 */
static void ody_copy_tiles(struct ody_context *octx, uint32_t enables, uint32_t masks,
			   const uint32_t sc[2], int sx, int sy, int dx, int dy, int w, int h,
			   uint32_t w2, uint32_t w4, uint32_t w7, bool rtl, bool btt, float rz)
{
	int tile, sw, tx, ty, tw, th;
	unsigned i;

	ody_copy_state(octx, enables, masks, sc);
	tile = ody_copy_tile(octx->screen);
	sw = (w + tile - 1) / tile;
	for (ty = 0; ty < (h + tile - 1) / tile; ty++) {
		const int row = btt ? (h - 1) / tile - ty : ty;

		for (tx = 0; tx < sw; tx++) {
			const int col = rtl ? sw - 1 - tx : tx;
			const int x0 = col * tile, y0 = row * tile;

			tw = MIN2(tile, w - x0);
			th = MIN2(tile, h - y0);
			/* a new batch starts with the pixel path state again */
			if (!ody_cmd_fits(octx, ODY_COPY_TILE_DW + 16)) {
				ody_emit_pixel_end(octx, true);
				ody_cmd_flush(octx);
				ody_copy_state(octx, enables, masks, sc);
			}
			ody_cmd_space(octx, ODY_COPY_TILE_DW);
			ody_out(octx, ODY_R_UNIT);
			ody_out(octx, 0x00120000);
			ody_out(octx, ODY_R_PIXMODE);
			ody_out(octx, 2);
			for (i = 0; i < 4; i++)
				ody_out(octx, 0);
			ody_prim_begin(octx, ODY_PRIM_RECT);
			ody_out(octx, ODY_PIXEL_RECT);
			for (i = 0; i < 4; i++)
				ody_outf(octx, 1.0f);
			ody_outf(octx, (float)(dx + x0));
			ody_outf(octx, (float)(dy + y0));
			ody_outf(octx, rz);
			ody_outf(octx, (float)(dx + x0 + tw));
			ody_outf(octx, (float)(dy + y0 + th));
			ody_outf(octx, rz);
			ody_out(octx, ODY_VERTEX2I_RP);
			ody_outf(octx, 0.0f);
			ody_outf(octx, 0.0f);
			ody_out(octx, ODY_COPY);
			ody_out(octx, ODY_COPY_READ_BUF);
			ody_out(octx, (uint32_t)(sy + y0) << 16 | (uint32_t)(sx + x0));
			ody_out(octx, w2);
			ody_out(octx, (uint32_t)th << 16 | (uint32_t)tw);
			ody_out(octx, w4);
			ody_out(octx, ODY_COPY_DRAW_BUF);
			ody_out(octx, (uint32_t)(dy + y0) << 16 | (uint32_t)(dx + x0));
			ody_out(octx, w7);
			ody_prim_end(octx);
		}
	}
	ody_emit_pixel_end(octx, true);
}

/*
 * CopyPixels of colour between windows: 0x2031 copies in tiles (ody_copy_tile) after
 * the pixel path state with the scissor on the destination (3D 12b,
 * x-copypixels-64, T); the logical front of source (w4) and destination
 * (w2) as memory reference 2a.2; overlapping copies run right to left / bottom
 * to top with w7 bits 31 / 30 and the tiles in that order.
 */
static void ody_copy_pixels(struct gl_context *ctx, GLint srcx, GLint srcy, GLsizei w, GLsizei h,
			    GLint dstx, GLint dsty, GLenum type)
{
	struct ody_context *octx = ody_context(ctx);
	struct gl_framebuffer *dfb = ctx->DrawBuffer, *rfb = ctx->ReadBuffer;
	struct ody_renderbuffer *t, *r;
	int sx, sy, dx, dy, ox, oy, rox, roy, dh, rh, k;
	uint32_t sc[2], w7, w2, w4, spitch, dpitch, enables, masks;
	bool rtl = false, btt = false;
	float rz;

	ody_mark(octx, "copypixels %dx%d 0x%x", w, h, type);
	if (type == GL_COLOR && octx->imaging && dri_imaging_active(ctx)) {
		dri_imaging_copy_pixels(ctx, srcx, srcy, w, h, dstx, dsty);
		return;
	}
	ody_prepare_render(octx);
	if (ctx->NewState)
		_mesa_update_state(ctx);
	ody_update_fallbacks(ctx);
	/* depth and stencil of DEPTH_STENCIL one after the other, as swrast */
	if (type != GL_COLOR) {
		if (type != GL_STENCIL &&
		    !ody_copy_pixels_ds(ctx, srcx, srcy, w, h, dstx, dsty, GL_DEPTH))
			_swrast_CopyPixels(ctx, srcx, srcy, w, h, dstx, dsty, GL_DEPTH);
		if (type != GL_DEPTH && !ody_copy_pixels_ds(ctx, srcx, srcy, w, h, dstx, dsty,
							    GL_STENCIL))
			_swrast_CopyPixels(ctx, srcx, srcy, w, h, dstx, dsty, GL_STENCIL);
		return;
	}
	t = octx->target;
	r = rfb && _mesa_is_winsys_fbo(rfb) && rfb->_ColorReadBuffer ?
	    ody_renderbuffer(rfb->_ColorReadBuffer) : NULL;
	/*
	 * stereo: the select names the destination eyes; the source eye
	 * following it is I (coverage 9.7 item 11): other eyes on the host
	 */
	if (type != GL_COLOR || !ody_pixel_rect_ok(ctx) || !ody_rb_window(r) ||
	    r->bo->pitch16 > 0xff || t->bo->pitch16 > 0xff || !ody_copy_src_fmt(octx, r) ||
	    !ody_copy_dst_fmt(octx, t) ||
	    (octx->draw_buffers && ody_eyes(r->logical) != ody_eyes(octx->draw_buffers))) {
		_swrast_CopyPixels(ctx, srcx, srcy, w, h, dstx, dsty, type);
		return;
	}
	if (!octx->draw_buffers)
		return;
	/* the source inside the read buffer, the destination inside the draw bounds */
	sx = srcx; sy = srcy; dx = dstx; dy = dsty;
	k = MAX2(MAX2(0 - sx, dfb->_Xmin - dx), 0);
	sx += k; dx += k; w -= k;
	k = MAX2(MAX2(0 - sy, dfb->_Ymin - dy), 0);
	sy += k; dy += k; h -= k;
	w = MIN2(MIN2(w, (int)r->base.Base.Width - sx), dfb->_Xmax - dx);
	h = MIN2(MIN2(h, (int)r->base.Base.Height - sy), dfb->_Ymax - dy);
	if (w <= 0 || h <= 0)
		return;

	ody_sync_framebuffer(octx, dfb, false);
	ody_rb_sync_board(octx, r);
	ody_window_origin(octx, t, &ox, &oy);
	ody_window_origin(octx, r, &rox, &roy);
	dh = t->base.Base.Height;
	rh = r->base.Base.Height;
	/* board rows from the top */
	sy = rh - sy - h + roy;
	dy = dh - dy - h + oy;
	sx += rox;
	dx += ox;
	if (r->bo->board_base == t->bo->board_base && sx < dx + w && dx < sx + w &&
	    sy < dy + h && dy < sy + h) {
		rtl = dx > sx;
		btt = dy > sy;
	}
	spitch = r->bo->pitch16;
	dpitch = t->bo->pitch16;
	w2 = (octx->draw_buffers & ODY_BUF_FRONT ? ODY_COPY_FRONT : 0) | dpitch << 16 | spitch |
	     (octx->screen->main_depth != 8 || t->zpixel ? ODY_COPY_PITCH_RGBA : 0);
	w4 = ody_copy_src_fmt(octx, r);
	w7 = ody_copy_dst_fmt(octx, t) | (rtl ? ODY_COPY_RTL : 0) | (btt ? ODY_COPY_BTT : 0);
	sc[0] = ody_scissor_word(MAX2(dx, dfb->_Xmin + ox), dx + w - 1);
	sc[1] = ody_scissor_word(dy, dy + h - 1);

	ody_cmd_select(octx, octx->draw_bo, octx->read_bo, octx->draw_buffers);
	ody_validate(ctx);
	enables = ody_pixel_enables(octx->hw.enables);
	masks = octx->hw.masks;
	rz = ody_pixel_rect_z(ctx);
	ody_copy_tiles(octx, enables, masks, sc, sx, sy, dx, dy, w, h, w2, w4, w7, rtl, btt, rz);
	ody_target_drawn(octx);
}

/*
 * glXCopySubBufferMESA of the current window: back left to front left of
 * its WINDOW object by the CopyPixels tiles with the plain pixel state of
 * the X image upload (no fragment operations).  false: not a WINDOW object
 * pair, the X server copies.
 */
bool ody_copy_sub_buffer(struct ody_context *octx, struct gl_framebuffer *fb, int x, int y,
			 int w, int h)
{
	struct gl_context *ctx = &octx->ctx;
	struct ody_renderbuffer *f = ody_fb_ody_rb(fb, BUFFER_FRONT_LEFT);
	struct ody_renderbuffer *b = ody_fb_ody_rb(fb, BUFFER_BACK_LEFT);
	struct ody_hw *hs;
	uint32_t sc[2], w2;
	int ox, oy;

	ody_mark(octx, "copysubbuffer %dx%d", w, h);
	ody_prepare_render(octx);
	if (!ody_rb_window(f) || !ody_rb_window(b) || f->bo != b->bo ||
	    !ody_layer_pixel_words(octx->screen) || f->bo->pitch16 > 0xff ||
	    !ody_copy_src_fmt(octx, b) || !ody_copy_dst_fmt(octx, f))
		return false;
	w = MIN2(x + w, (int)f->base.Base.Width) - MAX2(x, 0);
	h = MIN2(y + h, (int)f->base.Base.Height) - MAX2(y, 0);
	x = MAX2(x, 0);
	y = MAX2(y, 0);
	if (w <= 0 || h <= 0)
		return true;
	if (ctx->NewState)
		_mesa_update_state(ctx);
	ody_validate(ctx);
	ody_rb_sync_board(octx, b);
	ody_rb_sync_board(octx, f);
	ody_window_origin(octx, f, &ox, &oy);
	x += ox;
	y = f->base.Base.Height - y - h + oy;
	w2 = ODY_COPY_FRONT | f->bo->pitch16 << 16 | f->bo->pitch16 |
	     (octx->screen->main_depth != 8 || f->zpixel ? ODY_COPY_PITCH_RGBA : 0);
	sc[0] = ody_scissor_word(x, x + w - 1);
	sc[1] = ody_scissor_word(y, y + h - 1);
	ody_cmd_select(octx, f->bo, f->bo, f->logical);
	hs = ody_hw_oob(octx);
	hs->buffer[0] = f->bo->board_base;
	hs->buffer[1] = f->bo->pitch16;
	hs->buffer[2] = ody_buffer_mode(octx, f);
	hs->buffer[3] = f->bo->board_base;
	ody_copy_tiles(octx, ody_pixel_enables(0x02002200), 0x00f00000, sc, x, y, x, y, w, h, w2,
		       ody_copy_src_fmt(octx, b), ody_copy_dst_fmt(octx, f), false, false, 0.0f);
	f->board_dirty = true;
	ody_rb_invalidate_host(f);
	/* glXCopySubBuffer implies glFlush */
	ody_cmd_flush(octx);
	return true;
}

#define ODY_BITMAP_RECT_DW	(2 + 11 + 1 + 4)
#define ODY_BITMAP_END_DW	(4 + 2)

/* bitmap rectangles: polygon stipple off */
static void ody_bitmap_begin(struct ody_context *octx, uint32_t enables)
{
	ody_cmd_space(octx, 6 + 3 + ODY_BITMAP_RECT_DW + ODY_BITMAP_END_DW);
	/* the sync before 0x10404 after primitives (texture reference 4.1, T) */
	ody_emit_sync(octx);
	ody_px_scissor(octx);
	ody_out(octx, ODY_R_ENABLES);
	ody_out(octx, enables);
}

/* afterwards the tracked enables */
static void ody_bitmap_end(struct ody_context *octx)
{
	ody_emit_sync(octx);
	ody_cmd_space(octx, ODY_BITMAP_END_DW);
	ody_out(octx, ODY_R_ENABLES);
	ody_out(octx, octx->hw.enables);
}

struct ody_bitmap_run {
	GLint x0, x1, r0;
};

/*
 * bitmap rows r0..r1-1, columns x0..x1-1 as one clear rectangle, corners
 * top-left and bottom-right from the window origin as the clear pass
 */
static void ody_bitmap_rect(struct ody_context *octx, uint32_t enables, const GLfloat *c,
			    GLint x, GLint y, GLint H, float z, const struct ody_bitmap_run *run,
			    GLint r1)
{
	unsigned i;

	if (!ody_cmd_fits(octx, ODY_BITMAP_RECT_DW + ODY_BITMAP_END_DW)) {
		ody_bitmap_end(octx);
		ody_cmd_flush(octx);
		ody_bitmap_begin(octx, enables);
	}
	ody_cmd_space(octx, ODY_BITMAP_RECT_DW);
	ody_prim_begin(octx, GL_QUADS);
	ody_out(octx, ODY_CLEAR_RECT);
	for (i = 0; i < 4; i++)
		ody_outf(octx, CLAMP(c[i], 0.0f, 1.0f));
	ody_outf(octx, (float)(x + run->x0));
	ody_outf(octx, (float)(H - (y + r1)));
	ody_outf(octx, z);
	ody_outf(octx, (float)(x + run->x1));
	ody_outf(octx, (float)(H - (y + run->r0)));
	ody_outf(octx, z);
	ody_prim_end(octx);
	/* the sync after every rectangle (4.1, T) */
	ody_emit_sync(octx);
}

/*
 * glBitmap on the board as exact rectangles: per row (from the bottom) the
 * runs of set pixels, a run continuing unchanged in the next row grows its
 * rectangle.  Each goes as the clear rectangle of the vendor's bitmap path
 * (texture reference 4, T) with polygon stipple off, in the coordinates
 * of the clear pass: libGLcore's stippled 32x32 chunks under window height
 * word 0 set pixels outside the pattern on this board (hardware check).
 * Rectangle colour words carry the raster colour, z the raster position's
 * EyeZ24 value.
 */
static void ody_bitmap(struct gl_context *ctx, GLint x, GLint y, GLsizei w, GLsizei h,
		       const struct gl_pixelstore_attrib *unpack, const GLubyte *bitmap)
{
	struct ody_context *octx = ody_context(ctx);
	const GLfloat *c = ctx->Current.RasterColor;
	struct ody_bitmap_run *open, *next, *tmp;
	struct ody_renderbuffer *t;
	GLubyte *bits;
	uint32_t enables;
	GLint r, i, H, ox, oy, nopen = 0;
	float z;

	ody_mark(octx, "bitmap %dx%d", w, h);
	ody_prepare_render(octx);
	if (ctx->NewState)
		_mesa_update_state(ctx);
	ody_update_fallbacks(ctx);
	t = octx->target;
	/* polygon line / point mode would outline the rectangles */
	if (!t || !ody_rb_window(t) || octx->fallback ||
	    ctx->Texture._EnabledCoordUnits || ctx->Fog.Enabled || !ctx->Current.RasterPosValid ||
	    ctx->Polygon.FrontMode != GL_FILL || ctx->Polygon.BackMode != GL_FILL) {
		_swrast_Bitmap(ctx, x, y, w, h, unpack, bitmap);
		return;
	}
	if (!octx->draw_buffers || w <= 0 || h <= 0)
		return;
	bitmap = _mesa_map_pbo_source(ctx, unpack, bitmap);
	if (!bitmap)
		return;
	/* _mesa_expand_bitmap writes the set pixels only */
	bits = calloc((size_t)w * h, 1);
	/* runs of a row: at most one per two columns */
	open = malloc(2 * (size_t)(w / 2 + 1) * sizeof(*open));
	if (!bits || !open) {
		free(bits);
		free(open);
		_mesa_unmap_pbo_source(ctx, unpack);
		_mesa_error(ctx, GL_OUT_OF_MEMORY, "glBitmap");
		return;
	}
	next = open + w / 2 + 1;
	_mesa_expand_bitmap(w, h, unpack, bitmap, bits, w, 1);
	_mesa_unmap_pbo_source(ctx, unpack);

	ody_sync_framebuffer(octx, ctx->DrawBuffer, false);
	ody_cmd_select(octx, octx->draw_bo, octx->read_bo, octx->draw_buffers);
	ody_validate(ctx);
	/*
	 * libGLcore drops polygon offset fill and two-sided lighting (4.1, T); no
	 * stipple, no face culling and winding (glBitmap is not a polygon)
	 */
	enables = octx->hw.enables & ~((1u << 4) | (1u << 7) | (1u << 8) | (1u << 11) | (1u << 23));
	z = (float)((double)ody_window_to_norm_eye_z(&octx->xf, ctx->Current.RasterPos[2]) *
		    ODY_DEPTH_SCALE);
	ody_window_origin(octx, t, &ox, &oy);
	/* from here x and H in screen coordinates: the rectangle top is oy + H - row */
	x += ox;
	H = oy + ody_target_height(octx, ctx->DrawBuffer);
	ody_bitmap_begin(octx, enables);
	for (r = 0; r <= h; r++) {
		const GLubyte *row = bits + (size_t)r * w;
		GLint nnext = 0, k = 0;

		for (i = 0; r < h && i < w;) {
			GLint x0;

			while (i < w && !row[i])
				i++;
			if (i == w)
				break;
			x0 = i;
			while (i < w && row[i])
				i++;
			/* open runs left of this one end here */
			while (k < nopen && open[k].x0 < x0)
				ody_bitmap_rect(octx, enables, c, x, y, H, z, &open[k++], r);
			if (k < nopen && open[k].x0 == x0 && open[k].x1 == i) {
				next[nnext++] = open[k++];
			} else {
				if (k < nopen && open[k].x0 == x0)
					ody_bitmap_rect(octx, enables, c, x, y, H, z, &open[k++], r);
				next[nnext++] = (struct ody_bitmap_run){ x0, i, r };
			}
		}
		while (k < nopen)
			ody_bitmap_rect(octx, enables, c, x, y, H, z, &open[k++], r);
		tmp = open;
		open = next;
		next = tmp;
		nopen = nnext;
	}
	ody_bitmap_end(octx);
	free(bits);
	free(open < next ? open : next);
	ody_target_drawn(octx);
}

void ody_init_pixel_funcs(struct dd_function_table *functions)
{
	functions->Bitmap = ody_bitmap;
	functions->DrawPixels = ody_draw_pixels;
	functions->CopyPixels = ody_copy_pixels;
	functions->MapRenderbuffer = ody_map_renderbuffer;
	functions->UnmapRenderbuffer = ody_unmap_renderbuffer;
}

/* the buffer goes: no target, no restore stream naming its address */
void ody_rb_detach(struct ody_context *octx, struct ody_renderbuffer *orb)
{
	if (octx->target == orb) {
		ody_prim_end(octx);
		octx->target = NULL;
	}
	if (orb->bo && octx->hw.buffer[0] == orb->bo->board_base) {
		memset(octx->hw.buffer, 0, sizeof(octx->hw.buffer));
		octx->hw_valid = false;
	}
}

static void ody_rb_release_board(struct gl_context *ctx, struct ody_renderbuffer *orb)
{
	ody_bo_reference(&orb->accum_sa, NULL);
	ody_bo_reference(&orb->accum_sb, NULL);
	/* the current batch names the object by handle */
	if (orb->bo && ctx) {
		ody_rb_detach(ody_context(ctx), orb);
		ody_cmd_flush(ody_context(ctx));
	}
	ody_bo_reference(&orb->stage, NULL);
	ody_bo_reference(&orb->bo, NULL);
	orb->host_valid = orb->host_dirty = false;
}

static void ody_delete_renderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
	struct ody_renderbuffer *orb = ody_renderbuffer(rb);

	if (ctx)
		ody_rb_detach(ody_context(ctx), orb);
	if (orb->kind == ODY_RB_PACKED)
		ody_ds_free_packed(ctx, orb);
	if (orb->kind != ODY_RB_COLOR) {
		free(orb->orig);
		orb->orig = NULL;
		ody_bo_reference(&orb->stage, NULL);
		ody_bo_reference(&orb->bo, NULL);
	} else {
		ody_rb_release_board(ctx, orb);
	}
	free(orb->base.Buffer);
	orb->base.Buffer = NULL;
	_mesa_delete_renderbuffer(ctx, rb);
}

/* colour formats the pbuffer layout holds as RGBA8 (8 byte pixels, memory reference 2c.2) */
static mesa_format ody_fbo_color_format(GLenum base)
{
	switch (base) {
	case GL_RGBA: return ODY_FORMAT_RGBA;
	case GL_RGB: return ODY_FORMAT_RGBX;
	default: return MESA_FORMAT_NONE;
	}
}

static bool ody_rb_alloc_board(struct gl_context *ctx, struct ody_renderbuffer *orb,
			       GLuint width, GLuint height)
{
	struct ody_context *octx = ody_context(ctx);

	/* bound as IRIX binds a pbuffer (memory reference 2c.3); swrast storage with ODYSSEY_FBO_BOARD=0 */
	if (!width || !height || !octx->screen->ucode || !octx->fbo_board ||
	    octx->screen->main_depth == 32)
		return false;
	/* board memory full after eviction: swrast storage (caller) */
	orb->bo = ody_board_alloc(octx, ODYSSEY_GEM_TYPE_COLOR, width, height, ODY_RT_CPP, 0);
	if (!orb->bo)
		return false;
	orb->cpp = ODY_RT_CPP;
	orb->logical = ODYSSEY_BUF_FRONT_LEFT;
	orb->double_buffered = false;
	orb->fbo = true;
	orb->board_dirty = false;
	return true;
}

/*
 * glRenderbufferStorage: RGB/RGBA colour in a BOARD object of the pbuffer
 * layout, everything else (depth, stencil, other colour formats) in
 * swrast's storage.
 */
static GLboolean ody_rb_storage(struct gl_context *ctx, struct gl_renderbuffer *rb,
				GLenum internalFormat, GLuint width, GLuint height)
{
	struct ody_context *octx = ody_context(ctx);
	struct ody_renderbuffer *orb = ody_renderbuffer(rb);
	const GLenum base = _mesa_base_fbo_format(ctx, internalFormat);
	const mesa_format fmt = ody_fbo_color_format(base);

	ody_rb_release_board(ctx, orb);
	free(orb->base.Buffer);
	orb->base.Buffer = NULL;
	orb->fbo = false;
	orb->soft = false;
	/* depth or stencil alone: the Z/S word of the colour partner's elements (3D 12n) */
	if ((base == GL_DEPTH_COMPONENT || base == GL_STENCIL_INDEX || base == GL_DEPTH_STENCIL) &&
	    octx->fbo_board && octx->screen->ucode && octx->screen->main_depth != 32 && width && height) {
		if (base == GL_DEPTH_STENCIL)
			return ody_ds_alloc_packed(ctx, orb, internalFormat, width, height);
		if (orb->kind == ODY_RB_PACKED)
			ody_ds_free_packed(ctx, orb);
		return ody_ds_alloc(orb, base == GL_DEPTH_COMPONENT ? ODY_RB_DEPTH : ODY_RB_STENCIL,
				    internalFormat, width, height);
	}
	if (orb->kind == ODY_RB_PACKED)
		ody_ds_free_packed(ctx, orb);
	if (orb->kind != ODY_RB_COLOR) {
		free(orb->orig);
		orb->orig = NULL;
		ody_bo_reference(&orb->stage, NULL);
		ody_bo_reference(&orb->bo, NULL);
		orb->kind = ODY_RB_COLOR;
	}
	if (fmt != MESA_FORMAT_NONE && ody_rb_alloc_board(ctx, orb, width, height)) {
		rb->Format = fmt;
		rb->_BaseFormat = base;
		rb->InternalFormat = internalFormat;
		rb->Width = width;
		rb->Height = height;
		return GL_TRUE;
	}
	return octx->soft_storage(ctx, rb, internalFormat, width, height);
}

struct gl_renderbuffer *ody_new_renderbuffer(struct gl_context *ctx, GLuint name)
{
	struct ody_renderbuffer *orb = calloc(1, sizeof(*orb));

	if (!orb)
		return NULL;
	_mesa_init_renderbuffer(&orb->base.Base, name);
	orb->base.Base.ClassID = ODY_RB_CLASS;
	orb->base.Base.AllocStorage = ody_rb_storage;
	orb->base.Base.Delete = ody_delete_renderbuffer;
	return &orb->base.Base;
}

/* the rendered level into its texture image, rows bottom up both */
static void ody_rtt_readback(struct gl_context *ctx, struct ody_renderbuffer *orb)
{
	struct ody_context *octx = ody_context(ctx);
	struct gl_texture_image *img = orb->rtt_image;
	struct gl_renderbuffer *rb = &orb->base.Base;
	GLubyte *map;
	GLint stride;
	GLuint y;

	if (!orb->board_dirty || !img)
		return;
	/* the image map below must not read the level back again (ody_rtt_flush_image) */
	orb->board_dirty = false;
	if (ody_tex_copy_from_rb(ctx, img, rb)) {
		orb->board_dirty = false;
		return;
	}
	if (!ody_rb_fetch_rows(octx, orb, 0, rb->Height)) {
		orb->board_dirty = false;
		return;
	}
	ctx->Driver.MapTextureImage(ctx, img, 0, 0, 0, rb->Width, rb->Height, GL_MAP_WRITE_BIT,
				    &map, &stride);
	for (y = 0; map && y < rb->Height; y++)
		memcpy(map + (GLint)y * stride,
		       (GLubyte *)orb->stage->map + (size_t)y * ody_rb_host_pitch(orb), rb->Width * 4);
	if (map)
		ctx->Driver.UnmapTextureImage(ctx, img, 0);
	orb->board_dirty = false;
	ody_tex_image_changed(ctx, img);
}

/*
 * A board colour buffer the CPU writes (swrast, blits): its contents into
 * swrast storage for good, the board object goes (pbuffer layout writes
 * have no traced descriptor).  Render-to-texture buffers become swrast's
 * texture wrappers over the image.
 */
static void ody_rb_to_soft(struct gl_context *ctx, struct ody_renderbuffer *orb)
{
	struct ody_context *octx = ody_context(ctx);
	struct gl_renderbuffer *rb = &orb->base.Base;
	const GLint pitch = rb->Width * 4;
	GLubyte *buf;
	GLuint y;

	if (orb->rtt_image) {
		/* before a full clear the image, not the board copy, holds the level */
		orb->board_dirty = orb->board_valid;
		ody_rtt_readback(ctx, orb);
		ody_rb_release_board(ctx, orb);
		orb->fbo = false;
		orb->rtt_image = NULL;
		_swrast_render_texture(ctx, orb->rtt_fb, orb->rtt_att);
		return;
	}
	buf = malloc((size_t)pitch * rb->Height);
	if (buf && ody_rb_fetch_rows(octx, orb, 0, rb->Height)) {
		for (y = 0; y < rb->Height; y++)
			memcpy(buf + (size_t)y * pitch,
			       (GLubyte *)orb->stage->map + (size_t)y * ody_rb_host_pitch(orb), pitch);
	}
	ody_rb_release_board(ctx, orb);
	orb->fbo = false;
	free(orb->base.Buffer);
	orb->base.Buffer = buf;
	orb->base.RowStride = pitch;
	orb->soft = true;
}

/*
 * A level read on the host (GetTexImage, sampling setup) while it is still
 * the colour of a bound FBO: the board copy first.  Unbound FBOs read
 * theirs back at FinishRenderTexture.
 */
void ody_rtt_flush_image(struct gl_context *ctx, struct gl_texture_image *img)
{
	struct gl_framebuffer *fbs[2] = { ctx->DrawBuffer, ctx->ReadBuffer };
	unsigned f, i;

	for (f = 0; f < 2; f++) {
		if (!fbs[f] || !_mesa_is_user_fbo(fbs[f]) || (f && fbs[1] == fbs[0]))
			continue;
		for (i = 0; i < BUFFER_COUNT; i++) {
			struct gl_renderbuffer *rb = fbs[f]->Attachment[i].Renderbuffer;
			struct ody_renderbuffer *orb;

			if (!rb || rb->ClassID != ODY_RB_CLASS)
				continue;
			orb = ody_renderbuffer(rb);
			if (orb->rtt_image == img && orb->bo) {
				ody_prim_end(ody_context(ctx));
				ody_rtt_readback(ctx, orb);
			}
		}
	}
}

/* glFramebufferTexture: RGB/RGBA 2D levels render into a pbuffer layout object */
void ody_render_texture(struct gl_context *ctx, struct gl_framebuffer *fb,
			struct gl_renderbuffer_attachment *att)
{
	struct gl_renderbuffer *rb = att->Renderbuffer;
	struct ody_renderbuffer *orb = ody_renderbuffer(rb);
	struct gl_texture_image *img = rb->TexImage;
	const mesa_format fmt = img ? ody_fbo_color_format(img->_BaseFormat) : MESA_FORMAT_NONE;

	if (orb->rtt_image == img && orb->bo && img && rb->Width == img->Width &&
	    rb->Height == img->Height)
		return;
	ody_rb_release_board(ctx, orb);
	orb->rtt_image = NULL;
	orb->fbo = false;
	if (img && fmt != MESA_FORMAT_NONE && img->TexFormat == ODY_FORMAT_RGBA &&
	    att->Texture->Target == GL_TEXTURE_2D && !att->Zoffset && img->Border == 0 &&
	    ody_rb_alloc_board(ctx, orb, img->Width, img->Height)) {
		/* swrast's wrapper from an earlier software attachment: its Delete, and its
		 * Buffer is the texture image's storage, not ours to free */
		if (rb->Delete != ody_delete_renderbuffer)
			orb->base.Buffer = NULL;
		rb->Delete = ody_delete_renderbuffer;
		/* the board copy is not the image: valid after a full clear (ody_clear) */
		orb->board_valid = false;
		rb->Format = fmt;
		rb->_BaseFormat = img->_BaseFormat;
		rb->InternalFormat = img->InternalFormat;
		rb->Width = img->Width;
		rb->Height = img->Height;
		orb->rtt_image = img;
		orb->rtt_fb = fb;
		orb->rtt_att = att;
		return;
	}
	_swrast_render_texture(ctx, fb, att);
}

/* the attachment is done: the drawn level goes to the texture once */
void ody_finish_render_texture(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
	struct ody_renderbuffer *orb = ody_renderbuffer(rb);

	if (orb->rtt_image && orb->bo) {
		ody_prim_end(ody_context(ctx));
		ody_rtt_readback(ctx, orb);
		return;
	}
	_swrast_finish_render_texture(ctx, rb);
	if (rb->TexImage)
		ody_tex_image_changed(ctx, rb->TexImage);
}

/* window buffers: the storage is the DRI2 buffer, only the size follows */
static GLboolean ody_alloc_window_storage(struct gl_context *ctx, struct gl_renderbuffer *rb,
					  GLenum internalFormat, GLuint width, GLuint height)
{
	struct ody_renderbuffer *orb = ody_renderbuffer(rb);

	(void)ctx;
	(void)internalFormat;
	if (rb->Width != width || rb->Height != height) {
		orb->host_valid = false;
		free(orb->base.Buffer);
		orb->base.Buffer = NULL;
	}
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
