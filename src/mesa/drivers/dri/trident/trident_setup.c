// SPDX-License-Identifier: MIT
/*
 * Edge triangle setup of the Trident 3DImage 9750/9850.
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * A port of tools/trident/trsetup.py, which reproduces the vendor HAL's
 * setup blocks (flat and gouraud bit exact, Z and texture words within a
 * few LSB of its float math).
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "trident_setup.h"

#define MAX2_U(a, b)	((a) > (b) ? (a) : (b))

#define HDR_FIRST	0x68120000u
#define HDR_NEXT	0x60100000u
#define HDR_Z		0x04000000u
#define HDR_TEX		0x02000000u
#define HDR_W		0x01800000u
#define HDR_COLOR	0x00600000u
#define HDR_COLOR_RGB	0x00400000u
#define HDR_RIGHT	0x00040000u
#define HDR_CLOSE	0x000a0000u

/* Round half to even, as the vendor's 1.5 * 2^52 addition */
static int32_t tr_rint(double x)
{
	return (int32_t)nearbyint(x);
}

static uint32_t s16(int32_t v)
{
	return (uint32_t)v & 0xffff;
}

static uint32_t grad_word(double dy, double dx)
{
	return (s16(tr_rint(dy)) << 16) | s16(tr_rint(dx));
}

/* Top, middle, bottom: the vendor's compare-exchange order fixes ties */
static void sort3(const int32_t y[3], unsigned o[3])
{
	unsigned t;

	o[0] = 0;
	o[1] = 1;
	o[2] = 2;
	if (y[o[0]] > y[o[2]]) {
		t = o[0]; o[0] = o[2]; o[2] = t;
	}
	if (y[o[0]] >= y[o[1]]) {
		t = o[0]; o[0] = o[1]; o[1] = t;
	}
	if (y[o[1]] >= y[o[2]]) {
		t = o[1]; o[1] = o[2]; o[2] = t;
	}
}

/* Bresenham edge from the 16.16 reciprocal of its height */
static uint32_t *edge(uint32_t *w, int32_t x0, int32_t y0, int32_t x1,
		      int32_t y1)
{
	int32_t dx = x1 - x0, dy = y1 - y0;
	uint32_t s, b = 0, i = 0;

	if (dy) {
		s = (0x10000u / (uint32_t)dy) * (uint32_t)abs(dx);
		b = (s >> 5) & 0x7f8;
		i = s >> 16;
	}
	w[0] = ((uint32_t)(y0 & 0xfff) << 16) | (uint32_t)(x0 & 0xfff);
	w[1] = 0x08000000u | (dx < 0 ? 0x40000000u : 0) | (b << 16) | b;
	w[2] = (b << 16) | i;
	return w + 3;
}

/* Signed whole pixel x step per row of an edge */
static int32_t major_step(int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
	int32_t dx = x1 - x0, i;

	i = (int32_t)(((0x10000u / (uint32_t)(y1 - y0)) * (uint32_t)abs(dx)) >> 16);
	return dx < 0 ? -i : i;
}

/* Gradients of a over the rounded vertex positions */
static void plane(const int32_t x[3], const int32_t y[3], const double a[3],
		  double *gx, double *gy)
{
	double det = (double)(x[1] - x[0]) * (y[2] - y[0]) -
		     (double)(x[2] - x[0]) * (y[1] - y[0]);
	double da1 = a[1] - a[0], da2 = a[2] - a[0];

	if (det == 0.0) {
		*gx = *gy = 0.0;
		return;
	}
	*gx = (da1 * (y[2] - y[0]) - da2 * (y[1] - y[0])) / det;
	*gy = ((x[1] - x[0]) * da2 - (x[2] - x[0]) * da1) / det;
}

static uint32_t f32bits(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}

/* Texture footprint for mip selection, high word of the W start */
static uint32_t lod_word(const double g[4], unsigned levels, unsigned shift)
{
	/* LOD 0 at half a texel per pixel, of the texels before enlarging */
	const uint32_t ref = 0x41000000u + (shift << 23);
	uint32_t m = 0, c, w;
	int k;

	for (k = 0; k < 4; k++) {
		uint32_t b = f32bits(fabsf((float)g[k])) & 0x7fffffff;

		if (b > m)
			m = b;
	}
	c = m - ref;
	if (m < ref)
		c = 0;
	else if ((c & 0xff800000u) > 0x3800000u)
		c = (c & 0x7fffff) | 0x3800000u;
	w = ((((c & 0xffc00000u) | 0x400000u) << 1) | (c & 0x7ff000)) << 4;
	if ((w & 0xf0000000u) > ((uint32_t)levels << 28))
		w = (w & 0x0fffffffu) | ((uint32_t)levels << 28);
	return w & 0xffff0000u;
}

