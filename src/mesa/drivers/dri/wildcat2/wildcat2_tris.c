// SPDX-License-Identifier: MIT
/*
 * 3Dlabs Wildcat II primitives: Mesa transforms, lights and clips; the GA
 * gets clip space positions (identity matrices) and does the divide and
 * viewport, so colours stay perspective correct.
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#include "main/context.h"
#include "main/macros.h"
#include "main/state.h"
#include "math/m_xform.h"
#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"
#include "tnl/t_vertex.h"
#include "util/u_endian.h"

#include "wildcat2_context.h"

struct wc2_vertex {
	GLfloat pos[4];		/* clip space */
	uint32_t color;		/* A << 24 | B << 16 | G << 8 | R */
	GLfloat tc[4];		/* texture coordinates, tc_size of them */
};

/* bytes R, G, B, A read as a little-endian word give the GA's ABGR */
#if UTIL_ARCH_BIG_ENDIAN
#define WC2_EMIT_COLOR	EMIT_4UB_4F_ABGR
#else
#define WC2_EMIT_COLOR	EMIT_4UB_4F_RGBA
#endif

/* position, colour and with a texture its coordinates: 2, or 4 when projective */
static void wc2_set_vertex_format(struct gl_context *ctx)
{
	struct wc2_context *wctx = wc2_context(ctx);
	struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
	struct tnl_attr_map map[3] = {
		{ _TNL_ATTRIB_POS, EMIT_4F, 0 },
		{ _TNL_ATTRIB_COLOR0, WC2_EMIT_COLOR, 0 },
	};
	unsigned n = 2, size = 0;

	/* st, str for 3D textures, strq when projective */
	if (wctx->hw.tex) {
		size = VB->AttribPtr[_TNL_ATTRIB_TEX0]->size > 3 ? 4 :
		       wctx->hw.g2[3] & 0x2000 ? 3 : VB->AttribPtr[_TNL_ATTRIB_TEX0]->size > 2 ? 4 : 2;
		/* the GA's texgen and texture matrix take strq, as the ICD sends */
		if (wctx->hw.tcl_model && wctx->hw.sel198 != WC2_SEL198_NONE_HW)
			size = 4;
		map[n].attrib = _TNL_ATTRIB_TEX0;
		map[n].format = size == 4 ? EMIT_4F : size == 3 ? EMIT_3F : EMIT_2F;
		map[n++].offset = 0;
	}
	if (wctx->vertex_size && size == wctx->tc_size)
		return;
	wctx->tc_size = size;
	wctx->tc_valid = false;
	wctx->vertex_size = _tnl_install_attrs(ctx, map, n, NULL, 0);
}

static inline const struct wc2_vertex *wc2_vert(struct gl_context *ctx, GLuint e)
{
	return _tnl_get_vertex(ctx, e);
}

/* the GA culls one face (wildcat2_state.c); FRONT_AND_BACK culls every polygon */
static inline bool wc2_cull_all(struct gl_context *ctx)
{
	return ctx->Polygon.CullFlag && ctx->Polygon.CullFaceMode == GL_FRONT_AND_BACK;
}

#define WC2_VERTEX_WORDS	16	/* attributes, an edge flag and one vertex packet */

/*
 * Polygon modes POINT and LINE: the face from the window area, culled here,
 * then the vertices or edges with their edge flag set as points or lines;
 * flat shading takes the colour of the provoking (last) vertex.
 */
