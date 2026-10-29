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
static uint32_t lod_word(const double g[4], unsigned levels)
{
	uint32_t m = 0, c, w;
	int k;

	for (k = 0; k < 4; k++) {
		uint32_t b = f32bits(fabsf((float)g[k])) & 0x7fffffff;

		if (b > m)
			m = b;
	}
	c = m - 0x41000000u;
	if (c & 0x80000000u)
		c = 0;
	else if ((c & 0xff800000u) > 0x3800000u)
		c = (c & 0x7fffff) | 0x3800000u;
	w = ((((c & 0xffc00000u) | 0x400000u) << 1) | (c & 0x7ff000)) << 4;
	if ((w & 0xf0000000u) > ((uint32_t)levels << 28))
		w = (w & 0x0fffffffu) | ((uint32_t)levels << 28);
	return w & 0xffff0000u;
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
			*a++ = lod_word(g, st->levels) |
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

static uint32_t mid_color(uint32_t a, uint32_t b)
{
	uint32_t r = 0;
	unsigned s;

	for (s = 0; s < 32; s += 8)
		r |= ((((a >> s) & 0xff) + ((b >> s) & 0xff) + 1) / 2) << s;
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
	m->argb = mid_color(a->argb, b->argb);
	m->spec = mid_color(a->spec, b->spec);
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

static bool needs_split(const struct tr_setup_state *st,
			const struct tr_setup_vertex v[3])
{
	return st->tex && extent(v) > TR_SETUP_MAX_TEX_EXTENT;
}

static unsigned pieces(const struct tr_setup_state *st,
		       const struct tr_setup_vertex v[3], unsigned depth)
{
	struct tr_setup_vertex n[2][3];

	if (!needs_split(st, v) || depth > 16)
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

	if (!needs_split(st, v) || depth > 16)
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

	if (!needs_split(st, v))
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

	if (extent(v) <= max_extent || depth > 16) {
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
