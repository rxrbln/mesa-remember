// SPDX-License-Identifier: MIT
/*
 * SGI VPro (Odyssey) window depth and stencil
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * Depth and stencil of a GL window live in its main pixel on the board
 * (memory reference 2b.4).  The depth word is EyeZ24, a floating-point
 * linear eye distance (texture reference 3.1, T + S): swrast fallbacks,
 * ReadPixels and DrawPixels see window z converted with libGLcore's
 * routines for the current projection.  Stencil reads are one byte per
 * pixel, stencil writes index << 16 words with 0x11017 w2 bit 22 clear
 * (3.2, T).  Host copies are fetched on demand and only the rectangle of
 * changed pixels goes back; unchanged depth words return bit-identical.
 * Windows whose pixel path has no traced descriptors keep host buffers.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/fbobject.h"
#include "main/format_pack.h"
#include "main/format_unpack.h"
#include "main/image.h"
#include "main/macros.h"
#include "main/pack.h"
#include "main/pbo.h"
#include "main/pixeltransfer.h"
#include "main/renderbuffer.h"
#include "swrast/swrast.h"
#include "drm-uapi/odyssey_drm.h"

#include "odyssey_context.h"

/*
 * __glOdySpanEyeZ24ToWindowZ (S): bits 23..18 exponent (bias 31), 17..0
 * mantissa; eye z from the linear value, window z through the projection,
 * single precision (3.1).  libGLcore widens the mantissa by its top 5 bits;
 * here it is the exact inverse of the truncating WindowZToEyeZ24, so written
 * and cleared depths read back unchanged.
 */
float ody_eyez24_window_z(const struct ody_xform *xf, uint32_t w)
{
	const uint32_t e = (w >> 18) & 0x3f, m = w & 0x3ffff;
	const double v = ody_uif((e + 0x60) << 23 | m << 5);
	const double ze = v * (1.0 / (ODY_DEPTH_SCALE / (xf->n - xf->f))) - xf->n;
	const double q = xf->B * ze + xf->D;
	float z;

	if (q == 0.0)
		return 1.0f;
	z = (float)((0.5 * xf->A * ze + 0.5 * xf->C) / q + 0.5);
	if (!(z >= 0.0f))
		return 0.0f;
	return MIN2(z, 1.0f);
}

/* WindowZToEyeZ24: K · normalized eye distance as float, exponent − 96 and mantissa >> 5 (T) */
uint32_t ody_eyez24_word(const struct ody_xform *xf, float wz)
{
	const float v = (float)((double)ody_window_to_norm_eye_z(xf, wz) * ODY_DEPTH_SCALE);
	const uint32_t u = ody_fui(v), e = (u >> 23) & 0xff;

	if (e < 0x60)
		return 0;
	return MIN2(e - 0x60, 0x3fu) << 18 | (u & 0x7fffff) >> 5;
}

static void ody_ds_delete(struct gl_context *ctx, struct gl_renderbuffer *rb);

static unsigned ody_ds_cpp(const struct ody_renderbuffer *orb)
{
	return orb->kind == ODY_RB_DEPTH ? 4 : 1;
}

/* the part on the board: an FBO's intersection with its colour partner, rows flipped by the object's */
static GLuint ody_ds_bw(const struct ody_renderbuffer *orb)
{
	return orb->fbo ? orb->ds_w : orb->base.Base.Width;
}

static GLuint ody_ds_bh(const struct ody_renderbuffer *orb)
{
	return orb->fbo ? orb->ds_h : orb->base.Base.Height;
}

static GLint ody_ds_flip(const struct ody_renderbuffer *orb)
{
	return orb->fbo ? (GLint)orb->ds_flip : (GLint)orb->base.Base.Height;
}

/*
 * The transfer runs on the window's EyeZ24 / STENCIL8 descriptors (3.3), or
 * an FBO's in the Z/S word of its colour object's 8-byte elements (3D 12n)
 */
bool ody_rb_ds_board(const struct ody_context *octx, const struct ody_renderbuffer *orb)
{
	if (orb && orb->kind == ODY_RB_PACKED)
		orb = orb->comp[0];
	return orb && orb->kind != ODY_RB_COLOR && (ody_rb_window(orb) || (orb->fbo && orb->bo)) &&
	       ody_layer_pixel_words(octx->screen) && octx->screen->ucode &&
	       !(octx->fallback & ODY_FALLBACK_DISABLE);
}

/* the front bit of depth/stencil descriptors follows the drawn buffer (3.3) */
static uint32_t ody_ds_flags(const struct ody_context *octx, const struct ody_renderbuffer *orb)
{
	return ODYSSEY_XFER_FLAG_WAIT |
	       (!orb->double_buffered ||
		((octx->draw_buffers & ODY_BUF_FRONT) && !(octx->draw_buffers & ODY_BUF_BACK)) ?
		ODYSSEY_XFER_FLAG_FRONT : 0) |
	       (ody_eyes(octx->draw_buffers) == 2 ? ODYSSEY_XFER_FLAG_RIGHT : 0);
}

static bool ody_zkey_equal(const struct ody_xform *a, const struct ody_xform *b)
{
	return a->A == b->A && a->B == b->B && a->C == b->C && a->D == b->D && a->n == b->n &&
	       a->f == b->f;
}

/* host storage of the buffer: values in rb->Format, rows bottom first */
static bool ody_ds_host(struct ody_renderbuffer *orb)
{
	struct gl_renderbuffer *rb = &orb->base.Base;
	const size_t size = (size_t)rb->Width * rb->Height * ody_ds_cpp(orb);

	if (!orb->base.Buffer) {
		orb->base.Buffer = calloc(1, MAX2(size, 1));
		orb->base.RowStride = rb->Width * ody_ds_cpp(orb);
		free(orb->orig);
		orb->orig = NULL;
	}
	return orb->base.Buffer != NULL;
}

