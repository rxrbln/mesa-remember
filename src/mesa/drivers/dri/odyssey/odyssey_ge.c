// SPDX-License-Identifier: MIT
/*
 * SGI VPro (Odyssey) geometry engine parameters
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * The board keeps depth as normalized eye distance between the near and
 * far plane (2^33 scale), so the viewport/matrix block 0x9080bdc8 and the
 * vector 0x908091df are not a plain viewport * projection product.  This
 * file models the IRIX 6.5.22 IP30ODSY libGLcore routines that build them
 * (static disassembly, S; checked against the traced blocks of 3D 10, T):
 * __glUpdateViewport 0xdab52e4, __glUpdateDepthRange 0xdab4154,
 * __glOdysseyUpdateTransform 0xd9f5c20, __glOdysseyValidateMatrixComb
 * 0xd9f6468, __glOdysseyWindowToEyeZ 0xd9f802c, ...NormalizedEyeZ
 * 0xd9f8280, and __glOdysseyValidateFog (the odsy_fog.py model, S + T).
 * Mesa matrices are column major, libGLcore's are row-vector matrices: both
 * store GL element (r, c) at index 4c + r.
 */
#include <math.h>
#include <string.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/macros.h"
#include "main/viewport.h"
#include "math/m_matrix.h"

#include "odyssey_context.h"

/* libGLcore constants (.rodata at gp-0x7f84 - 0x290 .. - 0x1e0, S) */
#define K_FAR		8589901824.0
#define K_FAR1		8589901823.0
#define K_COMB		0.99999999
#define VIEWPORT_EPS	(1.0f / 256.0f)		/* ctx+0xe5c: 239.99609375 at 480 rows (T) */

/* __glOdysseyUpdateTransform, branch without the ctx+0x19dc4 option */
static void ody_update_nf(struct ody_xform *xf, const GLfloat *P)
{
	const double m1 = -1.0;
	double A, B, C, D, n0, f0, pole;

	if (P[2] == 0.0f && P[3] == 0.0f && P[6] == 0.0f && P[7] == 0.0f) {
		A = P[10];
		B = P[11];
	} else {
		A = sqrt((double)P[10] * P[10] + ((double)P[2] * P[2] + (double)P[6] * P[6]));
		B = sqrt((double)P[11] * P[11] + ((double)P[3] * P[3] + (double)P[7] * P[7]));
		if (P[10] < 0.0f)
			A = -A;
		if (P[11] < 0.0f)
			B = -B;
	}
	C = P[14];
	D = P[15];

	if (B == 0.0) {
		if (A == 0.0) {
			n0 = K_FAR;
			f0 = -K_FAR;
		} else {
			f0 = -(C - D) / A;
			n0 = -(C - m1 * D) / A;
		}
	} else if (A == B * m1) {
		f0 = -(C - D) / (A - B);
		pole = -D / B;
		if (B > 0.0) {
			if (f0 <= pole) {
				n0 = K_FAR1;
				f0 = K_FAR;
			} else {
				n0 = f0 + K_FAR;
			}
		} else {
			if (pole <= f0) {
				n0 = -K_FAR1;
				f0 = -K_FAR;
			} else {
				n0 = f0 - K_FAR;
			}
		}
	} else if (A - B == 0.0) {
		n0 = -(C - m1 * D) / (A - B * m1);
		pole = -D / B;
		if (B > 0.0) {
			if (n0 <= pole) {
				n0 = K_FAR1;
				f0 = K_FAR;
			} else {
				f0 = n0 + K_FAR;
			}
		} else {
			if (pole <= n0) {
				n0 = -K_FAR1;
				f0 = -K_FAR;
			} else {
				f0 = n0 - K_FAR;
			}
		}
	} else {
		double a = -(C - m1 * D) / (A - B * m1);
		double b = -(C - D) / (A - B);

		n0 = a;
		f0 = b;
		pole = -D / B;
		if (B > 0.0) {
			if (a <= pole) {
				if (b <= pole) {
					n0 = K_FAR1;
					f0 = K_FAR;
				} else {
					n0 = b + K_FAR;
				}
			} else if (b <= pole) {
				f0 = a + K_FAR;
			}
		} else {
			if (pole <= a) {
				if (pole <= b) {
					n0 = -K_FAR1;
					f0 = -K_FAR;
				} else {
					n0 = b - K_FAR;
				}
			} else if (pole <= b) {
				f0 = a - K_FAR;
			}
		}
	}
	xf->n = -n0;
	xf->f = -f0;
	xf->A = A;
	xf->B = B;
	xf->C = C;
	xf->D = D;
}