static bool wc2_unfilled(struct gl_context *ctx, const GLuint *e, unsigned n)
{
	struct wc2_context *wctx = wc2_context(ctx);
	const GLboolean *ef = TNL_CONTEXT(ctx)->vb.EdgeFlag;
	const struct wc2_vertex *v[4];
	GLfloat area = 0.0f;
	GLenum mode;
	uint32_t pv;
	unsigned i;
	bool front;

	for (i = 0; i < n; i++)
		v[i] = wc2_vert(ctx, e[i]);
	for (i = 0; i < n; i++) {
		const GLfloat *a = v[i]->pos, *b = v[(i + 1) % n]->pos;

		area += a[0] / a[3] * b[1] / b[3] - b[0] / b[3] * a[1] / a[3];
	}
	front = (area > 0.0f) == (ctx->Polygon.FrontFace == GL_CCW);
	if (ctx->Polygon.CullFlag && (ctx->Polygon.CullFaceMode == GL_FRONT_AND_BACK ||
				      (ctx->Polygon.CullFaceMode == GL_FRONT) == front))
		return true;
	mode = front ? ctx->Polygon.FrontMode : ctx->Polygon.BackMode;
	if (mode == GL_FILL)
		return false;
	pv = v[n - 1]->color;
	wc2_cmd_space(wctx, 2 * n * WC2_VERTEX_WORDS + 2);
	wc2_prim_begin(wctx, mode == GL_POINT ? WC2_BEGIN_POINTS : WC2_BEGIN_LINES);
	for (i = 0; i < n; i++) {
		const struct wc2_vertex *a = v[i], *b = v[(i + 1) % n];
		bool flat = ctx->Light.ShadeModel == GL_FLAT;

		if (ef && !ef[e[i]])
			continue;
		wc2_emit_vertex(wctx, a->pos, flat ? pv : a->color, wctx->tc_size ? a->tc : NULL);
		if (mode == GL_LINE)
			wc2_emit_vertex(wctx, b->pos, flat ? pv : b->color, wctx->tc_size ? b->tc : NULL);
	}
	return true;
}

static void wc2_triangle(struct gl_context *ctx, GLuint e0, GLuint e1, GLuint e2)
{
	struct wc2_context *wctx = wc2_context(ctx);
	const struct wc2_vertex *v0 = wc2_vert(ctx, e0), *v1 = wc2_vert(ctx, e1), *v2 = wc2_vert(ctx, e2);

	if (wc2_cull_all(ctx))
		return;
	if (wctx->unfilled && wc2_unfilled(ctx, (const GLuint[]) { e0, e1, e2 }, 3))
		return;
	wc2_cmd_space(wctx, 3 * WC2_VERTEX_WORDS + 2);
	wc2_prim_begin(wctx, WC2_BEGIN_TRIANGLES);
	wc2_emit_vertex(wctx, v0->pos, v0->color, wctx->tc_size ? v0->tc : NULL);
	wc2_emit_vertex(wctx, v1->pos, v1->color, wctx->tc_size ? v1->tc : NULL);
	wc2_emit_vertex(wctx, v2->pos, v2->color, wctx->tc_size ? v2->tc : NULL);
}

/* two triangles ending in the provoking vertex 3 */
static void wc2_quad(struct gl_context *ctx, GLuint e0, GLuint e1, GLuint e2, GLuint e3)
{
	struct wc2_context *wctx = wc2_context(ctx);
	const struct wc2_vertex *v0 = wc2_vert(ctx, e0), *v1 = wc2_vert(ctx, e1);
	const struct wc2_vertex *v2 = wc2_vert(ctx, e2), *v3 = wc2_vert(ctx, e3);

	if (wc2_cull_all(ctx))
		return;
	if (wctx->unfilled && wc2_unfilled(ctx, (const GLuint[]) { e0, e1, e2, e3 }, 4))
		return;
	wc2_cmd_space(wctx, 6 * WC2_VERTEX_WORDS + 2);
	wc2_prim_begin(wctx, WC2_BEGIN_TRIANGLES);
	wc2_emit_vertex(wctx, v0->pos, v0->color, wctx->tc_size ? v0->tc : NULL);
	wc2_emit_vertex(wctx, v1->pos, v1->color, wctx->tc_size ? v1->tc : NULL);
	wc2_emit_vertex(wctx, v3->pos, v3->color, wctx->tc_size ? v3->tc : NULL);
	wc2_emit_vertex(wctx, v1->pos, v1->color, wctx->tc_size ? v1->tc : NULL);
	wc2_emit_vertex(wctx, v2->pos, v2->color, wctx->tc_size ? v2->tc : NULL);
	wc2_emit_vertex(wctx, v3->pos, v3->color, wctx->tc_size ? v3->tc : NULL);
}