/* rows y0..y0+h-1 (GL) from the board, converted into the host copy */
static bool ody_ds_fetch_rows(struct ody_context *octx, struct ody_renderbuffer *orb, GLuint y0,
			      GLuint h)
{
	struct gl_renderbuffer *rb = &orb->base.Base;
	const unsigned cpp = ody_ds_cpp(orb), pitch = rb->Width * cpp;
	const uint64_t size = (uint64_t)pitch * rb->Height;
	GLubyte *buf;
	GLuint y, i, bw;

	if (!ody_ds_host(orb))
		return false;
	if (!orb->orig)
		orb->orig = malloc(MAX2(size, 1));
	if (!orb->stage || orb->stage->size < size) {
		ody_bo_reference(&orb->stage, NULL);
		orb->stage = ody_bo_create_system(octx->screen->fd, size);
		if (orb->stage && !ody_bo_map(orb->stage))
			ody_bo_reference(&orb->stage, NULL);
	}
	if (!orb->orig || !orb->stage)
		return false;
	/* rows and columns outside the board part keep the host copy */
	bw = ody_ds_bw(orb);
	h = y0 < ody_ds_bh(orb) ? MIN2(h, ody_ds_bh(orb) - y0) : 0;
	if (!h || !bw)
		return true;
	ody_emit_read_drain(octx);
	ody_cmd_finish(octx);
	if (ody_xfer(octx->screen->fd, ODYSSEY_XFER_TO_HOST,
		     orb->kind == ODY_RB_DEPTH ? ODYSSEY_FMT_DEPTH : ODYSSEY_FMT_STENCIL8,
		     orb->bo->handle, orb->stage, (uint64_t)y0 * pitch, pitch, 0,
		     ody_ds_flip(orb) - y0 - h, bw, h, ody_ds_flags(octx, orb), NULL)) {
		if (!octx->warned_upload)
			fprintf(stderr, "odyssey: %s readback failed\n",
				orb->kind == ODY_RB_DEPTH ? "depth" : "stencil");
		octx->warned_upload = true;
		return false;
	}
	buf = orb->base.Buffer;
	if (orb->kind == ODY_RB_DEPTH) {
		float *z = malloc(rb->Width * sizeof(float));

		if (!z)
			return false;
		ody_xform_update(&octx->ctx, &octx->xf);
		for (y = y0; y < y0 + h; y++) {
			const uint32_t *w = (const uint32_t *)((GLubyte *)orb->stage->map +
							       (size_t)y * pitch);

			for (i = 0; i < bw; i++)
				z[i] = ody_eyez24_window_z(&octx->xf, w[i]);
			_mesa_pack_float_z_row(rb->Format, bw, z, buf + (size_t)y * pitch);
		}
		free(z);
		orb->zkey = octx->xf;
		orb->zkey_set = true;
	} else {
		for (y = y0; y < y0 + h; y++)
			memcpy(buf + (size_t)y * pitch, (GLubyte *)orb->stage->map + (size_t)y * pitch, bw);
	}
	memcpy((GLubyte *)orb->orig + (size_t)y0 * pitch, buf + (size_t)y0 * pitch,
	       (size_t)h * pitch);
	return true;
}

/* the rectangle of pixels the CPU changed since the fetch, false: none */
static bool ody_ds_changed(const struct ody_renderbuffer *orb, GLuint *bx, GLuint *by,
			   GLuint *bw, GLuint *bh)
{
	const struct gl_renderbuffer *rb = &orb->base.Base;
	const unsigned cpp = ody_ds_cpp(orb), pitch = rb->Width * cpp;
	const GLubyte *a = orb->base.Buffer, *b = orb->orig;
	const GLuint w = ody_ds_bw(orb), h = ody_ds_bh(orb);
	GLuint x0 = w, x1 = 0, y0 = h, y1 = 0, x, y;

	for (y = 0; y < h; y++) {
		const GLubyte *ra = a + (size_t)y * pitch, *rb_ = b + (size_t)y * pitch;

		if (!memcmp(ra, rb_, (size_t)w * cpp))
			continue;
		y0 = MIN2(y0, y);
		y1 = y;
		for (x = 0; x < x0 && memcmp(ra + x * cpp, rb_ + x * cpp, cpp) == 0; x++)
			;
		x0 = MIN2(x0, x);
		for (x = w; x > x1 + 1 && memcmp(ra + (x - 1) * cpp, rb_ + (x - 1) * cpp,
							   cpp) == 0; x--)
			;
		x1 = MAX2(x1, x - 1);
	}
	if (y0 > y1 || x0 > x1)
		return false;
	*bx = x0;
	*by = y0;
	*bw = x1 - x0 + 1;
	*bh = y1 - y0 + 1;
	return true;
}

/*
 * Pixel path state of depth/stencil draws as the DrawPixels traces (3.1,
 * 3.2, gl-pix px-draw256-depth/stencil): the write mask of the one buffer,
 * 0x4b0 0x13c10, the window word with bit 29 clear; stencil with only the
 * stencil test enabled, ALWAYS / KEEP and w2 bit 22 clear.
 */
