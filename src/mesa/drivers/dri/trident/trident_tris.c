// SPDX-License-Identifier: MIT
/*
 * Triangle/line/point rendering for the Trident classic DRI driver.
 * Copyright 2026 René Rebe <rene@exactco.de>  (modeled on i810 by K. Whitwell)
 *
 * Triangles and quads are queued in the engine's edge setup form, computed
 * as the vendor driver does (trident_setup.c, docs/trident-3d/
 * SETUP-NOTES.md); lines and points have no traced engine path and go to
 * swrast.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/enums.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "main/state.h"

#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"
#include "tnl/t_vertex.h"

#include "trident_context.h"
#include "trident_ioctl.h"
#include "trident_tris.h"
#include "trident_vb.h"
#include "trident_setup.h"

static const GLenum reduced_prim[GL_POLYGON + 1] = {
	GL_POINTS, GL_LINES, GL_LINES, GL_LINES, GL_TRIANGLES, GL_TRIANGLES,
	GL_TRIANGLES, GL_TRIANGLES, GL_TRIANGLES, GL_TRIANGLES,
};

/***********************************************************************
 *                 Queue triangles for the kernel                      *
 ***********************************************************************/

/* signed area*2 in the flipped window space */
static inline GLfloat trident_area(const tridentVertex *v0,
				   const tridentVertex *v1,
				   const tridentVertex *v2)
{
	GLfloat ex = v1->v.x - v0->v.x, ey = v1->v.y - v0->v.y;
	GLfloat fx = v2->v.x - v0->v.x, fy = v2->v.y - v0->v.y;
	return ex * fy - ey * fx;
}

/* A piece of a textured triangle with the specular and fog passes */
static void trident_multi_piece(void *data, const struct tr_setup_vertex v[3])
{
	tridentContextPtr tmesa = data;
	struct tr_setup_state sp = tmesa->setup;
	struct tr_setup_vertex c[3];
	uint32_t w1[TR_SETUP_MAX_WORDS], ws[TR_SETUP_MAX_WORDS];
	uint32_t wf[TR_SETUP_MAX_WORDS];
	unsigned n1, ns = 0, nf = 0, i;

	n1 = tr_setup_tri(&tmesa->setup, v, w1);
	if (!n1)
		return;
	sp.tex = false;
	sp.perspective = false;
	sp.color = true;
	memcpy(c, v, sizeof(c));
	if (tmesa->pass_specular) {
		sp.color_rgb = true;
		for (i = 0; i < 3; i++)
			c[i].argb = v[i].spec;
		ns = tr_setup_tri(&sp, c, ws);
	}
	if (tmesa->pass_fog) {
		sp.color_rgb = false;
		for (i = 0; i < 3; i++)
			c[i].argb = (v[i].argb & 0xffffff) | (v[i].spec & 0xff000000);
		nf = tr_setup_tri(&sp, c, wf);
	}
	tridentQueueMulti(tmesa, w1, n1, ws, ns, wf, nf);
}

/* The colour scaled by the fog factor f (0..255), alpha kept */
static uint32_t trident_fold_fog(uint32_t c, uint32_t f)
{
	uint32_t r = c & 0xff000000;
	unsigned k;

	for (k = 0; k < 24; k += 8)
		r |= ((((c >> k) & 0xff) * f + 127) / 255) << k;
	return r;
}

/* Diffuse plus specular per channel, saturated (the colour sum) */
static uint32_t trident_add_rgb(uint32_t d, uint32_t s)
{
	uint32_t r = d & 0xff000000;
	unsigned k;

	for (k = 0; k < 24; k += 8)
		r |= MIN2(((d >> k) & 0xff) + ((s >> k) & 0xff), 0xff) << k;
	return r;
}

/* A piece of a two pass triangle, see tr_setup_strip() */
static void trident_strip_piece(void *data, const struct tr_setup_vertex v[3])
{
	tridentContextPtr tmesa = data;
	uint32_t w[2 * TR_SETUP_MAX_WORDS];
	struct tr_setup_strip k;

	if (tr_setup_strip(&tmesa->setup, v, &k, w))
		tridentEmitStrip(tmesa, &k, w);
}

/* The setup vertices of hardware vertices, specular and fog applied */
static void trident_setup_vertices(tridentContextPtr tmesa,
				   const tridentVertex *const *v, unsigned n,
				   struct tr_setup_vertex *sv)
{
	const struct tr_setup_state *st = &tmesa->setup;
	unsigned i;

