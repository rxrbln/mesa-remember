// SPDX-License-Identifier: MIT
/*
 * Triangles, lines and points of the DEC TGA / TGA2 classic DRI driver.
 * Copyright 2026 René Rebe <rene@exactco.de>  (render glue after trident)
 *
 * The engine interpolates colour and Z along horizontal spans only, so
 * the CPU sets up each triangle and walks its edges as the vendor GL
 * server does (func_1008e890 / func_1005f440, docs/tga/3D-NOTES.md):
 * plane gradients per triangle, one span per scan line at the pixel
 * centres (top-left rule), clipped to the scissor and the target.  With Z
 * planes the engine tests Z; otherwise the CPU tests it against a system
 * memory Z buffer and sends 16-pixel pass masks (vendor func_10065250).
 */
#include <math.h>

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "main/state.h"
#include "main/condrender.h"
#include "main/fbobject.h"
#include "main/image.h"

#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"

#include "tga_context.h"

static const GLenum reduced_prim[GL_POLYGON + 1] = {
	GL_POINTS, GL_LINES, GL_LINES, GL_LINES, GL_TRIANGLES, GL_TRIANGLES,
	GL_TRIANGLES, GL_TRIANGLES, GL_TRIANGLES, GL_TRIANGLES
};

/* 8.12 colour and 24.12 Z; start rounding 0x800 undithered, 0x400 with
 * the dither as the vendor's smooth lines (func_100d4670) */
#define TGA_COLOR_ONE		4096.0
#define TGA_COLOR_MAX		0xfffff
#define TGA_COLOR_BIAS		(tmesa->dither ? 0x400 : 0x800)
#define TGA_Z_ONE		4096.0
#define TGA_Z_MAX		((int64_t)0xffffff << 12)
#define TGA_FIX_ONE		4294967296.0	/* 32.32 edge positions */

/* Flat colour register value of a 0xAARRGGBB vertex colour: 24-bit, or
 * 3/3/2 in every byte at 8 bpp */
static inline uint32_t tga_fg(const tgaContextPtr tmesa, GLuint c)
{
	if (!tmesa->dither)
		return c & 0x00ffffff;
	return (((c >> 16) & 0xe0) | ((c >> 11) & 0x1c) | ((c >> 6) & 0x03)) *
	       0x01010101;
}

/* lrint is one fistp in the current rounding mode, a (int) cast reloads
 * the x87 control word twice (slow on CPUs without SSE) */
static inline int tga_ifloor(double d)
{
	int i = (int)lrint(d);
	return i - (d < i);
}

static inline int tga_iceil(double d)
{
	int i = (int)lrint(d);
	return i + (d > i);
}