static void wc2_line(struct gl_context *ctx, GLuint e0, GLuint e1)
{
	struct wc2_context *wctx = wc2_context(ctx);
	const struct wc2_vertex *v0 = wc2_vert(ctx, e0), *v1 = wc2_vert(ctx, e1);

	wc2_cmd_space(wctx, 2 * WC2_VERTEX_WORDS + 2);
	wc2_prim_begin(wctx, WC2_BEGIN_LINES);
	wc2_emit_vertex(wctx, v0->pos, v0->color, wctx->tc_size ? v0->tc : NULL);
	wc2_emit_vertex(wctx, v1->pos, v1->color, wctx->tc_size ? v1->tc : NULL);
}

static const uint32_t wc2_prim_code[GL_POLYGON + 1];

/*
 * Point size between primitives (FEATURES-NOTES 11.2): g1[3] = rounded
 * size - 1 and GA 0x210 = size / 2; the hardware has no size attribute.
 */
static void wc2_point_size(struct wc2_context *wctx, uint32_t g13, uint32_t half)
{
	wc2_cmd_space(wctx, 12);
	wc2_prim_end(wctx);
	wc2_out(wctx, WC2_RAST(6));
	wc2_out(wctx, 0x5b000002);
	wc2_out(wctx, 0x5a000000);
	wc2_out(wctx, 0x61000008);
	wc2_out(wctx, g13);
	wc2_out(wctx, 0x5a000001);
	wc2_out(wctx, 0x5b000001);
	wc2_out(wctx, 0x1c421002);
	wc2_out(wctx, half);
	wc2_out(wctx, 0x0000000c);
}

/* a point sprite: a quad of the point's pixel size in clip space, texcoords replaced on unit 0 */
static void wc2_sprite(struct gl_context *ctx, const struct wc2_vertex *v, GLfloat size)
{
	struct wc2_context *wctx = wc2_context(ctx);
	const struct gl_viewport_attrib *vp = &ctx->ViewportArray[0];
	GLfloat dx = size * v->pos[3] / vp->Width, dy = size * v->pos[3] / vp->Height;
	bool replace = ctx->Point.CoordReplace & 1;
	bool lower = ctx->Point.SpriteOrigin == GL_LOWER_LEFT;
	static const GLfloat cx[4] = { -1, 1, 1, -1 }, cy[4] = { -1, -1, 1, 1 };
	unsigned k;

	wc2_cmd_space(wctx, 4 * WC2_VERTEX_WORDS + 2);
	wc2_prim_begin(wctx, wc2_prim_code[GL_QUADS]);
	for (k = 0; k < 4; k++) {
		GLfloat pos[4] = { v->pos[0] + cx[k] * dx, v->pos[1] + cy[k] * dy, v->pos[2], v->pos[3] };
		GLfloat tc[4];

		memcpy(tc, v->tc, sizeof(tc));
		if (replace) {
			tc[0] = cx[k] > 0;
			tc[1] = lower ? cy[k] > 0 : cy[k] < 0;
		}
		wc2_emit_vertex(wctx, pos, v->color, wctx->tc_size ? tc : NULL);
	}
}

/*
 * Points with the state's size, or with Mesa's attenuated sizes in runs of
 * equal hardware size (alpha faded below the threshold, GL 1.4), or as
 * sprites.
 */
static void wc2_points(struct gl_context *ctx, GLuint first, GLuint last)
{
	struct wc2_context *wctx = wc2_context(ctx);
	struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
	const GLubyte *clipmask = VB->ClipMask;
	const GLvector4f *psz = VB->AttribPtr[_TNL_ATTRIB_POINTSIZE];
	bool att = ctx->Point._Attenuated, sized = false;
	uint32_t cur = ~0u;
	GLuint i;

	for (i = first; i < last; i++) {
		const struct wc2_vertex *v = wc2_vert(ctx, i);
		uint32_t color = v->color;
		GLfloat size = ctx->Point.Size;

		if (clipmask[i])
			continue;
		if (att) {
			size = psz->data[i][0];
			if (size < ctx->Point.Threshold) {
				GLfloat f = size / ctx->Point.Threshold;
				GLuint a = (GLuint)((color >> 24) * f * f + 0.5f);

				color = (color & 0x00ffffff) | MIN2(a, 255u) << 24;
				size = ctx->Point.Threshold;
			}
		}
		size = CLAMP(size, 1.0f, 255.0f);
		if (ctx->Point.PointSprite) {
			wc2_sprite(ctx, v, size);
			continue;
		}
		if (att && (uint32_t)(size + 0.5f) != cur) {
			cur = (uint32_t)(size + 0.5f);
			wc2_point_size(wctx, cur - 1, fui(size * 0.5f));
			sized = true;
		}
		wc2_cmd_space(wctx, WC2_VERTEX_WORDS + 2);
		wc2_prim_begin(wctx, WC2_BEGIN_POINTS);
		wc2_emit_vertex(wctx, v->pos, color, wctx->tc_size ? v->tc : NULL);
	}
	/* the state's size again */
	if (sized)
		wc2_point_size(wctx, wctx->hw.g1[3], wctx->hw.point);
}