/* viewport, depth range and projection terms of the current state */
void ody_xform_update(struct gl_context *ctx, struct ody_xform *xf)
{
	const struct gl_viewport_attrib *vp = &ctx->ViewportArray[0];
	const float height = ctx->DrawBuffer ? (float)ctx->DrawBuffer->Height : 0.0f;
	const float half = 0.5f;
	const float dmax = half * (float)ODY_DEPTH_MAX;
	const double dn = vp->Near, df = vp->Far;
	float hh;

	xf->sx = vp->Width * half;
	xf->ox = vp->X + xf->sx;
	hh = vp->Height * half;
	xf->sy = -hh;
	xf->oy = (height - VIEWPORT_EPS) - (vp->Y + hh);
	xf->zs = (float)((df - dn) * (double)dmax);
	xf->zc = (float)((df + dn) * (double)dmax);
	ody_update_nf(xf, ctx->ProjectionMatrixStack.Top->m);
}

/*
 * __glOdysseyValidateMatrixComb: comb = 0x9080bdc8 block (rows x, y,
 * depth, w), v1df = 0x908091df.  M is the matrix the vertices are
 * multiplied with (ModelProject, or identity for clip coordinates), mv the
 * modelview used by the exact depth rows when the projection P has the
 * cached A, B in its z/w rows (libGLcore's common branch); P NULL: never.
 */
void ody_xform_blocks(const struct ody_xform *xf, const GLfloat *M, const GLfloat *mv,
		      const GLfloat *P, uint32_t comb[16], uint32_t v1df[4])
{
	const double A = xf->A, B = xf->B, C = xf->C, D = xf->D;
	const bool exact_zw = P && (float)A == P[10] && (float)B == P[11];
	const double K = (-((double)xf->zs * 16.0) / ((xf->f - xf->n) * 0.5)) * K_COMB;
	const double L = (double)xf->zc * 16.0 + K * ((xf->f + xf->n) * 0.5);
	unsigned k;

	for (k = 0; k < 4; k++) {
		comb[k] = ody_fui(M[4 * k + 3] * xf->ox + M[4 * k] * xf->sx);
		comb[4 + k] = ody_fui(M[4 * k + 3] * xf->oy + M[4 * k + 1] * xf->sy);
		comb[12 + k] = ody_fui(M[4 * k + 3]);
	}
	for (k = 0; k < 4; k++) {
		double z, w, e, f;

		if (k >= 2 && exact_zw) {
			const double mz = mv[4 * k + 2], mw = mv[4 * k + 3];

			z = mw * C + mz * A;
			w = mw * D + mz * B;
		} else {
			z = M[4 * k + 2];
			w = M[4 * k + 3];
		}
		e = z * D - w * C;
		f = w * A - z * B;
		comb[8 + k] = ody_fui((float)(e * K + f * L));
		v1df[k] = ody_fui((float)f);
	}
}

/* __glOdysseyWindowToEyeZ (S) */
static double ody_window_to_eye_z(const struct ody_xform *xf, float wz)
{
	const double A = xf->A, B = xf->B, C = xf->C, D = xf->D;
	const double nn = -xf->n, ff = -xf->f;
	const double t = (float)((double)wz + (double)wz - 1.0);
	double ze, pole;

	if (B == 0.0) {
		if (A == 0.0)
			return (float)nn;
		return (float)(-(C - t * D) / A);
	}
	if (A == t * B) {
		if (B > 0.0)
			return (float)(ff < nn ? nn : ff);
		return (float)(nn < ff ? nn : ff);
	}
	ze = -(C - t * D) / (A - t * B);
	pole = -D / B;
	if (B > 0.0) {
		if (ze <= pole)
			return (float)ze;
		return (float)(ff < nn ? nn : ff);
	}
	if (pole <= ze)
		return (float)ze;
	return (float)(nn < ff ? nn : ff);
}

