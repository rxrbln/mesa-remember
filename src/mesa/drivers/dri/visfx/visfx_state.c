// SPDX-License-Identifier: MIT
/*
 * HP VISUALIZE-FX5/FX10 fragment and raster state
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * legoUpdateFragOpState / legoUpdateRastState words (gl-3d-state.md); tests without an
 * enable bit go as always passing; line stipple by 0xe0040c bit 10 (gl-raster2.md).
 */
#include <float.h>
#include <stdio.h>

#include "main/framebuffer.h"
#include "main/macros.h"
#include "main/state.h"
#include "main/stencil.h"
#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"

#include "visfx_context.h"

static const char *const visfx_fb_names[VISFX_FB_NBITS] = {
	"hardware draw paths off (VISFX_ENABLE=draw / tnl)",
	"draw buffer not a card surface",
	"selection / feedback",
	"texturing (feature tex off, or a format / wrap / LOD bias state the card path lacks)",
	"two-sided lighting (per primitive facing)",
	"fog (feature fog off, or the fog coordinate source)",
	"stencil test (depth / stencil buffer not on the card, wrap ops or two sided)",
	"depth test (depth buffer not on the card)",
	"scissor (feature scissor off)",
	"blend equation, separate or constant factors",
	"face culling (feature cull off)",
	"polygon mode with edge flags (edge flag attribute open)",
	"polygon stipple (feature stipple off)",
	"separate specular colour (no hardware path)",
	"polygon offset of points",
	"smooth lines wider than 1 (the card draws them 1 wide)",
};

/* GL_NEVER .. GL_ALWAYS */
static uint32_t visfx_func(GLenum f)
{
	return f & 7;
}

/* the card has no wrap ops (codes 0..5, gl-3d-state.md) and one stencil state for both faces */
static bool visfx_stencil_hw_ok(const struct gl_context *ctx)
{
	const GLenum ops[3] = { ctx->Stencil.FailFunc[0], ctx->Stencil.ZFailFunc[0],
				ctx->Stencil.ZPassFunc[0] };
	unsigned k;

	for (k = 0; k < 3; k++)
		if (ops[k] == GL_INCR_WRAP || ops[k] == GL_DECR_WRAP)
			return false;
	return !_mesa_stencil_is_two_sided(ctx);
}

static uint32_t visfx_stencil_op(GLenum op)
{
	switch (op) {
	case GL_ZERO:
		return 0;
	case GL_REPLACE:
		return 2;
	case GL_INCR:
		return 3;
	case GL_DECR:
		return 4;
	case GL_INVERT:
		return 5;
	default:
		/* GL_KEEP; the wrap ops take the software path */
		return 1;
	}
}

/* -1: no code; visuals without destination alpha read it as 1 */
static int visfx_blend_factor(GLenum f, bool dst_alpha)
{
	switch (f) {
	case GL_ZERO:
		return 0;
	case GL_ONE:
		return 1;
	case GL_SRC_COLOR:
		return 2;
	case GL_ONE_MINUS_SRC_COLOR:
		return 3;
	case GL_SRC_ALPHA:
		return 4;
	case GL_ONE_MINUS_SRC_ALPHA:
		return 5;
	case GL_DST_ALPHA:
		return dst_alpha ? 6 : 1;
	case GL_ONE_MINUS_DST_ALPHA:
		return dst_alpha ? 7 : 0;
	case GL_DST_COLOR:
		return 8;
	case GL_ONE_MINUS_DST_COLOR:
		return 9;
	case GL_SRC_ALPHA_SATURATE:
		return dst_alpha ? 10 : 0;
	default:
		return -1;
	}
}

static bool visfx_dst_alpha(const struct gl_context *ctx)
{
	return ctx->DrawBuffer && ctx->DrawBuffer->Visual.alphaBits > 0;
}

