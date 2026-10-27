/*
 * Elite3D geometry engine: the float processors running Sun's microcode
 * transform, light and clip the vertices.  Commands, headers and vertex
 * routing as Sun's oglSUNWafb.so.8 drives them.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "main/mtypes.h"
#include "main/macros.h"
#include "main/viewport.h"
#include "main/framebuffer.h"
#include "main/texobj.h"
#include "math/m_matrix.h"
#include "tnl/t_context.h"
#include "swrast/s_context.h"
#include "program/prog_instruction.h"
#include "util/u_math.h"
#include <float.h>

#include "drm-uapi/ffb_drm.h"
#include "ffb_context.h"
#include "ffb_xmesa.h"
#include "ffb_afb.h"
#include "ffb_tris.h"

/* Float processor commands */
#define AFB_CMD_MC_TO_CC	0x50
#define AFB_CMD_CC_TO_DC	0x52
#define AFB_CMD_CC_TO_EC	0x53
#define AFB_CMD_NORMAL_MAT	0x54
#define AFB_CMD_DC_TO_EYE	0x55
#define AFB_CMD_EYE_DIR_POS	0x57
#define AFB_CMD_EYE		0x59
#define AFB_CMD_MAT_FRONT	0x60
#define AFB_CMD_MAT_BACK	0x61
#define AFB_CMD_MAT_FRONT_EXT	0x62
#define AFB_CMD_MAT_BACK_EXT	0x63
#define AFB_CMD_COLOR_MAT	0x64
#define AFB_CMD_LIGHTING	0x65
#define AFB_CMD_LIGHT		0x66
#define AFB_CMD_LIGHT_POS	0x67
#define AFB_CMD_LIGHT_LIST	0x68
#define AFB_CMD_CLIP_ENABLE	0x69
#define AFB_CMD_CLIP_PLANE	0x6a
#define AFB_CMD_CLIP_COUNT	0x6b
#define AFB_CMD_POINT_RADIUS	0x6d
#define AFB_CMD_MINMAG		0x6f
#define AFB_CMD_TWO_SIDE	0x70
#define AFB_CMD_CULL		0x71
#define AFB_CMD_TWO_SIDE2	0x72
#define AFB_CMD_PERSPECTIVE	0x73
#define AFB_CMD_TEX_HEADER	0x76
#define AFB_CMD_INF_VIEWER	0x77
#define AFB_CMD_SCENE_AMBIENT	0x78
#define AFB_CMD_VP_X		0x7a
#define AFB_CMD_VP_Y		0x7b
#define AFB_CMD_POLY_OFFSET	0x7f

/* Primitive header bits */
#define AFB_PRIM_POINT		0x15754
#define AFB_PRIM_LINE		0x15755
#define AFB_PRIM_TRI		0x15756
#define AFB_PRIM_QUAD		0x15757
#define AFB_PRIM_STATE_MASK	0x6018
#define AFB_PRIM_UNLIT		0x10
#define AFB_PRIM_LIT		0x18
#define AFB_PRIM_ON		0x4000
#define AFB_PRIM_NORMALIZE	0x2000
#define AFB_PRIM_CW		0x0800
#define AFB_PRIM_TEXTURED	0x1066		/* facing from the code words */

/* Vertex sequencing */
#define AFB_XHR_POINTS		0x1
#define AFB_XHR_LIST		0x3
#define AFB_XHR_STRIP		0x7
#define AFB_XHR_FAN		0xb

/* Raster primitive kinds */
#define AFB_RASTER_POINT	0x01000010
#define AFB_RASTER_BIG_POINT	0x02000012
#define AFB_RASTER_LINE		0x03040014
#define AFB_RASTER_AA_LINE	0x000c0000
#define AFB_RASTER_FILL		0x04000016
#define AFB_RASTER_TEXTURED	0x05000017
#define AFB_RASTER_FILL_OFFSET	0x04000011
#define AFB_RASTER_POLY_LINE	0x0300000c
#define AFB_RASTER_POLY_POINT	0x0100000e

#define AFB_SHADE_FLAT		0x1800
#define AFB_SHADE_FLAT_FIRST	0x11800

#define AFB_S14_ONE		0x3fff0000

/* Stream formats: routing codes, words per vertex.  The C3 formats leave
 * out alpha like Sun's GL_C3F_V3F, the alpha register holds 1.0.
 */
enum afb_fmt { AFB_FMT_CV, AFB_FMT_NV, AFB_FMT_CNV, AFB_FMT_C3V, AFB_FMT_C3NV };

#define AFB_REG_ALPHA		0x101c		/* alpha attribute word */

static const struct {
	uint32_t fco[3];
	unsigned words;
} afb_fmts[] = {
	[AFB_FMT_CV] = { { 0x04050607, 0x01024300, 0 }, 7 },
	[AFB_FMT_NV] = { { 0x08090a01, 0x02430000, 0 }, 6 },
	[AFB_FMT_CNV] = { { 0x04050607, 0x08090a01, 0x02430000 }, 10 },
	[AFB_FMT_C3V] = { { 0x04050601, 0x02430000, 0 }, 6 },
	[AFB_FMT_C3NV] = { { 0x04050608, 0x090a0102, 0x43000000 }, 9 },
};

static inline unsigned afb_fmt_colors(enum afb_fmt f)
{
	return f == AFB_FMT_NV ? 0 : f >= AFB_FMT_C3V ? 3 : 4;
}

static inline bool afb_fmt_normal(enum afb_fmt f)
{
	return f == AFB_FMT_NV || f == AFB_FMT_CNV || f == AFB_FMT_C3NV;
}

static uint32_t afb_f(float f)
{
	union { float f; uint32_t u; } v = { f };

	return v.u;
}

/* Signed 1.14 in the upper half */
static uint32_t afb_s14(float v)
{
	float f = CLAMP(v * 16384.0f, -16383.0f, 16383.0f);

	return (uint32_t) ((int32_t) f << 16);
}

/* Color, 1.0 is 0x3fff0000 */
static uint32_t afb_c30(float c)
{
	return (uint32_t) (int32_t) (CLAMP(c, 0.0f, 1.0f) * 1073676288.0f);
}

/* Exponent format of shininess and spot exponent */
static uint32_t afb_exp(float x)
{
	uint32_t i = (uint32_t) (CLAMP(x, 0.0f, 127.984375f) * 65536.0f);
	int k = 7;

	while (!(i & 0x400000) && k > 0) {
		i <<= 1;
		k--;
	}
	return ((uint32_t) k << 16) | ((i << 9) & 0xfff80000);
}

static void afb_norm3(float *v)
{
	float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);

	if (l > 0.0f) {
		v[0] /= l;
		v[1] /= l;
		v[2] /= l;
	}
}

static void afb_cmd(ffbContextPtr fmesa, uint32_t op, unsigned n,
		    const uint32_t *w)
{
	uint32_t *p = ffb_cmdbuf_packet(&fmesa->cmdbuf, FFB_PKT_FLOAT, n + 1);

	if (!p)
		return;
	p[0] = op;
	memcpy(p + 1, w, n * sizeof(uint32_t));
}

static bool afb_ortho(const struct gl_context *ctx)
{
	const GLfloat *m = ctx->ProjectionMatrixStack.Top->m;

	return m[3] == 0.0f && m[7] == 0.0f && m[11] == 0.0f && m[15] == 1.0f;
}

static void afb_cmd1(ffbContextPtr fmesa, uint32_t op, uint32_t w)
{
	afb_cmd(fmesa, op, 1, &w);
}

static void afb_emit_xform(struct gl_context *ctx)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	GLmatrix *mv = ctx->ModelviewMatrixStack.Top;
	uint32_t w[16], i;
	float n[9], s;

	for (i = 0; i < 16; i++)
		w[i] = afb_f(ctx->_ModelProjectMatrix.m[i]);
	afb_cmd(fmesa, AFB_CMD_MC_TO_CC, 16, w);

	/* Normals by the inverse transpose, the largest column scaled to 1 */
	_math_matrix_analyse(mv);
	n[0] = mv->inv[0]; n[1] = mv->inv[4]; n[2] = mv->inv[8];
	n[3] = mv->inv[1]; n[4] = mv->inv[5]; n[5] = mv->inv[9];
	n[6] = mv->inv[2]; n[7] = mv->inv[6]; n[8] = mv->inv[10];
	s = MAX3(n[0] * n[0] + n[1] * n[1] + n[2] * n[2],
		 n[3] * n[3] + n[4] * n[4] + n[5] * n[5],
		 n[6] * n[6] + n[7] * n[7] + n[8] * n[8]);
	s = s > 0.0f ? 1.0f / sqrtf(s) : 1.0f;
	for (i = 0; i < 9; i++)
		w[i] = afb_s14(n[i] * s);
	afb_cmd(fmesa, AFB_CMD_NORMAL_MAT, 9, w);

	/* Eye direction and position in object space */
	w[0] = afb_f(mv->inv[8]);
	w[1] = afb_f(mv->inv[9]);
	w[2] = afb_f(mv->inv[10]);
	w[3] = afb_f(mv->inv[12]);
	w[4] = afb_f(mv->inv[13]);
	w[5] = afb_f(mv->inv[14]);
	afb_cmd(fmesa, AFB_CMD_EYE_DIR_POS, 6, w);
}

static void afb_emit_projection(struct gl_context *ctx)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	GLmatrix *proj = ctx->ProjectionMatrixStack.Top;
	uint32_t w[16], i;

	_math_matrix_analyse(proj);
	for (i = 0; i < 16; i++)
		w[i] = afb_f(proj->inv[i]);
	afb_cmd(fmesa, AFB_CMD_CC_TO_EC, 16, w);
	afb_cmd1(fmesa, AFB_CMD_PERSPECTIVE, !afb_ortho(ctx));
}

/* Screen coordinates, y top to bottom, depth range in [0, 1] */
static void afb_emit_viewport(struct gl_context *ctx)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	const struct gl_framebuffer *fb = ctx->DrawBuffer;
	const struct gl_viewport_attrib *vp = &ctx->ViewportArray[0];
	float scale[3], translate[3];
	uint32_t w[6], full;

	_mesa_get_viewport_xform(ctx, 0, scale, translate);
	w[0] = afb_f(scale[0]);
	w[1] = afb_f(-scale[1]);
	w[2] = afb_f(scale[2]);
	/* the subpixel bias of the host path */
	w[3] = afb_f(translate[0] + fmesa->draw_x + SUBPIXEL_X);
	w[4] = afb_f((GLfloat) fb->Height - translate[1] + fmesa->draw_y + SUBPIXEL_Y);
	w[5] = afb_f(translate[2]);
	afb_cmd(fmesa, AFB_CMD_CC_TO_DC, 6, w);

	full = (GLuint) vp->Width == fb->Width && (GLuint) vp->Height == fb->Height;
	afb_cmd1(fmesa, AFB_CMD_VP_X, full);
	afb_cmd1(fmesa, AFB_CMD_VP_Y, full);
}

static void afb_emit_material(ffbContextPtr fmesa, uint32_t op, uint32_t op_ext,
			      const struct gl_material *mat, unsigned face,
			      const float *ambient)
{
	static const unsigned attr[2][4] = {
		{ MAT_ATTRIB_FRONT_EMISSION, MAT_ATTRIB_FRONT_AMBIENT,
		  MAT_ATTRIB_FRONT_DIFFUSE, MAT_ATTRIB_FRONT_SPECULAR },
		{ MAT_ATTRIB_BACK_EMISSION, MAT_ATTRIB_BACK_AMBIENT,
		  MAT_ATTRIB_BACK_DIFFUSE, MAT_ATTRIB_BACK_SPECULAR },
	};
	uint32_t w[12];
	unsigned i, c;

	for (i = 0; i < 4; i++)
		for (c = 0; c < 3; c++)
			w[i * 3 + c] = afb_c30(mat->Attrib[attr[face][i]][c]);
	afb_cmd(fmesa, op, 12, w);

	w[0] = afb_f(ambient[0]);
	w[1] = afb_f(ambient[1]);
	w[2] = afb_f(ambient[2]);
	w[3] = afb_exp(mat->Attrib[face ? MAT_ATTRIB_BACK_SHININESS :
					  MAT_ATTRIB_FRONT_SHININESS][0]);
	afb_cmd(fmesa, op_ext, 4, w);
}

static uint32_t afb_color_material(const struct gl_context *ctx)
{
	unsigned face, prop;

	if (!ctx->Light.ColorMaterialEnabled)
		return 0;
	switch (ctx->Light.ColorMaterialFace) {
	case GL_FRONT: face = 1; break;
	case GL_BACK: face = 2; break;
	default: face = 3; break;
	}
	switch (ctx->Light.ColorMaterialMode) {
	case GL_EMISSION: prop = 0; break;
	case GL_AMBIENT: prop = 1; break;
	case GL_DIFFUSE: prop = 2; break;
	case GL_SPECULAR: prop = 3; break;
	default:
		return face << 12;	/* ambient and diffuse */
	}
	return face << 14 | prop << 12;
}

