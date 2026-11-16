// SPDX-License-Identifier: MIT
/*
 * HP VISUALIZE-FX5/FX10 lighting, normal matrix and user clip planes on the card
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * legoValidateXformLights / _hpDSM_glMaterialf registers (gl-xform.md, gl-left.md,
 * gl-light2.md) in HP's packets; separate specular colour is not in the hardware.
 */
#include <math.h>

#include "main/mtypes.h"
#include "main/macros.h"
#include "math/m_matrix.h"

#include "util/bitscan.h"
#include "visfx_context.h"

/*
 * HP's strided packets: light i at base + 4 * i, n words 0x20 apart per component, register
 * bits 15..12 = n - 1 (pattern verified, stride semantics inferred, gl-xform.md)
 */
#define VISFX_LIGHT_PKT(base, i, n)	VISFX_PKT(n, (base) + 4 * (i) + (((n) - 1) << 12))
#define VISFX_L_COLORS			0xc90000	/* ambient, diffuse, specular RGB */
#define VISFX_L_POSITION		0xc90120
#define VISFX_L_SPOT_DIR		0xc90180	/* negated */
#define VISFX_L_SPOT_EXP		0xc901e0	/* the pair's second word: cut off 0xc90200 */
#define VISFX_L_ATTEN			0xc90220
#define VISFX_L_SPOT_EXP_INT		0xc90280
#define VISFX_L_HALF			0xc90ea0
#define VISFX_LM_VIEWER			0xc80e00	/* viewer direction, (0, 0, 1) for identity modelview (inferred) */
#define VISFX_LM_AMBIENT		0xc80e0c	/* GL_LIGHT_MODEL_AMBIENT (gl-min-light.md) */
#define VISFX_MAT(face)			(0xc80c00 + 0x100 * (face))
#define VISFX_NORMAL_MATRIX		0xc80380
#define VISFX_CLIP_PLANE(k)		(0xc80b90 + 0x10 * (k))
/* 0xcb0010: lighting active bit 0 (inferred), local viewer bit 7, two side bits 3 and 25 */
#define VISFX_LF_LIGHTING		(1u << 0)
#define VISFX_LF_LOCAL_VIEWER		(1u << 7)
/* the Ga normalises normals unless bit 6 is set (gl-normalize-clip.md) */
#define VISFX_LF_NO_NORMALIZE		(1u << 6)
#define VISFX_LF_TWO_SIDE		((1u << 3) | (1u << 25))

#define VISFX_LIGHTS			8

unsigned visfx_light_dw(void)
{
	return VISFX_LIGHTS * 32 + 4 + 4 + 2 * 22 + 10 + 6 * 5;
}

/* separate specular colour has no hardware path (gl-light2.md): software */
bool visfx_light_hw_ok(struct gl_context *ctx)
{
	GLbitfield on = ctx->Light._EnabledLights;

	if (!visfx_has(visfx_context(ctx), VISFX_F_LIGHT) ||
	    ctx->Light.Model.ColorControl != GL_SINGLE_COLOR)
		return false;
	/* the card's spot term is for positional lights; GL applies it to directional ones too */
	while (on) {
		const unsigned i = u_bit_scan(&on);

		if (ctx->Light.LightSource[i].EyePosition[3] == 0.0f &&
		    ctx->Light.LightSource[i].SpotCutoff != 180.0f)
			return false;
	}
	return true;
}

static bool visfx_light_positional(const struct gl_context *ctx, unsigned i)
{
	return ctx->Light.LightSource[i].EyePosition[3] != 0.0f;
}

static bool visfx_light_spot(const struct gl_context *ctx, unsigned i)
{
	return visfx_light_positional(ctx, i) && ctx->Light.LightSource[i].SpotCutoff != 180.0f;
}

static bool visfx_light_attenuated(const struct gl_context *ctx, unsigned i)
{
	const struct gl_light_uniforms *lu = &ctx->Light.LightSource[i];

	return visfx_light_positional(ctx, i) &&
	       (lu->ConstantAttenuation != 1.0f || lu->LinearAttenuation != 0.0f ||
		lu->QuadraticAttenuation != 0.0f);
}

