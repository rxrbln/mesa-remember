// SPDX-License-Identifier: MIT
/*
 * SGI VPro (Odyssey) accumulation buffer, 24-bit board path
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * libGLcore's hardware accumulation (texture reference 5, T unless
 * marked): the accumulation buffer is the top-left window area of the
 * ConfigFb extras E3 and E4 (8 bytes per pixel), two window-sized scratch
 * objects SA and SB stage the values.  Every operation is a sequence of
 * passes: one 0x11017 target, the pixel path state with blend, scale/bias
 * and masks, then 0x2031 copies from the bottom-right of the scissor
 * box: 32x32 tiles on Buzz A minor 1, full-height columns at multiples of
 * 64 (later Buzz A) / 128 (Buzz B) on the others (variants reference 4, T).  What the board computes per pass is read from the
 * programmed factors (I); the fixed-point format, saturation, the w2 bits
 * 17/18/20 and whether a self-copy reads its own result are open on
 * hardware (marked HW where code depends on them).
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/macros.h"
#include "main/state.h"

#include "odyssey_context.h"

/* 0x11017 w2 modes (5.2): bits 17, 18, 20 meaning open (HW) */
#define ODY_ACC_P	0x08004850	/* SA/SB, E3/E4 in RETURN combine/scale */
#define ODY_ACC_A	0x08044850	/* E3 accumulating; E3/E4 RETURN steps 1..3, 7 */
#define ODY_ACC_A2	0x08064850	/* E4 accumulating */
#define ODY_ACC_M	0x08104850	/* MULT, SA scale/bias self-copies */

/* blend words 0x10c21 w0: equation << 13 | source factor << 6 | destination factor */
#define ODY_ACC_NONE		0x0000
#define ODY_ACC_KS		0x0a00	/* ADD(K s, 0 d) */
#define ODY_ACC_KS_D		0x0a08	/* ADD(K s, 1 d) */
#define ODY_ACC_KD		0x0028	/* ADD(0 s, K d) */
#define ODY_ACC_SUB_K		0xca28	/* SUB(K s, K d) */
#define ODY_ACC_SUB		0xc208	/* SUB(1 s, 1 d) */
#define ODY_ACC_MAX		0x4208	/* MAX(1 s, 1 d) */
#define ODY_ACC_REVSUB		0xe208	/* REVSUB(1 s, 1 d) */

#define ODY_ACC_SRC_COLOUR	0x30000019	/* read buffer (5.2) */
#define ODY_ACC_DST_COLOUR	0x30000010	/* draw buffer */
#define ODY_ACC_FMT		0x8002504b	/* copy format of E/SA/SB */
#define ODY_ACC_FMT_WB		0x8002500b	/* E3 -> colour buffer */
#define ODY_ACC_DSTF_SA		0xf802204b	/* colour -> SA */
#define ODY_ACC_DSTF_E		0xf802406b	/* SA/E -> E/SA */
#define ODY_ACC_DSTF_RAW	0xf002406b	/* save/restore, one packet */
#define ODY_ACC_DSTF_WB		0xf864204b	/* E3 -> double-buffered window */
#define ODY_ACC_TILE		32

/* a target or source of the passes */
struct ody_acc_buf {
	uint32_t base, pitch;		/* 16-byte units, 16-pixel columns */
};

struct ody_acc_pass {
	const struct ody_acc_buf *dst;
	uint32_t w2;			/* 0x11017 w2 mode */
	const struct ody_acc_buf *src;	/* NULL: the colour buffer */
	uint32_t blend;			/* ODY_ACC_* equation/factors */
	uint32_t k[4];			/* 12-bit blend colour per channel */
	int32_t scale, bias;		/* 0x1203b, 1.0 = 0x1000, all channels */
};

struct ody_acc {
	struct ody_context *octx;
	struct ody_renderbuffer *win;
	struct ody_acc_buf e3, e4, sa, sb, colour;
	int x0, y0, x1, y1;		/* box, window rows from the top, exclusive ends */
	int w, h;			/* window */
	bool read_front, draw_front;
};

static const uint32_t ody_acc_null_clip[] = {
	ODY_R_CLIPCTL, 0, 0,
	ODY_R_CLIPRECTS, 0, 0x00ffffff, 0, 0, 0, 0, 0, 0,
	ODY_R_CLIPBASE, 0, 0,
};