/* Lights in list order, directional before positional ones */
static void afb_emit_lights(struct gl_context *ctx)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	const struct gl_light_attrib *la = &ctx->Light;
	unsigned order[MAX_LIGHTS], ndir = 0, npos = 0, n, k, i, kp = 0;
	uint64_t types = ~0ull;
	float ambient[3];
	uint32_t w[16], mode;

	ambient[0] = la->Model.Ambient[0];
	ambient[1] = la->Model.Ambient[1];
	ambient[2] = la->Model.Ambient[2];

	if (la->Enabled) {
		for (i = 0; i < MAX_LIGHTS; i++)
			if ((la->_EnabledLights & (1u << i)) &&
			    la->LightSource[i].EyePosition[3] == 0.0f)
				order[ndir++] = i;
		for (i = 0; i < MAX_LIGHTS; i++)
			if ((la->_EnabledLights & (1u << i)) &&
			    la->LightSource[i].EyePosition[3] != 0.0f)
				order[ndir + npos++] = i;
	}
	n = ndir + npos;

	for (k = 0; k < n; k++) {
		const struct gl_light_uniforms *ls = &la->LightSource[order[k]];
		const bool positional = k >= ndir;
		/* the spot factor of a directional light is the same everywhere */
		const float sp = positional ? 1.0f : la->Light[order[k]]._VP_inf_spot_attenuation;
		float L[3], H[3];
		unsigned c;

		memset(w, 0, sizeof(w));
		w[0] = 12 * k;
		if (!positional) {
			L[0] = ls->EyePosition[0];
			L[1] = ls->EyePosition[1];
			L[2] = ls->EyePosition[2];
			afb_norm3(L);
			H[0] = L[0];
			H[1] = L[1];
			H[2] = L[2] + 1.0f;
			afb_norm3(H);
			for (c = 0; c < 3; c++) {
				w[1 + c] = afb_s14(L[c]);
				w[4 + c] = afb_s14(H[c]);
				ambient[c] += ls->Ambient[c] * sp;
			}
		}
		for (c = 0; c < 3; c++) {
			w[7 + c] = afb_c30(ls->Diffuse[c] * sp);
			w[10 + c] = afb_c30(ls->Specular[c] * sp);
		}
		afb_cmd(fmesa, AFB_CMD_LIGHT, 13, w);

		types &= ~(3ull << (2 * k));
		types |= (positional ? 2ull : 1ull) << (2 * k);
		if (positional) {
			const float iw = 1.0f / ls->EyePosition[3];
			float d[3] = { ls->SpotDirection[0], ls->SpotDirection[1],
				       ls->SpotDirection[2] };

			afb_norm3(d);
			w[0] = 15 * kp++;
			w[1] = ls->SpotCutoff != 180.0f ? 3 : 2;
			for (c = 0; c < 3; c++) {
				w[2 + c] = afb_f(-d[c]);
				w[5 + c] = afb_f(ls->EyePosition[c] * iw);
				w[13 + c] = afb_f(ls->Ambient[c]);
			}
			w[8] = afb_f(ls->ConstantAttenuation);
			w[9] = afb_f(ls->LinearAttenuation);
			w[10] = afb_f(ls->QuadraticAttenuation);
			w[11] = afb_f(cosf(ls->SpotCutoff * (float) M_PI / 180.0f));
			w[12] = afb_exp(ls->SpotExponent);
			afb_cmd(fmesa, AFB_CMD_LIGHT_POS, 16, w);
		}
	}

	w[0] = npos;
	w[1] = 12 * n;
	w[2] = (uint32_t) (types >> 32);
	w[3] = n ? (uint32_t) types : 0xfffffffd;
	w[4] = ndir;
	afb_cmd(fmesa, AFB_CMD_LIGHT_LIST, 5, w);

	w[0] = afb_f(ambient[0]);
	w[1] = afb_f(ambient[1]);
	w[2] = afb_f(ambient[2]);
	afb_cmd(fmesa, AFB_CMD_SCENE_AMBIENT, 3, w);

	afb_emit_material(fmesa, AFB_CMD_MAT_FRONT, AFB_CMD_MAT_FRONT_EXT,
			  &la->Material, 0, ambient);
	afb_emit_material(fmesa, AFB_CMD_MAT_BACK, AFB_CMD_MAT_BACK_EXT,
			  &la->Material, 1, ambient);
	afb_cmd1(fmesa, AFB_CMD_COLOR_MAT, afb_color_material(ctx));
	afb_cmd1(fmesa, AFB_CMD_TWO_SIDE, la->Enabled && la->Model.TwoSide);
	afb_cmd1(fmesa, AFB_CMD_TWO_SIDE2, la->Enabled && la->Model.TwoSide);

	mode = !la->Enabled ? 0 : n ? 3 : 1;
	if (mode == 3 && ctx->Transform.Normalize)
		mode |= 0x8;
	afb_cmd1(fmesa, AFB_CMD_LIGHTING, mode);

	/* lit alpha is the material diffuse alpha in FG */
	fmesa->afb.fg_alpha =
		(uint32_t) (CLAMP(la->Material.Attrib[MAT_ATTRIB_FRONT_DIFFUSE][3],
				  0.0f, 1.0f) * 255.0f) << 24;
}

/* State that stays at its default: infinite viewer */
static void afb_emit_fixed(ffbContextPtr fmesa)
{
	const uint32_t dc[5] = { 0, 0, 0, 0, AFB_S14_ONE };
	const uint32_t eye[6] = { 0, 0, afb_f(1.0f), 0, 0, afb_f(1.0f) };

	afb_cmd(fmesa, AFB_CMD_DC_TO_EYE, 5, dc);
	afb_cmd(fmesa, AFB_CMD_EYE, 6, eye);
	afb_cmd1(fmesa, AFB_CMD_INF_VIEWER, 1);
}

/* User clip planes in clip space, as tested on the hardware */
static void afb_emit_clip(struct gl_context *ctx)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	uint32_t w[5], k = 0, i, j;

	for (i = 0; i < ctx->Const.MaxClipPlanes; i++) {
		if (!(ctx->Transform.ClipPlanesEnabled & (1u << i)))
			continue;
		w[0] = 4 * k++;
		for (j = 0; j < 4; j++)
			w[1 + j] = afb_f(ctx->Transform._ClipUserPlane[i][j]);
		afb_cmd(fmesa, AFB_CMD_CLIP_PLANE, 5, w);
	}
	afb_cmd1(fmesa, AFB_CMD_CLIP_ENABLE, k != 0);
	afb_cmd1(fmesa, AFB_CMD_CLIP_COUNT, k);
}

/* Factor and units in normalized depth, 1600 units of 2^-28 as Sun */
static void afb_emit_offset(struct gl_context *ctx)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	uint32_t w[3];

	w[0] = afb_f(ctx->Polygon.OffsetFactor);
	/* the floats add this in window Z [0, 1]: two Z24 units per unit like
	 * the host path (DEPTH_SCALE in ffb_tris.c); Sun's 1600 / 2^28 is 100
	 */
	w[1] = afb_f(ctx->Polygon.OffsetUnits * 2.0f / 16777216.0f);
	switch (ctx->Polygon.FrontMode) {
	case GL_POINT: w[2] = ctx->Polygon.OffsetPoint; break;
	case GL_LINE: w[2] = ctx->Polygon.OffsetLine; break;
	default: w[2] = ctx->Polygon.OffsetFill; break;
	}
	afb_cmd(fmesa, AFB_CMD_POLY_OFFSET, 3, w);
}

static void afb_emit_state(struct gl_context *ctx)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	const GLuint dirty = fmesa->afb.dirty;

	if (dirty & AFB_DIRTY_FIXED)
		afb_emit_fixed(fmesa);
	if (dirty & AFB_DIRTY_XFORM)
		afb_emit_xform(ctx);
	if (dirty & AFB_DIRTY_CLIP)
		afb_emit_clip(ctx);
	if (dirty & AFB_DIRTY_PROJECTION)
		afb_emit_projection(ctx);
	if (dirty & AFB_DIRTY_VIEWPORT)
		afb_emit_viewport(ctx);
	if (dirty & AFB_DIRTY_LIGHT)
		afb_emit_lights(ctx);
	if (dirty & AFB_DIRTY_POLYGON) {
		uint32_t cull = 0;

		if (ctx->Polygon.CullFlag)
			cull = ctx->Polygon.CullFaceMode == GL_BACK ? 1 :
			       ctx->Polygon.CullFaceMode == GL_FRONT ? 2 : 3;
		afb_cmd1(fmesa, AFB_CMD_CULL, cull);
		afb_emit_offset(ctx);
	}
	if ((dirty & AFB_DIRTY_POINT) && ctx->Point.Size > 1.0f)
		afb_cmd1(fmesa, AFB_CMD_POINT_RADIUS,
			 afb_f(MIN2(ctx->Point.Size, 11.0f) * 0.5f));
	fmesa->afb.dirty = 0;
}

/* GL state the geometry engine renders like GL, fragment state aside */
static bool afb_geom_ok(struct gl_context *ctx)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);

	if (ctx->RenderMode != GL_RENDER ||
	    ctx->VertexProgram._Current || ctx->Query.CurrentOcclusionObject ||
	    (ctx->Transform.ClipPlanesEnabled & ~0x3fu) ||
	    ctx->Transform.DepthClampNear || ctx->Transform.DepthClampFar ||
	    ctx->Polygon.FrontMode != GL_FILL || ctx->Polygon.BackMode != GL_FILL)
		return false;
	if (ctx->Point.SmoothFlag || ctx->Point.Size > 11.0f ||
	    ctx->Point._Attenuated || ctx->Line.Width > 1.0f ||
	    fmesa->lpat == FFB_LPAT_BAD)
		return false;
	if (ctx->Light.Enabled &&
	    (ctx->Light.Model.LocalViewer || fmesa->blend_const ||
	     ctx->Light.Model.ColorControl != GL_SINGLE_COLOR))
		return false;
	return true;
}

static bool afb_state_ok(struct gl_context *ctx)
{
	return !FFB_CONTEXT(ctx)->bad_fragment_attrs && afb_geom_ok(ctx);
}

/* Vertex alpha reaches pixels only by blending, the alpha test or the
 * blended decal pass: the X byte of the color planes is the WID
 */
static enum afb_fmt afb_format(struct gl_context *ctx)
{
	const bool alpha = (ctx->Color.BlendEnabled & 1) || ctx->Color.AlphaEnabled ||
			   (ctx->Texture._MaxEnabledTexImageUnit >= 1 &&
			    ctx->Texture.FixedFuncUnit[1].EnvMode == GL_DECAL);

	if (!ctx->Light.Enabled)
		return alpha ? AFB_FMT_CV : AFB_FMT_C3V;
	if (!ctx->Light.ColorMaterialEnabled)
		return AFB_FMT_NV;
	return alpha ? AFB_FMT_CNV : AFB_FMT_C3NV;
}

/* Raster state of the primitive class: Z and color from the floats */
/* Raster class of a primitive type: PPC, raster kind, shading, FG alpha */
struct afb_class_state {
	uint32_t ppc, raster, shade, fg;
};

static void afb_class_compute(struct gl_context *ctx, GLenum mode,
			      struct afb_class_state *cs)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	const bool flat = ctx->Light.ShadeModel == GL_FLAT;
	uint32_t raster, shade = 0, ppc;
	bool vertex_alpha;

	cs->fg = fmesa->fg;

	switch (mode) {
	case GL_POINTS:
		raster = ctx->Point.Size > 1.0f ? AFB_RASTER_BIG_POINT :
						  AFB_RASTER_POINT;
		break;
	case GL_LINES:
	case GL_LINE_LOOP:
	case GL_LINE_STRIP:
		raster = AFB_RASTER_LINE |
			 (ctx->Line.SmoothFlag ? AFB_RASTER_AA_LINE : 0);
		shade = flat ? AFB_SHADE_FLAT : 0;
		break;
	default:
		switch (ctx->Polygon.FrontMode) {
		case GL_POINT:
			raster = AFB_RASTER_POLY_POINT;
			break;
		case GL_LINE:
			raster = AFB_RASTER_POLY_LINE;
			break;
		default:
			raster = ctx->Polygon.OffsetFill ? AFB_RASTER_FILL_OFFSET :
							   AFB_RASTER_FILL;
			break;
		}
		shade = !flat ? 0 : mode == GL_POLYGON ? AFB_SHADE_FLAT_FIRST :
							 AFB_SHADE_FLAT;
		break;
	}

	ppc = fmesa->ppc & ~(FFB_PPC_ZS_MASK | FFB_PPC_CS_MASK |
			     FFB_PPC_XS_MASK | FFB_PPC_ABE_MASK |
			     FFB_PPC_APE_MASK);
	ppc |= FFB_PPC_ZS_VAR | FFB_PPC_CS_VAR;
	ppc |= ((raster & 0x0f000000) == (AFB_RASTER_FILL & 0x0f000000) &&
		ctx->Polygon.StippleFlag) ?
	       FFB_PPC_APE_ENABLE : FFB_PPC_APE_DISABLE;
	vertex_alpha = !ctx->Light.Enabled ||
		       (ctx->Light.ColorMaterialEnabled &&
			(ctx->Light.ColorMaterialMode == GL_DIFFUSE ||
			 ctx->Light.ColorMaterialMode == GL_AMBIENT_AND_DIFFUSE));
	if ((ctx->Color.BlendEnabled & 1) || ctx->Color.AlphaEnabled) {
		ppc |= FFB_PPC_ABE_ENABLE;
		if (fmesa->blend_const || !vertex_alpha) {
			ppc |= FFB_PPC_XS_CONST;
			if (!fmesa->blend_const)
				cs->fg = fmesa->afb.fg_alpha;
		} else {
			ppc |= FFB_PPC_XS_VAR;
		}
	} else {
		ppc |= FFB_PPC_ABE_DISABLE | FFB_PPC_XS_WID;
	}
	cs->ppc = ppc;
	cs->raster = raster;
	cs->shade = shade;
}

static void afb_class(struct gl_context *ctx, GLenum mode)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	struct afb_class_state cs;

	afb_class_compute(ctx, mode, &cs);
	if (cs.fg != fmesa->fg) {
		fmesa->fg = cs.fg;
		FFB_MAKE_DIRTY(fmesa, FFB_STATE_FG);
	}
	if (cs.ppc != fmesa->ppc) {
		fmesa->ppc = cs.ppc;
		FFB_MAKE_DIRTY(fmesa, FFB_STATE_PPC);
	}
	/* the host path sets its own raster primitive state again */
	fmesa->raster_primitive = GL_POLYGON + 1;

	ffbPrimBegin(fmesa, 8);
	if (cs.raster != fmesa->afb.raster) {
		ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_RASTER, cs.raster);
		fmesa->afb.raster = cs.raster;
	}
	if (cs.shade != fmesa->afb.shade) {
		ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_SHADE, cs.shade);
		fmesa->afb.shade = cs.shade;
	}
}

static void afb_set_format(ffbContextPtr fmesa, enum afb_fmt fmt)
{
	unsigned i;

	if (fmesa->afb.fmt == fmt)
		return;
	for (i = 0; i < 3; i++)
		ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_FCO(i), afb_fmts[fmt].fco[i]);
	if (afb_fmt_colors(fmt) == 3)
		ffb_cmdbuf_reg(&fmesa->cmdbuf, AFB_REG_ALPHA, afb_f(1.0f));
	fmesa->afb.fmt = fmt;
}

static inline const GLfloat *
afb_attr(const GLvector4f *v, GLuint i)
{
	return (const GLfloat *) ((const GLubyte *) v->start + i * v->stride);
}

/* One vertex in the stream format, color and normal of vertex a */
static inline uint32_t *
afb_vertex(uint32_t *p, enum afb_fmt fmt, const GLvector4f *pos,
	   const GLvector4f *nrm, const GLvector4f *col, GLuint i, GLuint a)
{
	const GLfloat *v = afb_attr(pos, i);
	const unsigned nc = afb_fmt_colors(fmt);

	if (nc) {
		const GLfloat *c = afb_attr(col, a);

		*p++ = afb_f(c[0]);
		*p++ = afb_f(c[1]);
		*p++ = afb_f(c[2]);
		if (nc == 4)
			*p++ = afb_f(col->size > 3 ? c[3] : 1.0f);
	}
	if (afb_fmt_normal(fmt)) {
		const GLfloat *n = afb_attr(nrm, a);

		*p++ = afb_f(n[0]);
		*p++ = afb_f(n[1]);
		*p++ = afb_f(n[2]);
	}
	*p++ = afb_f(v[0]);
	*p++ = afb_f(v[1]);
	*p++ = afb_f(pos->size > 2 ? v[2] : 0.0f);
	return p;
}