/* legoUpdateColorMaterial: one sided lighting tracks the back face with the front */
static uint32_t visfx_color_material_bits(const struct gl_context *ctx)
{
	const GLenum face = ctx->Light.ColorMaterialFace;
	uint32_t v = 0;

	if (!ctx->Light.ColorMaterialEnabled)
		return 0;
	if (face != GL_BACK)
		v |= VISFX_RAST_CM_FRONT;
	if (face != GL_FRONT || !ctx->Light.Model.TwoSide)
		v |= VISFX_RAST_CM_BACK;
	switch (ctx->Light.ColorMaterialMode) {
	case GL_AMBIENT:
		return v | VISFX_RAST_CM_AMBIENT;
	case GL_AMBIENT_AND_DIFFUSE:
		return v | VISFX_RAST_CM_AMBIENT | VISFX_RAST_CM_DIFFUSE;
	case GL_SPECULAR:
		return v | VISFX_RAST_CM_SPECULAR;
	case GL_EMISSION:
		return v | VISFX_RAST_CM_EMISSION;
	default:
		return v | VISFX_RAST_CM_DIFFUSE;
	}
}

/* enables and per light masks of legoValidateXformLights in 0xcb0008 / 0xcb0010 / 0xcb0018 */
void visfx_light_bits(const struct gl_context *ctx, struct visfx_hw_state *hw)
{
	const unsigned on = ctx->Light._EnabledLights & ((1u << VISFX_LIGHTS) - 1);
	unsigned spot = 0, pos = 0, att = 0, i;

	for (i = 0; i < VISFX_LIGHTS; i++) {
		if (!(on & (1u << i)))
			continue;
		pos |= visfx_light_positional(ctx, i) ? 1u << i : 0;
		spot |= visfx_light_spot(ctx, i) ? 1u << i : 0;
		att |= visfx_light_attenuated(ctx, i) ? 1u << i : 0;
	}
	hw->polymode |= VISFX_POLY_LIGHTING;
	hw->light_fog |= VISFX_LF_LIGHTING | VISFX_LF_SPOT(spot) | VISFX_LF_POSITIONAL(pos) |
			 (ctx->Light.Model.LocalViewer ? VISFX_LF_LOCAL_VIEWER : 0) |
			 (ctx->Transform.Normalize ? 0 : VISFX_LF_NO_NORMALIZE) |
			 (ctx->Light.Model.TwoSide ? VISFX_LF_TWO_SIDE : 0);
	hw->rast |= VISFX_RAST_LIGHTS(on) | VISFX_RAST_ATTEN(att) | visfx_color_material_bits(ctx);
}

static void visfx_light_floats(struct visfx_context *vctx, uint32_t base, unsigned i,
			       const GLfloat *v, unsigned n)
{
	uint32_t w[9];
	unsigned k;

	for (k = 0; k < n; k++)
		w[k] = visfx_fui(v[k]);
	visfx_state(vctx, VISFX_LIGHT_PKT(base, i, n), w, false);
}

static void visfx_floats(struct visfx_context *vctx, uint32_t reg, const GLfloat *v, unsigned n)
{
	uint32_t w[9];
	unsigned k;

	for (k = 0; k < n; k++)
		w[k] = visfx_fui(v[k]);
	visfx_state(vctx, VISFX_PKT(n, reg), w, false);
}

/* (MV^-1)^T as elements 0, 4, 8, 1, 5, 9, 2, 6, 10 of the inverse */
void visfx_normal_matrix_emit(struct visfx_context *vctx)
{
	GLmatrix *mv = vctx->ctx.ModelviewMatrixStack.Top;
	static const unsigned order[9] = { 0, 4, 8, 1, 5, 9, 2, 6, 10 };
	GLfloat n[9];
	unsigned k;

	_math_matrix_analyse(mv);
	for (k = 0; k < 9; k++)
		n[k] = vctx->eye_normals ? (k % 4 ? 0.0f : 1.0f) : mv->inv[order[k]];
	visfx_floats(vctx, VISFX_NORMAL_MATRIX, n, 9);
}

/*
 * the enabled planes packed into slots 0.. in plane order: p_eye * (V * P)^-1, the space of the
 * 0xc80340 output, scaled to unit length over all four components as _hpPcm_statei (gl-light2.md)
 */
void visfx_clip_planes_emit(struct visfx_context *vctx, const GLfloat vp_inv[16])
{
	const struct gl_context *ctx = &vctx->ctx;
	unsigned p, i, j, k = 0;

	for (p = 0; p < 6; p++) {
		const GLfloat *e = ctx->Transform.EyeUserPlane[p];
		GLfloat w[4], len = 0.0f;

		if (!(ctx->Transform.ClipPlanesEnabled & (1u << p)))
			continue;
		for (j = 0; j < 4; j++) {
			w[j] = 0.0f;
			for (i = 0; i < 4; i++)
				w[j] += e[i] * vp_inv[4 * j + i];
			len += w[j] * w[j];
		}
		if (len > 0.0f)
			for (j = 0, len = 1.0f / sqrtf(len); j < 4; j++)
				w[j] *= len;
		visfx_floats(vctx, VISFX_CLIP_PLANE(k++), w, 4);
	}
}