static void ody_acc_words(struct ody_context *octx, const uint32_t *w, unsigned n)
{
	ody_cmd_space(octx, n);
	memcpy(octx->cmd + octx->cmd_count, w, n * sizeof(uint32_t));
	octx->cmd_count += n;
}

/* scale/bias word: trunc(x 4096) as 16-bit two's complement (5.2) */
static int32_t ody_acc_fix(double x)
{
	return (int32_t)(x * 4096.0) & 0xffff;
}

/* 0x10658 0x00120000, three separators, 0x11453 {m, 0, 0, 0, 0}, sync (T) */
static void ody_acc_unit(struct ody_context *octx, uint32_t m)
{
	const uint32_t w[] = {
		ODY_R_UNIT, 0x00120000, ODY_SEP, ODY_SEP, ODY_SEP, ODY_R_PIXMODE, m, 0, 0, 0, 0,
	};

	ody_acc_words(octx, w, ARRAY_SIZE(w));
	ody_emit_sync(octx);
}

/* pixel mode of a pass: 2 when it reads or writes the colour buffer (0x4b0 0x13c11), else 3 */
static uint32_t ody_acc_mode(const struct ody_acc_pass *p)
{
	return !p->src || p->dst == NULL ? 2 : 3;
}

/*
 * Pass prologue as gl-accum traces it, the full state block each pass:
 * unit/pixel mode, 0x4b0, enables, null clip (or the kernel's window
 * clip for the write-back), the target, texture/blend/env/scale-bias
 * state, masks, scissor box, 0x2900812f.
 */
static void ody_acc_prologue(struct ody_acc *a, const struct ody_acc_pass *p, uint32_t masks)
{
	struct ody_context *octx = a->octx;
	struct ody_hw *s = ody_hw_oob(octx);
	const uint32_t m = ody_acc_mode(p);
	unsigned i;

	ody_cmd_space(octx, ODY_PIX_STATE_DW + 32);
	ody_emit_sync_long(octx);
	ody_acc_unit(octx, m);
	s->enables = p->blend ? 0x00020000 : 0;
	s->enables2 = 0x00002400;
	{
		const uint32_t w[] = {
			ODY_R_PIXFMT, m == 2 ? 0x00013c11 : 0x00013c12,
			ODY_R_ENABLES, s->enables, ODY_R_ENABLES2, s->enables2,
		};

		ody_acc_words(octx, w, ARRAY_SIZE(w));
	}
	ody_emit_sync_long(octx);
	if (p->dst) {
		ody_acc_words(octx, ody_acc_null_clip, ARRAY_SIZE(ody_acc_null_clip));
		octx->clip_clobbered = true;
		s->buffer[0] = p->dst->base;
		s->buffer[1] = p->dst->pitch;
		s->buffer[2] = p->w2;
	} else {
		/* write-back into the window: the kernel's clip of a new batch (5.6) */
		ody_cmd_space(octx, 1);
		ody_out(octx, ODY_PRE_BUFFER);
		s->buffer[0] = a->win->bo->board_base;
		s->buffer[1] = a->win->bo->pitch16;
		s->buffer[2] = ody_buffer_mode(octx, a->win) & ~ODY_BUF_PIXEL_PATH;
	}
	s->buffer[3] = 0;
	ody_cmd_space(octx, 5);
	ody_out(octx, ODY_R_BUFFER);
	for (i = 0; i < 4; i++)
		ody_out(octx, s->buffer[i]);
	ody_emit_sync_after(octx);

	memset(s->texsetup, 0, sizeof(s->texsetup));
	s->texsetup[4] = ODY_PIX_COPY;
	s->blend[0] = p->blend;
	s->blend[1] = p->k[0] << 12 | p->k[1];
	s->blend[2] = p->k[2] << 12 | p->k[3];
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
		ody_out(octx, (uint32_t)p->scale);
		ody_out(octx, (uint32_t)p->bias);
	}
	ody_out(octx, ODY_R_38);
	for (i = 0; i < 16; i++)
		ody_out(octx, 0);
	ody_emit_sync(octx);
	ody_cmd_space(octx, 1);
	ody_out(octx, ODY_R_18);
	ody_emit_sync(octx);
	s->masks = masks;
	s->scissor[0] = ody_scissor_word(a->x0, a->x1 - 1);
	s->scissor[1] = ody_scissor_word(a->y0, a->y1 - 1);
	s->polymode = 0xa;
	{
		const uint32_t w[] = {
			ODY_R_MASKS, s->masks, ODY_R_SCISSOR, s->scissor[0], s->scissor[1],
			ODY_R_51, 1, ODY_R_POLYMODE, s->polymode, 0x2900812f, ODY_SEP, ODY_SEP, ODY_SEP,
			ODY_R_PIXMODE, m, 0, 0, 0, 0,
		};

		ody_acc_words(octx, w, ARRAY_SIZE(w));
	}
	ody_emit_sync(octx);
}

