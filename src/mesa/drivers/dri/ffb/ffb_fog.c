/*
 * Elite3D fog with the depth cue unit: the fog factor is a 4 segment
 * piecewise linear function of the 28-bit window Z, blended with the fog
 * color in BLENDC1/BLENDC2.  Tables as Sun's oglSUNWafb.so.8 builds them:
 * exact for linear ortho fog, chords with small offsets otherwise.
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
#include "math/m_matrix.h"

#include "ffb_context.h"
#include "ffb_tris.h"
#include "ffb_fog.h"

struct fog_ctx {
	const GLfloat *P, *I;	/* projection and its inverse */
	float zs, zo;		/* window depth scale and offset, [0, 1] */
	bool ortho;
};

/* Window Z in [0, 1] of the eye distance d */
static float fog_wz(const struct fog_ctx *f, float d)
{
	const float z = -f->P[10] * d + f->P[14];

	if (f->ortho)
		return f->zs * z + f->zo;
	return f->zs * (z / (-f->P[11] * d + f->P[15])) + f->zo;
}

/* Slope word: signed 10-bit mantissa with 8 fraction bits, exponent 0..19 */
static uint32_t fog_slope(float slope)
{
	union { float f; uint32_t u; } v = { slope };
	int e = (int) ((v.u >> 23) & 0xff) - 127;
	const uint32_t m24 = (v.u & 0x7fffff) | 0x800000;
	int32_t mant;

	if (e < -8) {
		mant = 0;
		e = 0;
	} else if (e < 0) {
		mant = m24 >> (15 - e);
		e = 0;
	} else if (e <= 19) {
		mant = m24 >> 15;
	} else {
		mant = 0x1ff;
		e = 19;
	}
	if (v.u >> 31)
		mant = -mant;
	return ((uint32_t) mant << 22) | (e & 0x1f);
}

static void fog_linear_ortho(const struct fog_ctx *f, float s, float e,
			     float F[5], float Z[5])
{
	const float dn = f->I[10] - f->I[14], df = -f->I[10] - f->I[14];
	float k, b, t, n, fa;
	int i;

	Z[2] = Z[3] = Z[4] = 1.0f;
	F[2] = F[3] = F[4] = 0.0f;
	if (dn > df) {
		t = s; s = e; e = t;
	}
	if (s == e) {
		k = 0.0f;
		b = 1.0f;
	} else {
		k = (float) (-1.0 / (double) (e - s));
		b = (float) (1.0 - (double) (k * s));
		if (s > e) {
			t = s; s = e; e = t;
		}
	}
	/* the whole volume before the fog start or beyond its end */
	if (s > df || e < dn) {
		Z[0] = 0.0f;
		F[0] = k * (s > df ? s : e) + b;
		Z[1] = 1.0f;
		F[1] = F[0];
		return;
	}
	/* volume behind the eye: mirrored */
	if (df <= 0.0f && dn < 0.0f) {
		t = s; s = -e; e = -t; k = -k;
	}
	if (dn >= 0.0f || df <= 0.0f) {
		n = dn > s ? dn : s;
		fa = df < e ? df : e;
		Z[0] = fog_wz(f, n);
		F[0] = k * n + b;
		Z[1] = fog_wz(f, fa);
		F[1] = k * fa + b;
		return;
	}
	/* eye inside the volume, fog of |d| */
	n = dn <= -e ? -e : dn;
	fa = df < e ? df : e;
	Z[0] = fog_wz(f, n);
	F[0] = -k * n + b;
	Z[1] = fog_wz(f, -s);
	F[1] = k * s + b;
	i = 2;
	if (s != 0.0f) {
		Z[2] = fog_wz(f, s);
		F[2] = k * s + b;
		i = 3;
	}
	Z[i] = fog_wz(f, fa);
	F[i] = k * fa + b;
}