/* GA begin codes of the GL modes (ICD-NOTES) */
static const uint32_t wc2_prim_code[GL_POLYGON + 1] = {
	[GL_POINTS] = 0x62810300,
	[GL_LINES] = 0x62811315,
	[GL_LINE_LOOP] = 0x62812321,
	[GL_LINE_STRIP] = 0x62813321,
	[GL_TRIANGLES] = 0x6201433a,
	[GL_TRIANGLE_STRIP] = 0x61815342,
	[GL_TRIANGLE_FAN] = 0x61816252,
	[GL_QUADS] = 0x6201736f,
	[GL_QUAD_STRIP] = 0x61818377,
	[GL_POLYGON] = 0x62019252,
};

/* Mesa's arrays of the vertex buffer as the GA takes them */
struct wc2_arrays {
	const GLubyte *pos, *col, *tc;
	GLuint pos_stride, col_stride, tc_stride;
	unsigned pos_size, col_size, tc_size;
	const GLuint *elts;
	bool combined;		/* per-vertex colour or texcoords: combined layouts */
	unsigned pos_words;	/* 4 clip-space xyzw, 3 object-space xyz with w = 1 */
	const GLubyte *nrm;	/* per-vertex normals of GA lighting */
	GLuint nrm_stride;
	const GLboolean *edge;	/* edge flags of GA polygon modes */
};

/* the current edge flag before vertex e, on change (FEATURES-NOTES 5) */
static inline unsigned wc2_edge(struct wc2_context *wctx, const struct wc2_arrays *a, GLuint e,
				uint32_t *cmd, unsigned c, int *hdr)
{
	int flag = a->edge[e] != 0;

	if (flag == wctx->edge)
		return c;
	cmd[c++] = WC2_ATTR_EDGE;
	cmd[c++] = flag;
	wctx->edge = flag;
	*hdr = -1;
	return c;
}

static inline uint32_t wc2_pos_layout(const struct wc2_arrays *a)
{
	return a->pos_words == 3 ? 0x0004 : WC2_LAYOUT_XYZW;
}

static inline uint32_t wc2_pack_color(const GLfloat *c, unsigned size)
{
	GLubyte r, g, b, a = 0xff;

	UNCLAMPED_FLOAT_TO_UBYTE(r, c[0]);
	UNCLAMPED_FLOAT_TO_UBYTE(g, c[1]);
	UNCLAMPED_FLOAT_TO_UBYTE(b, c[2]);
	if (size > 3)
		UNCLAMPED_FLOAT_TO_UBYTE(a, c[3]);
	return (uint32_t)a << 24 | b << 16 | g << 8 | r;
}

/*
 * Vertices with per-vertex colour or texture coordinates in the combined
 * layouts (FEATURES-NOTES 9): texcoords, ABGR8, x y z w in one 74 packet.
 */