/* after the last tile: unit, the current GE section, pixel mode 0 (the token is the kernel's) */
static void ody_acc_epilogue(struct ody_context *octx)
{
	const uint32_t w[] = {
		ODY_R_UNIT, 0x00120000, ODY_GE_CTL(ODY_GE_OP_SECTION, octx->hw.ge.entry[0]),
		ODY_SEP, ODY_SEP, ODY_SEP, ODY_R_PIXMODE, 0, 0, 0, 0, 0,
	};

	ody_acc_words(octx, w, ARRAY_SIZE(w));
	ody_emit_sync(octx);
}

#define ODY_ACC_TILE_DW	(2 + 11 + 3 + 9 + 1 + 4 + 15 + 15)

/*
 * One pass: prologue, then per 32x32 tile (bottom-right first, partial
 * tiles at the left and top) the rectangle and the 0x2031 copy; a full
 * batch ends after a tile and the prologue goes again.
 */
static void ody_acc_pass(struct ody_acc *a, const struct ody_acc_pass *p, uint32_t masks)
{
	struct ody_context *octx = a->octx;
	const struct ody_acc_buf *dst = p->dst ? p->dst : &a->colour;
	const struct ody_acc_buf *src = p->src ? p->src : &a->colour;
	uint32_t w0, w2, w4, w5, w7;
	const bool a1 = ody_buzz_a1(octx->screen);
	const int col = ody_copy_tile(octx->screen);
	int xr, yb;
	bool first = true;

	if (!p->src) {
		/* colour buffer -> SA */
		w0 = ODY_ACC_SRC_COLOUR;
		w2 = 0x80000000 | dst->pitch << 16 | src->pitch;
		w4 = ODY_COPY_SRC_FMT | (a->read_front ? ODY_COPY_FRONT : 0);
		w5 = dst->base;
		w7 = ODY_ACC_DSTF_SA;
	} else if (!p->dst) {
		/* E3 -> draw buffer */
		w0 = src->base;
		w2 = (a->draw_front ? 0x80000000 : 0) | dst->pitch << 16 | ODY_COPY_PITCH_RGBA |
		     src->pitch;
		w4 = ODY_ACC_FMT_WB;
		w5 = ODY_ACC_DST_COLOUR;
		w7 = ODY_ACC_DSTF_WB;
	} else {
		w0 = src->base;
		w2 = 0x80000000 | dst->pitch << 16 | src->pitch;
		w4 = ODY_ACC_FMT;
		w5 = dst->base;
		w7 = ODY_ACC_DSTF_E;
	}
	ody_acc_prologue(a, p, masks);
	for (yb = a->y1; yb > a->y0; yb = a1 ? yb - ODY_ACC_TILE : a->y0) {
		const int yt = a1 ? MAX2(yb - ODY_ACC_TILE, a->y0) : a->y0;
		int xl;

		for (xr = a->x1; xr > a->x0; xr = xl) {
			xl = a1 ? MAX2(xr - ODY_ACC_TILE, a->x0) : MAX2((xr - 1) / col * col, a->x0);
			const uint32_t pos = (uint32_t)yt << 16 | (uint32_t)xl;
			unsigned i;

			if (!first) {
				if (!ody_cmd_fits(octx, ODY_ACC_TILE_DW + 32)) {
					ody_acc_epilogue(octx);
					ody_cmd_flush(octx);
					ody_acc_prologue(a, p, masks);
				} else {
					ody_acc_unit(octx, ody_acc_mode(p));
				}
			}
			first = false;
			ody_cmd_space(octx, ODY_ACC_TILE_DW);
			ody_prim_begin(octx, ODY_PRIM_RECT);
			ody_out(octx, ODY_PIXEL_RECT);
			for (i = 0; i < 4; i++)
				ody_outf(octx, 1.0f);
			ody_outf(octx, (float)xr);
			ody_outf(octx, (float)yb);
			ody_outf(octx, 0.0f);
			ody_outf(octx, (float)xl);
			ody_outf(octx, (float)yt);
			ody_outf(octx, 0.0f);
			ody_out(octx, ODY_VERTEX2I_RP);
			ody_outf(octx, 0.0f);
			ody_outf(octx, 0.0f);
			ody_out(octx, ODY_COPY);
			ody_out(octx, w0);
			ody_out(octx, pos);
			ody_out(octx, w2);
			ody_out(octx, (uint32_t)(yb - yt) << 16 | (uint32_t)(xr - xl));
			ody_out(octx, w4);
			ody_out(octx, w5);
			ody_out(octx, pos);
			ody_out(octx, w7);
			ody_prim_end(octx);
			ody_emit_sync(octx);
			ody_emit_sync_long(octx);
		}
	}
	ody_acc_epilogue(octx);
}

