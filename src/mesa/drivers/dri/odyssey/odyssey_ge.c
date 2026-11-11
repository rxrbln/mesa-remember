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

#include "util/bitscan.h"
#include "util/u_math.h"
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
/*
 * The board samples 1/256 px right of and below the pixel centre (edge
 * sweeps, gl-sample-probe); libGLcore's ctx+0xe5c (239.99609375 at 480
 * rows, T) adds another 1/256 below, which drops the first pixel of upward
 * lines.  The vertices go 1/256 - 1/4096 down instead, about 1/4096 below
 * stays: GL's line ends and triangle-rasterization's top-left cases.  x
 * keeps the board's 1/256: GE clip edges land up to ~0.002 px off
 * (user-clip-all-planes)
 */
#define ODY_BIAS_Y	(1.0f / 256.0f - 1.0f / 4096.0f)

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
	const float height = ctx->DrawBuffer ?
			     (float)ody_target_height(ody_context(ctx), ctx->DrawBuffer) : 0.0f;
	const float half = 0.5f;
	const float dmax = half * (float)ODY_DEPTH_MAX;
	const double dn = vp->Near, df = vp->Far;
	float hh;

	xf->sx = vp->Width * half;
	xf->ox = vp->X + xf->sx;
	hh = vp->Height * half;
	xf->sy = -hh;
	xf->oy = (height + ODY_BIAS_Y) - (vp->Y + hh);
	ody_update_nf(xf, ctx->ProjectionMatrixStack.Top->m);
	/*
	 * __glOdysseyValidateDepthRange(NewXform): __glim_DepthRange of the
	 * range as normalized eye depths (RE 2026-11-11 3.3, T: rows equal to
	 * libGLcore's for perspective ranges inside 0..1; linear projections
	 * and 0/1 ends unchanged)
	 */
	{
		const double n = ody_window_to_norm_eye_z(xf, (float)dn);
		const double f = ody_window_to_norm_eye_z(xf, (float)df);

		xf->zs = (float)((f - n) * (double)dmax);
		xf->zc = (float)((f + n) * (double)dmax);
	}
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
	/* DepthRange(n, n): the flat depth a hair below, as ody_xform_blocks_sw */
	const double L = ((double)xf->zc * 16.0 + K * ((xf->f + xf->n) * 0.5)) *
			 (xf->zs == 0.0f ? 1.0 - 1.0 / 1048576.0 : 1.0);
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

/*
 * Software transform with a perspective projection (D = 0): eye z = w / B,
 * so the depth row reads the clip w and the vertex z carries the constant
 * ODY_SW_Z (ody_out_vertex), the divisor its reciprocal row.  The quotient
 * (A w - B z) of clip coordinates cancels near the far plane and lifted the
 * depth of DepthRange(1, 1) over the cleared maximum (Quake 3 sky).
 */
bool ody_xform_blocks_sw(const struct ody_xform *xf, uint32_t comb[16], uint32_t v1df[4])
{
	static const GLfloat ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	const double K = (-((double)xf->zs * 16.0) / ((xf->f - xf->n) * 0.5)) * K_COMB;
	const double L = (double)xf->zc * 16.0 + K * ((xf->f + xf->n) * 0.5);

	/*
	 * DepthRange(n, n): a flat depth compared with a clear of the same
	 * value; the board's perspective interpolation lifted it at some pixels
	 * of Quake 3's sky polygons (GL_LEQUAL failed, the old frame showed),
	 * so it stays 2^-20 below (about 16 of the 24 stored bits' units)
	 */
	const double flat = xf->zs == 0.0f ? 1.0 - 1.0 / 1048576.0 : 1.0;

	ody_xform_blocks(xf, ident, ident, NULL, comb, v1df);
	if (xf->D != 0.0 || xf->B == 0.0)
		return false;
	comb[8] = comb[9] = 0;
	comb[10] = ody_fui((float)(L * flat / ODY_SW_Z));
	comb[11] = ody_fui((float)(K / xf->B));
	v1df[0] = v1df[1] = v1df[3] = 0;
	v1df[2] = ody_fui((float)(1.0 / ODY_SW_Z));
	return true;
}

/* the source line of the last check that refused the GE (ODYSSEY_STATS) */
int ody_ge_why;