/*
 * GL's rho at level 0 of the texture as given (texels per pixel along the
 * larger screen axis), smallest and largest of the three vertices.  With
 * perspective u * q, v * q and q are linear in screen space, so the
 * derivatives at a vertex are exact.
 */
void tr_setup_rho_range(const struct tr_setup_state *st,
			const struct tr_setup_vertex v[3], float *lo, float *hi)
{
	const float x1 = v[1].x - v[0].x, y1 = v[1].y - v[0].y;
	const float x2 = v[2].x - v[0].x, y2 = v[2].y - v[0].y;
	const float det = x1 * y2 - x2 * y1;
	/* an enlarged small texture counts in its own texels */
	const float tw = (float)(1u << st->log2w) / (float)(1u << st->lod_shift);
	const float th = (float)(1u << st->log2h) / (float)(1u << st->lod_shift);
	float a[3][3], dx[3], dy[3], rmin = INFINITY, rmax = 0.0f;
	unsigned i, j;

	*lo = *hi = 0.0f;
	if (fabsf(det) < 1e-6f)
		return;
	for (i = 0; i < 3; i++) {
		const float q = st->perspective ? v[i].rhw : 1.0f;

		a[0][i] = v[i].u * tw * q;
		a[1][i] = v[i].v * th * q;
		a[2][i] = q;
	}
	for (j = 0; j < 3; j++) {
		dx[j] = ((a[j][1] - a[j][0]) * y2 - (a[j][2] - a[j][0]) * y1) / det;
		dy[j] = ((a[j][2] - a[j][0]) * x1 - (a[j][1] - a[j][0]) * x2) / det;
	}
	for (i = 0; i < 3; i++) {
		const float q = a[2][i], u = v[i].u * tw, t = v[i].v * th;
		float dudx, dvdx, dudy, dvdy, r;

		if (q <= 0.0f)
			return;
		dudx = (dx[0] - u * dx[2]) / q;
		dvdx = (dx[1] - t * dx[2]) / q;
		dudy = (dy[0] - u * dy[2]) / q;
		dvdy = (dy[1] - t * dy[2]) / q;
		r = fmaxf(dudx * dudx + dvdx * dvdx, dudy * dudy + dvdy * dvdy);
		rmin = fminf(rmin, r);
		rmax = fmaxf(rmax, r);
	}
	*lo = sqrtf(rmin);
	*hi = sqrtf(rmax);
}

/* Half a pixel step in x and y of an attribute: k = 0.5 / det */
static inline float half_step(float a0, float a1, float a2, float ex,
			      float ey, float k)
{
	return ((a1 - a0) * ex + (a2 - a0) * ey) * k;
}

/* The packed 8 bit channels shifted by half a pixel, rounded, clamped */
static uint32_t shift_packed(const uint32_t c[3], unsigned i, float ex,
			     float ey, float k)
{
	uint32_t r = 0;
	unsigned s;

	for (s = 0; s < 32; s += 8) {
		const float a0 = (c[0] >> s) & 0xff, a1 = (c[1] >> s) & 0xff;
		const float a2 = (c[2] >> s) & 0xff;
		float f = (float)((c[i] >> s) & 0xff) +
			  half_step(a0, a1, a2, ex, ey, k) + 0.5f;

		f = f < 0.0f ? 0.0f : f > 255.0f ? 255.0f : f;
		r |= (uint32_t)f << s;
	}
	return r;
}

/*
 * The engine evaluates attributes at the pixel corner its setup starts from
 * (Direct3D's pixel centre at integer coordinates, as the vendor sets up);
 * GL samples at the centre.  Shifting every linear attribute by half a
 * pixel in x and y keeps it linear, so all setup paths and splits inherit
 * it.  With perspective u*w, v*w and w are the linear ones; colour and
 * specular only when the state reads them.
 */
void tr_setup_center(const struct tr_setup_state *st,
		     struct tr_setup_vertex v[3], bool color, bool spec)
{
	const float x1 = v[1].x - v[0].x, y1 = v[1].y - v[0].y;
	const float x2 = v[2].x - v[0].x, y2 = v[2].y - v[0].y;
	const float det = x1 * y2 - x2 * y1;
	/* d(gx + gy) = (da1 * (y2 - x2) + da2 * (x1 - y1)) / det */
	const float ex = y2 - x2, ey = x1 - y1;
	uint32_t c[3];
	float k, d, du, dv, q[3];
	unsigned i;

	if (fabsf(det) < 1e-6f)
		return;
	k = 0.5f / det;