/* only GL_FUNC_ADD and one factor pair for RGB and alpha are encoded */
static bool visfx_blend_ok(const struct gl_context *ctx)
{
	const bool da = visfx_dst_alpha(ctx);

	if (!(ctx->Color.BlendEnabled & 1) || ctx->Color.ColorLogicOpEnabled)
		return true;
	/* NV_blend_square (a colour factor from its own operand) renders 0 on the card */
	if (ctx->Color.Blend[0].SrcRGB == GL_SRC_COLOR ||
	    ctx->Color.Blend[0].SrcRGB == GL_ONE_MINUS_SRC_COLOR ||
	    ctx->Color.Blend[0].DstRGB == GL_DST_COLOR ||
	    ctx->Color.Blend[0].DstRGB == GL_ONE_MINUS_DST_COLOR)
		return false;
	return ctx->Color.Blend[0].EquationRGB == GL_FUNC_ADD &&
	       ctx->Color.Blend[0].EquationA == GL_FUNC_ADD &&
	       ctx->Color.Blend[0].SrcRGB == ctx->Color.Blend[0].SrcA &&
	       ctx->Color.Blend[0].DstRGB == ctx->Color.Blend[0].DstA &&
	       visfx_blend_factor(ctx->Color.Blend[0].SrcRGB, da) >= 0 &&
	       visfx_blend_factor(ctx->Color.Blend[0].DstRGB, da) >= 0;
}

static uint32_t visfx_poly_mode(GLenum m)
{
	return m == GL_POINT ? 2 : m == GL_LINE ? 1 : 0;
}

/*
 * legoUpdateFragOpState fog (gl-3d-state.md): EXP / EXP2 density term and cut off, LINEAR
 * scale, start, end; words to fr8, fr9, fr4, fr6, fr5 (placement partly inferred)
 */
static void visfx_fog_words(const struct gl_context *ctx, struct visfx_hw_state *hw)
{
	const float d = ctx->Fog.Density;
	float p[5] = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
	unsigned k;

	switch (ctx->Fog.Mode) {
	case GL_LINEAR: {
		const bool up = ctx->Fog.Start <= ctx->Fog.End;
		const float s = up ? ctx->Fog.Start : ctx->Fog.End, e = up ? ctx->Fog.End : ctx->Fog.Start;

		/* gl-min-fog.md: words 0 / 1 select the direction, start and end swapped for start > end */
		p[0] = up ? 1.0f : 0.0f;
		p[1] = up ? 0.0f : 1.0f;
		p[2] = s;
		p[3] = e;
		p[4] = e > s ? -1.0f / (e - s) : -1.0f;
		hw->fog_code = 1;
		break;
	}
	case GL_EXP:
		/* 177 * log2 e: the scaled distance limit */
		p[1] = 255.35703f;
		p[3] = d > 0.0f ? 177.0f / d : FLT_MAX;
		p[4] = d * 1.4426950f;
		hw->fog_code = 2;
		break;
	default:
		p[1] = 15.979895f;
		p[3] = d > 0.0f ? 13.304134f / d : FLT_MAX;
		p[4] = d * 1.2011224f;
		hw->fog_code = 3;
		break;
	}
	for (k = 0; k < 5; k++)
		hw->fog_params[k] = visfx_fui(p[k]);
	hw->fog_color = (uint32_t)(CLAMP(ctx->Fog.Color[0], 0.0f, 1.0f) * 255.0f + 0.5f) << 16 |
			(uint32_t)(CLAMP(ctx->Fog.Color[1], 0.0f, 1.0f) * 255.0f + 0.5f) << 8 |
			(uint32_t)(CLAMP(ctx->Fog.Color[2], 0.0f, 1.0f) * 255.0f + 0.5f);
}

