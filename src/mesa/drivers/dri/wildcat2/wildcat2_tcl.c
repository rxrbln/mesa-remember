// SPDX-License-Identifier: MIT
/*
 * 3Dlabs Wildcat II transform and lighting on the geometry accelerator
 * (docs/wildcat2/TCL-NOTES.md; tools/wildcat2/gastate.py tcl_state, verified
 * against both vendor ICDs): routine selectors of lit, texgen and user clip
 * plane states, and the GA parameter blocks of object-space vertices.
 * Matrices go to the GA row-major; Mesa's are column-major.
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#include <math.h>

#include "main/context.h"
#include "main/macros.h"
#include "main/state.h"
#include "tnl/t_context.h"

#include "wildcat2_context.h"
#include "wildcat2_gastate.h"

/* element (r, c) of a Mesa matrix */
#define M(m, r, c)	((m)[(c) * 4 + (r)])

static uint32_t wc2_f32(double v)
{
	return fui((float)v);
}

static bool wc2_inv3(const double a[3][3], double o[3][3])
{
	double d = a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) -
		   a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0]) +
		   a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
	int r, c;

	if (fabs(d) < 1e-30)
		return false;
	for (r = 0; r < 3; r++)
		for (c = 0; c < 3; c++) {
			int r1 = (c + 1) % 3, r2 = (c + 2) % 3, c1 = (r + 1) % 3, c2 = (r + 2) % 3;

			o[r][c] = (a[r1][c1] * a[r2][c2] - a[r1][c2] * a[r2][c1]) / d;
		}
	return true;
}

static void wc2_mv3(const GLfloat *m, double a[3][3])
{
	int r, c;

	for (r = 0; r < 3; r++)
		for (c = 0; c < 3; c++)
			a[r][c] = M(m, r, c);
}

/* |M^T - M^-1| <= 1e-4 on the upper 3x3 (ICD 0x1c066c30) */
static bool wc2_ortho(const double a[3][3])
{
	double inv[3][3];
	int r, c;

	if (!wc2_inv3(a, inv))
		return false;
	for (r = 0; r < 3; r++)
		for (c = 0; c < 3; c++)
			if (fabs(a[c][r] - inv[r][c]) > 1e-4)
				return false;
	return true;
}

/* modelview class +0xa4: 4 orthonormal, 0x20 uniform scale (gastate mv_record_flags) */
static unsigned wc2_mv_flags(struct gl_context *ctx)
{
	double a[3][3], l[3];
	int j, r;

	wc2_mv3(ctx->ModelviewMatrixStack.Top->m, a);
	if (wc2_ortho(a))
		return 4;
	for (j = 0; j < 3; j++) {
		l[j] = 0.0;
		for (r = 0; r < 3; r++)
			l[j] += a[j][r] * a[j][r];
	}
	if (!l[0] || fabs(l[0] - l[1]) > l[0] * 1e-4 || fabs(l[0] - l[2]) > l[0] * 1e-4)
		return 0;
	if (ctx->Transform.RescaleNormals) {
		double s = sqrt(l[0]);

		for (j = 0; j < 3; j++)
			for (r = 0; r < 3; r++)
				a[j][r] /= s;
		if (wc2_ortho(a))
			return 0x24;
	}
	return 0x20;
}

static GLenum wc2_texgen_mode(struct gl_context *ctx, unsigned i)
{
	const struct gl_fixedfunc_texture_unit *u = &ctx->Texture.FixedFuncUnit[0];
	const struct gl_texgen *g[4] = { &u->GenS, &u->GenT, &u->GenR, &u->GenQ };

	return u->TexGenEnabled & (1 << i) ? g[i]->Mode : 0;
}

static bool wc2_inv4(const GLfloat *m, double o[4][4]);

/* a VB of a TCL state the GA can draw: whole line loops, no per-vertex materials, an invertible MV */
bool wc2_tcl_vb_ok(struct gl_context *ctx)
{
	struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
	double inv[4][4];
	GLuint i;

	for (i = 0; i < VB->PrimitiveCount; i++)
		if (VB->Primitive[i].mode == GL_LINE_LOOP &&
		    (!VB->Primitive[i].begin || !VB->Primitive[i].end))
			return false;
	if (!ctx->Light.Enabled && !ctx->Transform.ClipPlanesEnabled)
		return true;
	for (i = _TNL_FIRST_MAT; i <= _TNL_LAST_MAT; i++)
		if (VB->AttribPtr[i]->stride)
			return false;
	return wc2_inv4(ctx->ModelviewMatrixStack.Top->m, inv);
}