	if (st->z) {
		d = half_step(v[0].z, v[1].z, v[2].z, ex, ey, k);
		for (i = 0; i < 3; i++)
			v[i].z = fminf(fmaxf(v[i].z + d, 0.0f), 1.0f);
	}
	if (color && !st->flat) {
		for (i = 0; i < 3; i++)
			c[i] = v[i].argb;
		for (i = 0; i < 3; i++)
			v[i].argb = shift_packed(c, i, ex, ey, k);
	}
	if (spec && !st->flat) {
		for (i = 0; i < 3; i++)
			c[i] = v[i].spec;
		for (i = 0; i < 3; i++)
			v[i].spec = shift_packed(c, i, ex, ey, k);
	}
	if (!st->tex)
		return;
	if (!st->perspective) {
		du = half_step(v[0].u, v[1].u, v[2].u, ex, ey, k);
		dv = half_step(v[0].v, v[1].v, v[2].v, ex, ey, k);
		for (i = 0; i < 3; i++) {
			v[i].u += du;
			v[i].v += dv;
		}
		return;
	}
	for (i = 0; i < 3; i++)
		q[i] = v[i].rhw;
	d = half_step(q[0], q[1], q[2], ex, ey, k);
	for (i = 0; i < 3; i++)
		if (q[i] + d <= 0.0f)
			return;
	du = half_step(v[0].u * q[0], v[1].u * q[1], v[2].u * q[2], ex, ey, k);
	dv = half_step(v[0].v * q[0], v[1].v * q[1], v[2].v * q[2], ex, ey, k);
	for (i = 0; i < 3; i++) {
		const float rq = 1.0f / (q[i] + d);

		v[i].u = (v[i].u * q[i] + du) * rq;
		v[i].v = (v[i].v * q[i] + dv) * rq;
		v[i].rhw = q[i] + d;
	}
}

unsigned tr_setup_tri(const struct tr_setup_state *st,
		      const struct tr_setup_vertex v[3], uint32_t *out)
{
	int32_t x[3], y[3], cross, step;
	uint32_t flags = 0, attrs[16], *w = out, *a = attrs, rbit;
	unsigned o[3], t, m, b, i, last;
	double sdir, gx, gy, val[3];

	for (i = 0; i < 3; i++) {
		x[i] = tr_rint(v[i].x);
		y[i] = tr_rint(v[i].y);
	}
	sort3(y, o);
	t = o[0];
	m = o[1];
	b = o[2];
	if (y[t] == y[b])
		return 0;
	cross = (x[b] - x[t]) * (y[m] - y[t]) - (x[m] - x[t]) * (y[b] - y[t]);
	if (!cross)
		return 0;
	rbit = cross > 0 ? HDR_RIGHT : 0;
	sdir = cross > 0 ? -1.0 : 1.0;
	/* y gradients follow the major edge's whole pixel x step per row */
	step = major_step(x[t], y[t], x[b], y[b]);

	if (st->z) {
		flags |= HDR_Z;
		for (i = 0; i < 3; i++)
			val[i] = v[i].z;
		plane(x, y, val, &gx, &gy);
		*a++ = (uint32_t)tr_rint(v[t].z * (double)(1 << 23));
		*a++ = (uint32_t)tr_rint((gy + step * gx) * (double)(1 << 24));
		*a++ = (uint32_t)tr_rint(sdir * gx * (double)(1 << 24));
	}
	if (st->tex) {
		double tw = (double)(1u << st->log2w) * 16.0;
		double th = (double)(1u << st->log2h) * 16.0;
		double wn[3] = { 1.0, 1.0, 1.0 }, uu[3], vv[3], ux, uy, vx, vy;
		float uo = 0.0f, vo = 0.0f;

		flags |= HDR_TEX;
		/* whole texture repeats keep the 12.4 coordinates small */
		if (!st->clamp) {
			uo = truncf(fminf(fminf(v[0].u, v[1].u), v[2].u));
			vo = truncf(fminf(fminf(v[0].v, v[1].v), v[2].v));
		}
		if (st->perspective) {
			int e;
			double mant = frexp(fmax(fmax(v[0].rhw, v[1].rhw), v[2].rhw), &e);

			flags |= HDR_W;
			/* largest 1/w into (0.5, 1] */
			if (mant == 0.5)
				e--;
			for (i = 0; i < 3; i++)
				wn[i] = ldexp(v[i].rhw, -e);
		}
		for (i = 0; i < 3; i++) {
			uu[i] = tr_rint((v[i].u - uo) * tw * wn[i]);
			vv[i] = tr_rint((v[i].v - vo) * th * wn[i]);
		}
		plane(x, y, uu, &ux, &uy);
		plane(x, y, vv, &vx, &vy);
		*a++ = (s16((int32_t)vv[t]) << 16) | s16((int32_t)uu[t]);
		*a++ = grad_word((uy + step * ux) * 16, sdir * ux * 16);
		*a++ = grad_word((vy + step * vx) * 16, sdir * vx * 16);
		if (st->perspective) {
			double ws[3], wx, wy, g[4] = { ux, uy, vx, vy };

			for (i = 0; i < 3; i++)
				ws[i] = wn[i] * (double)(1 << 15);
			plane(x, y, ws, &wx, &wy);
			*a++ = lod_word(g, st->levels, st->lod_shift) |
			       (((uint32_t)tr_rint(ws[t]) >> 1) & 0xffff);
			*a++ = grad_word(wy + step * wx, sdir * wx);
		}
	}
	if (st->color) {
		static const unsigned shift[4] = { 16, 8, 0, 24 };	/* R G B A */
		const unsigned n = st->color_rgb ? 3 : 4;

		flags |= st->color_rgb ? HDR_COLOR_RGB : HDR_COLOR;
		*a++ = st->flat ? v[st->provoking].argb : v[t].argb;
		for (i = 0; i < n; i++) {
			unsigned k;

			if (st->flat) {
				*a++ = 0;
				continue;
			}
			for (k = 0; k < 3; k++)
				val[k] = (v[k].argb >> shift[i]) & 0xff;
			plane(x, y, val, &gx, &gy);
			*a++ = grad_word((gy + step * gx) * 256, sdir * gx * 256);
		}
	}

	last = (unsigned)((y[m] == y[t] || y[m] >= y[b] ? y[b] : y[m]) - 1);
	*w++ = HDR_FIRST | flags | rbit | (last & 0xfff);
	w = edge(w, x[t], y[t], x[b], y[b]);
	memcpy(w, attrs, (size_t)(a - attrs) * 4);
	w += a - attrs;
	if (y[m] == y[t]) {
		w = edge(w, x[m], y[m], x[b], y[b]);
	} else {
		w = edge(w, x[t], y[t], x[m], y[m]);
		if (y[m] < y[b]) {
			*w++ = HDR_NEXT | rbit | ((uint32_t)(y[b] - 1) & 0xfff);
			w = edge(w, x[m], y[m], x[b], y[b]);
		}
	}
	*w++ = HDR_CLOSE;
	return (unsigned)(w - out);
}

