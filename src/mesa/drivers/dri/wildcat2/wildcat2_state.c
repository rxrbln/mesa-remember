// SPDX-License-Identifier: MIT
/*
 * 3Dlabs Wildcat II: GL state to rasteriser registers and GA parameters.
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * Only encodings traced from the vendor ICD are used (ICD-NOTES.md,
 * tools/wildcat2/icdprobe-mesa.py); any other state takes swrast.
 */
#include "main/context.h"
#include "main/framebuffer.h"
#include "main/state.h"
#include "main/stencil.h"
#include "swrast/swrast.h"
#include "util/u_math.h"

#include "wildcat2_context.h"

/* blend factor nibbles (probe blendfactors), -1: no encoding known */
static int wc2_blend_factor(GLenum f)
{
	switch (f) {
	case GL_ZERO: return 0;
	case GL_ONE: return 1;
	case GL_SRC_COLOR: return 2;
	case GL_ONE_MINUS_SRC_COLOR: return 3;
	case GL_DST_COLOR: return 4;
	case GL_ONE_MINUS_DST_COLOR: return 5;
	case GL_SRC_ALPHA: return 6;
	case GL_ONE_MINUS_SRC_ALPHA: return 7;
	case GL_DST_ALPHA: return 8;
	case GL_ONE_MINUS_DST_ALPHA: return 9;
	case GL_SRC_ALPHA_SATURATE: return 0xe;
	default: return -1;
	}
}

/* stencil ops (probe stencilfuncs) */
static int wc2_stencil_op(GLenum op)
{
	switch (op) {
	case GL_KEEP: return 0;
	case GL_ZERO: return 1;
	case GL_REPLACE: return 2;
	case GL_INCR: return 3;
	case GL_DECR: return 4;
	case GL_INVERT: return 5;
	default: return -1;
	}
}

/* g3[10], or false when blending needs swrast */
static bool wc2_blend(struct gl_context *ctx, uint32_t *g3_10)
{
	const __typeof__(ctx->Color.Blend[0]) *b = &ctx->Color.Blend[0];
	int srgb = wc2_blend_factor(b->SrcRGB), drgb = wc2_blend_factor(b->DstRGB);
	int sa = wc2_blend_factor(b->SrcA), da = wc2_blend_factor(b->DstA);

	if (srgb < 0 || drgb < 0 || sa < 0 || da < 0 || da == 0xe ||
	    b->EquationRGB != GL_FUNC_ADD || b->EquationA != GL_FUNC_ADD)
		return false;
	/* saturate has the alpha factor 1 (SRC_ALPHA_SATURATE -> 0x1e) */
	if (sa == 0xe)
		sa = 1;
	*g3_10 = srgb | sa << 4 | drgb << 8 | da << 12;
	return true;
}

static uint32_t wc2_fui(GLfloat f)
{
	return fui(f);
}

