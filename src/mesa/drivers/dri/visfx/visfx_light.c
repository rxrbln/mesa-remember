// SPDX-License-Identifier: MIT
/*
 * HP VISUALIZE-FX5/FX10 lighting, normal matrix and user clip planes on the card
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * legoValidateXformLights / _hpDSM_glMaterialf registers (gl-xform.md, gl-left.md); the
 * light components go as single words to their strided registers, not HP's strided headers.
 */
#include <math.h>

#include "main/mtypes.h"
#include "main/macros.h"
#include "math/m_matrix.h"

#include "visfx_context.h"

/* light i component k of a strided array: 8 lights of 4 bytes, components 0x20 apart */
#define VISFX_LIGHT_REG(base, k, i)	((base) + 0x20 * (k) + 4 * (i))
#define VISFX_L_AMBIENT			0xc90000
#define VISFX_L_DIFFUSE			0xc90060
#define VISFX_L_SPECULAR		0xc900c0
#define VISFX_L_POSITION		0xc90120
#define VISFX_L_SPOT_DIR		0xc90180	/* negated */
#define VISFX_L_SPOT_EXP		0xc901e0
#define VISFX_L_SPOT_COS		0xc90200
#define VISFX_L_ATTEN			0xc90220
#define VISFX_L_SPOT_EXP_INT		0xc90280
#define VISFX_L_HALF			0xc90ea0
#define VISFX_LM_AMBIENT		0xc80e00
#define VISFX_MAT(face)			(0xc80c00 + 0x100 * (face))
#define VISFX_NORMAL_MATRIX		0xc80380
#define VISFX_CLIP_PLANE(p)		(0xc80b90 + 0x10 * (p))
/* 0xcb0010: lighting active bit 0 (inferred), local viewer bit 7, two side bits 3 and 25 */
#define VISFX_LF_LIGHTING		(1u << 0)
#define VISFX_LF_LOCAL_VIEWER		(1u << 7)
#define VISFX_LF_TWO_SIDE		((1u << 3) | (1u << 25))

#define VISFX_LIGHTS			8

unsigned visfx_light_dw(void)
{
	return VISFX_LIGHTS * 24 * 2 + 2 * (5 * 4 + 3) + 4 + 10 + 6 * 5;
}

/* lighting the card evaluates: no colour material or separate specular colour */
bool visfx_light_hw_ok(struct gl_context *ctx)
{
	return visfx_has(visfx_context(ctx), VISFX_F_LIGHT) && !ctx->Light.ColorMaterialEnabled &&
	       ctx->Light.Model.ColorControl == GL_SINGLE_COLOR;
}

uint32_t visfx_light_bits(const struct gl_context *ctx)
{
	if (!ctx->Light.Enabled)
		return 0;
	return VISFX_LF_LIGHTING | (ctx->Light.Model.LocalViewer ? VISFX_LF_LOCAL_VIEWER : 0) |
	       (ctx->Light.Model.TwoSide ? VISFX_LF_TWO_SIDE : 0);
}

static void visfx_light_floats(struct visfx_context *vctx, uint32_t base, unsigned i,
			       const GLfloat *v, unsigned n)
{
	unsigned k;

	for (k = 0; k < n; k++)
		visfx_state1(vctx, VISFX_LIGHT_REG(base, k, i), visfx_fui(v[k]));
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
		n[k] = mv->inv[order[k]];
	visfx_floats(vctx, VISFX_NORMAL_MATRIX, n, 9);
}

/* eye space planes (inferred); enable bits are open: a disabled plane is (0, 0, 0, 1) */
void visfx_clip_planes_emit(struct visfx_context *vctx)
{
	static const GLfloat open_plane[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	const struct gl_context *ctx = &vctx->ctx;
	unsigned p;

	for (p = 0; p < 6; p++)
		visfx_floats(vctx, VISFX_CLIP_PLANE(p),
			     ctx->Transform.ClipPlanesEnabled & (1u << p) ?
			     ctx->Transform.EyeUserPlane[p] : open_plane, 4);
}

/*
 * Materials, light model and all eight lights; the light enable mask register is open, so a
 * disabled light gets black colours and adds nothing
 */
void visfx_light_emit(struct visfx_context *vctx)
{
	struct gl_context *ctx = &vctx->ctx;
	static const GLfloat black[3];
	unsigned f, i;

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
		const bool on = l->Enabled;
		const GLfloat atten[3] = { lu->ConstantAttenuation, lu->LinearAttenuation,
					   lu->QuadraticAttenuation };
		const GLfloat spot[3] = { -l->_NormSpotDirection[0], -l->_NormSpotDirection[1],
					  -l->_NormSpotDirection[2] };

		visfx_light_floats(vctx, VISFX_L_AMBIENT, i, on ? lu->Ambient : black, 3);
		visfx_light_floats(vctx, VISFX_L_DIFFUSE, i, on ? lu->Diffuse : black, 3);
		visfx_light_floats(vctx, VISFX_L_SPECULAR, i, on ? lu->Specular : black, 3);
		if (!on)
			continue;
		/* inferred: eye position of local lights, the normalized direction of infinite ones */
		visfx_light_floats(vctx, VISFX_L_POSITION, i,
				   lu->EyePosition[3] != 0.0f ? lu->EyePosition : l->_VP_inf_norm, 3);
		visfx_light_floats(vctx, VISFX_L_SPOT_DIR, i, spot, 3);
		visfx_state1(vctx, VISFX_LIGHT_REG(VISFX_L_SPOT_EXP, 0, i), visfx_fui(lu->SpotExponent));
		visfx_state1(vctx, VISFX_LIGHT_REG(VISFX_L_SPOT_EXP_INT, 0, i), (uint32_t)lu->SpotExponent);
		visfx_state1(vctx, VISFX_LIGHT_REG(VISFX_L_SPOT_COS, 0, i), visfx_fui(lu->_CosCutoff));
		visfx_light_floats(vctx, VISFX_L_ATTEN, i, atten, 3);
		visfx_light_floats(vctx, VISFX_L_HALF, i, l->_h_inf_norm, 3);
	}
}