/*
 * Fill of a buffer through the clear-rectangle path (clear step 1, RETURN
 * step 2): depth ALWAYS, the stencil word of the trace, enables 0x19000,
 * colour writes only, Begin 7 and 0x8f80a944 with the value; the tracked
 * depth/stencil words go back after it.
 */
static void ody_acc_fill(struct ody_acc *a, const struct ody_acc_buf *dst, uint32_t w2, float v,
			 int x0, int y0, int x1, int y1, bool scissor_off)
{
	struct ody_context *octx = a->octx;
	struct ody_hw *s = ody_hw_oob(octx);
	unsigned i;

	ody_cmd_space(octx, ODY_PIX_STATE_DW + 32);
	s->scissor[0] = scissor_off ? 0xfff : ody_scissor_word(a->x0, a->x1 - 1);
	s->scissor[1] = scissor_off ? 0xfff : ody_scissor_word(a->y0, a->y1 - 1);
	s->enables = 0x00019000;
	s->enables2 = 0x00002000;
	{
		const uint32_t w[] = {
			ODY_R_SCISSOR, s->scissor[0], s->scissor[1], ODY_R_DEPTHFUNC, 7,
			ODY_R_STENCIL, 0x0e92ff00, ODY_R_POLYMODE, 0xa, ODY_R_ENABLES, s->enables,
			ODY_R_ENABLES2, s->enables2,
		};

		ody_acc_words(octx, w, ARRAY_SIZE(w));
	}
	ody_emit_sync_long(octx);
	ody_acc_words(octx, ody_acc_null_clip, ARRAY_SIZE(ody_acc_null_clip));
	octx->clip_clobbered = true;
	s->buffer[0] = dst->base;
	s->buffer[1] = dst->pitch;
	s->buffer[2] = w2;
	s->buffer[3] = 0;
	ody_cmd_space(octx, 5);
	ody_out(octx, ODY_R_BUFFER);
	for (i = 0; i < 4; i++)
		ody_out(octx, s->buffer[i]);
	ody_emit_sync_after(octx);
	s->masks = 0x00f00000;
	ody_cmd_space(octx, 2 + 3 + 2 + 2 + 2 + 11 + 1);
	ody_out(octx, ODY_R_MASKS);
	ody_out(octx, s->masks);
	ody_out(octx, ODY_R_SCISSOR);
	ody_out(octx, s->scissor[0]);
	ody_out(octx, s->scissor[1]);
	ody_out(octx, ODY_R_51);
	ody_out(octx, 1);
	ody_out(octx, ODY_R_POLYMODE);
	ody_out(octx, 0xa);
	ody_prim_begin(octx, GL_QUADS);
	ody_out(octx, ODY_CLEAR_RECT);
	for (i = 0; i < 4; i++)
		ody_outf(octx, v);
	ody_outf(octx, (float)x0);
	ody_outf(octx, (float)y0);
	ody_outf(octx, 0.0f);
	ody_outf(octx, (float)x1);
	ody_outf(octx, (float)y1);
	ody_outf(octx, 0.0f);
	ody_prim_end(octx);
	ody_emit_sync(octx);
	{
		const uint32_t w[] = {
			ODY_R_POLYMODE, 0xa, ODY_R_DEPTHFUNC, s->depthfunc, ODY_R_STENCIL, s->stencil,
		};

		ody_acc_words(octx, w, ARRAY_SIZE(w));
	}
}