/* a state the GA can transform: no vertex program, texgen modes of the GA */
bool wc2_tcl_capable(struct gl_context *ctx)
{
	unsigned i;

	if (_mesa_arb_vertex_program_enabled(ctx) || ctx->Point._Attenuated || ctx->Point.PointSprite ||
	    ctx->Transform.ClipPlanesEnabled & ~0x3fu)
		return false;
	if (ctx->Texture._EnabledCoordUnits & 1)
		for (i = 0; i < 4; i++) {
			GLenum m = wc2_texgen_mode(ctx, i);

			if (m && m != GL_OBJECT_LINEAR && m != GL_EYE_LINEAR &&
			    !(m == GL_SPHERE_MAP && i < 2))
				return false;
		}
	return true;
}

/* Gauss-Jordan with partial pivoting (gastate mat4_inverse) */
static bool wc2_inv4(const GLfloat *m, double o[4][4])
{
	double a[4][8];
	int r, c, k, p;

	for (r = 0; r < 4; r++)
		for (c = 0; c < 8; c++)
			a[r][c] = c < 4 ? M(m, r, c) : c - 4 == r;
	for (c = 0; c < 4; c++) {
		double d;

		for (p = c, r = c + 1; r < 4; r++)
			if (fabs(a[r][c]) > fabs(a[p][c]))
				p = r;
		if (fabs(a[p][c]) < 1e-30)
			return false;
		for (k = 0; k < 8; k++) {
			double t = a[c][k];

			a[c][k] = a[p][k];
			a[p][k] = t;
		}
		d = a[c][c];
		for (k = 0; k < 8; k++)
			a[c][k] /= d;
		for (r = 0; r < 4; r++)
			if (r != c && a[r][c] != 0.0) {
				double f = a[r][c];

				for (k = 0; k < 8; k++)
					a[r][k] -= f * a[c][k];
			}
	}
	for (r = 0; r < 4; r++)
		for (c = 0; c < 4; c++)
			o[r][c] = a[r][c + 4];
	return true;
}

static bool wc2_light_positional(const struct gl_light_uniforms *l)
{
	return l->EyePosition[3] != 0.0f;
}

/* the ICD flag word with lighting, texgen and texture matrix (gastate flags) */
static uint32_t wc2_tcl_flags(struct gl_context *ctx, uint32_t f)
{
	GLbitfield mask = ctx->Light._EnabledLights;
	bool spot = false, att = false, local = false, eye;
	unsigned mvf, i;

	if (f & 0x100) {
		if (ctx->Texture._TexMatEnabled & 1)
			f |= 0x200;
		for (i = 0; i < 4; i++) {
			GLenum m = wc2_texgen_mode(ctx, i);

			if (m == GL_SPHERE_MAP && i < 2)
				f |= 0x1000;
			else if (m == GL_EYE_LINEAR)
				f |= 0x2000;
			else if (m == GL_OBJECT_LINEAR)
				f |= 0x4000;
		}
	}
	if (!ctx->Light.Enabled)
		return f;
	while (mask) {
		const struct gl_light_uniforms *l = &ctx->Light.LightSource[u_bit_scan(&mask)];

		spot |= l->SpotCutoff != 180.0f;
		att |= wc2_light_positional(l) && (l->ConstantAttenuation != 1.0f ||
						   l->LinearAttenuation != 0.0f ||
						   l->QuadraticAttenuation != 0.0f);
		local |= wc2_light_positional(l);
	}
	mvf = wc2_mv_flags(ctx);
	if (spot || att || ctx->Light.Model.LocalViewer)
		eye = true;
	else if (ctx->Transform.Normalize)
		eye = local || !(mvf & 0x24);
	else
		eye = !(mvf & 4);
	if (eye)
		f |= 0x200000;
	if (local)
		f |= 0x400000;
	if (spot || att)
		f |= 0x800000;
	if (ctx->Light.Model.ColorControl == GL_SEPARATE_SPECULAR_COLOR)
		f |= 0x4000000;
	/* lighting is active unless the texture replaces RGBA (0x1c02af99) */
	if (!(f & 0x20000) || f & 0x4000000) {
		f |= 0x100000;
		if (ctx->Light.Model.LocalViewer)
			f |= 0x2000000;
		if (ctx->Light.Model.TwoSide)
			f |= 0x1000000;
		if (!(mvf & 4) && f & 0x100 && f & 0x1000)
			f |= 0x200000;
	}
	return f;
}