/* ---- splitting of large textured triangles ---- */

static float extent(const struct tr_setup_vertex v[3])
{
	float x0 = fminf(fminf(v[0].x, v[1].x), v[2].x);
	float x1 = fmaxf(fmaxf(v[0].x, v[1].x), v[2].x);
	float y0 = fminf(fminf(v[0].y, v[1].y), v[2].y);
	float y1 = fmaxf(fmaxf(v[0].y, v[1].y), v[2].y);

	return fmaxf(x1 - x0, y1 - y0);
}

/* Channels at an edge midpoint, perspective correct with the weights 1/w */
static uint32_t mid_color(uint32_t a, uint32_t b, float wa, float wb)
{
	uint32_t r = 0;
	unsigned s;

	for (s = 0; s < 32; s += 8) {
		const float ca = (a >> s) & 0xff, cb = (b >> s) & 0xff;

		r |= (uint32_t)((ca * wa + cb * wb) / (wa + wb) + 0.5f) << s;
	}
	return r;
}

/* Midpoint of an edge, texture coordinates perspective correct */
static void midpoint(const struct tr_setup_state *st,
		     const struct tr_setup_vertex *a,
		     const struct tr_setup_vertex *b, struct tr_setup_vertex *m)
{
	m->x = (a->x + b->x) * 0.5f;
	m->y = (a->y + b->y) * 0.5f;
	m->z = (a->z + b->z) * 0.5f;
	m->rhw = (a->rhw + b->rhw) * 0.5f;
	if (a->rhw > 0.0f && b->rhw > 0.0f) {
		m->argb = mid_color(a->argb, b->argb, a->rhw, b->rhw);
		m->spec = mid_color(a->spec, b->spec, a->rhw, b->rhw);
	} else {
		m->argb = mid_color(a->argb, b->argb, 1.0f, 1.0f);
		m->spec = mid_color(a->spec, b->spec, 1.0f, 1.0f);
	}
	if (st->perspective && a->rhw + b->rhw > 0.0f) {
		m->u = (a->u * a->rhw + b->u * b->rhw) / (a->rhw + b->rhw);
		m->v = (a->v * a->rhw + b->v * b->rhw) / (a->rhw + b->rhw);
	} else {
		m->u = (a->u + b->u) * 0.5f;
		m->v = (a->v + b->v) * 0.5f;
	}
}

/* Halves at the midpoint of the longest edge, n[0] and n[1] */
static void split(const struct tr_setup_state *st,
		  const struct tr_setup_vertex v[3], struct tr_setup_vertex n[2][3])
{
	unsigned i, l = 0;
	float best = -1.0f;

	for (i = 0; i < 3; i++) {
		const struct tr_setup_vertex *a = &v[i], *b = &v[(i + 1) % 3];
		float d = fmaxf(fabsf(a->x - b->x), fabsf(a->y - b->y));

		if (d > best) {
			best = d;
			l = i;
		}
	}
	/* edge l..l+1 is split, the winding stays */
	n[0][0] = v[l];
	midpoint(st, &v[l], &v[(l + 1) % 3], &n[0][1]);
	n[0][2] = v[(l + 2) % 3];
	n[1][0] = n[0][1];
	n[1][1] = v[(l + 1) % 3];
	n[1][2] = v[(l + 2) % 3];
}

