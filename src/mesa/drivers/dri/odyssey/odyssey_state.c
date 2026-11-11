// SPDX-License-Identifier: MIT
/*
 * SGI VPro (Odyssey) raster, fragment and geometry engine state
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * The register words of 3D 9 (T) are computed from the GL state and sent
 * when they differ from what the board has; the restore stream of every
 * batch is the complete state in the order of the traced IRIX context
 * restore (3D 8, x-gl-share-gl "gl-pbuffer-make-current", T).
 */
#include <stdio.h>
#include <string.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/framebuffer.h"
#include "main/macros.h"
#include "main/state.h"
#include "main/stencil.h"
#include "main/viewport.h"
#include "math/m_matrix.h"
#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"

#include "odyssey_context.h"
#include "odyssey_ge_overlay.h"

void ody_rst_out(struct ody_context *octx, const uint32_t *w, unsigned n);

/* upper bound of the words ody_validate emits besides texture uploads */


/* unit resets of the context restore (3D 8, T) */
static const uint32_t ge_units[] = {
	0x20008003, 0x21008010, 0x22008000, 0x23008002, 0x2400800a, 0x2500800e, 0x27008000,
	0x28008000,
};
static const uint32_t ge_units_tail[] = {
	0x2e008380, 0x31008000, 0x32008000, 0x33008000, 0x34008000,
};

/* restart after the state (3D 8, T) */
static const uint32_t restart[] = {
	ODY_R_UNIT, 0x00110000, ODY_BEGIN, 0x00000000, ODY_END, 0x00000740, 0x000001eb,
	0x00000f41, 0x00000000, 0x00000000, 0x00000000, ODY_R_ROW, 0x00000000,
	ODY_R_PIXFMT, 0x00000000, 0x34008000,
};
/* the edge-flag word follows from the current flag (ody_serialize_restore) */
static const uint32_t attr_tail[] = {
	0xce80c406, 0x00000000, 0xc580cc0d, 0x00000000, 0x00000000, 0x00000000,
};
static const uint32_t attr_tail_end[] = {
	0x278083ff, 0x280080ff, ODY_R_UNIT, 0x00120000, 0x34008000,
};

/* texture upload clipping: no window rectangles (3D 12, t-base-16, T) */
static const uint32_t clip_none[] = {
	ODY_R_CLIPCTL, 0, 0,
	ODY_R_CLIPRECTS, 0, 0x00ffffff, 0, 0, 0, 0, 0, 0,
	ODY_R_CLIPBASE, 0, 0,
};

static const uint32_t raster_const[] = {
	ODY_R_51, 0x00000001, ODY_R_4C, 0x00000000, ODY_R_3D, 0x00001000, 0x00000000,
	ODY_R_3A, 0, 0, 0, 0,
};
static const uint32_t tex_const[] = {
	ODY_R_3E, 0, 0, 0,
	ODY_R_3B, 0x1000, 0, 0x1000, 0, 0x1000, 0, 0x1000, 0,
};
static const uint32_t tex_1c[] = { ODY_R_TEX1C, 0x00333333, 0x03333aaa, 0x000002aa };
static const uint32_t untex_setup[7] = { 0x08000000, 0, 0, 0, 0x00000082, 0, 0 };

static const uint32_t sync_short[] = { ODY_SYNC_A, ODY_SYNC_A_LONG, ODY_SEP, ODY_SEP };
static const uint32_t sync_long[] = {
	ODY_SYNC_A, ODY_SYNC_A_LONG, ODY_SEP, ODY_SEP, ODY_SYNC_B, ODY_SYNC_A, ODY_SYNC_A_SHORT,
	ODY_SEP, ODY_SEP, ODY_SEP, ODY_SEP, ODY_SYNC_A, ODY_SYNC_A_LONG, ODY_SEP, ODY_SEP,
};
static const uint32_t sync_after[] = {
	ODY_SYNC_A, ODY_SYNC_A_SHORT, ODY_SEP, ODY_SEP, ODY_SEP, ODY_SEP, ODY_SYNC_A,
	ODY_SYNC_A_LONG, ODY_SEP, ODY_SEP,
};

/* defaults of a fresh context (3D 8 restore and 3D 9, T) */
void ody_hw_defaults(struct ody_hw *hw)
{
	static const float ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	unsigned i;

	memset(hw, 0, sizeof(*hw));
	hw->enables = 0x02042200;
	hw->enables2 = 0x00002000;
	hw->stencil = 0x0e00ff00;
	hw->depthfunc = 1;
	hw->logicop = 3;
	hw->polymode = 0xa;
	hw->blend[0] = 0x200;
	hw->masks = 0x01fff000;
	hw->widths[0] = hw->widths[1] = 0x80;
	hw->lstipple[0] = hw->lstipple[1] = 0xffff;
	memset(hw->pstipple, 0xff, sizeof(hw->pstipple));
	hw->texenv[0] = 2;
	memcpy(hw->texsetup, untex_setup, sizeof(untex_setup));
	for (i = 0; i < 16; i++) {
		hw->mv[i] = ody_fui(ident[(i % 4) * 4 + i / 4]);
		hw->norm[i] = i < 12 ? hw->mv[i] : 0;
	}
	ody_ge_basic(false, &hw->ge);
}

uint32_t ody_scissor_word(int lo, int hi)
{
	return ((uint32_t)CLAMP(lo, 0, 0xfff) << 12) | (uint32_t)CLAMP(hi, 0, 0xfff);
}

/* an empty axis is min 1 / max 0 (libGLcore 0xd968a04) */
static void ody_scissor_pair(uint32_t sc[2], int x0, int x1, int y0, int y1)
{
	if (x1 < x0 || y1 < y0)
		x0 = y0 = 1, x1 = y1 = 0;
	sc[0] = ody_scissor_word(x0, x1);
	sc[1] = ody_scissor_word(y0, y1);
}

/* the scissor without the viewport for a clear or pixel rectangle after ody_validate */
void ody_px_scissor(struct ody_context *octx)
{
	struct ody_hw *s = &octx->hw;

	if (s->scissor[0] == octx->px_scissor[0] && s->scissor[1] == octx->px_scissor[1])
		return;
	s = ody_hw_oob(octx);
	s->scissor[0] = octx->px_scissor[0];
	s->scissor[1] = octx->px_scissor[1];
	ody_cmd_space(octx, 3);
	ody_out(octx, ODY_R_SCISSOR);
	ody_out(octx, s->scissor[0]);
	ody_out(octx, s->scissor[1]);
}

static uint32_t ody_blend_src(GLenum f)
{
	switch (f) {
	case GL_ZERO: return 0;
	case GL_ONE: return 8;
	case GL_SRC_ALPHA: return 0x18;
	case GL_ONE_MINUS_SRC_ALPHA: return 0x39;
	case GL_DST_ALPHA: return 0x20;
	case GL_ONE_MINUS_DST_ALPHA: return 0x3a;
	case GL_DST_COLOR: return 0x10;
	case GL_ONE_MINUS_DST_COLOR: return 0x38;
	case GL_SRC_ALPHA_SATURATE: return 0x40;
	case GL_CONSTANT_COLOR: return 0x28;
	case GL_ONE_MINUS_CONSTANT_COLOR: return 0x3b;
	case GL_CONSTANT_ALPHA: return 0x30;
	case GL_ONE_MINUS_CONSTANT_ALPHA: return 0x3c;
	default: return ~0u;
	}
}

static uint32_t ody_blend_dst(GLenum f)
{
	switch (f) {
	case GL_ZERO: return 0;
	case GL_ONE: return 8;
	case GL_SRC_COLOR: return 0x10;
	case GL_ONE_MINUS_SRC_COLOR: return 0x38;
	case GL_SRC_ALPHA: return 0x18;
	case GL_ONE_MINUS_SRC_ALPHA: return 0x39;
	case GL_DST_ALPHA: return 0x20;
	case GL_ONE_MINUS_DST_ALPHA: return 0x3a;
	case GL_CONSTANT_COLOR: return 0x28;
	case GL_ONE_MINUS_CONSTANT_COLOR: return 0x3b;
	case GL_CONSTANT_ALPHA: return 0x30;
	case GL_ONE_MINUS_CONSTANT_ALPHA: return 0x3c;
	default: return ~0u;
	}
}

static uint32_t ody_blend_eq(GLenum e)
{
	switch (e) {
	case GL_FUNC_ADD: return 0;
	case GL_MIN: return 1;
	case GL_MAX: return 2;
	case GL_FUNC_SUBTRACT: return 6;
	case GL_FUNC_REVERSE_SUBTRACT: return 7;
	default: return ~0u;
	}
}

static uint32_t ody_stencil_op(GLenum op)
{
	switch (op) {
	case GL_KEEP: return 0;
	case GL_ZERO: return 1;
	case GL_REPLACE: return 2;
	case GL_INCR: return 3;
	case GL_DECR: return 4;
	case GL_INVERT: return 5;
	default: return ~0u;
	}
}

static void ody_identity_words(uint32_t w[16])
{
	unsigned i;

	for (i = 0; i < 16; i++)
		w[i] = ody_fui(i % 5 ? 0.0f : 1.0f);
}

/* the register words of the GL state; false when it cannot run on the board */
static unsigned ody_polymode_code(GLenum mode)
{
	return mode == GL_POINT ? 0 : mode == GL_LINE ? 1 : 2;
}