static inline int64_t tga_clamp64(int64_t v, int64_t lo, int64_t hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

/* Start of a span whose n values stay inside [0, max] (the engine does not
 * saturate as far as known): shift a span that leaves the range back */
struct tga_plane {
	int64_t base;		/* value at pixel (0, 0), fixed point */
	int64_t dx, dy;		/* per pixel, per scan line */
};

/* tga_span_start for values known to stay within 2^30 */
static inline int32_t tga_span_start32(int32_t s, int32_t d, unsigned n,
				       int32_t max)
{
	int32_t e;

	s = CLAMP(s, 0, max);
	e = s + d * (int32_t)(n - 1);
	if (e > max)
		s -= e - max;
	else if (e < 0)
		s -= e;
	return CLAMP(s, 0, max);
}

/* every value of the plane in the w x h pixels from x0, y0 below 2^30 */
static inline GLboolean tga_plane_fits(const struct tga_plane *pl, int x0,
				       int y0, int w, int h)
{
	const int64_t v = pl->base + pl->dx * x0 + pl->dy * y0;

	return llabs(v) + llabs(pl->dx) * w + llabs(pl->dy) * h < (1 << 30);
}

static inline int64_t tga_span_start(int64_t s, int64_t d, unsigned n,
				     int64_t max)
{
	int64_t e;

	s = tga_clamp64(s, 0, max);
	e = s + d * (int64_t)(n - 1);
	if (e > max)
		s -= e - max;
	else if (e < 0)
		s -= e;
	return tga_clamp64(s, 0, max);
}

/* ================================================================
 * Packets
 */

/* A primitive packet of up to ndw dwords after the state it needs */
static uint32_t *tga_begin_prim(tgaContextPtr tmesa, GLboolean smooth,
				unsigned type, unsigned ndw)
{
	/* the dither is part of the interpolating modes (0x2e, 0x3e) */
	const GLuint mode = tmesa->mode | (smooth ? TGA_MODE_CINTER |
		(tmesa->dither ? TGA_MODE_DITHER : 0) : 0);
	uint32_t *pkt;

	if (!tmesa->draw_rb || !tmesa->draw_rb->bo)
		return NULL;
	if (tmesa->state_mode != mode) {
		tmesa->state_mode = mode;
		tmesa->dirty |= TGA_UPLOAD_STATE;
	}
	pkt = tgaPrimPacket(tmesa, type, ndw);
	if (pkt && tmesa->draw_rb->base.Base.Name == 0 &&
	    tmesa->glCtx.DrawBuffer->_ColorDrawBufferIndexes[0] == BUFFER_FRONT_LEFT)
		tmesa->front_buffer_dirty = GL_TRUE;
	return pkt;
}

/* Spans of one setup, split over packets of at most 0xffff dwords */
struct tga_spans {
	tgaContextPtr tmesa;
	struct drm_tga_pkt_spans hdr;
	GLboolean smooth;
	uint32_t *pkt, *p, *end;
	unsigned count;
};

#define TGA_SPANS_HDR	(sizeof(struct drm_tga_pkt_spans) / 4)

static void tga_spans_finish(struct tga_spans *sp)
{
	if (!sp->pkt)
		return;
	if (sp->count) {
		sp->hdr.count = sp->count;
		memcpy(sp->pkt, &sp->hdr, sizeof(sp->hdr));
		tga_cmdbuf_shrink(&sp->tmesa->cmdbuf, sp->pkt, sp->p - sp->pkt);
	} else {
		tga_cmdbuf_shrink(&sp->tmesa->cmdbuf, sp->pkt, 0);
		sp->tmesa->cmdbuf.used--;
	}
	sp->pkt = NULL;
}

static GLboolean tga_spans_room(struct tga_spans *sp, unsigned ndw,
				unsigned want)
{
	if (sp->pkt && sp->p + ndw <= sp->end)
		return GL_TRUE;
	tga_spans_finish(sp);
	want = MIN2(MAX2(want, ndw) + TGA_SPANS_HDR, TGA_PKT_MAX_DWORDS);
	sp->pkt = tga_begin_prim(sp->tmesa, sp->smooth, TGA_PKT_SPANS, want);
	if (!sp->pkt)
		return GL_FALSE;
	sp->p = sp->pkt + TGA_SPANS_HDR;
	sp->end = sp->pkt + want;
	sp->count = 0;
	return GL_TRUE;
}

/* ================================================================
 * Setup
 */


/* a(x, y) through the three vertices, sampled at the pixel centres */
static void tga_plane_setup(struct tga_plane *pl, const double x[3],
			    const double y[3], const double a[3], double inv_d,
			    double scale)
{
	const double da1 = a[1] - a[0], da2 = a[2] - a[0];
	const double dadx = (da1 * (y[2] - y[0]) - da2 * (y[1] - y[0])) * inv_d;
	const double dady = (da2 * (x[1] - x[0]) - da1 * (x[2] - x[0])) * inv_d;
	const double base = a[0] + dadx * (0.5 - x[0]) + dady * (0.5 - y[0]);

	pl->base = llrint(base * scale);
	pl->dx = llrint(dadx * scale);
	pl->dy = llrint(dady * scale);
}

/* pass bits of a span: one per pixel, from the span's first pixel */
#define TGA_PASS_WORDS		(TGA_MAX_COORD / 32 + 2)

/* zv: the stored Z, zb's own or the clear value of an older generation */
#define TGA_ZLOOP(test)							\
	for (k = 0; k < n; k++, z8 += dz8) {				\
		const uint32_t z = z8 >> 8, zb = zrow[k];		\
		const uint32_t zv = !tag ? zb & 0xffffff :		\
			(zb & 0xff000000) == tag ? zb & 0xffffff : zclear;\
									\
		if (in && !((in[k >> 5] >> (k & 31)) & 1))		\
			continue;					\
		if (!(test))						\
			continue;					\
		bits[k >> 5] |= 1u << (k & 31);				\
		if (!npass++)						\
			lo = k;						\
		hi = k;							\
		if (write)						\
			zrow[k] = (tag ? tag : zb & 0xff000000) | z;	\
	}

/*
 * CPU Z test of one span against the system memory Z buffer, Z in 24.8
 * (below an LSB per 256 pixels from the 24.12 plane), one loop per depth
 * function.  Trims the span to its first and last passing pixel: returns
 * the pixels left (0 when none passes) and in *first the bit of the new
 * start.
 */
static inline __attribute__((always_inline)) unsigned
tga_cpu_z(tgaContextPtr tmesa, int *px, int y, unsigned n,
			  uint32_t z8, uint32_t dz8, const uint32_t *in,
			  uint32_t *bits, unsigned *first, unsigned *pass)
{
	unsigned npass = 0;
	uint32_t *zrow = tmesa->zmap + (size_t)y * tmesa->zpitch + *px;
	const GLboolean write = tmesa->depth_write;
	const uint32_t tag = tmesa->depth_rb->zgen << 24;
	const uint32_t zclear = tmesa->depth_rb->zclear;
	const unsigned words = n / 32 + 1;
	unsigned k, lo = 0, hi = 0;

	memset(bits, 0, (words + 1) * 4);
	switch (tmesa->zfunc) {
	case GL_LESS:		TGA_ZLOOP(z < zv); break;
	case GL_LEQUAL:		TGA_ZLOOP(z <= zv); break;
	case GL_EQUAL:		TGA_ZLOOP(z == zv); break;
	case GL_GREATER:	TGA_ZLOOP(z > zv); break;
	case GL_GEQUAL:		TGA_ZLOOP(z >= zv); break;
	case GL_NOTEQUAL:	TGA_ZLOOP(z != zv); break;
	case GL_ALWAYS:		TGA_ZLOOP(1); break;
	default:		return 0;
	}

	*pass = npass;
	if (!npass)
		return 0;
	*px += lo;
	*first = lo;
	return hi - lo + 1;
}

/* len (<= 16) pass bits from bit off */
static inline uint32_t tga_bits(const uint32_t *bits, unsigned off, unsigned len)
{
	const uint64_t v = ((uint64_t)bits[(off >> 5) + 1] << 32) | bits[off >> 5];

	return (uint32_t)(v >> (off & 31)) & ((1u << len) - 1);
}

/* Pass bits into the chunk masks: the first chunk ((n - 1) & 15) + 1
 * pixels, every later one 16, two 16-bit masks per word */
static unsigned tga_pack_masks(uint32_t *w, const uint32_t *bits,
			       unsigned first, unsigned n)
{
	unsigned chunk = ((n - 1) & 15) + 1, k = 0, c = 0;

	while (k < n) {
		const uint32_t m = tga_bits(bits, first + k, chunk);

		if (c & 1)
			w[c / 2] |= m << 16;
		else
			w[c / 2] = m;
		c++;
		k += chunk;
		chunk = 16;
	}
	return (c + 1) / 2;
}

static void tga_draw_triangle(tgaContextPtr tmesa, tgaVertex *v0,
			      tgaVertex *v1, tgaVertex *v2)
{
	const tgaVertex *v[3] = { v0, v1, v2 }, *t;
	const GLuint pv = v2->v.color;
	const GLboolean cpu_z = tmesa->depth_test && !tmesa->hw_z;
	struct tga_plane pr = { 0 }, pg = { 0 }, pb = { 0 }, pz = { 0 };
	struct tga_spans sp;
	double x[3], y[3], a[3], d, area, ymid, yc;
	double long_dxdy, top_dxdy = 0, bot_dxdy = 0;
	int64_t xl_f, xs_f, dl_f, ds_f, zrow, rrow, grow, brow;
	int32_t r32 = 0, g32 = 0, b32 = 0;
	uint32_t dz8;
	int bx0, bw;
	GLboolean c32;
	int iymid;
	GLboolean smooth, long_left;
	int iy, iy0, iy1, i;
	uint32_t bits[TGA_PASS_WORDS];
	unsigned first = 0, npass;
	GLboolean full;

	area = (v1->v.x - v0->v.x) * (v2->v.y - v0->v.y) -
	       (v2->v.x - v0->v.x) * (v1->v.y - v0->v.y);
	if ((area < 0 && tmesa->cull_neg_area) ||
	    (area > 0 && tmesa->cull_pos_area) || area == 0)
		return;

	/* top to bottom */
	if (v[0]->v.y > v[1]->v.y) { t = v[0]; v[0] = v[1]; v[1] = t; }
	if (v[1]->v.y > v[2]->v.y) { t = v[1]; v[1] = v[2]; v[2] = t; }
	if (v[0]->v.y > v[1]->v.y) { t = v[0]; v[0] = v[1]; v[1] = t; }
	for (i = 0; i < 3; i++) {
		x[i] = v[i]->v.x;
		y[i] = v[i]->v.y;
	}

	iy0 = MAX2(tga_iceil(y[0] - 0.5), tmesa->clip_y0);
	iy1 = MIN2(tga_iceil(y[2] - 0.5), tmesa->clip_y1);
	if (iy0 >= iy1)
		return;

	d = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
	if (d == 0)
		return;
	long_left = d > 0;
	long_dxdy = (x[2] - x[0]) / (y[2] - y[0]);
	if (y[1] > y[0])
		top_dxdy = (x[1] - x[0]) / (y[1] - y[0]);
	if (y[2] > y[1])
		bot_dxdy = (x[2] - x[1]) / (y[2] - y[1]);
	ymid = y[1];
	d = 1.0 / d;

	smooth = !tmesa->flat && (v0->v.color != v1->v.color ||
				  v0->v.color != v2->v.color);
	memset(&sp, 0, sizeof(sp));
	sp.tmesa = tmesa;
	sp.smooth = smooth;
	if (smooth) {
		for (i = 0; i < 3; i++)
			a[i] = (v[i]->v.color >> 16) & 0xff;
		tga_plane_setup(&pr, x, y, a, d, TGA_COLOR_ONE);
		for (i = 0; i < 3; i++)
			a[i] = (v[i]->v.color >> 8) & 0xff;
		tga_plane_setup(&pg, x, y, a, d, TGA_COLOR_ONE);
		for (i = 0; i < 3; i++)
			a[i] = v[i]->v.color & 0xff;
		tga_plane_setup(&pb, x, y, a, d, TGA_COLOR_ONE);
		pr.base += TGA_COLOR_BIAS;
		pg.base += TGA_COLOR_BIAS;
		pb.base += TGA_COLOR_BIAS;
		sp.hdr.flags |= TGA_SPANS_SMOOTH;
		sp.hdr.drdx = pr.dx;
		sp.hdr.dgdx = pg.dx;
		sp.hdr.dbdx = pb.dx;
	} else {
		sp.hdr.flags |= TGA_SPANS_FG;
		sp.hdr.fg = tga_fg(tmesa, pv);
	}
	if (tmesa->depth_test) {
		for (i = 0; i < 3; i++)
			a[i] = v[i]->v.z;
		tga_plane_setup(&pz, x, y, a, d, TGA_Z_ONE);
		if (cpu_z) {
			sp.hdr.flags |= TGA_SPANS_MASK;
		} else {
			sp.hdr.flags |= TGA_SPANS_Z;
			sp.hdr.dzdx_lo = (uint32_t)pz.dx;
			sp.hdr.dzdx_hi = (uint32_t)(pz.dx >> 32) & 0xf;
		}
	}

	/* edges in 32.32 fixed point from the first scan line centre, stepped
	 * per line as the vendor walks them; plane values per row by adding */
	iymid = tga_iceil(ymid - 0.5);
	yc = iy0 + 0.5;
	xl_f = llrint((x[0] + (yc - y[0]) * long_dxdy) * TGA_FIX_ONE);
	dl_f = llrint(long_dxdy * TGA_FIX_ONE);
	if (iy0 < iymid) {
		xs_f = llrint((x[0] + (yc - y[0]) * top_dxdy) * TGA_FIX_ONE);
		ds_f = llrint(top_dxdy * TGA_FIX_ONE);
	} else {
		xs_f = llrint((x[1] + (yc - ymid) * bot_dxdy) * TGA_FIX_ONE);
		ds_f = llrint(bot_dxdy * TGA_FIX_ONE);
	}
	zrow = pz.base + pz.dy * iy0;
	rrow = pr.base + pr.dy * iy0;
	grow = pg.base + pg.dy * iy0;
	brow = pb.base + pb.dy * iy0;
	dz8 = (uint32_t)(int32_t)(pz.dx >> 4);

	/* colours in 32 bits from the bounding box's left edge when every
	 * value in the box fits (the same integers as the 64 bit planes) */
	bx0 = tga_ifloor(MIN3(x[0], x[1], x[2]));
	bw = tga_iceil(MAX3(x[0], x[1], x[2])) - bx0 + 1;
	c32 = smooth && tga_plane_fits(&pr, bx0, iy0, bw, iy1 - iy0 + 1) &&
	      tga_plane_fits(&pg, bx0, iy0, bw, iy1 - iy0 + 1) &&
	      tga_plane_fits(&pb, bx0, iy0, bw, iy1 - iy0 + 1);
	if (c32) {
		r32 = (int32_t)(rrow + pr.dx * bx0);
		g32 = (int32_t)(grow + pg.dx * bx0);
		b32 = (int32_t)(brow + pb.dx * bx0);
	}

	for (iy = iy0; iy < iy1; iy++, xl_f += dl_f, xs_f += ds_f,
	     zrow += pz.dy, r32 += (int32_t)pr.dy, g32 += (int32_t)pg.dy,
	     b32 += (int32_t)pb.dy) {
		int ix0, ix1;
		unsigned n, ndw;
		uint32_t *w;

		if (iy == iymid && iy != iy0) {
			xs_f = llrint((x[1] + (iy + 0.5 - ymid) * bot_dxdy) * TGA_FIX_ONE);
			ds_f = llrint(bot_dxdy * TGA_FIX_ONE);
		}
		/* ceil(x - 0.5): the first pixel centre at or right of the edge */
		ix0 = (int)(((long_left ? xl_f : xs_f) + 0x7fffffff) >> 32);
		ix1 = (int)(((long_left ? xs_f : xl_f) + 0x7fffffff) >> 32);

		ix0 = MAX2(ix0, tmesa->clip_x0);
		ix1 = MIN2(ix1, tmesa->clip_x1);
		if (ix0 >= ix1)
			continue;
		n = ix1 - ix0;

		full = GL_FALSE;
		if (cpu_z) {
			const unsigned n_in = n;

			n = tga_cpu_z(tmesa, &ix0, iy, n,
				      (uint32_t)((zrow + pz.dx * ix0) >> 4), dz8,
				      NULL, bits, &first, &npass);
			if (tmesa->stats) {
				tmesa->stat_pix_in += n_in;
				tmesa->stat_pix_pass += n ? npass : 0;
				tmesa->stat_full += n && npass == n_in;
			}
			if (!n)
				continue;
			/* every pixel between the first and last passing one */
			full = npass == n && tmesa->screen->full_spans;
		}

		ndw = 2 + (smooth ? 3 : 0) + (sp.hdr.flags & TGA_SPANS_Z ? 1 : 0) +
		      (cpu_z && !full ? (DIV_ROUND_UP(n, 16) + 1) / 2 : 0);
		if (!tga_spans_room(&sp, ndw, (iy1 - iy) * ndw))
			return;
		w = sp.p;
		*w++ = TGA_XY(ix0, iy);
		if (sp.hdr.flags & TGA_SPANS_Z) {
			const int64_t z = tga_span_start(zrow + pz.dx * ix0,
							 pz.dx, n, TGA_Z_MAX);

			*w++ = n | (uint32_t)((z >> 32) & 0xf) << 16;
			*w++ = (uint32_t)z;
		} else {
			*w++ = n | (full ? TGA_SPAN_FULL : 0);
		}
		if (c32) {
			const int32_t o = ix0 - bx0;

			*w++ = tga_span_start32(r32 + (int32_t)pr.dx * o,
						(int32_t)pr.dx, n, TGA_COLOR_MAX);
			*w++ = tga_span_start32(g32 + (int32_t)pg.dx * o,
						(int32_t)pg.dx, n, TGA_COLOR_MAX);
			*w++ = tga_span_start32(b32 + (int32_t)pb.dx * o,
						(int32_t)pb.dx, n, TGA_COLOR_MAX);
		} else if (smooth) {
			const int64_t ry = rrow + pr.dy * (iy - iy0);
			const int64_t gy = grow + pg.dy * (iy - iy0);
			const int64_t by = brow + pb.dy * (iy - iy0);

			*w++ = tga_span_start(ry + pr.dx * ix0, pr.dx, n,
					      TGA_COLOR_MAX);
			*w++ = tga_span_start(gy + pg.dx * ix0, pg.dx, n,
					      TGA_COLOR_MAX);
			*w++ = tga_span_start(by + pb.dx * ix0, pb.dx, n,
					      TGA_COLOR_MAX);
		}
		if (cpu_z && !full)
			w += tga_pack_masks(w, bits, first, n);
		sp.p = w;
		sp.count++;
		tmesa->stat_spans++;
	}
	tmesa->stat_tris++;
	tga_spans_finish(&sp);
}

static inline void tga_draw_quad(tgaContextPtr tmesa, tgaVertex *v0,
				 tgaVertex *v1, tgaVertex *v2, tgaVertex *v3)
{
	tga_draw_triangle(tmesa, v0, v1, v3);
	tga_draw_triangle(tmesa, v1, v2, v3);
}

/* ================================================================
 * Lines and points
 */

static void tga_fallback_line(tgaContextPtr tmesa, tgaVertexPtr v0,
			      tgaVertexPtr v1);
static void tga_fallback_point(tgaContextPtr tmesa, tgaVertexPtr v0);

/* The kernel's bound: the last pixel drawn and the Bresenham minor extent */
static GLboolean tga_line_inside(const tgaContextPtr tmesa, int x, int y,
				 int dx, int dy)
{
	const unsigned adx = abs(dx), ady = abs(dy);
	const unsigned len = MAX2(adx, ady), minor = MIN2(adx, ady);
	const int me = ((len - 1) * minor + len - 1) / len;
	int xe, ye;

	if (adx >= ady) {
		xe = x + (dx < 0 ? -(int)(len - 1) : (int)(len - 1));
		ye = y + (dy < 0 ? -me : me);
	} else {
		ye = y + (dy < 0 ? -(int)(len - 1) : (int)(len - 1));
		xe = x + (dx < 0 ? -me : me);
	}
	return x >= tmesa->clip_x0 && x < tmesa->clip_x1 &&
	       y >= tmesa->clip_y0 && y < tmesa->clip_y1 &&
	       xe >= tmesa->clip_x0 && xe < tmesa->clip_x1 &&
	       ye >= tmesa->clip_y0 && ye < tmesa->clip_y1;
}

/* Bresenham from the start pixel, the end pixel not drawn; the values
 * step once per major axis pixel */
static void tga_draw_line(tgaContextPtr tmesa, tgaVertexPtr v0, tgaVertexPtr v1)
{
	struct gl_context *ctx = &tmesa->glCtx;
	const int x = tga_ifloor(v0->v.x), y = tga_ifloor(v0->v.y);
	const int dx = tga_ifloor(v1->v.x) - x, dy = tga_ifloor(v1->v.y) - y;
	const GLboolean smooth = !tmesa->flat && v0->v.color != v1->v.color;
	const GLboolean z = tmesa->depth_test;
	const unsigned hdr = sizeof(struct drm_tga_pkt_lines) / 4;
	struct drm_tga_pkt_lines p;
	unsigned len, ndw;
	uint32_t *w, *pkt;

	if (!dx && !dy)
		return;
	if (ctx->Line.Width != 1.0f || (z && !tmesa->hw_z) ||
	    abs(dx) >= TGA_MAX_COORD || abs(dy) >= TGA_MAX_COORD ||
	    !tga_line_inside(tmesa, x, y, dx, dy)) {
		tga_fallback_line(tmesa, v0, v1);
		return;
	}
	len = MAX2(abs(dx), abs(dy));
	ndw = 2 + (z ? 4 : 0) + (smooth ? 6 : 0);

	pkt = tga_begin_prim(tmesa, smooth, TGA_PKT_LINES, hdr + ndw);
	if (!pkt)
		return;
	memset(&p, 0, sizeof(p));
	p.count = 1;
	if (z)
		p.flags |= TGA_LINES_Z;
	if (smooth) {
		p.flags |= TGA_LINES_SMOOTH;
	} else {
		p.flags |= TGA_LINES_FG;
		p.fg = tga_fg(tmesa, v1->v.color);
	}
	memcpy(pkt, &p, sizeof(p));
	w = pkt + hdr;
	*w++ = TGA_XY(x, y);
	*w++ = ((uint32_t)dy << 16) | (dx & 0xffff);
	if (z) {
		const int64_t z0 = tga_clamp64(llrint(v0->v.z * TGA_Z_ONE), 0,
					       TGA_Z_MAX);
		const int64_t dz = llrint((v1->v.z - v0->v.z) * TGA_Z_ONE / len);

		*w++ = (uint32_t)z0;
		*w++ = (uint32_t)(z0 >> 32) & 0xf;
		*w++ = (uint32_t)dz;
		*w++ = (uint32_t)(dz >> 32) & 0xf;
	}
	if (smooth) {
		const GLuint c0 = v0->v.color, c1 = v1->v.color;
		int s;

		for (s = 16; s >= 0; s -= 8)
			*w++ = (((c0 >> s) & 0xff) << 12) + TGA_COLOR_BIAS;
		for (s = 16; s >= 0; s -= 8)
			*w++ = (uint32_t)lround(((double)((c1 >> s) & 0xff) -
						 ((c0 >> s) & 0xff)) *
						TGA_COLOR_ONE / len);
	}
}

/* Square points as spans of the point's flat colour */
static void tga_draw_point(tgaContextPtr tmesa, tgaVertexPtr v0)
{
	struct gl_context *ctx = &tmesa->glCtx;
	const int size = MAX2(1, (int)lroundf(ctx->Point.Size));
	const int x0 = tga_ifloor(v0->v.x - size * 0.5 + 0.5);
	const int y0 = tga_ifloor(v0->v.y - size * 0.5 + 0.5);
	const GLboolean cpu_z = tmesa->depth_test && !tmesa->hw_z;
	int ix0 = MAX2(x0, tmesa->clip_x0), ix1 = MIN2(x0 + size, tmesa->clip_x1);
	int iy0 = MAX2(y0, tmesa->clip_y0), iy1 = MIN2(y0 + size, tmesa->clip_y1);
	const int64_t z = tga_clamp64(llrint(v0->v.z * TGA_Z_ONE), 0, TGA_Z_MAX);
	struct tga_spans sp;
	uint32_t bits[TGA_PASS_WORDS];
	unsigned first = 0, npass;
	int iy;

	if (size > TGA_MAX_COORD) {
		tga_fallback_point(tmesa, v0);
		return;
	}
	if (ix0 >= ix1 || iy0 >= iy1)
		return;

	memset(&sp, 0, sizeof(sp));
	sp.tmesa = tmesa;
	sp.hdr.flags = TGA_SPANS_FG;
	sp.hdr.fg = tga_fg(tmesa, v0->v.color);
	if (tmesa->depth_test)
		sp.hdr.flags |= cpu_z ? TGA_SPANS_MASK : TGA_SPANS_Z;

	for (iy = iy0; iy < iy1; iy++) {
		int x = ix0;
		unsigned n = ix1 - ix0, ndw;
		uint32_t *w;

		if (cpu_z) {
			n = tga_cpu_z(tmesa, &x, iy, n, (uint32_t)(z >> 4), 0, NULL,
				      bits, &first, &npass);
			if (!n)
				continue;
		}
		ndw = 2 + (cpu_z ? (DIV_ROUND_UP(n, 16) + 1) / 2 :
			   tmesa->depth_test ? 1 : 0);
		if (!tga_spans_room(&sp, ndw, (iy1 - iy) * ndw))
			return;
		w = sp.p;
		*w++ = TGA_XY(x, iy);
		if (sp.hdr.flags & TGA_SPANS_Z) {
			*w++ = n | (uint32_t)((z >> 32) & 0xf) << 16;
			*w++ = (uint32_t)z;
		} else {
			*w++ = n;
		}
		if (cpu_z)
			w += tga_pack_masks(w, bits, first, n);
		sp.p = w;
		sp.count++;
	}
	tga_spans_finish(&sp);
}

/*
 * glBitmap as masked flat spans (the vendor draws bitmaps with stipple
 * row masks): one span per row from its first to its last set pixel, the
 * CPU Z test at the raster position depth limited to the set pixels
 */
void tgaBitmap(struct gl_context *ctx, GLint px, GLint py, GLsizei width,
	       GLsizei height, const struct gl_pixelstore_attrib *unpack,
	       const GLubyte *bitmap)
{
	tgaContextPtr tmesa = TGA_CONTEXT(ctx);
	const struct gl_framebuffer *fb = ctx->DrawBuffer;
	uint32_t in[TGA_PASS_WORDS], bits[TGA_PASS_WORDS];
	struct tga_spans sp;
	GLboolean cpu_z;
	int64_t z;
	GLubyte c[4];
	int row;

	tgaPrepareRender(tmesa);
	if (tmesa->NewGLState)
		tgaDDValidateState(ctx);
	if (tmesa->Fallback || ctx->RenderMode != GL_RENDER ||
	    unpack->BufferObj || !_mesa_is_winsys_fbo(fb) ||
	    (tmesa->depth_test && tmesa->hw_z) ||
	    !_mesa_check_conditional_render(ctx)) {
		_swrast_Bitmap(ctx, px, py, width, height, unpack, bitmap);
		return;
	}

	cpu_z = tmesa->depth_test && tmesa->depth_rb && tmesa->depth_rb->bo;
	if (cpu_z) {
		tmesa->zmap = tga_bo_map(tmesa->depth_rb->bo);
		tmesa->zpitch = tmesa->depth_rb->pitch / 4;
		if (!tmesa->zmap)
			cpu_z = GL_FALSE;
	}
	z = tga_clamp64(llrint(ctx->Current.RasterPos[2] * TGA_Z_ONE), 0,
			TGA_Z_MAX);
	UNCLAMPED_FLOAT_TO_UBYTE(c[0], ctx->Current.RasterColor[0]);
	UNCLAMPED_FLOAT_TO_UBYTE(c[1], ctx->Current.RasterColor[1]);
	UNCLAMPED_FLOAT_TO_UBYTE(c[2], ctx->Current.RasterColor[2]);
	UNCLAMPED_FLOAT_TO_UBYTE(c[3], ctx->Current.RasterColor[3]);

	memset(&sp, 0, sizeof(sp));
	sp.tmesa = tmesa;
	sp.hdr.flags = TGA_SPANS_FG | TGA_SPANS_MASK;
	sp.hdr.fg = tga_fg(tmesa, (GLuint)c[3] << 24 | c[0] << 16 | c[1] << 8 |
			   c[2]);

	for (row = 0; row < height; row++) {
		/* window rows are stored top to bottom */
		const int iy = (int)fb->Height - 1 - (py + row);
		const int x0 = MAX2(px, tmesa->clip_x0);
		const int x1 = MIN2(px + width, tmesa->clip_x1);
		const GLubyte *src;
		unsigned n, first = 0, ndw, k, lo, hi, words, npass;
		int x = x0, col;
		uint32_t *w;

		if (iy < tmesa->clip_y0 || iy >= tmesa->clip_y1 || x0 >= x1)
			continue;
		src = _mesa_image_address2d(unpack, bitmap, width, height,
					    GL_COLOR_INDEX, GL_BITMAP, row, 0);
		n = x1 - x0;
		words = n / 32 + 1;
		memset(in, 0, (words + 1) * 4);
		for (k = 0, col = x0 - px; k < n; k++, col++) {
			const unsigned b = (unpack->SkipPixels & 7) + col;
			const GLubyte m = unpack->LsbFirst ? 1u << (b & 7) :
							     128u >> (b & 7);

			if (src[b >> 3] & m)
				in[k >> 5] |= 1u << (k & 31);
		}

		if (cpu_z) {
			n = tga_cpu_z(tmesa, &x, iy, n, (uint32_t)(z >> 4), 0, in,
				      bits, &first, &npass);
			if (!n)
				continue;
		} else {
			for (lo = 0; lo < words && !in[lo]; lo++)
				;
			if (lo == words)
				continue;
			for (hi = words - 1; !in[hi]; hi--)
				;
			lo = lo * 32 + __builtin_ctz(in[lo]);
			hi = hi * 32 + 31 - __builtin_clz(in[hi]);
			memcpy(bits, in, (words + 1) * 4);
			first = lo;
			x += lo;
			n = hi - lo + 1;
		}
		ndw = 2 + (DIV_ROUND_UP(n, 16) + 1) / 2;
		if (!tga_spans_room(&sp, ndw, (height - row) * ndw))
			break;
		w = sp.p;
		*w++ = TGA_XY(x, iy);
		*w++ = n;
		w += tga_pack_masks(w, bits, first, n);
		sp.p = w;
		sp.count++;
	}
	tga_spans_finish(&sp);
}

/***********************************************************************
 *          Macros for t_dd_tritmp.h to draw basic primitives          *
 ***********************************************************************/

#define TRI(a, b, c)						\
do {								\
	if (DO_FALLBACK)					\
		tmesa->draw_tri(tmesa, a, b, c);		\
	else							\
		tga_draw_triangle(tmesa, a, b, c);		\
} while (0)

#define QUAD(a, b, c, d)					\
do {								\
	if (DO_FALLBACK) {					\
		tmesa->draw_tri(tmesa, a, b, d);		\
		tmesa->draw_tri(tmesa, b, c, d);		\
	} else							\
		tga_draw_quad(tmesa, a, b, c, d);		\
} while (0)

#define LINE(v0, v1)						\
do {								\
	if (DO_FALLBACK)					\
		tmesa->draw_line(tmesa, v0, v1);		\
	else							\
		tga_draw_line(tmesa, v0, v1);			\
} while (0)

#define POINT(v0)						\
do {								\
	if (DO_FALLBACK)					\
		tmesa->draw_point(tmesa, v0);			\
	else							\
		tga_draw_point(tmesa, v0);			\
} while (0)

/***********************************************************************
 *              Build render functions from dd templates               *
 ***********************************************************************/

#define TGA_OFFSET_BIT		0x01
#define TGA_TWOSIDE_BIT		0x02
#define TGA_UNFILLED_BIT	0x04
#define TGA_FALLBACK_BIT	0x08
#define TGA_MAX_TRIFUNC		0x10

static struct {
	tnl_points_func		points;
	tnl_line_func		line;
	tnl_triangle_func	triangle;
	tnl_quad_func		quad;
} rast_tab[TGA_MAX_TRIFUNC];

#define DO_FALLBACK (IND & TGA_FALLBACK_BIT)
#define DO_OFFSET   (IND & TGA_OFFSET_BIT)
#define DO_UNFILLED (IND & TGA_UNFILLED_BIT)
#define DO_TWOSIDE  (IND & TGA_TWOSIDE_BIT)
#define DO_FLAT      0
#define DO_TRI       1
#define DO_QUAD      1
#define DO_LINE      1
#define DO_POINTS    1
#define DO_FULL_QUAD 1

#define HAVE_SPEC         0
#define HAVE_BACK_COLORS  0
#define HAVE_HW_FLATSHADE 1
#define VERTEX            tgaVertex
#define TAB               rast_tab

/* z is in depth buffer units */
#define DEPTH_SCALE 1.0
#define UNFILLED_TRI unfilled_tri
#define UNFILLED_QUAD unfilled_quad
#define VERT_X(_v) _v->v.x
#define VERT_Y(_v) _v->v.y
#define VERT_Z(_v) _v->v.z
#define AREA_IS_CCW(a) ((a) > 0)
#define GET_VERTEX(e) (tmesa->verts + ((e) * tmesa->vertex_size * sizeof(int)))

#define VERT_SET_RGBA(v, c)					\
do {								\
	GLubyte _r, _g, _b, _a;					\
	UNCLAMPED_FLOAT_TO_UBYTE(_r, (c)[0]);			\
	UNCLAMPED_FLOAT_TO_UBYTE(_g, (c)[1]);			\
	UNCLAMPED_FLOAT_TO_UBYTE(_b, (c)[2]);			\
	UNCLAMPED_FLOAT_TO_UBYTE(_a, (c)[3]);			\
	v->ui[4] = ((GLuint)_a << 24) | ((GLuint)_r << 16) |	\
		   ((GLuint)_g << 8) | _b;			\
} while (0)

#define VERT_COPY_RGBA(v0, v1) v0->ui[4] = v1->ui[4]
#define VERT_SAVE_RGBA(idx)    color[idx] = v[idx]->ui[4]
#define VERT_RESTORE_RGBA(idx) v[idx]->ui[4] = color[idx]

#define LOCAL_VARS(n)						\
	tgaContextPtr tmesa = TGA_CONTEXT(ctx);			\
	GLuint color[n] = { 0 };				\
	(void)color;

/***********************************************************************
 *                Helpers for rendering unfilled primitives            *
 ***********************************************************************/

#define RASTERIZE(x) if (tmesa->reduced_primitive != reduced_prim[x]) \
			tgaRasterPrimitive(ctx, reduced_prim[x])
#define RENDER_PRIMITIVE tmesa->render_primitive
#define TAG(x) x
#define IND TGA_FALLBACK_BIT
static void tgaRasterPrimitive(struct gl_context *ctx, GLenum rprim);
#include "tnl_dd/t_dd_unfilled.h"
#undef IND

/***********************************************************************
 *                      Generate GL render functions                   *
 ***********************************************************************/

#define IND (0)
#define TAG(x) x
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TGA_OFFSET_BIT)
#define TAG(x) x##_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TGA_TWOSIDE_BIT)
#define TAG(x) x##_twoside
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TGA_TWOSIDE_BIT|TGA_OFFSET_BIT)
#define TAG(x) x##_twoside_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TGA_UNFILLED_BIT)
#define TAG(x) x##_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TGA_OFFSET_BIT|TGA_UNFILLED_BIT)
#define TAG(x) x##_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TGA_TWOSIDE_BIT|TGA_UNFILLED_BIT)
#define TAG(x) x##_twoside_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TGA_TWOSIDE_BIT|TGA_OFFSET_BIT|TGA_UNFILLED_BIT)
#define TAG(x) x##_twoside_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TGA_FALLBACK_BIT)
#define TAG(x) x##_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TGA_OFFSET_BIT|TGA_FALLBACK_BIT)
#define TAG(x) x##_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TGA_TWOSIDE_BIT|TGA_FALLBACK_BIT)
#define TAG(x) x##_twoside_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TGA_TWOSIDE_BIT|TGA_OFFSET_BIT|TGA_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TGA_UNFILLED_BIT|TGA_FALLBACK_BIT)
#define TAG(x) x##_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TGA_OFFSET_BIT|TGA_UNFILLED_BIT|TGA_FALLBACK_BIT)
#define TAG(x) x##_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TGA_TWOSIDE_BIT|TGA_UNFILLED_BIT|TGA_FALLBACK_BIT)
#define TAG(x) x##_twoside_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TGA_TWOSIDE_BIT|TGA_OFFSET_BIT|TGA_UNFILLED_BIT|TGA_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