/* Fog pieces: at most 2^6 per triangle */
#define TR_SETUP_MAX_FOG_DEPTH	6

/*
 * The engine interpolates colours, and the fog factor in them, linearly on
 * the screen: split while an edge midpoint differs from GL's perspective
 * correct value by more than a 5 bit step.
 */
static bool fog_split(const struct tr_setup_state *st,
		      const struct tr_setup_vertex v[3], unsigned depth)
{
	unsigned i, s;

	if (!st->fog || depth >= TR_SETUP_MAX_FOG_DEPTH || extent(v) < 4.0f)
		return false;
	for (i = 0; i < 3; i++) {
		const struct tr_setup_vertex *a = &v[i], *b = &v[(i + 1) % 3];

		if (a->rhw <= 0.0f || b->rhw <= 0.0f)
			continue;
		for (s = 0; s < 32; s += 8) {
			const float ca = (a->argb >> s) & 0xff, cb = (b->argb >> s) & 0xff;
			const float fa = (a->spec >> s) & 0xff, fb = (b->spec >> s) & 0xff;
			const float k = a->rhw / (a->rhw + b->rhw) - 0.5f;

			if (fabsf((ca - cb) * k) > 8.0f || fabsf((fa - fb) * k) > 8.0f)
				return true;
		}
	}
	return false;
}

static bool needs_split(const struct tr_setup_state *st,
			const struct tr_setup_vertex v[3], unsigned depth)
{
	return (st->tex && extent(v) > TR_SETUP_MAX_TEX_EXTENT) ||
	       fog_split(st, v, depth);
}

static unsigned pieces(const struct tr_setup_state *st,
		       const struct tr_setup_vertex v[3], unsigned depth)
{
	struct tr_setup_vertex n[2][3];

	if (!needs_split(st, v, depth) || depth > 16)
		return 1;
	split(st, v, n);
	return pieces(st, n[0], depth + 1) + pieces(st, n[1], depth + 1);
}

unsigned tr_setup_max_words(const struct tr_setup_state *st,
			    const struct tr_setup_vertex v[3])
{
	return pieces(st, v, 0) * TR_SETUP_MAX_WORDS;
}

static unsigned split_tri(const struct tr_setup_state *st,
			  const struct tr_setup_vertex v[3], uint32_t *out,
			  unsigned depth)
{
	struct tr_setup_vertex n[2][3];
	unsigned len;

	if (!needs_split(st, v, depth) || depth > 16)
		return tr_setup_tri(st, v, out);
	split(st, v, n);
	len = split_tri(st, n[0], out, depth + 1);
	return len + split_tri(st, n[1], out + len, depth + 1);
}

unsigned tr_setup_tri_split(const struct tr_setup_state *st,
			    const struct tr_setup_vertex v[3], uint32_t *out)
{
	struct tr_setup_vertex c[3];
	unsigned i;

	if (!needs_split(st, v, 0))
		return tr_setup_tri(st, v, out);

	/* the pieces keep the flat colour of the whole triangle */
	memcpy(c, v, sizeof(c));
	if (st->flat)
		for (i = 0; i < 3; i++) {
			c[i].argb = v[st->provoking].argb;
			c[i].spec = v[st->provoking].spec;
		}
	return split_tri(st, c, out, 0);
}

static void pieces_of(const struct tr_setup_state *st,
		      const struct tr_setup_vertex v[3], float max_extent,
		      tr_setup_piece_fn fn, void *data, unsigned depth)
{
	struct tr_setup_vertex n[2][3];

	if ((extent(v) <= max_extent && !fog_split(st, v, depth)) || depth > 16) {
		fn(data, v);
		return;
	}
	split(st, v, n);
	pieces_of(st, n[0], max_extent, fn, data, depth + 1);
	pieces_of(st, n[1], max_extent, fn, data, depth + 1);
}

void tr_setup_pieces(const struct tr_setup_state *st,
		     const struct tr_setup_vertex v[3], float max_extent,
		     tr_setup_piece_fn fn, void *data)
{
	struct tr_setup_vertex c[3];
	unsigned i;

	memcpy(c, v, sizeof(c));
	if (st->flat)
		for (i = 0; i < 3; i++) {
			c[i].argb = v[st->provoking].argb;
			c[i].spec = v[st->provoking].spec;
		}
	pieces_of(st, c, max_extent, fn, data, 0);
}