static void wc2_compute(struct gl_context *ctx, struct wc2_hwstate *hw, GLuint *fallback)
{
	struct wc2_context *wctx = wc2_context(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	const struct gl_viewport_attrib *vp = &ctx->ViewportArray[0];
	const bool depth = ctx->Depth.Test && fb->Visual.depthBits;
	const bool stencil = _mesa_stencil_is_enabled(ctx);
	const bool alpha = ctx->Color.AlphaEnabled && ctx->Color.AlphaFunc != GL_ALWAYS;
	const bool logicop = ctx->Color.ColorLogicOpEnabled;
	const GLubyte *cm = ctx->Color.ColorMask & 0xf ? (const GLubyte[4]) {
		GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 0), GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 1),
		GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 2), GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 3) }
		: (const GLubyte[4]) { 0, 0, 0, 0 };
	GLfloat lw = CLAMP(ctx->Line.Width, 1.0f, 64.0f), ps = CLAMP(ctx->Point.Size, 1.0f, 64.0f);
	const int h = fb->Height;
	uint32_t blend = 0, f = 0, route;
	int i;

	memset(hw, 0, sizeof(*hw));
	*fallback = 0;

	if (ctx->Fog.Enabled)
		*fallback |= WC2_FALLBACK_FOG;
	if (ctx->Polygon.StippleFlag || ctx->Line.StippleFlag || ctx->Line.SmoothFlag ||
	    ctx->Point.SmoothFlag || ctx->Polygon.SmoothFlag ||
	    ctx->Polygon.FrontMode != GL_FILL || ctx->Polygon.BackMode != GL_FILL ||
	    (ctx->Light.Enabled && ctx->Light.Model.TwoSide))
		*fallback |= WC2_FALLBACK_RASTER;
	if (ctx->Point._Attenuated || ctx->Point.PointSprite)
		*fallback |= WC2_FALLBACK_POINT;
	if (_mesa_need_secondary_color(ctx))
		*fallback |= WC2_FALLBACK_SPECULAR;
	if (ctx->RenderMode != GL_RENDER)
		*fallback |= WC2_FALLBACK_RENDERMODE;
	if (wctx->target < 0 || fb->Name || fb->_NumColorDrawBuffers != 1 ||
	    fb->_ColorDrawBufferIndexes[0] != BUFFER_BACK_LEFT)
		*fallback |= WC2_FALLBACK_TARGET;
	if (ctx->Color.BlendEnabled & 1 && !logicop && !wc2_blend(ctx, &blend))
		*fallback |= WC2_FALLBACK_BLEND;
	if (stencil && (_mesa_stencil_is_two_sided(ctx) ||
			wc2_stencil_op(ctx->Stencil.FailFunc[0]) < 0 ||
			wc2_stencil_op(ctx->Stencil.ZFailFunc[0]) < 0 ||
			wc2_stencil_op(ctx->Stencil.ZPassFunc[0]) < 0))
		*fallback |= WC2_FALLBACK_BLEND;

	/* rasteriser group 1 */
	hw->g1[0] = WC2_G1_ALWAYS;
	if (ctx->Light.ShadeModel == GL_FLAT)
		hw->g1[0] |= WC2_G1_FLAT;
	if (ctx->Polygon.OffsetFill)
		hw->g1[0] |= WC2_G1_OFFSET_FILL;
	if (ctx->Scissor.EnableFlags & 1)
		hw->g1[0] |= WC2_G1_SCISSOR;
	if (alpha)
		hw->g1[0] |= WC2_G1_ALPHA_TEST;
	if (stencil)
		hw->g1[0] |= WC2_G1_STENCIL;
	if (depth)
		hw->g1[0] |= WC2_G1_DEPTH;
	if (ctx->Color.BlendEnabled & 1 && !logicop)
		hw->g1[0] |= WC2_G1_BLEND;
	/* viewport origin, signed 21.11: (v - 130.5) * 2048 */
	hw->g1[1] = (uint32_t)(int32_t)((vp->X - 130.5f) * 2048.0f);
	hw->g1[2] = (uint32_t)(int32_t)((vp->Y - 130.5f) * 2048.0f);
	hw->g1[3] = (uint32_t)(ps + 0.5f) - 1;
	hw->g1[4] = (uint32_t)(lw + 0.5f) - 1;
	hw->g1[5] = 0x0000ffff;
	hw->g1[13] = wc2_fui(ctx->Polygon.OffsetFactor);
	hw->g1[14] = (uint32_t)(int32_t)ctx->Polygon.OffsetUnits;
	hw->g1[18] = 0x00800000;

	/* group 3 */
	if (ctx->Scissor.EnableFlags & 1) {
		const struct gl_scissor_rect *s = &ctx->Scissor.ScissorArray[0];
		int x0 = MAX2(s->X, 0), y0 = MAX2(s->Y, 0);
		int x1 = MIN2(s->X + s->Width, (int)fb->Width) - 1;
		int y1 = MIN2(s->Y + s->Height, h) - 1;

		/* window coordinates, maximum inclusive (scissor probe) */
		hw->g3[3] = (uint32_t)y0 << 16 | (x0 & 0xffff);
		hw->g3[4] = (uint32_t)(y1 & 0xffff) << 16 | (x1 & 0xffff);
	}
	if (alpha)
		hw->g3[7] |= ((uint32_t)(ctx->Color.AlphaRefUnclamped * 255.0f) & 0xff) |
			     (ctx->Color.AlphaFunc - GL_NEVER) << 8;
	if (depth && ctx->Depth.Func != GL_NEVER)
		hw->g3[7] |= (ctx->Depth.Func - GL_NEVER) << 16;
	if (fb->Visual.depthBits && ctx->Depth.Mask)
		hw->g3[7] |= WC2_G3_DEPTH_WRITE;
	if (stencil)
		hw->g3[8] = (ctx->Stencil.Ref[0] & 0xff) | (ctx->Stencil.ValueMask[0] & 0xff) << 8 |
			    wc2_stencil_op(ctx->Stencil.FailFunc[0]) << 16 |
			    wc2_stencil_op(ctx->Stencil.ZFailFunc[0]) << 19 |
			    wc2_stencil_op(ctx->Stencil.ZPassFunc[0]) << 22 |
			    (ctx->Stencil.Function[0] - GL_NEVER) << 25;
	hw->g3[9] = (ctx->Stencil.WriteMask[0] & 0xff) << 8;
	hw->g3[10] = blend;
	{
		GLubyte bc[4];

		for (i = 0; i < 4; i++)
			UNCLAMPED_FLOAT_TO_UBYTE(bc[i], ctx->Color.BlendColorUnclamped[i]);
		hw->g3[11] = bc[0] | bc[1] << 8 | bc[2] << 16 | (uint32_t)bc[3] << 24;
	}
	hw->g3[14] = logicop ? (ctx->Color.LogicOp - GL_CLEAR) * 0x11 << 16 : 0x00330000;
	for (i = 0; i < 4; i++)
		if (cm[i])
			hw->g3[15] |= 0xffu << (8 * i);
	/* no alpha in the buffer: its byte stays writable (pixel format 1) */
	if (!wctx->alpha_buffer)
		hw->g3[15] |= 0xff000000;
	hw->g3[16] = 0x00ff0000;

	/* group 4: origin (bottom - 1) << 16 | left of the drawable in its screen, one
	 * inclusive clip rectangle around it (wcgdd 0x5eaae) */
	hw->g4[0] = (uint32_t)(wctx->oy + h - 1) << 16 | wctx->ox;
	hw->g4[1] = 1;
	hw->g4[2] = (uint32_t)wctx->oy << 16 | wctx->ox;
	hw->g4[3] = (uint32_t)(wctx->oy + h - 1) << 16 | (wctx->ox + fb->Width - 1);
	hw->g4[8] = 0x00030000;
	hw->g4[9] = WC2_G4_9_BACK | WC2_G4_9_DISPLAYED(wctx->target ^ 1);
	if (!wctx->alpha_buffer)
		hw->g4[9] |= WC2_G4_9_NO_ALPHA;

	/* GA: viewport scale and offset with the 4226 bias, depth scaled to 0xffffff00 */
	hw->viewport[0] = wc2_fui(vp->Width * 0.5f);
	hw->viewport[1] = wc2_fui(vp->Width * 0.5f + 4226.0f);
	hw->viewport[2] = wc2_fui(vp->Height * 0.5f);
	hw->viewport[3] = wc2_fui(vp->Height * 0.5f + 4226.0f);
	hw->viewport[4] = wc2_fui((GLfloat)((vp->Far - vp->Near) * 0.5 * 4294967040.0));
	hw->viewport[5] = wc2_fui((GLfloat)((vp->Far + vp->Near) * 0.5 * 4294967040.0));
	if (!wc2_tex_state(ctx, hw, &f))
		*fallback |= WC2_FALLBACK_TEXTURE;

	/*
	 * Routine selectors: the ICD's derivation (tools/wildcat2/gastate.py,
	 * GASTATE-NOTES) for what the engine path draws: lighting, fog, texgen,
	 * culling and clip planes are done by Mesa, polygons are filled.
	 */
	if ((alpha && ctx->Color.AlphaFunc != GL_NEVER) || (cm[3] && wctx->alpha_buffer) ||
	    (ctx->Color.BlendEnabled & 1 && !logicop))
		f |= 1;
	if (depth && ctx->Depth.Func != GL_NEVER && (ctx->Depth.Mask || ctx->Depth.Func != GL_ALWAYS))
		f |= 2;
	if ((ctx->Polygon.OffsetFill || ctx->Polygon.OffsetLine || ctx->Polygon.OffsetPoint) &&
	    (ctx->Polygon.OffsetFactor != 0.0f || ctx->Polygon.OffsetUnits != 0.0f)) {
		f |= 0x40;
		if (ctx->Polygon.OffsetFactor != 1.0f)
			f |= 0x80;
	}
	route = (f & 2) << 10 | 0x20000300;
	if (!(f & 0x20000) && (!(f & 0x10000) || f & 1))
		route |= f & 1 ? 0xc000 : 0x4000;
	if (f & 0x100)
		route |= ctx->Texture.Unit[0]._Current->Target == GL_TEXTURE_2D ? 0x60000 : 0x50000;
	for (i = 0; i < 4; i++)
		hw->route[i] = route | 2;
	hw->route[4] = route;
	hw->sel0e0[0] = f & 0x80 ? 0xb5 : 0xb0;
	hw->sel0e0[1] = 0xb0;
	{
		static const uint8_t sel0f0[16] = {
			0x90, 0x91, 0x96, 0x96, 0x92, 0x93, 0x96, 0x96,
			0x90, 0x94, 0x97, 0x97, 0x92, 0x95, 0x97, 0x97,
		};
		unsigned idx = !(f & 0x20000) && (!(f & 0x10000) || f & 1);

		if (f & 0x100)
			idx |= 4;
		if (ctx->Light.ShadeModel == GL_FLAT)
			idx |= 8;
		hw->sel0f0[1] = sel0f0[idx];
		hw->sel0f0[0] = f & 0x80 ? 0x98 : hw->sel0f0[1];
	}
	/* culling in the GA (gastate, GASTATE-NOTES 0x110/0x128/0x130); FRONT_AND_BACK on the host */
	{
		bool ccw = ctx->Polygon.FrontFace == GL_CCW;
		bool cull = ctx->Polygon.CullFlag && ctx->Polygon.CullFaceMode != GL_FRONT_AND_BACK;
		bool cfront = cull && ctx->Polygon.CullFaceMode == GL_FRONT;
		bool cback = cull && ctx->Polygon.CullFaceMode == GL_BACK;
		uint32_t base;

		hw->sel128 = !cull ? 0 : (ccw ? 0x408000f8 : 0xc00000f8) | (cfront ? 0x4000 : 0x15000);
		hw->sel110[0] = ccw ? (cfront ? 0xba : 0xb8) : (cback ? 0xbb : 0xb9);
		hw->sel110[1] = ccw ? (cback ? 0xbb : 0xb9) : (cfront ? 0xba : 0xb8);
		hw->sel110[2] = cback ? 0xbb : 0xb9;
		hw->sel168 = f & 0x100 ? 0xae : 0xac;
		base = hw->sel168 == 0xae ? 0x89 : 0x88;
		hw->sel130[0] = (ccw ? cfront : cback) ? 0x8a : base;
		hw->sel130[1] = (ccw ? cback : cfront) ? 0x8a : base;
	}
	hw->sel198 = f & 0x100 ? 0xa0 : 0;
	hw->offset = wc2_fui(ctx->Polygon.OffsetFactor);
	hw->point = wc2_fui(ps * 0.5f);
}

