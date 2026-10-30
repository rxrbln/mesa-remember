// SPDX-License-Identifier: MIT
/*
 * 3Dlabs Wildcat II primitives: Mesa transforms, lights and clips; the GA
 * gets clip space positions (identity matrices) and does the divide and
 * viewport, so colours stay perspective correct.
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#include "main/context.h"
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

	if (wctx->hw.tex) {
		size = VB->AttribPtr[_TNL_ATTRIB_TEX0]->size > 2 ? 4 : 2;
		map[n].attrib = _TNL_ATTRIB_TEX0;
		map[n].format = size == 4 ? EMIT_4F : EMIT_2F;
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

/* signed area in normalized device coordinates */
static GLfloat wc2_area(const struct wc2_vertex *a, const struct wc2_vertex *b,
			const struct wc2_vertex *c)
{
	GLfloat ax = a->pos[0] / a->pos[3], ay = a->pos[1] / a->pos[3];
	GLfloat bx = b->pos[0] / b->pos[3], by = b->pos[1] / b->pos[3];
	GLfloat cx = c->pos[0] / c->pos[3], cy = c->pos[1] / c->pos[3];

	return (ax - cx) * (by - cy) - (ay - cy) * (bx - cx);
}

static bool wc2_culled(struct gl_context *ctx, GLfloat area)
{
	bool front;

	if (!ctx->Polygon.CullFlag)
		return false;
	if (ctx->Polygon.CullFaceMode == GL_FRONT_AND_BACK)
		return true;
	front = (area > 0.0f) == (ctx->Polygon.FrontFace == GL_CCW);
	return ctx->Polygon.CullFaceMode == GL_FRONT ? front : !front;
}

#define WC2_VERTEX_WORDS	12	/* colour and texture attributes + one vertex packet */

static void wc2_triangle(struct gl_context *ctx, GLuint e0, GLuint e1, GLuint e2)
{
	struct wc2_context *wctx = wc2_context(ctx);
	const struct wc2_vertex *v0 = wc2_vert(ctx, e0), *v1 = wc2_vert(ctx, e1), *v2 = wc2_vert(ctx, e2);

	if (wc2_culled(ctx, wc2_area(v0, v1, v2)))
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

	if (wc2_culled(ctx, wc2_area(v0, v1, v2) + wc2_area(v0, v2, v3)))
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

static void wc2_points(struct gl_context *ctx, GLuint first, GLuint last)
{
	struct wc2_context *wctx = wc2_context(ctx);
	const GLubyte *clipmask = TNL_CONTEXT(ctx)->vb.ClipMask;
	GLuint i;

	for (i = first; i < last; i++) {
		const struct wc2_vertex *v = wc2_vert(ctx, i);

		if (clipmask[i])
			continue;
		wc2_cmd_space(wctx, WC2_VERTEX_WORDS + 2);
		wc2_prim_begin(wctx, WC2_BEGIN_POINTS);
		wc2_emit_vertex(wctx, v->pos, v->color, wctx->tc_size ? v->tc : NULL);
	}
}

static void wc2_render_start(struct gl_context *ctx)
{
	struct wc2_context *wctx = wc2_context(ctx);
	struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;

	VB->AttribPtr[_TNL_ATTRIB_POS] = VB->ClipPtr;
	wc2_set_vertex_format(ctx);
	wc2_emit_state(wctx);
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