static bool ody_refuse(int line)
{
	ody_ge_why = line;
	return false;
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
	/* points on the far side of the pole clamp (0xd9f8204 / 0xd9f823c branch if not taken) */
	if (B > 0.0) {
		if (!(ze <= pole))
			return (float)ze;
		return (float)(ff < nn ? nn : ff);
	}
	if (!(pole <= ze))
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

/* a window depth as fraction of the near..far eye distance: Frustum(.., 1, 100) 0.25 -> 1/301 */
static double ody_range_norm_eye(const struct ody_xform *xf, double wz)
{
	const double t = wz + wz - 1.0, den = xf->A - t * xf->B;

	if (den == 0.0 || xf->n == xf->f)
		return wz;
	return (float)((-(xf->C - t * xf->D) / den + xf->n) / (xf->n - xf->f));
}

/*
 * fog curve words 0x1181a w2..w5 (3D 9a, odsy_fog.py): the board's fog
 * parameter is linear in window depth over [n, f], so perspective scenes fog
 * in earlier than with the eye distance; libGLcore's words are the same
 * (gl-fog-test perspective frames, hardware limit)
 */
#define S38_MAX	(2047.0f / 256.0f)

static uint32_t trunc12(float x)
{
	return (uint32_t)(int)(float)(256.0f * x) & 0xfff;
}

void ody_fog_words(struct gl_context *ctx, const struct ody_xform *xf, uint32_t w[4])
{
	const float density = ctx->Fog.Density;
	const float start = ctx->Fog.Start, end = ctx->Fog.End;
	/* the depth range as normalized eye distances (libGLcore ctx+0x6a8/0x6b0, T v-depthrange) */
	const double dn = ody_range_norm_eye(xf, ctx->ViewportArray[0].Near);
	const double df = ody_range_norm_eye(xf, ctx->ViewportArray[0].Far);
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
static void ody_ge_list(struct ody_ge *ge, const uint16_t *p, unsigned n)
{
	memcpy(ge->prog + ge->nprog, p, n * sizeof(*p));
	ge->nprog += n;
}

static void ody_ge_entries(struct ody_ge *ge, uint16_t a, uint16_t b, uint16_t c)
{
	ge->entry[0] = a;
	ge->entry[1] = b;
	ge->entry[2] = c;
}

/* 0x33 words: the list index after 0x203, 1 for lists with a leading front end (T, every case) */
static void ody_ge_finish(struct ody_ge *ge, bool front_end)
{
	unsigned i;

	for (i = 0; i < ge->nprog && ge->prog[i] != ODY_GE_SEC_203; i++)
		;
	ge->sel33[0] = i + 1;
	ge->sel33[1] = front_end;
}

/* unlit lists without texgen or clip planes (3D 10a: 41e 203 462 / 437 203 462, T) */
void ody_ge_basic(bool textured, struct ody_ge *ge)
{
	static const uint16_t plain[] = { 0x41e, 0x203, 0x462 };
	static const uint16_t tex[] = { 0x437, 0x203, 0x462 };

	memset(ge, 0, sizeof(*ge));
	ody_ge_list(ge, textured ? tex : plain, 3);
	if (textured)
		ody_ge_entries(ge, 0xf3, 0x100, 0x10c);
	else
		ody_ge_entries(ge, 0xd6, 0xe0, 0xea);
	ody_ge_finish(ge, false);
}

static void ody_ge_colour(uint32_t w[4], const GLfloat *c)
{
	unsigned i;

	for (i = 0; i < 4; i++)
		w[i] = ody_fui(c[i]);
}

/* (float)(1 / sqrt((double)(z*z + (x*x + y*y)))) as libGLcore, 1 when not positive */
static float ody_rlen3(const GLfloat *v, float fallback)
{
	const float sum = v[2] * v[2] + (v[0] * v[0] + v[1] * v[1]);

	return sum > 0.0f ? (float)(1.0 / sqrt((double)sum)) : fallback;
}

/*
 * Light slot block (3D 10a, T; libGLcore slot builder 0xd9d2fcc, S):
 * directional: L / |L|, -h / |h| with h = L / |L| + (0, 0, 1), and
 * (L . h) / (|L| |h|); positional: P / w, 0, 0.  Then the attenuation,
 * -spot direction / |spot direction|, -cos(cutoff), the negated exponent
 * (+0 for a cutoff of 180), 2^22.
 */
static void ody_ge_slot(const struct gl_light_uniforms *lu, uint32_t w[16])
{
	const GLfloat *L = lu->EyePosition, *sd = lu->SpotDirection;
	float r, rs;
	unsigned i;

	if (L[3] == 0.0f) {
		float n[3], h[3], rh;

		r = ody_rlen3(L, L[2] * L[2] + (L[0] * L[0] + L[1] * L[1]));
		for (i = 0; i < 3; i++)
			n[i] = L[i] * r;
		h[0] = n[0];
		h[1] = n[1];
		h[2] = (float)((double)n[2] + 1.0);
		rh = ody_rlen3(h, 1.0f);
		for (i = 0; i < 3; i++)
			w[3 + i] = ody_fui(h[i] * -rh);
		w[6] = ody_fui((L[2] * h[2] + (n[0] * L[0] + n[1] * L[1])) * (rh * r) + 0.0f);
	} else {
		r = (float)(1.0 / (double)L[3]);
		for (i = 0; i < 3; i++)
			w[3 + i] = 0;
		w[6] = 0;
	}
	for (i = 0; i < 3; i++)
		w[i] = ody_fui(L[i] * r);
	w[7] = ody_fui(lu->ConstantAttenuation);
	w[8] = ody_fui(lu->LinearAttenuation);
	w[9] = ody_fui(lu->QuadraticAttenuation);
	rs = ody_rlen3(sd, 1.0f);
	for (i = 0; i < 3; i++)
		w[10 + i] = ody_fui(-sd[i] * rs);
	w[13] = ody_fui((float)-cos((double)lu->SpotCutoff * M_PI / 180.0));
	w[14] = lu->SpotCutoff == 180.0f ? 0 : ody_fui(-lu->SpotExponent);
	w[15] = 0x4a800000;
}

/* single directional / positional light with GL default attenuation and spot */
static bool ody_light_plain(const struct gl_light_uniforms *lu)
{
	return lu->ConstantAttenuation == 1.0f && lu->LinearAttenuation == 0.0f &&
	       lu->QuadraticAttenuation == 0.0f && lu->SpotCutoff == 180.0f;
}

/* light slots and colours of the lit state (ge reference 5.2, 5.3, T) */
static void ody_ge_lighting(struct gl_context *ctx, struct ody_ge *ge)
{
	GLbitfield mask = ctx->Light._EnabledLights;
	unsigned n = 0, i;

	while (mask) {
		const struct gl_light_uniforms *lu = &ctx->Light.LightSource[u_bit_scan(&mask)];

		ody_ge_slot(lu, ge->slot[n]);
		ody_ge_colour(ge->lcol[n][0], lu->Diffuse);
		ody_ge_colour(ge->lcol[n][1], lu->Specular);
		ody_ge_colour(ge->lcol[n][2], lu->Ambient);
		n++;
	}
	for (i = n; i < ODY_GE_LIGHTS; i++) {
		static const GLfloat black[4] = { 0, 0, 0, 1 };

		ody_ge_colour(ge->lcol[i][0], black);
		ody_ge_colour(ge->lcol[i][1], black);
		ody_ge_colour(ge->lcol[i][2], black);
	}
	ge->lit = true;
	ge->twoside = ctx->Light.Model.TwoSide;
	ge->lv = ctx->Light.Model.LocalViewer;
	ge->sep = ctx->Light.Model.ColorControl == GL_SEPARATE_SPECULAR_COLOR;
	ge->nlights = n;
}

/* shininess word: 0, sqrt(2.5) up to 2.5, else sqrt(s) (ge reference 5.5, T) */
static uint32_t ody_shininess(float s)
{
	return s <= 0.0f ? 0 : ody_fui(sqrtf(MAX2(s, 2.5f)));
}

/*
 * Material packets, shininess, light-model vector and the colour material
 * mask (ge reference 5.4, 5.5, 7, T): front/back ambient, diffuse,
 * specular, emission; mask front 1/2/4/8, back x16; the current colour
 * re-sent after the mask.
 */
void ody_ge_materials(struct gl_context *ctx, struct ody_mat *m)
{
	static const unsigned attr[2][4] = {
		{ MAT_ATTRIB_FRONT_AMBIENT, MAT_ATTRIB_FRONT_DIFFUSE,
		  MAT_ATTRIB_FRONT_SPECULAR, MAT_ATTRIB_FRONT_EMISSION },
		{ MAT_ATTRIB_BACK_AMBIENT, MAT_ATTRIB_BACK_DIFFUSE,
		  MAT_ATTRIB_BACK_SPECULAR, MAT_ATTRIB_BACK_EMISSION },
	};
	unsigned f, i;

	for (f = 0; f < 2; f++) {
		for (i = 0; i < 4; i++)
			ody_ge_colour(m->mat[f][i], ctx->Light.Material.Attrib[attr[f][i]]);
		m->shin[f] = ody_shininess(ctx->Light.Material.Attrib[f ? MAT_ATTRIB_BACK_SHININESS :
								      MAT_ATTRIB_FRONT_SHININESS][0]);
		m->lmvec[2 * f] = m->shin[f];
		m->lmvec[2 * f + 1] = m->shin[f] ^ 0x80000000u;
	}
	m->colormat = 0;
	if (ctx->Light.ColorMaterialEnabled) {
		const GLbitfield cm = ctx->Light._ColorMaterialBitmask;

		m->colormat = (cm & MAT_BIT_FRONT_AMBIENT ? 1 : 0) |
			      (cm & MAT_BIT_FRONT_DIFFUSE ? 2 : 0) |
			      (cm & MAT_BIT_FRONT_SPECULAR ? 4 : 0) |
			      (cm & MAT_BIT_FRONT_EMISSION ? 8 : 0) |
			      (cm & MAT_BIT_BACK_AMBIENT ? 0x10 : 0) |
			      (cm & MAT_BIT_BACK_DIFFUSE ? 0x20 : 0) |
			      (cm & MAT_BIT_BACK_SPECULAR ? 0x40 : 0) |
			      (cm & MAT_BIT_BACK_EMISSION ? 0x80 : 0);
	}
	ody_ge_colour(m->colour, ctx->Current.Attrib[VERT_ATTRIB_COLOR0]);
}

/* light kinds of the program selection */
enum ody_lkind { ODY_L_DIR, ODY_L_POS, ODY_L_POSG };

static enum ody_lkind ody_light_kind(const struct gl_light_uniforms *lu)
{
	if (lu->EyePosition[3] == 0.0f)
		return ODY_L_DIR;
	return ody_light_plain(lu) ? ODY_L_POS : ODY_L_POSG;
}

static bool ody_ge_set(struct ody_ge *ge, const uint16_t *list, unsigned n, uint16_t e0,
		       uint16_t e1, uint16_t e2, uint8_t overlay)
{
	ge->nprog = 0;
	ody_ge_list(ge, list, n);
	ody_ge_entries(ge, e0, e1, e2);
	ge->overlay = overlay;
	/* 33:m 0 only for lists that start with the vertex program (GE reference 4) */
	ody_ge_finish(ge, list[0] != 0x41e && list[0] != 0x437 && list[0] != 0x43c &&
			  list[0] != 0x441 && list[0] != 0x428);
	return true;
}

/*
 * General list (GE reference 4, grammar T for all 39 traced lists):
 * H N A0 (S1 A1) .. (S(n-1) A(n-1)) E V 203 25e 462.  H by the first
 * packed light: 290 directional / 272 positional, local viewer 281 / 263;
 * N 2b6, NORMALIZE 29c; A 2de for an attenuated light, else 2cf; S 300
 * before a directional, 335 before a positional light; E by the last
 * light: 300 39c (separate specular, textured), 300 392 / 300 3b2 (spot or
 * attenuation), else 36c / 382 (two-sided); V 437, 43c (two-sided), 441
 * (separate specular).  Triple (first, 462, 462).
 */
static bool ody_ge_general(struct ody_ge *ge, const enum ody_lkind *k, const bool *att,
			   unsigned n, bool lv, bool two, bool nrm, bool sep)
{
	unsigned i;

	ge->nprog = 0;
	ge->prog[ge->nprog++] = k[0] != ODY_L_DIR ? (lv ? 0x263 : 0x272) : (lv ? 0x281 : 0x290);
	ge->prog[ge->nprog++] = nrm ? 0x29c : 0x2b6;
	for (i = 0; i < n; i++) {
		if (i)
			ge->prog[ge->nprog++] = k[i] != ODY_L_DIR ? 0x335 : 0x300;
		ge->prog[ge->nprog++] = att[i] ? 0x2de : 0x2cf;
	}
	if (sep) {
		ge->prog[ge->nprog++] = 0x300;
		ge->prog[ge->nprog++] = 0x39c;
	} else if (k[n - 1] == ODY_L_POSG) {
		ge->prog[ge->nprog++] = 0x300;
		ge->prog[ge->nprog++] = two ? 0x3b2 : 0x392;
	} else {
		ge->prog[ge->nprog++] = two ? 0x382 : 0x36c;
	}
	ge->prog[ge->nprog++] = sep ? 0x441 : two ? 0x43c : 0x437;
	ge->prog[ge->nprog++] = 0x203;
	ge->prog[ge->nprog++] = 0x25e;
	ge->prog[ge->nprog++] = 0x462;
	ody_ge_entries(ge, ge->prog[0], 0x462, 0x462);
	ge->overlay = 0;
	ody_ge_finish(ge, true);
	return true;
}

/* the light configuration of the program selection, packed slot order */
struct ody_lights {
	enum ody_lkind k[ODY_GE_LIGHTS];
	bool att[ODY_GE_LIGHTS], spot[ODY_GE_LIGHTS];
	unsigned n, ndir, npos, nposg;
	bool dirspot;		/* a directional spot light: no GE program has its term */
};

static void ody_ge_light_setup(struct gl_context *ctx, struct ody_lights *L)
{
	GLbitfield mask = ctx->Light._EnabledLights;

	memset(L, 0, sizeof(*L));
	while (mask) {
		const struct gl_light_uniforms *lu = &ctx->Light.LightSource[u_bit_scan(&mask)];
		const unsigned i = L->n++;

		L->k[i] = ody_light_kind(lu);
		L->att[i] = L->k[i] != ODY_L_DIR && (lu->ConstantAttenuation != 1.0f ||
						     lu->LinearAttenuation != 0.0f ||
						     lu->QuadraticAttenuation != 0.0f);
		L->spot[i] = L->k[i] != ODY_L_DIR && lu->SpotCutoff != 180.0f;
		L->dirspot |= L->k[i] == ODY_L_DIR && lu->SpotCutoff != 180.0f;
		L->ndir += L->k[i] == ODY_L_DIR;
		L->npos += L->k[i] == ODY_L_POS;
		L->nposg += L->k[i] == ODY_L_POSG;
	}
}

/*
 * The lighting program of libGLcore (GE reference 4, 4a; every lit setup
 * of the 196 cases runs on the GE): fast lists with their triples and
 * overlays, otherwise the general list.  The setups the export does not
 * trace (spot and attenuation on one light other than light 0, two-sided
 * with a spot as last light, separate specular with spot or attenuation,
 * local viewer with mixed lights, NORMALIZE + local viewer with positional
 * lights) return false: software transform.
 */
static bool ody_ge_light_program(struct gl_context *ctx, bool textured, struct ody_ge *ge)
{
	static const uint16_t l41e[] = { 0x41e, 0x203, 0x467, 0x462 };
	static const uint16_t l437[] = { 0x437, 0x203, 0x467, 0x462 };
	static const uint16_t l4ac[] = { 0x437, 0x203, 0x4ac, 0x462 };
	static const uint16_t l2pos[] = { 0x437, 0x203, 0x462 };
	static const uint16_t l2s[] = { 0x43c, 0x203, 0x467, 0x48e, 0x462 };
	static const uint16_t lsep[] = { 0x738, 0x441, 0x203, 0x467, 0x462 };
	const struct gl_lightmodel *lm = &ctx->Light.Model;
	const bool lv = lm->LocalViewer, two = lm->TwoSide, nrm = ctx->Transform.Normalize;
	const bool sep = textured && lm->ColorControl == GL_SEPARATE_SPECULAR_COLOR;
	struct ody_lights L;
	const unsigned *n = &L.n;

	ody_ge_light_setup(ctx, &L);
	/* libGLcore drops the spot of directional lights; GL applies it (software transform) */
	if (L.dirspot)
		return ody_refuse(__LINE__);
	/*
	 * no light enabled (lights0* captures): the one directional light lists
	 * with black light colours, whatever NORMALIZE, local viewer, separate specular
	 */
	if (!*n) {
		if (two)
			return textured ? ody_ge_set(ge, l2s, 5, 0x6a3, 0x6bd, 0x6d8, 0) :
					  ody_ge_set(ge, l2s, 5, 0x675, 0x688, 0x69a, 0);
		return textured ? ody_ge_set(ge, l437, 4, 0x58d, 0x5a2, 0x5b6, 0) :
				  ody_ge_set(ge, l41e, 4, 0x568, 0x575, 0x582, 0);
	}

	if (sep) {
		const GLfloat *sp = ctx->Light.Material.Attrib[MAT_ATTRIB_FRONT_SPECULAR];

		/* textured: always 300 39c 441, spots not in the list, 2de kept (GE reference 4) */
		if (lv || two || nrm || !(sp[0] || sp[1] || sp[2]))
			return ody_refuse(__LINE__);
		if (*n == 1 && L.ndir == 1)
			return ody_ge_set(ge, lsep, 5, 0x738, 0x462, 0x462, ODY_GE_OV_SEPSPEC_TEX);
		return ody_ge_general(ge, L.k, L.att, *n, false, false, false, true);
	}
	/* one positional light, NORMALIZE and local viewer: fast with overlay 1951 */
	if (lv && nrm && !two && L.npos == 1 && *n == 1)
		return ody_ge_set(ge, l4ac, 4, 0x738, 0x75b, 0x77d, ODY_GE_OV_POS1_NRM_LV);
	/* directional fast lists */
	if (!lv && L.ndir == *n) {
		if (two && *n >= 1 && *n <= 2)
			return textured || *n == 2 ?
			       ody_ge_set(ge, l2s, 5, 0x6a3, 0x6bd, 0x6d8, 0) :
			       ody_ge_set(ge, l2s, 5, 0x675, 0x688, 0x69a, 0);
		if (!two && nrm && *n == 1)
			return ody_ge_set(ge, l437, 4, 0x58d, 0x5a2, 0x5b6, 0);
		if (!two && nrm && *n == 2 && !textured)
			return ody_ge_set(ge, l437, 4, 0x5f4, 0x60b, 0x621, 0);
		if (!two && !nrm && *n <= 4) {
			if (textured ? *n >= 1 : *n >= 3)
				return ody_ge_set(ge, l437, 4, 0x636, 0x651, 0x66b, 0);
			return *n == 2 ? ody_ge_set(ge, l437, 4, 0x5c9, 0x5da, 0x5ea, 0) :
					 ody_ge_set(ge, l41e, 4, 0x568, 0x575, 0x582, 0);
		}
	}
	/* positional fast lists with overlays (1 or 2 default positional lights) */
	if (!two && L.npos == *n && *n >= 1 && *n <= 2) {
		if (lv)
			return *n == 1 ?
			       ody_ge_set(ge, l4ac, 4, 0x738, 0x75b, 0x77d, ODY_GE_OV_POS1_LV) :
			       ody_ge_general(ge, L.k, L.att, *n, lv, two, nrm, false);
		if (nrm)
			return *n == 1 ?
			       ody_ge_set(ge, l4ac, 4, 0x738, 0x75b, 0x77d, ODY_GE_OV_POS1_NRM) :
			       ody_ge_set(ge, l4ac, 4, 0x738, 0x760, 0x787, ODY_GE_OV_POS2_NRM);
		return *n == 1 ? ody_ge_set(ge, l4ac, 4, 0x6e3, 0x705, 0x726, ODY_GE_OV_POS1) :
				 ody_ge_set(ge, l2pos, 3, 0x738, 0x75f, 0x785, ODY_GE_OV_POS2);
	}
	return ody_ge_general(ge, L.k, L.att, *n, lv, two, nrm, false);
}

/*
 * The fast core behind texgen / clip pre-programs and its stub (GE
 * reference 4, 6): 1-2 directional 5c9 5da 5ea (@5d4), 3-4 directional
 * 636 651 66b (@64b), 1 default positional 6e3 705 726 + overlay 1848
 * (@6ff), 2 default positional 738 75f 785 + overlay 2266 (@759).
 */
static bool ody_ge_lit_core(struct gl_context *ctx, bool tg, struct ody_ge *core,
			    uint8_t *stub)
{
	static const uint16_t l437[] = { 0x437, 0x203, 0x467, 0x462 };
	static const uint16_t l4ac[] = { 0x437, 0x203, 0x4ac, 0x462 };
	static const uint16_t l2pos[] = { 0x437, 0x203, 0x462 };
	const struct gl_lightmodel *lm = &ctx->Light.Model;
	struct ody_lights L;
	bool nrm;

	ody_ge_light_setup(ctx, &L);
	if (L.dirspot)
		return ody_refuse(__LINE__);
	nrm = ctx->Transform.Normalize && L.n;
	/*
	 * texgen without planes (texgen-sphere-lit-nrm, -nrm2, -pos-nrm, -pos-lv,
	 * -pos-nrm-lv, T): NORMALIZE 1-2 directional 5f4 60b 621 (@605); one
	 * positional light with NORMALIZE / local viewer 738 75b 77d (@755)
	 */
	if (tg && !lm->TwoSide && lm->ColorControl != GL_SEPARATE_SPECULAR_COLOR) {
		if (nrm && !lm->LocalViewer && L.ndir == L.n && L.n <= 2) {
			*stub = ODY_GE_STUB_605;
			return ody_ge_set(core, l437, 4, 0x5f4, 0x60b, 0x621, 0);
		}
		if ((nrm || lm->LocalViewer) && L.npos == L.n && L.n == 1) {
			*stub = ODY_GE_STUB_755;
			return ody_ge_set(core, l4ac, 4, 0x738, 0x75b, 0x77d,
					  !lm->LocalViewer ? ODY_GE_OV_POS1_NRM :
					  nrm ? ODY_GE_OV_POS1_NRM_LV : ODY_GE_OV_POS1_LV);
		}
	}
	/* no light: the 1-2 directional core, also with NORMALIZE (lights0-*clip*, -texgen-*) */
	if (lm->LocalViewer || lm->TwoSide || nrm || lm->ColorControl == GL_SEPARATE_SPECULAR_COLOR)
		return ody_refuse(__LINE__);
	if (L.ndir == L.n && L.n <= 4) {
		*stub = L.n <= 2 ? ODY_GE_STUB_5D4 : ODY_GE_STUB_64B;
		return L.n <= 2 ? ody_ge_set(core, l437, 4, 0x5c9, 0x5da, 0x5ea, 0) :
				  ody_ge_set(core, l437, 4, 0x636, 0x651, 0x66b, 0);
	}
	if (L.npos == L.n && L.n == 1) {
		*stub = ODY_GE_STUB_6FF;
		return ody_ge_set(core, l4ac, 4, 0x6e3, 0x705, 0x726, ODY_GE_OV_POS1);
	}
	if (L.npos == L.n && L.n == 2) {
		*stub = ODY_GE_STUB_759;
		return ody_ge_set(core, l2pos, 3, 0x738, 0x75f, 0x785, ODY_GE_OV_POS2);
	}
	return ody_refuse(__LINE__);
}

/*
 * The GE generates from object coordinates: an eye plane p_eye goes up as
 * p_eye M_current, (m3 p3) + ((p0 m0 + p1 m1) + p2 m2) per column, re-sent
 * after every modelview change (libGLcore 0xd9e1448, S; ge reference 5.6, T).
 */
static void ody_ge_eye_plane(struct gl_context *ctx, const GLfloat *p, uint32_t w[4])
{
	const GLfloat *m = ctx->ModelviewMatrixStack.Top->m;
	unsigned j;

	for (j = 0; j < 4; j++) {
		const float a = p[0] * m[4 * j] + p[1] * m[4 * j + 1];

		w[j] = ody_fui(m[4 * j + 3] * p[3] + (a + p[2] * m[4 * j + 2]));
	}
}

/*
 * Texture coordinate generation extras (T): linear coordinates 33 then
 * 4d/57/61/66 per enabled coordinate S, T, R, Q (texgen-*-eye/obj, -strq-*),
 * sphere map 91 with 52 (S) / 5c (T), S and T sphere 91; then 6c 77.
 * Mixed modes are not traced; R/Q sphere and normal/reflection maps are
 * rejected by libGLcore (GL 1.2).
 */
static bool ody_ge_texgen(struct gl_context *ctx, struct ody_ge *ge)
{
	const struct gl_fixedfunc_texture_unit *u = &ctx->Texture.FixedFuncUnit[0];
	static const uint16_t linear[4] = { 0x4d, 0x57, 0x61, 0x66 };
	static const uint16_t sphere[2] = { 0x52, 0x5c };
	const struct gl_texgen *g[4] = { &u->GenS, &u->GenT, &u->GenR, &u->GenQ };
	const GLbitfield en = u->TexGenEnabled;
	unsigned c;

	bool sph = false, lin = false;

	for (c = 0; c < 4; c++) {
		if (!(en & (1u << c)))
			continue;
		if (g[c]->Mode == GL_SPHERE_MAP && c < 2)
			sph = true;
		else if (g[c]->Mode == GL_EYE_LINEAR || g[c]->Mode == GL_OBJECT_LINEAR)
			lin = true;
		else
			return ody_refuse(__LINE__);
	}
	/* untraced: S+T sphere with R/Q, T sphere with linear S */
	if ((en & (S_BIT | T_BIT)) == (S_BIT | T_BIT) && g[0]->Mode == GL_SPHERE_MAP &&
	    g[1]->Mode == GL_SPHERE_MAP && (en & (R_BIT | Q_BIT)))
		return ody_refuse(__LINE__);
	if ((en & (S_BIT | T_BIT)) == (S_BIT | T_BIT) && g[1]->Mode == GL_SPHERE_MAP &&
	    g[0]->Mode != GL_SPHERE_MAP)
		return ody_refuse(__LINE__);
	/*
	 * GE reference 4 (T for all traced subsets): 91 if a sphere map, 33 if
	 * a linear coordinate, then per coordinate S 4d/52, T 57/5c, R 61, Q 66,
	 * then 6c 77; S+T linear alone 33 6b 77, S+T sphere alone 91 6c 77
	 */
	const bool pair = en == (S_BIT | T_BIT) &&
			  (g[0]->Mode == GL_SPHERE_MAP) == (g[1]->Mode == GL_SPHERE_MAP);

	if (sph)
		ge->prog[ge->nprog++] = 0x91;
	if (lin)
		ge->prog[ge->nprog++] = 0x33;
	for (c = 0; c < 4; c++) {
		if (!(en & (1u << c)))
			continue;
		if (g[c]->Mode != GL_SPHERE_MAP) {
			ge->texgen_mask |= 1u << c;
			if (g[c]->Mode == GL_EYE_LINEAR)
				ody_ge_eye_plane(ctx, u->EyePlane[c], ge->texgen[c]);
			else
				ody_ge_colour(ge->texgen[c], u->ObjectPlane[c]);
		}
		if (pair)
			continue;
		ge->prog[ge->nprog++] = g[c]->Mode == GL_SPHERE_MAP ? sphere[c] : linear[c];
	}
	ge->prog[ge->nprog++] = pair && lin ? 0x6b : 0x6c;
	ge->prog[ge->nprog++] = 0x77;
	return true;
}

/* s_m s_l of every enabled light is zero for the face */
static bool ody_spec_zero(struct gl_context *ctx, unsigned face)
{
	const GLfloat *sm = ctx->Light.Material.Attrib[MAT_ATTRIB_SPECULAR(face)];
	GLbitfield mask = ctx->Light._EnabledLights;

	while (mask) {
		const GLfloat *sl = ctx->Light.LightSource[u_bit_scan(&mask)].Specular;

		if (sm[0] * sl[0] != 0.0f || sm[1] * sl[1] != 0.0f || sm[2] * sl[2] != 0.0f)
			return false;
	}
	return true;
}

/*
 * Software clip path with separate specular, texture, one directional
 * light and specular material (clipl-sepspec, GE reference 4, T): overlay
 * 2169, two different list halves, no clip stub; first pass 738 0 1a 446
 * 203 467 48e 462 (triple 738 462 462, 33:5 33:1), second pass the
 * general list 290 2b6 2cf 300 2f6 3be 0 1a 446 203 25e 462 (triple
 * 290 462 462, 33:12 33:9).
 */
static bool ody_ge_sclip_sepspec(struct gl_context *ctx, struct ody_ge *ge)
{
	static const uint16_t p1[] = { 0x738, 0x0, 0x1a, 0x446, 0x203, 0x467, 0x48e, 0x462 };
	static const uint16_t p2[] = { 0x290, 0x2b6, 0x2cf, 0x300, 0x2f6, 0x3be, 0x0, 0x1a,
				       0x446, 0x203, 0x25e, 0x462 };
	const GLfloat *sp = ctx->Light.Material.Attrib[MAT_ATTRIB_FRONT_SPECULAR];
	struct ody_ge second;
	unsigned l;

	if (ctx->Light.Model.ColorControl != GL_SEPARATE_SPECULAR_COLOR || ody_spec_zero(ctx, 0) ||
	    !(sp[0] || sp[1] || sp[2]))
		return ody_refuse(__LINE__);
	ody_ge_set(ge, p1, ARRAY_SIZE(p1), 0x738, 0x462, 0x462, ODY_GE_OV_SEPSPEC_CLIP);
	l = ge->nprog;
	ody_ge_set(&second, p2, ARRAY_SIZE(p2), 0x290, 0x462, 0x462, 0);
	ody_ge_list(ge, second.prog, second.nprog);
	memcpy(ge->entry2, second.entry, sizeof(ge->entry2));
	ge->sel33_2[0] = second.sel33[0] + l;
	ge->sel33_2[1] = second.sel33[1] + l;
	ge->patch = 0;
	return true;
}

/*
 * The transform/lighting state as a traced GE program; false: the
 * combination is not in the captures and the software transform runs.
 * Texgen and clip planes put the core list's first and last triple words
 * in front of their programs and patch the core's stub (ge reference 4,
 * 6): unlit core 437 203 462 (stub 0xfa), lit one directional light
 * 437 203 467 462 / 5c9 5da 5ea (0x5d4), one default positional light
 * 437 203 4ac 462 / 6e3 705 726 with its overlay (0x6ff), two-sided
 * 675 688 69a (0x682) / 6a3 6bd 6d8 (0x6b7).  Clip extras 0 c, textured
 * 0 1a, after texgen 0 28.  Planes beyond the GE's take libGLcore's
 * software clip path with a doubled list.
 */
bool ody_ge_compute(struct gl_context *ctx, bool textured, struct ody_ge *ge)
{
	const GLbitfield clip = ctx->Transform.ClipPlanesEnabled;
	const bool texgen = textured && ctx->Texture.FixedFuncUnit[0].TexGenEnabled;
	const bool lit = ctx->Light.Enabled;
	uint16_t extra[ODY_GE_MAX_PROG];
	/*
	 * A depth range other than [0, 1] is carried by the transform rows (K
	 * and L of ody_xform_blocks), as libGLcore does for DepthRange(1, 1)
	 * (q3sky capture); its near/far plane pair (GE reference 5.7) stopped
	 * the board and is not sent
	 */
	unsigned i, nextra = 0, nplanes = util_bitcount(clip);
	bool tgnrm = false, nostub = false;
	struct ody_ge core;

	ody_ge_basic(textured, ge);
	/* light-model ambient: also sent when lighting goes off (ge reference 5.3) */
	ody_ge_colour(ge->scene, ctx->Light.Model.Ambient);
	if (textured && ctx->Texture._TexMatEnabled) {
		const GLfloat *m = ctx->TextureMatrixStack[0].Top->m;

		ge->texmat = true;
		for (i = 0; i < 16; i++)
			ge->texmat_words[i] = ody_fui(m[(i % 4) * 4 + i / 4]);
	}
	/*
	 * one pass: 3 planes untextured, 1 textured; beyond, libGLcore's
	 * software clip path (GE reference 8): the GE clips the first planes,
	 * the host the others.  Untextured the host does not clip planes 0..2
	 * (two-side-clip4, T); host clipping of planes 3..5 is I.
	 */
	ge->gep = MIN2(nplanes, textured ? 1u : 3u);
	if (nplanes > ge->gep) {
		if (nplanes > 6 || ody_context(ctx)->vtx_lines)
			return ody_refuse(__LINE__);
		/*
		 * lit (GE reference 8): generated vertices carry the host-lit
		 * colour as emission (traced textured; untextured, clip4-lit and
		 * two-side-clip4 send no generated vertex: their form is I).
		 * Two-sided and colour material are traced without specular,
		 * separate specular textured and one-sided only; lit alpha != 1
		 * is not traced
		 */
		if (lit) {
			const struct gl_lightmodel *lm = &ctx->Light.Model;
			const bool two = lm->TwoSide, cm = ctx->Light.ColorMaterialEnabled;
			const GLbitfield cmb = ctx->Light._ColorMaterialBitmask;

			if (ctx->Transform.Normalize || ctx->Transform.RescaleNormals ||
			    ctx->Light.Material.Attrib[MAT_ATTRIB_FRONT_DIFFUSE][3] != 1.0f ||
			    (two && ctx->Light.Material.Attrib[MAT_ATTRIB_BACK_DIFFUSE][3] != 1.0f))
				return ody_refuse(__LINE__);
			if ((two || cm) && (!ody_spec_zero(ctx, 0) || (two && !ody_spec_zero(ctx, 1))))
				return ody_refuse(__LINE__);
			if (lm->ColorControl == GL_SEPARATE_SPECULAR_COLOR && (two || cm || !textured))
				return ody_refuse(__LINE__);
			/* clipl-colormat-ad / -d: FRONT AMBIENT_AND_DIFFUSE or DIFFUSE */
			if (cm && (two || ody_context(ctx)->vtx_alpha ||
				   (cmb != (MAT_BIT_FRONT_AMBIENT | MAT_BIT_FRONT_DIFFUSE) &&
				    cmb != MAT_BIT_FRONT_DIFFUSE)))
				return ody_refuse(__LINE__);
		}
		ge->sclip = true;
		ody_ge_colour(ge->sclip_colour, ctx->Current.Attrib[VERT_ATTRIB_COLOR0]);
	}
	if (lit)
		ody_ge_lighting(ctx, ge);
	if (nplanes) {
		GLbitfield m = clip;

		/* enabled planes packed into consecutive slots, eye space (ValidateClipPlanes, S) */
		while (m)
			ody_ge_colour(ge->clip[ge->nclip++], ctx->Transform.EyeUserPlane[u_bit_scan(&m)]);
	}
	/* texgen without texture: the planes, no pre-program and no stub (GE reference 4a) */
	if (!textured && ctx->Texture.FixedFuncUnit[0].TexGenEnabled) {
		struct ody_ge t = *ge;

		t.nprog = 0;
		if (ody_ge_texgen(ctx, &t)) {
			ge->texgen_mask = t.texgen_mask;
			memcpy(ge->texgen, t.texgen, sizeof(ge->texgen));
		}
	}
	if (!texgen && !nplanes)
		return !lit || ody_ge_light_program(ctx, textured, ge);

	ody_ge_basic(true, &core);
	ge->patch = ODY_GE_STUB_FA;
	if (lit) {
		const struct gl_lightmodel *lm = &ctx->Light.Model;
		const GLbitfield l = ctx->Light._EnabledLights;
		struct ody_lights L;
		bool dir1, dir2;

		ody_ge_light_setup(ctx, &L);
		/* no light: as one directional light (lights0-two-clip1) */
		dir1 = L.n <= 1 && L.ndir == L.n && !lm->LocalViewer && !ctx->Transform.Normalize;
		dir2 = L.n == 2 && L.ndir == 2 && !lm->LocalViewer && !ctx->Transform.Normalize;
		tgnrm = ctx->Transform.Normalize && L.n;

		if (!ody_ge_lit_core(ctx, texgen && !nplanes, &core, &ge->patch)) {
			/* the reason ody_ge_lit_core recorded */
			if (texgen && nplanes)
				return false;
			ge->patch = 0;
			/*
			 * two-sided + clip or texgen (GE reference 4, 6, T): 1
			 * directional 675 69a / 675 688 69a with @682, also textured
			 * and on the software clip path (two-side-clip1/3/4,
			 * tex-two-side-clip1, clipl-two-side, texgen-sphere-lit-two);
			 * 2 directional untextured one pass 6a3 6d8 /
			 * 6a3 6bd 6d8 with @6b7 (two-side-lights2-clip1)
			 */
			if (lm->TwoSide && dir1 &&
			    !(texgen && lm->ColorControl == GL_SEPARATE_SPECULAR_COLOR)) {
				static const uint16_t l2s[] = { 0x43c, 0x203, 0x467, 0x48e, 0x462 };

				ody_ge_set(&core, l2s, 5, 0x675, 0x688, 0x69a, 0);
				ge->patch = ODY_GE_STUB_682;
			} else if (lm->TwoSide && dir2 && !textured && !ge->sclip) {
				static const uint16_t l2s[] = { 0x43c, 0x203, 0x467, 0x48e, 0x462 };

				ody_ge_set(&core, l2s, 5, 0x6a3, 0x6bd, 0x6d8, 0);
				ge->patch = ODY_GE_STUB_6B7;
			} else if (texgen) {
				/*
				 * one directional light with local viewer or separate
				 * specular (texgen-sphere-lit-lv, -sep, T): the list
				 * without stub, the texgen programs between E and V
				 */
				if (L.n != 1 || L.ndir != 1 || lm->TwoSide || ctx->Transform.Normalize ||
				    lm->LocalViewer == (lm->ColorControl == GL_SEPARATE_SPECULAR_COLOR) ||
				    !ody_ge_light_program(ctx, textured, &core) || core.entry[1] != 0x462)
					return ody_refuse(__LINE__);
				nostub = true;
			} else if (ge->sclip) {
				return !lm->TwoSide && dir1 && ody_ge_sclip_sepspec(ctx, ge);
			} else if (ody_ge_light_program(ctx, textured, &core) &&
				   core.entry[1] == 0x462) {
				/* general list: the clip pre-programs between E and V, no stub (T) */
				unsigned v = 0;

				while (core.prog[v + 1] != 0x203)
					v++;
				ge->nprog = 0;
				ody_ge_list(ge, core.prog, v);
				ge->prog[ge->nprog++] = 0x0;
				ge->prog[ge->nprog++] = textured ? 0x1a : 0xc;
				ody_ge_list(ge, core.prog + v, core.nprog - v);
				ody_ge_entries(ge, core.entry[0], 0x462, 0x462);
				ge->overlay = 0;
				ody_ge_finish(ge, true);
				return true;
			} else {
				return ody_refuse(__LINE__);
			}
		}
		/* texgen with planes traced lit with one light only (GE reference 4a) */
		if (texgen && nplanes && util_bitcount(l) != 1)
			return ody_refuse(__LINE__);
	}
	if (texgen) {
		struct ody_ge t = *ge;

		t.nprog = 0;
		if (!ody_ge_texgen(ctx, &t))
			return ody_refuse(__LINE__);
		/* NORMALIZE: S/T sphere 7f 9f 6c 77 (texgen-sphere-lit-nrm*, T) */
		if (tgnrm) {
			if (t.nprog != 3 || t.prog[0] != 0x91)
				return ody_refuse(__LINE__);
			extra[nextra++] = 0x7f;
			t.prog[0] = 0x9f;
		}
		memcpy(extra + nextra, t.prog, t.nprog * sizeof(extra[0]));
		nextra += t.nprog;
		ge->texgen_mask = t.texgen_mask;
		memcpy(ge->texgen, t.texgen, sizeof(ge->texgen));
	}
	if (nplanes) {
		extra[nextra++] = 0x0;
		extra[nextra++] = texgen ? 0x28 : textured ? 0x1a : 0xc;
	}
	ge->nprog = 0;
	if (nostub) {
		unsigned v = 0;

		while (core.prog[v + 1] != 0x203)
			v++;
		ody_ge_list(ge, core.prog, v);
		ody_ge_list(ge, extra, nextra);
		ody_ge_list(ge, core.prog + v, core.nprog - v);
	} else {
		ge->prog[ge->nprog++] = core.entry[0];
		ge->prog[ge->nprog++] = core.entry[2];
		ody_ge_list(ge, extra, nextra);
		ody_ge_list(ge, core.prog, core.nprog);
	}
	ody_ge_entries(ge, core.entry[0], core.entry[1], core.entry[2]);
	ge->overlay = core.overlay;
	ody_ge_finish(ge, true);
	/* the software clip path's second pass: the list twice (clip2-tex, clip4) */
	if (ge->sclip) {
		const unsigned l = ge->nprog;

		memcpy(ge->prog + l, ge->prog, l * sizeof(ge->prog[0]));
		ge->nprog = 2 * l;
		memcpy(ge->entry2, ge->entry, sizeof(ge->entry2));
		ge->sel33_2[0] = ge->sel33[0] + l;
		ge->sel33_2[1] = ge->sel33[1] + l;
	}
	return true;
}

/*
 * __glOdysseyValidateMatrixNorm (S): the normal block scaled by a constant
 * with NORMALIZE (0x3f921fb6 traced, l-normalize) or by 1 / |third row of
 * the inverse| with RESCALE_NORMAL; 1.0 otherwise.
 */
uint32_t ody_ge_normal_scale(struct gl_context *ctx)
{
	const GLfloat *inv = ctx->ModelviewMatrixStack.Top->inv;
	float sum, len;

	if (ctx->Transform.Normalize)
		return 0x3f921fb6;
	if (!ctx->Transform.RescaleNormals)
		return ody_fui(1.0f);
	sum = inv[10] * inv[10] + (inv[8] * inv[8] + inv[9] * inv[9]);
	len = sqrtf(sum);
	return ody_fui((float)(1.0 / (double)len));
}

bool ody_tcl_capable(struct gl_context *ctx)
{
	/*
	 * polygon modes per face and offsets in every mode change no GE or
	 * vertex word, only 0x10415 / 0x10404 (polymode-*, polyoffset-*, T).
	 * Point attenuation is refused by libGLcore (point-atten:
	 * INVALID_OPERATION)
	 */
	if (ctx->RenderMode != GL_RENDER || ctx->VertexProgram.Enabled ||
	    ctx->Fog.FogCoordinateSource != GL_FRAGMENT_DEPTH_EXT ||
	    ctx->Point._Attenuated || ody_context(ctx)->vtx_materials)
		return ody_refuse(__LINE__);
	return true;
}