void wc2_update_hw_state(struct gl_context *ctx)
{
	struct wc2_context *wctx = wc2_context(ctx);
	struct wc2_hwstate hw;
	GLuint fallback;

	wc2_compute(ctx, &hw, &fallback);
	if (memcmp(&hw, &wctx->hw, sizeof(hw))) {
		wctx->hw = hw;
		wctx->hw_dirty = true;
	}
	fallback |= wctx->fallback & WC2_FALLBACK_DISABLE;
	if (fallback != wctx->fallback) {
		bool was = wctx->fallback != 0;

		wctx->fallback = fallback;
		if (was != (fallback != 0))
			wc2_tris_fallback(ctx, fallback != 0);
		if (fallback && getenv("WILDCAT2_DEBUG_FALLBACK"))
			fprintf(stderr, "wildcat2: fallback %#x\n", fallback);
	}
}

void wc2_init_state(struct wc2_context *wctx)
{
	wctx->target = -1;
	wctx->hw_dirty = true;
}

void wc2_fallback(struct wc2_context *wctx, GLuint bit, bool on)
{
	GLuint fallback = on ? wctx->fallback | bit : wctx->fallback & ~bit;

	if (fallback == wctx->fallback)
		return;
	if ((wctx->fallback != 0) != (fallback != 0))
		wc2_tris_fallback(&wctx->ctx, fallback != 0);
	wctx->fallback = fallback;
}