/* GL state groups that change only raster and fragment words */
#define ODY_RASTER_STATE	(_NEW_COLOR | _NEW_DEPTH | _NEW_STENCIL | _NEW_POLYGON | \
				 _NEW_POLYGONSTIPPLE | _NEW_LINE)

/* lit separate specular with texturing and a light (no light: as single colour, lights0-sep, T) */
static bool ody_sep_tex(struct gl_context *ctx, const struct ody_hw *n)
{
	return n->textured && ctx->Light.Enabled && ctx->Light._EnabledLights &&
	       ctx->Light.Model.ColorControl == GL_SEPARATE_SPECULAR_COLOR;
}

static void ody_compute(struct gl_context *ctx, struct ody_hw *n)
{
	struct ody_context *octx = ody_context(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	const GLfloat *bc = ctx->Color.BlendColorUnclamped;
	const GLfloat *fc = ctx->Fog.Color;
	struct ody_renderbuffer *rt = octx->target;
	uint32_t e = 0x02002200;
	unsigned i;
	bool blend_ok = true, stencil_ok = true;

	/* buffer word of the drawable (3D 12e, memory reference 2a.1, T) */
	if (rt && rt->bo) {
		n->buffer[0] = rt->bo->board_base;
		n->buffer[1] = rt->bo->pitch16;
		n->buffer[2] = ody_buffer_mode(octx, rt);
		n->buffer[3] = ody_rb_window(rt) ? rt->bo->board_base : 0;
		/* FBO elements: w2 bit 29 clear while depth or stencil is tested (3D 12n item 3) */
		if (rt->fbo && fb && ((ctx->Depth.Test && fb->Visual.depthBits) ||
				      _mesa_stencil_is_enabled(ctx)))
			n->buffer[2] &= ~ODY_BUF_PIXEL_PATH;
	}
	n->height = fb ? ody_target_height(octx, fb) : 0;

	/* enables */
	if (ctx->Point.SmoothFlag)
		e |= 1u << 0;
	if (ctx->Line.SmoothFlag)
		e |= 1u << 1;
	if (ctx->Polygon.SmoothFlag)
		e |= 1u << 2;
	if (ctx->Line.StippleFlag)
		e |= 1u << 3;
	if (ctx->Polygon.StippleFlag)
		e |= 1u << 4;
	/* polygon offset fill / line / point (GE reference 9, T) */
	if (ctx->Polygon.OffsetFill)
		e |= 1u << 7;
	if (ctx->Polygon.OffsetLine)
		e |= 1u << 6;
	if (ctx->Polygon.OffsetPoint)
		e |= 1u << 5;
	if (ctx->Polygon.CullFlag && ctx->Polygon.CullFaceMode != GL_FRONT_AND_BACK)
		e |= 1u << 8;
	/* two-sided lighting on the GE (lightmodel-twoside, disable-light0 / -lighting, T) */
	if (n->ge.lit && n->ge.twoside)
		e |= 1u << 11;
	if (ctx->Light.ShadeModel == GL_FLAT)
		e |= 1u << 12;
	if (ctx->Color.AlphaEnabled)
		e |= 1u << 14;
	if (_mesa_stencil_is_enabled(ctx))
		e |= 1u << 15;
	if (ctx->Depth.Test && fb && fb->Visual.depthBits)
		e |= 1u << 16;
	if (ctx->Color.BlendEnabled & 1 && !ctx->Color.ColorLogicOpEnabled)
		e |= 1u << 17;
	if (ctx->Color.DitherFlag)
		e |= 1u << 18;
	if (ctx->Color.ColorLogicOpEnabled)
		e |= 1u << 20;
	if (ctx->Fog.Enabled)
		e |= 1u << 22;
	/* GL_FRONT culling is GL_BACK culling of the other winding */
	if ((ctx->Polygon.FrontFace == GL_CW) !=
	    (ctx->Polygon.CullFlag && ctx->Polygon.CullFaceMode == GL_FRONT))
		e |= 1u << 23;
	n->enables = e;
	/* texture target select, one-hot bits 5..3: 1D 0x08, 2D 0x10, 3D 0x20 (3D 0x10405, S + T) */
	n->enables2 = 0x00002000;
	if (n->textured) {
		const struct gl_texture_object *t = ctx->Texture.Unit[0]._Current;
		const GLenum target = t ? t->Target : GL_TEXTURE_2D;

		n->enables2 |= 0x400 | (target == GL_TEXTURE_1D ? 0x08 :
					target == GL_TEXTURE_3D ? 0x20 : 0x10);
	}
	/* separate specular + texture: bit 19 and bits 14..13 = 2 (separate-specular-tex, clipl-sepspec, T) */
	if (octx->hw_tcl && ody_sep_tex(ctx, n))
		n->enables2 = (n->enables2 & ~0x2000u) | 0x4000 | 0x80000;
	/* user clip planes on the GE: bits 2..0 (1 plane 4, 2 planes 6, 3 planes 7; l-clip*, T) */
	if (octx->hw_tcl && n->ge.gep)
		n->enables2 |= (0x7u << (3 - n->ge.gep)) & 0x7;

	n->depthfunc = ctx->Depth.Func - GL_NEVER;
	{
		const uint32_t fail = ody_stencil_op(ctx->Stencil.FailFunc[0]);
		const uint32_t zfail = ody_stencil_op(ctx->Stencil.ZFailFunc[0]);
		const uint32_t zpass = ody_stencil_op(ctx->Stencil.ZPassFunc[0]);

		stencil_ok = fail != ~0u && zfail != ~0u && zpass != ~0u;
		if (stencil_ok)
			n->stencil = ((ctx->Stencil.Function[0] - GL_NEVER) << 25) | (fail << 22) |
				     (zfail << 19) | (zpass << 16) |
				     ((ctx->Stencil.ValueMask[0] & 0xff) << 8) |
				     (CLAMP(ctx->Stencil.Ref[0], 0, 0xff));
	}
	n->alpha = ((ctx->Color.AlphaFunc - GL_NEVER) << 12) |
		   (uint32_t)(CLAMP(ctx->Color.AlphaRefUnclamped, 0.0f, 1.0f) * 4095.0f + 0.5f);
	n->logicop = (ctx->Color.LogicOp - GL_CLEAR) & 0xf;
	{
		const uint32_t src = ody_blend_src(ctx->Color.Blend[0].SrcRGB);
		const uint32_t dst = ody_blend_dst(ctx->Color.Blend[0].DstRGB);
		const uint32_t eq = ody_blend_eq(ctx->Color.Blend[0].EquationRGB);

		blend_ok = src != ~0u && dst != ~0u && eq != ~0u &&
			   ctx->Color.Blend[0].SrcRGB == ctx->Color.Blend[0].SrcA &&
			   ctx->Color.Blend[0].DstRGB == ctx->Color.Blend[0].DstA &&
			   ctx->Color.Blend[0].EquationRGB == ctx->Color.Blend[0].EquationA;
		if (blend_ok)
			n->blend[0] = (eq << 13) | (src << 6) | dst;
		n->blend[1] = (ody_c12(bc[0]) << 12) | ody_c12(bc[1]);
		n->blend[2] = (ody_c12(bc[2]) << 12) | ody_c12(bc[3]);
	}
	{
		uint32_t sm = ctx->Stencil.WriteMask[0] & 0xff;

		/* Buzz A minor 1: libGLcore writes a partial stencil mask as the full mask (T) */
		if (ody_buzz_a1(octx->screen) && sm && sm != 0xff)
			sm = 0xff;
		n->masks = (ctx->Color.ColorMask & 0x1 ? 1u << 20 : 0) |
			   (ctx->Color.ColorMask & 0x2 ? 1u << 21 : 0) |
			   (ctx->Color.ColorMask & 0x4 ? 1u << 22 : 0) |
			   (ctx->Color.ColorMask & 0x8 ? 1u << 23 : 0) |
			   (ctx->Depth.Mask ? 1u << 24 : 0) | sm << 12;
	}
	if (fb) {
		/*
		 * inclusive bounds, rows from the top; primitives also clip to the
		 * viewport, clears and pixel rectangles not (3D 9 0x1081d, T)
		 */
		const struct gl_viewport_attrib *vp = &ctx->ViewportArray[0];
		const int H = ody_target_height(octx, fb);
		int x0 = fb->_Xmin, x1 = fb->_Xmax - 1;
		int y0 = H - fb->_Ymax, y1 = H - 1 - fb->_Ymin;

		ody_scissor_pair(octx->px_scissor, x0, x1, y0, y1);
		x0 = MAX2(x0, (int)vp->X);
		x1 = MIN2(x1, (int)(vp->X + vp->Width) - 1);
		y0 = MAX2(y0, H - (int)(vp->Y + vp->Height));
		y1 = MIN2(y1, H - 1 - (int)vp->Y);
		ody_scissor_pair(n->scissor, x0, x1, y0, y1);
	}
	n->polyofs = ody_polygon_offset_word(ctx, &octx->xf);
	/*
	 * front << 2 | back, POINT 0, LINE 1, FILL 2 (GE reference 9, all 9
	 * pairs T); the board splits per face.  Front culling flips the
	 * winding (bit 23), so the faces swap (I)
	 */
	{
		const unsigned f = ody_polymode_code(ctx->Polygon.FrontMode);
		const unsigned b = ody_polymode_code(ctx->Polygon.BackMode);

		n->polymode = ctx->Polygon.CullFlag && ctx->Polygon.CullFaceMode == GL_FRONT ?
			      b << 2 | f : f << 2 | b;
	}
	n->widths[0] = (uint32_t)(CLAMP(ctx->Line.Width, ctx->Const.MinLineWidth,
					ctx->Const.MaxLineWidth) * 128.0f);
	{
		float ps = ctx->Point.SmoothFlag ?
			   CLAMP(ctx->Point.Size, ctx->Const.MinPointSizeAA, ctx->Const.MaxPointSizeAA) :
			   CLAMP(ctx->Point.Size, ctx->Const.MinPointSize, ctx->Const.MaxPointSize);

		/* non-smooth point sizes rounded to integers (3D 9b, T) */
		if (!ctx->Point.SmoothFlag)
			ps = MAX2(1.0f, floorf(ps + 0.5f));
		n->widths[1] = (uint32_t)(ps * 128.0f);
	}
	n->lstipple[0] = n->lstipple[1] = ctx->Line.StipplePattern;
	n->lstipple[2] = ctx->Line.StippleFactor - 1;
	n->pstipple_en = 0;
	for (i = 0; i < 32; i++)
		n->pstipple[i] = ctx->PolygonStipple[i];

	n->fog[0] = (ody_c12(fc[0]) << 12) | ody_c12(fc[1]);
	n->fog[1] = (ody_c12(fc[2]) << 12) | ody_c12(fc[3]);
	ody_fog_words(ctx, &octx->xf, &n->fog[2]);

	/* geometry engine blocks */
	if (octx->hw_tcl) {
		const GLfloat *mv = ctx->ModelviewMatrixStack.Top->m;
		const GLfloat *inv;
		uint32_t scale;

		ody_xform_blocks(&octx->xf, ctx->_ModelProjectMatrix.m, mv,
				 ctx->ProjectionMatrixStack.Top->m, n->comb, n->v1df);
		for (i = 0; i < 16; i++)
			n->mv[i] = ody_fui(mv[(i % 4) * 4 + i / 4]);
		_math_matrix_analyse(ctx->ModelviewMatrixStack.Top);
		inv = ctx->ModelviewMatrixStack.Top->inv;
		scale = ody_ge_normal_scale(ctx);
		/* inverse transpose, row major: GL element (c, r) of the inverse at word 4r + c */
		for (i = 0; i < 16; i++) {
			const float v = inv[i];

			/* ValidateMatrixNorm: a copy for 1.0, else a product (S) */
			n->norm[i] = i >= 12 ? 0 : scale == ody_fui(1.0f) ? ody_fui(v) :
				     ody_fui(v * ody_uif(scale));
		}
	} else {
		octx->sw_unit_z = ody_xform_blocks_sw(&octx->xf, n->comb, n->v1df);
		ody_identity_words(n->mv);
		ody_identity_words(n->norm);
		n->norm[15] = 0;
	}

	ody_fallback(octx, ODY_FALLBACK_BLEND, (ctx->Color.BlendEnabled & 1) && !blend_ok);
	ody_fallback(octx, ODY_FALLBACK_STENCIL, _mesa_stencil_is_enabled(ctx) && !stencil_ok);
}

static void ody_out_n(struct ody_context *octx, const uint32_t *w, unsigned n)
{
	ody_cmd_space(octx, n);
	memcpy(octx->cmd + octx->cmd_count, w, n * sizeof(uint32_t));
	octx->cmd_count += n;
}

static void ody_out_pkt(struct ody_context *octx, uint32_t hdr, const uint32_t *w, unsigned n)
{
	ody_cmd_space(octx, n + 1);
	ody_out(octx, hdr);
	memcpy(octx->cmd + octx->cmd_count, w, n * sizeof(uint32_t));
	octx->cmd_count += n;
}

#define CHANGED(f)	(force || memcmp(&o->f, &n->f, sizeof(n->f)))

/* GE words go to the command stream or the restore stream */
typedef void (*ody_put_fn)(struct ody_context *octx, const uint32_t *w, unsigned n);

void ody_rst_out(struct ody_context *octx, const uint32_t *w, unsigned n);

static void ody_put1(ody_put_fn put, struct ody_context *octx, uint32_t w)
{
	put(octx, &w, 1);
}

static void ody_put_pkt(ody_put_fn put, struct ody_context *octx, uint32_t hdr,
			const uint32_t *w, unsigned n)
{
	put(octx, &hdr, 1);
	put(octx, w, n);
}

/* program list: index word, program address per entry (3D 10a, T) */
static void ody_ge_put_prog(ody_put_fn put, struct ody_context *octx, const struct ody_ge *ge)
{
	unsigned i;

	for (i = 0; i < ge->nprog; i++) {
		ody_put1(put, octx, ODY_GE_CTL(ODY_GE_OP_PROGIDX, i));
		ody_put1(put, octx, ODY_GE_CTL(ODY_GE_OP_PROG, ge->prog[i]));
	}
}

static void ody_ge_put_entries(ody_put_fn put, struct ody_context *octx, const uint16_t *entry)
{
	ody_put1(put, octx, ODY_GE_CTL(ODY_GE_OP_SECTION, entry[0]));
	ody_put1(put, octx, ODY_GE_CTL(ODY_GE_OP_ENTRY2, entry[1]));
	ody_put1(put, octx, ODY_GE_CTL(ODY_GE_OP_ENTRY3, entry[2]));
}

/* texture matrix block (34:14, identity when not set) */
static void ody_ge_put_texmat(ody_put_fn put, struct ody_context *octx, const struct ody_ge *ge)
{
	static const float ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	uint32_t w[16];
	unsigned i;

	for (i = 0; i < 16; i++)
		w[i] = ge->texmat ? ge->texmat_words[i] : ody_fui(ident[i]);
	ody_put1(put, octx, ODY_GE_SELECT(ODY_GE_SEL_TEXMAT));
	ody_put_pkt(put, octx, ODY_GE_MATRIX, w, 16);
	ody_put1(put, octx, ODY_GE_SELECT(ODY_GE_SEL_COMB));
}

/* texgen planes 31:100+4c, clip planes 31:120+4i, then 31:0 (ge reference 3) */
static void ody_ge_put_planes(ody_put_fn put, struct ody_context *octx, const struct ody_ge *ge)
{
	unsigned i;

	for (i = 0; i < 4; i++) {
		if (!(ge->texgen_mask & (1u << i)))
			continue;
		ody_put1(put, octx, ODY_GE_CTL(ODY_GE_OP_VEC, 0x100 + 4 * i));
		ody_put_pkt(put, octx, ODY_GE_PLANE, ge->texgen[i], 4);
	}
	for (i = 0; i < ge->nclip; i++) {
		ody_put1(put, octx, ODY_GE_CTL(ODY_GE_OP_VEC, 0x120 + 4 * i));
		ody_put_pkt(put, octx, ODY_GE_PLANE, ge->clip[i], 4);
	}
	if (ge->texgen_mask || ge->nclip)
		ody_put1(put, octx, ODY_GE_CTL(ODY_GE_OP_VEC, 0));
	/* software clip path: current colour and ScratchIndexf 0 (GE reference 8) */
	if (ge->sclip) {
		static const uint32_t scratch[] = { 0xce80c407, 0 };

		ody_put_pkt(put, octx, ODY_COLOR4F, ge->sclip_colour, 4);
		put(octx, scratch, 2);
	}
}

/*
 * Lighting group (__glOdysseyValidateLighting, ge reference 3): 29:19a
 * 32:18 light-model ambient, per slot the slot block and 29:19a with the
 * diffuse, specular, ambient colours (all 8 slots, disabled ones black, as
 * the first validation of a context), then 29:<first word of the previous
 * triple> 32:0 31:0.  Going unlit, or lighting on again with the slots on
 * the board unchanged, only the ambient part (ge reference 9).
 */
static void ody_ge_put_lighting(ody_put_fn put, struct ody_context *octx, const struct ody_ge *ge,
				uint16_t prev29, bool lights, bool all)
{
	unsigned i, f;

	ody_put1(put, octx, ODY_GE_CTL(ODY_GE_OP_SECTION, ODY_GE_SEC_COLOURS));
	ody_put1(put, octx, ODY_GE_CTL(ODY_GE_OP_COL, 0x18));
	ody_put_pkt(put, octx, ODY_GE_COLOUR, ge->scene, 4);
	for (i = 0; ge->lit && lights && i < ODY_GE_LIGHTS; i++) {
		/*
		 * later validations: only changed slots, the block with a changed
		 * block or colour, the colours when they changed (gl-light
		 * l-light0-ambient, -atten-c2, T)
		 */
		const bool col = all || memcmp(octx->ge_lcol[i], ge->lcol[i], sizeof(ge->lcol[i]));
		const bool blk = col || memcmp(octx->ge_slot[i], ge->slot[i], sizeof(ge->slot[i]));

		if (i < ge->nlights && blk) {
			ody_put1(put, octx, ODY_GE_CTL(ODY_GE_OP_VEC, 16 * i));
			ody_put_pkt(put, octx, ODY_GE_LIGHT, ge->slot[i], 16);
		}
		if (!col)
			continue;
		ody_put1(put, octx, ODY_GE_CTL(ODY_GE_OP_SECTION, ODY_GE_SEC_COLOURS));
		for (f = 0; f < 3; f++) {
			ody_put1(put, octx, ODY_GE_CTL(ODY_GE_OP_COL, 3 * i + (f + 1) % 3));
			ody_put_pkt(put, octx, ODY_GE_COLOUR, ge->lcol[i][f], 4);
		}
	}
	ody_put1(put, octx, ODY_GE_CTL(ODY_GE_OP_SECTION, prev29));
	ody_put1(put, octx, ODY_GE_CTL(ODY_GE_OP_COL, 0));
	ody_put1(put, octx, ODY_GE_CTL(ODY_GE_OP_VEC, 0));
}

/*
 * Material packets in the order of context initialisation (ge reference
 * 5.4): front ambient, diffuse, specular, emission, shininess and the
 * light-model vector, then the back face; changed packets only unless all.
 */
static void ody_put_materials(ody_put_fn put, struct ody_context *octx, const struct ody_mat *n,
			      const struct ody_mat *o, bool all, uint32_t again)
{
	unsigned f, i;

	for (f = 0; f < 2; f++) {
		bool shin;

		for (i = 0; i < 4; i++)
			if (all || again & 1u << (4 * f + i) ||
			    memcmp(n->mat[f][i], o->mat[f][i], sizeof(n->mat[f][i])))
				ody_put_pkt(put, octx, f ? ODY_MAT_BACK(i) : ODY_MAT_FRONT(i),
					    n->mat[f][i], 4);
		shin = all || n->shin[f] != o->shin[f];
		if (shin) {
			ody_put_pkt(put, octx, f ? ODY_SHININESS_BACK : ODY_SHININESS_FRONT,
				    &n->shin[f], 1);
			ody_put_pkt(put, octx, ODY_GE_LMVEC, n->lmvec, 4);
		}
	}
}

/* the eight colour packets, front then back (leaving the software clip path, ge reference 9) */
static void ody_put_mat_colours(ody_put_fn put, struct ody_context *octx, const struct ody_mat *m)
{
	unsigned f, i;

	for (f = 0; f < 2; f++)
		for (i = 0; i < 4; i++)
			ody_put_pkt(put, octx, f ? ODY_MAT_BACK(i) : ODY_MAT_FRONT(i), m->mat[f][i], 4);
}

/*
 * An overlay as __glOdysseySetProgram loads it (0xd9dc468, S; words T):
 * per record 0x27008000 | target, then the six halfwords last first, each
 * 0x40008000 | bits 9..0 | bits 15..10 << 23.
 */
static void ody_ge_put_record(ody_put_fn put, struct ody_context *octx, unsigned target,
			      const uint16_t rec[6])
{
	uint32_t w[7];
	unsigned h;

	w[0] = ODY_GE_CTL(0x27, target);
	for (h = 0; h < 6; h++) {
		const uint16_t v = rec[5 - h];

		w[1 + h] = 0x40008000 | (v & 0x3ff) | ((uint32_t)(v >> 10) << 23);
	}
	put(octx, w, 7);
}

static const uint16_t (*const ody_ge_overlays[])[6] = {
	[ODY_GE_OV_POS1] = ody_ge_overlay_pos1,
	[ODY_GE_OV_POS1_NRM] = ody_ge_overlay_pos1_nrm,
	[ODY_GE_OV_POS2] = ody_ge_overlay_pos2,
	[ODY_GE_OV_SEPSPEC_TEX] = ody_ge_overlay_sepspec_tex,
	[ODY_GE_OV_POS2_NRM] = ody_ge_overlay_pos2_nrm,
	[ODY_GE_OV_POS1_LV] = ody_ge_overlay_pos1_lv,
	[ODY_GE_OV_POS1_NRM_LV] = ody_ge_overlay_pos1_nrm_lv,
	[ODY_GE_OV_SEPSPEC_CLIP] = ody_ge_overlay_sepspec_clip,
};

static void ody_ge_put_overlay(ody_put_fn put, struct ody_context *octx, unsigned id)
{
	unsigned r;

	for (r = 0; r < ODY_GE_OVERLAY_LEN; r++)
		ody_ge_put_record(put, octx, ODY_GE_OVERLAY_BASE + r, ody_ge_overlays[id][r]);
}

/* stub id -> target, patched record, own record (indices into ody_ge_stub_rec) */
static const struct { uint16_t target; uint8_t patch, own; } ody_ge_stubs[] = {
	[0] = { 0x462, 0, 0 },
	[ODY_GE_STUB_FA] = { 0x0fa, 1, 2 },
	[ODY_GE_STUB_5D4] = { 0x5d4, 3, 4 },
	[ODY_GE_STUB_6FF] = { 0x6ff, 5, 6 },
	[ODY_GE_STUB_64B] = { 0x64b, 8, 7 },
	[ODY_GE_STUB_759] = { 0x759, 11, 9 },
	[ODY_GE_STUB_682] = { 0x682, 12, 13 },
	[ODY_GE_STUB_6B7] = { 0x6b7, 14, 15 },
	[ODY_GE_STUB_605] = { 0x605, 16, 17 },
	[ODY_GE_STUB_755] = { 0x755, 18, 19 },
};

/*
 * Own record of a stub target: 0x759 and 0x755 lie in the overlay area,
 * their own record is the resident overlay's (2299 in the 2-positional one).
 * libGLcore restores record 1881 there also with that overlay resident;
 * not copied (GE reference 6, I).
 */
static const uint16_t *ody_ge_stub_own(const struct ody_context *octx, unsigned id)
{
	if (id == ODY_GE_STUB_759 && octx->overlay_loaded == ODY_GE_OV_POS2)
		return ody_ge_stub_rec[10];
	/* 0x755: the resident overlay's record, the boot image holds the 1-positional one */
	if (id == ODY_GE_STUB_755 && octx->overlay_loaded)
		return ody_ge_overlays[octx->overlay_loaded][0x755 - ODY_GE_OVERLAY_BASE];
	return ody_ge_stub_rec[ody_ge_stubs[id].own];
}

/*
 * SetProgram block (ge reference 3, 6): undo the previous stub patch (its
 * own record) or 0x462, the overlay when the cache differs, the patch of
 * this state or 0x462, 29:203, the 0x33 pair around 0x90808800 {0, 0}.
 * prev < 0: unknown (restore stream, new context): every patchable stub
 * gets its own record.  The restore stream has 0x33 before 0x29008203.
 */
static void ody_ge_put_trailer(ody_put_fn put, struct ody_context *octx, const struct ody_ge *ge,
			       const uint8_t *sel33, int prev, bool overlay, bool restore)
{
	static const uint32_t zero2[2] = { 0, 0 };
	unsigned i;

	/* unknown board: every stub's own record; 0x759 from the boot image, an overlay follows */
	if (prev < 0) {
		for (i = ODY_GE_STUB_FA; i <= ODY_GE_STUB_LAST; i++)
			ody_ge_put_record(put, octx, ody_ge_stubs[i].target,
					  ody_ge_stub_rec[ody_ge_stubs[i].own]);
	} else {
		ody_ge_put_record(put, octx, ody_ge_stubs[prev].target,
				  ody_ge_stub_own(octx, prev));
	}
	if (overlay)
		ody_ge_put_overlay(put, octx, ge->overlay);
	ody_ge_put_record(put, octx, ody_ge_stubs[ge->patch].target,
			  ody_ge_stub_rec[ody_ge_stubs[ge->patch].patch]);
	if (restore) {
		ody_put1(put, octx, ODY_GE_CTL(ODY_GE_OP_33, sel33[0]));
		ody_put1(put, octx, ODY_GE_CTL(ODY_GE_OP_SECTION, ODY_GE_SEC_203));
	} else {
		ody_put1(put, octx, ODY_GE_CTL(ODY_GE_OP_SECTION, ODY_GE_SEC_203));
		ody_put1(put, octx, ODY_GE_CTL(ODY_GE_OP_33, sel33[0]));
	}
	ody_put_pkt(put, octx, ODY_GE_33DATA, zero2, 2);
	ody_put1(put, octx, ODY_GE_CTL(ODY_GE_OP_33, sel33[1]));
}

static void ody_put_cmd(struct ody_context *octx, const uint32_t *w, unsigned n)
{
	ody_out_n(octx, w, n);
}

/*
 * SetProgram block of the software clip path around a host-generated
 * vertex (GE reference 8, T): the stub's own record, its patch, 29:203,
 * the 0x33 words and triple of the second list half, or of the first
 * back.  The second half is the first again (33:(n + L), 33:(m + L)) or,
 * with separate specular, a general list with its own triple (clipl-sepspec).
 */
void ody_ge_setprogram(struct ody_context *octx, bool second)
{
	const struct ody_ge *ge = &octx->hw.ge;

	ody_ge_put_trailer(ody_put_cmd, octx, ge, second ? ge->sel33_2 : ge->sel33, ge->patch,
			   false, false);
	ody_ge_put_entries(ody_put_cmd, octx, second ? ge->entry2 : ge->entry);
}

/* the GE state apart from the eye-linear texgen planes (re-sent per modelview, 5.6) */
static bool ody_ge_same_but_planes(const struct ody_ge *a, const struct ody_ge *b)
{
	struct ody_ge x = *a;

	memcpy(x.texgen, b->texgen, sizeof(x.texgen));
	return !memcmp(&x, b, sizeof(x));
}

/*
 * Leaving the software clip path (GE reference 8, T: clip4, clip4-lit,
 * clipl-* draw-off): after the program list the real material, then
 * Color4f, ScratchIndexf 0, Normal3f, TexCoord4f and the edge-flag word
 * with the current values
 */
static void ody_ge_put_leave(struct ody_context *octx, const struct ody_hw *n)
{
	static const uint32_t scratch[2] = { 0xce80c407, 0 };
	const GLfloat *nrm = octx->ctx.Current.Attrib[VERT_ATTRIB_NORMAL];
	const GLfloat *tc = octx->ctx.Current.Attrib[VERT_ATTRIB_TEX0];
	uint32_t w[4];
	unsigned k;

	ody_put_mat_colours(ody_put_cmd, octx, &n->mat);
	ody_out_pkt(octx, ODY_COLOR4F, n->mat.colour, 4);
	ody_out_n(octx, scratch, 2);
	for (k = 0; k < 3; k++)
		w[k] = ody_fui(nrm[k]);
	ody_out_pkt(octx, ODY_NORMAL3F, w, 3);
	for (k = 0; k < 4; k++)
		w[k] = ody_fui(tc[k]);
	ody_out_pkt(octx, ODY_TEXCOORD4F, w, 4);
	octx->edgeflag = octx->ctx.Current.Attrib[VERT_ATTRIB_EDGEFLAG][0] != 0.0f;
	ody_cmd_space(octx, 1);
	ody_out(octx, ODY_EDGEFLAG(octx->edgeflag));
}

/*
 * Geometry engine words of a validation in the order of ge reference 3:
 * program list, changed matrices (texture matrix last), planes, lighting,
 * SetProgram block and triple.  A modelview change with texgen re-sends
 * the eye planes only.
 */
static void ody_emit_ge(struct ody_context *octx, const struct ody_hw *o, const struct ody_hw *n,
			bool full, bool mv, bool force, bool leave, bool setprog)
{
	const struct ody_ge *ge = &n->ge;
	const bool planes_only = !force && full && ody_ge_same_but_planes(&o->ge, ge);

	if (planes_only)
		full = false;
	if (full)
		ody_ge_put_prog(ody_put_cmd, octx, ge);
	if (leave)
		ody_ge_put_leave(octx, n);
	/* changed matrices only (ge reference 3; gl-light: none at a lighting change, T) */
	if (force || memcmp(o->comb, n->comb, sizeof(n->comb)) ||
	    memcmp(o->v1df, n->v1df, sizeof(n->v1df))) {
		ody_cmd_space(octx, 1);
		ody_out(octx, ODY_GE_SELECT(ODY_GE_SEL_COMB));
		ody_out_pkt(octx, ODY_GE_MATRIX, n->comb, 16);
		ody_cmd_space(octx, 1);
		ody_out(octx, ODY_GE_SELECT(ODY_GE_SEL_1DF));
		ody_out_pkt(octx, ODY_GE_VEC1DF, n->v1df, 4);
		ody_cmd_space(octx, 1);
		ody_out(octx, ODY_GE_SELECT(ODY_GE_SEL_COMB));
	}
	if (mv) {
		ody_cmd_space(octx, 1);
		ody_out(octx, ODY_GE_SELECT(ODY_GE_SEL_MV));
		ody_out_pkt(octx, ODY_GE_MATRIX, n->mv, 16);
		ody_cmd_space(octx, 2);
		ody_out(octx, ODY_GE_SELECT(ODY_GE_SEL_COMB));
		ody_out(octx, ODY_GE_SELECT(ODY_GE_SEL_NORM));
		ody_out_pkt(octx, ODY_GE_MATRIX, n->norm, 16);
		ody_cmd_space(octx, 1);
		ody_out(octx, ODY_GE_SELECT(ODY_GE_SEL_COMB));
	}
	if (full && n->textured)
		ody_ge_put_texmat(ody_put_cmd, octx, ge);
	if (full || planes_only)
		ody_ge_put_planes(ody_put_cmd, octx, ge);
	/*
	 * the lighting group only when lighting, a light or the light model
	 * changed (T, 259 cases: off/on of LIGHTING, LOCAL_VIEWER, TWO_SIDE,
	 * COLOR_CONTROL send it; clip planes, texgen, COLOR_MATERIAL,
	 * NORMALIZE, RESCALE_NORMAL, depth range, polygon mode do not)
	 */
	const bool lights = ge->lit &&
		(force || !octx->ge_lights_valid ||
		 memcmp(octx->ge_slot, ge->slot, sizeof(ge->slot)) ||
		 memcmp(octx->ge_lcol, ge->lcol, sizeof(ge->lcol)));

	if (full && (force || ge->lit != o->ge.lit ||
		     (ge->lit && (lights || ge->twoside != o->ge.twoside || ge->lv != o->ge.lv ||
				  ge->sep != o->ge.sep ||
				  memcmp(ge->scene, o->ge.scene, sizeof(ge->scene)))))) {
		ody_ge_put_lighting(ody_put_cmd, octx, ge, force ? ge->entry[0] : o->ge.entry[0],
				    lights, force || !octx->ge_lights_valid);
		if (lights) {
			memcpy(octx->ge_slot, ge->slot, sizeof(ge->slot));
			memcpy(octx->ge_lcol, ge->lcol, sizeof(ge->lcol));
			octx->ge_lights_valid = true;
		}
	}
	/* the SetProgram block (ge reference 3, 3a) */
	if (setprog) {
		const bool overlay = ge->overlay && (force || octx->overlay_loaded != ge->overlay);

		ody_ge_put_trailer(ody_put_cmd, octx, ge, ge->sel33, force ? -1 : o->ge.patch, overlay,
				   false);
		ody_ge_put_entries(ody_put_cmd, octx, ge->entry);
		if (ge->overlay)
			octx->overlay_loaded = ge->overlay;
	}
}

/*
 * Material and colour material words, at their change as libGLcore writes
 * them at glMaterial / glColorMaterial time (ge reference 5.4, 7): changed
 * material packets with shininess and light-model vector, a SetProgram
 * block of the current program after a shininess change; 0x35 mask and
 * the current colour re-sent.
 */
static void ody_emit_materials(struct ody_context *octx, const struct ody_hw *o,
			       const struct ody_hw *n, bool force)
{
	/* attributes the GE tracked from vertex colours hold the last colour, not the shadow (ge reference 7) */
	const uint32_t again = o->mat.colormat & ~n->mat.colormat;

	if (force || again || memcmp(n->mat.mat, o->mat.mat, sizeof(n->mat.mat)) ||
	    memcmp(n->mat.shin, o->mat.shin, sizeof(n->mat.shin))) {
		ody_put_materials(ody_put_cmd, octx, &n->mat, &o->mat, force, again);
		if (!force && memcmp(n->mat.shin, o->mat.shin, sizeof(n->mat.shin)) &&
		    o->ge.nprog) {
			ody_ge_put_trailer(ody_put_cmd, octx, &o->ge, o->ge.sel33, o->ge.patch, false,
					   false);
			ody_ge_put_entries(ody_put_cmd, octx, o->ge.entry);
		}
	}
	if (force || n->mat.colormat != o->mat.colormat) {
		ody_cmd_space(octx, 6);
		ody_out(octx, ODY_GE_CTL(ODY_GE_OP_COLMAT, n->mat.colormat));
		ody_out_pkt(octx, ODY_COLOR4F, n->mat.colour, 4);
	}
}

static void ody_emit_buffer(struct ody_context *octx, const struct ody_hw *n)
{
	ody_emit_sync_long(octx);
	ody_cmd_space(octx, 1);
	ody_out(octx, ODY_PRE_BUFFER);
	ody_out_pkt(octx, ODY_R_BUFFER, n->buffer, 4);
	ody_emit_sync_after(octx);
}

static void ody_emit_tex(struct ody_context *octx, const struct ody_hw *o, const struct ody_hw *n,
			 bool tables, unsigned levels, bool force)
{
	unsigned i;

	ody_out_pkt(octx, ODY_R_TEXSETUP, n->texsetup, 7);
	if (!n->textured)
		return;
	ody_out_pkt(octx, ODY_R_TEX13, n->tex13, 4);
	if (tables) {
		for (i = 0; i < 16; i++) {
			uint32_t lut[16];
			unsigned j;

			/* constant in every trace: i << 17 below 128, 0x00fff000 above */
			for (j = 0; j < 16; j++)
				lut[j] = 16 * i + j < 128 ? (16 * i + j) << 17 : 0x00fff000;
			ody_out_pkt(octx, ODY_R_TEXLUT(i), lut, 16);
		}
		ody_out_n(octx, tex_const, ARRAY_SIZE(tex_const));
	}
	/*
	 * all entries as libGLcore (1.2): with only the changed ones a texture
	 * switch samples texels of the texture before (two-pass lightmap scene)
	 */
	ody_cmd_space(octx, 4 * levels);
	{
		uint32_t *w = octx->cmd + octx->cmd_count;

		for (i = 0; i < levels; i++, w += 4) {
			w[0] = ODY_R_TEXLEVEL(i);
			w[1] = n->texlevel[i][0];
			w[2] = n->texlevel[i][1];
			w[3] = n->texlevel[i][2];
		}
		octx->cmd_count += 4 * levels;
	}
	ody_cmd_space(octx, 3);
	ody_out(octx, ODY_R_06);
	ody_out(octx, 0);
	ody_out(octx, ODY_R_18);
	ody_out_n(octx, tex_1c, ARRAY_SIZE(tex_1c));
}

/*
 * The GL state of libGLcore's dirty groups that re-run SetProgram besides
 * the program, matrices and texture (GE reference 3a, S + T): depth range
 * 0x4000; depth func, line width, point size, the enables of depth,
 * stencil and alpha test, blend, logic op and smoothing 0x0800; fog mode,
 * density, start, end 0x1000.  true: changed since the last validation.
 */
static bool ody_sp_key_update(struct gl_context *ctx, struct ody_context *octx)
{
	const struct gl_viewport_attrib *vp = &ctx->ViewportArray[0];
	struct ody_sp_key k;
	bool changed;

	memset(&k, 0, sizeof(k));
	k.near = vp->Near;
	k.far = vp->Far;
	k.depthfunc = ctx->Depth.Func;
	k.linewidth = ctx->Line.Width;
	k.pointsize = ctx->Point.Size;
	k.enables = (ctx->Depth.Test ? 1 : 0) | (_mesa_stencil_is_enabled(ctx) ? 2 : 0) |
		    (ctx->Color.AlphaEnabled ? 4 : 0) | (ctx->Color.BlendEnabled & 1 ? 8 : 0) |
		    (ctx->Color.ColorLogicOpEnabled ? 0x10 : 0) | (ctx->Line.SmoothFlag ? 0x20 : 0) |
		    (ctx->Point.SmoothFlag ? 0x40 : 0) | (ctx->Polygon.SmoothFlag ? 0x80 : 0);
	k.fogmode = ctx->Fog.Mode;
	k.fogdensity = ctx->Fog.Density;
	k.fogstart = ctx->Fog.Start;
	k.fogend = ctx->Fog.End;
	changed = !octx->sp_key_valid || memcmp(&k, &octx->sp_key, sizeof(k));
	octx->sp_key = k;
	octx->sp_key_valid = true;
	return changed;
}

/* bring the board to the GL state: called before every draw */
/* the raster and fragment words of n that differ from o (all with force) */
static void ody_emit_raster(struct ody_context *octx, const struct ody_hw *o, const struct ody_hw *n,
			    bool force)
{
	ody_emit_sync(octx);
	if (CHANGED(enables)) {
		ody_cmd_space(octx, 2);
		ody_out(octx, ODY_R_ENABLES);
		ody_out(octx, n->enables);
	}
	/* entering the colour sum (bit 19): __glOdysseyValidateFragment's block (separate-specular-tex, T) */
	if ((n->enables2 & 0x80000) && (force || !(o->enables2 & 0x80000))) {
		static const uint32_t colsum[6] = { 0, 0x800, 0, 0x800, 0xffffff, 0xfffa00 };
		unsigned i;

		ody_cmd_space(octx, 9);
		ody_out(octx, ODY_R_FRAG07);
		ody_out(octx, 0);
		ody_out(octx, ODY_R_COLSUM);
		for (i = 0; i < 6; i++)
			ody_out(octx, colsum[i]);
	}
	if (CHANGED(enables2)) {
		ody_cmd_space(octx, 2);
		ody_out(octx, ODY_R_ENABLES2);
		ody_out(octx, n->enables2);
	}
	if (CHANGED(depthfunc)) {
		ody_cmd_space(octx, 2);
		ody_out(octx, ODY_R_DEPTHFUNC);
		ody_out(octx, n->depthfunc);
	}
	if (CHANGED(stencil)) {
		ody_cmd_space(octx, 2);
		ody_out(octx, ODY_R_STENCIL);
		ody_out(octx, n->stencil);
	}
	if (CHANGED(alpha)) {
		ody_cmd_space(octx, 2);
		ody_out(octx, ODY_R_ALPHA);
		ody_out(octx, n->alpha);
	}
	if (CHANGED(logicop)) {
		ody_cmd_space(octx, 2);
		ody_out(octx, ODY_R_LOGICOP);
		ody_out(octx, n->logicop);
	}
	if (CHANGED(polymode)) {
		ody_cmd_space(octx, 2);
		ody_out(octx, ODY_R_POLYMODE);
		ody_out(octx, n->polymode);
	}
	if (CHANGED(polyofs)) {
		ody_cmd_space(octx, 2);
		ody_out(octx, ODY_R_POLYOFS);
		ody_out(octx, n->polyofs);
	}
	if (CHANGED(blend))
		ody_out_pkt(octx, ODY_R_BLEND, n->blend, 3);
	if (CHANGED(masks)) {
		ody_cmd_space(octx, 2);
		ody_out(octx, ODY_R_MASKS);
		ody_out(octx, n->masks);
	}
	if (CHANGED(scissor))
		ody_out_pkt(octx, ODY_R_SCISSOR, n->scissor, 2);
	if (CHANGED(widths))
		ody_out_pkt(octx, ODY_R_WIDTHS, n->widths, 2);
	if (CHANGED(lstipple))
		ody_out_pkt(octx, ODY_R_LSTIPPLE, n->lstipple, 3);
	if (CHANGED(pstipple)) {
		ody_out_pkt(octx, ODY_R_PSTIPPLE0, n->pstipple, 16);
		ody_out_pkt(octx, ODY_R_PSTIPPLE1, n->pstipple + 16, 16);
	}
	if (CHANGED(texenv))
		ody_out_pkt(octx, ODY_R_TEXENV, n->texenv, 5);
	if (CHANGED(fog))
		ody_out_pkt(octx, ODY_R_FOG, n->fog, 6);
}

/* the texture inputs a texture-only validation must find unchanged */
static void ody_tex_snap(struct gl_context *ctx, GLbitfield *v, GLenum *target)
{
	const struct gl_texture_object *t = ctx->Texture.Unit[0]._Current;

	v[0] = ctx->Texture._EnabledCoordUnits;
	v[1] = ctx->Texture._TexGenEnabled;
	v[2] = ctx->Texture._GenFlags;
	v[3] = ctx->Texture._TexMatEnabled;
	*target = t ? t->Target : 0;
}

/* texture words of n that differ from o; tables with an untextured -> textured change */
static void ody_emit_tex_state(struct ody_context *octx, const struct ody_hw *o, const struct ody_hw *n,
			       bool force, bool variant)
{
	/* clear the entries of a previous texture with more levels */
	const unsigned levels = MAX2(n->texlevels, force ? ODY_TEXLEVELS : o->texlevels);
	/*
	 * the constant LUT and table words: libGLcore sends them at every
	 * untextured -> textured change; the board keeps them (the restore
	 * stream of a context switch has them): once per full validation
	 */
	const bool tables = variant && n->textured && (force || !octx->tex_tables);

	ody_emit_sync(octx);
	ody_emit_tex(octx, o, n, tables, levels, force);
	octx->tex_tables |= tables;
}

#define ODY_TEX_FIELDS(f) f(texsetup) f(tex13) f(texlevel) f(texlevels) f(texenv) f(textured)
#define ODY_TEX_COPY(x) memcpy(&d->x, &s->x, sizeof(d->x));

static void ody_hw_tex_copy(struct ody_hw *d, const struct ody_hw *s)
{
	ODY_TEX_FIELDS(ODY_TEX_COPY)
}

/*
 * Only texture bindings or images changed (Quake 2 binds a texture per
 * surface), and raster state (Quake 3's blend, depth, cull and alpha per
 * shader pass): the texture validation and, with raster_dirty, the raster
 * words into a scratch state and the changed texture, environment and
 * raster words, without the transform, GE program and material work of
 * the full validation.  false: the full validation runs.
 */
static bool ody_validate_tex(struct gl_context *ctx)
{
	struct ody_context *octx = ody_context(ctx);
	struct ody_hw *o = &octx->hw, *n = &octx->hw_tex;
	GLbitfield snap[4];
	GLenum target;
	bool tex, env, setprog;

	/* texgen modes and planes are GE words: the full validation */
	if (!octx->hw_valid || octx->full_dirty || octx->clip_clobbered || octx->fallback ||
	    octx->hw.ge.sclip || ctx->Texture._TexGenEnabled || octx->no_fast_validate)
		return false;
	ody_tex_snap(ctx, snap, &target);
	if (memcmp(snap, &octx->tex_snap.units, sizeof(snap)) || target != octx->tex_snap.target)
		return false;
	if (octx->raster_dirty)
		*n = *o;
	else
		ody_hw_tex_copy(n, o);
	/* an upload or reduction changes the shadow out of band: the full validation re-sends */
	if (!ody_tex_validate(ctx, n) || n->textured != o->textured || octx->full_dirty)
		return false;
	if (octx->raster_dirty)
		ody_compute(ctx, n);
	ody_cmd_space(octx, ODY_VALIDATE_DW);
	const uint64_t st0 = ody_st_pos(octx);

	env = memcmp(o->texenv, n->texenv, sizeof(n->texenv));
	tex = memcmp(o->texsetup, n->texsetup, sizeof(n->texsetup)) ||
	      memcmp(o->tex13, n->tex13, sizeof(n->tex13)) ||
	      memcmp(o->texlevel, n->texlevel, sizeof(n->texlevel));
	/* SetProgram as the full validation: the GE state itself is unchanged */
	setprog = ody_sp_key_update(ctx, octx) || octx->sp_dirty;
	octx->sp_dirty = false;
	if (octx->setprogram_vendor && (setprog || tex || env)) {
		ody_ge_put_trailer(ody_put_cmd, octx, &o->ge, o->ge.sel33, o->ge.patch, false, false);
		ody_ge_put_entries(ody_put_cmd, octx, o->ge.entry);
	}
	if (octx->raster_dirty) {
		if (memcmp(o->buffer, n->buffer, sizeof(n->buffer)))
			ody_emit_buffer(octx, n);
		if (o->height != n->height) {
			ody_cmd_space(octx, 2);
			ody_out(octx, ODY_R_HEIGHT);
			ody_out(octx, n->height);
		}
		/* the texture environment goes with the raster words */
		ody_emit_raster(octx, o, n, false);
	} else if (env) {
		ody_emit_sync(octx);
		ody_out_pkt(octx, ODY_R_TEXENV, n->texenv, 5);
	}
	if (tex) {
		ody_emit_tex_state(octx, o, n, false, false);
		octx->st[ODY_ST_TEX] += ody_st_pos(octx) - st0;
		octx->st[ODY_ST_NTEX]++;
	}
	if (octx->raster_dirty)
		*o = *n;
	else
		ody_hw_tex_copy(o, n);
	octx->raster_dirty = false;
	octx->st[ODY_ST_NTEXONLY]++;
	octx->state_dirty = false;
	if (octx->target)
		ody_cmd_use_bo(octx, octx->target->bo);
	ody_tex_use_bos(octx);
	return true;
}

void ody_validate(struct gl_context *ctx)
{
	struct ody_context *octx = ody_context(ctx);
	struct ody_hw *o, nw, *n = &nw;
	bool force, variant, raster, ge_full, leave, tex, prog, setprog;

	if (ctx->NewState)
		_mesa_update_state(ctx);
	/*
	 * nothing changed since the last full validation (no GL state, no
	 * texture image, target or out-of-band shadow change): only the
	 * batch references
	 */
	if (octx->hw_valid && !octx->state_dirty && !octx->clip_clobbered) {
		if (octx->target)
			ody_cmd_use_bo(octx, octx->target->bo);
		ody_tex_use_bos(octx);
		return;
	}
	if (ody_validate_tex(ctx))
		return;
	o = &octx->hw;
	nw = octx->hw;
	force = !octx->hw_valid;
	if (force)
		octx->tex_tables = false;
	ody_xform_update(ctx, &octx->xf);
	/* texture uploads first: each level keeps the shadow consistent */
	ody_fallback(octx, ODY_FALLBACK_TEXTURE, !ody_tex_validate(ctx, n));
	/* the GE program of the transform/lighting state, if traced (3D 10a) */
	ody_ge_why = 0;
	octx->hw_tcl = !octx->no_tcl && ody_tcl_capable(ctx) &&
		       ody_ge_compute(ctx, n->textured, &n->ge);
	octx->sw_why = octx->no_tcl ? -1 : ody_ge_why;
	if (!octx->hw_tcl)
		ody_ge_basic(n->textured, &n->ge);
	/*
	 * the colour sum after texturing takes the GE's specular output: lit
	 * separate specular on the GE only; unlit secondary colours none
	 */
	ody_fallback(octx, ODY_FALLBACK_SPECULAR,
		     (ody_sep_tex(ctx, n) && !octx->hw_tcl) ||
		     (!ctx->Light.Enabled && ctx->Fog.ColorSumEnabled));
	ody_ge_materials(ctx, &n->mat);
	/* the kernel puts the window clip back before the next batch (2b.1) */
	if (octx->clip_clobbered) {
		ody_prim_end(octx);
		ody_cmd_flush(octx);
	}
	/* the state words of one validation stay in one batch (callers select first) */
	ody_cmd_space(octx, ODY_VALIDATE_DW);
	const uint64_t st0 = ody_st_pos(octx);
	uint64_t st1;
	ody_compute(ctx, n);

	if (CHANGED(buffer))
		ody_emit_buffer(octx, n);
	if (force || o->height != n->height) {
		ody_cmd_space(octx, 2);
		ody_out(octx, ODY_R_HEIGHT);
		ody_out(octx, n->height);
	}

	variant = force || o->textured != n->textured;
	/* leaving the software clip path: the material goes after the program list */
	leave = !force && o->ge.sclip && !n->ge.sclip;
	if (leave)
		memcpy(o->mat.mat, n->mat.mat, sizeof(o->mat.mat));
	ody_emit_materials(octx, o, n, force);
	ge_full = force || CHANGED(ge);
	/* the first triangle after a validation of the clip path re-sends the real material (T) */
	if (n->ge.sclip && ge_full)
		octx->sc_mat_dirty = true;
	raster = force || CHANGED(enables) || CHANGED(enables2) || CHANGED(depthfunc) ||
		 CHANGED(stencil) || CHANGED(alpha) || CHANGED(logicop) || CHANGED(polymode) ||
		 CHANGED(polyofs) ||
		 CHANGED(blend) || CHANGED(masks) || CHANGED(scissor) || CHANGED(widths) ||
		 CHANGED(lstipple) || CHANGED(pstipple) || CHANGED(texenv) || CHANGED(fog);
	tex = variant || CHANGED(texsetup) || CHANGED(tex13) || CHANGED(texlevel);
	prog = force || o->ge.nprog != n->ge.nprog ||
	       memcmp(o->ge.prog, n->ge.prog, sizeof(n->ge.prog)) ||
	       memcmp(o->ge.entry, n->ge.entry, sizeof(n->ge.entry)) ||
	       memcmp(o->ge.sel33, n->ge.sel33, sizeof(n->ge.sel33)) || o->ge.patch != n->ge.patch ||
	       (n->ge.overlay && octx->overlay_loaded != n->ge.overlay);
	/* libGLcore's dirty groups (GE reference 3a) or only a changed program (driconf) */
	setprog = ody_sp_key_update(ctx, octx) || octx->sp_dirty;
	octx->sp_dirty = false;
	setprog = prog || (octx->setprogram_vendor && (setprog || tex || CHANGED(texenv)));
	st1 = ody_st_pos(octx);
	if (ge_full || CHANGED(comb) || CHANGED(v1df) || CHANGED(mv) || CHANGED(norm)) {
		ody_emit_ge(octx, o, n, ge_full, force || CHANGED(mv) || CHANGED(norm), force, leave,
			    setprog || octx->setprogram_vendor);
	} else if (setprog) {
		ody_ge_put_trailer(ody_put_cmd, octx, &n->ge, n->ge.sel33, o->ge.patch, false, false);
		ody_ge_put_entries(ody_put_cmd, octx, n->ge.entry);
	}
	octx->st[ODY_ST_GE] += ody_st_pos(octx) - st1;
	st1 = ody_st_pos(octx);
	if (raster)
		ody_emit_raster(octx, o, n, force);

	octx->st[ODY_ST_RASTER] += ody_st_pos(octx) - st1;
	st1 = ody_st_pos(octx);
	if (tex)
		ody_emit_tex_state(octx, o, n, force, variant);

	if (tex) {
		octx->st[ODY_ST_TEX] += ody_st_pos(octx) - st1;
		octx->st[ODY_ST_NTEX]++;
	}
	octx->st[ODY_ST_VALIDATE] += ody_st_pos(octx) - st0;
	octx->st[ODY_ST_NVALIDATE]++;
	*o = *n;
	octx->hw_valid = true;
	octx->state_dirty = false;
	octx->full_dirty = false;
	octx->raster_dirty = false;
	ody_tex_snap(ctx, &octx->tex_snap.units, &octx->tex_snap.target);
	if (octx->target)
		ody_cmd_use_bo(octx, octx->target->bo);
	/* the reserve above may have started a batch without the texture */
	ody_tex_use_bos(octx);
}

static const uint32_t ody_gl_consts[16] = {
	0x3f800000, 0x3f000000, 0xbf800000, 0x00000000, 0x403504f3, 0x40400000, 0x3fb504f3, 0x3eb504f3,
	0xc0000000, 0xbfb504f3, 0xbf3504f3, 0xbf000000, 0, 0, 0, 0,
};

/* the complete state as the board has it, the restore stream of a batch */
void ody_serialize_restore(struct ody_context *octx)
{
	const struct ody_hw *s = &octx->hw;
	struct ody_ge basic;
	const struct ody_ge *ge = &s->ge;
	uint32_t w[24];
	unsigned i;

	/* a program list invalidated by a texture reduction draw: the basic one */
	if (!ge->nprog) {
		ody_ge_basic(s->textured, &basic);
		ge = &basic;
	}
#define RST(...) do { const uint32_t _w[] = { __VA_ARGS__ }; ody_rst_out(octx, _w, ARRAY_SIZE(_w)); } while (0)
	ody_rst_out(octx, sync_long, ARRAY_SIZE(sync_long));
	ody_rst_out(octx, sync_after, ARRAY_SIZE(sync_after));
	ody_ge_put_prog(ody_rst_out, octx, ge);
	RST(ODY_GE_SELECT(ODY_GE_SEL_COMB), ODY_GE_MATRIX);
	ody_rst_out(octx, s->comb, 16);
	RST(ODY_GE_SELECT(ODY_GE_SEL_1DF), ODY_GE_VEC1DF);
	ody_rst_out(octx, s->v1df, 4);
	RST(ODY_GE_SELECT(ODY_GE_SEL_COMB), ODY_GE_SELECT(ODY_GE_SEL_MV), ODY_GE_MATRIX);
	ody_rst_out(octx, s->mv, 16);
	RST(ODY_GE_SELECT(ODY_GE_SEL_COMB), ODY_GE_SELECT(ODY_GE_SEL_NORM), ODY_GE_MATRIX);
	ody_rst_out(octx, s->norm, 16);
	RST(ODY_GE_SELECT(ODY_GE_SEL_COMB));
	if (s->textured)
		ody_ge_put_texmat(ody_rst_out, octx, ge);
	/*
	 * libGLcore's GE constants at 31:1e0 (x-ctxswitch-create, T); the X
	 * server's switch-in words load its own there (2^29 for 2*sqrt(2) ...),
	 * with those specular terms and positional lights come out wrong
	 */
	RST(ODY_GE_CTL(ODY_GE_OP_VEC, 0x1e0), ODY_GE_LIGHT);
	ody_rst_out(octx, ody_gl_consts, 16);
	RST(ODY_GE_CTL(ODY_GE_OP_VEC, 0));
	ody_ge_put_planes(ody_rst_out, octx, ge);
	if (ge->lit)
		ody_ge_put_lighting(ody_rst_out, octx, ge, ge->entry[0], true, true);
	ody_put_materials(ody_rst_out, octx, &s->mat, &s->mat, true, 0);
	ody_rst_out(octx, ge_units, ARRAY_SIZE(ge_units));
	ody_ge_put_entries(ody_rst_out, octx, ge->entry);
	ody_rst_out(octx, ge_units_tail, ARRAY_SIZE(ge_units_tail));
	RST(ODY_GE_CTL(ODY_GE_OP_COLMAT, s->mat.colormat));

	ody_rst_out(octx, sync_long, ARRAY_SIZE(sync_long));
	RST(ODY_PRE_BUFFER, ODY_R_BUFFER, s->buffer[0], s->buffer[1], s->buffer[2], s->buffer[3]);
	ody_rst_out(octx, sync_after, ARRAY_SIZE(sync_after));
	RST(ODY_R_PLANEMASK, 0x00ffffff, 0x00ffffff, 0x00ffffff, 0x000000ff);
	ody_rst_out(octx, sync_short, ARRAY_SIZE(sync_short));
	RST(ODY_R_MASKS, s->masks, ODY_R_SCISSOR, s->scissor[0], s->scissor[1], ODY_SEP, ODY_SEP,
	    ODY_SEP, ODY_R_PIXMODE, 0, 0, 0, 0, 0);
	ody_rst_out(octx, sync_short, ARRAY_SIZE(sync_short));
	RST(ODY_R_ENABLES, s->enables, ODY_R_ENABLES2, s->enables2, ODY_R_LOGICOP, s->logicop,
	    ODY_R_POLYMODE, s->polymode, ODY_R_HEIGHT, s->height, ODY_R_LSTIPPLE,
	    s->lstipple[0], s->lstipple[1], s->lstipple[2], ODY_R_PSTIPPLE_EN, s->pstipple_en,
	    ODY_R_PSTIPPLE0);
	ody_rst_out(octx, s->pstipple, 16);
	RST(ODY_R_PSTIPPLE1);
	ody_rst_out(octx, s->pstipple + 16, 16);
	RST(ODY_R_WIDTHS, s->widths[0], s->widths[1], ODY_R_TEXENV);
	ody_rst_out(octx, s->texenv, 5);
	RST(ODY_R_TEXSETUP);
	ody_rst_out(octx, s->texsetup, 7);
	ody_rst_out(octx, raster_const, ARRAY_SIZE(raster_const));
	RST(ODY_R_BLEND, s->blend[0], s->blend[1], s->blend[2], ODY_R_DEPTHFUNC, s->depthfunc,
	    ODY_R_STENCIL, s->stencil, ODY_R_ALPHA, s->alpha, ODY_R_POLYOFS, s->polyofs, ODY_R_FOG);
	ody_rst_out(octx, s->fog, 6);
	if (s->textured) {
		RST(ODY_R_TEX13);
		ody_rst_out(octx, s->tex13, 4);
		for (i = 0; i < 16; i++) {
			unsigned j;

			w[0] = ODY_R_TEXLUT(i);
			for (j = 0; j < 16; j++)
				w[1 + j] = 16 * i + j < 128 ? (16 * i + j) << 17 : 0x00fff000;
			ody_rst_out(octx, w, 17);
		}
		ody_rst_out(octx, tex_const, ARRAY_SIZE(tex_const));
		for (i = 0; i < ODY_TEXLEVELS; i++) {
			w[0] = ODY_R_TEXLEVEL(i);
			memcpy(w + 1, s->texlevel[i], 3 * sizeof(uint32_t));
			ody_rst_out(octx, w, 4);
		}
		RST(ODY_R_06, 0, ODY_R_18);
		ody_rst_out(octx, tex_1c, ARRAY_SIZE(tex_1c));
	}
	/* windows: the kernel's clip state (memory reference 2b) */
	if (!ody_rb_window(octx->target))
		ody_rst_out(octx, clip_none, ARRAY_SIZE(clip_none));

	ody_rst_out(octx, sync_long, ARRAY_SIZE(sync_long));
	ody_rst_out(octx, restart, ARRAY_SIZE(restart));
	ody_rst_out(octx, sync_long, ARRAY_SIZE(sync_long));
	RST(ODY_PRE_BUFFER, ODY_R_BUFFER, s->buffer[0], s->buffer[1], s->buffer[2], s->buffer[3]);
	ody_rst_out(octx, sync_after, ARRAY_SIZE(sync_after));
	ody_rst_out(octx, attr_tail, ARRAY_SIZE(attr_tail));
	/* libGLcore sends FALSE from a zero context byte here; the real flag (deliberate deviation) */
	RST(ODY_EDGEFLAG(octx->ctx.Current.Attrib[VERT_ATTRIB_EDGEFLAG][0] != 0.0f));
	/* another context may have changed stub 0xfa and the overlay area */
	ody_ge_put_trailer(ody_rst_out, octx, ge, ge->sel33, -1, ge->overlay, true);
	ody_ge_put_entries(ody_rst_out, octx, ge->entry);
	RST(ODY_GE_CTL(ODY_GE_OP_33, ge->sel33[1]));
	ody_ge_put_entries(ody_rst_out, octx, ge->entry);
	ody_rst_out(octx, attr_tail_end, ARRAY_SIZE(attr_tail_end));
#undef RST
}

/* ---- GL state callbacks: everything is recomputed at the next draw ---- */

static void ody_invalidate_state(struct gl_context *ctx)
{
	GLuint new_state = ctx->NewState;

	ody_context(ctx)->state_dirty = true;
	/*
	 * the current attributes go with the vertices (glEnd updates them);
	 * raster groups change no GE word (polygon modes and offsets: polymode-*,
	 * polyoffset-*, T); the software clip path validates fully
	 */
	if (new_state & ~(_NEW_TEXTURE_OBJECT | _NEW_TEXTURE_STATE | _NEW_CURRENT_ATTRIB | ODY_RASTER_STATE))
		ody_context(ctx)->full_dirty = true;
	if (new_state & ODY_RASTER_STATE)
		ody_context(ctx)->raster_dirty = true;
	/* libGLcore's texture group 0x0200 and the scissor writer re-run SetProgram (GE reference 3a) */
	if (new_state & (_NEW_TEXTURE_OBJECT | _NEW_TEXTURE_STATE | _NEW_SCISSOR))
		ody_context(ctx)->sp_dirty = true;
	/* the scissor and buffer bounds the validation and the pixel paths clip with */
	if (new_state & (_NEW_BUFFERS | _NEW_SCISSOR | _NEW_VIEWPORT))
		_mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);
	_swrast_InvalidateState(ctx, new_state);
	_swsetup_InvalidateState(ctx, new_state);
	_tnl_InvalidateState(ctx, new_state);
	ody_render_state_changed(ctx);
}