static void init_rast_tab(void)
{
	init();
	init_offset();
	init_twoside();
	init_twoside_offset();
	init_unfilled();
	init_offset_unfilled();
	init_twoside_unfilled();
	init_twoside_offset_unfilled();
	init_fallback();
	init_offset_fallback();
	init_twoside_fallback();
	init_twoside_offset_fallback();
	init_unfilled_fallback();
	init_offset_unfilled_fallback();
	init_twoside_unfilled_fallback();
	init_twoside_offset_unfilled_fallback();
}

/***********************************************************************
 *                    Rasterization fallback helpers                   *
 ***********************************************************************/

static void tga_fallback_tri(tgaContextPtr tmesa, tgaVertex *v0,
			     tgaVertex *v1, tgaVertex *v2)
{
	struct gl_context *ctx = &tmesa->glCtx;
	SWvertex v[3];

	tgaFlushCmdBuf(tmesa);
	_swsetup_Translate(ctx, v0, &v[0]);
	_swsetup_Translate(ctx, v1, &v[1]);
	_swsetup_Translate(ctx, v2, &v[2]);
	_swrast_render_start(ctx);
	_swrast_Triangle(ctx, &v[0], &v[1], &v[2]);
	_swrast_render_finish(ctx);
}

static void tga_fallback_line(tgaContextPtr tmesa, tgaVertexPtr v0,
			      tgaVertexPtr v1)
{
	struct gl_context *ctx = &tmesa->glCtx;
	SWvertex v[2];

	tgaFlushCmdBuf(tmesa);
	_swsetup_Translate(ctx, v0, &v[0]);
	_swsetup_Translate(ctx, v1, &v[1]);
	_swrast_render_start(ctx);
	_swrast_Line(ctx, &v[0], &v[1]);
	_swrast_render_finish(ctx);
}