/* Header and the vertices start..start+count, plus the first again */
static void afb_emit_run(struct gl_context *ctx, uint32_t prim, uint32_t xhr,
			 enum afb_fmt fmt, GLuint start, GLuint count,
			 bool close, const GLuint *elts)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
	const GLvector4f *pos = VB->AttribPtr[_TNL_ATTRIB_POS];
	const GLvector4f *nrm = VB->AttribPtr[_TNL_ATTRIB_NORMAL];
	const GLvector4f *col = VB->AttribPtr[_TNL_ATTRIB_COLOR0];
	const unsigned nw = afb_fmts[fmt].words;
	const GLuint total = count + (close ? 1 : 0);
	GLuint j = 0;

	ffbPrimBegin(fmesa, 2 + 3 + total * nw);
	afb_set_format(fmesa, fmt);
	ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_PRIM, prim);
	ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_XHR, xhr);

	while (j < total) {
		const GLuint n = MIN2(total - j, 0xfff0 / nw);
		uint32_t *p = ffb_cmdbuf_packet(&fmesa->cmdbuf, FFB_PKT_STREAM, n * nw);
		GLuint e;

		if (!p)
			return;
		for (e = 0; e < n; e++, j++) {
			GLuint k = start + (j < count ? j : 0);

			k = elts ? elts[k] : k;
			p = afb_vertex(p, fmt, pos, nrm, col, k, k);
		}
	}
}

static void afb_emit_prim(struct gl_context *ctx, const struct _mesa_prim *pr,
			  enum afb_fmt fmt, uint32_t bits, const GLuint *elts)
{
	GLuint i;

	switch (pr->mode) {
	case GL_POINTS:
		afb_emit_run(ctx, (AFB_PRIM_POINT & ~AFB_PRIM_STATE_MASK) | bits,
			     AFB_XHR_POINTS, fmt, pr->start, pr->count, false, elts);
		break;
	case GL_LINES:
		/* separate segments restart with a header */
		for (i = 0; i + 1 < pr->count; i += 2)
			afb_emit_run(ctx, (AFB_PRIM_LINE & ~AFB_PRIM_STATE_MASK) | bits,
				     AFB_XHR_POINTS, fmt, pr->start + i, 2, false, elts);
		break;
	case GL_LINE_LOOP:
	case GL_LINE_STRIP:
		afb_emit_run(ctx, (AFB_PRIM_LINE & ~AFB_PRIM_STATE_MASK) | bits,
			     AFB_XHR_POINTS, fmt, pr->start, pr->count,
			     pr->mode == GL_LINE_LOOP && pr->end && pr->count > 2,
			     elts);
		break;
	case GL_TRIANGLES:
		afb_emit_run(ctx, (AFB_PRIM_TRI & ~AFB_PRIM_STATE_MASK) | bits,
			     AFB_XHR_LIST, fmt, pr->start, pr->count - pr->count % 3,
			     false, elts);
		break;
	case GL_TRIANGLE_STRIP:
		afb_emit_run(ctx, (AFB_PRIM_TRI & ~AFB_PRIM_STATE_MASK) | bits,
			     AFB_XHR_STRIP, fmt, pr->start, pr->count, false, elts);
		break;
	case GL_TRIANGLE_FAN:
	case GL_POLYGON:
		afb_emit_run(ctx, (AFB_PRIM_TRI & ~AFB_PRIM_STATE_MASK) | bits,
			     AFB_XHR_FAN, fmt, pr->start, pr->count, false, elts);
		break;
	case GL_QUADS:
		afb_emit_run(ctx, (AFB_PRIM_QUAD & ~AFB_PRIM_STATE_MASK) | bits,
			     AFB_XHR_LIST, fmt, pr->start, pr->count & ~3u, false, elts);
		break;
	case GL_QUAD_STRIP:
		afb_emit_run(ctx, (AFB_PRIM_QUAD & ~AFB_PRIM_STATE_MASK) | bits,
			     AFB_XHR_STRIP, fmt, pr->start, pr->count & ~1u, false, elts);
		break;
	default:
		break;
	}
}


/*
 * Texturing: the texture unit samples one 17x17 texel tile (16x16 plus a
 * border row and column for bilinear filtering, followed by the coarser
 * levels of the same area for mipmapping) from a double buffered tile
 * memory.  As Sun's library does it: triangles are split at the tile
 * boundaries of one base level per batch, the pieces are grouped per tile,
 * each tile is built from the texture image, downloaded, and followed by
 * its triangles with tile relative s,t.
 */
#define AFB_TILE		16
#define AFB_TILE_LINE		15		/* texels per 60 byte line */
#define AFB_TEXFMT_RGBA8888	0x1400		/* 15 texels per 60 byte line */
#define AFB_TEXFMT_RGBA4	0x1000		/* 16 bit formats: 30 per line */
#define AFB_TEXFMT_RGB5A1	0x0e00
#define AFB_TEXFMT_LA88		0x0c00
#define AFB_TEXFMT_L8		0x0200		/* 8 bit formats: 60 per line */
#define AFB_TEXFMT_A8		0x0000

struct afb_hwfmt {
	uint32_t code, bpt;		/* register code, bytes per texel */
};
#if UTIL_ARCH_LITTLE_ENDIAN
#define AFB_TEXFMT_RGBX		MESA_FORMAT_R8G8B8X8_UNORM
#else
#define AFB_TEXFMT_RGBX		MESA_FORMAT_X8B8G8R8_UNORM
#endif

/* Textured vertices: code word, x, y, z, [r, g, b, a], [nx, ny, nz], s, t */
static const struct {
	uint32_t fco[4];
	unsigned words;
} afb_tex_fmts[] = {
	[AFB_FMT_CV] = { { 0x20010203, 0x04050607, 0x0b4c0000, 0 }, 10 },
	[AFB_FMT_NV] = { { 0x20010203, 0x08090a0b, 0x4c000000, 0 }, 9 },
	[AFB_FMT_CNV] = { { 0x20010203, 0x04050607, 0x08090a0b, 0x4c000000 }, 13 },
	[AFB_FMT_C3V] = { { 0x20010203, 0x0405060b, 0x4c000000, 0 }, 9 },
	[AFB_FMT_C3NV] = { { 0x20010203, 0x04050608, 0x090a0b4c, 0 }, 12 },
};

/* Attributes of a split vertex: position, color, normal, s, t (texels) */
#define AFB_TV_X	0
#define AFB_TV_R	3
#define AFB_TV_NX	7
#define AFB_TV_S	10
#define AFB_TV_T	11
#define AFB_TV_U1	12		/* lightmap unit s, t */
#define AFB_TV_V1	13
#define AFB_TV_W	14		/* clip w, for the level of detail */
#define AFB_TV_CX	16		/* clip coordinates x, y, z, w */
#define AFB_TV_N	20		/* rows of 8 byte multiples: aligned copies */
#define AFB_TV_K	AFB_TV_CX	/* attributes kept after view clipping */
#define AFB_POLY_MAX	16		/* a triangle clipped twice by cells */

/* Piece keys: base level, then tile row and column of that level */
#define AFB_KEY(L, tx, ty)	((uint32_t) (L) << 28 | (uint32_t) (ty) << 14 | (tx))
#define AFB_KEY_L(k)		((k) >> 28)
#define AFB_KEY_TX(k)		((k) & 0x3fff)
#define AFB_KEY_TY(k)		((k) >> 14 & 0x3fff)

/* A piece: the convex part of a triangle in one tile cell, sent as a fan */
struct afb_tex_key {
	uint32_t key, first, count;
};

static const struct gl_texture_object *afb_tex_obj(const struct gl_context *ctx)
{
	return ctx->Texture.Unit[0]._Current;
}

static const struct gl_sampler_object *afb_tex_samp(const struct gl_context *ctx)
{
	const struct gl_texture_unit *u = &ctx->Texture.Unit[0];

	return u->Sampler ? u->Sampler : &u->_Current->Sampler;
}

static bool afb_tex_wrap_ok(GLenum wrap)
{
	return wrap == GL_REPEAT || wrap == GL_CLAMP || wrap == GL_CLAMP_TO_EDGE;
}

static bool afb_tex_image_ok(const struct gl_texture_image *img)
{
	if (!img || img->Border || img->Depth != 1 ||
	    !util_is_power_of_two_nonzero(img->Width) ||
	    !util_is_power_of_two_nonzero(img->Height) ||
	    !swrast_texture_image_const(img)->ImageSlices ||
	    !swrast_texture_image_const(img)->ImageSlices[0])
		return false;
	switch (img->TexFormat) {
	case MESA_FORMAT_RGBA_UNORM8:
		return img->_BaseFormat == GL_RGBA || img->_BaseFormat == GL_RGB;
	case AFB_TEXFMT_RGBX:
		return img->_BaseFormat == GL_RGB;
	case MESA_FORMAT_L_UNORM8:
		return img->_BaseFormat == GL_LUMINANCE;
	case MESA_FORMAT_A_UNORM8:
		return img->_BaseFormat == GL_ALPHA;
	case MESA_FORMAT_I_UNORM8:
		return img->_BaseFormat == GL_INTENSITY;
	case MESA_FORMAT_LA_UNORM8:
		return img->_BaseFormat == GL_LUMINANCE_ALPHA;
	default:
		return false;
	}
}

/*
 * A second unit modulating the first (lightmaps) is sampled at the piece
 * vertices into the vertex color: the pieces are split at 16 texel tile
 * boundaries, about the lightmap texel spacing, which approximates the
 * filtered lightmap.  Unlit only, base level, no texture matrix.
 */
static bool afb_lightmap_ok(struct gl_context *ctx)
{
	const struct gl_texture_unit *u = &ctx->Texture.Unit[1];
	const struct gl_texture_object *obj = u->_Current;
	const struct gl_fixedfunc_texture_unit *fu = &ctx->Texture.FixedFuncUnit[1];
	const struct gl_sampler_object *samp;

	if (!obj || obj->Target != GL_TEXTURE_2D || !obj->_BaseComplete ||
	    obj->Attrib._Swizzle != SWIZZLE_NOOP || fu->TexGenEnabled ||
	    fu->EnvMode != GL_MODULATE || ctx->Light.Enabled ||
	    (ctx->Texture._TexMatEnabled & ENABLE_TEXMAT(1)))
		return false;
	samp = u->Sampler ? u->Sampler : &obj->Sampler;
	return afb_tex_wrap_ok(samp->Attrib.WrapS) &&
	       afb_tex_wrap_ok(samp->Attrib.WrapT) &&
	       afb_tex_image_ok(obj->Image[0][obj->Attrib.BaseLevel]);
}

/*
 * A second unit decaling the first with the same size and coordinates
 * (fullbright skins) goes out as a second pass over the same pieces,
 * blended by its alpha: exactly GL_DECAL.
 */
static bool afb_decal_ok(struct gl_context *ctx)
{
	const struct gl_texture_object *o0 = ctx->Texture.Unit[0]._Current;
	const struct gl_texture_object *o1 = ctx->Texture.Unit[1]._Current;
	const struct gl_fixedfunc_texture_unit *fu = &ctx->Texture.FixedFuncUnit[1];
	const struct gl_sampler_object *s0, *s1;
	const struct gl_texture_image *i0, *i1;
	GLint lv;

	if (!o0 || !o1 || o1->Target != GL_TEXTURE_2D || !o1->_BaseComplete ||
	    o1->Attrib._Swizzle != SWIZZLE_NOOP || fu->TexGenEnabled ||
	    fu->EnvMode != GL_DECAL || (ctx->Texture._TexMatEnabled & 3))
		return false;
	s0 = ctx->Texture.Unit[0].Sampler ? ctx->Texture.Unit[0].Sampler : &o0->Sampler;
	s1 = ctx->Texture.Unit[1].Sampler ? ctx->Texture.Unit[1].Sampler : &o1->Sampler;
	i0 = o0->Image[0][o0->Attrib.BaseLevel];
	i1 = o1->Image[0][o1->Attrib.BaseLevel];
	if (!i0 || !i1 || i0->Width != i1->Width || i0->Height != i1->Height ||
	    (i1->_BaseFormat != GL_RGB && i1->_BaseFormat != GL_RGBA) ||
	    s1->Attrib.WrapS != s0->Attrib.WrapS || s1->Attrib.WrapT != s0->Attrib.WrapT ||
	    s1->Attrib.LodBias != 0.0f || s1->Attrib.MinLod > 0.0f ||
	    s1->Attrib.CompareMode != GL_NONE)
		return false;
	/* the same levels: pieces and base levels are shared */
	if ((s1->Attrib.MinFilter != GL_NEAREST && s1->Attrib.MinFilter != GL_LINEAR) !=
	    (s0->Attrib.MinFilter != GL_NEAREST && s0->Attrib.MinFilter != GL_LINEAR))
		return false;
	if (s1->Attrib.MinFilter != GL_NEAREST && s1->Attrib.MinFilter != GL_LINEAR &&
	    (!o1->_MipmapComplete ||
	     o1->_MaxLevel - o1->Attrib.BaseLevel != o0->_MaxLevel - o0->Attrib.BaseLevel))
		return false;
	for (lv = o1->Attrib.BaseLevel;
	     lv <= (s1->Attrib.MinFilter == GL_NEAREST || s1->Attrib.MinFilter == GL_LINEAR ?
		    o1->Attrib.BaseLevel : o1->_MaxLevel); lv++)
		if (!afb_tex_image_ok(o1->Image[0][lv]))
			return false;
	return true;
}

/* Texture state the texture unit renders like GL */
static bool afb_tex_state_ok(struct gl_context *ctx)
{
	const struct gl_texture_object *obj = afb_tex_obj(ctx);
	const struct gl_fixedfunc_texture_unit *fu = &ctx->Texture.FixedFuncUnit[0];
	const struct gl_sampler_object *samp;
	const struct gl_texture_image *img;
	const bool lm = ctx->Texture._EnabledCoordUnits == 3;
	GLenum env = fu->EnvMode;
	GLint lv;

	if (ctx->Texture._MaxEnabledTexImageUnit != (lm ? 1 : 0) ||
	    (ctx->Texture._EnabledCoordUnits != 1 && !lm) || !obj ||
	    obj->Target != GL_TEXTURE_2D || !obj->_BaseComplete ||
	    obj->Attrib._Swizzle != SWIZZLE_NOOP || fu->TexGenEnabled ||
	    ctx->Texture.Unit[0].LodBias != 0.0f)
		return false;
	if (env != GL_REPLACE && env != GL_MODULATE && env != GL_BLEND &&
	    env != GL_DECAL)
		return false;
	if (lm && ctx->Texture.FixedFuncUnit[1].EnvMode == GL_DECAL ? !afb_decal_ok(ctx) :
	    lm && ((env != GL_REPLACE && env != GL_MODULATE) || !afb_lightmap_ok(ctx)))
		return false;
	if (env == GL_DECAL && obj->Image[0][obj->Attrib.BaseLevel]->_BaseFormat != GL_RGB &&
	    obj->Image[0][obj->Attrib.BaseLevel]->_BaseFormat != GL_RGBA)
		return false;
	samp = afb_tex_samp(ctx);
	if (!afb_tex_wrap_ok(samp->Attrib.WrapS) ||
	    !afb_tex_wrap_ok(samp->Attrib.WrapT) ||
	    samp->Attrib.LodBias != 0.0f || samp->Attrib.MinLod > 0.0f ||
	    samp->Attrib.CompareMode != GL_NONE)
		return false;
	if (samp->Attrib.MinFilter != GL_NEAREST && samp->Attrib.MinFilter != GL_LINEAR &&
	    !obj->_MipmapComplete)
		return false;
	for (lv = obj->Attrib.BaseLevel; lv <= (samp->Attrib.MinFilter == GL_NEAREST ||
						 samp->Attrib.MinFilter == GL_LINEAR ?
						 obj->Attrib.BaseLevel : obj->_MaxLevel); lv++) {
		img = obj->Image[0][lv];
		if (!afb_tex_image_ok(img))
			return false;
	}
	return true;
}