/* ICD ctx+0x12429 (gastate light_code) */
static unsigned wc2_light_code(struct gl_context *ctx, uint32_t f, unsigned nlights)
{
	if (ctx->Transform.Normalize)
		f |= 0x200000;
	if (!(f & 0x100000))
		return 0;
	if ((f & 0x4010000) == 0x10000)
		return 1;
	if (!nlights)
		return 2;
	if (f & 0x800000)
		return 8;
	if (f & 0x2000000 && (f & 0x400000 || !(f & 0x200000)))
		return 8;
	if (f & 0x400000)
		return f & 0x200000 ? 7 : 6;
	if (f & 0x200000)
		return f & 0x2000000 ? 5 : 4;
	return 3;
}

/* vertex class and header argument (gastate vertex_class_tcl) */
static unsigned wc2_vertex_class(struct gl_context *ctx, const struct wc2_hwstate *hw, uint32_t f,
				 unsigned *arg)
{
	bool lit = (f & 0x130000) == 0x100000 || (f & 0x4000100) == 0x4000100;
	unsigned c = hw->sel100 == WC2_SEL100_USERCLIP ? 0x20 : 0;

	*arg = 0;
	if (lit && (f & 0x2c00000 || !hw->nlights)) {
		c |= 0x40;
	} else if (f & 0x100 && f & 0x600) {
		c |= 0x40;
	} else if (f & 0x100 && f & 0x7000) {
		c |= 0x40;
		if (hw->sel370[0] == WC2_SEL370_EYE && hw->sel370[1] == WC2_SEL370_EYE &&
		    hw->sel370[2] == WC2_SEL370_OFF && hw->sel370[3] == WC2_SEL370_OFF)
			*arg = 1;
	}
	if (f & 0x100 || hw->fog_table)
		c |= 4;
	if ((f & 0x120000) == 0x100000 || f & 0x4000000)
		c |= 2;
	if ((f & 0x210000) == 0x200000)
		c |= 1;
	if (ctx->Transform.Normalize)
		*arg |= 2;
	return c;
}

/* the ten per-primitive headers (gastate vertex_headers_class, ICD 0x1c076960) */
static void wc2_vertex_headers(struct gl_context *ctx, struct wc2_hwstate *hw, uint32_t f,
			       unsigned c, unsigned arg)
{
	unsigned n = hw->nlights, i;
	uint32_t base, b40, face, smooth, t, clip = (c & 0x20) << 17;
	bool cull = ctx->Polygon.CullFlag;
	GLenum fm = ctx->Polygon.FrontMode, bm = ctx->Polygon.BackMode;
	bool fill = fm == GL_FILL && bm == GL_FILL, same = fm == bm;
	bool ptmode = fm == GL_POINT || bm == GL_POINT;

	if (c & 0x20)
		c &= ~0x40u;
	if (arg & 2)
		c |= 1;
	base = wc2_vtxhdr[c];
	b40 = wc2_vtxhdr[c | 0x40];
	if (n > 1 && !(c & 0x20)) {
		face = wc2_vtxhdr[c | 0x48];
		smooth = wc2_vtxhdr[c | 0x50];
	} else {
		face = wc2_vtxhdr[c | 8];
		smooth = wc2_vtxhdr[c | 0x10];
	}
	hw->vtx_hdr[0] = hw->point_smooth ? smooth : n <= 1 ? base : b40;
	for (i = 1; i < 4; i++)
		hw->vtx_hdr[i] = n <= 1 ? base : b40;
	if ((f & 0x40 && !fill) || (hw->point_smooth && ptmode) || (arg & 2 && c == 2)) {
		for (i = 4; i < 9; i++)
			hw->vtx_hdr[i] = smooth;
		hw->vtx_hdr[9] = (fill ? 0x79000401 : 0x79800401) | clip;
		return;
	}
	if (!cull && same && !(f & 0x1000000 && (f & 0x4020000) != 0x20000)) {
		t = !(c & 0x40) && n > 1 ? (base == 0x74800401 ? 0x74400401 : b40) : base;
		for (i = 4; i < 9; i++)
			hw->vtx_hdr[i] = t;
		hw->vtx_hdr[9] = fill ? t : 0x78800401 | clip;
		return;
	}
	for (i = 4; i < 9; i++)
		hw->vtx_hdr[i] = face;
	hw->vtx_hdr[9] = fill ? face : 0x79800401 | clip;
	if (!cull && f & 0x1000000 && n == 1 && same && !(f & 0x4000000) && !hw->fog_table &&
	    !(arg & 2)) {
		if (c == 2 || c == 6)
			hw->vtx_hdr[4] = hw->vtx_hdr[5] = 0x75800401;
		else if (arg & 1 && c == 0x46)
			hw->vtx_hdr[4] = hw->vtx_hdr[5] = 0x75c00401;
	}
	if (c == 2 && n == 1 && !(arg & 2) && !(f & 0x4000000) && cull && fill && !(f & 0x1000000))
		hw->vtx_hdr[4] = hw->vtx_hdr[5] = 0x77800401;
}