	for (i = 0; i < n; i++) {
		sv[i].x = v[i]->v.x;
		sv[i].y = v[i]->v.y;
		sv[i].z = CLAMP(v[i]->v.z, 0.0f, 1.0f);
		sv[i].rhw = v[i]->v.w;
		sv[i].argb = v[i]->v.color;
		sv[i].u = st->tex ? v[i]->v.s : 0.0f;
		sv[i].v = st->tex ? v[i]->v.t : 0.0f;
		/* pad bytes of the specular dword are not defined */
		sv[i].spec = (tmesa->vertex_spec ? v[i]->v.specular & 0xffffff : 0) |
			     (tmesa->vertex_fog ? (GLuint)(CLAMP(v[i]->v.fog, 0.0f,
								  1.0f) * 255.0f + 0.5f) << 24 :
						  0xff000000);
		if (tmesa->add_specular)
			sv[i].argb = trident_add_rgb(sv[i].argb, sv[i].spec);
		if (tmesa->fold_fog)
			sv[i].argb = trident_fold_fog(tmesa->fold_white ?
						      sv[i].argb | 0xffffff :
						      sv[i].argb, sv[i].spec >> 24);
		/* with fog the colour alpha is the fog factor, as the vendor's
		 * colour masks make it: the untextured lerp reads it */
		if (tmesa->untex_fog || tmesa->pass_fog)
			sv[i].argb = (sv[i].argb & 0xffffff) |
				     (sv[i].spec & 0xff000000);
	}
}

static void trident_draw_triangle(tridentContextPtr tmesa,
				  tridentVertexPtr v0, tridentVertexPtr v1,
				  tridentVertexPtr v2)
{
	const tridentVertex *v[3] = { v0, v1, v2 };
	const struct tr_setup_state *st = &tmesa->setup;
	struct tr_setup_vertex sv[3];
	GLfloat a = trident_area(v0, v1, v2);
	GLuint n, i;

	if ((a < 0 && tmesa->cull_neg_area) || (a > 0 && tmesa->cull_pos_area))
		return;

	trident_setup_vertices(tmesa, v, 3, sv);
	/* colours stay at the pixel corner unless asked for: half a step per
	 * pixel is below what 16 bpp shows */
	/* GL's filter per triangle: the magnification filter where every
	 * vertex is magnified, the minification filter where every vertex is
	 * minified, nearest there with driconf fast_minify (the mip level is
	 * near 1:1, bilinear costs 3.6 times the fill) */
	float lo = 0.0f, hi = 0.0f;

	if (tmesa->filter_per_tri || (st->tex && tmesa->vtx_ok && st->levels > 1))
		tr_setup_rho_range(st, sv, &lo, &hi);
	if (tmesa->filter_per_tri) {
		GLboolean bil;

		if (hi < 1.0f)
			bil = tmesa->mag_linear;
		else if (lo >= 1.0f)
			bil = tmesa->min_linear && !tmesa->fast_minify;
		else
			bil = tmesa->mag_linear || tmesa->min_linear;
		if (bil != !!(tmesa->ctx_flags & TRIDENT_CTX_BILINEAR)) {
			tridentFlushVertices(tmesa);
			tmesa->ctx_flags ^= TRIDENT_CTX_BILINEAR;
			tmesa->dirty |= TRIDENT_UPLOAD_CONTEXT;
		}
		if (tmesa->stats && (tmesa->min_linear || tmesa->mag_linear)) {
			const double area = fabs((double)a) * 0.5;

			tmesa->stat_bil_area += area;
			if (!bil)
				tmesa->stat_bil_min_area += area;
		}
	}
	tr_setup_center(st, sv, tmesa->exact_color_centers &&
			(st->color || tmesa->pass_fog || tmesa->pass_specular),
			tmesa->exact_color_centers &&
			(tmesa->pass_fog || tmesa->pass_specular));

	/* small triangles as the vendor sends them, through the vertex setup;
	 * its own level selection lands on level 0 from 128 texels per pixel
	 * on (a 256 texel chain on 2 pixels), the edge setup's LOD word not */
	if (tmesa->vtx_ok && !(st->levels > 1 && hi * (1u << st->lod_shift) >= 64.0f)) {
		uint32_t w[TR_SETUP_MAX_VTX_WORDS];

		n = tr_setup_vtx(st, sv, w);
		if (n) {
			if (tmesa->draw_rb &&
			    tridentReserveKind(tmesa, TRIDENT_VB_VTX, n)) {
				memcpy(tmesa->vb + tmesa->vb_used, w, n * 4);
				tmesa->vb_used += n;
			}
			return;
		}
	}
	/* the engine blends this mode with one alpha per triangle */
	if (tmesa->const_alpha)
		for (i = 0; i < 3; i++)
			sv[i].argb = (sv[i].argb & 0xffffff) |
				     (sv[st->provoking].argb & 0xff000000);

	if (tmesa->two_pass) {
		tr_setup_pieces(st, sv, TR_SETUP_MAX_STRIP_EXTENT,
				trident_strip_piece, tmesa);
		return;
	}
	if (tmesa->pass_specular || tmesa->pass_fog) {
		tr_setup_pieces(st, sv, TR_SETUP_MAX_TEX_EXTENT,
				trident_multi_piece, tmesa);
		return;
	}

	n = tr_setup_max_words(st, sv);
	if (!tmesa->draw_rb || !tridentReserveVertices(tmesa, n))
		return;
	tmesa->vb_used += tr_setup_tri_split(st, sv, tmesa->vb + tmesa->vb_used);
}