static void ody_ds_draw_state(struct ody_context *octx, struct ody_renderbuffer *orb,
			      uint32_t enables, uint32_t masks, const uint32_t *rect_sc)
{
	const uint32_t whole[2] = { ody_scissor_word(0, ody_ds_bw(orb) - 1),
				    ody_scissor_word(ody_ds_flip(orb) - ody_ds_bh(orb),
						     ody_ds_flip(orb) - 1) };
	const uint32_t *sc = rect_sc ? rect_sc : whole;
	struct ody_hw *hs = ody_hw_oob(octx);

	ody_cmd_select(octx, orb->bo, orb->bo,
		       ody_ds_flags(octx, orb) & ODYSSEY_XFER_FLAG_FRONT ? ODYSSEY_BUF_FRONT_LEFT
									  : ODYSSEY_BUF_BACK_LEFT);
	ody_cmd_space(octx, ODY_PIX_STATE_DW);
	hs->buffer[0] = orb->bo->board_base;
	hs->buffer[1] = orb->bo->pitch16;
	hs->buffer[2] = ody_buffer_mode(octx, orb);
	hs->buffer[3] = ody_rb_window(orb) ? orb->bo->board_base : 0;
	if (orb->kind == ODY_RB_STENCIL) {
		/* the stencil draw zeroes the blend words (px-draw256-stencil, T); w2 keeps
		 * the drawable's bit 22, cleared it pairs rows (gl-dspix-probe GRID) */
		memset(hs->blend, 0, sizeof(hs->blend));
		ody_cmd_space(octx, 2);
		hs->stencil = ODY_PIX_STENCIL_FUNC;
		ody_out(octx, ODY_R_STENCIL);
		ody_out(octx, hs->stencil);
		ody_emit_pixel_state(octx, ODY_PIX_STENCIL_ENABLES, masks, ODY_PIX_DS,
				     ODY_PIXFMT_WORDS, sc);
	} else {
		ody_emit_pixel_state(octx, enables, masks, ODY_PIX_DS, ODY_PIXFMT_WORDS, sc);
	}
}

static int ody_ds_draw_words(struct ody_context *octx, struct ody_renderbuffer *orb,
			     struct ody_bo *words, uint32_t pitch, GLuint x, GLuint y, GLuint w,
			     GLuint h)
{
	int ret;

	ody_cmd_finish_hold(octx, ODY_END_PIXEL);
	ret = ody_xfer(octx->screen->fd, ODYSSEY_XFER_TO_BOARD,
		       orb->kind == ODY_RB_DEPTH ? ODYSSEY_FMT_DEPTH : ODYSSEY_FMT_STENCIL8,
		       orb->bo->handle, words, 0, pitch, x, ody_ds_flip(orb) - y - h, w, h,
		       ody_ds_flags(octx, orb), NULL);
	ody_emit_pixel_end(octx, false);
	ody_cmd_flush(octx);
	return ret;
}

/* CPU changes of the host copy to the board */
void ody_ds_sync_board(struct ody_context *octx, struct ody_renderbuffer *orb)
{
	struct gl_renderbuffer *rb = &orb->base.Base;
	const unsigned cpp = ody_ds_cpp(orb), pitch = rb->Width * cpp;
	GLuint bx, by, bw, bh, x, y;
	struct ody_bo *words;
	float *z = NULL;

	if (!orb->host_dirty || !ody_rb_ds_board(octx, orb) || !orb->orig || !orb->stage)
		return;
	orb->host_dirty = false;
	if (!ody_ds_changed(orb, &bx, &by, &bw, &bh))
		return;
	words = ody_bo_create_system(octx->screen->fd, (uint64_t)bw * bh * 4);
	if (!words || !ody_bo_map(words) ||
	    (orb->kind == ODY_RB_DEPTH && !(z = malloc(bw * sizeof(float))))) {
		ody_bo_reference(&words, NULL);
		fprintf(stderr, "odyssey: no memory for the depth/stencil write-back\n");
		return;
	}
	for (y = 0; y < bh; y++) {
		const size_t off = (size_t)(by + y) * pitch + bx * cpp;
		const GLubyte *cur = (const GLubyte *)orb->base.Buffer + off;
		const GLubyte *old = (const GLubyte *)orb->orig + off;
		uint32_t *raw = (uint32_t *)((GLubyte *)orb->stage->map + off);
		uint32_t *out = (uint32_t *)((GLubyte *)words->map + (size_t)y * bw * 4);

		if (orb->kind == ODY_RB_DEPTH) {
			_mesa_unpack_float_z_row(rb->Format, bw, cur, z);
			for (x = 0; x < bw; x++) {
				if (memcmp(cur + 4 * x, old + 4 * x, 4))
					raw[x] = ody_eyez24_word(&orb->zkey, z[x]);
				out[x] = raw[x] & 0x00ffffff;
			}
		} else {
			for (x = 0; x < bw; x++)
				out[x] = (uint32_t)cur[x] << 16;
		}
		memcpy((GLubyte *)orb->orig + off, cur, bw * cpp);
	}
	free(z);
	ody_prim_end(octx);
	/* the board writes depth only through the depth test: ALWAYS as the clear pass does (T) */
	if (orb->kind == ODY_RB_DEPTH) {
		struct ody_hw *hs = ody_hw_oob(octx);

		ody_cmd_space(octx, 2);
		hs->depthfunc = 7;
		ody_out(octx, ODY_R_DEPTHFUNC);
		ody_out(octx, hs->depthfunc);
	}
	ody_ds_draw_state(octx, orb,
			  ody_pixel_enables(0x02002200) | (orb->kind == ODY_RB_DEPTH ? 1u << 16 : 0),
			  orb->kind == ODY_RB_DEPTH ? 1u << 24 : 0xffu << 12, NULL);
	if (ody_ds_draw_words(octx, orb, words, bw * 4, bx, by, bw, bh) && !octx->warned_upload) {
		fprintf(stderr, "odyssey: software depth/stencil not written back to the board\n");
		octx->warned_upload = true;
	}
	ody_bo_reference(&words, NULL);
}

void ody_ds_invalidate(struct ody_renderbuffer *orb)
{
	/* an unpaired FBO buffer has only the host copy */
	if (orb && orb->bo && !orb->host_dirty)
		orb->host_valid = false;
}