static uint32_t wc2_pmode(GLenum m, uint32_t w)
{
	return w | (m == GL_POINT ? 0x800000 : m == GL_LINE ? 0x800001 : 2);
}

static uint32_t wc2_cm_bit(GLenum mode)
{
	switch (mode) {
	case GL_AMBIENT: return WC2_CM_AMBIENT;
	case GL_DIFFUSE: return WC2_CM_DIFFUSE;
	case GL_SPECULAR: return WC2_CM_SPECULAR;
	case GL_EMISSION: return WC2_CM_EMISSION;
	default: return WC2_CM_AMBIENT_AND_DIFFUSE;
	}
}

/*
 * Selectors of a state with GA lighting, texgen, a texture matrix or user
 * clip planes (gastate ga_state); f holds the base flags of wc2_compute.
 * Filled polygons, no multisample, no separate specular.
 */
void wc2_tcl_selectors(struct gl_context *ctx, struct wc2_hwstate *hw, uint32_t f)
{
	bool ccw = ctx->Polygon.FrontFace == GL_CCW;
	bool cull = ctx->Polygon.CullFlag && ctx->Polygon.CullFaceMode != GL_FRONT_AND_BACK;
	bool cfront = cull && ctx->Polygon.CullFaceMode == GL_FRONT;
	bool fog = hw->fog_table != NULL;
	unsigned lc, c, arg, i, mask = 0;
	uint32_t base;

	f = wc2_tcl_flags(ctx, f);
	hw->nlights = ctx->Light.Enabled ? util_bitcount(ctx->Light._EnabledLights) : 0;
	hw->tcl_flags = f;

	hw->sel0d8 &= 0xf0;
	if (!(f & 0x100))
		hw->sel0d8 = 0;
	if (ctx->Transform.Normalize)
		hw->sel0d8 |= 1;
	if (ctx->Light.Model.LocalViewer)
		hw->sel0d8 |= 4;
	if (f & 0x1000000)
		hw->sel0d8 |= 0x100;
	hw->sel0d8 |= hw->nlights << 11;

	hw->sel100 = ctx->Transform.ClipPlanesEnabled ? WC2_SEL100_USERCLIP : WC2_SEL100_NOCLIP;
	if (!(f & 0x1000000) && !cull && ctx->Polygon.FrontMode == ctx->Polygon.BackMode)
		hw->sel128 = 0;
	else
		hw->sel128 = (ccw ? 0x408000f8 : 0xc00000f8) |
			     (cull ? (cfront ? 0x4000 : 0x15000) : f & 0x1000000 ? 0x300 : 0x100);

	/* texgen routines 0x198 / 0x370 (ICD 0x1c0025e0) */
	for (i = 0; i < 4; i++)
		mask |= wc2_texgen_mode(ctx, i) ? 1 << i : 0;
	memset(hw->sel370, 0, sizeof(hw->sel370));
	if (!(f & 0x100)) {
		hw->sel198 = 0;
	} else if (mask == 3 && wc2_texgen_mode(ctx, 0) == wc2_texgen_mode(ctx, 1) && !(f & 0x200)) {
		GLenum m = wc2_texgen_mode(ctx, 0);
		uint32_t s = m == GL_SPHERE_MAP ? WC2_SEL370_SPHERE : m == GL_EYE_LINEAR ?
			     WC2_SEL370_EYE : WC2_SEL370_OBJECT;

		hw->sel198 = m == GL_SPHERE_MAP ? WC2_SEL198_SPHERE_ST : m == GL_EYE_LINEAR ?
			     WC2_SEL198_EYE_ST : WC2_SEL198_OBJ_ST;
		hw->sel370[0] = hw->sel370[1] = s;
		hw->sel370[2] = hw->sel370[3] = WC2_SEL370_OFF;
	} else if (mask) {
		hw->sel198 = WC2_SEL198_GENERAL;
		for (i = 0; i < 4; i++) {
			GLenum m = wc2_texgen_mode(ctx, i);

			hw->sel370[i] = !m ? WC2_SEL370_OFF : m == GL_EYE_LINEAR ? WC2_SEL370_EYE :
					m == GL_OBJECT_LINEAR ? WC2_SEL370_OBJECT : WC2_SEL370_SPHERE;
		}
	} else {
		hw->sel198 = f & 0x200 ? WC2_SEL198_TEXMAT : WC2_SEL198_NONE;
	}

	/* separate specular: route, colour routine and the rasteriser's add (FEATURES-NOTES 11.1) */
	if (f & 0x100 && f & 0x4000000) {
		unsigned idx = (!(f & 0x20000) && (!(f & 0x10000) || f & 1)) | 4 | 2 |
			       (ctx->Light.ShadeModel == GL_FLAT ? 8 : 0);

		hw->route[4] |= f & 1 ? 0x30c000 : 0x104000;
		hw->sel0f0[1] = wc2_sel0f0[idx];
		hw->sel0f0[0] = f & 0x80 ? WC2_SEL0F0_OFFSET_SLOPE : hw->sel0f0[1];
	}
	if (f & 0x100000 && f & 0x4000000 && f & 0x100)
		hw->g1[0] |= WC2_G1_SPECULAR;

	/* polygon modes per face in 0x0b0 (FEATURES-NOTES 5, unfilled in the GA) */
	{
		uint32_t w = hw->route[4];
		uint32_t fr = wc2_pmode(ctx->Polygon.FrontMode, w), bk = wc2_pmode(ctx->Polygon.BackMode, w);
		bool ptmode = ctx->Polygon.FrontMode == GL_POINT || ctx->Polygon.BackMode == GL_POINT;

		hw->route[0] = fr;
		hw->route[1] = bk;
		hw->route[2] = fr & ~0x800000u;
		hw->route[3] = bk & ~0x800000u;
		hw->route[4] = fr & ~0x800003u;
		if (hw->point_smooth && ptmode) {
			hw->sel0e0[1] = WC2_SEL0E0_PSMOOTH_POINTMODE;
			hw->sel0f0[0] = f & 0x80 ? WC2_SEL0F0_PSMOOTH_OFFSET : WC2_SEL0F0_PSMOOTH;
		}
		hw->sel0e0[0] = f & 0x80 ? WC2_SEL0E0_OFFSET_SLOPE : hw->sel0e0[1];
	}

	lc = wc2_light_code(ctx, f, hw->nlights);
	hw->sel190 = wc2_sel190[lc | (fog ? 0x10 : 0)];

	/* 0x168 colour/texture routine, 0x0d8 bit 3 */
	if (!(f & 0x100000) && !fog) {
		hw->sel168 = f & 0x100 ? WC2_SEL168_TEX : WC2_SEL168_FLAT_COLOR;
	} else if (f & 0x100 && (hw->sel198 != WC2_SEL198_NONE || f & 0x400 || lc < 6)) {
		hw->sel168 = WC2_SEL168_TEX_LIT;
	} else {
		if (f & 0x100 && hw->sel0d8 & 0x30)
			hw->sel0d8 |= 8;
		hw->sel168 = WC2_SEL168_LIT_OR_FOG;
	}
	base = hw->sel168 == WC2_SEL168_TEX ? WC2_SEL130_DRAW_TEX : WC2_SEL130_DRAW;
	hw->sel130[0] = (ccw ? cfront : cull && !cfront) ? WC2_SEL130_CULL : base;
	hw->sel130[1] = (ccw ? cull && !cfront : cfront) ? WC2_SEL130_CULL : base;

	/* light model ambient and the sum of the light ambients in float, highest light first */
	for (i = 0; i < 3; i++) {
		float t = ctx->Light.Model.Ambient[i];
		int k;

		hw->amb150[i] = fui(t);
		if (ctx->Light.Enabled)
			for (k = MAX_LIGHTS - 1; k >= 0; k--)
				if (ctx->Light._EnabledLights & (1u << k))
					t += ctx->Light.LightSource[k].Ambient[i];
		hw->amb170[i] = fui(t);
	}
	/* matrix needs (ICD ctx+0x12428) */
	hw->need = 0;
	if ((f & 0x600000) == 0x600000 || f & 0x2800000 || (f & 0x100 && f & 0x3000) || fog)
		hw->need |= 1;
	if (f & 0x2e00000 || (f & 0x100 && f & 0x1000))
		hw->need |= 2;
	if (ctx->Transform.Normalize && !(hw->need & 2))
		hw->need |= 4;

	hw->cm = WC2_GA_COLOR_MATERIAL;
	if (ctx->Light.ColorMaterialEnabled) {
		uint32_t b = wc2_cm_bit(ctx->Light.ColorMaterialMode);

		hw->cm |= ctx->Light.ColorMaterialFace == GL_BACK ? b << 1 :
			  ctx->Light.ColorMaterialFace == GL_FRONT ? b : b | b << 1;
	}

	c = wc2_vertex_class(ctx, hw, f, &arg);
	wc2_vertex_headers(ctx, hw, f, c, arg);
	hw->tcl_model = true;
}