/* Whether textured primitives can go to the texture unit with this state */
GLboolean ffbAfbTextureOk(struct gl_context *ctx)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);

	return fmesa->afb.tcl && afb_geom_ok(ctx) && afb_tex_state_ok(ctx);
}

/* Draws the texture path does not take: points, lines, w, materials, q */
GLboolean ffbAfbTextureVBOk(struct gl_context *ctx)
{
	struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
	GLuint i;

	if (VB->AttribPtr[_TNL_ATTRIB_POS]->size > 3 ||
	    VB->AttribPtr[_TNL_ATTRIB_TEX0]->size > 2 ||
	    (ctx->Texture._EnabledCoordUnits & 2 &&
	     VB->AttribPtr[_TNL_ATTRIB_TEX1]->size > 2))
		return GL_FALSE;
	for (i = 0; i < VB->PrimitiveCount; i++)
		if (VB->Primitive[i].count && VB->Primitive[i].mode < GL_TRIANGLES)
			return GL_FALSE;
	if (ctx->Light.Enabled)
		for (i = _TNL_FIRST_MAT; i <= _TNL_LAST_MAT; i++)
			if (VB->AttribPtr[i]->stride)
				return GL_FALSE;
	return GL_TRUE;
}

/* Texel of a level as A<<24 | B<<16 | G<<8 | R, wrap applied */
static inline uint32_t afb_texel(const struct gl_texture_image *img, GLint i,
				 GLint j, GLenum ws, GLenum wt, uint32_t border)
{
	const struct swrast_texture_image *swi = swrast_texture_image_const(img);
	const GLint w = img->Width, h = img->Height;
	const GLubyte *p;

	if (ws == GL_REPEAT)
		i &= w - 1;
	else if (ws == GL_CLAMP_TO_EDGE)
		i = CLAMP(i, 0, w - 1);
	else if (i < 0 || i >= w)
		return border;
	if (wt == GL_REPEAT)
		j &= h - 1;
	else if (wt == GL_CLAMP_TO_EDGE)
		j = CLAMP(j, 0, h - 1);
	else if (j < 0 || j >= h)
		return border;
	p = (const GLubyte *) swi->ImageSlices[0] + j * swi->RowStride;
	switch (img->_BaseFormat) {
	case GL_LUMINANCE:
		return 0xff000000 | p[i] * 0x010101u;
	case GL_ALPHA:
		return (uint32_t) p[i] << 24;
	case GL_INTENSITY:
		return p[i] * 0x01010101u;
	case GL_LUMINANCE_ALPHA:
		return (uint32_t) p[2 * i + 1] << 24 | p[2 * i] * 0x010101u;
	default:
		p += i * 4;
		/* RGBA bytes, RGB textures leave the last byte undefined */
		return (img->_BaseFormat == GL_RGBA ? (uint32_t) p[3] << 24 : 0xff000000) |
		       (uint32_t) p[2] << 16 | (uint32_t) p[1] << 8 | p[0];
	}
}

/* Level sample at normalized s, t as RGBA 0..1, bilinear or nearest */
static void afb_sample(const struct gl_texture_image *img, float s, float t,
		       bool linear, GLenum ws, GLenum wt, float *rgba)
{
	float x = s * img->Width, y = t * img->Height, fx, fy;
	uint32_t c[4];
	GLint i, j, k;

	if (!linear) {
		c[0] = afb_texel(img, (GLint) floorf(x), (GLint) floorf(y), ws, wt, 0);
		for (k = 0; k < 4; k++)
			rgba[k] = (float) (c[0] >> (8 * k) & 0xff) * (1.0f / 255.0f);
		return;
	}
	x -= 0.5f;
	y -= 0.5f;
	i = (GLint) floorf(x);
	j = (GLint) floorf(y);
	fx = x - i;
	fy = y - j;
	c[0] = afb_texel(img, i, j, ws, wt, 0);
	c[1] = afb_texel(img, i + 1, j, ws, wt, 0);
	c[2] = afb_texel(img, i, j + 1, ws, wt, 0);
	c[3] = afb_texel(img, i + 1, j + 1, ws, wt, 0);
	for (k = 0; k < 4; k++) {
		const float t0 = (float) (c[0] >> (8 * k) & 0xff), t1 = (float) (c[1] >> (8 * k) & 0xff);
		const float b0 = (float) (c[2] >> (8 * k) & 0xff), b1 = (float) (c[3] >> (8 * k) & 0xff);
		const float top = t0 + fx * (t1 - t0), bot = b0 + fx * (b1 - b0);

		rgba[k] = (top + fy * (bot - top)) * (1.0f / 255.0f);
	}
}

/*
 * The tile (tx, ty) of base level L: 17x17 texels, the column and row 16
 * from the neighbour tile (wrap rules at the texture edge), then levels
 * L+1.. of the same area as 9x9, 5x5, 3x3, 2x2.. blocks.  Textures smaller
 * than a tile are replicated over it.  Returns the words, padded to whole
 * 60 byte lines.
 */
/* 16 bit texels from A<<24 | B<<16 | G<<8 | R */
static inline uint32_t afb_texel16(uint32_t t, uint32_t code)
{
	if (code == AFB_TEXFMT_RGB5A1)
		return 0x8000 | (t >> 9 & 0x7c00) | (t >> 6 & 0x3e0) | (t >> 3 & 0x1f);
	if (code == AFB_TEXFMT_LA88)
		return (t >> 16 & 0xff00) | (t & 0xff);
	return (t >> 16 & 0xf000) | (t >> 12 & 0xf00) | (t >> 8 & 0xf0) | (t >> 4 & 0xf);
}

/* Tile texel format of an image: 16 bit RGB(A) unless ffb_tex32 or
 * sized with 8 or more bits per channel
 */
static struct afb_hwfmt afb_tex_hwfmt(const struct gl_texture_image *img, bool tex32)
{
	switch (img->InternalFormat) {
	case GL_RGB8:
	case GL_RGBA8:
	case GL_RGB10:
	case GL_RGB10_A2:
	case GL_RGB12:
	case GL_RGBA12:
	case GL_RGB16:
	case GL_RGBA16:
		tex32 = true;
		break;
	}
	switch (img->_BaseFormat) {
	case GL_LUMINANCE:
	case GL_INTENSITY:
		return (struct afb_hwfmt) { AFB_TEXFMT_L8, 1 };
	case GL_ALPHA:
		return (struct afb_hwfmt) { AFB_TEXFMT_A8, 1 };
	case GL_LUMINANCE_ALPHA:
		return (struct afb_hwfmt) { AFB_TEXFMT_LA88, 2 };
	case GL_RGB:
		return tex32 ? (struct afb_hwfmt) { AFB_TEXFMT_RGBA8888, 4 } :
			       (struct afb_hwfmt) { AFB_TEXFMT_RGB5A1, 2 };
	default:
		return tex32 ? (struct afb_hwfmt) { AFB_TEXFMT_RGBA8888, 4 } :
			       (struct afb_hwfmt) { AFB_TEXFMT_RGBA4, 2 };
	}
}

static unsigned afb_build_tile(const struct gl_texture_object *obj, GLint base,
			       GLint L, GLint ncoarse, GLint tx, GLint ty,
			       GLenum ws, GLenum wt, uint32_t border,
			       struct afb_hwfmt hwfmt, uint32_t *out)
{
	const struct gl_texture_image *img = obj->Image[0][base + L];
	const GLint sh_s = img->Width < AFB_TILE ? 4 - util_logbase2(img->Width) : 0;
	const GLint sh_t = img->Height < AFB_TILE ? 4 - util_logbase2(img->Height) : 0;
	unsigned n = 0, dim = AFB_TILE + 1;
	GLint r, c, k;

	for (r = 0; r <= AFB_TILE; r++)
		for (c = 0; c <= AFB_TILE; c++) {
			const GLint i = c < AFB_TILE ? (tx * AFB_TILE + c) >> sh_s :
				        (tx * AFB_TILE >> sh_s) + (AFB_TILE >> sh_s);
			const GLint j = r < AFB_TILE ? (ty * AFB_TILE + r) >> sh_t :
				        (ty * AFB_TILE >> sh_t) + (AFB_TILE >> sh_t);

			out[n++] = afb_texel(img, i, j, ws, wt, border);
		}
	for (k = 1; k <= ncoarse; k++) {
		const struct gl_texture_image *li = obj->Image[0][base + L + k];
		const GLint si = (tx * AFB_TILE) >> k, sj = (ty * AFB_TILE) >> k;

		dim = (dim >> 1) + 1;
		for (r = 0; r < (GLint) dim; r++)
			for (c = 0; c < (GLint) dim; c++)
				out[n++] = afb_texel(li, (si + c) >> sh_s, (sj + r) >> sh_t,
						     ws, wt, border);
	}
	/* linear texel stream, the first texel in the most significant bytes */
	if (hwfmt.bpt == 2) {
		for (r = 0; r < (GLint) n; r += 2)
			out[r / 2] = afb_texel16(out[r], hwfmt.code) << 16 |
				     (r + 1 < (GLint) n ? afb_texel16(out[r + 1], hwfmt.code) : 0);
		n = (n + 1) / 2;
	} else if (hwfmt.bpt == 1) {
		const unsigned sh = hwfmt.code == AFB_TEXFMT_A8 ? 24 : 0;

		for (r = 0; r < (GLint) n; r += 4) {
			uint32_t w = 0;

			for (c = 0; c < 4; c++)
				w |= (r + c < (GLint) n ? out[r + c] >> sh & 0xff : 0) << (24 - 8 * c);
			out[r / 4] = w;
		}
		n = (n + 3) / 4;
	}
	while (n % AFB_TILE_LINE)
		out[n++] = 0;
	return n;
}

/* Number of words a tile download needs at most: 17x17 + six coarser */
#define AFB_TILE_WORDS_MAX	(289 + 81 + 25 + 9 + 4 + 4 + 4 + AFB_TILE_LINE)

/*
 * Built tiles of a texture object, reused across batches and frames until
 * an image of the object is written or reallocated.  Keyed by base level
 * and tile; wrap, border, format and level count must match the batch.
 */
#define AFB_TILE_CACHE_BYTES	(32u << 20)	/* all objects of a screen */

struct afb_tile_cache {
	uint32_t ws, wt, border, code, base, nlev;
	uint32_t *key;			/* tile key + 1, 0 empty */
	uint32_t *off, *nw;
	unsigned cap, n;
	uint32_t *words;
	size_t used, size;		/* in words */
};

struct afb_tc_slot {
	const struct gl_texture_object *obj;
	struct afb_tile_cache *c;
};

struct afb_tile_caches {
	struct afb_tc_slot *slot;
	unsigned cap, n;
	size_t bytes;
};

static inline unsigned afb_hash(uintptr_t v, unsigned cap)
{
	return (unsigned) ((v * 0x9e3779b97f4a7c15ull) >> 40) & (cap - 1);
}

static void afb_tc_free(struct afb_tile_caches *m, struct afb_tile_cache *c)
{
	if (!c)
		return;
	m->bytes -= c->size * 4 + c->cap * 12;
	free(c->key);
	free(c->off);
	free(c->nw);
	free(c->words);
	free(c);
}

/* Remove the cache of obj, backward shift keeps the probe chains */
static void afb_tc_drop(struct afb_tile_caches *m, const struct gl_texture_object *obj)
{
	unsigned i, j, h;

	if (!m || !m->n)
		return;
	for (i = afb_hash((uintptr_t) obj, m->cap); m->slot[i].obj; i = (i + 1) & (m->cap - 1))
		if (m->slot[i].obj == obj)
			break;
	if (!m->slot[i].obj)
		return;
	afb_tc_free(m, m->slot[i].c);
	m->slot[i].obj = NULL;
	m->n--;
	for (j = (i + 1) & (m->cap - 1); m->slot[j].obj; j = (j + 1) & (m->cap - 1)) {
		h = afb_hash((uintptr_t) m->slot[j].obj, m->cap);
		if ((j > i && (h <= i || h > j)) || (j < i && h <= i && h > j)) {
			m->slot[i] = m->slot[j];
			m->slot[j].obj = NULL;
			i = j;
		}
	}
}

void ffbAfbFreeTileCaches(struct afb_tile_caches *m)
{
	unsigned i;

	if (!m)
		return;
	for (i = 0; i < m->cap; i++)
		if (m->slot[i].obj)
			afb_tc_free(m, m->slot[i].c);
	free(m->slot);
	free(m);
}

static bool afb_tc_grow_map(struct afb_tile_caches *m)
{
	const unsigned cap = m->cap ? 2 * m->cap : 64;
	struct afb_tc_slot *ns = calloc(cap, sizeof(*ns));
	unsigned i, j;

	if (!ns)
		return false;
	for (i = 0; i < m->cap; i++)
		if (m->slot[i].obj) {
			for (j = afb_hash((uintptr_t) m->slot[i].obj, cap); ns[j].obj;
			     j = (j + 1) & (cap - 1))
				;
			ns[j] = m->slot[i];
		}
	free(m->slot);
	m->slot = ns;
	m->cap = cap;
	return true;
}

/* The cache of obj for these parameters, emptied when they changed */
static struct afb_tile_cache *afb_tc_get(ffbScreenPrivate *scr,
					 const struct gl_texture_object *obj,
					 const uint32_t *param)
{
	struct afb_tile_caches *m = scr->tilecaches;
	struct afb_tile_cache *c;
	unsigned i;

	if (!m) {
		m = scr->tilecaches = calloc(1, sizeof(*m));
		if (!m)
			return NULL;
	}
	/* over budget: start over */
	if (m->bytes > AFB_TILE_CACHE_BYTES)
		for (i = 0; i < m->cap; i++)
			if (m->slot[i].obj) {
				afb_tc_free(m, m->slot[i].c);
				m->slot[i].obj = NULL;
				m->n--;
			}
	if ((m->n + 1) * 2 > m->cap && !afb_tc_grow_map(m))
		return NULL;
	for (i = afb_hash((uintptr_t) obj, m->cap); m->slot[i].obj; i = (i + 1) & (m->cap - 1))
		if (m->slot[i].obj == obj)
			break;
	c = m->slot[i].obj ? m->slot[i].c : NULL;
	if (c && memcmp(&c->ws, param, 6 * sizeof(uint32_t))) {
		afb_tc_free(m, c);
		c = NULL;
	}
	if (!c) {
		c = calloc(1, sizeof(*c));
		if (!c)
			return NULL;
		memcpy(&c->ws, param, 6 * sizeof(uint32_t));
		if (!m->slot[i].obj)
			m->n++;
		m->slot[i].obj = obj;
		m->slot[i].c = c;
	}
	return c;
}