static void wc2_combined_verts(struct wc2_context *wctx, const struct wc2_arrays *a, GLuint i,
			       GLuint n)
{
	uint32_t *cmd = wctx->cmd, hdr_word;
	unsigned c = wctx->cmd_count, tcn = a->tc ? wctx->tc_size : 0, k;
	int hdr = -1;

	hdr_word = WC2_VTX_ROUTINE(wctx->vtx_word) |
		   (WC2_LAYOUT_TC(tcn) | WC2_LAYOUT_ABGR8 | (a->nrm ? WC2_LAYOUT_NORMAL : 0) |
		    wc2_pos_layout(a)) << 8;
	for (; n; n--, i++) {
		GLuint e = a->elts ? a->elts[i] : i;
		const GLfloat *p = (const GLfloat *)(a->pos + e * a->pos_stride);

		if (a->edge)
			c = wc2_edge(wctx, a, e, cmd, c, &hdr);
		if (hdr >= 0 && (cmd[hdr] & 0x1ff) < wctx->vtx_max) {
			cmd[hdr]++;
		} else {
			hdr = c;
			cmd[c++] = hdr_word | 1;
		}
		if (tcn) {
			const GLfloat *t = (const GLfloat *)(a->tc + e * a->tc_stride);

			for (k = 0; k < tcn; k++)
				cmd[c++] = fui(k < a->tc_size ? t[k] : k == 3 ? 1.0f : 0.0f);
		}
		cmd[c++] = wc2_pack_color((const GLfloat *)(a->col + e * a->col_stride), a->col_size);
		if (a->nrm) {
			const GLfloat *nv = (const GLfloat *)(a->nrm + e * a->nrm_stride);

			cmd[c++] = fui(nv[0]);
			cmd[c++] = fui(nv[1]);
			cmd[c++] = fui(nv[2]);
		}
		cmd[c++] = fui(p[0]);
		cmd[c++] = a->pos_size > 1 ? fui(p[1]) : 0;
		cmd[c++] = a->pos_size > 2 ? fui(p[2]) : 0;
		if (a->pos_words == 4)
			cmd[c++] = a->pos_size > 3 ? fui(p[3]) : fui(1.0f);
	}
	wctx->cmd_count = c;
	/* the attributes of the last vertex are the GA's current ones; not tracked */
	wctx->vtx_hdr = -1;
	wctx->color_valid = false;
	wctx->tc_valid = false;
}

static void wc2_fast_verts_attr(struct wc2_context *wctx, const struct wc2_arrays *a, GLuint i,
				GLuint n);

/* vertices i..i+n-1 with their changed attributes; the caller reserved the space */
static void wc2_fast_verts(struct wc2_context *wctx, const struct wc2_arrays *a, GLuint i, GLuint n)
{
	if (a->combined) {
		wc2_combined_verts(wctx, a, i, n);
		return;
	}
	wc2_fast_verts_attr(wctx, a, i, n);
}

/* constant colour and no texture: one colour attribute, xyzw batches */
static void wc2_fast_verts_attr(struct wc2_context *wctx, const struct wc2_arrays *a, GLuint i,
				GLuint n)
{
	uint32_t *cmd = wctx->cmd, hdr_word;
	unsigned c = wctx->cmd_count;
	int hdr = wctx->vtx_hdr;

	hdr_word = WC2_VTX_ROUTINE(wctx->vtx_word) | wc2_pos_layout(a) << 8;
	for (; n; n--, i++) {
		GLuint e = a->elts ? a->elts[i] : i;
		const GLfloat *p = (const GLfloat *)(a->pos + e * a->pos_stride);

		if (a->tc) {
			const GLfloat *t = (const GLfloat *)(a->tc + e * a->tc_stride);
			GLfloat tc[4] = { t[0], 0.0f, 0.0f, 1.0f };
			unsigned k;

			for (k = 1; k < a->tc_size; k++)
				tc[k] = t[k];
			if (!wctx->tc_valid || tc[0] != wctx->tc[0] || tc[1] != wctx->tc[1] ||
			    (wctx->tc_size > 2 && tc[2] != wctx->tc[2]) ||
			    (wctx->tc_size > 3 && tc[3] != wctx->tc[3])) {
				cmd[c++] = WC2_ATTR_TEX(wctx->tc_size);
				for (k = 0; k < wctx->tc_size; k++)
					cmd[c++] = fui(tc[k]);
				memcpy(wctx->tc, tc, sizeof(tc));
				wctx->tc_valid = true;
				hdr = -1;
			}
		}
		{
			uint32_t col = wc2_pack_color((const GLfloat *)(a->col + e * a->col_stride),
						      a->col_size);

			if (!wctx->color_valid || col != wctx->color) {
				cmd[c++] = WC2_ATTR_COLOR_UB;
				cmd[c++] = col;
				wctx->color = col;
				wctx->color_valid = true;
				hdr = -1;
			}
		}
		if (a->edge)
			c = wc2_edge(wctx, a, e, cmd, c, &hdr);
		if (hdr >= 0 && (cmd[hdr] & 0x1ff) < wctx->vtx_max && (cmd[hdr] & ~0x1ffu) == hdr_word) {
			cmd[hdr]++;
		} else {
			hdr = c;
			cmd[c++] = hdr_word | 1;
		}
		cmd[c++] = fui(p[0]);
		cmd[c++] = a->pos_size > 1 ? fui(p[1]) : 0;
		cmd[c++] = a->pos_size > 2 ? fui(p[2]) : 0;
		if (a->pos_words == 4)
			cmd[c++] = a->pos_size > 3 ? fui(p[3]) : fui(1.0f);
	}
	wctx->cmd_count = c;
	wctx->vtx_hdr = hdr;
}