void ody_ds_map(struct gl_context *ctx, struct ody_renderbuffer *orb, GLuint x, GLuint y,
		GLuint w, GLuint h, GLbitfield mode, GLubyte **out_map, GLint *out_stride)
{
	struct ody_context *octx = ody_context(ctx);
	struct gl_renderbuffer *rb = &orb->base.Base;
	const unsigned cpp = ody_ds_cpp(orb);

	(void)w;
	if (ody_rb_ds_board(octx, orb)) {
		/* values converted with another projection go back first (3.1) */
		if (orb->kind == ODY_RB_DEPTH && orb->host_valid) {
			ody_xform_update(ctx, &octx->xf);
			if (!orb->zkey_set || !ody_zkey_equal(&orb->zkey, &octx->xf)) {
				ody_ds_sync_board(octx, orb);
				orb->host_valid = false;
			}
		}
		if (!orb->host_valid) {
			if (mode == GL_MAP_READ_BIT) {
				ody_ds_fetch_rows(octx, orb, y, h);
			} else if (ody_ds_fetch_rows(octx, orb, 0, rb->Height)) {
				orb->host_valid = true;
			}
		}
	}
	/* the host copy also when the board refuses: software depth then */
	if (!ody_ds_host(orb)) {
		*out_map = NULL;
		*out_stride = 0;
		return;
	}
	*out_map = (GLubyte *)orb->base.Buffer + (size_t)y * rb->Width * cpp + x * cpp;
	*out_stride = rb->Width * cpp;
	orb->map_mode = mode;
}

void ody_ds_unmap(struct gl_context *ctx, struct ody_renderbuffer *orb)
{
	/* without a board object the host copy holds the contents */
	if ((orb->map_mode & GL_MAP_WRITE_BIT) && !ody_rb_ds_board(ody_context(ctx), orb))
		orb->host_valid = true;
	else if ((orb->map_mode & GL_MAP_WRITE_BIT) && orb->host_valid)
		orb->host_dirty = true;
	orb->map_mode = 0;
}

/* the host copy goes to a new board object whole: every pixel counts as changed */
static bool ody_ds_adopt(struct ody_context *octx, struct ody_renderbuffer *orb)
{
	struct gl_renderbuffer *rb = &orb->base.Base;
	const size_t size = (size_t)rb->Width * rb->Height * ody_ds_cpp(orb);
	size_t i;

	if (!ody_ds_host(orb))
		return false;
	if (!orb->orig)
		orb->orig = malloc(MAX2(size, 1));
	if (!orb->stage || orb->stage->size < size) {
		ody_bo_reference(&orb->stage, NULL);
		orb->stage = ody_bo_create_system(octx->screen->fd, MAX2(size, 1));
		if (orb->stage && !ody_bo_map(orb->stage))
			ody_bo_reference(&orb->stage, NULL);
	}
	if (!orb->orig || !orb->stage)
		return false;
	for (i = 0; i < size; i++)
		((GLubyte *)orb->orig)[i] = ~((const GLubyte *)orb->base.Buffer)[i];
	ody_xform_update(&octx->ctx, &octx->xf);
	orb->zkey = octx->xf;
	orb->zkey_set = true;
	orb->host_valid = orb->host_dirty = true;
	return true;
}

/*
 * Depth / stencil renderbuffers of a user FBO live in the Z/S word of its
 * board colour object (3D 12n: one 8-byte element of RGBA8 and Z24S8); a
 * new colour partner, none, or a size mismatch moves the contents through
 * the host copy.
 */
/* one depth or stencil buffer onto the colour partner's object (want), or off it (NULL) */
static void ody_ds_pair_one(struct ody_context *octx, struct ody_renderbuffer *orb,
			    struct ody_renderbuffer *t, struct ody_bo *want)
{
	struct gl_renderbuffer *rb = &orb->base.Base;

	if (ody_rb_ds_board(octx, orb) && !orb->host_dirty &&
	    !orb->host_valid && ody_ds_fetch_rows(octx, orb, 0, rb->Height))
		orb->host_valid = true;
	ody_bo_reference(&orb->bo, want);
	orb->fbo = want != NULL;
	if (want) {
		orb->ds_w = MIN2(rb->Width, t->base.Base.Width);
		orb->ds_h = MIN2(rb->Height, t->base.Base.Height);
		orb->ds_flip = t->base.Base.Height;
	}
	orb->double_buffered = false;
	orb->zpixel = true;
	orb->host_dirty = false;
	if (want && orb->host_valid && !ody_ds_adopt(octx, orb))
		orb->host_valid = false;
}

/*
 * Packed GL_DEPTH_STENCIL: the renderbuffer keeps S8_Z24 host words (all of
 * it while unpaired) and a depth and a stencil component for the board;
 * paired, the components' host copies merge into the words on a map and a
 * write splits back into them.
 */
static void ody_ds_packed_merge(struct ody_renderbuffer *orb, GLuint y0, GLuint h)
{
	const struct ody_renderbuffer *z = orb->comp[0], *st = orb->comp[1];
	const GLuint w = orb->base.Base.Width;
	GLuint x, y;

	for (y = y0; y < y0 + h; y++) {
		uint32_t *d = (uint32_t *)orb->base.Buffer + (size_t)y * w;
		const uint32_t *zr = (const uint32_t *)z->base.Buffer + (size_t)y * w;
		const GLubyte *sr = (const GLubyte *)st->base.Buffer + (size_t)y * w;

		for (x = 0; x < w; x++)
			d[x] = (zr[x] & 0xffffff) << 8 | sr[x];
	}
}

static void ody_ds_packed_split(struct ody_renderbuffer *orb, GLuint y0, GLuint h)
{
	const GLuint w = orb->base.Base.Width;
	GLuint x, y;

	for (y = y0; y < y0 + h; y++) {
		const uint32_t *s = (const uint32_t *)orb->base.Buffer + (size_t)y * w;
		uint32_t *zr = (uint32_t *)orb->comp[0]->base.Buffer + (size_t)y * w;
		GLubyte *sr = (GLubyte *)orb->comp[1]->base.Buffer + (size_t)y * w;

		for (x = 0; x < w; x++) {
			zr[x] = s[x] >> 8;
			sr[x] = s[x] & 0xff;
		}
	}
}