static const uint32_t *afb_tile_find(const struct afb_tile_cache *c, uint32_t key,
				     unsigned *nwords)
{
	unsigned i;

	if (!c || !c->n)
		return NULL;
	for (i = afb_hash(key, c->cap); c->key[i]; i = (i + 1) & (c->cap - 1))
		if (c->key[i] == key + 1) {
			*nwords = c->nw[i];
			return c->words + c->off[i];
		}
	return NULL;
}

static void afb_tile_put(struct afb_tile_caches *m, struct afb_tile_cache *c,
			 uint32_t key, const uint32_t *w, unsigned n)
{
	unsigned i;

	if (!c)
		return;
	if ((c->n + 1) * 2 > c->cap) {
		const unsigned cap = c->cap ? 2 * c->cap : 64;
		uint32_t *nk = calloc(cap, 4), *no = malloc(cap * 4), *nn = malloc(cap * 4);
		unsigned j;

		if (!nk || !no || !nn) {
			free(nk);
			free(no);
			free(nn);
			return;
		}
		for (i = 0; i < c->cap; i++)
			if (c->key[i]) {
				for (j = afb_hash(c->key[i] - 1, cap); nk[j]; j = (j + 1) & (cap - 1))
					;
				nk[j] = c->key[i];
				no[j] = c->off[i];
				nn[j] = c->nw[i];
			}
		m->bytes += (cap - c->cap) * 12;
		free(c->key);
		free(c->off);
		free(c->nw);
		c->key = nk;
		c->off = no;
		c->nw = nn;
		c->cap = cap;
	}
	if (c->used + n > c->size) {
		const size_t size = MAX2(c->size * 2, c->used + n + 4096);
		uint32_t *nw = realloc(c->words, size * 4);

		if (!nw)
			return;
		m->bytes += (size - c->size) * 4;
		c->words = nw;
		c->size = size;
	}
	for (i = afb_hash(key, c->cap); c->key[i]; i = (i + 1) & (c->cap - 1))
		;
	c->key[i] = key + 1;
	c->off[i] = c->used;
	c->nw[i] = n;
	memcpy(c->words + c->used, w, n * 4);
	c->used += n;
	c->n++;
}

/* Writes to and reallocations of an image drop the tiles of its object */
static void afb_tc_invalidate(struct gl_context *ctx, struct gl_texture_image *img)
{
	/* recorded pieces build their tiles from the images at the flush */
	ffbAfbFlushPending(FFB_CONTEXT(ctx));
	if (img->TexObject)
		afb_tc_drop(FFB_CONTEXT(ctx)->ffbScreen->tilecaches, img->TexObject);
}

static void afb_map_teximage(struct gl_context *ctx, struct gl_texture_image *img,
			     GLuint slice, GLuint x, GLuint y, GLuint w, GLuint h,
			     GLbitfield mode, GLubyte **map, GLint *stride)
{
	if (mode & GL_MAP_WRITE_BIT)
		afb_tc_invalidate(ctx, img);
	_swrast_map_teximage(ctx, img, slice, x, y, w, h, mode, map, stride);
}

static GLboolean afb_alloc_teximage(struct gl_context *ctx, struct gl_texture_image *img)
{
	afb_tc_invalidate(ctx, img);
	return _swrast_alloc_texture_image_buffer(ctx, img);
}

static void afb_free_teximage(struct gl_context *ctx, struct gl_texture_image *img)
{
	afb_tc_invalidate(ctx, img);
	_swrast_free_texture_image_buffer(ctx, img);
}

static void afb_delete_texture(struct gl_context *ctx, struct gl_texture_object *obj)
{
	ffbAfbFlushPending(FFB_CONTEXT(ctx));
	afb_tc_drop(FFB_CONTEXT(ctx)->ffbScreen->tilecaches, obj);
	_mesa_delete_texture_object(ctx, obj);
}

void ffbAfbInitTextureFuncs(struct dd_function_table *functions)
{
	functions->MapTextureImage = afb_map_teximage;
	functions->AllocTextureImageBuffer = afb_alloc_teximage;
	functions->FreeTextureImageBuffer = afb_free_teximage;
	functions->DeleteTexture = afb_delete_texture;
}

/* Sun's codes: env base 0x20/0x26/0x2c/0x32 + L, A, I, LA, RGB, RGBA */
static uint32_t afb_tppcr_function(GLenum env, GLenum base)
{
	const uint32_t f = base == GL_LUMINANCE ? 0 : base == GL_ALPHA ? 1 :
			   base == GL_INTENSITY ? 2 : base == GL_LUMINANCE_ALPHA ? 3 :
			   base == GL_RGB ? 4 : 5;

	switch (env) {
	case GL_REPLACE: return 0x20 + f;
	case GL_MODULATE: return 0x26 + f;
	case GL_BLEND: return 0x2c + f;
	default: return 0x32 + f - 4;	/* GL_DECAL, RGB and RGBA only */
	}
}

/* Clip a polygon of n vertices against v[a] >= lo (sign 1) or <= hi */
static unsigned afb_clip_poly(float (**poly)[AFB_TV_N], unsigned n,
			      float (*out)[AFB_TV_N], unsigned a, float lim, float sign)
{
	float (*in)[AFB_TV_N] = *poly;
	unsigned i, m = 0, k, inside = 0;

	/* wholly inside: kept in place, no copies */
	for (i = 0; i < n; i++)
		inside += sign * (in[i][a] - lim) >= 0.0f;
	if (inside == n)
		return n;
	if (!inside)
		return 0;
	*poly = out;
	for (i = 0; i < n; i++) {
		const float *p = in[i], *q = in[i + 1 < n ? i + 1 : 0];
		const float dp = sign * (p[a] - lim), dq = sign * (q[a] - lim);

		if (dp >= 0.0f)
			memcpy(out[m++], p, sizeof(float) * AFB_TV_K);
		if ((dp >= 0.0f) != (dq >= 0.0f)) {
			const float t = dp / (dp - dq);

			for (k = 0; k < AFB_TV_K; k++)
				out[m][k] = p[k] + t * (q[k] - p[k]);
			out[m][a] = lim;
			m++;
		}
	}
	return m;
}

struct afb_tex_batch {
	float (*vtx)[AFB_TV_K];		/* vertices of all pieces */
	unsigned nv, vsize;
	struct afb_tex_key *key;
	unsigned n, size;
	float sw, th;			/* level 0 size, at least one tile */
	GLint L;			/* base level of the current triangle */
	float ts;			/* its tile size in level 0 texel units */
	GLint nts, ntt;			/* its tiles */
	float its;			/* 1 / ts */
	GLenum ws, wt;
	float rk;			/* texel/pixel area ratio per w^2 */
	GLint maxlod;
	int bias;
	int tbias;			/* bias of the current triangle */
	bool exact;			/* no bias without perspective */
};

static void afb_tex_level(struct afb_tex_batch *b, GLint L)
{
	/* 1 / (16 << L): powers of two, no division per triangle */
	static const float inv[] = {
		1.0f / 16, 1.0f / 32, 1.0f / 64, 1.0f / 128, 1.0f / 256,
		1.0f / 512, 1.0f / 1024, 1.0f / 2048, 1.0f / 4096, 1.0f / 8192,
		1.0f / 16384, 1.0f / 32768,
	};

	b->L = L;
	b->ts = (float) (AFB_TILE << L);
	b->its = L < (GLint) ARRAY_SIZE(inv) ? inv[L] : 1.0f / (float) (AFB_TILE << L);
	b->nts = MAX2((GLint) (b->sw * b->its), 1);
	b->ntt = MAX2((GLint) (b->th * b->its), 1);
}

/* Tile of a repeated cell: a mask for power of two tile counts */
static inline GLint afb_tile_wrap(GLint c, GLint n)
{
	return n & (n - 1) ? ((c % n) + n) % n : c & (n - 1);
}

static void afb_tex_add(struct afb_tex_batch *b, GLint cs, GLint ct,
			float (*v)[AFB_TV_N], unsigned n)
{
	GLint tx, ty;
	unsigned i;

	if (b->n == b->size) {
		unsigned size = b->size ? 2 * b->size : 256;
		struct afb_tex_key *nk = realloc(b->key, size * sizeof(*nk));

		if (!nk)
			return;
		b->key = nk;
		b->size = size;
	}
	if (b->nv + n > b->vsize) {
		unsigned size = MAX2(b->vsize ? 2 * b->vsize : 1024, b->nv + n);
		float (*nv)[AFB_TV_K] = realloc(b->vtx, size * sizeof(*nv));

		if (!nv)
			return;
		b->vtx = nv;
		b->vsize = size;
	}
	for (i = 0; i < n; i++)
		memcpy(b->vtx[b->nv + i], v[i], sizeof(b->vtx[0]));
	if (b->ws == GL_REPEAT)
		tx = afb_tile_wrap(cs, b->nts);
	else
		tx = CLAMP(cs, 0, b->nts - 1);
	if (b->wt == GL_REPEAT)
		ty = afb_tile_wrap(ct, b->ntt);
	else
		ty = CLAMP(ct, 0, b->ntt - 1);
	/* s, t relative to the tile of the cell; clamped cells sample the edge */
	for (i = b->nv; i < b->nv + n; i++) {
		float *w = b->vtx[i];

		w[AFB_TV_S] = b->ws != GL_REPEAT && cs != tx ? (cs < tx ? 0.0f : 1.0f) :
			      w[AFB_TV_S] * b->its - cs;
		w[AFB_TV_T] = b->wt != GL_REPEAT && ct != ty ? (ct < ty ? 0.0f : 1.0f) :
			      w[AFB_TV_T] * b->its - ct;
	}
	b->key[b->n].key = AFB_KEY(b->L, tx, ty);
	b->key[b->n].first = b->nv;
	b->key[b->n].count = n;
	b->n++;
	b->nv += n;
}

/* Tile cells one triangle may cover before the draw goes to software */
#define AFB_TEX_MAX_CELLS	65536

typedef bool (*afb_cell_fn)(struct afb_tex_batch *b, GLint cs, GLint ct,
			    float (*cell)[AFB_TV_N], unsigned m);

/* A convex polygon split at the tile cells of the current base level */
static bool afb_tex_cells(struct afb_tex_batch *b, float (*poly)[AFB_TV_N],
			  unsigned n, afb_cell_fn fn)
{
	/* clipped polygons: input and output of a clip never alias */
	float col0[AFB_POLY_MAX][AFB_TV_N], col1[AFB_POLY_MAX][AFB_TV_N];
	float row0[AFB_POLY_MAX][AFB_TV_N], row1[AFB_POLY_MAX][AFB_TV_N];
	float (*pc)[AFB_TV_N], (*pr)[AFB_TV_N];
	float smin = poly[0][AFB_TV_S], smax = smin, tmin = poly[0][AFB_TV_T], tmax = tmin;
	GLint cs0, cs1, ct0, ct1, cs, ct;
	unsigned i, c, m;

	for (i = 1; i < n; i++) {
		smin = MIN2(smin, poly[i][AFB_TV_S]);
		smax = MAX2(smax, poly[i][AFB_TV_S]);
		tmin = MIN2(tmin, poly[i][AFB_TV_T]);
		tmax = MAX2(tmax, poly[i][AFB_TV_T]);
	}
	cs0 = (GLint) floorf(smin * b->its);
	cs1 = MAX2((GLint) ceilf(smax * b->its) - 1, cs0);
	ct0 = (GLint) floorf(tmin * b->its);
	ct1 = MAX2((GLint) ceilf(tmax * b->its) - 1, ct0);
	if ((int64_t) (cs1 - cs0 + 1) * (ct1 - ct0 + 1) > AFB_TEX_MAX_CELLS)
		return false;
	if (cs0 == cs1 && ct0 == ct1)
		return fn(b, cs0, ct0, poly, n);
	for (cs = cs0; cs <= cs1; cs++) {
		pc = poly;
		c = afb_clip_poly(&pc, n, col0, AFB_TV_S, cs * b->ts, 1.0f);
		c = afb_clip_poly(&pc, c, col1, AFB_TV_S, (cs + 1) * b->ts, -1.0f);
		if (c < 3)
			continue;
		for (ct = ct0; ct <= ct1; ct++) {
			pr = pc;
			m = afb_clip_poly(&pr, c, row0, AFB_TV_T, ct * b->ts, 1.0f);
			m = afb_clip_poly(&pr, m, row1, AFB_TV_T, (ct + 1) * b->ts, -1.0f);
			if (m >= 3 && !fn(b, cs, ct, pr, m))
				return false;
		}
	}
	return true;
}

/* Sun's level from rho^2 (about twice the area ratio), biased if minified */
static inline GLint afb_tex_level_r(const struct afb_tex_batch *b, float r)
{
	if (r < 1.0f)
		return 0;
	return MIN2((r < 4.0f ? 0 : ilogbf(r) >> 1) + b->tbias, b->maxlod);
}

static bool afb_cell_add(struct afb_tex_batch *b, GLint cs, GLint ct,
			 float (*cell)[AFB_TV_N], unsigned m)
{
	afb_tex_add(b, cs, ct, cell, m);
	return true;
}

/* A cell needing a finer level than the triangle's coarsest is split again */
static bool afb_cell_refine(struct afb_tex_batch *b, GLint cs, GLint ct,
			    float (*cell)[AFB_TV_N], unsigned m)
{
	const GLint lc = b->L;
	float rmin = FLT_MAX;
	unsigned i;
	GLint L;
	bool ok;

	for (i = 0; i < m; i++)
		rmin = MIN2(rmin, b->rk * cell[i][AFB_TV_W] * cell[i][AFB_TV_W]);
	L = afb_tex_level_r(b, rmin);
	if (L >= lc) {
		afb_tex_add(b, cs, ct, cell, m);
		return true;
	}
	afb_tex_level(b, L);
	ok = afb_tex_cells(b, cell, m, afb_cell_add);
	afb_tex_level(b, lc);
	return ok;
}

/*
 * The texel/pixel area ratio of a planar triangle grows about with w^2:
 * the triangle is split at the coarsest level any vertex needs, cells
 * needing finer levels again at theirs.
 */