/* RETURN save/restore: one raw copy over the box, outside a primitive (5.2) */
static void ody_acc_raw(struct ody_acc *a, const struct ody_acc_buf *src,
			const struct ody_acc_buf *dst)
{
	struct ody_context *octx = a->octx;
	const uint32_t pos = (uint32_t)a->y0 << 16 | (uint32_t)a->x0;
	const uint32_t w[] = {
		ODY_R_UNIT, 0x00120000, ODY_COPY, src->base, pos,
		0x80000000 | dst->pitch << 16 | src->pitch,
		(uint32_t)(a->y1 - a->y0) << 16 | (uint32_t)(a->x1 - a->x0),
		ODY_ACC_FMT, dst->base, pos, ODY_ACC_DSTF_RAW,
	};

	ody_emit_sync_long(octx);
	ody_acc_words(octx, w, ARRAY_SIZE(w));
}

static void ody_acc_set_k(struct ody_acc_pass *p, uint32_t k)
{
	p->k[0] = p->k[1] = p->k[2] = p->k[3] = k & 0xfff;
}

/* a pass with scale 1, bias 0 */
static struct ody_acc_pass ody_acc_p(const struct ody_acc_buf *dst, uint32_t w2,
				     const struct ody_acc_buf *src, uint32_t blend, uint32_t k)
{
	struct ody_acc_pass p = { dst, w2, src, blend, { 0 }, 0x1000, 0 };

	ody_acc_set_k(&p, k);
	return p;
}

/*
 * Self-copies with scale factors of at most 4 whose product is v, the
 * sign on the last (LOAD step 2, RETURN step 10: 8 -> 4, 2; 100 -> 4, 4,
 * 4, 1.5625; -3.7 -> -3.69995).
 */
static void ody_acc_scale(struct ody_acc *a, const struct ody_acc_buf *b, uint32_t w2, double v)
{
	double r = fabs(v);

	while (r > 4.0) {
		struct ody_acc_pass p = ody_acc_p(b, w2, b, ODY_ACC_NONE, 0);

		p.scale = ody_acc_fix(4.0);
		ody_acc_pass(a, &p, 0x01ffffff);
		r /= 4.0;
	}
	{
		struct ody_acc_pass p = ody_acc_p(b, w2, b, ODY_ACC_NONE, 0);

		p.scale = ody_acc_fix(v < 0 ? -r : r);
		ody_acc_pass(a, &p, 0x01ffffff);
	}
}

/* E3 and E4 the same way: the two halves of a 24-bit value (5.4, I) */
static void ody_acc_both(struct ody_acc *a, struct ody_acc_pass *p)
{
	const uint32_t w2 = p->w2;

	p->dst = &a->e3;
	p->w2 = w2 == ODY_ACC_A2 ? ODY_ACC_A : w2;
	ody_acc_pass(a, p, 0x01ffffff);
	p->dst = &a->e4;
	p->w2 = w2;
	ody_acc_pass(a, p, 0x01ffffff);
}

/* MULT v (hardMult24): mode M self-copies of E3 then E4 */
static void ody_acc_mult(struct ody_acc *a, double v)
{
	if (v == 1.0)
		return;
	if (v >= -1.0 && v < 1.0) {
		struct ody_acc_pass p = ody_acc_p(&a->e3, ODY_ACC_M, &a->e3, ODY_ACC_KD,
						  (uint32_t)(int32_t)(v * 2048.0));

		ody_acc_pass(a, &p, 0x01ffffff);
		p.dst = p.src = &a->e4;
		ody_acc_pass(a, &p, 0x01ffffff);
		return;
	}
	/* |v| > 1: scale self-copies instead of the vendor's repeated K = 7ff passes (5.7, I) */
	ody_acc_scale(a, &a->e3, ODY_ACC_M, v);
	ody_acc_scale(a, &a->e4, ODY_ACC_M, v);
}