static void tga_fallback_point(tgaContextPtr tmesa, tgaVertexPtr v0)
{
	struct gl_context *ctx = &tmesa->glCtx;
	SWvertex v[1];

	tgaFlushCmdBuf(tmesa);
	_swsetup_Translate(ctx, v0, &v[0]);
	_swrast_render_start(ctx);
	_swrast_Point(ctx, &v[0]);
	_swrast_render_finish(ctx);
}

/**********************************************************************/
/*               Render unclipped begin/end objects                   */
/**********************************************************************/

#define IND 0
#define V(x) (tgaVertex *)(vertptr + ((x) * vertsize * sizeof(int)))
#define RENDER_POINTS(start, count)	\
	for (; start < count; start++) POINT(V(ELT(start)))
#define RENDER_LINE(v0, v1)         LINE(V(v0), V(v1))
#define RENDER_TRI(v0, v1, v2)      TRI(V(v0), V(v1), V(v2))
#define RENDER_QUAD(v0, v1, v2, v3) QUAD(V(v0), V(v1), V(v2), V(v3))
#define INIT(x) tgaRenderPrimitive(ctx, x)
#undef LOCAL_VARS
#define LOCAL_VARS						\
	tgaContextPtr tmesa = TGA_CONTEXT(ctx);			\
	GLubyte *vertptr = (GLubyte *)tmesa->verts;		\
	const GLuint vertsize = tmesa->vertex_size;		\
	const GLuint * const elt = TNL_CONTEXT(ctx)->vb.Elts;	\
	(void)elt;