static inline void trident_draw_quad(tridentContextPtr tmesa,
				     tridentVertexPtr v0, tridentVertexPtr v1,
				     tridentVertexPtr v2, tridentVertexPtr v3)
{
	trident_draw_triangle(tmesa, v0, v1, v3);
	trident_draw_triangle(tmesa, v1, v2, v3);
}

/*
 * The line setup truncates, GL's pixel of a point.  The first pixel is
 * drawn, the last is not: running down the major axis a point on a pixel
 * boundary belongs to the pixel before it (ceil - 1), so a line ending at
 * the left or top edge draws pixel 0.  The clipper leaves endpoints on the
 * target edges: the first stays inside, the last may sit one beyond along
 * the major axis since it is not drawn.
 */
static void trident_line_coords(const tridentContextPtr tmesa,
				struct tr_setup_vertex *sv, unsigned n)
{
	const GLfloat w = tmesa->draw_rb->base.Base.Width;
	const GLfloat h = tmesa->draw_rb->base.Base.Height;
	GLfloat *maj0, *maj1, *min0, *min1, mlim, nlim;

	if (n < 2) {
		sv[0].x = CLAMP(sv[0].x, 0.0f, w - 1.0f);
		sv[0].y = CLAMP(sv[0].y, 0.0f, h - 1.0f);
		return;
	}
	if (fabsf(sv[1].y - sv[0].y) < fabsf(sv[1].x - sv[0].x)) {
		maj0 = &sv[0].x; maj1 = &sv[1].x; min0 = &sv[0].y; min1 = &sv[1].y;
		mlim = w; nlim = h;
	} else {
		maj0 = &sv[0].y; maj1 = &sv[1].y; min0 = &sv[0].x; min1 = &sv[1].x;
		mlim = h; nlim = w;
	}
	if (*maj1 < *maj0) {
		*maj0 = ceilf(*maj0) - 1.0f;
		*maj1 = ceilf(*maj1) - 1.0f;
	}
	*maj0 = CLAMP(*maj0, 0.0f, mlim - 1.0f);
	*maj1 = CLAMP(*maj1, -1.0f, mlim);
	*min0 = CLAMP(*min0, 0.0f, nlim - 1.0f);
	*min1 = CLAMP(*min1, 0.0f, nlim - 1.0f);
}

/* Lines and points in the engine's 3D Bresenham mode where the state
 * allows (tmesa->hw_lines, hw_points), else swrast */
static void trident_fallback_line(tridentContextPtr tmesa,
				  tridentVertexPtr v0, tridentVertexPtr v1);
static void trident_fallback_point(tridentContextPtr tmesa,
				   tridentVertexPtr v0);

static void trident_draw_line(tridentContextPtr tmesa,
			      tridentVertexPtr v0, tridentVertexPtr v1)
{
	const tridentVertex *v[2] = { v0, v1 };
	struct tr_setup_vertex sv[2];
	uint32_t w[TR_SETUP_MAX_LINE_WORDS];
	unsigned n;

	if (!tmesa->hw_lines) {
		trident_fallback_line(tmesa, v0, v1);
		return;
	}
	if (!tmesa->draw_rb)
		return;
	trident_setup_vertices(tmesa, v, 2, sv);
	trident_line_coords(tmesa, sv, 2);
	n = tr_setup_line(&tmesa->setup, sv, w);
	if (!n || !tridentReserveKind(tmesa, TRIDENT_VB_LINES, n))
		return;
	tmesa->stat[TRIDENT_STAT_HW_LINE]++;
	memcpy(tmesa->vb + tmesa->vb_used, w, n * 4);
	tmesa->vb_used += n;
}