/* zbuf: a card Z surface is bound, else no depth test and no depth / stencil writes */
void visfx_state_compute(struct gl_context *ctx, struct visfx_hw_state *hw, bool fog, bool zbuf,
			 bool tex)
{
	const struct gl_framebuffer *fb = ctx->DrawBuffer;
	struct visfx_context *vctx = visfx_context(ctx);
	const bool stencil = _mesa_stencil_is_enabled(ctx);
	const bool da = visfx_dst_alpha(ctx);
	const uint32_t f = visfx_func(ctx->Depth.Func);
	const bool dwrite = zbuf && ctx->Depth.Mask;
	uint32_t v;

	v = (zbuf && ctx->Depth.Test ? VISFX_BLEND_DEPTH_TEST : 0) |
	    (zbuf && stencil ? VISFX_BLEND_STENCIL_TEST : 0);
	/* the logic op field is applied without the enable: GL_COPY by default (card test) */
	if (ctx->Color.ColorLogicOpEnabled)
		v |= VISFX_BLEND_ENABLE | VISFX_BLEND_MODE_LOGIC | (ctx->Color.LogicOp & 0xf);
	else if (!(ctx->Color.BlendEnabled & 1))
		v |= GL_COPY & 0xf;
	else if (ctx->Color.BlendEnabled & 1)
		v |= VISFX_BLEND_ENABLE | VISFX_BLEND_MODE_BLEND |
		     VISFX_BLEND_SRC(visfx_blend_factor(ctx->Color.Blend[0].SrcRGB, da)) |
		     VISFX_BLEND_DST(visfx_blend_factor(ctx->Color.Blend[0].DstRGB, da));
	hw->blend = v;

	v = VISFX_DEPTH_FUNC(f) | (dwrite ? VISFX_DEPTH_WRITE : 0) |
	    (zbuf ? VISFX_DEPTH_STENCIL_WMASK(ctx->Stencil.WriteMask[0]) : 0);
	/* bits 9/8 from the depth function; updateStencilTestEnable clears both for stencil */
	if (!stencil) {
		if (dwrite ? f != 2 : (f == 0 || f == 7))
			v |= VISFX_DEPTH_BIT9;
		if (f != 5)
			v |= VISFX_DEPTH_BIT8;
	}
	hw->depth = v;

	if (stencil)
		hw->stencil = VISFX_STENCIL_FAIL(visfx_stencil_op(ctx->Stencil.FailFunc[0])) |
			      VISFX_STENCIL_ZFAIL(visfx_stencil_op(ctx->Stencil.ZFailFunc[0])) |
			      VISFX_STENCIL_ZPASS(visfx_stencil_op(ctx->Stencil.ZPassFunc[0])) |
			      VISFX_STENCIL_FUNC(visfx_func(ctx->Stencil.Function[0])) |
			      VISFX_STENCIL_REF(_mesa_get_stencil_ref(ctx, 0)) |
			      VISFX_STENCIL_MASK(ctx->Stencil.ValueMask[0]);
	else
		hw->stencil = VISFX_STENCIL_FAIL(1) | VISFX_STENCIL_ZFAIL(1) | VISFX_STENCIL_ZPASS(1) |
			      VISFX_STENCIL_FUNC(visfx_func(GL_ALWAYS)) | VISFX_STENCIL_MASK(0xf);

	if (ctx->Color.AlphaEnabled)
		hw->alpha = VISFX_ALPHA_FUNC(ctx->Color.AlphaFunc & 0xf) |
			    ((uint32_t)(CLAMP(ctx->Color.AlphaRef, 0.0f, 1.0f) * VISFX_ALPHA_REF_SCALE) &
			     0xffff);
	else
		hw->alpha = VISFX_ALPHA_FUNC(GL_ALWAYS & 0xf);

	{
		const unsigned cm = GET_COLORMASK(ctx->Color.ColorMask, 0);

		/* without alpha planes the alpha byte follows the colour bytes (inferred) */
		hw->cmask = (cm & 1 ? 0x00ff0000 : 0) | (cm & 2 ? 0x0000ff00 : 0) | (cm & 4 ? 0x000000ff : 0);
		if (da ? (cm & 8) : hw->cmask != 0)
			hw->cmask |= 0xff000000;
	}

	/* whether the window y flip inverts the facing is open: faceflip inverts bit 27 */
	hw->polymode = VISFX_POLY_FRONT(visfx_poly_mode(ctx->Polygon.FrontMode)) |
		       VISFX_POLY_BACK(visfx_poly_mode(ctx->Polygon.BackMode)) |
		       ((ctx->Polygon.FrontFace == GL_CW) != visfx_has(vctx, VISFX_F_FACEFLIP) ?
			VISFX_POLY_CW : 0) | visfx_tex_poly_bits(ctx) | VISFX_POLY_BASE |
		       ((ctx->Color.BlendEnabled & 1) || ctx->Color.AlphaEnabled ? VISFX_POLY_DSTREAD : 0);
	if (ctx->Polygon.CullFlag && ctx->Polygon.CullFaceMode != GL_BACK)
		hw->polymode |= VISFX_POLY_CULL_FRONT;
	if (ctx->Polygon.CullFlag && ctx->Polygon.CullFaceMode != GL_FRONT)
		hw->polymode |= VISFX_POLY_CULL_BACK;
	hw->rast = (ctx->Light.ShadeModel == GL_FLAT ? VISFX_RAST_FLAT : 0) |
		   (ctx->Polygon.OffsetPoint ? VISFX_RAST_OFS_POINT : 0) |
		   (ctx->Polygon.OffsetLine ? VISFX_RAST_OFS_LINE : 0) |
		   (ctx->Polygon.OffsetFill ? VISFX_RAST_OFS_FILL : 0) | visfx_tex_rast_bits(ctx) |
		   VISFX_RAST_BASE;
	hw->rast_ctrl = VISFX_RCTL_BASE | (tex ? VISFX_RCTL_TEX : 0) |
			(ctx->Line.StippleFlag ? VISFX_RCTL_LINE_STIPPLE : 0) | (ctx->Polygon.OffsetPoint || ctx->Polygon.OffsetLine || ctx->Polygon.OffsetFill ?
			 VISFX_RCTL_POFS : 0) |
			(ctx->Line.SmoothFlag ? VISFX_RCTL_LINE_SMOOTH : 0) |
			(ctx->Point.SmoothFlag ? VISFX_RCTL_POINT_SMOOTH : 0);
	hw->lstipple = ctx->Line.StippleFlag ?
		       ((uint32_t)(ctx->Line.StippleFactor - 1) << 16) | ctx->Line.StipplePattern :
		       0xffff;
	/* GL_POLYGON_SMOOTH has no register: accepted without effect as HP does (gl-raster2.md) */
	hw->rast_enable = (ctx->Polygon.StippleFlag ? VISFX_RENA_PSTIPPLE : 0) | (tex ? VISFX_RENA_TEX : 0) |
			  (fog ? VISFX_RENA_FOG : 0);
	/*
	 * HP's update{Point,Line}Width...: above 1 the wide bits with integer sizes up to 768;
	 * smooth points at most 2, smooth lines 1 wide (wider ones are a software fallback)
	 */
	{
		const float ps = ctx->Point.Size, lw = ctx->Line.Width;
		float p = VISFX_SIZE_MIN, l = VISFX_SIZE_MIN;

		if (ps > VISFX_SIZE_MIN) {
			p = ctx->Point.SmoothFlag && ps >= 2.0f ? 2.0f : MIN2(VISFX_SIZE_MAX, (float)(int)(ps + 0.5f));
			hw->rast_ctrl |= VISFX_RCTL_WIDE_POINTS;
		}
		if (lw > VISFX_SIZE_MIN && !ctx->Line.SmoothFlag) {
			l = MIN2(VISFX_SIZE_MAX, (float)(int)(lw + 0.5f));
			hw->rast_ctrl |= VISFX_RCTL_WIDE_LINES;
		}
		hw->point_size = visfx_fui(p);
		hw->line_width = visfx_fui(l);
	}
	hw->pofs_factor = visfx_fui(ctx->Polygon.OffsetFactor);
	hw->pofs_units = visfx_fui(ctx->Polygon.OffsetUnits);
	/* the draw bounds (scissor included) in card rows, top first */
	hw->scissor[0] = VISFX_XY(fb->_Xmin, (int)fb->Height - fb->_Ymax);
	hw->scissor[1] = VISFX_XY(fb->_Xmax, (int)fb->Height - fb->_Ymin);
	hw->fog = fog;
	hw->tex = tex;
	hw->light_fog = VISFX_LF_BASE;
	if (fog) {
		visfx_fog_words(ctx, hw);
		hw->light_fog |= ctx->Fog.Mode == GL_LINEAR ? VISFX_FOG_LINEAR :
				 ctx->Fog.Mode == GL_EXP ? VISFX_FOG_EXP : VISFX_FOG_EXP2;
	} else {
		hw->fog_code = 0;
	}
}