#define RESET_STIPPLE
#define RESET_OCCLUSION
#define PRESERVE_VB_DEFS
#define ELT(x) x
#define TAG(x) tga_##x##_verts
static void tgaRenderPrimitive(struct gl_context *ctx, GLenum prim);
#include "tnl/t_vb_rendertmp.h"
#undef ELT
#undef TAG
#define TAG(x) tga_##x##_elts
#define ELT(x) elt[x]
#include "tnl/t_vb_rendertmp.h"

/**********************************************************************/
/*                   Render clipped primitives                        */
/**********************************************************************/

static void tgaRenderClippedPoly(struct gl_context *ctx, const GLuint *elts,
				 GLuint n)
{
	tgaContextPtr tmesa = TGA_CONTEXT(ctx);
	TNLcontext *tnl = TNL_CONTEXT(ctx);
	GLuint prim = tmesa->render_primitive;

	_tnl_RenderClippedPolygon(ctx, elts, n);
	if (prim != GL_POLYGON)
		tnl->Driver.Render.PrimitiveNotify(ctx, prim);
}

static void tgaRenderClippedLine(struct gl_context *ctx, GLuint ii, GLuint jj)
{
	TNL_CONTEXT(ctx)->Driver.Render.Line(ctx, ii, jj);
}

/**********************************************************************/
/*                    Choose render functions                         */
/**********************************************************************/