static bool afb_tex_split_tri(struct gl_context *ctx, struct afb_tex_batch *b,
			      const float *a0, const float *a1, const float *a2)
{
	const float sx = ctx->ViewportArray[0].Width * 0.5f;
	const float sy = ctx->ViewportArray[0].Height * 0.5f;
	float tri[3][AFB_TV_N], x[3], y[3], w2[3] = { 0 }, pa, ta, wm2, rmin, rmax;
	unsigned k;
	GLint lmin, lmax;

	memcpy(tri[0], a0, sizeof(tri[0]));
	memcpy(tri[1], a1, sizeof(tri[1]));
	memcpy(tri[2], a2, sizeof(tri[2]));
	b->rk = 0.0f;
	if (b->maxlod > 0) {
		for (k = 0; k < 3; k++) {
			const float iw = 1.0f / tri[k][AFB_TV_W];

			x[k] = tri[k][AFB_TV_CX] * iw * sx;
			y[k] = tri[k][AFB_TV_CX + 1] * iw * sy;
			w2[k] = tri[k][AFB_TV_W] * tri[k][AFB_TV_W];
		}
		pa = fabsf((x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]));
		ta = fabsf((a1[AFB_TV_S] - a0[AFB_TV_S]) * (a2[AFB_TV_T] - a0[AFB_TV_T]) -
			   (a2[AFB_TV_S] - a0[AFB_TV_S]) * (a1[AFB_TV_T] - a0[AFB_TV_T]));
		wm2 = (w2[0] + w2[1] + w2[2]) * (1.0f / 3.0f);
		if (pa > 0.0f && wm2 > 0.0f)
			b->rk = 2.0f * ta / (pa * wm2);
	}
	rmin = b->rk * MIN3(w2[0], w2[1], w2[2]);
	rmax = b->rk * MAX3(w2[0], w2[1], w2[2]);
	/* the bias trades a level of sharpness for fewer pieces; exact
	 * levels for triangles without perspective on request
	 */
	b->tbias = !b->exact || rmax > rmin * 1.0625f ? b->bias : 0;
	lmin = b->rk > 0.0f ? afb_tex_level_r(b, rmin) : 0;
	lmax = b->rk > 0.0f ? afb_tex_level_r(b, rmax) : 0;
	afb_tex_level(b, lmax);
	return afb_tex_cells(b, tri, 3, lmin == lmax ? afb_cell_add : afb_cell_refine);
}

/*
 * Stable LSD radix sort of the piece keys over the key bytes that differ:
 * equal tiles keep their order (strip continuation).
 */
static bool afb_sort_keys(ffbContextPtr fmesa, struct afb_tex_key *k, unsigned n)
{
	struct afb_tex_key *src = k, *dst;
	uint32_t and = ~0u, or = 0;
	unsigned i, shift, cnt[256];

	for (i = 0; i < n; i++) {
		and &= k[i].key;
		or |= k[i].key;
	}
	if (n < 2 || and == or)
		return true;
	if (n > fmesa->afb.sort_cap) {
		void *nt = realloc(fmesa->afb.sort_tmp, 2 * n * sizeof(*k));

		if (!nt)
			return false;
		fmesa->afb.sort_tmp = nt;
		fmesa->afb.sort_cap = 2 * n;
	}
	dst = fmesa->afb.sort_tmp;
	for (shift = 0; shift < 32; shift += 8) {
		unsigned sum = 0, c;

		if (!((and ^ or) >> shift & 0xff))
			continue;
		memset(cnt, 0, sizeof(cnt));
		for (i = 0; i < n; i++)
			cnt[src[i].key >> shift & 0xff]++;
		for (i = 0; i < 256; i++) {
			c = cnt[i];
			cnt[i] = sum;
			sum += c;
		}
		for (i = 0; i < n; i++)
			dst[cnt[src[i].key >> shift & 0xff]++] = src[i];
		struct afb_tex_key *t = src;
		src = dst;
		dst = t;
	}
	if (src != k)
		memcpy(k, src, n * sizeof(*k));
	return true;
}

static int afb_tex_key_cmp(const void *a, const void *b)
{
	const uint32_t ta = ((const struct afb_tex_key *) a)->key;
	const uint32_t tb = ((const struct afb_tex_key *) b)->key;

	return ta < tb ? -1 : ta > tb;
}


/*
 * Clip a triangle to the view volume on the host: only visible texture
 * area gets tiled, and the level estimate sees w > 0.  Clip coordinates
 * are linear in the object attributes, one parameter interpolates all.
 * Returns the polygon size, 0 when invisible.
 */
static unsigned afb_tex_clip_view(float (*poly)[AFB_TV_N], float (*tmp)[AFB_TV_N])
{
	static const float planes[6][4] = {
		{ 1, 0, 0, 1 }, { -1, 0, 0, 1 }, { 0, 1, 0, 1 },
		{ 0, -1, 0, 1 }, { 0, 0, 1, 1 }, { 0, 0, -1, 1 },
	};
	float (*in)[AFB_TV_N] = poly, (*out)[AFB_TV_N] = tmp, (*sw)[AFB_TV_N];
	unsigned n = 3, p, i, m, k, outside = 0;

	for (i = 0; i < 3; i++) {
		const float *c = &poly[i][AFB_TV_CX];

		outside |= (c[0] > c[3]) | (c[0] < -c[3]) << 1 | (c[1] > c[3]) << 2 |
			   (c[1] < -c[3]) << 3 | (c[2] > c[3]) << 4 | (c[2] < -c[3]) << 5;
	}
	if (!outside)
		return 3;
	for (p = 0; p < 6 && n >= 3; p++) {
		const float *pl = planes[p];

		m = 0;
		for (i = 0; i < n; i++) {
			const float *a = in[i], *b = in[i + 1 < n ? i + 1 : 0];
			const float da = pl[0] * a[AFB_TV_CX] + pl[1] * a[AFB_TV_CX + 1] +
					 pl[2] * a[AFB_TV_CX + 2] + pl[3] * a[AFB_TV_CX + 3];
			const float db = pl[0] * b[AFB_TV_CX] + pl[1] * b[AFB_TV_CX + 1] +
					 pl[2] * b[AFB_TV_CX + 2] + pl[3] * b[AFB_TV_CX + 3];

			if (da >= 0.0f)
				memcpy(out[m++], a, sizeof(float) * AFB_TV_N);
			if ((da >= 0.0f) != (db >= 0.0f)) {
				const float t = da / (da - db);

				for (k = 0; k < AFB_TV_N; k++)
					out[m][k] = a[k] + t * (b[k] - a[k]);
				m++;
			}
		}
		n = m;
		sw = in;
		in = out;
		out = sw;
	}
	if (n < 3)
		return 0;
	if (in != poly)
		memcpy(poly, in, sizeof(float) * AFB_TV_N * n);
	return n;
}

/* Triangles of the primitives as vertex index triples, GL winding */
/* Into a reused buffer of *cap triangles, grown as needed */
static unsigned afb_tex_triangles(const struct vertex_buffer *VB, GLuint (**out)[3],
				  unsigned *cap)
{
	GLuint (*t)[3] = *out;
	unsigned n = 0, size = 0, p, i;

	for (p = 0; p < VB->PrimitiveCount; p++)
		size += VB->Primitive[p].count * 2;
	if (size + 1 > *cap) {
		t = realloc(t, sizeof(*t) * (size + 1));
		if (!t)
			return 0;
		*out = t;
		*cap = size + 1;
	}
#define E(i) (VB->Elts ? VB->Elts[i] : (i))
#define TRI(a, b, c) do { t[n][0] = E(a); t[n][1] = E(b); t[n][2] = E(c); n++; } while (0)
	for (p = 0; p < VB->PrimitiveCount; p++) {
		const struct _mesa_prim *pr = &VB->Primitive[p];
		const GLuint s0 = pr->start, c = pr->count;

		switch (pr->mode) {
		case GL_TRIANGLES:
			for (i = 0; i + 2 < c; i += 3)
				TRI(s0 + i, s0 + i + 1, s0 + i + 2);
			break;
		case GL_TRIANGLE_STRIP:
			for (i = 0; i + 2 < c; i++) {
				if (i & 1)
					TRI(s0 + i + 1, s0 + i, s0 + i + 2);
				else
					TRI(s0 + i, s0 + i + 1, s0 + i + 2);
			}
			break;
		case GL_TRIANGLE_FAN:
		case GL_POLYGON:
			for (i = 1; i + 1 < c; i++)
				TRI(s0, s0 + i, s0 + i + 1);
			break;
		case GL_QUADS:
			for (i = 0; i + 3 < c; i += 4) {
				TRI(s0 + i, s0 + i + 1, s0 + i + 2);
				TRI(s0 + i, s0 + i + 2, s0 + i + 3);
			}
			break;
		case GL_QUAD_STRIP:
			for (i = 0; i + 3 < c; i += 2) {
				TRI(s0 + i, s0 + i + 1, s0 + i + 3);
				TRI(s0 + i, s0 + i + 3, s0 + i + 2);
			}
			break;
		default:
			break;
		}
	}
#undef TRI
#undef E
	*out = t;
	return n;
}

/* Perspective scale of the texture header: near plane distance (Sun) */
static float afb_tex_near(const struct gl_context *ctx)
{
	const GLfloat *m = ctx->ProjectionMatrixStack.Top->m;
	float n;

	if (m[10] > 0.9999999f && m[10] < 1.0000001f)
		return FLT_MAX;
	n = m[14] / (m[10] - 1.0f);
	if (n < 0.0f)
		return 1e-8f;
	return n > 1000.0f ? 1.0f : n;
}

/* Stream packet limit, the packet count field has 16 bits */
#define AFB_PKT_WORDS_MAX	0xfff0

/* Texture state of a pass, resolved when its pieces are recorded */
struct afb_desc {
	const struct gl_texture_object *obj;
	const struct gl_texture_image *img;
	GLint base, nlev;
	GLenum minf, magf, env;
	bool mip, ortho;
	uint32_t border, envcol, parity;
	float near;
	struct afb_hwfmt hwfmt;
};

static void afb_desc_init(struct gl_context *ctx, struct afb_desc *d,
			  const struct gl_texture_object *obj,
			  const struct gl_sampler_object *samp,
			  const struct gl_fixedfunc_texture_unit *fu, GLenum env)
{
	GLubyte c[4];
	unsigned i;

	memset(d, 0, sizeof(*d));
	d->obj = obj;
	d->base = obj->Attrib.BaseLevel;
	d->img = obj->Image[0][d->base];
	d->minf = samp->Attrib.MinFilter;
	d->magf = samp->Attrib.MagFilter;
	d->mip = d->minf != GL_NEAREST && d->minf != GL_LINEAR;
	d->nlev = d->mip ? obj->_MaxLevel - d->base + 1 : 1;
	d->env = env;
	d->ortho = afb_ortho(ctx);
	d->near = d->ortho ? 0.0f : afb_tex_near(ctx);
	/* Sun's P = 0x10 for CCW fronts, our viewport flips y: inverted */
	d->parity = ctx->Polygon.FrontFace == GL_CW ? 0x10 : 0;
	d->hwfmt = afb_tex_hwfmt(d->img, FFB_CONTEXT(ctx)->afb.tex32);
	for (i = 0; i < 4; i++)
		UNCLAMPED_FLOAT_TO_UBYTE(c[i], samp->Attrib.state.border_color.f[i]);
	d->border = (uint32_t) c[3] << 24 | c[2] << 16 | c[1] << 8 | c[0];
	for (i = 0; i < 4; i++)
		UNCLAMPED_FLOAT_TO_UBYTE(c[i], fu->EnvColor[i]);
	d->envcol = (uint32_t) c[3] << 24 | c[2] << 16 | c[1] << 8 | c[0];
}

static bool afb_desc_eq(const struct afb_desc *a, const struct afb_desc *b)
{
	return a->obj == b->obj && a->img == b->img && a->base == b->base &&
	       a->nlev == b->nlev && a->minf == b->minf && a->magf == b->magf &&
	       a->env == b->env && a->ortho == b->ortho && a->border == b->border &&
	       a->envcol == b->envcol && a->parity == b->parity && a->near == b->near &&
	       a->hwfmt.code == b->hwfmt.code && a->hwfmt.bpt == b->hwfmt.bpt;
}

/* Raw emission (merged pieces) keeps the state written when they began */
static inline void afb_begin(ffbContextPtr fmesa, unsigned n, bool raw)
{
	if (!raw)
		ffbPrimBegin(fmesa, n);
}

/* One textured vertex: code word, position, color, normal, tile s,t */
static uint32_t *afb_tex_vertex(uint32_t *p, const float *v, uint32_t code,
				enum afb_fmt fmt, GLenum magf)
{
	float u = v[AFB_TV_S], vv = v[AFB_TV_T];

	/* Sun's tile coordinates: 0.995 of the tile, nearest samples centred
	 * by -1/34
	 */
	if (magf == GL_LINEAR) {
		u = CLAMP(u, 0.0f, 0.995f);
		vv = CLAMP(vv, 0.0f, 0.995f);
	} else {
		u = CLAMP(u * 0.995f, 0.0f, 0.995f) - 1.0f / 34.0f;
		vv = CLAMP(vv * 0.995f, 0.0f, 0.995f) - 1.0f / 34.0f;
	}
	*p++ = code;
	*p++ = afb_f(v[AFB_TV_X]);
	*p++ = afb_f(v[AFB_TV_X + 1]);
	*p++ = afb_f(v[AFB_TV_X + 2]);
	if (afb_fmt_colors(fmt)) {
		*p++ = afb_f(v[AFB_TV_R]);
		*p++ = afb_f(v[AFB_TV_R + 1]);
		*p++ = afb_f(v[AFB_TV_R + 2]);
		if (afb_fmt_colors(fmt) == 4)
			*p++ = afb_f(v[AFB_TV_R + 3]);
	}
	if (afb_fmt_normal(fmt)) {
		*p++ = afb_f(v[AFB_TV_NX]);
		*p++ = afb_f(v[AFB_TV_NX + 1]);
		*p++ = afb_f(v[AFB_TV_NX + 2]);
	}
	*p++ = afb_f(u);
	*p++ = afb_f(vv);
	return p;
}

/* Strip modes of a tile's pieces: fan, strip start, or continuation with
 * the new vertex index (AFB_STRIP_NEXT + 0..2)
 */
#define AFB_STRIP_FAN		0
#define AFB_STRIP_START		1
#define AFB_STRIP_NEXT		2

/* Same emitted attributes; positions differ most often, they go first */
static inline bool afb_vtx_eq(const float *a, const float *b)
{
	const uint32_t *x = (const uint32_t *) a, *y = (const uint32_t *) b;
	unsigned i;

	for (i = 0; i <= AFB_TV_T; i++)
		if (x[i] != y[i])
			return false;
	return true;
}

/* The new vertex of piece j when it is the oriented triangle (e0, e1, new) */
static int afb_strip_next(const struct afb_tex_batch *b, unsigned j,
			  const float *e0, const float *e1)
{
	static const uint8_t next[3] = { 1, 2, 0 }, third[3] = { 2, 0, 1 };
	const unsigned f = b->key[j].first;
	int r;

	for (r = 0; r < 3; r++)
		if (afb_vtx_eq(b->vtx[f + r], e0) &&
		    afb_vtx_eq(b->vtx[f + next[r]], e1))
			return third[r];
	return -1;
}

/*
 * Consecutive whole triangles of one tile that continue a GL strip go out
 * like Sun's tile writer: first vertex P, then 4 (replace oldest) for every
 * following vertex, one vertex per further triangle.  Smooth shading only,
 * the flat provoking vertex differs.  Returns the vertices to send.
 */
static unsigned afb_strip_modes(const struct afb_tex_batch *b, unsigned t0,
				unsigned t1, uint8_t *m)
{
	const float *p = NULL, *q = NULL;
	unsigned j, k = 0, start = t0, nv = 0;

	for (j = t0; j < t1; j++) {
		const unsigned f = b->key[j].first;

		m[j - t0] = AFB_STRIP_FAN;
		if (b->key[j].count != 3) {
			nv += b->key[j].count;
			p = NULL;
			continue;
		}
		if (p) {
			/* GL strips alternate: (p, q, new), then (q, p, new) */
			const int r = k & 1 ? afb_strip_next(b, j, q, p) :
					      afb_strip_next(b, j, p, q);

			if (r >= 0) {
				m[start - t0] = AFB_STRIP_START;
				m[j - t0] = AFB_STRIP_NEXT + r;
				p = q;
				q = b->vtx[f + r];
				k++;
				nv++;
				continue;
			}
		}
		start = j;
		k = 1;
		p = b->vtx[f + 1];
		q = b->vtx[f + 2];
		nv += 3;
	}
	return nv;
}