/* row-major payload of a Mesa matrix */
static void wc2_ga_matrix(uint32_t *o, const GLfloat *m)
{
	unsigned i;

	for (i = 0; i < 16; i++)
		o[i] = fui(M(m, i >> 2, i & 3));
}

static void wc2_norm3(double *v)
{
	double d = sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);

	if (d != 0.0 && d != 1.0) {
		v[0] /= d;
		v[1] /= d;
		v[2] /= d;
	}
}

/*
 * Light records 0x4e0 (gastate light_records): 22 words per enabled light,
 * highest index first, an even count; positions divided by w (GL; the ICD
 * leaves w out).  minv is the inverse modelview for object-space lights.
 */
static unsigned wc2_light_block(struct gl_context *ctx, const struct wc2_hwstate *hw,
				const double minv[4][4], uint32_t *o)
{
	bool eye = hw->tcl_flags & 0x200000;
	unsigned n = hw->nlights, words = WC2_LIGHT_RECORD_WORDS * (n + (n & 1)), k = 1;
	bool positional = false, spot_any = false;
	int i;

	for (i = 0; i < MAX_LIGHTS; i++)
		if (ctx->Light._EnabledLights & (1u << i)) {
			positional |= wc2_light_positional(&ctx->Light.LightSource[i]);
			spot_any |= ctx->Light.LightSource[i].SpotCutoff != 180.0f;
		}
	o[0] = WC2_GA_LIGHTS | words;
	memset(o + 1, 0, words * sizeof(*o));
	for (i = MAX_LIGHTS - 1; i >= 0; i--) {
		const struct gl_light_uniforms *l = &ctx->Light.LightSource[i];
		double p[4], sd[3] = { l->SpotDirection[0], l->SpotDirection[1], l->SpotDirection[2] };
		uint32_t *r = o + k;
		unsigned j;

		if (!(ctx->Light._EnabledLights & (1u << i)))
			continue;
		k += WC2_LIGHT_RECORD_WORDS;
		for (j = 0; j < 4; j++)
			p[j] = l->EyePosition[j];
		if (p[3] != 0.0) {
			for (j = 0; j < 3; j++)
				p[j] /= p[3];
			p[3] = 1.0;
		}
		wc2_norm3(sd);
		if (!eye) {
			if (positional) {
				for (j = 0; j < 3; j++)
					r[j] = wc2_f32(minv[j][0] * p[0] + minv[j][1] * p[1] +
						       minv[j][2] * p[2] + minv[j][3] * p[3]);
				r[3] = p[3] != 0.0 ? fui(-1.0f) : 0;
				for (j = 0; j < 3; j++)
					r[4 + j] = wc2_f32(-sd[j]);
			} else {
				double ld[3] = { p[0], p[1], p[2] }, h[3], a[3], b[3];

				wc2_norm3(ld);
				h[0] = ld[0];
				h[1] = ld[1];
				h[2] = ld[2] + 1.0;
				wc2_norm3(h);
				for (j = 0; j < 3; j++) {
					a[j] = minv[j][0] * ld[0] + minv[j][1] * ld[1] + minv[j][2] * ld[2];
					b[j] = minv[j][0] * h[0] + minv[j][1] * h[1] + minv[j][2] * h[2];
				}
				wc2_norm3(a);
				wc2_norm3(b);
				for (j = 0; j < 3; j++) {
					r[j] = wc2_f32(a[j]);
					r[4 + j] = wc2_f32(b[j]);
				}
			}
		} else if (!positional && !spot_any) {
			double ld[3] = { p[0], p[1], p[2] }, h[3];

			wc2_norm3(ld);
			h[0] = ld[0];
			h[1] = ld[1];
			h[2] = ld[2] + 1.0;
			wc2_norm3(h);
			for (j = 0; j < 3; j++) {
				r[j] = wc2_f32(ld[j]);
				r[4 + j] = wc2_f32(h[j]);
			}
		} else {
			for (j = 0; j < 3; j++) {
				r[j] = wc2_f32(p[j]);
				r[4 + j] = wc2_f32(-sd[j]);
			}
			r[3] = p[3] != 0.0 ? fui(-1.0f) : 0;
		}
		if (l->SpotCutoff != 180.0f) {
			r[WC2_LREC_SPOTEXP] = fui(l->SpotExponent);
			r[WC2_LREC_SPOTCOS] = wc2_f32(cos((double)l->SpotCutoff * (double)(float)(M_PI / 180.0)));
		} else {
			r[WC2_LREC_SPOTCOS] = fui(-2.0f);
		}
		for (j = 0; j < 3; j++) {
			r[WC2_LREC_AMBIENT + j] = fui(l->Ambient[j]);
			r[WC2_LREC_DIFFUSE + j] = fui(l->Diffuse[j]);
			r[WC2_LREC_SPECULAR + j] = fui(l->Specular[j]);
		}
		if (p[3] != 0.0 && (l->LinearAttenuation != 0.0f || l->QuadraticAttenuation != 0.0f)) {
			r[WC2_LREC_ATTEN] = fui(l->ConstantAttenuation);
			r[WC2_LREC_ATTEN + 1] = fui(l->LinearAttenuation);
			r[WC2_LREC_ATTEN + 2] = fui(l->QuadraticAttenuation);
		} else {
			float k0 = l->ConstantAttenuation;

			r[WC2_LREC_ATTEN] = fui(p[3] != 0.0 && k0 != 0.0f && k0 != 1.0f ? k0 : 1.0f);
		}
	}
	return 1 + words;
}