/* __glOdysseyWindowToNormalizedEyeZ: depth of the clear rectangle / K_FAR */
float ody_window_to_norm_eye_z(const struct ody_xform *xf, float wz)
{
	const double e = (float)ody_window_to_eye_z(xf, wz);
	const float r = (float)((e + xf->n) / (xf->n - xf->f));

	if (r < 0.0f)
		return 0.0f;
	if (r > 1.0f || isnan(r))
		return 1.0f;
	return r;
}

/* fog curve words 0x1181a w2..w5 (3D 9a, odsy_fog.py) */
#define S38_MAX	(2047.0f / 256.0f)

static uint32_t trunc12(float x)
{
	return (uint32_t)(int)(float)(256.0f * x) & 0xfff;
}

void ody_fog_words(struct gl_context *ctx, const struct ody_xform *xf, uint32_t w[4])
{
	const float density = ctx->Fog.Density;
	const float start = ctx->Fog.Start, end = ctx->Fog.End;
	const double dn = ctx->ViewportArray[0].Near, df = ctx->ViewportArray[0].Far;
	const float n = (float)xf->n, f = (float)xf->f;
	float p[4], scale, base, span, off = 0.0f, zs, o, s;
	unsigned shift = 0;

	if (ctx->Fog.Mode == GL_EXP || ctx->Fog.Mode == GL_EXP2) {
		float r = MAX2(fabsf(n), fabsf(f)), rf, fr, nr, e1, e2, e3;

		if (ctx->Fog.Mode == GL_EXP)
			rf = (float)((float)-log(0.02f) / (double)density);
		else
			rf = (float)((float)sqrt((float)-log(0.035f)) / (double)density);
		if (rf < r)
			r = rf;
		fr = f / r;
		nr = n / r;
		if (ctx->Fog.Mode == GL_EXP) {
			e2 = (float)exp((float)((double)density * -2.0 * r / 3.0));
			e1 = (float)exp((float)((float)(-density * r) / 3.0));
			e3 = (float)exp((float)(-density * r));
		} else {
			e2 = (float)exp((float)((double)density * -4.0 * density / 9.0 * r * r));
			e1 = (float)exp((float)((float)(-density * density) / 9.0 * r * r));
			e3 = (float)exp((float)((float)((float)(-density * density) * r) * r));
		}
		p[0] = 1.0f;
		p[1] = (float)((2.0 * e3 - 5.0 + 18.0 * e1 - (float)(9.0 * e2)) / 6.0);
		p[2] = (float)((2.0 - 5.0 * e3 - 9.0 * e1 + (float)(18.0 * e2)) / 6.0);
		p[3] = e3;
		scale = 1.0f;
		base = nr;
		span = fr - nr;
	} else {
		const float inv = end != start ? 1.0f / (end - start) : 0.0f;

		span = f - n;
		base = n;
		if (inv > 0.0f) {
			p[0] = 1.0f; p[1] = 2.0f / 3.0f; p[2] = 1.0f / 3.0f; p[3] = 0.0f;
			scale = inv;
			off = -start;
		} else if (inv < 0.0f) {
			p[0] = 0.0f; p[1] = 1.0f / 3.0f; p[2] = 2.0f / 3.0f; p[3] = 1.0f;
			scale = -inv;
			off = -end;
		} else {
			p[0] = 1.0f; p[1] = -S38_MAX; p[2] = -S38_MAX; p[3] = -S38_MAX;
			scale = 1024.0f / span;
			off = -start;
		}
	}
	zs = (float)(span / (df - dn));
	o = (float)(scale * (-dn * zs + base + off));
	s = scale * zs;
	if (o < -8.0f) {
		if (o < -1024.0f) {
			s = s * (-8.0f / o);
			o = -8.0f;
			shift = 7;
		} else {
			shift = ((int)ceilf((float)(log(-o) / log(2.0))) - 3) & 0xff;
			o = o / (float)(1 << shift);
			s = s / (float)(1 << shift);
		}
	} else if (o > S38_MAX) {
		if (o > 1023.5f) {
			s = s * (S38_MAX / o);
			o = S38_MAX;
			shift = 7;
		} else {
			shift = (int)ceilf((float)(log((float)(o / S38_MAX)) / log(2.0))) & 0xff;
			o = o / (float)(1 << shift);
			s = s / (float)(1 << shift);
		}
	}
	w[0] = s != 0.0f ? ((ody_fui(s) + 0xd0000000u) >> 5) & 0xffffff : 0;
	w[1] = ((shift << 12) & 0x7000) | ((uint32_t)(int)(float)(256.0f * o) & 0xfff);
	w[2] = (trunc12(p[0]) << 12) | trunc12(p[1]);
	w[3] = (trunc12(p[2]) << 12) | trunc12(p[3]);
}