/* the components' host copies current for the whole buffer */
static bool ody_ds_packed_fetch(struct gl_context *ctx, struct ody_renderbuffer *orb, GLbitfield mode)
{
	unsigned c;

	for (c = 0; c < 2; c++) {
		GLubyte *m;
		GLint stride;

		ody_ds_map(ctx, orb->comp[c], 0, 0, orb->base.Base.Width, orb->base.Base.Height, mode,
			   &m, &stride);
		if (!m)
			return false;
		if (!(mode & GL_MAP_WRITE_BIT))
			ody_ds_unmap(ctx, orb->comp[c]);
	}
	return true;
}

static void ody_ds_pair_packed(struct ody_context *octx, struct ody_renderbuffer *orb,
			       struct ody_renderbuffer *t, struct ody_bo *want)
{
	struct gl_context *ctx = &octx->ctx;
	const GLuint h = orb->base.Base.Height;
	unsigned c;

	/* leaving the board: its contents into the packed words */
	if (ody_rb_ds_board(octx, orb->comp[0]) && ody_ds_packed_fetch(ctx, orb, GL_MAP_READ_BIT)) {
		ody_ds_packed_merge(orb, 0, h);
		orb->host_valid = true;
	}
	for (c = 0; c < 2; c++) {
		orb->comp[c]->host_valid = false;
		ody_ds_pair_one(octx, orb->comp[c], t, want);
	}
	/* onto the board: the packed words through the components */
	if (want && orb->host_valid) {
		ody_ds_packed_split(orb, 0, h);
		for (c = 0; c < 2; c++)
			if (!ody_ds_adopt(octx, orb->comp[c]))
				orb->comp[c]->host_valid = false;
	}
	orb->fbo = want != NULL;
}

void ody_ds_packed_map(struct gl_context *ctx, struct ody_renderbuffer *orb, GLuint x, GLuint y,
		       GLuint w, GLuint h, GLbitfield mode, GLubyte **out_map, GLint *out_stride)
{
	struct gl_renderbuffer *rb = &orb->base.Base;

	(void)w;
	if (ody_rb_ds_board(ody_context(ctx), orb->comp[0])) {
		if (!ody_ds_packed_fetch(ctx, orb, mode | GL_MAP_READ_BIT)) {
			*out_map = NULL;
			*out_stride = 0;
			return;
		}
		ody_ds_packed_merge(orb, 0, rb->Height);
	}
	*out_map = (GLubyte *)orb->base.Buffer + ((size_t)y * rb->Width + x) * 4;
	*out_stride = rb->Width * 4;
	orb->map_mode = mode;
}

void ody_ds_packed_unmap(struct gl_context *ctx, struct ody_renderbuffer *orb)
{
	unsigned c;

	if (ody_rb_ds_board(ody_context(ctx), orb->comp[0])) {
		if (orb->map_mode & GL_MAP_WRITE_BIT) {
			ody_ds_packed_split(orb, 0, orb->base.Base.Height);
			for (c = 0; c < 2; c++)
				ody_ds_unmap(ctx, orb->comp[c]);
		}
	} else if (orb->map_mode & GL_MAP_WRITE_BIT) {
		orb->host_valid = true;
	}
	orb->map_mode = 0;
}

void ody_fbo_pair_ds(struct ody_context *octx, struct gl_framebuffer *fb, struct ody_renderbuffer *t)
{
	static const gl_buffer_index idx[] = { BUFFER_DEPTH, BUFFER_STENCIL };
	struct ody_bo *want = t && t->fbo && t->bo && !t->soft && octx->screen->main_depth != 32 ?
			      t->bo : NULL;
	unsigned i;

	if (!fb || !_mesa_is_user_fbo(fb))
		return;
	for (i = 0; i < ARRAY_SIZE(idx); i++) {
		struct gl_renderbuffer *rb = fb->Attachment[idx[i]].Renderbuffer;
		struct ody_renderbuffer *orb;

		if (!rb || rb->ClassID != ODY_RB_CLASS ||
		    (i && rb == fb->Attachment[BUFFER_DEPTH].Renderbuffer))
			continue;
		orb = ody_renderbuffer(rb);
		if (orb->kind == ODY_RB_COLOR || ody_rb_window(orb))
			continue;
		if (orb->kind == ODY_RB_PACKED) {
			if (orb->comp[0]->bo != want) {
				ody_prim_end(octx);
				ody_ds_pair_packed(octx, orb, t, want);
			}
			continue;
		}
		if (orb->bo == want)
			continue;
		ody_prim_end(octx);
		ody_ds_pair_one(octx, orb, t, want);
	}
}

/* GL_DEPTH_STENCIL storage: the packed words and the two board components */
GLboolean ody_ds_alloc_packed(struct gl_context *ctx, struct ody_renderbuffer *orb,
			      GLenum internalFormat, GLuint width, GLuint height)
{
	struct gl_renderbuffer *rb = &orb->base.Base;
	unsigned c;

	ody_ds_free_packed(ctx, orb);
	for (c = 0; c < 2; c++) {
		orb->comp[c] = ody_create_ds_renderbuffer(c ? ODY_RB_STENCIL : ODY_RB_DEPTH);
		if (!orb->comp[c] ||
		    !ody_ds_alloc(orb->comp[c], c ? ODY_RB_STENCIL : ODY_RB_DEPTH,
				  c ? GL_STENCIL_INDEX8 : GL_DEPTH_COMPONENT24, width, height)) {
			ody_ds_free_packed(ctx, orb);
			return GL_FALSE;
		}
	}
	free(orb->base.Buffer);
	orb->base.Buffer = calloc((size_t)width * height, 4);
	orb->base.RowStride = width * 4;
	orb->kind = ODY_RB_PACKED;
	orb->fbo = false;
	orb->host_valid = false;
	rb->Format = MESA_FORMAT_S8_UINT_Z24_UNORM;
	rb->_BaseFormat = GL_DEPTH_STENCIL;
	rb->InternalFormat = internalFormat;
	rb->Width = width;
	rb->Height = height;
	return orb->base.Buffer != NULL;
}