void tgaChooseRenderState(struct gl_context *ctx)
{
	TNLcontext *tnl = TNL_CONTEXT(ctx);
	tgaContextPtr tmesa = TGA_CONTEXT(ctx);
	GLuint index = 0;

	tmesa->draw_point = tga_fallback_point;
	tmesa->draw_line = tga_fallback_line;
	tmesa->draw_tri = tga_fallback_tri;

	if (ctx->Light.Enabled && ctx->Light.Model.TwoSide)
		index |= TGA_TWOSIDE_BIT;
	if (ctx->Polygon.OffsetPoint || ctx->Polygon.OffsetLine ||
	    ctx->Polygon.OffsetFill)
		index |= TGA_OFFSET_BIT;
	if (ctx->Polygon.FrontMode != GL_FILL || ctx->Polygon.BackMode != GL_FILL)
		index |= TGA_UNFILLED_BIT;
	/* the engine draws neither stippled nor antialiased lines and points,
	 * nor attenuated points */
	if (ctx->Line.StippleFlag || ctx->Line.SmoothFlag ||
	    ctx->Point.SmoothFlag || ctx->Point._Attenuated ||
	    ctx->Point.PointSprite)
		index |= TGA_FALLBACK_BIT;

	if (tmesa->RenderIndex != index) {
		tmesa->RenderIndex = index;
		tnl->Driver.Render.Points = rast_tab[index].points;
		tnl->Driver.Render.Line = rast_tab[index].line;
		tnl->Driver.Render.Triangle = rast_tab[index].triangle;
		tnl->Driver.Render.Quad = rast_tab[index].quad;

		if (index == 0) {
			tnl->Driver.Render.PrimTabVerts = tga_render_tab_verts;
			tnl->Driver.Render.PrimTabElts = tga_render_tab_elts;
			tnl->Driver.Render.ClippedLine = rast_tab[index].line;
		} else {
			tnl->Driver.Render.PrimTabVerts = _tnl_render_tab_verts;
			tnl->Driver.Render.PrimTabElts = _tnl_render_tab_elts;
			tnl->Driver.Render.ClippedLine = tgaRenderClippedLine;
		}
		tnl->Driver.Render.ClippedPolygon = tgaRenderClippedPoly;
	}
}