static bool afb_emit_pass(struct gl_context *ctx, enum afb_fmt fmt, uint32_t bits,
			  const struct afb_tex_batch *bt, const struct afb_desc *d, bool raw)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	const struct afb_tex_batch b = *bt;
	const struct gl_texture_object *obj = d->obj;
	const GLint base = d->base;
	const GLenum magf = d->magf;
	/* without the pyramid the cell's level is sampled like a base level */
	const bool mip = d->mip && fmesa->afb.pyramid;
	const GLint nlev = mip ? d->nlev : 1;
	const GLenum minf = mip ? d->minf :
			    d->minf == GL_NEAREST_MIPMAP_NEAREST ||
			    d->minf == GL_NEAREST_MIPMAP_LINEAR ? GL_NEAREST :
			    d->minf == GL_LINEAR_MIPMAP_NEAREST ||
			    d->minf == GL_LINEAR_MIPMAP_LINEAR ? GL_LINEAR : d->minf;
	const uint32_t parity = d->parity, border = d->border;
	const unsigned nw = afb_tex_fmts[fmt].words;
	const struct afb_hwfmt hwfmt = d->hwfmt;
	/* strips change the flat shading provoking vertex */
	const bool strip = fmesa->afb.strip && ctx->Light.ShadeModel == GL_SMOOTH;
	uint32_t tile[AFB_TILE_WORDS_MAX], w[4], tparam[6];
	struct afb_tile_cache *tcache;
	uint8_t *m = NULL;
	unsigned k, t0, nv;

	afb_cmd1(fmesa, AFB_CMD_MINMAG, minf != magf);
	w[0] = 0;
	w[1] = d->ortho ? 0 : afb_f(d->near);
	afb_cmd(fmesa, AFB_CMD_TEX_HEADER, 2, w);
	afb_begin(fmesa, 16, raw);
	ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_MER, 0x30);
	ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_RASTER, AFB_RASTER_FILL);
	ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_RASTER, AFB_RASTER_TEXTURED);
	ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_PRIM,
		       (bits & AFB_PRIM_STATE_MASK) | AFB_PRIM_TEXTURED);
	if (d->env == GL_BLEND)
		ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_TEXENV, d->envcol);
	if (afb_fmt_colors(fmt) == 3)
		ffb_cmdbuf_reg(&fmesa->cmdbuf, AFB_REG_ALPHA, afb_f(1.0f));
	/* TPPCR fields, each with its own edit bit */
	ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_TPPCR,
		       afb_tppcr_function(d->env, d->img->_BaseFormat));
	ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_TPPCR, 0x20000);
	ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_TPPCR,
		       !mip ? 0x400 : (minf == GL_NEAREST_MIPMAP_LINEAR ||
				       minf == GL_LINEAR_MIPMAP_LINEAR) ? 0xc00 : 0x800);
	ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_TPPCR,
		       (minf == GL_NEAREST || minf == GL_NEAREST_MIPMAP_NEAREST ||
			minf == GL_NEAREST_MIPMAP_LINEAR) ? 0x300 : 0x200);
	ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_TPPCR, magf == GL_LINEAR ? 0x80 : 0xc0);
	ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_TPPCR, d->ortho ? 0x3000 : 0x2000);

	tparam[0] = b.ws;
	tparam[1] = b.wt;
	tparam[2] = border;
	tparam[3] = hwfmt.code | hwfmt.bpt << 16;
	tparam[4] = base;
	tparam[5] = nlev;
	tcache = afb_tc_get(fmesa->ffbScreen, obj, tparam);
	for (t0 = 0; t0 < b.n; ) {
		const uint32_t key = b.key[t0].key;
		const uint32_t *tw;
		const GLint L = AFB_KEY_L(key);
		const GLint ncoarse = mip ? MIN2(nlev - 1 - L, 6) : 0;
		const GLint nlev_tile = mip ? nlev - L : 1;
		unsigned t1 = t0, nwords, j;
		uint32_t *p;

		while (t1 < b.n && b.key[t1].key == key)
			t1++;
		tw = afb_tile_find(tcache, key, &nwords);
		if (!tw) {
			nwords = afb_build_tile(obj, base, L, ncoarse, AFB_KEY_TX(key),
						AFB_KEY_TY(key), b.ws, b.wt, border, hwfmt, tile);
			afb_tile_put(fmesa->ffbScreen->tilecaches, tcache, key, tile, nwords);
			tw = tile;
		}
		if (strip) {
			if (t1 - t0 > fmesa->afb.strip_cap) {
				uint8_t *nm = realloc(fmesa->afb.strip_mode, 2 * (t1 - t0));

				if (!nm)
					return false;
				fmesa->afb.strip_mode = nm;
				fmesa->afb.strip_cap = 2 * (t1 - t0);
			}
			m = fmesa->afb.strip_mode;
			nv = afb_strip_modes(&b, t0, t1, m);
		} else {
			for (nv = 0, j = t0; j < t1; j++)
				nv += b.key[j].count;
		}

		/* tile download through the float input stream */
		afb_begin(fmesa, 16 + nwords + nv * nw, raw);
		ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_TEXLVL, nlev_tile - 1);
		ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_TEXFMT,
			       hwfmt.code | (60 / hwfmt.bpt) << 2 | 3);
		ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_DLCTL, 0x02800030);
		ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_INMODE, 0x3e);
		ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_DLADDR, 0);
		ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_FCO(0), 0x80808080);
		ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_FCO(1), 0x80808080);
		ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_FCO(2), 0x80808080);
		ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_FCO(3), 0x8080c080);
		p = ffb_cmdbuf_packet(&fmesa->cmdbuf, FFB_PKT_STREAM, nwords);
		if (!p)
			return false;
		memcpy(p, tw, nwords * sizeof(uint32_t));
		ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_INMODE, 0x17);
		w[0] = 0;
		afb_cmd(fmesa, FFB_AFB_TEX_LOAD_END, 1, w);

		/* its pieces as fans (restart, then replace the middle vertex) or
		 * strips
		 */
		for (k = 0; k < 4; k++)
			ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_FCO(k),
				       afb_tex_fmts[fmt].fco[k]);
		for (j = t0; j < t1; ) {
			unsigned j1 = j, pw = 0;

			while (j1 < t1) {
				const unsigned n = strip && m[j1 - t0] >= AFB_STRIP_NEXT ?
						   1 : b.key[j1].count;

				if (pw + n * nw > AFB_PKT_WORDS_MAX)
					break;
				pw += n * nw;
				j1++;
			}
			p = ffb_cmdbuf_packet(&fmesa->cmdbuf, FFB_PKT_STREAM, pw);
			if (!p)
				return false;
			for (; j < j1; j++) {
				float (*pv)[AFB_TV_K] = &b.vtx[b.key[j].first];
				const unsigned mode = strip ? m[j - t0] : AFB_STRIP_FAN;

				if (mode >= AFB_STRIP_NEXT) {
					p = afb_tex_vertex(p, pv[mode - AFB_STRIP_NEXT], 4, fmt, magf);
					continue;
				}
				for (k = 0; k < b.key[j].count; k++)
					p = afb_tex_vertex(p, pv[k], !k ? parity :
							   mode == AFB_STRIP_START ? 4 : parity | 8,
							   fmt, magf);
			}
		}
		t0 = t1;
	}

	return true;
}

/*
 * Textured draws are merged while texture and raster state stay the same
 * (lightmap rebinds between Quake surfaces do not matter, the lightmap is
 * in the piece colors): the pieces of all of them are sorted by tile and
 * every tile goes out once.  The raster state was written when the run
 * began; anything else writing commands flushes the run first, raw.
 */
#define AFB_PEND_MAX_VERTS	(64 * 1024)

struct afb_pending {
	struct afb_tex_batch b;
	struct afb_desc d;
	struct afb_class_state cs;
	enum afb_fmt fmt;
	uint32_t bits;
	bool active;
	/* per draw scratch, kept to avoid allocation and page zeroing churn */
	struct afb_tex_batch sb;
	GLuint (*tris)[3];
	unsigned tris_cap;
	float (*st)[2];
	unsigned st_cap;
	float (*clip)[4];		/* clip coordinates per vertex */
	unsigned clip_cap;
};

static struct afb_pending *afb_pend_get(ffbContextPtr fmesa)
{
	if (!fmesa->afb.pend)
		fmesa->afb.pend = calloc(1, sizeof(struct afb_pending));
	return fmesa->afb.pend;
}

static void afb_pend_append(struct afb_pending *pd, const struct afb_tex_batch *b)
{
	unsigned i;

	if (pd->b.n + b->n > pd->b.size) {
		const unsigned size = MAX2(2 * pd->b.size, pd->b.n + b->n);
		struct afb_tex_key *nk = realloc(pd->b.key, size * sizeof(*nk));

		if (!nk)
			return;
		pd->b.key = nk;
		pd->b.size = size;
	}
	if (pd->b.nv + b->nv > pd->b.vsize) {
		const unsigned size = MAX2(2 * pd->b.vsize, pd->b.nv + b->nv);
		float (*nv)[AFB_TV_K] = realloc(pd->b.vtx, size * sizeof(*nv));

		if (!nv)
			return;
		pd->b.vtx = nv;
		pd->b.vsize = size;
	}
	memcpy(pd->b.vtx + pd->b.nv, b->vtx, b->nv * sizeof(*b->vtx));
	for (i = 0; i < b->n; i++) {
		pd->b.key[pd->b.n + i] = b->key[i];
		pd->b.key[pd->b.n + i].first += pd->b.nv;
	}
	pd->b.n += b->n;
	pd->b.nv += b->nv;
}

void ffbAfbFlushPending(ffbContextPtr fmesa)
{
	struct afb_pending *pd = fmesa->afb.pend;

	if (!pd || !pd->active)
		return;
	pd->active = false;
	if (!afb_sort_keys(fmesa, pd->b.key, pd->b.n))
		qsort(pd->b.key, pd->b.n, sizeof(*pd->b.key), afb_tex_key_cmp);
	afb_emit_pass(&fmesa->glCtx, pd->fmt, pd->bits, &pd->b, &pd->d, true);
	/* back to untextured fill, the stream routing is gone */
	ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_RASTER, AFB_RASTER_FILL);
	ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_MER, 0x20);
	fmesa->afb.raster = AFB_RASTER_FILL;
	fmesa->afb.fmt = -1;
	pd->b.n = pd->b.nv = 0;
}

static void afb_defer(struct gl_context *ctx, enum afb_fmt fmt, uint32_t bits,
		      const struct afb_tex_batch *b, const struct afb_desc *d)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	struct afb_pending *pd = fmesa->afb.pend;
	struct afb_class_state cs;

	if (!pd)
		return;
	afb_class_compute(ctx, GL_TRIANGLES, &cs);
	if (pd->active && pd->fmt == fmt && pd->bits == bits && afb_desc_eq(&pd->d, d) &&
	    !memcmp(&pd->cs, &cs, sizeof(cs)) && cs.ppc == fmesa->ppc &&
	    cs.fg == fmesa->fg && !fmesa->state_dirty && !fmesa->bind_dirty &&
	    !fmesa->sw_active && !fmesa->have_shadows &&
	    pd->b.ws == b->ws && pd->b.wt == b->wt &&
	    pd->b.nv + b->nv <= AFB_PEND_MAX_VERTS) {
		fmesa->hw_gen++;
	} else {
		ffbAfbFlushPending(fmesa);
		afb_class(ctx, GL_TRIANGLES);
		pd->active = true;
		pd->fmt = fmt;
		pd->bits = bits;
		pd->d = *d;
		pd->cs = cs;
		pd->b.ws = b->ws;
		pd->b.wt = b->wt;
	}
	afb_pend_append(pd, b);
}

void ffbAfbFini(ffbContextPtr fmesa)
{
	struct afb_pending *pd = fmesa->afb.pend;

	free(fmesa->afb.strip_mode);
	fmesa->afb.strip_mode = NULL;
	fmesa->afb.strip_cap = 0;
	free(fmesa->afb.sort_tmp);
	fmesa->afb.sort_tmp = NULL;
	fmesa->afb.sort_cap = 0;
	if (!pd)
		return;
	free(pd->b.vtx);
	free(pd->b.key);
	free(pd->sb.vtx);
	free(pd->sb.key);
	free(pd->tris);
	free(pd->st);
	free(pd->clip);
	free(pd);
	fmesa->afb.pend = NULL;
}

