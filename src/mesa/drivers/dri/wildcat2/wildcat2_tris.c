// SPDX-License-Identifier: MIT
/*
 * 3Dlabs Wildcat II primitives: Mesa transforms, lights and clips; the GA
 * gets clip space positions (identity matrices) and does the divide and
 * viewport, so colours stay perspective correct.
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#include "main/context.h"
#include "main/macros.h"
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

#define WC2_VERTEX_WORDS	12	/* colour and texture attributes + one vertex packet */

static void wc2_triangle(struct gl_context *ctx, GLuint e0, GLuint e1, GLuint e2)
{
	struct wc2_context *wctx = wc2_context(ctx);
	const struct wc2_vertex *v0 = wc2_vert(ctx, e0), *v1 = wc2_vert(ctx, e1), *v2 = wc2_vert(ctx, e2);

	if (wc2_cull_all(ctx))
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
};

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

/* vertices i..i+n-1 with their changed attributes; the caller reserved the space */
static void wc2_fast_verts(struct wc2_context *wctx, const struct wc2_arrays *a, GLuint i, GLuint n)
{
	uint32_t *cmd = wctx->cmd;
	unsigned c = wctx->cmd_count;
	int hdr = wctx->vtx_hdr;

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
		if (hdr >= 0 && (cmd[hdr] & 0xff) < WC2_VTX_MAX) {
			cmd[hdr]++;
		} else {
			hdr = c;
			cmd[c++] = wctx->vtx_word | 1;
		}
		cmd[c++] = fui(p[0]);
		cmd[c++] = fui(p[1]);
		cmd[c++] = a->pos_size > 2 ? fui(p[2]) : 0;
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
	for (n = 0; n < count; ) {
		GLuint todo = MIN2(count - n, max), first = n ? n - keep : 0;

		if (n && first + todo > count)
			todo = count - first;
		if (!list)
			wc2_prim_end(wctx);
		wc2_cmd_space(wctx, (todo + 1) * WC2_VERTEX_WORDS + 2);
		/* strips and fans always start a new primitive */
		wc2_prim_begin(wctx, wc2_prim_code[mode]);
		if (fan && n) {
			wc2_fast_verts(wctx, a, start, 1);
			wc2_fast_verts(wctx, a, start + first, todo - 1);
			n = first + todo - 1;
		} else {
			wc2_fast_verts(wctx, a, start + first, todo);
			n = first + todo;
		}
		if (n >= count || todo <= keep)
			break;
	}
	if (!list)
		wc2_prim_end(wctx);
}

static void wc2_render_start(struct gl_context *ctx);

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
	if (wctx->fallback || ctx->RenderMode != GL_RENDER || VB->ClipOrMask & CLIP_USER_BIT)
		return GL_TRUE;
	for (i = 0; i < VB->PrimitiveCount; i++)
		if (VB->Primitive[i].mode == GL_LINE_LOOP &&
		    (!VB->Primitive[i].begin || !VB->Primitive[i].end))
			return GL_TRUE;
	wc2_render_start(ctx);
	a.pos = (const GLubyte *)VB->ClipPtr->data;
	a.pos_stride = VB->ClipPtr->stride;
	a.pos_size = VB->ClipPtr->size;
	a.col = (const GLubyte *)VB->AttribPtr[_TNL_ATTRIB_COLOR0]->data;
	a.col_stride = VB->AttribPtr[_TNL_ATTRIB_COLOR0]->stride;
	a.col_size = VB->AttribPtr[_TNL_ATTRIB_COLOR0]->size;
	if (wctx->tc_size) {
		a.tc = (const GLubyte *)VB->AttribPtr[_TNL_ATTRIB_TEX0]->data;
		a.tc_stride = VB->AttribPtr[_TNL_ATTRIB_TEX0]->stride;
		a.tc_size = VB->AttribPtr[_TNL_ATTRIB_TEX0]->size;
	}
	a.elts = VB->Elts;
	for (i = 0; i < VB->PrimitiveCount; i++) {
		const struct _mesa_prim *prim = &VB->Primitive[i];

		if (!prim->count || prim->mode > GL_POLYGON)
			continue;
		if (prim->mode >= GL_TRIANGLES && wc2_cull_all(ctx))
			continue;
		wc2_fast_prim(wctx, &a, prim->mode, prim->start, prim->count);
	}
	return GL_FALSE;
}

static const struct tnl_pipeline_stage wc2_render_stage = {
	"wildcat2 render",
	NULL,
	NULL,
	NULL,
	NULL,
	wc2_run_render,
};

static const struct tnl_pipeline_stage *wc2_pipeline[] = {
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