/* one GL primitive, in pieces with the strip or fan vertices repeated if the buffer is too short */
static void wc2_fast_prim(struct wc2_context *wctx, const struct wc2_arrays *a, GLenum mode,
			  GLuint start, GLuint count)
{
	GLuint max = wctx->cmd_size / 2 / WC2_VERTEX_WORDS, keep = 0, n;
	bool list = mode == GL_POINTS || mode == GL_LINES || mode == GL_TRIANGLES || mode == GL_QUADS;
	bool fan = mode == GL_TRIANGLE_FAN || mode == GL_POLYGON;

	switch (mode) {
	case GL_LINES:
	case GL_TRIANGLE_STRIP:
	case GL_QUAD_STRIP:
		max &= ~1u;
		break;
	case GL_TRIANGLES:
		max -= max % 3;
		break;
	case GL_QUADS:
		max &= ~3u;
		break;
	}
	if (mode == GL_LINE_STRIP || fan)
		keep = 1;
	else if (mode == GL_TRIANGLE_STRIP || mode == GL_QUAD_STRIP)
		keep = 2;
	/* a loop that needs pieces is a strip closed by a line */
	if (mode == GL_LINE_LOOP && count > max) {
		wc2_fast_prim(wctx, a, GL_LINE_STRIP, start, count);
		wc2_prim_end(wctx);
		wc2_cmd_space(wctx, 2 * WC2_VERTEX_WORDS + 2);
		wc2_prim_begin(wctx, wc2_prim_code[GL_LINES]);
		wc2_fast_verts(wctx, a, start + count - 1, 1);
		wc2_fast_verts(wctx, a, start, 1);
		return;
	}
	/* n: the next vertex not sent; later pieces repeat the last keep vertices (and v0 of fans) */
	for (n = 0; n < count; ) {
		GLuint first = n ? n - keep : 0, todo = MIN2(count - first, max - (fan && n));

		if (!list)
			wc2_prim_end(wctx);
		wc2_cmd_space(wctx, (todo + 1) * WC2_VERTEX_WORDS + 2);
		/* strips and fans always start a new primitive */
		wc2_prim_begin(wctx, wc2_prim_code[mode]);
		if (fan && n)
			wc2_fast_verts(wctx, a, start, 1);
		wc2_fast_verts(wctx, a, start + first, todo);
		n = first + todo;
	}
	if (!list)
		wc2_prim_end(wctx);
}

static void wc2_render_start(struct gl_context *ctx);
static void wc2_set_vertex_format(struct gl_context *ctx);
static void wc2_draw_arrays(struct gl_context *ctx, struct wc2_arrays *a);

/*
 * Vertex buffers go to the GA as GL primitives straight from Mesa's arrays;
 * the GA clips them.  Fallbacks and user clip planes take the render stage.
 */