void ody_ds_free_packed(struct gl_context *ctx, struct ody_renderbuffer *orb)
{
	unsigned c;

	for (c = 0; c < 2; c++) {
		if (orb->comp[c])
			ody_ds_delete(ctx, &orb->comp[c]->base.Base);
		orb->comp[c] = NULL;
	}
}

/* glRenderbufferStorage of a depth or stencil format: host copy, board words once paired */
GLboolean ody_ds_alloc(struct ody_renderbuffer *orb, enum ody_rb_kind kind, GLenum internalFormat,
		       GLuint width, GLuint height)
{
	struct gl_renderbuffer *rb = &orb->base.Base;

	ody_bo_reference(&orb->stage, NULL);
	ody_bo_reference(&orb->bo, NULL);
	free(orb->base.Buffer);
	free(orb->orig);
	orb->base.Buffer = NULL;
	orb->orig = NULL;
	orb->kind = kind;
	orb->fbo = false;
	orb->zkey_set = false;
	orb->host_valid = orb->host_dirty = false;
	if (kind == ODY_RB_DEPTH) {
		rb->Format = MESA_FORMAT_Z24_UNORM_X8_UINT;
		rb->_BaseFormat = GL_DEPTH_COMPONENT;
	} else {
		rb->Format = MESA_FORMAT_S_UINT8;
		rb->_BaseFormat = GL_STENCIL_INDEX;
	}
	rb->InternalFormat = internalFormat;
	rb->Width = width;
	rb->Height = height;
	return ody_ds_host(orb);
}

static GLboolean ody_ds_storage(struct gl_context *ctx, struct gl_renderbuffer *rb,
				GLenum internalFormat, GLuint width, GLuint height)
{
	struct ody_renderbuffer *orb = ody_renderbuffer(rb);

	(void)ctx;
	(void)internalFormat;
	if (rb->Width == width && rb->Height == height && orb->base.Buffer)
		return GL_TRUE;
	free(orb->base.Buffer);
	free(orb->orig);
	orb->base.Buffer = NULL;
	orb->orig = NULL;
	orb->host_valid = orb->host_dirty = false;
	rb->Width = width;
	rb->Height = height;
	return ody_ds_host(orb);
}

static void ody_ds_delete(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
	struct ody_renderbuffer *orb = ody_renderbuffer(rb);

	(void)ctx;
	ody_bo_reference(&orb->stage, NULL);
	ody_bo_reference(&orb->bo, NULL);
	free(orb->base.Buffer);
	free(orb->orig);
	orb->base.Buffer = NULL;
	_mesa_delete_renderbuffer(ctx, rb);
}

/* depth or stencil buffer of a window, the board's main pixel where transfers exist */
struct ody_renderbuffer *ody_create_ds_renderbuffer(enum ody_rb_kind kind)
{
	struct ody_renderbuffer *orb = calloc(1, sizeof(*orb));
	struct gl_renderbuffer *rb;

	if (!orb)
		return NULL;
	rb = &orb->base.Base;
	_mesa_init_renderbuffer(rb, 0);
	rb->ClassID = ODY_RB_CLASS;
	orb->kind = kind;
	if (kind == ODY_RB_DEPTH) {
		rb->Format = MESA_FORMAT_Z24_UNORM_X8_UINT;
		rb->_BaseFormat = GL_DEPTH_COMPONENT;
		rb->InternalFormat = GL_DEPTH_COMPONENT24;
	} else {
		rb->Format = MESA_FORMAT_S_UINT8;
		rb->_BaseFormat = GL_STENCIL_INDEX;
		rb->InternalFormat = GL_STENCIL_INDEX8;
	}
	rb->AllocStorage = ody_ds_storage;
	rb->Delete = ody_ds_delete;
	return orb;
}

/* the board depth or stencil buffer of a window framebuffer, NULL: none */
static struct ody_renderbuffer *ody_fb_ds(const struct ody_context *octx,
					  struct gl_framebuffer *fb, gl_buffer_index i)
{
	struct gl_renderbuffer *rb = fb ? fb->Attachment[i].Renderbuffer : NULL;

	return rb && rb->ClassID == ODY_RB_CLASS && ody_rb_ds_board(octx, ody_renderbuffer(rb)) ?
	       ody_ds_part(ody_renderbuffer(rb), i) : NULL;
}

/*
 * Stencil words by PIO as libGLcore below 256 pixels (3D 12k items 2, 8,
 * T): strips of up to 48 columns from the left edge, each a pixel
 * rectangle of colour 0 and one row word without data, then the rows from
 * the bottom: the full 16-word 0x14010 packets and the remainder of r
 * words behind a row word with the count in bits 23..20; r 15 (not
 * encodable) as 8 words before and 7 after the full packets.  End and a
 * sync per strip.  Traced widths up to 128, heights up to 64.
 */
#define ODY_DS_PIO_STRIP 48

static bool ody_ds_pio_shape(GLsizei w, GLsizei h)
{
	return w > 0 && h > 0 && w <= 128 && h <= 64;
}

/* words of one row of a strip */
static unsigned ody_ds_pio_row_dw(GLsizei sw)
{
	const unsigned r = sw % 16;

	return sw / 16 * 17 + (r == 15 ? 2 * 4 + 15 : r ? 4 + r : 0);
}