static void fog_linear_persp(const struct fog_ctx *f, float s, float e,
			     float F[5], float Z[5])
{
	const float dn = (f->I[10] - f->I[14]) / (f->I[15] - f->I[11]);
	const float df = -(f->I[10] + f->I[14]) / (f->I[11] + f->I[15]);
	static const float frac[3] = { 0.07f, 0.24f, 0.55f };
	static const float off[3] = { 0.02f, 0.025f, 0.035f };
	float k, b, t, r;
	int j;

	if (s == e) {
		k = 0.0f;
		b = 1.0f;
	} else {
		k = (float) (-1.0 / (double) (e - s));
		b = (float) (1.0 - (double) (k * s));
		if (s > e) {
			t = s; s = e; e = t;
		}
	}
	if (e >= df)
		e = df;
	if (s <= dn)
		s = dn;
	/* fog interval outside the volume: constant */
	if (s > e) {
		Z[0] = 0.0f;
		F[0] = k * (s > df ? s : e) + b;
		for (j = 1; j < 5; j++) {
			Z[j] = 1.0f;
			F[j] = F[0];
		}
		return;
	}
	r = (k * s + b) - (k * e + b);
	Z[0] = fog_wz(f, s);
	F[0] = k * s + b;
	for (j = 1; j <= 3; j++) {
		const float d = s + frac[j - 1] * (e - s);

		Z[j] = fog_wz(f, d);
		F[j] = (k * d + b) + off[j - 1] * r;
	}
	Z[4] = fog_wz(f, e);
	F[4] = k * e + b;
}

/* EXP and EXP2: breakpoints at fractions of the factor range, cut off at
 * f = 0.01
 */
static void fog_exp(const struct fog_ctx *f, bool exp2, float density,
		    float F[5], float Z[5])
{
	static const float frac[2][2][3] = {
		{ { 0.3f, 0.63f, 0.9f }, { 0.07f, 0.24f, 0.55f } },
		{ { 0.08f, 0.34f, 0.86f }, { 0.04f, 0.16f, 0.48f } },
	};
	static const float off[2][3] = {
		{ 0.025f, 0.03f, 0.03f }, { 0.01f, 0.025f, 0.03f },
	};
	const float d = density < 1e-8f ? 1e-8f : density;
	const double cut = exp2 ? 2.145966 : 4.6051702;	/* f = 0.01 */
	const float zmax = (float) (cut / d);
	float dn, df, r;
	double Fn, Fn1;
	int j;

	if (f->ortho) {
		dn = f->I[10] - f->I[14];
		df = -f->I[10] - f->I[14];
		if (dn < 0.0f) {
			df -= dn;
			dn = 0.0f;
		}
	} else {
		dn = (f->I[10] - f->I[14]) / (f->I[15] - f->I[11]);
		df = -(f->I[10] + f->I[14]) / (f->I[11] + f->I[15]);
	}

#define FOGF(x) (exp2 ? exp(-(double) d * d * (x) * (x)) : exp(-(double) d * (x)))
	Fn = FOGF(dn);
	r = zmax < df ? (float) (Fn - 0.01) : (float) (Fn - FOGF(df));
	Fn1 = 1.0 - (double) (float) (1.0 - Fn);
	Z[0] = fog_wz(f, dn);
	F[0] = (float) Fn;
	for (j = 1; j <= 3; j++) {
		const double l = -log(Fn1 - frac[exp2][!f->ortho][j - 1] * r);
		const float dj = (float) ((exp2 ? sqrt(l) : l) / d);

		Z[j] = fog_wz(f, dj);
		F[j] = (float) FOGF(dj) +
		       (f->ortho ? 0.0f : off[exp2][j - 1] * r);
	}
	if (zmax < df) {
		Z[4] = fog_wz(f, zmax);
		F[4] = 0.0f;
	} else {
		Z[4] = fog_wz(f, df);
		F[4] = (float) FOGF(df) + (f->ortho ? 0.0f : 0.03f * r);
	}
#undef FOGF
}

/*
 * Depth cue registers for the current fog state.  Returns false when the
 * hardware can not fog it (fog coordinates, other boards).
 */