static GLboolean wc2_run_render(struct gl_context *ctx, struct tnl_pipeline_stage *stage)
{
	struct wc2_context *wctx = wc2_context(ctx);
	struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
	struct wc2_arrays a = { 0 };
	GLuint i;

	/* the microcode clips to the view volume (XVR-500); user planes take Mesa's clipper */
	if (wctx->fallback || wctx->unfilled || ctx->RenderMode != GL_RENDER ||
	    VB->ClipOrMask & CLIP_USER_BIT)
		return GL_TRUE;
	/* partial loops, and attenuated or sprite points (wc2_points) take the render stage */
	for (i = 0; i < VB->PrimitiveCount; i++)
		if ((VB->Primitive[i].mode == GL_LINE_LOOP &&
		     (!VB->Primitive[i].begin || !VB->Primitive[i].end)) ||
		    (VB->Primitive[i].mode == GL_POINTS &&
		     (ctx->Point._Attenuated || ctx->Point.PointSprite)))
			return GL_TRUE;
	wc2_render_start(ctx);
	a.pos = (const GLubyte *)VB->ClipPtr->data;
	a.pos_stride = VB->ClipPtr->stride;
	a.pos_size = VB->ClipPtr->size;
	a.pos_words = 4;
	wc2_draw_arrays(ctx, &a);
	return GL_FALSE;
}

/* colour, texture coordinates and the primitives of the VB; a.pos is set */
static void wc2_draw_arrays(struct gl_context *ctx, struct wc2_arrays *a_)
{
	struct wc2_context *wctx = wc2_context(ctx);
	struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
	struct wc2_arrays a = *a_;
	GLuint i;

	a.col = (const GLubyte *)VB->AttribPtr[_TNL_ATTRIB_COLOR0]->data;
	a.col_stride = VB->AttribPtr[_TNL_ATTRIB_COLOR0]->stride;
	a.col_size = VB->AttribPtr[_TNL_ATTRIB_COLOR0]->size;
	if (wctx->tc_size) {
		a.tc = (const GLubyte *)VB->AttribPtr[_TNL_ATTRIB_TEX0]->data;
		a.tc_stride = VB->AttribPtr[_TNL_ATTRIB_TEX0]->stride;
		a.tc_size = VB->AttribPtr[_TNL_ATTRIB_TEX0]->size;
	}
	a.elts = VB->Elts;
	/* GA lighting: per-vertex normals in the packets, a constant one as the current normal */
	if (wctx->hw.tcl && ctx->Light.Enabled) {
		const GLvector4f *n = VB->AttribPtr[_TNL_ATTRIB_NORMAL];

		if (n->stride) {
			a.nrm = (const GLubyte *)n->data;
			a.nrm_stride = n->stride;
		} else {
			wc2_cmd_space(wctx, 4);
			wc2_out(wctx, WC2_ATTR_NORMAL);
			wc2_out(wctx, fui(n->data[0][0]));
			wc2_out(wctx, fui(n->data[0][1]));
			wc2_out(wctx, fui(n->data[0][2]));
			wctx->vtx_hdr = -1;
		}
	}
	a.combined = a.tc || a.col_stride || a.nrm;
	if (wctx->hw.tcl && wctx->unfilled)
		a.edge = VB->EdgeFlag;
	for (i = 0; i < VB->PrimitiveCount; i++) {
		const struct _mesa_prim *prim = &VB->Primitive[i];

		if (!prim->count || prim->mode > GL_POLYGON)
			continue;
		if (prim->mode >= GL_TRIANGLES && wc2_cull_all(ctx))
			continue;
		wc2_fast_prim(wctx, &a, prim->mode, prim->start, prim->count);
	}
	/* the ICD leaves the edge flag set after the primitive */
	if (a.edge && wctx->edge == 0) {
		wc2_cmd_space(wctx, 2);
		wc2_out(wctx, WC2_ATTR_EDGE);
		wc2_out(wctx, 1);
		wctx->edge = 1;
	}
}


/*
 * Object-space vertices with the GA's transform, lighting, texgen and
 * clipping (TCL-NOTES 10): Mesa's TNL stages are skipped.  A VB the GA
 * cannot draw suspends TCL, so the state goes back to clip-space selectors.
 */
static GLboolean wc2_run_tcl(struct gl_context *ctx, struct tnl_pipeline_stage *stage)
{
	struct wc2_context *wctx = wc2_context(ctx);
	struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
	const GLvector4f *pos = VB->AttribPtr[_TNL_ATTRIB_POS];
	struct wc2_arrays a = { 0 };
	bool ok;

	if (!wctx->tcl_capable || wctx->fallback)
		return GL_TRUE;
	ok = wc2_tcl_vb_ok(ctx);
	if (ok == wctx->tcl_suspend) {
		wctx->tcl_suspend = !ok;
		wc2_update_hw_state(ctx);
	}
	if (!ok || !wctx->hw.tcl)
		return GL_TRUE;
	wc2_set_vertex_format(ctx);
	wc2_emit_state(wctx);
	wc2_tcl_emit(ctx, true);
	a.pos = (const GLubyte *)pos->data;
	a.pos_stride = pos->stride;
	a.pos_size = pos->size;
	a.pos_words = pos->size > 3 ? 4 : 3;
	wc2_draw_arrays(ctx, &a);
	return GL_FALSE;
}