/* material attributes, FRONT then BACK: ambient, diffuse, specular, emission, shininess */
static void wc2_materials(struct gl_context *ctx, uint32_t o[2][5][4])
{
	static const unsigned attr[5] = { MAT_ATTRIB_FRONT_AMBIENT, MAT_ATTRIB_FRONT_DIFFUSE,
					  MAT_ATTRIB_FRONT_SPECULAR, MAT_ATTRIB_FRONT_EMISSION,
					  MAT_ATTRIB_FRONT_SHININESS };
	unsigned face, k, j;

	for (face = 0; face < 2; face++)
		for (k = 0; k < 5; k++)
			for (j = 0; j < 4; j++)
				o[face][k][j] = fui(ctx->Light.Material.Attrib[attr[k] + face][j]);
}

static const uint8_t wc2_mat_words[5] = { 3, 4, 3, 3, 1 };

/*
 * The GA parameters of the vertices the next draw sends: the identity and
 * the fog matrix for clip space; P x MV and the TCL blocks for object
 * space.  False when the state needs a singular modelview inverse.
 */
bool wc2_tcl_build(struct gl_context *ctx, bool tcl, struct wc2_ga *ga)
{
	struct wc2_context *wctx = wc2_context(ctx);
	const struct wc2_hwstate *hw = &wctx->hw;
	const GLfloat *mv = ctx->ModelviewMatrixStack.Top->m;
	unsigned i, j;

	*ga = wctx->ga;
	ga->tcl = tcl;
	if (!tcl) {
		for (i = 0; i < 16; i++)
			ga->m000[i] = i % 5 ? 0 : fui(1.0f);
		memcpy(ga->m220, hw->fog_eye, sizeof(ga->m220));
		memcpy(ga->m2f0, ga->m000, sizeof(ga->m2f0));
		return true;
	}
	wc2_ga_matrix(ga->m000, ctx->_ModelProjectMatrix.m);
	wc2_ga_matrix(ga->m220, mv);
	if (hw->tcl_model && hw->tex)
		wc2_ga_matrix(ga->m2f0, ctx->TextureMatrixStack[0].Top->m);
	else
		for (i = 0; i < 16; i++)
			ga->m2f0[i] = i % 5 ? 0 : fui(1.0f);
	if (!hw->tcl_model)
		return true;

	/* normal matrix: inverse upper 3x3, with RESCALE (or NORMALIZE and a uniform scale) by 1 / |row 2| */
	if (hw->need & 2) {
		double a[3][3], n[3][3];

		wc2_mv3(mv, a);
		if (!wc2_inv3(a, n))
			return false;
		if (ctx->Transform.RescaleNormals ||
		    (ctx->Transform.Normalize && wc2_mv_flags(ctx) & 0x20)) {
			double d = sqrt(n[2][0] * n[2][0] + n[2][1] * n[2][1] + n[2][2] * n[2][2]);

			if (d)
				for (i = 0; i < 3; i++)
					for (j = 0; j < 3; j++)
						n[i][j] /= d;
		}
		for (i = 0; i < 9; i++)
			ga->nrm[i] = wc2_f32(n[wc2_nrm_perm[i] / 3][wc2_nrm_perm[i] % 3]);
	} else if (hw->need & 4) {
		for (i = 0; i < 9; i++)
			ga->nrm[i] = wc2_nrm_perm[i] % 4 ? 0 : fui(1.0f);
	}

	/* texgen planes 0x390 + 0x20 i: object plane or GL's eye plane */
	ga->texgen_words = 0;
	if (hw->sel198 >= WC2_SEL198_OBJ_ST && hw->sel198 <= WC2_SEL198_GENERAL) {
		const struct gl_fixedfunc_texture_unit *u = &ctx->Texture.FixedFuncUnit[0];

		for (i = 0; i < 4; i++) {
			GLenum m = wc2_texgen_mode(ctx, i);
			const GLfloat *p = m == GL_OBJECT_LINEAR ? u->ObjectPlane[i] :
					   m == GL_EYE_LINEAR ? u->EyePlane[i] : NULL;

			for (j = 0; j < 4; j++)
				ga->texgen[i * 4 + j] = p ? fui(p[j]) : 0;
			if (p)
				ga->texgen_words = 4 * (i + 1);
		}
	}

	/* user clip planes in object space: eye plane x MV */
	if (hw->sel100 == WC2_SEL100_USERCLIP)
		for (i = 0; i < 6; i++)
			for (j = 0; j < 4; j++) {
				const GLfloat *p = ctx->Transform.EyeUserPlane[i];

				ga->clip[i * 4 + j] = ctx->Transform.ClipPlanesEnabled & (1 << i) ?
					wc2_f32((double)p[0] * M(mv, 0, j) + (double)p[1] * M(mv, 1, j) +
						(double)p[2] * M(mv, 2, j) + (double)p[3] * M(mv, 3, j)) : 0;
			}

	ga->light_words = 0;
	if (ctx->Light.Enabled) {
		double minv[4][4];
		bool eye = hw->tcl_flags & 0x200000;

		if (!eye && !wc2_inv4(mv, minv))
			return false;
		ga->light_words = wc2_light_block(ctx, hw, eye ? NULL : minv, ga->lights);
		wc2_materials(ctx, ga->mat);
	}
	return true;
}