unsigned visfx_state_emit_dw(void)
{
	return 18 * 2 + 2 + 3 + 4 + 6 + 4 * 9;
}

/* the colour mask 0xe0084c goes with the transform setup (visfx_render.c) */
void visfx_state_emit(struct visfx_context *vctx)
{
	const struct visfx_hw_state *hw = &vctx->hw;

	const uint32_t ps[2] = { hw->point_size, hw->point_size };

	visfx_state1(vctx, VISFX_GL_BLEND, hw->blend);
	visfx_state1(vctx, VISFX_GL_DEPTH, hw->depth);
	visfx_state1(vctx, VISFX_GL_STENCIL, hw->stencil);
	visfx_state1(vctx, VISFX_GL_ALPHA, hw->alpha);
	visfx_state1(vctx, VISFX_GA_POLYMODE, hw->polymode);
	visfx_state1(vctx, VISFX_GA_RAST, hw->rast);
	if (visfx_state_changed(vctx, VISFX_PKT(1, VISFX_RAST_CTRL), &hw->rast_ctrl)) {
		visfx_state1(vctx, VISFX_RAST_CTRL, hw->rast_ctrl);
		visfx_reg(vctx, VISFX_RAST_CTRL_LATCH, 2);
	}
	visfx_state1(vctx, VISFX_GA_POFS_FACTOR, hw->pofs_factor);
	visfx_state1(vctx, VISFX_GA_POFS_UNITS, hw->pofs_units);
	visfx_state(vctx, VISFX_PKT(2, VISFX_GA_POINT_SIZE), ps, false);
	visfx_state1(vctx, VISFX_GA_LINE_WIDTH, hw->line_width);
	visfx_state1(vctx, VISFX_GL_LSTIPPLE, hw->lstipple);
	visfx_state1(vctx, VISFX_GL_RAST_ENABLE, hw->rast_enable);
	visfx_state1(vctx, VISFX_GA_EDGEFLAG, vctx->ctx.Current.Attrib[VERT_ATTRIB_EDGEFLAG][0] != 0.0f);
	if (hw->rast_enable & VISFX_RENA_PSTIPPLE) {
		unsigned k;

		for (k = 0; k < 4; k++)
			visfx_state(vctx, VISFX_PKT(8, VISFX_GL_PSTIPPLE(k)),
				    &vctx->ctx.PolygonStipple[8 * k], false);
	}
	visfx_state1(vctx, VISFX_SCISSOR_MIN, hw->scissor[0]);
	visfx_state1(vctx, VISFX_SCISSOR_MAX, hw->scissor[1]);
	visfx_state1(vctx, VISFX_TEX_CTRL, VISFX_TEXC_FOG(hw->fog_code) | (hw->tex ? VISFX_TEXC_ENABLE : 0));
	if (hw->fog) {
		visfx_state1(vctx, VISFX_GL_FOG_COLOR, hw->fog_color);
		visfx_state(vctx, VISFX_PKT(5, VISFX_GA_FOG_PARAMS), hw->fog_params, false);
	}
}

