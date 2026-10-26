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
#include "math/m_matrix.h"
#include "tnl/t_context.h"

#include "drm-uapi/ffb_drm.h"
#include "ffb_context.h"
#include "ffb_afb.h"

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
#define AFB_CMD_TWO_SIDE	0x70
#define AFB_CMD_CULL		0x71
#define AFB_CMD_TWO_SIDE2	0x72
#define AFB_CMD_PERSPECTIVE	0x73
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
#define AFB_RASTER_FILL_OFFSET	0x04000011
#define AFB_RASTER_POLY_LINE	0x0300000c
#define AFB_RASTER_POLY_POINT	0x0100000e

#define AFB_SHADE_FLAT		0x1800
#define AFB_SHADE_FLAT_FIRST	0x11800

#define AFB_S14_ONE		0x3fff0000

/* Stream formats: routing codes, words per vertex */
enum afb_fmt { AFB_FMT_CV, AFB_FMT_NV, AFB_FMT_CNV };

static const struct {
	uint32_t fco[3];
	unsigned words;
} afb_fmts[] = {
	[AFB_FMT_CV] = { { 0x04050607, 0x01024300, 0 }, 7 },
	[AFB_FMT_NV] = { { 0x08090a01, 0x02430000, 0 }, 6 },
	[AFB_FMT_CNV] = { { 0x04050607, 0x08090a01, 0x02430000 }, 10 },
};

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
	const GLfloat *m = proj->m;
	uint32_t w[16], i;

	_math_matrix_analyse(proj);
	for (i = 0; i < 16; i++)
		w[i] = afb_f(proj->inv[i]);
	afb_cmd(fmesa, AFB_CMD_CC_TO_EC, 16, w);
	afb_cmd1(fmesa, AFB_CMD_PERSPECTIVE,
		 !(m[3] == 0.0f && m[7] == 0.0f && m[11] == 0.0f && m[15] == 1.0f));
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
				ambient[c] += ls->Ambient[c];
			}
		}
		for (c = 0; c < 3; c++) {
			w[7 + c] = afb_c30(ls->Diffuse[c]);
			w[10 + c] = afb_c30(ls->Specular[c]);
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
	w[1] = afb_f(ctx->Polygon.OffsetUnits * 1600.0f / 268435456.0f);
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

/* GL state the geometry engine renders like GL */
static bool afb_state_ok(struct gl_context *ctx)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);

	if (fmesa->bad_fragment_attrs || ctx->RenderMode != GL_RENDER ||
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

static enum afb_fmt afb_format(struct gl_context *ctx)
{
	if (!ctx->Light.Enabled)
		return AFB_FMT_CV;
	return ctx->Light.ColorMaterialEnabled ? AFB_FMT_CNV : AFB_FMT_NV;
}

/* Raster state of the primitive class: Z and color from the floats */
static void afb_class(struct gl_context *ctx, GLenum mode)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	const bool flat = ctx->Light.ShadeModel == GL_FLAT;
	uint32_t raster, shade = 0, ppc;
	bool vertex_alpha;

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
			if (!fmesa->blend_const &&
			    fmesa->fg != fmesa->afb.fg_alpha) {
				fmesa->fg = fmesa->afb.fg_alpha;
				FFB_MAKE_DIRTY(fmesa, FFB_STATE_FG);
			}
		} else {
			ppc |= FFB_PPC_XS_VAR;
		}
	} else {
		ppc |= FFB_PPC_ABE_DISABLE | FFB_PPC_XS_WID;
	}
	if (ppc != fmesa->ppc) {
		fmesa->ppc = ppc;
		FFB_MAKE_DIRTY(fmesa, FFB_STATE_PPC);
	}
	/* the host path sets its own raster primitive state again */
	fmesa->raster_primitive = GL_POLYGON + 1;

	ffbPrimBegin(fmesa, 8);
	if (raster != fmesa->afb.raster) {
		ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_RASTER, raster);
		fmesa->afb.raster = raster;
	}
	if (shade != fmesa->afb.shade) {
		ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_SHADE, shade);
		fmesa->afb.shade = shade;
	}
}

static void afb_set_format(ffbContextPtr fmesa, enum afb_fmt fmt)
{
	unsigned i;

	if (fmesa->afb.fmt == fmt)
		return;
	for (i = 0; i < 3; i++)
		ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AFB_FCO(i), afb_fmts[fmt].fco[i]);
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

	if (fmt != AFB_FMT_NV) {
		const GLfloat *c = afb_attr(col, a);

		*p++ = afb_f(c[0]);
		*p++ = afb_f(c[1]);
		*p++ = afb_f(c[2]);
		*p++ = afb_f(col->size > 3 ? c[3] : 1.0f);
	}
	if (fmt != AFB_FMT_CV) {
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

static GLboolean afb_run_tcl(struct gl_context *ctx,
			     struct tnl_pipeline_stage *stage)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
	const enum afb_fmt fmt = afb_format(ctx);
	uint32_t bits;
	GLuint i;

	if (!fmesa->afb.tcl || !afb_state_ok(ctx))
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

	bits = (ctx->Light.Enabled ? AFB_PRIM_LIT : AFB_PRIM_UNLIT) | AFB_PRIM_ON;
	if (ctx->Light.Enabled && ctx->Transform.Normalize)
		bits |= AFB_PRIM_NORMALIZE;

	if (fmesa->afb.dirty)
		afb_emit_state(ctx);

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
			 !getenv("FFB_NO_TCL");
	fmesa->afb.dirty = AFB_DIRTY_ALL;
	fmesa->afb.fmt = -1;
	fmesa->afb.raster = 0x04000016;	/* kernel context default */
	fmesa->afb.shade = 0;
	fmesa->afb.fg_alpha = 0xff000000;
}