static void trident_draw_point(tridentContextPtr tmesa, tridentVertexPtr v0)
{
	const tridentVertex *v[1] = { v0 };
	struct tr_setup_vertex sv;
	uint32_t w[TR_SETUP_MAX_LINE_WORDS];
	unsigned n;

	if (!tmesa->hw_points) {
		trident_fallback_point(tmesa, v0);
		return;
	}
	if (!tmesa->draw_rb)
		return;
	trident_setup_vertices(tmesa, v, 1, &sv);
	trident_line_coords(tmesa, &sv, 1);
	n = tr_setup_point(&tmesa->setup, &sv, w);
	if (!tridentReserveKind(tmesa, TRIDENT_VB_POINTS, n))
		return;
	tmesa->stat[TRIDENT_STAT_HW_POINT]++;
	memcpy(tmesa->vb + tmesa->vb_used, w, n * 4);
	tmesa->vb_used += n;
}

/***********************************************************************
 *          Macros for t_dd_tritmp.h to draw basic primitives          *
 ***********************************************************************/

#define TRI(a, b, c)						\
do {								\
	if (DO_FALLBACK)					\
		tmesa->draw_tri(tmesa, a, b, c);		\
	else							\
		trident_draw_triangle(tmesa, a, b, c);		\
} while (0)

#define QUAD(a, b, c, d)					\
do {								\
	if (DO_FALLBACK) {					\
		tmesa->draw_tri(tmesa, a, b, d);		\
		tmesa->draw_tri(tmesa, b, c, d);		\
	} else							\
		trident_draw_quad(tmesa, a, b, c, d);		\
} while (0)

#define LINE(v0, v1)						\
do {								\
	if (DO_FALLBACK)					\
		tmesa->draw_line(tmesa, v0, v1);		\
	else							\
		trident_draw_line(tmesa, v0, v1);		\
} while (0)

#define POINT(v0)						\
do {								\
	if (DO_FALLBACK)					\
		tmesa->draw_point(tmesa, v0);			\
	else							\
		trident_draw_point(tmesa, v0);			\
} while (0)

/***********************************************************************
 *              Build render functions from dd templates               *
 ***********************************************************************/

#define TRIDENT_OFFSET_BIT	0x01
#define TRIDENT_TWOSIDE_BIT	0x02
#define TRIDENT_UNFILLED_BIT	0x04
#define TRIDENT_FALLBACK_BIT	0x08
#define TRIDENT_MAX_TRIFUNC	0x10

static struct {
	tnl_points_func		points;
	tnl_line_func		line;
	tnl_triangle_func	triangle;
	tnl_quad_func		quad;
} rast_tab[TRIDENT_MAX_TRIFUNC];

#define DO_FALLBACK (IND & TRIDENT_FALLBACK_BIT)
#define DO_OFFSET   (IND & TRIDENT_OFFSET_BIT)
#define DO_UNFILLED (IND & TRIDENT_UNFILLED_BIT)
#define DO_TWOSIDE  (IND & TRIDENT_TWOSIDE_BIT)
#define DO_FLAT      0
#define DO_TRI       1
#define DO_QUAD      1
#define DO_LINE      1
#define DO_POINTS    1
#define DO_FULL_QUAD 1

#define HAVE_SPEC         1
#define HAVE_BACK_COLORS  0
#define HAVE_HW_FLATSHADE 1
#define VERTEX            tridentVertex
#define TAB               rast_tab

#define DEPTH_SCALE 1.0
#define UNFILLED_TRI unfilled_tri
#define UNFILLED_QUAD unfilled_quad
#define VERT_X(_v) _v->v.x
#define VERT_Y(_v) _v->v.y
#define VERT_Z(_v) _v->v.z
#define AREA_IS_CCW(a) ((a) > 0)
#define GET_VERTEX(e) (tmesa->verts + ((e) * tmesa->vertex_size * sizeof(int)))

/* the colour dword holds 0xAARRGGBB as a host value on any byte order */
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

/* two-sided lighting swaps the back secondary colour in too: 0x00RRGGBB */
#define VERT_SET_SPEC(v, c)					\
do {								\
	GLubyte _r, _g, _b;					\
	UNCLAMPED_FLOAT_TO_UBYTE(_r, (c)[0]);			\
	UNCLAMPED_FLOAT_TO_UBYTE(_g, (c)[1]);			\
	UNCLAMPED_FLOAT_TO_UBYTE(_b, (c)[2]);			\
	v->ui[5] = ((GLuint)_r << 16) | ((GLuint)_g << 8) | _b;	\
} while (0)

#define VERT_COPY_SPEC(v0, v1) v0->ui[5] = v1->ui[5]
#define VERT_SAVE_SPEC(idx)    spec[idx] = v[idx]->ui[5]
#define VERT_RESTORE_SPEC(idx) v[idx]->ui[5] = spec[idx]