/*
 * glPolygonOffset word 0x10458 (__glOdyim_PolygonOffset 0xd961a84 and
 * ...EXT 0xd961af4, S): the factor scaled by the eye-space x extent at the
 * far plane times tan(70 degrees) (GL_POLYGON_OFFSET_LIMIT_ANGLE default,
 * ValidateContext 0xd96dea0) over 2^-23 * width * (f - n), / 16, plus
 * 2 * units, clamped to 25 bits.  Matches the eight identity-projection
 * sweep cases (T); the perspective case of gl-scene is not reproduced
 * (NOTES.md "Open").
 */
uint32_t ody_polygon_offset_word(struct gl_context *ctx, const struct ody_xform *xf)
{
	const GLfloat *P = ctx->ProjectionMatrixStack.Top->m;
	const float u0 = 1.0f / 8388608.0f;
	const float tan_limit = (float)tan(70.0 * 3.141592653589793 / 180.0);
	const float width = ctx->DrawBuffer ? (float)ctx->DrawBuffer->Width : 0.0f;
	const float ff = (float)-xf->f;
	const float wf = P[15] + P[11] * ff, zf = (P[14] + P[10] * ff) / wf;
	float Q[16], x1, x2, w1, w2, scale, v;

	_math_matrix_analyse(ctx->ProjectionMatrixStack.Top);
	/* the inverse in GL order: Q[4c + r] = P^-1 (r, c) */
	memcpy(Q, ctx->ProjectionMatrixStack.Top->inv, sizeof(Q));
	w1 = Q[15] + -Q[3] + Q[11] * zf;
	x1 = (Q[12] + -Q[0] + Q[8] * zf) / w1;
	w2 = Q[15] + Q[3] + Q[11] * zf;
	x2 = (Q[12] + Q[0] + Q[8] * zf) / w2;
	scale = u0;
	if (width > 0.0f)
		scale *= width;
	if (xf->n != xf->f)
		scale = (float)((double)scale * (xf->f - xf->n));
	scale = (float)(fabs((double)(x2 - x1)) * (double)tan_limit / (double)scale);
	v = ctx->Polygon.OffsetFactor * scale / 16.0f + ctx->Polygon.OffsetUnits * 2.0f;
	if (v > 16777215.0f)
		v = 16777215.0f;
	else if (v < -16777216.0f)
		v = -16777216.0f;
	return (uint32_t)(int)v & 0x1ffffff;
}

/*
 * The geometry engine path: object coordinates go to the board with the
 * traced matrix blocks.  Lighting, texgen, texture matrices and user clip
 * planes need microcode uploads whose semantics are open (3D 10), depth
 * ranges other than [0, 1] extra near/far planes (3D 10 "depthrange"):
 * those states run the software transform.
 */
bool ody_tcl_capable(struct gl_context *ctx)
{
	const struct gl_viewport_attrib *vp = &ctx->ViewportArray[0];

	if (ctx->Light.Enabled || ctx->Transform.ClipPlanesEnabled ||
	    ctx->RenderMode != GL_RENDER || ctx->VertexProgram.Enabled ||
	    ctx->Texture._TexGenEnabled || ctx->Texture._TexMatEnabled ||
	    vp->Near != 0.0 || vp->Far != 1.0 ||
	    ctx->Polygon.FrontMode != GL_FILL || ctx->Polygon.BackMode != GL_FILL ||
	    ctx->Fog.FogCoordinateSource != GL_FRAGMENT_DEPTH_EXT ||
	    ctx->Point._Attenuated)
		return false;
	return true;
}