GLboolean ffbUpdateFog(struct gl_context *ctx)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	GLmatrix *proj = ctx->ProjectionMatrixStack.Top;
	struct fog_ctx f;
	float F[5], Z[5];
	unsigned int dce, i, c, c1 = 0, c2 = 0;
	uint32_t dcz[5], dcs[5], dcss[4];

	if (!FFB_IS_AFB(fmesa->ffbScreen))
		return !ctx->Fog.Enabled;
	if (ctx->Fog.Enabled && ctx->Fog.FogCoordinateSource == GL_FOG_COORD)
		return GL_FALSE;

	memset(dcz, 0, sizeof(dcz));
	memset(dcs, 0, sizeof(dcs));
	memset(dcss, 0, sizeof(dcss));
	if (ctx->Fog.Enabled) {
		_math_matrix_analyse(proj);
		f.P = proj->m;
		f.I = proj->inv;
		f.zs = fmesa->hw_viewport[MAT_SZ];
		f.zo = fmesa->hw_viewport[MAT_TZ];
		f.ortho = f.P[3] == 0.0f && f.P[7] == 0.0f && f.P[11] == 0.0f &&
			  f.P[15] == 1.0f;
		switch (ctx->Fog.Mode) {
		case GL_LINEAR:
			if (f.ortho)
				fog_linear_ortho(&f, ctx->Fog.Start, ctx->Fog.End, F, Z);
			else
				fog_linear_persp(&f, ctx->Fog.Start, ctx->Fog.End, F, Z);
			break;
		default:
			fog_exp(&f, ctx->Fog.Mode == GL_EXP2, ctx->Fog.Density, F, Z);
			break;
		}

		for (i = 0; i < 5; i++) {
			F[i] = CLAMP(F[i], 0.0f, 1.0f);
			Z[i] = CLAMP(Z[i], 0.0f, 1.0f);
			dcs[i] = (uint32_t) (F[i] * 256.0f);
			dcz[i] = (uint32_t) ((double) Z[i] * 268435455.0);
		}
		for (i = 0; i < 4; i++)
			dcss[i] = fog_slope(Z[i + 1] == Z[i] ? 0.0f :
					    (F[i] - F[i + 1]) / (Z[i + 1] - Z[i]));

		/* 9-bit two's complement colors: C' = f * (C - fog) + fog */
		for (c = 0; c < 3; c++) {
			const int v = (int) (CLAMP(ctx->Fog.Color[c], 0.0f, 1.0f) * 255.0f);

			c1 |= ((uint32_t) -v & 0x1ff) << (9 * c);
			c2 |= ((uint32_t) v & 0x1ff) << (9 * c);
		}
		dce = FFB_PPC_DCE_ENABLE;
	} else {
		dce = FFB_PPC_DCE_DISABLE;
	}

	fmesa->dczf = dcz[0];
	fmesa->dczb = dcz[1];
	fmesa->dcd2 = dcz[2];
	fmesa->dcd3 = dcz[3];
	fmesa->dcd4 = dcz[4];
	fmesa->dcsf = dcs[0];
	fmesa->dcsb = dcs[1];
	fmesa->dcs2 = dcs[2];
	fmesa->dcs3 = dcs[3];
	fmesa->dcs4 = dcs[4];
	fmesa->dcss = dcss[0];
	fmesa->dcss1 = dcss[1];
	fmesa->dcss2 = dcss[2];
	fmesa->dcss3 = dcss[3];
	FFB_MAKE_DIRTY(fmesa, FFB_STATE_DCUE);
	if (c1 != fmesa->blendc1 || c2 != fmesa->blendc2) {
		fmesa->blendc1 = c1;
		fmesa->blendc2 = c2;
		FFB_MAKE_DIRTY(fmesa, FFB_STATE_BLEND);
	}
	if ((fmesa->ppc & FFB_PPC_DCE_MASK) != dce) {
		fmesa->ppc = (fmesa->ppc & ~FFB_PPC_DCE_MASK) | dce;
		FFB_MAKE_DIRTY(fmesa, FFB_STATE_PPC);
	}
	return GL_TRUE;
}