#define LOCAL_VARS(n)						\
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);		\
	GLuint color[n] = { 0 }, spec[n] = { 0 };		\
	(void)color; (void)spec;

/***********************************************************************
 *                Helpers for rendering unfilled primitives            *
 ***********************************************************************/

#define RASTERIZE(x) if (tmesa->reduced_primitive != reduced_prim[x]) \
			tridentRasterPrimitive(ctx, reduced_prim[x])
#define RENDER_PRIMITIVE tmesa->render_primitive
#define TAG(x) x
#define IND TRIDENT_FALLBACK_BIT
#include "tnl_dd/t_dd_unfilled.h"
#undef IND

/***********************************************************************
 *                      Generate GL render functions                   *
 ***********************************************************************/

#define IND (0)
#define TAG(x) x
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TRIDENT_OFFSET_BIT)
#define TAG(x) x##_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TRIDENT_TWOSIDE_BIT)
#define TAG(x) x##_twoside
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TRIDENT_TWOSIDE_BIT|TRIDENT_OFFSET_BIT)
#define TAG(x) x##_twoside_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TRIDENT_UNFILLED_BIT)
#define TAG(x) x##_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TRIDENT_OFFSET_BIT|TRIDENT_UNFILLED_BIT)
#define TAG(x) x##_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TRIDENT_TWOSIDE_BIT|TRIDENT_UNFILLED_BIT)
#define TAG(x) x##_twoside_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TRIDENT_TWOSIDE_BIT|TRIDENT_OFFSET_BIT|TRIDENT_UNFILLED_BIT)
#define TAG(x) x##_twoside_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TRIDENT_FALLBACK_BIT)
#define TAG(x) x##_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TRIDENT_OFFSET_BIT|TRIDENT_FALLBACK_BIT)
#define TAG(x) x##_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TRIDENT_TWOSIDE_BIT|TRIDENT_FALLBACK_BIT)
#define TAG(x) x##_twoside_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TRIDENT_TWOSIDE_BIT|TRIDENT_OFFSET_BIT|TRIDENT_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TRIDENT_UNFILLED_BIT|TRIDENT_FALLBACK_BIT)
#define TAG(x) x##_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TRIDENT_OFFSET_BIT|TRIDENT_UNFILLED_BIT|TRIDENT_FALLBACK_BIT)
#define TAG(x) x##_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TRIDENT_TWOSIDE_BIT|TRIDENT_UNFILLED_BIT|TRIDENT_FALLBACK_BIT)
#define TAG(x) x##_twoside_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TRIDENT_TWOSIDE_BIT|TRIDENT_OFFSET_BIT|TRIDENT_UNFILLED_BIT|\
	     TRIDENT_FALLBACK_BIT)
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

static void trident_fallback_tri(tridentContextPtr tmesa, tridentVertex *v0,
				 tridentVertex *v1, tridentVertex *v2)
{
	struct gl_context *ctx = &tmesa->glCtx;
	SWvertex v[3];

	tmesa->stat[TRIDENT_STAT_SW_TRI]++;
	tridentFlushCmdBuf(tmesa);
	_swsetup_Translate(ctx, v0, &v[0]);
	_swsetup_Translate(ctx, v1, &v[1]);
	_swsetup_Translate(ctx, v2, &v[2]);
	_swrast_render_start(ctx);
	_swrast_Triangle(ctx, &v[0], &v[1], &v[2]);
	_swrast_render_finish(ctx);
}

static void trident_fallback_line(tridentContextPtr tmesa,
				  tridentVertexPtr v0, tridentVertexPtr v1)
{
	struct gl_context *ctx = &tmesa->glCtx;
	SWvertex v[2];

	tmesa->stat[TRIDENT_STAT_SW_LINE]++;
	tridentFlushCmdBuf(tmesa);
	_swsetup_Translate(ctx, v0, &v[0]);
	_swsetup_Translate(ctx, v1, &v[1]);
	_swrast_render_start(ctx);
	_swrast_Line(ctx, &v[0], &v[1]);
	_swrast_render_finish(ctx);
}

static void trident_fallback_point(tridentContextPtr tmesa, tridentVertexPtr v0)
{
	struct gl_context *ctx = &tmesa->glCtx;
	SWvertex v[1];

	tmesa->stat[TRIDENT_STAT_SW_POINT]++;
	tridentFlushCmdBuf(tmesa);
	_swsetup_Translate(ctx, v0, &v[0]);
	_swrast_render_start(ctx);
	_swrast_Point(ctx, &v[0]);
	_swrast_render_finish(ctx);
}