static unsigned ody_ds_pio_dw(GLsizei w, GLsizei h)
{
	unsigned dw = 16;
	GLsizei sw;

	for (; w > 0; w -= sw) {
		sw = MIN2(w, ODY_DS_PIO_STRIP);
		dw += 24 + h * ody_ds_pio_row_dw(sw);
	}
	return dw;
}

/* n (1..14 or 16) words: a part row of n under 16 leads with its row word */
static void ody_ds_pio_words(struct ody_context *octx, const uint32_t *w, GLint n)
{
	GLint k;

	if (n < 16) {
		ody_out(octx, ODY_R_ROW);
		ody_out(octx, 0x0f011080 | (uint32_t)n << 20);
		ody_out(octx, ODY_ROW_START);
	}
	ody_out(octx, 0x00014010 | (uint32_t)(n == 16 ? 15 : n) << 10);
	for (k = 0; k < n; k++)
		ody_out(octx, w[k]);
}

static void ody_ds_draw_pio(struct ody_context *octx, struct ody_renderbuffer *orb,
			    const uint32_t *words, GLint x, GLint y, GLsizei w, GLsizei h)
{
	const GLint top = ody_ds_flip(orb) - y - h;
	GLint c, r, i, k, sw;

	ody_cmd_space(octx, ody_ds_pio_dw(w, h));
	for (c = 0; c < w; c += sw) {
		sw = MIN2(w - c, ODY_DS_PIO_STRIP);
		ody_prim_begin(octx, ODY_PRIM_RECT);
		ody_out(octx, ODY_PIXEL_RECT);
		for (i = 0; i < 4; i++)
			ody_out(octx, 0);
		ody_outf(octx, (float)(x + c));
		ody_outf(octx, (float)(top + h));
		ody_outf(octx, 0.0f);
		ody_outf(octx, (float)(x + c + sw));
		ody_outf(octx, (float)top);
		ody_outf(octx, 0.0f);
		ody_out(octx, ODY_VERTEX2I_RP);
		ody_outf(octx, 0.0f);
		ody_outf(octx, 0.0f);
		ody_out(octx, ODY_R_ROW);
		ody_out(octx, 0x0f001080);
		ody_out(octx, ODY_ROW_START);
		for (r = 0; r < h; r++) {
			const uint32_t *row = words + (size_t)r * w + c;
			const GLint rem = sw % 16;

			i = 0;
			if (rem == 15) {
				ody_ds_pio_words(octx, row, 8);
				i = 8;
			}
			for (k = 0; k < sw / 16; k++, i += 16)
				ody_ds_pio_words(octx, row + i, 16);
			if (rem)
				ody_ds_pio_words(octx, row + i, sw - i);
		}
		ody_prim_end(octx);
		ody_emit_sync(octx);
	}
	ody_emit_pixel_end_pio(octx);
	ody_cmd_flush(octx);
}

/*
 * The values of a w x h rectangle at x, y as EyeZ24 / index << 16 words
 * through the pixel path: depth through the depth test, stencil with only
 * its write mask, scissored to the transfer rectangle (3D 12k, T).  false:
 * the board refused the transfer.
 */
static bool ody_ds_draw_values(struct ody_context *octx, struct ody_renderbuffer *orb,
			       struct ody_bo *words, GLint x, GLint y, GLsizei w, GLsizei h)
{
	uint32_t enables, masks;

	ody_sync_framebuffer(octx, octx->ctx.DrawBuffer, false);
	ody_validate(&octx->ctx);
	if (orb->kind == ODY_RB_DEPTH) {
		enables = ody_pixel_enables(octx->hw.enables);
		masks = octx->hw.masks & (1u << 24);
	} else {
		enables = ody_pixel_enables(0x02002200);
		masks = octx->hw.masks & (0xffu << 12);
	}
	if (orb->kind == ODY_RB_STENCIL) {
		const GLint top = ody_ds_flip(orb) - y - h;
		const uint32_t sc[2] = { ody_scissor_word(x, x + w), ody_scissor_word(top, top + h) };

		/* the state and the rows in one batch: none ends inside the pixel program */
		if (ody_ds_pio_shape(w, h) &&
		    !ody_cmd_fits(octx, ODY_PIX_STATE_DW + 8 + ody_ds_pio_dw(w, h)))
			ody_cmd_flush(octx);
		ody_ds_draw_state(octx, orb, enables, masks, sc);
		if (ody_ds_pio_shape(w, h)) {
			ody_ds_draw_pio(octx, orb, words->map, x, y, w, h);
			ody_ds_invalidate(orb);
			return true;
		}
	} else {
		ody_ds_draw_state(octx, orb, enables, masks, NULL);
	}
	if (ody_ds_draw_words(octx, orb, words, w * 4, x, y, w, h))
		return false;
	ody_ds_invalidate(orb);
	return true;
}

/*
 * DrawPixels DEPTH_COMPONENT (with colour writes off: the colour of these
 * fragments is a board question) and STENCIL_INDEX into a window: unpacked
 * with the GL transfer state, EyeZ24 / index << 16 words through the
 * kernel's descriptors (3.1, 3.2).  false: not handled here.
 */