/*
 * The vendor's two pass draw (docs/trident-3d/SETUP-NOTES.md): the window
 * is the triangle's pixel box, 2^n wide (at least 16) and 4096 >> n high.
 * Pass 1 is the triangle moved to the window origin.  Pass 2 maps the strip
 * back as a 16 x 256 texture, u = x - x0, v = (y - y0) * 2^(n-4) +
 * (x - x0) / 16 at the rounded vertices, the u start kept inside the 16
 * texel wrap.
 */
unsigned tr_setup_strip(const struct tr_setup_state *st,
			const struct tr_setup_vertex v[3],
			struct tr_setup_strip *k, uint32_t *out)
{
	struct tr_setup_vertex t[3], m[3];
	struct tr_setup_state s2;
	int32_t x0 = INT32_MAX, y0 = INT32_MAX, x1 = INT32_MIN, y1 = INT32_MIN;
	unsigned i, log2w = 4, n1, n2;

	for (i = 0; i < 3; i++) {
		const int32_t x = tr_rint(v[i].x), y = tr_rint(v[i].y);

		x0 = x < x0 ? x : x0;
		x1 = x > x1 ? x : x1;
		y0 = y < y0 ? y : y0;
		y1 = y > y1 ? y : y1;
	}
	if (x0 < 0 || y0 < 0)
		return 0;
	while ((1 << log2w) < x1 - x0 + 1)
		log2w++;
	if (y1 - y0 + 1 > (4096 >> log2w))
		return 0;

	/* the strip mapping from the pixel positions the setup rounds to */
	for (i = 0; i < 3; i++) {
		const float xr = (float)(tr_rint(v[i].x) - x0);
		const float yr = (float)(tr_rint(v[i].y) - y0);

		t[i] = v[i];
		t[i].x -= x0;
		t[i].y -= y0;
		m[i] = v[i];
		m[i].u = xr / 16.0f;
		m[i].v = (yr * (float)(1 << (log2w - 4)) + xr / 16.0f) / 256.0f;
	}
	n1 = tr_setup_tri(st, t, out);
	if (!n1)
		return 0;

	s2 = *st;
	s2.color = false;
	s2.flat = false;
	s2.tex = true;
	s2.perspective = false;
	s2.clamp = false;
	s2.log2w = 4;
	s2.log2h = 8;
	s2.levels = 1;
	n2 = tr_setup_tri(&s2, m, out + n1);
	if (!n2)
		return 0;
	/* texture start after the header, the major edge and Z */
	out[n1 + 4 + (s2.z ? 3 : 0)] &= 0xffff00ffu;

	k->x = x0;
	k->y = y0;
	k->log2w = log2w;
	k->n1 = n1;
	k->n2 = n2;
	return n1 + n2;
}

#define HDR_LINE	0x280a0000u
#define HDR_POINT	0x28020000u

/*
 * The attribute words of a line or point (docs/trident-3d/LINE-POINT-NOTES.md):
 * start values of the first vertex, gradients per step along the major axis
 * in the high halves, truncating divisions as the vendor's; dmaj 0 for a
 * point.  The Z start has 3 more fraction bits than the triangles'.
 */
static uint32_t *line_attrs(const struct tr_setup_state *st,
			    const struct tr_setup_vertex v[2], int32_t dmaj,
			    uint32_t *flags, uint32_t *a)
{
	const struct tr_setup_vertex *c = st->flat ? &v[st->provoking ? 1 : 0] : &v[0];
	unsigned k;

	*flags = 0;
	if (st->z) {
		const int32_t z0 = (int32_t)(v[0].z * (double)(1 << 23));
		const int32_t z1 = (int32_t)(v[1].z * (double)(1 << 23));

		*flags |= HDR_Z;
		*a++ = (uint32_t)z0 << 3;
		*a++ = dmaj ? (uint32_t)(2 * (z1 - z0) / dmaj) : 0;
		*a++ = 0;
	}
	if (st->tex) {
		const double su = (double)(1 << (4 + st->log2w));
		const double sv = (double)(1 << (4 + st->log2h));
		const int32_t u0 = (int32_t)(v[0].u * su), u1 = (int32_t)(v[1].u * su);
		const int32_t v0 = (int32_t)(v[0].v * sv), v1 = (int32_t)(v[1].v * sv);

		*flags |= HDR_TEX;
		*a++ = ((uint32_t)v0 << 16) | ((uint32_t)u0 & 0xffff);
		*a++ = dmaj ? (uint32_t)((u1 - u0) * 16 / dmaj) << 16 : 0;
		*a++ = dmaj ? (uint32_t)((v1 - v0) * 16 / dmaj) << 16 : 0;
	}
	if (st->color) {
		static const unsigned shift[4] = { 16, 8, 0, 24 };	/* R G B A */

		*flags |= HDR_COLOR;
		*a++ = c->argb;
		for (k = 0; k < 4; k++) {
			const int32_t c0 = (v[0].argb >> shift[k]) & 0xff;
			const int32_t c1 = (v[1].argb >> shift[k]) & 0xff;

			*a++ = dmaj && !st->flat ?
			       (uint32_t)((c1 - c0) * 256 / dmaj) << 16 : 0;
		}
	}
	return a;
}