/* legoHandleInterlocks before each 0xcb0020: the primitive dependent words */
void visfx_prim_state(struct visfx_context *vctx, GLenum mode)
{
	static const uint32_t interlock[3];
	const bool stipple = vctx->hw.rast_ctrl & VISFX_RCTL_LINE_STIPPLE;
	const uint32_t rctl = vctx->hw.rast_ctrl | (stipple && mode == GL_LINES ? VISFX_RCTL_LINES : 0);
	const uint32_t cull = mode != GL_POLYGON ? VISFX_RCULL_NOT_POLYGON : 0;
	/* face culling is for polygons only: points and lines keep the 0xcb0008 cull bits clear */
	const uint32_t poly = mode <= GL_LINE_STRIP ?
			      vctx->hw.polymode & ~(VISFX_POLY_CULL_FRONT | VISFX_POLY_CULL_BACK) :
			      vctx->hw.polymode;

	/* with line stipple every primitive gets the pair, as legoGaBegin (the pattern restarts) */
	if (stipple || visfx_state_changed(vctx, VISFX_PKT(1, VISFX_RAST_CTRL), &rctl)) {
		visfx_state(vctx, VISFX_PKT(1, VISFX_RAST_CTRL), &rctl, true);
		visfx_reg(vctx, VISFX_RAST_CTRL_LATCH, 2);
	}
	visfx_state1(vctx, VISFX_GA_POLYMODE, poly);
	if (visfx_state_changed(vctx, VISFX_PKT(1, VISFX_RAST_CULL), &cull)) {
		visfx_state(vctx, VISFX_PKT_REPEAT(3, VISFX_RAST_CULL_PRE), interlock, true);
		visfx_state1(vctx, VISFX_RAST_CULL, cull);
	}
}

/*
 * HP's one-time GL init in send order (docs/gl-min-draw.md section 1). Constant words go
 * through the shadow for context restores; words other paths own go as plain registers.
 * Not replayed: FIFO restart (kernel), 0xcb0038 read modify write (the ROM's 3N - 1 stays),
 * MMIO 0x643c00 (0 from reset).
 */