/* LOAD (d = 0) / ACCUM (d = 1) of v >= 0 or |v| > 1 (hardLoadAccumulate24) */
static void ody_acc_load_abs(struct ody_acc *a, double v, bool accumulate)
{
	struct ody_acc_pass p = ody_acc_p(&a->sa, ODY_ACC_P, NULL, ODY_ACC_NONE, 0);
	double av = fabs(v);
	uint32_t k;

	p.scale = 0x0800;
	ody_acc_pass(a, &p, 0x01ffffff);
	if (av > 1.0) {
		ody_acc_scale(a, &a->sa, ODY_ACC_M, v);
		k = 0xfff;
	} else {
		k = MIN2((uint32_t)(av * 4096.0), 0xfffu);
		/* 0 < |v| < 2^-12 becomes 2^-12 (S 0x0d957db8) */
		if (!k)
			k = 1;
	}
	p = ody_acc_p(NULL, ODY_ACC_A2, &a->sa, accumulate ? ODY_ACC_KS_D : ODY_ACC_KS, k);
	ody_acc_both(a, &p);
}

static void ody_acc_load(struct ody_acc *a, double v, bool accumulate)
{
	if (v == 0.0) {
		if (!accumulate)
			ody_acc_mult(a, 0.0);
		return;
	}
	if (v < 0.0 && v >= -1.0) {
		if (accumulate)
			ody_acc_mult(a, -1.0);
		ody_acc_load_abs(a, -v, accumulate);
		ody_acc_mult(a, -1.0);
		return;
	}
	ody_acc_load_abs(a, v, accumulate);
}

/*
 * ADD v (hardAdd24): SA <- bias b (scale 0, mode M), then E += K SA.
 * |v| beyond the bias range: n repetitions with v / n each instead of the
 * vendor's replacing bias passes (5.7, I).
 */
static void ody_acc_add(struct ody_acc *a, double v)
{
	const unsigned n = MAX2(1u, (unsigned)ceil(fabs(v) / (2.0 * 7.99878)));
	const double part = v / n;
	unsigned i;

	if (v == 0.0)
		return;
	for (i = 0; i < n; i++) {
		struct ody_acc_pass p = ody_acc_p(&a->sa, ODY_ACC_M, &a->sa, ODY_ACC_NONE, 0);
		const bool small = part > 0.0 && part <= 1.0;

		p.scale = 0;
		p.bias = ody_acc_fix(small ? 0.5 : part / 2.0);
		ody_acc_pass(a, &p, 0x01ffffff);
		p = ody_acc_p(NULL, ODY_ACC_A2, &a->sa, ODY_ACC_KS_D,
			      small ? (uint32_t)(part * 4096.0) : 0xfff);
		ody_acc_both(a, &p);
	}
}

/* glClear of the accumulation buffer (hardClear24) */
static void ody_acc_clear(struct ody_acc *a, const GLfloat *c)
{
	struct ody_acc_pass p = ody_acc_p(NULL, ODY_ACC_A2, &a->sa, ODY_ACC_KS, 0);
	unsigned i;

	ody_acc_fill(a, &a->sa, ODY_ACC_P, 1.0f, 0, 0, a->w, a->h, true);
	for (i = 0; i < 4; i++) {
		const double v = CLAMP(c[i], -1.0f, 1.0f);

		p.k[i] = (uint32_t)CLAMP((int)floor(v * 2048.0), -2048, 2047) & 0xfff;
	}
	ody_acc_both(a, &p);
}