bool ody_draw_pixels_ds(struct gl_context *ctx, GLint x, GLint y, GLsizei w, GLsizei h,
			GLenum format, GLenum type, const struct gl_pixelstore_attrib *unpack,
			const GLvoid *pixels)
{
	struct ody_context *octx = ody_context(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	struct gl_pixelstore_attrib clip = *unpack;
	struct ody_renderbuffer *orb;
	struct ody_bo *words;
	GLint row, i;
	bool ok = true;

	if (format != GL_DEPTH_COMPONENT && format != GL_STENCIL_INDEX)
		return false;
	orb = ody_fb_ds(octx, fb, format == GL_DEPTH_COMPONENT ? BUFFER_DEPTH : BUFFER_STENCIL);
	if (!orb || octx->fallback || ctx->Pixel.ZoomX != 1.0f || ctx->Pixel.ZoomY != 1.0f ||
	    !ctx->Current.RasterPosValid ||
	    (format == GL_DEPTH_COMPONENT && (ctx->Color.ColorMask || ctx->Texture._EnabledCoordUnits ||
					      ctx->Fog.Enabled)))
		return false;
	if (!_mesa_clip_drawpixels(ctx, &x, &y, &w, &h, &clip))
		return true;
	pixels = _mesa_map_pbo_source(ctx, &clip, pixels);
	if (!pixels)
		return true;
	words = ody_bo_create_system(octx->screen->fd, (uint64_t)w * h * 4);
	if (!words || !ody_bo_map(words)) {
		ody_bo_reference(&words, NULL);
		_mesa_unmap_pbo_source(ctx, &clip);
		return false;
	}
	ody_xform_update(ctx, &octx->xf);
	for (row = 0; row < h && ok; row++) {
		const GLvoid *src = _mesa_image_address2d(&clip, pixels, w, h, format, type, row, 0);
		uint32_t *out = (uint32_t *)((GLubyte *)words->map + (size_t)row * w * 4);

		if (format == GL_DEPTH_COMPONENT) {
			float *z = malloc(w * sizeof(float));

			ok = z != NULL;
			if (!ok)
				break;
			_mesa_unpack_depth_span(ctx, w, GL_FLOAT, z, 1, type, src, &clip);
			for (i = 0; i < w; i++)
				out[i] = ody_eyez24_word(&octx->xf, z[i]);
			free(z);
		} else {
			_mesa_unpack_stencil_span(ctx, w, GL_UNSIGNED_INT, out, type, src, &clip,
						  ctx->_ImageTransferState);
			for (i = 0; i < w; i++)
				out[i] = (out[i] & 0xffff) << 16;
		}
	}
	_mesa_unmap_pbo_source(ctx, &clip);
	ok = ok && ody_ds_draw_values(octx, orb, words, x, y, w, h);
	ody_bo_reference(&words, NULL);
	return ok;
}

/*
 * CopyPixels DEPTH / STENCIL between windows: the source through the host
 * copy (the vendor reads it with MMxfr), the values drawn as EyeZ24 / index
 * words like DrawPixels (p-copy-depth, p-copy-stencil, T).  Depth with
 * colour writes stays with swrast as for DrawPixels.  false: not handled.
 */
bool ody_copy_pixels_ds(struct gl_context *ctx, GLint srcx, GLint srcy, GLsizei w, GLsizei h,
			GLint dstx, GLint dsty, GLenum type)
{
	struct ody_context *octx = ody_context(ctx);
	struct gl_framebuffer *dfb = ctx->DrawBuffer;
	const bool depth = type == GL_DEPTH;
	const gl_buffer_index bi = depth ? BUFFER_DEPTH : BUFFER_STENCIL;
	struct ody_renderbuffer *r = ody_fb_ds(octx, ctx->ReadBuffer, bi);
	struct ody_renderbuffer *t = ody_fb_ds(octx, dfb, bi);
	struct ody_bo *words;
	GLubyte *map, *vals;
	GLint stride, row, i, k;
	bool ok;

	if (!r || !t || octx->fallback || ctx->Pixel.ZoomX != 1.0f || ctx->Pixel.ZoomY != 1.0f ||
	    !ctx->Current.RasterPosValid ||
	    (depth && (ctx->Color.ColorMask || ctx->Texture._EnabledCoordUnits || ctx->Fog.Enabled)))
		return false;
	/* the source inside the read buffer, the destination inside the draw bounds */
	k = MAX2(MAX2(-srcx, dfb->_Xmin - dstx), 0);
	srcx += k;
	dstx += k;
	w -= k;
	k = MAX2(MAX2(-srcy, dfb->_Ymin - dsty), 0);
	srcy += k;
	dsty += k;
	h -= k;
	w = MIN2(MIN2(w, (GLint)r->base.Base.Width - srcx), dfb->_Xmax - dstx);
	h = MIN2(MIN2(h, (GLint)r->base.Base.Height - srcy), dfb->_Ymax - dsty);
	if (w <= 0 || h <= 0)
		return true;
	words = ody_bo_create_system(octx->screen->fd, (uint64_t)w * h * 4);
	vals = malloc((size_t)w * sizeof(float));
	ok = words && vals && ody_bo_map(words);
	if (ok) {
		ody_xform_update(ctx, &octx->xf);
		ody_ds_map(ctx, r, srcx, srcy, w, h, GL_MAP_READ_BIT, &map, &stride);
		ok = map != NULL;
		for (row = 0; ok && row < h; row++) {
			const GLubyte *src = map + (size_t)row * stride;
			uint32_t *out = (uint32_t *)((GLubyte *)words->map + (size_t)row * w * 4);

			if (depth) {
				float *z = (float *)vals;

				_mesa_unpack_float_z_row(r->base.Base.Format, w, src, z);
				if (ctx->Pixel.DepthScale != 1.0f || ctx->Pixel.DepthBias != 0.0f)
					_mesa_scale_and_bias_depth(ctx, w, z);
				for (i = 0; i < w; i++)
					out[i] = ody_eyez24_word(&octx->xf, z[i]);
			} else {
				_mesa_unpack_ubyte_stencil_row(r->base.Base.Format, w, src, vals);
				_mesa_apply_stencil_transfer_ops(ctx, w, vals);
				for (i = 0; i < w; i++)
					out[i] = (uint32_t)vals[i] << 16;
			}
		}
		ody_ds_unmap(ctx, r);
	}
	free(vals);
	ok = ok && ody_ds_draw_values(octx, t, words, dstx, dsty, w, h);
	ody_bo_reference(&words, NULL);
	return ok;
}