void visfx_hw_init_emit(struct visfx_context *vctx)
{
	static const uint32_t zero3[3], rast_params[3] = { 0x08080608, 0x04040806, 0x00000406 };
	const uint32_t zword = vctx->ctx.Visual.depthBits ? 0xffffff00 : 0x100;
	const uint32_t tex[4] = { 0, 0, 0, visfx_fui(1.0f) };
	unsigned i;

	vctx->zmax = vctx->ctx.Visual.depthBits ? VISFX_ZMAX : 1.0f;
	vctx->frag_src = VISFX_FRAG_SRC_DEFAULT;

	if (!visfx_cmd_space(vctx, 47 * 2 + 4 + 5))
		return;
	/* legoInitMiscHardware */
	visfx_reg(vctx, VISFX_BYTE_LANE_W, VISFX_LANE_DEFAULT);
	visfx_state1(vctx, VISFX_INIT_AA0408, VISFX_LANE_DEFAULT);
	visfx_state1(vctx, VISFX_INIT_CC1000, VISFX_INIT_CC1000_VAL);
	visfx_state1(vctx, VISFX_INIT_D0013C, 0);
	visfx_reg(vctx, VISFX_OP_MARK, VISFX_OP_END);
	visfx_reg(vctx, VISFX_CLIP_REC, 0);
	visfx_state1(vctx, VISFX_INIT_D01208, 0);
	visfx_state1(vctx, VISFX_INIT_ZMAX, zword);
	visfx_state1(vctx, VISFX_INIT_E00408, VISFX_INIT_E00408_VAL);
	visfx_reg(vctx, VISFX_ENGINE_CTRL, 0);
	visfx_reg(vctx, VISFX_FC_MODE, 0);
	for (i = 1; i <= 4; i++)
		visfx_reg(vctx, VISFX_ZBUF(i), 0);
	visfx_reg(vctx, VISFX_ZCLEAR, zword);
	visfx_state1(vctx, VISFX_INIT_8E5290, 0x20);
	visfx_state1(vctx, VISFX_INIT_8E52E0, 0);
	visfx_state1(vctx, VISFX_INIT_8E5070, 0);

	/* legoInitGaState from the interlock on */
	visfx_out(vctx, VISFX_PKT_REPEAT(3, VISFX_RAST_CULL_PRE));
	for (i = 0; i < 3; i++)
		visfx_out(vctx, zero3[i]);
	visfx_reg(vctx, VISFX_RAST_CULL, VISFX_RCULL_NOT_POLYGON);
	for (i = 0; i < 3; i++)
		visfx_state1(vctx, VISFX_RAST_PARAMS + 4 * i, rast_params[i]);
	visfx_reg(vctx, VISFX_GA_POLYMODE, VISFX_POLY_BASE);
	visfx_reg(vctx, VISFX_GA_LIGHT_FOG, VISFX_LF_BASE);
	visfx_reg(vctx, VISFX_RAST_CULL_PRE, 0);
	visfx_reg(vctx, VISFX_GA_RAST, VISFX_RAST_BASE);
	visfx_state1(vctx, VISFX_GA_EDGEFLAG, 1);
	visfx_state1(vctx, VISFX_INIT_CB4000, 0);
	visfx_reg(vctx, VISFX_GA_DEPTH_RANGE, 0);
	visfx_reg(vctx, VISFX_GA_DEPTH_RANGE + 4, visfx_fui(vctx->zmax));
	visfx_state1(vctx, VISFX_GA_SNAP_NEG, 0xcbc00000);
	visfx_state1(vctx, VISFX_GA_SNAP_POS, 0x4bc00000);
	visfx_state1(vctx, VISFX_GA_SUBPIX, visfx_fui(16.0f));
	visfx_state1(vctx, VISFX_GA_SUBPIX_INV, visfx_fui(0.125f));
	visfx_state1(vctx, VISFX_INIT_C80774, 0x00330401);
	visfx_state1(vctx, VISFX_INIT_C80778, 1);
	visfx_state1(vctx, VISFX_INIT_C80E7C, 0x34000000);
	for (i = 0; i < 8; i++)
		visfx_state1(vctx, VISFX_INIT_ONES + 4 * i, visfx_fui(1.0f));
	visfx_out(vctx, VISFX_PKT(4, VISFX_GA_TEX4));
	for (i = 0; i < 4; i++)
		visfx_out(vctx, tex[i]);
}