/* RETURN v (hardReturn24) */
static void ody_acc_return(struct ody_acc *a, double v, uint32_t cmask)
{
	struct ody_context *octx = a->octx;
	struct ody_acc_pass p;

	/* RETURN 0 writes zeros, not RETURN 1 (5.7, I): the write-back with scale 0 */
	if (v == 0.0) {
		ody_cmd_flush(octx);
		p = ody_acc_p(NULL, 0, &a->e3, ODY_ACC_NONE, 0);
		p.scale = 0;
		ody_acc_pass(a, &p, 0x010ff000 | cmask << 20);
		return;
	}
	ody_acc_raw(a, &a->e3, &a->sa);
	ody_acc_raw(a, &a->e4, &a->sb);
	p = ody_acc_p(&a->e3, ODY_ACC_A, &a->e4, ODY_ACC_SUB_K, 1);
	ody_acc_pass(a, &p, 0x01ffffff);
	/* the 2^-12 fill kept inside the box (the vendor fills the window, 5.7) */
	ody_acc_fill(a, &a->e4, ODY_ACC_A, 1.0f / 4096.0f, a->x0, a->y0, a->x1, a->y1, false);
	p = ody_acc_p(&a->e4, ODY_ACC_A, &a->e3, ODY_ACC_SUB, 1);
	ody_acc_pass(a, &p, 0x01ffffff);
	p = ody_acc_p(&a->e3, ODY_ACC_P, &a->e4, ODY_ACC_MAX, 1);
	ody_acc_pass(a, &p, 0x01ffffff);
	p = ody_acc_p(&a->e3, ODY_ACC_P, &a->sa, ODY_ACC_KS_D, 1);
	ody_acc_pass(a, &p, 0x01ffffff);
	if (v < 0.0)
		ody_acc_scale(a, &a->e3, ODY_ACC_M, v);
	/* SB -> E4 scale 0 bias 0.5; with the step 5 blend for v >= 0 (T) */
	p = ody_acc_p(&a->e4, ODY_ACC_P, &a->sb, v >= 0.0 ? ODY_ACC_KS_D : ODY_ACC_NONE, 1);
	p.scale = 0;
	p.bias = 0x0800;
	ody_acc_pass(a, &p, 0x01ffffff);
	p = ody_acc_p(&a->e3, ODY_ACC_A, &a->e4, ODY_ACC_KS_D, 1);
	ody_acc_pass(a, &p, 0x01ffffff);
	p = ody_acc_p(&a->e3, ODY_ACC_P, &a->e4, ODY_ACC_REVSUB, 1);
	ody_acc_pass(a, &p, 0x01ffffff);
	p = ody_acc_p(&a->e3, ODY_ACC_P, &a->e3, ODY_ACC_NONE, 0);
	p.scale = 0x2000;
	ody_acc_pass(a, &p, 0x01ffffff);
	if (v > 0.0 && v != 1.0)
		ody_acc_scale(a, &a->e3, ODY_ACC_P, v);
	/* write-back after the kernel re-pushed the window clip, bias 2^-10, colour mask */
	ody_cmd_flush(octx);
	p = ody_acc_p(NULL, 0, &a->e3, ODY_ACC_NONE, 0);
	p.bias = 0x0004;
	ody_acc_pass(a, &p, 0x010ff000 | cmask << 20);
	ody_acc_raw(a, &a->sa, &a->e3);
	ody_acc_raw(a, &a->sb, &a->e4);
}

/* window, extras and scratch of an accumulation; false: not on the board */
static bool ody_acc_setup(struct gl_context *ctx, struct ody_acc *a)
{
	struct ody_context *octx = ody_context(ctx);
	const struct ody_screen *os = octx->screen;
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	struct ody_renderbuffer *front;

	if (!fb || fb->Visual.accumRedBits != 24 || os->extra_code < 1 || ctx->ReadBuffer != fb)
		return false;
	ody_prepare_render(octx);
	if (ctx->NewState)
		_mesa_update_state(ctx);
	ody_update_fallbacks(ctx);
	front = fb->Attachment[BUFFER_FRONT_LEFT].Renderbuffer ?
		ody_renderbuffer(fb->Attachment[BUFFER_FRONT_LEFT].Renderbuffer) : NULL;
	/* traced for double-buffered windows of the 32 byte layer */
	if (!front || !ody_rb_window(front) || !front->double_buffered || os->main_depth != 32 ||
	    (octx->fallback & ODY_FALLBACK_NO_BOARD))
		return false;
	memset(a, 0, sizeof(*a));
	a->octx = octx;
	a->win = front;
	a->w = fb->Width;
	a->h = fb->Height;
	/* scratch objects of the window size, again after a resize (initScratchBufAccum) */
	/* a refused allocation (board memory full after eviction): host accumulation, retried */
	if (!front->accum_sa || !front->accum_sb || front->accum_w != fb->Width ||
	    front->accum_h != fb->Height) {
		ody_cmd_flush(octx);
		ody_bo_reference(&front->accum_sa, NULL);
		ody_bo_reference(&front->accum_sb, NULL);
		front->accum_sa = ody_board_alloc(octx, ODYSSEY_GEM_TYPE_COLOR, fb->Width,
						  fb->Height, 8, 0);
		front->accum_sb = front->accum_sa ?
				  ody_board_alloc(octx, ODYSSEY_GEM_TYPE_COLOR, fb->Width,
						  fb->Height, 8, 0) : NULL;
		front->accum_w = fb->Width;
		front->accum_h = fb->Height;
	}
	if (!front->accum_sa || !front->accum_sb)
		return false;
	a->e3 = (struct ody_acc_buf){ os->extra_base[0], os->extra_pitch16[0] };
	a->e4 = (struct ody_acc_buf){ os->extra_base[1], os->extra_pitch16[1] };
	a->sa = (struct ody_acc_buf){ front->accum_sa->board_base, front->accum_sa->pitch16 };
	a->sb = (struct ody_acc_buf){ front->accum_sb->board_base, front->accum_sb->pitch16 };
	a->colour = (struct ody_acc_buf){ front->bo->board_base, front->bo->pitch16 };
	/* the scissor box, rows from the top (5.6) */
	a->x0 = fb->_Xmin;
	a->x1 = fb->_Xmax;
	a->y0 = (int)fb->Height - fb->_Ymax;
	a->y1 = (int)fb->Height - fb->_Ymin;
	/*
	 * stereo (3D 12): LOAD reads front/back under the current select, the
	 * write-back of RETURN under the draw buffer's eyes; the accumulation
	 * buffer is not per eye.  The select stays the draw buffer's here.
	 */
	a->read_front = fb->_ColorReadBuffer &&
			(ody_renderbuffer(fb->_ColorReadBuffer)->logical & ODY_BUF_FRONT);
	a->draw_front = (octx->draw_buffers & ODY_BUF_FRONT) && !(octx->draw_buffers & ODY_BUF_BACK);

	ody_sync_framebuffer(octx, fb, true);
	ody_prim_end(octx);
	ody_cmd_select(octx, front->bo->handle, front->bo->handle,
		       octx->draw_buffers ? octx->draw_buffers : ODYSSEY_BUF_BACK_LEFT);
	ody_validate(ctx);
	ody_cmd_use_bo(octx, front->accum_sa);
	ody_cmd_use_bo(octx, front->accum_sb);
	return true;
}