/**********************************************************************/
/*                 High level hooks for t_vb_render.c                 */
/**********************************************************************/

static void tgaRasterPrimitive(struct gl_context *ctx, GLenum rprim)
{
	TGA_CONTEXT(ctx)->reduced_primitive = rprim;
}

static void tgaRenderPrimitive(struct gl_context *ctx, GLenum prim)
{
	tgaContextPtr tmesa = TGA_CONTEXT(ctx);
	GLuint rprim = reduced_prim[prim];

	tmesa->render_primitive = prim;

	if (rprim == GL_TRIANGLES && (ctx->Polygon.FrontMode != GL_FILL ||
				      ctx->Polygon.BackMode != GL_FILL))
		return;

	if (tmesa->reduced_primitive != rprim)
		tgaRasterPrimitive(ctx, rprim);
}

static void tgaRenderStart(struct gl_context *ctx)
{
	tgaContextPtr tmesa = TGA_CONTEXT(ctx);

	tgaSetVertexFormat(ctx);
	/* CPU Z tests read and write the depth buffer directly */
	if (tmesa->depth_test && !tmesa->hw_z && tmesa->depth_rb &&
	    tmesa->depth_rb->bo) {
		tmesa->zmap = tga_bo_map(tmesa->depth_rb->bo);
		tmesa->zpitch = tmesa->depth_rb->pitch / 4;
		if (!tmesa->zmap)
			tmesa->depth_test = GL_FALSE;
	}
}