/**********************************************************************/
/*               Render unclipped begin/end objects                   */
/**********************************************************************/

#define IND 0
#define V(x) (tridentVertex *)(vertptr + ((x) * vertsize * sizeof(int)))
#define RENDER_POINTS(start, count)	\
	for (; start < count; start++) POINT(V(ELT(start)))
#define RENDER_LINE(v0, v1)         LINE(V(v0), V(v1))
#define RENDER_TRI(v0, v1, v2)      TRI(V(v0), V(v1), V(v2))
#define RENDER_QUAD(v0, v1, v2, v3) QUAD(V(v0), V(v1), V(v2), V(v3))
#define INIT(x) tridentRenderPrimitive(ctx, x)
#undef LOCAL_VARS
#define LOCAL_VARS						\
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);		\
	GLubyte *vertptr = (GLubyte *)tmesa->verts;		\
	const GLuint vertsize = tmesa->vertex_size;		\
	const GLuint * const elt = TNL_CONTEXT(ctx)->vb.Elts;	\
	(void)elt;
#define RESET_STIPPLE
#define RESET_OCCLUSION
#define PRESERVE_VB_DEFS
#define ELT(x) x
#define TAG(x) trident_##x##_verts
#include "tnl/t_vb_rendertmp.h"
#undef ELT
#undef TAG
#define TAG(x) trident_##x##_elts
#define ELT(x) elt[x]
#include "tnl/t_vb_rendertmp.h"

/**********************************************************************/
/*                   Render clipped primitives                        */
/**********************************************************************/

static void tridentRenderClippedPoly(struct gl_context *ctx,
				     const GLuint *elts, GLuint n)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	TNLcontext *tnl = TNL_CONTEXT(ctx);
	GLuint prim = tmesa->render_primitive;

	_tnl_RenderClippedPolygon(ctx, elts, n);
	if (prim != GL_POLYGON)
		tnl->Driver.Render.PrimitiveNotify(ctx, prim);
}

static void tridentRenderClippedLine(struct gl_context *ctx, GLuint ii, GLuint jj)
{
	TNL_CONTEXT(ctx)->Driver.Render.Line(ctx, ii, jj);
}

/**********************************************************************/
/*                    Choose render functions                         */
/**********************************************************************/

#define DD_TRI_LIGHT_TWOSIDE (1 << 1)
#define DD_TRI_UNFILLED      (1 << 2)
#define DD_TRI_STIPPLE       (1 << 4)
#define DD_TRI_OFFSET        (1 << 5)
#define DD_LINE_STIPPLE      (1 << 7)

#define ANY_FALLBACK_FLAGS (DD_TRI_STIPPLE|DD_LINE_STIPPLE)
#define ANY_RASTER_FLAGS (DD_TRI_LIGHT_TWOSIDE|DD_TRI_OFFSET|DD_TRI_UNFILLED)

void tridentChooseRenderState(struct gl_context *ctx)
{
	TNLcontext *tnl = TNL_CONTEXT(ctx);
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	GLuint flags =
		((ctx->Light.Enabled && ctx->Light.Model.TwoSide) ?
			DD_TRI_LIGHT_TWOSIDE : 0) |
		((ctx->Polygon.FrontMode != GL_FILL ||
		  ctx->Polygon.BackMode != GL_FILL) ? DD_TRI_UNFILLED : 0) |
		(ctx->Polygon.StippleFlag ? DD_TRI_STIPPLE : 0) |
		((ctx->Polygon.OffsetPoint || ctx->Polygon.OffsetLine ||
		  ctx->Polygon.OffsetFill) ? DD_TRI_OFFSET : 0) |
		(ctx->Line.StippleFlag ? DD_LINE_STIPPLE : 0);
	GLuint index = 0;

	/* lines and points always use the swrast draw helpers */
	tmesa->draw_point = trident_fallback_point;
	tmesa->draw_line = trident_fallback_line;
	tmesa->draw_tri = trident_fallback_tri;

	if (flags & (ANY_FALLBACK_FLAGS | ANY_RASTER_FLAGS)) {
		if (flags & ANY_RASTER_FLAGS) {
			if (flags & DD_TRI_LIGHT_TWOSIDE)
				index |= TRIDENT_TWOSIDE_BIT;
			if (flags & DD_TRI_OFFSET)
				index |= TRIDENT_OFFSET_BIT;
			if (flags & DD_TRI_UNFILLED)
				index |= TRIDENT_UNFILLED_BIT;
		}
		if (flags & ANY_FALLBACK_FLAGS)
			index |= TRIDENT_FALLBACK_BIT;
	}

	if (tmesa->RenderIndex != index) {
		tmesa->RenderIndex = index;
		tnl->Driver.Render.Points = rast_tab[index].points;
		tnl->Driver.Render.Line = rast_tab[index].line;
		tnl->Driver.Render.Triangle = rast_tab[index].triangle;
		tnl->Driver.Render.Quad = rast_tab[index].quad;

		if (index == 0) {
			tnl->Driver.Render.PrimTabVerts = trident_render_tab_verts;
			tnl->Driver.Render.PrimTabElts = trident_render_tab_elts;
			tnl->Driver.Render.ClippedLine = rast_tab[index].line;
			tnl->Driver.Render.ClippedPolygon = tridentRenderClippedPoly;
		} else {
			tnl->Driver.Render.PrimTabVerts = _tnl_render_tab_verts;
			tnl->Driver.Render.PrimTabElts = _tnl_render_tab_elts;
			tnl->Driver.Render.ClippedLine = tridentRenderClippedLine;
			tnl->Driver.Render.ClippedPolygon = tridentRenderClippedPoly;
		}
	}
}