/* the application's state comes back with the next validation (5.6) */
static void ody_acc_done(struct ody_acc *a)
{
	static const uint32_t ident[] = {
		ODY_R_3B, 0x1000, 0, 0x1000, 0, 0x1000, 0, 0x1000, 0,
	};
	struct ody_context *octx = a->octx;

	ody_acc_words(octx, ident, ARRAY_SIZE(ident));
	octx->hw_valid = false;
	ody_target_drawn(octx);
}

static GLboolean ody_accum(struct gl_context *ctx, GLenum op, GLfloat value, GLint x, GLint y,
			   GLsizei width, GLsizei height)
{
	struct ody_acc a;

	(void)x;
	(void)y;
	(void)width;
	(void)height;
	ody_mark(ody_context(ctx), "accum 0x%x %g", op, value);
	/* ACCUM 0, ADD 0 and MULT 1 send nothing (gl-accum a-accum-0, a-add-0, a-mult-1, T) */
	if (((op == GL_ACCUM || op == GL_ADD) && value == 0.0f) || (op == GL_MULT && value == 1.0f))
		return GL_TRUE;
	if (!ody_acc_setup(ctx, &a))
		return GL_FALSE;
	if (a.x1 > a.x0 && a.y1 > a.y0) {
		switch (op) {
		case GL_LOAD:
			ody_acc_load(&a, value, false);
			break;
		case GL_ACCUM:
			ody_acc_load(&a, value, true);
			break;
		case GL_MULT:
			ody_acc_mult(&a, value);
			break;
		case GL_ADD:
			ody_acc_add(&a, value);
			break;
		case GL_RETURN:
			ody_acc_return(&a, value, GET_COLORMASK(ctx->Color.ColorMask, 0));
			break;
		default:
			break;
		}
	}
	ody_acc_done(&a);
	return GL_TRUE;
}

/* glClear(GL_ACCUM_BUFFER_BIT) of a 24-bit board accumulation buffer; false: swrast's */
bool ody_accum_clear(struct gl_context *ctx)
{
	struct ody_acc a;

	ody_mark(ody_context(ctx), "accum clear");
	if (!ody_acc_setup(ctx, &a))
		return false;
	if (a.x1 > a.x0 && a.y1 > a.y0)
		ody_acc_clear(&a, ctx->Accum.ClearColor);
	ody_acc_done(&a);
	return true;
}

void ody_init_accum_funcs(struct dd_function_table *functions)
{
	functions->Accum = ody_accum;
}