static void tgaRenderFinish(struct gl_context *ctx)
{
	if (TGA_CONTEXT(ctx)->RenderIndex & TGA_FALLBACK_BIT)
		_swrast_flush(ctx);
}

/**********************************************************************/
/*           Transition to/from hardware rasterization.               */
/**********************************************************************/

/* indexed by the bit numbers of TGA_FALLBACK_* */
static const char * const fallbackStrings[] = {
	"Texture", "Draw buffer", "Stencil", "glRenderMode", "Blend",
	"Alpha test", "Fog", "Separate specular", "Depth mask",
	"Polygon stipple", "Antialiasing", "Rasterization disabled",
};

static const char *getFallbackString(GLuint bit)
{
	int i = 0;

	while (bit > 1) {
		i++;
		bit >>= 1;
	}
	return i < (int)ARRAY_SIZE(fallbackStrings) ? fallbackStrings[i] : "?";
}

void tgaFallback(tgaContextPtr tmesa, GLuint bit, GLboolean mode)
{
	struct gl_context *ctx = &tmesa->glCtx;
	TNLcontext *tnl = TNL_CONTEXT(ctx);
	GLuint oldfallback = tmesa->Fallback;

	if (mode) {
		tmesa->Fallback |= bit;
		if (oldfallback == 0) {
			tgaFlushCmdBuf(tmesa);
			_swsetup_Wakeup(ctx);
			tmesa->RenderIndex = ~0;
			if (getenv("TGA_DEBUG_FALLBACK"))
				fprintf(stderr, "tga: fallback %s\n",
					getFallbackString(bit));
		}
	} else {
		tmesa->Fallback &= ~bit;
		if (oldfallback == bit) {
			_swrast_flush(ctx);
			tnl->Driver.Render.Start = tgaRenderStart;
			tnl->Driver.Render.PrimitiveNotify = tgaRenderPrimitive;
			tnl->Driver.Render.Finish = tgaRenderFinish;
			tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
			tnl->Driver.Render.CopyPV = _tnl_copy_pv;
			tnl->Driver.Render.Interp = _tnl_interp;
			_tnl_invalidate_vertex_state(ctx, ~0);
			_tnl_invalidate_vertices(ctx, ~0);
			tmesa->vertex_size = 0;
			tmesa->NewGLState |= _TGA_NEW_RENDER;
		}
	}
}

void tgaInitTriFuncs(struct gl_context *ctx)
{
	TNLcontext *tnl = TNL_CONTEXT(ctx);
	static int firsttime = 1;

	if (firsttime) {
		init_rast_tab();
		firsttime = 0;
	}

	TGA_CONTEXT(ctx)->RenderIndex = ~0;

	tnl->Driver.Render.Start = tgaRenderStart;
	tnl->Driver.Render.Finish = tgaRenderFinish;
	tnl->Driver.Render.PrimitiveNotify = tgaRenderPrimitive;
	tnl->Driver.Render.ResetLineStipple = _swrast_ResetLineStipple;
	tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
	tnl->Driver.Render.CopyPV = _tnl_copy_pv;
	tnl->Driver.Render.Interp = _tnl_interp;
}