/**********************************************************************/
/*                 High level hooks for t_vb_render.c                 */
/**********************************************************************/

void tridentRasterPrimitive(struct gl_context *ctx, GLenum rprim)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);

	tmesa->reduced_primitive = rprim;
}

void tridentRenderPrimitive(struct gl_context *ctx, GLenum prim)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	GLuint rprim = reduced_prim[prim];

	tmesa->render_primitive = prim;

	if (rprim == GL_TRIANGLES && (ctx->Polygon.FrontMode != GL_FILL ||
				      ctx->Polygon.BackMode != GL_FILL))
		return;

	if (tmesa->reduced_primitive != rprim)
		tridentRasterPrimitive(ctx, rprim);
}

/* Are all vertex colours of the draw white, or only their alpha 1? */
static GLboolean trident_vertex_colors(struct gl_context *ctx, GLboolean rgb)
{
	const struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
	const GLvector4f *c = VB->AttribPtr[_TNL_ATTRIB_COLOR0];
	GLuint i, n = c->stride ? VB->Count : 1;

	if (!rgb && c->size < 4)
		return GL_TRUE;
	for (i = 0; i < n; i++) {
		const GLfloat *f = (const GLfloat *)((const GLubyte *)c->data +
						     i * c->stride);

		if (rgb && (f[0] < 1.0f || f[1] < 1.0f || f[2] < 1.0f))
			return GL_FALSE;
		if (c->size > 3 && f[3] < 1.0f)
			return GL_FALSE;
	}
	return GL_TRUE;
}

/*
 * The state may depend on the vertex colours: built for a vertex alpha of
 * 1 (trident_resolve_alpha) and modulate drawn as replace for white.  The
 * state is rebuilt when the alpha assumption changes; returns whether the
 * engine draws this primitive.
 */
static GLboolean trident_check_vertices(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);

	if (tmesa->vertex_alpha_read) {
		const GLboolean one = trident_vertex_colors(ctx, GL_FALSE);

		if (one != tmesa->assume_alpha_one) {
			tridentFlushVertices(tmesa);
			tmesa->assume_alpha_one = one;
			tridentUpdateHwState(ctx);
		}
	}
	if (tmesa->modulate_read) {
		const GLboolean white = trident_vertex_colors(ctx, GL_TRUE);

		if (white != tmesa->assume_white) {
			tridentFlushVertices(tmesa);
			tmesa->assume_white = white;
			tridentUpdateHwState(ctx);
		}
	}
	FALLBACK(tmesa, TRIDENT_FALLBACK_VERTEX, tmesa->modulate_white &&
		 !trident_vertex_colors(ctx, GL_TRUE));
	return !tmesa->Fallback;
}

/* Projective texture coordinates and vertex colours the state cannot draw
 * need the software rasterizer
 */
static void tridentRenderStart(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	TNLcontext *tnl = TNL_CONTEXT(ctx);

	if (!tridentSetVertexFormat(ctx)) {
		FALLBACK(tmesa, TRIDENT_FALLBACK_TEXTURE, GL_TRUE);
		tnl->Driver.Render.Start(ctx);
		return;
	}
	if (!trident_check_vertices(ctx))
		tnl->Driver.Render.Start(ctx);
}

/* Render.Start in fallback: back to the engine once the colours allow */
static void tridentRenderStartFallback(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);

	if (!(tmesa->Fallback & ~(TRIDENT_FALLBACK_VERTEX |
				  TRIDENT_FALLBACK_ALPHA_TEST)) &&
	    trident_check_vertices(ctx)) {
		tridentChooseRenderState(ctx);
		tridentRenderStart(ctx);
		return;
	}
	tmesa->swsetup_start(ctx);
}