static struct ody_renderbuffer *ody_fb_ds_rb(struct gl_framebuffer *fb, gl_buffer_index i)
{
	struct gl_renderbuffer *rb = fb->Attachment[i].Renderbuffer;

	return rb && rb->ClassID == ODY_RB_CLASS ? ody_ds_part(ody_renderbuffer(rb), i) : NULL;
}

void ody_update_fallbacks(struct gl_context *ctx)
{
	struct ody_context *octx = ody_context(ctx);

	ody_fallback(octx, ODY_FALLBACK_RENDERMODE, ctx->RenderMode != GL_RENDER);
	ody_fallback(octx, ODY_FALLBACK_TARGET, !octx->target || !octx->target->bo ||
		     !ody_buffer_mode(octx, octx->target));
	/* FBO depth/stencil on the board only in the colour object's Z/S word (3D 12n) */
	ody_fallback(octx, ODY_FALLBACK_FBO_DS,
		     octx->target && octx->target->fbo && ctx->DrawBuffer &&
		     ((ctx->Depth.Test && ctx->DrawBuffer->Visual.depthBits &&
		       !ody_rb_ds_board(octx, ody_fb_ds_rb(ctx->DrawBuffer, BUFFER_DEPTH))) ||
		      (_mesa_stencil_is_enabled(ctx) &&
		       !ody_rb_ds_board(octx, ody_fb_ds_rb(ctx->DrawBuffer, BUFFER_STENCIL)))));
	/* the fog curve is of eye distance (3D 9a): no fog coordinate source */
	ody_fallback(octx, ODY_FALLBACK_FOG,
		     ctx->Fog.Enabled && ctx->Fog.FogCoordinateSource == GL_FOG_COORDINATE_EXT);
}

void ody_init_state_funcs(struct dd_function_table *functions)
{
	functions->UpdateState = ody_invalidate_state;
}