static void wc2_out_n(struct wc2_context *wctx, uint32_t hdr, const uint32_t *w, unsigned n)
{
	unsigned i;

	wc2_out(wctx, hdr);
	for (i = 0; i < n; i++)
		wc2_out(wctx, w[i]);
}

/* the blocks of ga that differ from what the GA holds, all with force; space is reserved */
void wc2_tcl_emit_blocks(struct wc2_context *wctx, const struct wc2_ga *ga, bool force)
{
	const struct wc2_hwstate *hw = &wctx->hw;
	struct wc2_ga *cur = &wctx->ga;
	unsigned face, k;

#define CHANGED(f)	(force || memcmp(ga->f, cur->f, sizeof(ga->f)))
	if (CHANGED(m000))
		wc2_out_n(wctx, 0x1d000010, ga->m000, 16);
	if ((hw->fog_table || (ga->tcl && hw->need & 1)) && CHANGED(m220))
		wc2_out_n(wctx, WC2_GA_MODELVIEW, ga->m220, 16);
	if (CHANGED(m2f0))
		wc2_out_n(wctx, 0x1d02f010, ga->m2f0, 16);
	if (ga->tcl && hw->tcl_model) {
		if (hw->need & 6 && CHANGED(nrm))
			wc2_out_n(wctx, WC2_GA_NORMAL_MATRIX, ga->nrm, 9);
		if (ga->texgen_words && (force || ga->texgen_words != cur->texgen_words ||
					 memcmp(ga->texgen, cur->texgen, ga->texgen_words * 4)))
			wc2_out_n(wctx, WC2_GA_TEXGEN_PLANES | ga->texgen_words, ga->texgen,
				  ga->texgen_words);
		if (hw->sel100 == WC2_SEL100_USERCLIP && CHANGED(clip)) {
			wc2_out_n(wctx, WC2_GA_CLIP_PLANES, ga->clip, 24);
			wc2_out(wctx, 0x1c010801);
			wc2_out(wctx, 6);
		}
		if (ga->light_words && (force || ga->light_words != cur->light_words ||
					memcmp(ga->lights, cur->lights, ga->light_words * 4)))
			wc2_out_n(wctx, ga->lights[0], ga->lights + 1, ga->light_words - 1);
		if (ga->light_words)
			for (face = 0; face < 2; face++)
				for (k = 0; k < 5; k++)
					if (force || memcmp(ga->mat[face][k], cur->mat[face][k],
							    sizeof(ga->mat[face][k])))
						wc2_out_n(wctx, 0x30000000 | (WC2_MAT_AMBIENT + 0x10 * k +
							  2 + 2 * face) << 8 | wc2_mat_words[k],
							  ga->mat[face][k], wc2_mat_words[k]);
	}
#undef CHANGED
	*cur = *ga;
}

/* before a draw: the GA parameters of its vertices, outside a primitive */
bool wc2_tcl_emit(struct gl_context *ctx, bool tcl)
{
	struct wc2_context *wctx = wc2_context(ctx);
	struct wc2_ga ga;

	if (!wc2_tcl_build(ctx, tcl, &ga))
		return false;
	if (memcmp(&ga, &wctx->ga, sizeof(ga))) {
		wc2_cmd_space(wctx, WC2_TCL_WORDS);
		wc2_prim_end(wctx);
		wc2_tcl_emit_blocks(wctx, &ga, false);
	}
	return true;
}