void visfx_update_fallbacks(struct gl_context *ctx)
{
	struct visfx_context *vctx = visfx_context(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	const bool ds_hw = visfx_fb_card_ds(vctx, fb) != NULL;
	struct visfx_renderbuffer *targets[VISFX_MAX_TARGETS];
	unsigned fb_bits = 0, i;

	if (!visfx_has_draw(vctx))
		fb_bits |= VISFX_FB_NOHW;
	if (!visfx_fb_card_targets(vctx, fb, targets))
		fb_bits |= VISFX_FB_TARGET;
	if (ctx->RenderMode != GL_RENDER)
		fb_bits |= VISFX_FB_RENDERMODE;
	if (ctx->Texture._MaxEnabledTexImageUnit >= 0 && !visfx_tex_hw_ok(ctx))
		fb_bits |= VISFX_FB_TEXTURE;
	if (ctx->Light.Enabled && ctx->Light.Model.TwoSide && !visfx_light_hw_ok(ctx))
		fb_bits |= VISFX_FB_TWOSIDE;
	/* the card fogs by the eye distance only */
	if (ctx->Fog.Enabled &&
	    (!visfx_has(vctx, VISFX_F_FOG) || ctx->Fog.FogCoordinateSource != GL_FRAGMENT_DEPTH_EXT))
		fb_bits |= VISFX_FB_FOG;
	if (_mesa_stencil_is_enabled(ctx) && (!ds_hw || !visfx_stencil_hw_ok(ctx)))
		fb_bits |= VISFX_FB_STENCIL;
	if (ctx->Depth.Test && fb && fb->Visual.depthBits && !ds_hw)
		fb_bits |= VISFX_FB_DEPTH;
	if (ctx->Scissor.EnableFlags && !visfx_has(vctx, VISFX_F_SCISSOR))
		fb_bits |= VISFX_FB_SCISSOR;
	if (!visfx_blend_ok(ctx))
		fb_bits |= VISFX_FB_BLEND;
	if (ctx->Polygon.CullFlag && !visfx_has(vctx, VISFX_F_CULL))
		fb_bits |= VISFX_FB_CULL;
	/* outlines on the card without edge flag words: only with all edge flags set (inferred) */
	if ((ctx->Polygon.FrontMode != GL_FILL || ctx->Polygon.BackMode != GL_FILL) &&
	    (ctx->Current.Attrib[VERT_ATTRIB_EDGEFLAG][0] != 1.0f ||
	     (ctx->Array.VAO->Enabled & VERT_BIT_EDGEFLAG)))
		fb_bits |= VISFX_FB_UNFILLED;
	if (ctx->Polygon.StippleFlag && !visfx_has(vctx, VISFX_F_STIPPLE))
		fb_bits |= VISFX_FB_STIPPLE;
	if (_mesa_need_secondary_color(ctx))
		fb_bits |= VISFX_FB_SPECULAR;
	if (ctx->Line.SmoothFlag && ctx->Line.Width > 1.5f)
		fb_bits |= VISFX_FB_SMOOTH_WIDE;

	vctx->fallback = fb_bits;
	if (!vctx->debug || !(fb_bits & ~vctx->fallback_seen))
		return;
	for (i = 0; i < VISFX_FB_NBITS; i++)
		if (fb_bits & ~vctx->fallback_seen & (1u << i))
			fprintf(stderr, "visfx: software path: %s\n", visfx_fb_names[i]);
	vctx->fallback_seen |= fb_bits;
}

static void visfx_invalidate_state(struct gl_context *ctx)
{
	const GLbitfield new_state = ctx->NewState;

	if (new_state & (_NEW_BUFFERS | _NEW_SCISSOR | _NEW_VIEWPORT))
		_mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);
	_swrast_InvalidateState(ctx, new_state);
	_swsetup_InvalidateState(ctx, new_state);
	_tnl_InvalidateState(ctx, new_state);
	visfx_update_fallbacks(ctx);
}

void visfx_init_state_funcs(struct dd_function_table *functions)
{
	functions->UpdateState = visfx_invalidate_state;
}