unsigned tr_setup_line(const struct tr_setup_state *st,
		       const struct tr_setup_vertex v[2], uint32_t *out)
{
	const int32_t x0 = (int32_t)v[0].x, y0 = (int32_t)v[0].y;
	const int32_t x1 = (int32_t)v[1].x, y1 = (int32_t)v[1].y;
	const bool xmaj = abs(y1 - y0) < abs(x1 - x0);
	const int32_t maj0 = xmaj ? x0 : y0, maj1 = xmaj ? x1 : y1;
	const int32_t min0 = xmaj ? y0 : x0, min1 = xmaj ? y1 : x1;
	const int32_t dmaj = abs(maj1 - maj0), dmin = abs(min1 - min0);
	const bool majdec = maj1 < maj0, mindec = min1 < min0;
	/* the last pixel is not drawn */
	const int32_t end = maj1 + (majdec ? 1 : -1);
	const int32_t err = mindec ? 2 * (dmaj - dmin) - 1 : 1 - 2 * dmin;
	uint32_t flags, *a;

	if (!dmaj)
		return 0;
	a = line_attrs(st, v, dmaj, &flags, out + 4);
	out[0] = HDR_LINE | flags | ((uint32_t)end & 0xfff);
	out[1] = (xmaj ? 0x40000000u : 0) | ((uint32_t)maj0 & 0xfff) << 16 |
		 ((uint32_t)min0 & 0xfff);
	out[2] = (majdec ? 0x80000000u : 0) | (mindec ? 0x40000000u : 0) |
		 ((uint32_t)(2 * (dmaj - dmin)) & 0xfff) << 16 |
		 ((uint32_t)(-2 * dmin) & 0xfff);
	out[3] = ((uint32_t)err & 0xfff) << 16;
	return (unsigned)(a - out);
}

unsigned tr_setup_point(const struct tr_setup_state *st,
			const struct tr_setup_vertex *v, uint32_t *out)
{
	const struct tr_setup_vertex p[2] = { *v, *v };
	const int32_t x = (int32_t)v->x, y = (int32_t)v->y;
	struct tr_setup_state s = *st;
	uint32_t flags, *a;

	s.flat = false;
	a = line_attrs(&s, p, 0, &flags, out + 4);
	out[0] = HDR_POINT | flags | ((uint32_t)y & 0xfff);
	out[1] = ((uint32_t)y & 0xfff) << 16 | ((uint32_t)x & 0xfff);
	out[2] = 0;
	out[3] = 0;
	return (unsigned)(a - out);
}

#define VTX_FULL	0x8000u
#define VTX_Z		0x1000u
#define VTX_W		0x0800u
#define VTX_TEX		0x0400u
#define VTX_COLOR	0x0300u
#define VTX_TIE_TOP	0x0080u
#define VTX_TIE_BOTTOM	0x0040u
#define VTX_LIMIT	0x20		/* pixels between vertices */
#define VTX_RANGE	0x4000		/* Z and texture word spreads */

static uint32_t f32_bits(float f)
{
	uint32_t b;

	memcpy(&b, &f, 4);
	return b;
}

static float bits_f32(uint32_t b)
{
	float f;

	memcpy(&f, &b, 4);
	return f;
}

/* x * 2^frac rounded half to even, modulo 2^32 (the vendor's magic add) */
static uint32_t vtx_magic(double x, int frac)
{
	return (uint32_t)(int64_t)nearbyint(x * (double)(1ll << frac));
}

/* Float times 2^e through the exponent, zero kept */
static float vtx_exp_add(float f, int e)
{
	const uint32_t b = f32_bits(f);

	return (b & 0x7fffffff) ? bits_f32(b + ((uint32_t)e << 23)) : 0.0f;
}

/* Window coordinate to 12.4 whole pixels, negative ones 0 */
static uint32_t vtx_pos(float c)
{
	return (f32_bits(c) & 0x80000000) ? 0 : vtx_magic(c, 0) << 4;
}

static int32_t vtx_spread(const uint32_t a[3])
{
	const int32_t d0 = abs((int32_t)(a[1] - a[0]));
	const int32_t d1 = abs((int32_t)(a[2] - a[1]));
	const int32_t d2 = abs((int32_t)(a[2] - a[0]));

	return d0 > d1 ? (d0 > d2 ? d0 : d2) : (d1 > d2 ? d1 : d2);
}