/* Returns false, with nothing emitted, for draws left to software */
static bool afb_emit_textured(struct gl_context *ctx, enum afb_fmt fmt, uint32_t bits)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
	const struct gl_texture_object *obj = afb_tex_obj(ctx);
	const struct gl_sampler_object *samp = afb_tex_samp(ctx);
	const struct gl_fixedfunc_texture_unit *fu = &ctx->Texture.FixedFuncUnit[0];
	const GLint base = obj->Attrib.BaseLevel;
	const struct gl_texture_image *img = obj->Image[0][base];
	const GLenum minf = samp->Attrib.MinFilter, magf = samp->Attrib.MagFilter;
	const bool mip = minf != GL_NEAREST && minf != GL_LINEAR;
	const GLvector4f *pos = VB->AttribPtr[_TNL_ATTRIB_POS];
	const GLvector4f *nrm = VB->AttribPtr[_TNL_ATTRIB_NORMAL];
	const GLvector4f *col = VB->AttribPtr[_TNL_ATTRIB_COLOR0];
	const GLvector4f *tc = VB->AttribPtr[_TNL_ATTRIB_TEX0];
	const GLvector4f *tc1 = VB->AttribPtr[_TNL_ATTRIB_TEX1];
	const bool two = ctx->Texture._EnabledCoordUnits == 3;
	const bool dec = two && ctx->Texture.FixedFuncUnit[1].EnvMode == GL_DECAL;
	const bool lm = two && !dec;
	const struct gl_texture_object *obj1 = ctx->Texture.Unit[1]._Current;
	const struct gl_sampler_object *samp1 = two ? (ctx->Texture.Unit[1].Sampler ?
						       ctx->Texture.Unit[1].Sampler :
						       &obj1->Sampler) : NULL;
	const bool vcolor = !lm || fu->EnvMode == GL_MODULATE;
	struct afb_desc d0, d1;
	GLmatrix *tm = ctx->TextureMatrixStack[0].Top;
	const float sw = MAX2(img->Width, AFB_TILE), th = MAX2(img->Height, AFB_TILE);
	const float half = magf == GL_LINEAR ? 0.5f : 0.0f;
	struct afb_pending *pd = afb_pend_get(fmesa);
	struct afb_tex_batch b = { 0 };
	GLuint (*tris)[3] = NULL;
	float (*st)[2] = NULL;
	GLint maxlod, nlev;
	const GLfloat *mvp = ctx->_ModelProjectMatrix.m;
	float a[9][AFB_TV_N], ctmp[9][AFB_TV_N];
	unsigned ntris, i, k, c;
	bool ok = true;

	/* the decal pass shares the pieces: the same coordinates only */
	if (dec)
		for (i = 0; i < VB->Count; i++)
			if (memcmp(afb_attr(tc, i), afb_attr(tc1, i), 2 * sizeof(GLfloat)))
				return false;
	if (!pd)
		return false;
	b.vtx = pd->sb.vtx;
	b.vsize = pd->sb.vsize;
	b.key = pd->sb.key;
	b.size = pd->sb.size;
	tris = pd->tris;
	ntris = afb_tex_triangles(VB, &pd->tris, &pd->tris_cap);
	tris = pd->tris;
	if (VB->Count + 1 > pd->st_cap) {
		float (*ns)[2] = realloc(pd->st, sizeof(*ns) * (VB->Count + 1));
		float (*nc)[4] = realloc(pd->clip, sizeof(*nc) * (VB->Count + 1));

		if (ns)
			pd->st = ns;
		if (nc)
			pd->clip = nc;
		if (!ns || !nc)
			goto out;
		pd->st_cap = VB->Count + 1;
	}
	st = pd->st;
	if (!ntris)
		goto out;

	/* s, t in level 0 texels, the texture matrix applied on the host */
	_math_matrix_analyse(tm);
	for (i = 0; i < VB->Count; i++) {
		const GLfloat *c = afb_attr(tc, i);
		float s = c[0], t = tc->size > 1 ? c[1] : 0.0f;

		if (tm->type != MATRIX_IDENTITY) {
			const GLfloat *m = tm->m;
			const float ns = m[0] * s + m[4] * t + m[12];
			const float nt = m[1] * s + m[5] * t + m[13];
			const float q = m[3] * s + m[7] * t + m[15];

			s = q != 0.0f ? ns / q : ns;
			t = q != 0.0f ? nt / q : nt;
		}
		st[i][0] = s * sw - half;
		st[i][1] = t * th - half;
	}
	/* clip coordinates once per vertex, strip vertices serve 3 triangles */
	for (i = 0; i < VB->Count; i++) {
		const GLfloat *p = afb_attr(pos, i);
		const float z = pos->size > 2 ? p[2] : 0.0f;

		for (c = 0; c < 4; c++)
			pd->clip[i][c] = mvp[c] * p[0] + mvp[4 + c] * p[1] +
					 mvp[8 + c] * z + mvp[12 + c];
	}

	nlev = mip ? obj->_MaxLevel - base + 1 : 1;
	maxlod = 0;
	if (mip && img->Width >= AFB_TILE && img->Height >= AFB_TILE)
		maxlod = MIN2(util_logbase2(MIN2(img->Width, img->Height) / AFB_TILE),
			      nlev - 1);
	b.sw = sw;
	b.th = th;
	b.maxlod = maxlod;
	b.bias = fmesa->afb.lod_bias;
	b.exact = fmesa->afb.lod_exact;
	b.ws = samp->Attrib.WrapS;
	b.wt = samp->Attrib.WrapT;

	/* attributes per triangle, split at the tile boundaries; the unused
	 * ones are never written and stay zero for the clippers
	 */
	memset(a, 0, sizeof(a));
	for (i = 0; i < ntris; i++) {
		unsigned n;

		for (k = 0; k < 3; k++) {
			const GLuint e = tris[i][k];
			const GLfloat *p = afb_attr(pos, e);

			a[k][AFB_TV_X] = p[0];
			a[k][AFB_TV_X + 1] = p[1];
			a[k][AFB_TV_X + 2] = pos->size > 2 ? p[2] : 0.0f;
			if (afb_fmt_colors(fmt)) {
				const GLfloat *c = afb_attr(col, e);

				a[k][AFB_TV_R] = c[0];
				a[k][AFB_TV_R + 1] = c[1];
				a[k][AFB_TV_R + 2] = c[2];
				a[k][AFB_TV_R + 3] = col->size > 3 ? c[3] : 1.0f;
			}
			if (afb_fmt_normal(fmt)) {
				const GLfloat *n = afb_attr(nrm, e);

				a[k][AFB_TV_NX] = n[0];
				a[k][AFB_TV_NX + 1] = n[1];
				a[k][AFB_TV_NX + 2] = n[2];
			}
			if (lm) {
				const GLfloat *c1 = afb_attr(tc1, e);

				a[k][AFB_TV_U1] = c1[0];
				a[k][AFB_TV_V1] = tc1->size > 1 ? c1[1] : 0.0f;
			}
			a[k][AFB_TV_S] = st[e][0];
			a[k][AFB_TV_T] = st[e][1];
			for (c = 0; c < 4; c++)
				a[k][AFB_TV_CX + c] = pd->clip[e][c];
		}
		n = afb_tex_clip_view(a, ctmp);
		for (k = 0; k < n; k++)
			a[k][AFB_TV_W] = a[k][AFB_TV_CX + 3];
		for (k = 2; k < n; k++) {
			if (!afb_tex_split_tri(ctx, &b, a[0], a[k - 1], a[k])) {
				ok = false;
				goto out;
			}
		}
	}
	if (!b.n)
		goto out;
	/* the second unit modulating the first goes into the piece colors */
	if (lm) {
		const struct gl_texture_image *limg = obj1->Image[0][obj1->Attrib.BaseLevel];

		for (i = 0; i < b.nv; i++) {
			float *v = b.vtx[i], l[4];

			afb_sample(limg, v[AFB_TV_U1], v[AFB_TV_V1],
				   samp1->Attrib.MagFilter != GL_NEAREST,
				   samp1->Attrib.WrapS, samp1->Attrib.WrapT, l);
			for (c = 0; c < 4; c++)
				v[AFB_TV_R + c] = vcolor ? v[AFB_TV_R + c] * l[c] : l[c];
		}
	}
	afb_desc_init(ctx, &d0, obj, samp, fu, lm ? GL_MODULATE : fu->EnvMode);

	/* consecutive draws with the same state share their tile downloads */
	if (!dec && fmesa->afb.batch) {
		afb_defer(ctx, fmt, bits, &b, &d0);
		goto out;
	}
	ffbAfbFlushPending(fmesa);
	if (!afb_sort_keys(fmesa, b.key, b.n))
		qsort(b.key, b.n, sizeof(*b.key), afb_tex_key_cmp);

	/* raster class, header, texture unit */
	afb_class(ctx, GL_TRIANGLES);
	if (!afb_emit_pass(ctx, fmt, bits, &b, &d0, false))
		goto done;
	if (dec) {
		const uint32_t ppc = fmesa->ppc, blendc = fmesa->blendc;
		const uint32_t fbc = fmesa->fbc, cmp = fmesa->cmp;
		uint32_t zf = cmp >> 16 & 0xff;

		/* fullbright layer: alpha blended at the same depth, no Z writes */
		zf = zf == FFB_CMP_MAGN_LT ? FFB_CMP_MAGN_LE :
		     zf == FFB_CMP_MAGN_GT ? FFB_CMP_MAGN_GE : zf;
		fmesa->ppc = (ppc & ~(FFB_PPC_ABE_MASK | FFB_PPC_XS_MASK)) |
			     FFB_PPC_ABE_ENABLE | FFB_PPC_XS_VAR;
		fmesa->blendc = (1 << 4) | (3 << 0) | (2 << 2);	/* SA, 1 - SA */
		fmesa->fbc = (fbc & ~FFB_FBC_ZE_MASK) | FFB_FBC_ZE_OFF;
		fmesa->cmp = (cmp & ~(0xff << 16)) | zf << 16;
		FFB_MAKE_DIRTY(fmesa, FFB_STATE_PPC | FFB_STATE_BLEND | FFB_STATE_FBC |
			       FFB_STATE_CMP);
		afb_desc_init(ctx, &d1, obj1, samp1, &ctx->Texture.FixedFuncUnit[1], GL_REPLACE);
		ok = afb_emit_pass(ctx, fmt, bits, &b, &d1, false);
		fmesa->ppc = ppc;
		fmesa->blendc = blendc;
		fmesa->fbc = fbc;
		fmesa->cmp = cmp;
		FFB_MAKE_DIRTY(fmesa, FFB_STATE_PPC | FFB_STATE_BLEND | FFB_STATE_FBC |
			       FFB_STATE_CMP);
		if (!ok)
			goto done;
	}

done:
	/* back to untextured fill, the stream routing is gone */
	ffbPrimBegin(fmesa, 2);
	ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_RASTER, AFB_RASTER_FILL);
	ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_MER, 0x20);
	fmesa->afb.raster = AFB_RASTER_FILL;
	fmesa->afb.fmt = -1;
out:
	/* the grown piece buffers stay for the next draw */
	pd->sb.vtx = b.vtx;
	pd->sb.vsize = b.vsize;
	pd->sb.key = b.key;
	pd->sb.size = b.size;
	return ok;
}

static GLboolean afb_run_tcl(struct gl_context *ctx,
			     struct tnl_pipeline_stage *stage)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
	const enum afb_fmt fmt = afb_format(ctx);
	uint32_t bits;
	GLuint i;

	if (!fmesa->afb.tcl)
		return GL_TRUE;
	/* textured draws the texture unit cannot take: software for the frame */
	if (ctx->Texture._MaxEnabledTexImageUnit != -1 &&
	    !(fmesa->bad_fragment_attrs & FFB_BADATTR_TEXTURE) &&
	    !ffbAfbTextureVBOk(ctx)) {
		fmesa->sw_used = GL_TRUE;
		if (!(fmesa->bad_fragment_attrs & FFB_BADATTR_STICKY))
			FALLBACK(ctx, FFB_BADATTR_STICKY, GL_TRUE);
		return GL_TRUE;
	}
	if (!afb_state_ok(ctx))
		return GL_TRUE;
	if (VB->Count == 0)
		return GL_FALSE;
	if (VB->AttribPtr[_TNL_ATTRIB_POS]->size > 3)
		return GL_TRUE;
	/* materials changing per vertex are left to software lighting */
	if (ctx->Light.Enabled)
		for (i = _TNL_FIRST_MAT; i <= _TNL_LAST_MAT; i++)
			if (VB->AttribPtr[i]->stride)
				return GL_TRUE;
	/* the float path does not restart the stipple per line, the host path does */
	if (ctx->Line.StippleFlag)
		for (i = 0; i < VB->PrimitiveCount; i++)
			if (VB->Primitive[i].count && VB->Primitive[i].mode >= GL_LINES &&
			    VB->Primitive[i].mode <= GL_LINE_STRIP)
				return GL_TRUE;

	bits = (ctx->Light.Enabled ? AFB_PRIM_LIT : AFB_PRIM_UNLIT) | AFB_PRIM_ON;
	if (ctx->Light.Enabled && ctx->Transform.Normalize)
		bits |= AFB_PRIM_NORMALIZE;

	if (fmesa->afb.dirty) {
		ffbAfbFlushPending(fmesa);
		afb_emit_state(ctx);
	}

	if (ctx->Texture._MaxEnabledTexImageUnit != -1) {
		if (!afb_emit_textured(ctx, fmt, bits)) {
			fmesa->sw_used = GL_TRUE;
			if (!(fmesa->bad_fragment_attrs & FFB_BADATTR_STICKY))
				FALLBACK(ctx, FFB_BADATTR_STICKY, GL_TRUE);
			return GL_TRUE;
		}
		if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer))
			fmesa->front_buffer_dirty = GL_TRUE;
		return GL_FALSE;
	}

	for (i = 0; i < VB->PrimitiveCount; i++) {
		const struct _mesa_prim *pr = &VB->Primitive[i];
		const bool surface = pr->mode >= GL_TRIANGLES;

		if (!pr->count)
			continue;
		afb_class(ctx, pr->mode);
		/* flat shading: the hardware may pick another provoking vertex */
		afb_emit_prim(ctx, pr, fmt, bits |
			      (surface && ctx->Polygon.FrontFace == GL_CW ?
			       AFB_PRIM_CW : 0), VB->Elts);
	}

	if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer))
		fmesa->front_buffer_dirty = GL_TRUE;
	return GL_FALSE;
}

const struct tnl_pipeline_stage _ffb_afb_tcl_stage = {
	"ffb elite3d tcl",
	NULL,
	NULL,
	NULL,
	NULL,
	afb_run_tcl
};

void ffbAfbUpdateState(struct gl_context *ctx, GLbitfield newstate)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);

	if (newstate & _NEW_MODELVIEW)
		fmesa->afb.dirty |= AFB_DIRTY_XFORM;
	if (newstate & _NEW_PROJECTION)
		fmesa->afb.dirty |= AFB_DIRTY_XFORM | AFB_DIRTY_PROJECTION;
	if (newstate & (_NEW_VIEWPORT | _NEW_BUFFERS))
		fmesa->afb.dirty |= AFB_DIRTY_VIEWPORT;
	if (newstate & (_NEW_LIGHT | _NEW_MATERIAL | _NEW_TRANSFORM))
		fmesa->afb.dirty |= AFB_DIRTY_LIGHT;
	if (newstate & _NEW_POLYGON)
		fmesa->afb.dirty |= AFB_DIRTY_POLYGON;
	if (newstate & (_NEW_TRANSFORM | _NEW_PROJECTION))
		fmesa->afb.dirty |= AFB_DIRTY_CLIP;
	if (newstate & _NEW_POINT)
		fmesa->afb.dirty |= AFB_DIRTY_POINT;
}

void ffbAfbInit(struct gl_context *ctx)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);

	fmesa->afb.tcl = (fmesa->ffbScreen->caps & FFB_CAP_FLOATS) &&
			 driQueryOptionb(&fmesa->optionCache, "ffb_tcl");
	/* 16 bit tiles halve the downloads, ffb_tex32 keeps 8 bit channels */
	fmesa->afb.tex32 = driQueryOptionb(&fmesa->optionCache, "ffb_tex32");
	/* one level coarser: fewer tile pieces, close to swrast for perspective
	 * (conservative estimate); ffb_tex_lod_exact GL's levels without
	 * perspective, ffb_tex_lod_bias=0 the finest levels
	 */
	fmesa->afb.lod_bias = driQueryOptioni(&fmesa->optionCache, "ffb_tex_lod_bias");
	fmesa->afb.lod_exact = driQueryOptionb(&fmesa->optionCache, "ffb_tex_lod_exact");
	/* the base level of each tile cell only: 29% fewer 16 bit tile words */
	fmesa->afb.pyramid = driQueryOptionb(&fmesa->optionCache, "ffb_tex_pyramid");
	fmesa->afb.batch = driQueryOptionb(&fmesa->optionCache, "ffb_tex_batch");
	fmesa->afb.strip = driQueryOptionb(&fmesa->optionCache, "ffb_tex_strips");
	fmesa->afb.dirty = AFB_DIRTY_ALL;
	fmesa->afb.fmt = -1;
	fmesa->afb.raster = 0x04000016;	/* kernel context default */
	fmesa->afb.shade = 0;
	fmesa->afb.fg_alpha = 0xff000000;
}