static const struct tnl_pipeline_stage wc2_tcl_stage = {
	"wildcat2 tcl",
	NULL,
	NULL,
	NULL,
	NULL,
	wc2_run_tcl,
};

static const struct tnl_pipeline_stage wc2_render_stage = {
	"wildcat2 render",
	NULL,
	NULL,
	NULL,
	NULL,
	wc2_run_render,
};

static const struct tnl_pipeline_stage *wc2_pipeline[] = {
	&wc2_tcl_stage,
	&_tnl_vertex_transform_stage,
	&_tnl_normal_transform_stage,
	&_tnl_lighting_stage,
	&_tnl_texgen_stage,
	&_tnl_texture_transform_stage,
	&_tnl_point_attenuation_stage,
	&_tnl_vertex_program_stage,
	&_tnl_fog_coordinate_stage,
	&wc2_render_stage,
	&_tnl_render_stage,
	NULL,
};

static void wc2_render_start(struct gl_context *ctx)
{
	struct wc2_context *wctx = wc2_context(ctx);
	struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;

	VB->AttribPtr[_TNL_ATTRIB_POS] = VB->ClipPtr;
	wc2_set_vertex_format(ctx);
	wc2_emit_state(wctx);
	wc2_tcl_emit(ctx, false);
}

static void wc2_render_finish(struct gl_context *ctx)
{
}

static void wc2_render_primitive(struct gl_context *ctx, GLenum prim)
{
}

static void wc2_set_render_funcs(struct gl_context *ctx)
{
	TNLcontext *tnl = TNL_CONTEXT(ctx);

	tnl->Driver.Render.Start = wc2_render_start;
	tnl->Driver.Render.Finish = wc2_render_finish;
	tnl->Driver.Render.PrimitiveNotify = wc2_render_primitive;
	tnl->Driver.Render.ResetLineStipple = _swrast_ResetLineStipple;
	tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
	tnl->Driver.Render.CopyPV = _tnl_copy_pv;
	tnl->Driver.Render.Interp = _tnl_interp;
	tnl->Driver.Render.Points = wc2_points;
	tnl->Driver.Render.Line = wc2_line;
	tnl->Driver.Render.Triangle = wc2_triangle;
	tnl->Driver.Render.Quad = wc2_quad;
	tnl->Driver.Render.ClippedLine = wc2_line;
	tnl->Driver.Render.ClippedPolygon = _tnl_RenderClippedPolygon;
	tnl->Driver.Render.PrimTabVerts = _tnl_render_tab_verts;
	tnl->Driver.Render.PrimTabElts = _tnl_render_tab_elts;
}

void wc2_init_tri_funcs(struct gl_context *ctx)
{
	_tnl_destroy_pipeline(ctx);
	_tnl_install_pipeline(ctx, wc2_pipeline);
	wc2_set_render_funcs(ctx);
	_tnl_need_projected_coords(ctx, GL_FALSE);
	wc2_context(ctx)->vertex_size = 0;
}

/* swrast draws while any state needs it; swsetup wants projected coordinates */
void wc2_tris_fallback(struct gl_context *ctx, bool on)
{
	struct wc2_context *wctx = wc2_context(ctx);

	if (on) {
		wc2_cmd_flush(wctx);
		_swsetup_Wakeup(ctx);
		_tnl_need_projected_coords(ctx, GL_TRUE);
	} else {
		_swrast_flush(ctx);
		wc2_set_render_funcs(ctx);
		_tnl_need_projected_coords(ctx, GL_FALSE);
		_tnl_invalidate_vertex_state(ctx, ~0);
		_tnl_invalidate_vertices(ctx, ~0);
		wctx->vertex_size = 0;
	}
}