uint32_t visfx_clip_rast_bits(const struct gl_context *ctx)
{
	return VISFX_RAST_CLIP_COUNT(util_bitcount(ctx->Transform.ClipPlanesEnabled & 0x3f));
}

/* materials, light model and the enabled lights in HP's packets of legoValidateXformLights */
void visfx_light_emit(struct visfx_context *vctx)
{
	struct gl_context *ctx = &vctx->ctx;
	static const GLfloat viewer[3] = { 0.0f, 0.0f, 1.0f };
	unsigned f, i;

	visfx_floats(vctx, VISFX_LM_VIEWER, viewer, 3);
	visfx_floats(vctx, VISFX_LM_AMBIENT, ctx->Light.Model.Ambient, 3);
	for (f = 0; f < 2; f++) {
		const GLfloat *n = ctx->Light.Material.Attrib[MAT_ATTRIB_SHININESS(f)];

		visfx_floats(vctx, VISFX_MAT(f) + 0x00, ctx->Light.Material.Attrib[MAT_ATTRIB_AMBIENT(f)], 3);
		visfx_floats(vctx, VISFX_MAT(f) + 0x0c, ctx->Light.Material.Attrib[MAT_ATTRIB_DIFFUSE(f)], 3);
		visfx_floats(vctx, VISFX_MAT(f) + 0x18, ctx->Light.Material.Attrib[MAT_ATTRIB_SPECULAR(f)], 3);
		visfx_floats(vctx, VISFX_MAT(f) + 0x24, ctx->Light.Material.Attrib[MAT_ATTRIB_EMISSION(f)], 3);
		visfx_floats(vctx, VISFX_MAT(f) + 0x3c, &ctx->Light.Material.Attrib[MAT_ATTRIB_DIFFUSE(f)][3], 1);
		/* int(n), pow(1/512, 1/n) as the specular cut off (pow inferred), ~1e-21 for n == 0 */
		visfx_state1(vctx, VISFX_MAT(f) + 0x38, (uint32_t)n[0]);
		visfx_state1(vctx, VISFX_MAT(f) + 0x30,
			     visfx_fui(n[0] > 0.0f ? powf(1.0f / 512.0f, 1.0f / n[0]) : 1e-21f));
	}
	for (i = 0; i < VISFX_LIGHTS; i++) {
		const struct gl_light_uniforms *lu = &ctx->Light.LightSource[i];
		const struct gl_light *l = &ctx->Light.Light[i];
		GLfloat c[9];
		unsigned k;

		if (!(ctx->Light._EnabledLights & (1u << i)))
			continue;
		for (k = 0; k < 3; k++) {
			c[k] = lu->Ambient[k];
			c[3 + k] = lu->Diffuse[k];
			c[6 + k] = lu->Specular[k];
		}
		visfx_light_floats(vctx, VISFX_L_COLORS, i, c, 9);
		/* inferred: eye position of local lights, the normalized direction of infinite ones */
		visfx_light_floats(vctx, VISFX_L_POSITION, i,
				   visfx_light_positional(ctx, i) ? lu->EyePosition : l->_VP_inf_norm, 3);
		if (visfx_light_spot(ctx, i)) {
			const GLfloat spot[3] = { -l->_NormSpotDirection[0], -l->_NormSpotDirection[1],
						  -l->_NormSpotDirection[2] };
			const GLfloat ec[2] = { lu->SpotExponent, lu->_CosCutoff };

			visfx_light_floats(vctx, VISFX_L_SPOT_DIR, i, spot, 3);
			/*
			 * exponent and cut off always as HP's pair packet (one shadow entry for both
			 * registers), an integer exponent also as int for the fast power path
			 */
			visfx_light_floats(vctx, VISFX_L_SPOT_EXP, i, ec, 2);
			if (lu->SpotExponent == floorf(lu->SpotExponent))
				visfx_state1(vctx, VISFX_L_SPOT_EXP_INT + 4 * i, (uint32_t)lu->SpotExponent);
		}
		if (visfx_light_attenuated(ctx, i)) {
			const GLfloat atten[3] = { lu->ConstantAttenuation, lu->LinearAttenuation,
						   lu->QuadraticAttenuation };

			visfx_light_floats(vctx, VISFX_L_ATTEN, i, atten, 3);
		}
		if (!visfx_light_positional(ctx, i))
			visfx_light_floats(vctx, VISFX_L_HALF, i, l->_h_inf_norm, 3);
	}
}