static void tridentRenderFinish(struct gl_context *ctx)
{
	if (TRIDENT_CONTEXT(ctx)->RenderIndex & TRIDENT_FALLBACK_BIT)
		_swrast_flush(ctx);
}

/**********************************************************************/
/*           Transition to/from hardware rasterization.               */
/**********************************************************************/

/* indexed by the bit numbers of TRIDENT_FALLBACK_* */
static const char * const fallbackStrings[] = {
	"Texture", "Draw buffer", "Stencil", "glRenderMode", "glLogicOp",
	"Blend", "Alpha test", "Fog", "Colour mask", "Separate specular",
	"Scissor or viewport outside the target", "Depth buffer",
	"Rasterization disabled", "Vertex colours",
};

static const char *getFallbackString(GLuint bit)
{
	int i = 0;
	while (bit > 1) { i++; bit >>= 1; }
	return i < (int)ARRAY_SIZE(fallbackStrings) ? fallbackStrings[i] : "?";
}

void tridentFallback(tridentContextPtr tmesa, GLuint bit, GLboolean mode)
{
	struct gl_context *ctx = &tmesa->glCtx;
	TNLcontext *tnl = TNL_CONTEXT(ctx);
	GLuint oldfallback = tmesa->Fallback;

	if (mode) {
		tmesa->Fallback |= bit;
		if (oldfallback == 0) {
			tmesa->stat[TRIDENT_STAT_FALLBACK]++;
			tridentFlushCmdBuf(tmesa);
			_swsetup_Wakeup(ctx);
			tmesa->swsetup_start = tnl->Driver.Render.Start;
			tnl->Driver.Render.Start = tridentRenderStartFallback;
			tmesa->RenderIndex = ~0;
			if (getenv("TRIDENT_DEBUG_FALLBACK")) {
				const struct gl_texture_object *t =
					ctx->Texture.Unit[0]._Current;
				const struct gl_texture_image *img = t ?
					t->Image[0][t->Attrib.BaseLevel] : NULL;

				fprintf(stderr, "trident: fallback %s (blend %d %s/%s, "
					"atest %d %s, env %s, tex %s, shade %s)\n",
					getFallbackString(bit),
					ctx->Color.BlendEnabled & 1,
					_mesa_enum_to_string(ctx->Color.Blend[0].SrcRGB),
					_mesa_enum_to_string(ctx->Color.Blend[0].DstRGB),
					ctx->Color.AlphaEnabled,
					_mesa_enum_to_string(ctx->Color.AlphaFunc),
					_mesa_enum_to_string(
						ctx->Texture.FixedFuncUnit[0].EnvMode),
					img && ctx->Texture._EnabledCoordUnits ?
					_mesa_enum_to_string(img->_BaseFormat) : "off",
					_mesa_enum_to_string(ctx->Light.ShadeModel));
			}
		}
	} else {
		tmesa->Fallback &= ~bit;
		if (oldfallback == bit) {
			_swrast_flush(ctx);
			tnl->Driver.Render.Start = tridentRenderStart;
			tnl->Driver.Render.PrimitiveNotify = tridentRenderPrimitive;
			tnl->Driver.Render.Finish = tridentRenderFinish;
			tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
			tnl->Driver.Render.CopyPV = _tnl_copy_pv;
			tnl->Driver.Render.Interp = _tnl_interp;
			_tnl_invalidate_vertex_state(ctx, ~0);
			_tnl_invalidate_vertices(ctx, ~0);
			tmesa->vertex_size = 0;
			tmesa->NewGLState |= _TRIDENT_NEW_RENDER;
		}
	}
}

void tridentInitTriFuncs(struct gl_context *ctx)
{
	TNLcontext *tnl = TNL_CONTEXT(ctx);
	static int firsttime = 1;

	if (firsttime) {
		init_rast_tab();
		firsttime = 0;
	}

	TRIDENT_CONTEXT(ctx)->RenderIndex = ~0;

	tnl->Driver.Render.Start = tridentRenderStart;
	tnl->Driver.Render.Finish = tridentRenderFinish;
	tnl->Driver.Render.PrimitiveNotify = tridentRenderPrimitive;
	tnl->Driver.Render.ResetLineStipple = _swrast_ResetLineStipple;
	tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
	tnl->Driver.Render.CopyPV = _tnl_copy_pv;
	tnl->Driver.Render.Interp = _tnl_interp;
}