/* Mode word bits 7:0: top, middle, bottom vertex and the shared rows */
static uint32_t vtx_order(const uint32_t y[3])
{
	unsigned t, m, b;
	uint32_t o;

	if (y[0] < y[1]) {
		if (y[1] < y[2]) {
			t = 0; m = 1; b = 2;
		} else if (y[0] < y[2]) {
			t = 0; m = 2; b = 1;
		} else {
			t = 2; m = 0; b = 1;
		}
	} else if (y[1] < y[2]) {
		if (y[0] < y[2]) {
			t = 1; m = 0; b = 2;
		} else {
			t = 1; m = 2; b = 0;
		}
	} else {
		t = 2; m = 1; b = 0;
	}
	o = (t << 4) | (m << 2) | b;
	if (!((y[t] ^ y[m]) & ~0xfu))
		o |= VTX_TIE_TOP;
	if (!((y[m] ^ y[b]) & ~0xfu))
		o |= VTX_TIE_BOTTOM;
	return o;
}

/* Single precision rounding of an exact double, also with x87 excess
 * precision (the vendor rounds every step to a float) */
static float to_f32(double x)
{
	volatile float f = (float)x;

	return f;
}

/* Texture coordinates rebased by trunc(min) once one reaches |u| >= 2 */
static void vtx_rebase(float u[3])
{
	double k;
	unsigned i;

	if (!((f32_bits(u[0]) | f32_bits(u[1]) | f32_bits(u[2])) & 0x40000000))
		return;
	k = trunc(fmin(u[0], fmin(u[1], u[2])));
	for (i = 0; i < 3; i++)
		u[i] = to_f32((double)u[i] - k);
}

unsigned tr_setup_vtx(const struct tr_setup_state *st,
		      const struct tr_setup_vertex v[3], uint32_t *out)
{
	uint32_t x[3], y[3], z[3], col[3], uu[3], vv[3], w[3];
	uint32_t mode = VTX_FULL, *o = out + 1;
	float u[3], tv[3];
	int32_t cross;
	unsigned i;

	for (i = 0; i < 3; i++) {
		x[i] = vtx_pos(v[i].x);
		y[i] = vtx_pos(v[i].y);
		z[i] = vtx_magic(v[i].z, 20);
		col[i] = st->flat ? v[st->provoking].argb : v[i].argb;
	}
	cross = (int32_t)((y[2] - y[1]) * (x[1] - x[0]) -
			  (x[2] - x[1]) * (y[1] - y[0]));
	if (!cross)
		return 0;

	/* the decision of the vendor's fn 0xB00D52A0 */
	for (i = 0; i < 3; i++) {
		const unsigned j = (i + 1) % 3;

		if (abs((int32_t)(x[j] - x[i])) > VTX_LIMIT << 4 ||
		    abs((int32_t)(y[j] - y[i])) > VTX_LIMIT << 4)
			return 0;
	}
	if (st->z && vtx_spread(z) > VTX_RANGE)
		return 0;

	if (st->tex) {
		uint32_t adj = 0;

		for (i = 0; i < 3; i++) {
			u[i] = v[i].u;
			tv[i] = v[i].v;
		}
		vtx_rebase(u);
		vtx_rebase(tv);
		if (st->perspective) {
			uint32_t mx = 0;

			for (i = 0; i < 3; i++)
				mx = MAX2_U(mx, f32_bits(v[i].rhw) & 0x7fffffff);
			adj = (0x3f800000 - mx) & 0xff800000;
		}
		for (i = 0; i < 3; i++) {
			float uu_ = u[i], vv_ = tv[i];

			if (st->perspective) {
				const float rhw = bits_f32(f32_bits(v[i].rhw) + adj);

				uu_ = to_f32((double)uu_ * rhw);
				vv_ = to_f32((double)vv_ * rhw);
				w[i] = vtx_magic(rhw, 15);
			}
			uu[i] = vtx_magic(vtx_exp_add(uu_, st->log2w), 4);
			vv[i] = vtx_magic(vtx_exp_add(vv_, st->log2h), 4);
		}
		if (vtx_spread(uu) + vtx_spread(vv) > VTX_RANGE)
			return 0;
	}

	mode |= (st->z ? VTX_Z : 0) | (st->color ? VTX_COLOR : 0) |
		(st->tex ? VTX_TEX | (st->perspective ? VTX_W : 0) : 0);
	out[0] = mode | vtx_order(y);
	for (i = 0; i < 3; i++) {
		if (st->z)
			*o++ = z[i];
		if (st->color)
			*o++ = col[i];
		if (st->tex) {
			*o++ = (vv[i] << 16) | (uu[i] & 0xffff);
			if (st->perspective)
				*o++ = w[i];
		}
		*o++ = (y[i] << 16) | (x[i] & 0xffff);
	}
	return (unsigned)(o - out);
}
