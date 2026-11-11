// SPDX-License-Identifier: MIT
/*
 * SGI VPro (Odyssey) primitives
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * Immediate primitive packets (3D 11, T): Begin with the GL mode, per
 * vertex the colour (Color4f 0xc580d015), texture coordinates (TexCoord4f
 * 0xc380d025) and the vertex (Vertex4f 0x8080d005), End.  Two paths:
 * - geometry engine: object coordinates with the model-projection blocks
 *   (ody_tcl_stage), for the state ody_tcl_capable accepts;
 * - software transform: tnl's clip coordinates with blocks built for an
 *   identity model-projection, the same depth/fog parameters (odyssey_ge.c).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/macros.h"
#include "main/state.h"
#include "main/arrayobj.h"
#include "main/condrender.h"
#include "vbo/vbo.h"
#include "math/m_xform.h"
#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"
#include "tnl/t_vertex.h"

#include "odyssey_context.h"

/* layout of the software path's vertices (floats) */
#define V_POS		0
#define V_COL		4
#define V_SPEC		8
#define V_TEX		12
#define V_BCOL		16
#define V_BSPEC		20
#define V_SIZE		24

#define ODY_A_TEX	(1 << 0)
#define ODY_A_SPEC	(1 << 1)
#define ODY_A_BACK	(1 << 2)

static inline float ody_clamp01(float c)
{
	return c < 0.0f ? 0.0f : c > 1.0f ? 1.0f : c;
}

/* ---- emission ---- */

static inline unsigned ody_vertex_words(struct gl_context *ctx)
{
	struct ody_context *octx = ody_context(ctx);

	return (ctx->Texture._EnabledCoordUnits ? 15 : 10) +
	       (octx->hw_tcl && octx->hw.ge.lit ? 4 : 0) + (octx->edge_hw || octx->edge_array);
}

/* edge-flag word when the board holds another flag; per-vertex flags: every vertex (T) */
static inline void ody_edge_out(struct ody_context *octx, bool f)
{
	if (octx->edge_every || octx->edgeflag != (int)f) {
		ody_out(octx, ODY_EDGEFLAG(f));
		octx->edgeflag = f;
	}
}

/* the edge flag of the next vertex of an independent triangle, quad or polygon, TRUE in strips and fans */
static inline void ody_edge_vert(struct gl_context *ctx, GLuint e)
{
	struct ody_context *octx = ody_context(ctx);
	bool f;

	if (!octx->edge_prim)
		return;
	if (octx->edge_override >= 0) {
		f = octx->edge_override;
		octx->edge_override = -1;
	} else {
		const struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;

		f = octx->edge_prim == 2 ||
		    (octx->edge_prim == 3 ?
		     ((const GLfloat *)((const GLubyte *)VB->AttribPtr[_TNL_ATTRIB_EDGEFLAG]->data +
					e * VB->AttribPtr[_TNL_ATTRIB_EDGEFLAG]->stride))[0] != 0.0f :
		     VB->EdgeFlag[e]);
	}
	ody_edge_out(octx, f);
}

static inline void ody_out_vertex(struct ody_context *octx, const GLfloat *pos,
				  const GLfloat *col, const GLfloat *tex)
{
	uint32_t *w = octx->cmd + octx->cmd_count;

	w[0] = ODY_COLOR4F;
	w[1] = ody_fui(ody_clamp01(col[0]));
	w[2] = ody_fui(ody_clamp01(col[1]));
	w[3] = ody_fui(ody_clamp01(col[2]));
	w[4] = ody_fui(ody_clamp01(col[3]));
	w += 5;
	if (tex) {
		w[0] = ODY_TEXCOORD4F;
		w[1] = ody_fui(tex[0]);
		w[2] = ody_fui(tex[1]);
		w[3] = ody_fui(tex[2]);
		w[4] = ody_fui(tex[3]);
		w += 5;
	}
	w[0] = ODY_VERTEX4F;
	w[1] = ody_fui(pos[0]);
	w[2] = ody_fui(pos[1]);
	w[3] = ody_fui(octx->sw_unit_z ? (float)ODY_SW_Z : pos[2]);
	w[4] = ody_fui(pos[3]);
	octx->cmd_count = w + 5 - octx->cmd;
}

/* a vertex of the current path: index into the VB / tnl vertex store */
typedef void (*ody_vert_fn)(struct gl_context *ctx, GLuint e);

static void ody_tcl_vert(struct gl_context *ctx, GLuint e);
static void ody_tcl_verts(struct ody_context *octx, const GLuint *elts, GLuint from, GLuint n,
			  unsigned vsize);

static unsigned ody_avail_vertices(struct ody_context *octx, unsigned vsize)
{
	const unsigned used = octx->cmd_count + 8;

	return octx->max_dw > used ? (octx->max_dw - used) / vsize : 0;
}

/*
 * One GL primitive of count vertices (VB indices through elts) as hardware
 * primitives, split where a batch is full.  Pieces repeat what the mode
 * needs: the last vertex of strips and loops, the last two of triangle and
 * quad strips at an even offset (winding), the first vertex of fans and
 * polygons (also the polygon's provoking vertex).
 */
static void ody_emit_prim(struct gl_context *ctx, GLenum mode, const GLuint *elts,
			  GLuint start, GLuint count, ody_vert_fn vert)
{
	struct ody_context *octx = ody_context(ctx);
	const unsigned vsize = ody_vertex_words(ctx);
	const bool fan = mode == GL_TRIANGLE_FAN || mode == GL_POLYGON;
	const GLuint end = start + count;
	unsigned min, piece_min, step, keep;
	GLuint pos = start, v0, k;
	bool first = true, split = false;

#define IDX(i) (elts ? elts[i] : (i))
	switch (mode) {
	case GL_POINTS: min = piece_min = 1; step = 1; keep = 0; break;
	case GL_LINES: min = piece_min = 2; step = 2; keep = 0; break;
	case GL_LINE_STRIP:
	case GL_LINE_LOOP: min = piece_min = 2; step = 1; keep = 1; break;
	case GL_TRIANGLES: min = piece_min = 3; step = 3; keep = 0; break;
	case GL_TRIANGLE_STRIP: min = 3; piece_min = 4; step = 2; keep = 2; break;
	case GL_TRIANGLE_FAN:
	case GL_POLYGON: min = piece_min = 3; step = 1; keep = 1; break;
	case GL_QUADS: min = piece_min = 4; step = 4; keep = 0; break;
	case GL_QUAD_STRIP: min = piece_min = 4; step = 2; keep = 2; break;
	default: return;
	}
	if (count < min)
		return;
	v0 = IDX(start);
	/* FILL with an edge flag array: libGLcore's ArrayElement sends the flag of every vertex */
	if (octx->edge_array)
		octx->edge_prim = 3;
	else if (octx->edge_hw)
		octx->edge_prim = mode == GL_TRIANGLES || mode == GL_QUADS || mode == GL_POLYGON ? 1 :
				  mode >= GL_TRIANGLES ? 2 : 0;

	for (;;) {
		const unsigned extra = fan && !first ? 1 : 0;
		unsigned n = end - pos, avail;

		ody_prim_end(octx);
		avail = ody_avail_vertices(octx, vsize);
		if (avail < piece_min + extra + step && n + extra > avail) {
			ody_cmd_flush(octx);
			avail = ody_avail_vertices(octx, vsize);
		}
		if (n + extra > avail) {
			n = avail - extra;
			n = n < piece_min ? piece_min : piece_min + ((n - piece_min) / step) * step;
			split = true;
		}
		ody_prim_begin(octx, mode == GL_LINE_LOOP && split ? GL_LINE_STRIP : mode);
		/* a split polygon: the edges to and from the repeated first vertex are interior */
		if (vert == ody_tcl_vert && !octx->edge_prim) {
			/* the GE path without edge flags: one pass over the piece */
			if (extra)
				ody_tcl_verts(octx, NULL, v0, 1, vsize);
			ody_tcl_verts(octx, elts, pos, n, vsize);
		} else {
			if (extra) {
				if (octx->edge_prim == 1)
					octx->edge_override = 0;
				vert(ctx, v0);
			}
			for (k = pos; k < pos + n; k++) {
				if (octx->edge_prim == 1 && mode == GL_POLYGON && k == pos + n - 1 &&
				    pos + n < end)
					octx->edge_override = 0;
				vert(ctx, IDX(k));
			}
		}
		ody_prim_end(octx);
		if (pos + n >= end)
			break;
		pos += n - keep;
		first = false;
	}
	if (mode == GL_LINE_LOOP && split) {
		/* closing segment of a loop drawn as strips */
		ody_cmd_space(octx, 3 + 2 * vsize);
		ody_prim_begin(octx, GL_LINES);
		vert(ctx, IDX(end - 1));
		vert(ctx, v0);
		ody_prim_end(octx);
	}
	octx->edge_prim = 0;
#undef IDX
}

/* ---- software transform path: tnl vertices ---- */

static inline GLfloat *ody_sw_vertex(struct gl_context *ctx, GLuint e)
{
	struct tnl_clipspace *vtx = GET_VERTEX_STATE(ctx);

	return (GLfloat *)(vtx->vertex_buf + e * vtx->vertex_size);
}

static void ody_sw_vert(struct gl_context *ctx, GLuint e)
{
	struct ody_context *octx = ody_context(ctx);
	const unsigned attrs = octx->vtx_attrs;
	const GLfloat *v = ody_sw_vertex(ctx, e);
	GLfloat col[4];

	COPY_4V(col, v + V_COL);
	if (attrs & ODY_A_SPEC) {
		col[0] += v[V_SPEC + 0];
		col[1] += v[V_SPEC + 1];
		col[2] += v[V_SPEC + 2];
	}
	ody_cmd_space(octx, 16);
	ody_edge_vert(ctx, e);
	ody_out_vertex(octx, v + V_POS, col, attrs & ODY_A_TEX ? v + V_TEX : NULL);
}

/* one vertex with the colour of pv (flat shading) and the face chosen */
static void ody_sw_vert_face(struct gl_context *ctx, GLuint e, GLuint pv, bool back)
{
	struct ody_context *octx = ody_context(ctx);
	const unsigned attrs = octx->vtx_attrs;
	const GLfloat *v = ody_sw_vertex(ctx, e);
	const GLfloat *c = ody_sw_vertex(ctx, ctx->Light.ShadeModel == GL_FLAT ? pv : e);
	const unsigned col = back && (attrs & ODY_A_BACK) ? V_BCOL : V_COL;
	const unsigned spec = back && (attrs & ODY_A_BACK) ? V_BSPEC : V_SPEC;
	GLfloat rgba[4];

	COPY_4V(rgba, c + col);
	if (attrs & ODY_A_SPEC) {
		rgba[0] += c[spec + 0];
		rgba[1] += c[spec + 1];
		rgba[2] += c[spec + 2];
	}
	ody_cmd_space(octx, 15);
	ody_out_vertex(octx, v + V_POS, rgba, attrs & ODY_A_TEX ? v + V_TEX : NULL);
}

/* an open list primitive of mode with room for n vertices */
static void ody_list_prim(struct ody_context *octx, GLenum mode, unsigned n)
{
	const unsigned vsize = ody_vertex_words(&octx->ctx);

	if (octx->in_prim && octx->prim == mode && ody_cmd_fits(octx, n * vsize + 1))
		return;
	ody_prim_end(octx);
	if (!ody_cmd_fits(octx, n * vsize + 3))
		ody_cmd_flush(octx);
	ody_prim_begin(octx, mode);
}

/* signed area in normalized device coordinates: > 0 counter-clockwise */
static float ody_area(struct gl_context *ctx, const GLuint *e, unsigned n)
{
	float a = 0.0f;
	unsigned i;

	for (i = 0; i < n; i++) {
		const GLfloat *p = ody_sw_vertex(ctx, e[i]) + V_POS;
		const GLfloat *q = ody_sw_vertex(ctx, e[(i + 1) % n]) + V_POS;

		a += p[0] / p[3] * (q[1] / q[3]) - q[0] / q[3] * (p[1] / p[3]);
	}
	return a;
}

/* polygon with software facing: two-sided colours, unfilled modes, culling */
static void ody_sw_polygon(struct gl_context *ctx, const GLuint *e, unsigned n, GLuint pv)
{
	struct ody_context *octx = ody_context(ctx);
	const struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
	const float area = ody_area(ctx, e, n);
	const bool front = (area > 0.0f) == (ctx->Polygon.FrontFace == GL_CCW);
	const GLenum mode = front ? ctx->Polygon.FrontMode : ctx->Polygon.BackMode;
	const bool back = !front && ctx->Light.Enabled && ctx->Light.Model.TwoSide;
	unsigned i;

	if (ctx->Polygon.CullFlag &&
	    (ctx->Polygon.CullFaceMode == GL_FRONT_AND_BACK ||
	     (ctx->Polygon.CullFaceMode == GL_FRONT) == front))
		return;
	if (mode == GL_FILL) {
		ody_prim_end(octx);
		ody_list_prim(octx, GL_POLYGON, n);
		for (i = 0; i < n; i++)
			ody_sw_vert_face(ctx, e[i], pv, back);
		ody_prim_end(octx);
		return;
	}
	for (i = 0; i < n; i++) {
		const GLuint a = e[i], b = e[(i + 1) % n];

		if (VB->EdgeFlag && !VB->EdgeFlag[a])
			continue;
		if (mode == GL_LINE) {
			ody_list_prim(octx, GL_LINES, 2);
			ody_sw_vert_face(ctx, a, pv, back);
			ody_sw_vert_face(ctx, b, pv, back);
		} else {
			ody_list_prim(octx, GL_POINTS, 1);
			ody_sw_vert_face(ctx, a, pv, back);
		}
	}
}

static void ody_sw_points(struct gl_context *ctx, GLuint first, GLuint last)
{
	struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
	GLuint i;

	for (i = first; i < last; i++) {
		const GLuint e = VB->Elts ? VB->Elts[i] : i;

		if (VB->ClipMask[e])
			continue;
		ody_list_prim(ody_context(ctx), GL_POINTS, 1);
		ody_sw_vert(ctx, e);
	}
}

static void ody_sw_line(struct gl_context *ctx, GLuint v0, GLuint v1)
{
	ody_list_prim(ody_context(ctx), GL_LINES, 2);
	ody_sw_vert(ctx, v0);
	ody_sw_vert(ctx, v1);
}

static void ody_sw_triangle(struct gl_context *ctx, GLuint v0, GLuint v1, GLuint v2)
{
	struct ody_context *octx = ody_context(ctx);

	if (octx->tri_flags) {
		const GLuint e[3] = { v0, v1, v2 };

		ody_sw_polygon(ctx, e, 3, v2);
		return;
	}
	ody_list_prim(octx, GL_TRIANGLES, 3);
	ody_sw_vert(ctx, v0);
	ody_sw_vert(ctx, v1);
	ody_sw_vert(ctx, v2);
}

static void ody_sw_quad(struct gl_context *ctx, GLuint v0, GLuint v1, GLuint v2, GLuint v3)
{
	struct ody_context *octx = ody_context(ctx);

	if (octx->tri_flags) {
		const GLuint e[4] = { v0, v1, v2, v3 };

		ody_sw_polygon(ctx, e, 4, v3);
		return;
	}
	ody_list_prim(octx, GL_QUADS, 4);
	ody_sw_vert(ctx, v0);
	ody_sw_vert(ctx, v1);
	ody_sw_vert(ctx, v2);
	ody_sw_vert(ctx, v3);
}

static void ody_sw_clipped_line(struct gl_context *ctx, GLuint v0, GLuint v1)
{
	ody_sw_line(ctx, v0, v1);
}

/* tnl copied the provoking colour into elts[0] for flat shading */
static void ody_sw_clipped_polygon(struct gl_context *ctx, const GLuint *elts, GLuint n)
{
	struct ody_context *octx = ody_context(ctx);
	unsigned i;

	if (n < 3)
		return;
	if (octx->tri_flags) {
		ody_sw_polygon(ctx, elts, n, elts[0]);
		return;
	}
	ody_prim_end(octx);
	ody_list_prim(octx, GL_POLYGON, n);
	for (i = 0; i < n; i++)
		ody_sw_vert(ctx, elts[i]);
	ody_prim_end(octx);
}

/*
 * unclipped primitives in one piece; the mode is the table slot's: tnl's
 * clipped triangle runs pass flags 0 (clip_elt_triangles)
 */
static void ody_sw_render_verts(struct gl_context *ctx, GLuint start, GLuint count, GLuint flags,
				GLenum mode)
{
	struct ody_context *octx = ody_context(ctx);

	if (mode >= GL_TRIANGLES && octx->tri_flags) {
		/* per polygon facing: through the generic tnl decomposition */
		_tnl_render_tab_verts[mode](ctx, start, count, flags);
		return;
	}
	if (mode == GL_LINE_LOOP && !(flags & PRIM_BEGIN)) {
		GLuint i;

		for (i = start + 2; i < count; i++)
			ody_sw_line(ctx, i - 1, i);
		if (flags & PRIM_END)
			ody_sw_line(ctx, count - 1, start);
		return;
	}
	if (mode == GL_LINE_LOOP && !(flags & PRIM_END)) {
		ody_emit_prim(ctx, GL_LINE_STRIP, NULL, start, count - start, ody_sw_vert);
		return;
	}
	ody_emit_prim(ctx, mode, NULL, start, count - start, ody_sw_vert);
}

static void ody_sw_render_elts(struct gl_context *ctx, GLuint start, GLuint count, GLuint flags,
			       GLenum mode)
{
	struct ody_context *octx = ody_context(ctx);
	const GLuint *elts = TNL_CONTEXT(ctx)->vb.Elts;

	if ((mode >= GL_TRIANGLES && octx->tri_flags) ||
	    (mode == GL_LINE_LOOP && (flags & (PRIM_BEGIN | PRIM_END)) != (PRIM_BEGIN | PRIM_END))) {
		_tnl_render_tab_elts[mode](ctx, start, count, flags);
		return;
	}
	ody_emit_prim(ctx, mode, elts, start, count - start, ody_sw_vert);
}

#define ODY_SW_TAB(m)									\
static void ody_sw_verts_##m(struct gl_context *ctx, GLuint s, GLuint c, GLuint f)	\
{											\
	ody_sw_render_verts(ctx, s, c, f, m);						\
}											\
static void ody_sw_elts_##m(struct gl_context *ctx, GLuint s, GLuint c, GLuint f)	\
{											\
	ody_sw_render_elts(ctx, s, c, f, m);						\
}
ODY_SW_TAB(GL_POINTS)
ODY_SW_TAB(GL_LINES)
ODY_SW_TAB(GL_LINE_LOOP)
ODY_SW_TAB(GL_LINE_STRIP)
ODY_SW_TAB(GL_TRIANGLES)
ODY_SW_TAB(GL_TRIANGLE_STRIP)
ODY_SW_TAB(GL_TRIANGLE_FAN)
ODY_SW_TAB(GL_QUADS)
ODY_SW_TAB(GL_QUAD_STRIP)
ODY_SW_TAB(GL_POLYGON)

static tnl_render_func ody_render_tab_verts[GL_POLYGON + 2] = {
	ody_sw_verts_GL_POINTS, ody_sw_verts_GL_LINES, ody_sw_verts_GL_LINE_LOOP,
	ody_sw_verts_GL_LINE_STRIP, ody_sw_verts_GL_TRIANGLES, ody_sw_verts_GL_TRIANGLE_STRIP,
	ody_sw_verts_GL_TRIANGLE_FAN, ody_sw_verts_GL_QUADS, ody_sw_verts_GL_QUAD_STRIP,
	ody_sw_verts_GL_POLYGON,
};
static tnl_render_func ody_render_tab_elts[GL_POLYGON + 2] = {
	ody_sw_elts_GL_POINTS, ody_sw_elts_GL_LINES, ody_sw_elts_GL_LINE_LOOP,
	ody_sw_elts_GL_LINE_STRIP, ody_sw_elts_GL_TRIANGLES, ody_sw_elts_GL_TRIANGLE_STRIP,
	ody_sw_elts_GL_TRIANGLE_FAN, ody_sw_elts_GL_QUADS, ody_sw_elts_GL_QUAD_STRIP,
	ody_sw_elts_GL_POLYGON,
};

static void ody_choose_vertex_format(struct gl_context *ctx)
{
	struct ody_context *octx = ody_context(ctx);
	struct tnl_attr_map map[6];
	unsigned n = 0, attrs = 0;

	if (ctx->Texture._EnabledCoordUnits)
		attrs |= ODY_A_TEX;
	if (ctx->Light.Enabled && ctx->Light.Model.ColorControl == GL_SEPARATE_SPECULAR_COLOR)
		attrs |= ODY_A_SPEC;
	if (ctx->Light.Enabled && ctx->Light.Model.TwoSide)
		attrs |= ODY_A_BACK;

	/* fixed offsets; unused slots stay padding */
	map[n++] = (struct tnl_attr_map){ _TNL_ATTRIB_POS, EMIT_4F, V_POS * 4 };
	map[n++] = (struct tnl_attr_map){ _TNL_ATTRIB_COLOR0, EMIT_4F, V_COL * 4 };
	if (attrs & ODY_A_SPEC)
		map[n++] = (struct tnl_attr_map){ _TNL_ATTRIB_COLOR1, EMIT_4F, V_SPEC * 4 };
	if (attrs & ODY_A_TEX)
		map[n++] = (struct tnl_attr_map){ _TNL_ATTRIB_TEX0, EMIT_4F, V_TEX * 4 };
	if (attrs & ODY_A_BACK) {
		map[n++] = (struct tnl_attr_map){ _TNL_ATTRIB_GENERIC0, EMIT_4F, V_BCOL * 4 };
		map[n++] = (struct tnl_attr_map){ _TNL_ATTRIB_GENERIC1, EMIT_4F, V_BSPEC * 4 };
	}
	if (attrs != octx->vtx_attrs || !(GET_VERTEX_STATE(ctx))->attr_count) {
		_tnl_install_attrs(ctx, map, n, NULL, V_SIZE * 4);
		octx->vtx_attrs = attrs;
	}
}

static void ody_render_start(struct gl_context *ctx)
{
	struct ody_context *octx = ody_context(ctx);
	struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;

	ody_choose_vertex_format(ctx);
	/* tnl's clipper keeps no edge flags: clipped unfilled polygons go through the setup */
	if (octx->edge_hw && VB->ClipOrMask) {
		octx->edge_hw = false;
		octx->tri_flags |= ODY_TRI_UNFILLED;
	}
	VB->AttribPtr[VERT_ATTRIB_POS] = VB->ClipPtr;
	if (octx->vtx_attrs & ODY_A_BACK) {
		VB->AttribPtr[_TNL_ATTRIB_GENERIC0] = VB->BackfaceColorPtr ? VB->BackfaceColorPtr
									  : VB->AttribPtr[_TNL_ATTRIB_COLOR0];
		VB->AttribPtr[_TNL_ATTRIB_GENERIC1] = VB->BackfaceSecondaryColorPtr ?
			VB->BackfaceSecondaryColorPtr : VB->AttribPtr[_TNL_ATTRIB_COLOR1];
	}
	ody_target_drawn(octx);
}

static void ody_render_finish(struct gl_context *ctx)
{
	ody_prim_end(ody_context(ctx));
}

static void ody_reset_line_stipple(struct gl_context *ctx)
{
	/* the line stipple restarts with every hardware primitive */
	ody_prim_end(ody_context(ctx));
}

static void ody_primitive_notify(struct gl_context *ctx, GLenum mode)
{
	ody_context(ctx)->render_prim = mode;
}

static void ody_set_render_funcs(struct gl_context *ctx)
{
	TNLcontext *tnl = TNL_CONTEXT(ctx);

	tnl->Driver.Render.Start = ody_render_start;
	tnl->Driver.Render.Finish = ody_render_finish;
	tnl->Driver.Render.PrimitiveNotify = ody_primitive_notify;
	tnl->Driver.Render.ResetLineStipple = ody_reset_line_stipple;
	tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
	tnl->Driver.Render.CopyPV = _tnl_copy_pv;
	tnl->Driver.Render.Interp = _tnl_interp;
	tnl->Driver.Render.Points = ody_sw_points;
	tnl->Driver.Render.Line = ody_sw_line;
	tnl->Driver.Render.Triangle = ody_sw_triangle;
	tnl->Driver.Render.Quad = ody_sw_quad;
	tnl->Driver.Render.ClippedLine = ody_sw_clipped_line;
	tnl->Driver.Render.ClippedPolygon = ody_sw_clipped_polygon;
	tnl->Driver.Render.PrimTabVerts = ody_render_tab_verts;
	tnl->Driver.Render.PrimTabElts = ody_render_tab_elts;
}

/* ---- geometry engine path ---- */

static inline const GLfloat *ody_vec(const GLvector4f *v, GLuint i)
{
	return (const GLfloat *)((const GLubyte *)v->data + i * v->stride);
}

/*
 * GE path vertex: colour and normal are GE current state like glColor /
 * glNormal, sent when they change within the draw; Vertex3f when w = 1
 * (0x8080cc03, T).  Order colour, normal, texcoord, vertex (gl-light, T).
 */
static inline void ody_tcl_attrs(struct ody_context *octx, const GLfloat *col, const GLfloat *nrm,
				 const GLfloat *tex, const GLfloat *pos)
{
	uint32_t *w = octx->cmd + octx->cmd_count, c[4];
	unsigned k;

	for (k = 0; k < 4; k++)
		c[k] = ody_fui(ody_clamp01(col[k]));
	if (!(octx->vtx_cur & 1) || c[0] != octx->vtx_col[0] || c[1] != octx->vtx_col[1] ||
	    c[2] != octx->vtx_col[2] || c[3] != octx->vtx_col[3]) {
		/* Color3f while the board's alpha is already 1 (GE reference 8, T) */
		const bool opaque = c[3] == ody_fui(1.0f) && (octx->vtx_cur & 1) &&
				    octx->vtx_col[3] == ody_fui(1.0f);

		*w++ = opaque ? ODY_COLOR3F : ODY_COLOR4F;
		for (k = 0; k < (opaque ? 3u : 4u); k++)
			*w++ = c[k];
		memcpy(octx->vtx_col, c, sizeof(c));
		octx->vtx_cur |= 1;
	}
	if (nrm) {
		uint32_t n[3] = { ody_fui(nrm[0]), ody_fui(nrm[1]), ody_fui(nrm[2]) };

		if (!(octx->vtx_cur & 2) || n[0] != octx->vtx_nrm[0] || n[1] != octx->vtx_nrm[1] ||
		    n[2] != octx->vtx_nrm[2]) {
			*w++ = ODY_NORMAL3F;
			for (k = 0; k < 3; k++)
				*w++ = n[k];
			memcpy(octx->vtx_nrm, n, sizeof(n));
			octx->vtx_cur |= 2;
		}
	}
	if (tex && tex[2] == 0.0f && tex[3] == 1.0f) {
		*w++ = ODY_TEXCOORD2F;
		*w++ = ody_fui(tex[0]);
		*w++ = ody_fui(tex[1]);
	} else if (tex) {
		*w++ = ODY_TEXCOORD4F;
		for (k = 0; k < 4; k++)
			*w++ = ody_fui(tex[k]);
	}
	if (pos[3] == 1.0f) {
		*w++ = ODY_VERTEX3F;
		for (k = 0; k < 3; k++)
			*w++ = ody_fui(pos[k]);
	} else {
		*w++ = ODY_VERTEX4F;
		for (k = 0; k < 4; k++)
			*w++ = ody_fui(pos[k]);
	}
	octx->cmd_count = w - octx->cmd;
}

static void ody_tcl_vert(struct gl_context *ctx, GLuint e)
{
	struct ody_context *octx = ody_context(ctx);
	const GLvector4f *vpos = octx->tcl_pos, *vcol = octx->tcl_col, *vtex = octx->tcl_tex;
	const GLfloat *p = ody_vec(vpos, e), *c = ody_vec(vcol, e);
	GLfloat pos[4] = { p[0], p[1], 0.0f, 1.0f }, col[4];

	if (octx->tcl_col_ub) {
		const GLubyte *b = octx->tcl_col_ub + e * octx->tcl_col_ub_stride;
		unsigned k;

		for (k = 0; k < 4; k++)
			col[k] = k < octx->tcl_col_ub_size ? UBYTE_TO_FLOAT(b[k]) : 1.0f;
	} else {
		col[0] = c[0];
		col[1] = c[1];
		col[2] = c[2];
		col[3] = 1.0f;
	}
	GLfloat tex[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

	if (vpos->size > 2)
		pos[2] = p[2];
	if (vpos->size > 3)
		pos[3] = p[3];
	if (!octx->tcl_col_ub && vcol->size > 3)
		col[3] = c[3];
	if (vtex) {
		const GLfloat *t = ody_vec(vtex, e);
		unsigned k;

		for (k = 0; k < vtex->size && k < 4; k++)
			tex[k] = t[k];
	}
	ody_cmd_space(octx, 20);
	/* the edge flag in call order before the attributes (edgeflag-poly, T) */
	ody_edge_vert(ctx, e);
	ody_tcl_attrs(octx, col, octx->tcl_nrm ? ody_vec(octx->tcl_nrm, e) : NULL,
		      vtex ? tex : NULL, pos);
}

/* clamp to [0, 1] on the float's bits (NaN: 0 or 1) */
static inline uint32_t ody_clamp01_bits(uint32_t u)
{
	return (int32_t)u < 0 ? 0 : u > 0x3f800000u ? 0x3f800000u : u;
}

static inline const uint32_t *ody_vecu(const GLvector4f *v, GLuint i)
{
	return (const uint32_t *)((const GLubyte *)v->data + i * v->stride);
}

/*
 * The vertices from..from+n-1 (through elts) of the GE path without edge
 * flags, as ody_tcl_vert, on the attribute words: room once per piece,
 * the colour/normal cache in locals, constant (stride 0) colour and normal
 * looked at for the first vertex only.
 */
static inline __attribute__((always_inline)) void
ody_tcl_verts_t(struct ody_context *octx, const GLuint *elts, GLuint from, GLuint n, unsigned vsize,
		const bool ub, const bool nrm)
{
	const GLvector4f *vp = octx->tcl_pos, *vc = octx->tcl_col, *vt = octx->tcl_tex;
	const GLvector4f *vn = nrm ? octx->tcl_nrm : NULL;
	const GLuint psize = vp->size, csize = vc->size, tsize = vt ? vt->size : 0;
	const bool col_var = vc->stride != 0, nrm_var = vn && vn->stride != 0;
	const uint32_t one = 0x3f800000u;
	unsigned cur = octx->vtx_cur;
	uint32_t c0 = octx->vtx_col[0], c1 = octx->vtx_col[1], c2 = octx->vtx_col[2];
	uint32_t c3 = octx->vtx_col[3];
	uint32_t n0 = octx->vtx_nrm[0], n1 = octx->vtx_nrm[1], n2 = octx->vtx_nrm[2];
	const GLubyte *cub = ub ? octx->tcl_col_ub : NULL;
	const unsigned cub_stride = octx->tcl_col_ub_stride, cub_size = octx->tcl_col_ub_size;
	uint32_t cub_last = octx->vtx_col_ub;
	uint32_t *w;
	GLuint k;

	ody_cmd_space(octx, n * vsize);
	w = octx->cmd + octx->cmd_count;
	for (k = from; k < from + n; k++) {
		const GLuint e = elts ? elts[k] : k;

		if (ub) {
			/* unsigned byte colours as Color4ub, zero-extended bytes (3D 11, T) */
			const GLubyte *c = cub + e * cub_stride;
			const uint32_t a = cub_size > 3 ? c[3] : 0xff;
			const uint32_t packed = c[0] | c[1] << 8 | c[2] << 16 | a << 24;

			if (!(cur & 1) || packed != cub_last) {
				w[0] = ODY_COLOR4UB;
				w[1] = c[0];
				w[2] = c[1];
				w[3] = c[2];
				w[4] = a;
				w += 5;
				cub_last = packed;
				cur |= 1;
			}
		} else if (col_var || !(cur & 1)) {
			const uint32_t *c = ody_vecu(vc, e);
			const uint32_t r = ody_clamp01_bits(c[0]), g = ody_clamp01_bits(c[1]);
			const uint32_t bl = ody_clamp01_bits(c[2]);
			const uint32_t a = csize > 3 ? ody_clamp01_bits(c[3]) : one;

			if (!(cur & 1) || r != c0 || g != c1 || bl != c2 || a != c3) {
				/* Color3f while the board's alpha is already 1 (GE reference 8, T) */
				const bool c3f = a == one && (cur & 1) && c3 == one;

				w[0] = c3f ? ODY_COLOR3F : ODY_COLOR4F;
				w[1] = r;
				w[2] = g;
				w[3] = bl;
				if (c3f) {
					w += 4;
				} else {
					w[4] = a;
					w += 5;
				}
				c0 = r;
				c1 = g;
				c2 = bl;
				c3 = a;
				cur |= 1;
			}
		}
		if (vn && (nrm_var || !(cur & 2))) {
			const uint32_t *nf = ody_vecu(vn, e);

			if (!(cur & 2) || nf[0] != n0 || nf[1] != n1 || nf[2] != n2) {
				n0 = nf[0];
				n1 = nf[1];
				n2 = nf[2];
				w[0] = ODY_NORMAL3F;
				w[1] = n0;
				w[2] = n1;
				w[3] = n2;
				w += 4;
				cur |= 2;
			}
		}
		if (vt) {
			const uint32_t *t = ody_vecu(vt, e);
			const uint32_t t0 = t[0], t1 = tsize > 1 ? t[1] : 0;
			const uint32_t t2 = tsize > 2 ? t[2] : 0, t3 = tsize > 3 ? t[3] : one;

			/* r = +-0 and q = 1: TexCoord2f */
			if (!(t2 << 1) && t3 == one) {
				w[0] = ODY_TEXCOORD2F;
				w[1] = t0;
				w[2] = t1;
				w += 3;
			} else {
				w[0] = ODY_TEXCOORD4F;
				w[1] = t0;
				w[2] = t1;
				w[3] = t2;
				w[4] = t3;
				w += 5;
			}
		}
		{
			const uint32_t *p = ody_vecu(vp, e);
			const uint32_t z = psize > 2 ? p[2] : 0;

			w[1] = p[0];
			w[2] = p[1];
			w[3] = z;
			if (psize < 4 || p[3] == one) {
				w[0] = ODY_VERTEX3F;
				w += 4;
			} else {
				w[0] = ODY_VERTEX4F;
				w[4] = p[3];
				w += 5;
			}
		}
	}
	octx->cmd_count = w - octx->cmd;
	octx->vtx_cur = cur;
	octx->vtx_col_ub = cub_last;
	octx->vtx_col[0] = c0;
	octx->vtx_col[1] = c1;
	octx->vtx_col[2] = c2;
	octx->vtx_col[3] = c3;
	octx->vtx_nrm[0] = n0;
	octx->vtx_nrm[1] = n1;
	octx->vtx_nrm[2] = n2;
}

/* ody_tcl_verts_t per byte colours and normals (the branches folded) */
static void ody_tcl_verts(struct ody_context *octx, const GLuint *elts, GLuint from, GLuint n,
			  unsigned vsize)
{
	if (octx->tcl_col_ub) {
		if (octx->tcl_nrm)
			ody_tcl_verts_t(octx, elts, from, n, vsize, true, true);
		else
			ody_tcl_verts_t(octx, elts, from, n, vsize, true, false);
	} else if (octx->tcl_nrm) {
		ody_tcl_verts_t(octx, elts, from, n, vsize, false, true);
	} else {
		ody_tcl_verts_t(octx, elts, from, n, vsize, false, false);
	}
}

/*
 * libGLcore's software clip path (GE reference 8, T for unlit textured 2-3
 * planes; untextured 4-6 planes, host planes after the first three, I):
 * the GE clips the first planes, the host the others per triangle,
 * Sutherland-Hodgman per host plane in index order starting with the edge
 * last -> first, attributes linear in t on object-space positions; a
 * triangle inside all host planes goes as Begin 4, a clipped one as
 * Begin 9 with the second-pass SetProgram block around each generated
 * vertex.  Other primitive kinds are split into triangles (I).
 */
#define ODY_SC_MAXV	(3 + 6)

struct ody_sc_vert {
	GLfloat pos[4], col[4], tex[4], nrm[3];
	GLfloat spec[3];	/* separate specular term */
	GLfloat bcol[4];	/* two-sided: the back lit colour */
	GLfloat mcol[4];	/* the vertex colour, unclamped */
	bool gen, lit, ef;
};

/*
 * libGLcore's power function of the clip path (__glCreateSpecLUT, S + T,
 * GE reference 8): per exponent e 256 entries powf(t + i / s, e) with
 * t = 0.0007^(1/e) (0 for e = 0), s = 255 / (1 - t), t + i / s summed in
 * double; x^e = 0 below t, table[trunc((x - t) s + 0.5)], 1 past the end.
 */
struct ody_speclut {
	float e, t, s;
	float tab[256];
};

static const struct ody_speclut *ody_speclut(struct ody_context *octx, float e)
{
	struct ody_speclut *l;
	double scale, x;
	unsigned i;

	for (i = 0; i < octx->nspeclut; i++)
		if (octx->speclut[i].e == e)
			return &octx->speclut[i];
	if (octx->nspeclut == octx->speclut_size) {
		const unsigned n = MAX2(4, 2 * octx->speclut_size);
		struct ody_speclut *p = realloc(octx->speclut, n * sizeof(*p));

		if (!p)
			return NULL;
		octx->speclut = p;
		octx->speclut_size = n;
	}
	l = &octx->speclut[octx->nspeclut++];
	l->e = e;
	l->t = e == 0.0f ? 0.0f : powf(0.0007f, (float)(1.0 / (double)e));
	scale = 255.0 / (1.0 - (double)l->t);
	l->s = (float)scale;
	for (i = 0, x = l->t; i < 256; i++, x += 1.0 / scale)
		l->tab[i] = powf((float)x, e);
	return l;
}

static float ody_spec_pow(struct ody_context *octx, float x, float e)
{
	const struct ody_speclut *l = ody_speclut(octx, e);
	float d;
	int k;

	if (!l)
		return powf(x, e);
	d = x - l->t;
	if (d < 0.0f)
		return 0.0f;
	k = (int)(d * l->s + 0.5f);
	return k < 256 ? l->tab[k] : 1.0f;
}

/*
 * Host-lit colour of one face at a clip-path end point (GE reference 8, T
 * for the traced terms), in eye space with the unnormalised transformed
 * normal (negated for the back face):
 * primary e + a_m a_lm + sum att spot (a_m a_l + max(N.L, 0) d_m d_l),
 * specular sum att spot [N.L > 0] max(N.H, 0)^s s_m s_l, the powers
 * through libGLcore's table.  Colour material replaces a_m
 * and/or d_m by the vertex colour (unclamped, I).
 */
static void ody_sc_light(struct gl_context *ctx, const GLfloat *n, const GLfloat *op, unsigned face,
			 const GLfloat *vcol, GLfloat *c, GLfloat *s)
{
	const GLfloat *inv = ctx->ModelviewMatrixStack.Top->inv;
	const GLfloat *mv = ctx->ModelviewMatrixStack.Top->m;
	const GLfloat (*mat)[4] = ctx->Light.Material.Attrib;
	const GLbitfield cmb = vcol ? ctx->Light._ColorMaterialBitmask : 0;
	const GLfloat *am = cmb & MAT_BIT_FRONT_AMBIENT ? vcol : mat[MAT_ATTRIB_AMBIENT(face)];
	const GLfloat *dm = cmb & MAT_BIT_FRONT_DIFFUSE ? vcol : mat[MAT_ATTRIB_DIFFUSE(face)];
	const GLfloat *sm = mat[MAT_ATTRIB_SPECULAR(face)], *em = mat[MAT_ATTRIB_EMISSION(face)];
	const GLfloat *lma = ctx->Light.Model.Ambient;
	const float shin = mat[MAT_ATTRIB_SHININESS(face)][0], sign = face ? -1.0f : 1.0f;
	GLbitfield mask = ctx->Light._EnabledLights;
	GLfloat e[3], v[3];
	unsigned k;

	for (k = 0; k < 3; k++) {
		e[k] = sign * (n[0] * inv[4 * k] + n[1] * inv[4 * k + 1] + n[2] * inv[4 * k + 2]);
		v[k] = mv[k] * op[0] + mv[4 + k] * op[1] + mv[8 + k] * op[2] + mv[12 + k] * op[3];
		c[k] = em[k] + am[k] * lma[k];
		s[k] = 0.0f;
	}
	while (mask) {
		const int i = u_bit_scan(&mask);
		const struct gl_light *lt = &ctx->Light.Light[i];
		const struct gl_light_uniforms *lu = &ctx->Light.LightSource[i];
		GLfloat L[3], H[3], att = 1.0f, nl, sp;

		if (lu->EyePosition[3] == 0.0f) {
			COPY_3V(L, lt->_VP_inf_norm);
		} else {
			float d;

			for (k = 0; k < 3; k++)
				L[k] = lu->EyePosition[k] / lu->EyePosition[3] - v[k];
			d = sqrtf(DOT3(L, L));
			if (d > 0.0f)
				SELF_SCALE_SCALAR_3V(L, 1.0f / d);
			att = 1.0f / (lu->ConstantAttenuation + lu->LinearAttenuation * d +
				      lu->QuadraticAttenuation * d * d);
			if (lu->SpotCutoff != 180.0f) {
				GLfloat sd[3] = { lu->SpotDirection[0], lu->SpotDirection[1],
						  lu->SpotDirection[2] };
				float cs;

				NORMALIZE_3FV(sd);
				cs = -DOT3(L, sd);
				att *= cs < cosf(lu->SpotCutoff * (float)M_PI / 180.0f) ? 0.0f :
				       ody_spec_pow(ody_context(ctx), cs, lu->SpotExponent);
			}
		}
		if (ctx->Light.Model.LocalViewer) {
			GLfloat vv[3] = { -v[0], -v[1], -v[2] };

			NORMALIZE_3FV(vv);
			ADD_3V(H, L, vv);
		} else {
			H[0] = L[0];
			H[1] = L[1];
			H[2] = L[2] + 1.0f;
		}
		NORMALIZE_3FV(H);
		nl = DOT3(e, L);
		sp = nl > 0.0f ?
		     att * ody_spec_pow(ody_context(ctx), MAX2(DOT3(e, H), 0.0f), shin) : 0.0f;
		for (k = 0; k < 3; k++) {
			c[k] += att * (am[k] * lu->Ambient[k] + MAX2(nl, 0.0f) * dm[k] * lu->Diffuse[k]);
			s[k] += sp * sm[k] * lu->Specular[k];
		}
	}
	c[3] = dm[3];
}

/*
 * The host-lit colours of an end point, each clamped to [0, 1] before the
 * interpolation (T): front primary + specular, or apart with separate
 * specular; two-sided also the back face
 */
static void ody_sc_light_vert(struct gl_context *ctx, struct ody_sc_vert *v)
{
	const struct ody_context *octx = ody_context(ctx);
	const GLfloat *vcol = octx->hw.mat.colormat ? v->mcol : NULL;
	const bool sep = ctx->Light.Model.ColorControl == GL_SEPARATE_SPECULAR_COLOR;
	GLfloat c[4], s[3];
	unsigned k;

	ody_sc_light(ctx, v->nrm, v->pos, 0, vcol, c, s);
	for (k = 0; k < 3; k++) {
		v->col[k] = ody_clamp01(sep ? c[k] : c[k] + s[k]);
		v->spec[k] = sep ? ody_clamp01(s[k]) : 0.0f;
	}
	v->col[3] = ody_clamp01(c[3]);
	if (octx->hw.ge.twoside) {
		ody_sc_light(ctx, v->nrm, v->pos, 1, NULL, c, s);
		for (k = 0; k < 3; k++)
			v->bcol[k] = ody_clamp01(c[k] + s[k]);
		v->bcol[3] = ody_clamp01(c[3]);
	}
	v->lit = true;
}

static void ody_sc_fetch(struct gl_context *ctx, GLuint e, bool ef, struct ody_sc_vert *v)
{
	struct ody_context *octx = ody_context(ctx);
	const GLfloat *p = ody_vec(octx->tcl_pos, e), *c = ody_vec(octx->tcl_col, e);
	unsigned k;

	v->pos[0] = p[0];
	v->pos[1] = p[1];
	v->pos[2] = octx->tcl_pos->size > 2 ? p[2] : 0.0f;
	v->pos[3] = 1.0f;
	/* unlit colours clamped to [0, 1], original vertices too */
	for (k = 0; k < 4; k++) {
		v->mcol[k] = k < octx->tcl_col->size ? c[k] : 1.0f;
		v->col[k] = ody_clamp01(v->mcol[k]);
	}
	if (octx->tcl_nrm) {
		const GLfloat *nv = ody_vec(octx->tcl_nrm, e);

		for (k = 0; k < 3; k++)
			v->nrm[k] = nv[k];
	}
	v->tex[0] = v->tex[1] = v->tex[2] = 0.0f;
	v->tex[3] = 1.0f;
	if (octx->tcl_tex) {
		const GLfloat *t = ody_vec(octx->tcl_tex, e);

		for (k = 0; k < octx->tcl_tex->size && k < 4; k++)
			v->tex[k] = t[k];
	}
	memset(v->spec, 0, sizeof(v->spec));
	memset(v->bcol, 0, sizeof(v->bcol));
	v->gen = false;
	v->lit = false;
	v->ef = ef;
}

/* material packet order of the clip path: ambient, specular, diffuse, emission (clip4-lit, T) */
static const unsigned ody_sc_order[4] = { 0, 2, 1, 3 };

/*
 * The real material of a face; colour material: the vertex colour,
 * unclamped, in the tracked packets of every vertex (clipl-colormat-*, T)
 */
static void ody_sc_real(struct ody_context *octx, unsigned face, const GLfloat *vcol)
{
	unsigned i, k;

	ody_cmd_space(octx, 20);
	for (i = 0; i < 4; i++) {
		const unsigned a = ody_sc_order[i];
		const bool cm = vcol && (octx->hw.mat.colormat & (1u << a));

		ody_out(octx, face ? ODY_MAT_BACK(a) : ODY_MAT_FRONT(a));
		for (k = 0; k < 4; k++) {
			if (cm)
				ody_outf(octx, vcol[k]);
			else
				ody_out(octx, octx->hw.mat.mat[face][a][k]);
		}
	}
}

/*
 * The material of an original vertex: colour material per vertex, else
 * the real material when the board holds another one; two-sided front
 * then back after Begin 4, back then front inside a polygon (T)
 */
static void ody_sc_vert_material(struct ody_context *octx, const struct ody_sc_vert *v,
				 bool back_first)
{
	if (octx->hw.mat.colormat) {
		ody_sc_real(octx, 0, v->mcol);
		octx->sc_mat_dirty = true;
		return;
	}
	if (!octx->sc_mat_dirty)
		return;
	if (octx->hw.ge.twoside && back_first)
		ody_sc_real(octx, 1, NULL);
	ody_sc_real(octx, 0, NULL);
	if (octx->hw.ge.twoside && !back_first)
		ody_sc_real(octx, 1, NULL);
	octx->sc_mat_dirty = false;
}

/*
 * A generated vertex's face: ambient 0, specular 0 (separate specular:
 * the specular term), diffuse (0, 0, 0, alpha), emission (lit colour, 0)
 */
static void ody_sc_gen(struct ody_context *octx, unsigned face, const GLfloat *c, const GLfloat *s)
{
	unsigned i, k;

	ody_cmd_space(octx, 20);
	for (i = 0; i < 4; i++) {
		const unsigned a = ody_sc_order[i];

		ody_out(octx, face ? ODY_MAT_BACK(a) : ODY_MAT_FRONT(a));
		for (k = 0; k < 4; k++) {
			if (a == 3)
				ody_outf(octx, k < 3 ? c[k] : 0.0f);
			else if (a == 2)
				ody_outf(octx, s && k < 3 ? s[k] : 0.0f);
			else
				ody_outf(octx, a == 1 && k == 3 ? c[3] : 0.0f);
		}
	}
}

/* the vertex's own edge-flag word, one per soft-clip vertex (GE reference 8, T) */
static void ody_sc_edge(struct ody_context *octx, const struct ody_sc_vert *v)
{
	ody_cmd_space(octx, 1);
	ody_out(octx, ODY_EDGEFLAG(v->ef));
	octx->edgeflag = v->ef;
}

/* vertex words; flag: 0 none (already sent), 1 edge-flag word first, 2 after the colour/normal */
static void ody_sc_out(struct ody_context *octx, const struct ody_sc_vert *v, unsigned flag)
{
	unsigned k;

	if (flag == 1)
		ody_sc_edge(octx, v);
	ody_cmd_space(octx, 5 + 5 + 5);
	if (octx->tcl_nrm) {
		/* lit: the normal, the GE lights it (or the emission of a generated vertex) */
		ody_out(octx, ODY_NORMAL3F);
		for (k = 0; k < 3; k++)
			ody_outf(octx, v->nrm[k]);
	} else {
		ody_out(octx, ODY_COLOR4F);
		for (k = 0; k < 4; k++)
			ody_outf(octx, v->col[k]);
	}
	if (flag == 2) {
		ody_out(octx, ODY_EDGEFLAG(v->ef));
		octx->edgeflag = v->ef;
	}
	if (octx->tcl_tex) {
		ody_out(octx, ODY_TEXCOORD4F);
		for (k = 0; k < 4; k++)
			ody_outf(octx, v->tex[k]);
	}
	ody_out(octx, ODY_VERTEX4F);
	for (k = 0; k < 4; k++)
		ody_outf(octx, v->pos[k]);
}

static float ody_sc_dist(const GLfloat *pl, const GLfloat *p)
{
	return pl[0] * p[0] + pl[1] * p[1] + pl[2] * p[2] + pl[3] * p[3];
}

/*
 * lit: the end points are lit on the host only when a vertex is generated
 * from them; ef: the generated vertex's edge flag
 */
static void ody_sc_lerp(struct gl_context *ctx, struct ody_sc_vert *a, struct ody_sc_vert *b,
			float t, bool ef, struct ody_sc_vert *o)
{
	unsigned k;

	if (ody_context(ctx)->tcl_nrm) {
		if (!a->lit)
			ody_sc_light_vert(ctx, a);
		if (!b->lit)
			ody_sc_light_vert(ctx, b);
	}
	for (k = 0; k < 4; k++) {
		o->pos[k] = a->pos[k] + t * (b->pos[k] - a->pos[k]);
		o->col[k] = a->col[k] + t * (b->col[k] - a->col[k]);
		o->tex[k] = a->tex[k] + t * (b->tex[k] - a->tex[k]);
		o->bcol[k] = a->bcol[k] + t * (b->bcol[k] - a->bcol[k]);
		/* normals as a raw lerp, not renormalised (GE reference 8) */
		if (k < 3) {
			o->nrm[k] = a->nrm[k] + t * (b->nrm[k] - a->nrm[k]);
			o->spec[k] = a->spec[k] + t * (b->spec[k] - a->spec[k]);
		}
	}
	o->gen = true;
	o->lit = true;
	o->ef = ef;
}

static void ody_sc_triangle(struct gl_context *ctx, const GLfloat (*pl)[4], unsigned npl,
			    GLuint e0, GLuint e1, GLuint e2, const bool *ef)
{
	struct ody_context *octx = ody_context(ctx);
	struct ody_sc_vert buf[2][ODY_SC_MAXV], *in = buf[0], *out = buf[1], *tmp;
	const bool lit = octx->tcl_nrm != NULL;
	const bool sep = lit && ctx->Light.Model.ColorControl == GL_SEPARATE_SPECULAR_COLOR;
	unsigned n = 3, m, i, p;
	bool clipped = false;

	ody_sc_fetch(ctx, e0, ef[0], &in[0]);
	ody_sc_fetch(ctx, e1, ef[1], &in[1]);
	ody_sc_fetch(ctx, e2, ef[2], &in[2]);
	for (p = 0; p < npl && n; p++) {
		float d[ODY_SC_MAXV];
		unsigned nin = 0;

		for (i = 0; i < n; i++)
			nin += (d[i] = ody_sc_dist(pl[p], in[i].pos)) >= 0.0f;
		if (nin == n)
			continue;
		if (!nin) {
			n = 0;
			break;
		}
		clipped = true;
		/*
		 * edge flags as GL (T): entering, the flag of the edge's start
		 * vertex; leaving, FALSE for the edge along the plane
		 */
		for (i = 0, m = 0; i < n; i++) {
			const unsigned j = i ? i - 1 : n - 1;

			if (d[i] >= 0.0f) {
				if (d[j] < 0.0f)
					ody_sc_lerp(ctx, &in[j], &in[i], d[j] / (d[j] - d[i]), in[j].ef,
						    &out[m++]);
				out[m++] = in[i];
			} else if (d[j] >= 0.0f) {
				ody_sc_lerp(ctx, &in[j], &in[i], d[j] / (d[j] - d[i]), false, &out[m++]);
			}
		}
		n = m;
		tmp = in;
		in = out;
		out = tmp;
	}
	if (n < 3)
		return;
	ody_cmd_space(octx, 64 + n * 120);
	if (!clipped) {
		ody_prim_begin(octx, GL_TRIANGLES);
		for (i = 0; i < 3; i++) {
			if (lit)
				ody_sc_vert_material(octx, &in[i], false);
			ody_sc_out(octx, &in[i], i == 0 ? 1 : 2);
		}
		ody_prim_end(octx);
		return;
	}
	ody_prim_begin(octx, GL_POLYGON);
	for (i = 0; i < n; i++) {
		if (in[i].gen)
			ody_ge_setprogram(octx, true);
		if (lit && in[i].gen) {
			/* generated: edge flag, the lit colours as emission (front, then back) */
			ody_sc_edge(octx, &in[i]);
			ody_sc_gen(octx, 0, in[i].col, sep ? in[i].spec : NULL);
			if (octx->hw.ge.twoside)
				ody_sc_gen(octx, 1, in[i].bcol, NULL);
			octx->sc_mat_dirty = true;
			ody_sc_out(octx, &in[i], 0);
		} else {
			if (lit)
				ody_sc_vert_material(octx, &in[i], true);
			ody_sc_out(octx, &in[i], 1);
		}
		if (in[i].gen)
			ody_ge_setprogram(octx, false);
	}
	ody_prim_end(octx);
}

/* a vertex's edge flag: the unfilled-mode array, else the attribute */
static bool ody_vb_edgeflag(struct gl_context *ctx, GLuint e)
{
	const struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;

	if (VB->EdgeFlag)
		return VB->EdgeFlag[e];
	return ody_vec(VB->AttribPtr[_TNL_ATTRIB_EDGEFLAG], e)[0] != 0.0f;
}

/*
 * Primitives split into triangles with GL's edges: the vertex flags in
 * independent triangles, quads and polygons, FALSE on the split edges,
 * TRUE in strips and fans (I: only triangles traced)
 */
static void ody_sclip_run(struct gl_context *ctx)
{
	struct ody_context *octx = ody_context(ctx);
	struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
	const GLfloat *mv = ctx->ModelviewMatrixStack.Top->m;
	const GLuint *el = VB->Elts;
	GLfloat pl[6][4];
	GLbitfield mask = ctx->Transform.ClipPlanesEnabled;
	unsigned npl = 0, skip = octx->hw.ge.gep, i, j;

	/* host planes in object space: eye plane times the modelview */
	while (mask) {
		const GLfloat *pe = ctx->Transform.EyeUserPlane[u_bit_scan(&mask)];

		if (skip) {
			skip--;
			continue;
		}
		for (j = 0; j < 4; j++)
			pl[npl][j] = pe[0] * mv[4 * j] + pe[1] * mv[4 * j + 1] +
				     pe[2] * mv[4 * j + 2] + pe[3] * mv[4 * j + 3];
		npl++;
	}
	for (i = 0; i < VB->PrimitiveCount; i++) {
		const struct _mesa_prim *prim = &VB->Primitive[i];
		const GLuint s = prim->start, c = prim->count;
		const GLfloat (*cpl)[4] = (const GLfloat (*)[4])pl;
		bool f[3];
		GLuint k;
#define E(x) (el ? el[s + (x)] : s + (x))
#define F(x) ody_vb_edgeflag(ctx, E(x))

		switch (prim->mode) {
		case GL_TRIANGLES:
			for (k = 0; k + 2 < c; k += 3) {
				f[0] = F(k);
				f[1] = F(k + 1);
				f[2] = F(k + 2);
				ody_sc_triangle(ctx, cpl, npl, E(k), E(k + 1), E(k + 2), f);
			}
			break;
		case GL_TRIANGLE_STRIP:
			f[0] = f[1] = f[2] = true;
			for (k = 0; k + 2 < c; k++)
				ody_sc_triangle(ctx, cpl, npl, E(k + (k & 1)), E(k + 1 - (k & 1)), E(k + 2),
						f);
			break;
		case GL_QUAD_STRIP:
			/* the diagonal is interior */
			for (k = 0; k + 2 < c; k++) {
				f[0] = !(k & 1);
				f[1] = k & 1;
				f[2] = true;
				ody_sc_triangle(ctx, cpl, npl, E(k + (k & 1)), E(k + 1 - (k & 1)), E(k + 2),
						f);
			}
			break;
		case GL_TRIANGLE_FAN:
			f[0] = f[1] = f[2] = true;
			for (k = 1; k + 1 < c; k++)
				ody_sc_triangle(ctx, cpl, npl, E(0), E(k), E(k + 1), f);
			break;
		case GL_POLYGON:
			for (k = 1; k + 1 < c; k++) {
				f[0] = k == 1 && F(0);
				f[1] = F(k);
				f[2] = k + 2 == c && F(k + 1);
				ody_sc_triangle(ctx, cpl, npl, E(0), E(k), E(k + 1), f);
			}
			break;
		case GL_QUADS:
			for (k = 0; k + 3 < c; k += 4) {
				f[0] = F(k);
				f[1] = F(k + 1);
				f[2] = false;
				ody_sc_triangle(ctx, cpl, npl, E(k), E(k + 1), E(k + 2), f);
				f[0] = false;
				f[1] = F(k + 2);
				f[2] = F(k + 3);
				ody_sc_triangle(ctx, cpl, npl, E(k), E(k + 2), E(k + 3), f);
			}
			break;
		default:
			break;
		}
#undef F
#undef E
	}
}

/* a triangle with its smallest index in the last GE slot, its facing kept */
static inline void ody_rot_min_last(GLuint t[3])
{
	const GLuint a = t[0], b = t[1], c = t[2];

	if (a <= b && a <= c) {
		t[0] = b;
		t[1] = c;
		t[2] = a;
	} else if (b <= a && b <= c) {
		t[0] = c;
		t[1] = a;
		t[2] = b;
	}
}

static bool ody_join_reserve(struct ody_context *octx, unsigned n)
{
	if (n > octx->join_cap) {
		const unsigned cap = MAX2(n, 2 * octx->join_cap);
		GLuint *p = realloc(octx->join_idx, cap * sizeof(*p));

		if (!p)
			return false;
		octx->join_idx = p;
		octx->join_cap = cap;
	}
	return true;
}

/* room for nv vertices of mode in the batch, the primitive open */
static unsigned ody_join_room(struct ody_context *octx, GLenum mode, unsigned nv, unsigned vsize)
{
	unsigned avail = ody_avail_vertices(octx, vsize);

	if (avail < nv + 1) {
		ody_prim_end(octx);
		ody_cmd_flush(octx);
		avail = ody_avail_vertices(octx, vsize);
	}
	if (!octx->in_prim || octx->prim != mode) {
		ody_prim_end(octx);
		ody_prim_begin(octx, mode);
	}
	return avail - 1;
}

static void ody_join_list(struct ody_context *octx, unsigned n, unsigned vsize)
{
	unsigned from = 0;

	while (from < n) {
		unsigned k = MIN2(ody_join_room(octx, GL_TRIANGLES, MIN2(n - from, 3), vsize), n - from);

		k -= k % 3;
		ody_tcl_verts(octx, octx->join_idx, from, k, vsize);
		from += k;
	}
}

/*
 * Smooth independent triangles exact and with fewer vertices: the GE fills a
 * list triangle's slots in the order sent and a fan's with (prev, next,
 * centre), every second fan triangle mirrored.  Each triangle goes with its
 * smallest index last (the same slots in every draw, Quake 3's subset redraws
 * with depth EQUAL), runs around one centre (polygon faces (c, i-1, i)) as
 * fans c x1 y1 x2 y2 .. with x(k+1) = y(k): the odd triangles have zero area
 * (V6 2026-11-11, tools/gl-join-probe: depth equal both ways, equal blend).
 */
static void ody_emit_tris_joined(struct gl_context *ctx, const GLuint *elts, GLuint start,
				 GLuint count, unsigned vsize)
{
	struct ody_context *octx = ody_context(ctx);
	const GLuint ntri = count / 3;
	unsigned nl = 0;
	GLuint i = 0;

#define TRI(j, t) do { \
		(t)[0] = elts ? elts[start + 3 * (j)] : start + 3 * (j); \
		(t)[1] = elts ? elts[start + 3 * (j) + 1] : start + 3 * (j) + 1; \
		(t)[2] = elts ? elts[start + 3 * (j) + 2] : start + 3 * (j) + 2; \
		ody_rot_min_last(t); \
	} while (0)
	if (!ody_join_reserve(octx, count)) {
		ody_emit_prim(ctx, GL_TRIANGLES, elts, start, count, ody_tcl_vert);
		return;
	}
	while (i < ntri) {
		GLuint t[3], u[3], y, m = 1;

		TRI(i, t);
		y = t[1];
		while (i + m < ntri) {
			TRI(i + m, u);
			if (u[2] != t[2] || u[0] != y)
				break;
			y = u[1];
			m++;
		}
		if (m < 2) {
			GLuint *q = octx->join_idx + nl;

			q[0] = t[0];
			q[1] = t[1];
			q[2] = t[2];
			nl += 3;
			i++;
			continue;
		}
		/* the list triangles before, then the fan in pieces that fit a batch */
		if (nl) {
			ody_join_list(octx, nl, vsize);
			nl = 0;
		}
		while (m) {
			unsigned piece = (ody_join_room(octx, GL_TRIANGLE_FAN, 5, vsize) - 1) / 2, n = 0, k;
			GLuint *q = octx->join_idx;

			piece = MIN2(piece, m);
			TRI(i, t);
			q[n++] = t[2];
			q[n++] = t[0];
			q[n++] = t[1];
			for (k = 1; k < piece; k++) {
				TRI(i + k, u);
				q[n++] = u[0];
				q[n++] = u[1];
			}
			ody_tcl_verts(octx, q, 0, n, vsize);
			ody_prim_end(octx);
			i += piece;
			m -= piece;
		}
	}
	if (nl)
		ody_join_list(octx, nl, vsize);
	ody_prim_end(octx);
#undef TRI
}

/* the primitives on the GE path from octx->tcl_* (VB indices through elts) */
static void ody_tcl_prims(struct gl_context *ctx, const struct _mesa_prim *prims, GLuint nr,
			  const GLuint *elts)
{
	struct ody_context *octx = ody_context(ctx);
	GLuint i;

	ody_target_drawn(octx);
	const uint64_t st0 = ody_st_pos(octx);

	for (i = 0; i < nr; i++) {
		const struct _mesa_prim *prim = &prims[i];
		const GLenum mode = prim->mode;
		GLuint start = prim->start, count = prim->count;

		if (!count)
			continue;
		if (mode >= GL_TRIANGLES && (octx->tri_flags & ODY_TRI_CULL_ALL))
			continue;
		if (mode == GL_LINE_LOOP && !(prim->begin && prim->end)) {
			if (!prim->begin) {
				start++;
				count--;
			}
			ody_emit_prim(ctx, GL_LINE_STRIP, elts, start, count, ody_tcl_vert);
			if (prim->end && count) {
				ody_cmd_space(octx, 3 + 2 * 19);
				ody_prim_begin(octx, GL_LINES);
				ody_tcl_vert(ctx, elts ? elts[start + count - 1] : start + count - 1);
				ody_tcl_vert(ctx, elts ? elts[prim->start] : prim->start);
				ody_prim_end(octx);
			}
			continue;
		}
		if (mode == GL_TRIANGLES && octx->join && !octx->edge_array && !octx->edge_hw &&
		    ctx->Light.ShadeModel == GL_SMOOTH)
			ody_emit_tris_joined(ctx, elts, start, count, ody_vertex_words(ctx));
		else
			ody_emit_prim(ctx, mode, elts, start, count, ody_tcl_vert);
	}
	ody_prim_end(octx);
	octx->st[ODY_ST_TCL] += ody_st_pos(octx) - st0;
	octx->st[ODY_ST_NTCL]++;
}

static GLboolean ody_tcl_run(struct gl_context *ctx, struct tnl_pipeline_stage *stage)
{
	struct ody_context *octx = ody_context(ctx);
	struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;

	(void)stage;
	if (octx->stats_on)
		ody_stats_draw(octx);
	if (!octx->hw_tcl || octx->fallback)
		return GL_TRUE;
	if (ctx->Polygon.CullFlag && ctx->Polygon.CullFaceMode == GL_FRONT_AND_BACK)
		octx->tri_flags |= ODY_TRI_CULL_ALL;

	octx->vtx_cur = 0;
	octx->tcl_pos = VB->AttribPtr[_TNL_ATTRIB_POS];
	octx->tcl_col = VB->AttribPtr[_TNL_ATTRIB_COLOR0];
	octx->tcl_tex = ctx->Texture._EnabledCoordUnits ? VB->AttribPtr[_TNL_ATTRIB_TEX0] : NULL;
	octx->tcl_nrm = octx->hw.ge.lit ? VB->AttribPtr[_TNL_ATTRIB_NORMAL] : NULL;
	if (octx->hw.ge.sclip) {
		ody_sclip_run(ctx);
		return GL_FALSE;
	}
	ody_tcl_prims(ctx, VB->Primitive, VB->PrimitiveCount, VB->Elts);
	return GL_FALSE;
}

static const struct tnl_pipeline_stage ody_tcl_stage = {
	"odyssey geometry engine",
	NULL, NULL, NULL, NULL,
	ody_tcl_run,
};

const struct tnl_pipeline_stage *ody_pipeline[] = {
	&ody_tcl_stage,
	&_tnl_vertex_transform_stage,
	&_tnl_normal_transform_stage,
	&_tnl_lighting_stage,
	&_tnl_fog_coordinate_stage,
	&_tnl_texgen_stage,
	&_tnl_texture_transform_stage,
	&_tnl_point_attenuation_stage,
	&_tnl_vertex_program_stage,
	&_tnl_render_stage,
	NULL,
};

/* ---- setup ---- */

/* buffers, fallbacks and the board state of the next draw */
static void ody_render_validate(struct gl_context *ctx)
{
	struct ody_context *octx = ody_context(ctx);

	ody_prepare_render(octx);
	if (ctx->NewState)
		_mesa_update_state_locked(ctx);
	ody_update_fallbacks(ctx);
	if (!(octx->fallback & ODY_FALLBACK_NO_BOARD)) {
		ody_sync_framebuffer(octx, ctx->DrawBuffer, false);
		ody_cmd_select(octx, octx->draw_bo, octx->read_bo, octx->draw_buffers);
		ody_validate(ctx);
	}
}

/* an attribute of the draw as tnl's bind_inputs: float arrays in place, else false */
/* the array or current value of attr */
static const struct gl_array_attributes *ody_direct_src(struct gl_context *ctx, gl_vert_attrib attr,
						       const struct gl_vertex_buffer_binding **binding)
{
	const struct gl_vertex_array_object *vao = ctx->Array._DrawVAO;
	const struct gl_array_attributes *attrib;

	if (ctx->Array._DrawVAOEnabledAttribs & BITFIELD_BIT(attr)) {
		attrib = _mesa_draw_array_attrib(vao, attr);
		*binding = &vao->BufferBinding[attrib->BufferBindingIndex];
	} else {
		attrib = _vbo_current_attrib(ctx, attr);
		*binding = _vbo_current_binding(ctx);
	}
	return attrib;
}

/* floats, and RGB(A) unsigned byte colours (Quake 3), before any validation */
static bool ody_direct_types(struct gl_context *ctx)
{
	static const gl_vert_attrib a[] = { VERT_ATTRIB_POS, VERT_ATTRIB_COLOR0, VERT_ATTRIB_TEX0,
					    VERT_ATTRIB_NORMAL };
	unsigned i;

	for (i = 0; i < ARRAY_SIZE(a); i++) {
		const struct gl_vertex_buffer_binding *b;
		const struct gl_array_attributes *at = ody_direct_src(ctx, a[i], &b);

		if (at->Format.Type == GL_FLOAT ||
		    (a[i] == VERT_ATTRIB_COLOR0 && at->Format.Type == GL_UNSIGNED_BYTE &&
		     at->Format.Format != GL_BGRA && at->Format.Size >= 3))
			continue;
		return false;
	}
	return true;
}

static bool ody_direct_attr(struct gl_context *ctx, gl_vert_attrib attr, GLuint count,
			    GLvector4f *v, struct gl_buffer_object **mapped, unsigned *nmapped)
{
	struct ody_context *octx = ody_context(ctx);
	const struct gl_vertex_buffer_binding *binding;
	const struct gl_array_attributes *attrib = ody_direct_src(ctx, attr, &binding);
	const GLubyte *ptr;
	if (binding->BufferObj) {
		struct gl_buffer_object *bo = binding->BufferObj;

		if (!bo->Mappings[MAP_INTERNAL].Pointer) {
			ctx->Driver.MapBufferRange(ctx, 0, bo->Size, GL_MAP_READ_BIT, bo, MAP_INTERNAL);
			mapped[(*nmapped)++] = bo;
		}
		ptr = (const GLubyte *)bo->Mappings[MAP_INTERNAL].Pointer + binding->Offset +
		      attrib->RelativeOffset;
	} else {
		ptr = attrib->Ptr;
	}
	/* unsigned byte colours go as Color4ub (ody_tcl_verts); v a placeholder */
	if (attrib->Format.Type == GL_UNSIGNED_BYTE) {
		static const GLfloat zero[4];

		octx->tcl_col_ub = ptr;
		octx->tcl_col_ub_stride = binding->Stride;
		octx->tcl_col_ub_size = attrib->Format.Size;
		v->data = (GLfloat (*)[4])zero;
		v->start = (GLfloat *)zero;
		v->count = count;
		v->stride = 1;
		v->size = 4;
		v->flags = 0xf | VEC_NOT_WRITEABLE;
		v->storage = NULL;
		return true;
	}
	if (((uintptr_t)ptr | binding->Stride) & (sizeof(GLfloat) - 1))
		return false;
	v->data = (GLfloat (*)[4])ptr;
	v->start = (GLfloat *)ptr;
	v->count = count;
	v->stride = binding->Stride;
	v->size = attrib->Format.Size;
	v->flags = ((1 << v->size) - 1) | VEC_NOT_WRITEABLE;
	v->storage = NULL;
	return true;
}

/*
 * The indices of the prims as GLuint (base vertex added) at the prims'
 * own offsets, into octx->direct_elts; *maxv the largest.  false: no
 * memory or mapping.
 */
static bool ody_direct_elts(struct gl_context *ctx, const struct _mesa_prim *prims, unsigned nr,
			    const struct _mesa_index_buffer *ib, GLuint *maxv, const GLuint **elts,
			    struct gl_buffer_object **mapped_bo)
{
	struct ody_context *octx = ody_context(ctx);
	struct gl_buffer_object *bo = ib->obj;
	const GLubyte *src;
	bool mapped = false, base = false;
	GLuint end = 0, i, k, m = 0;

	for (i = 0; i < nr; i++) {
		end = MAX2(end, prims[i].start + prims[i].count);
		base |= prims[i].basevertex != 0;
	}
	if (end > octx->direct_elts_size) {
		GLuint *e = realloc(octx->direct_elts, end * sizeof(*e));

		if (!e)
			return false;
		octx->direct_elts = e;
		octx->direct_elts_size = end;
	}
	if (bo) {
		if (!bo->Mappings[MAP_INTERNAL].Pointer) {
			ctx->Driver.MapBufferRange(ctx, 0, bo->Size, GL_MAP_READ_BIT, bo, MAP_INTERNAL);
			mapped = true;
		}
		src = (const GLubyte *)bo->Mappings[MAP_INTERNAL].Pointer + (uintptr_t)ib->ptr;
	} else {
		src = ib->ptr;
	}
	/* 32-bit indices without base vertex: in place (Quake 3), the buffer mapped until the draw ends */
	if (ib->index_size_shift == 2 && !base && !((uintptr_t)src & 3)) {
		const GLuint *u = (const GLuint *)src;

		for (i = 0; i < nr; i++)
			for (k = prims[i].start; k < prims[i].start + prims[i].count; k++)
				m = MAX2(m, u[k]);
		*elts = u;
		*mapped_bo = mapped ? bo : NULL;
		*maxv = m;
		return true;
	}
	for (i = 0; i < nr; i++) {
		const GLint bv = prims[i].basevertex;

		for (k = prims[i].start; k < prims[i].start + prims[i].count; k++) {
			const GLuint v = (ib->index_size_shift == 0 ? src[k] :
					  ib->index_size_shift == 1 ? ((const GLushort *)src)[k] :
					  ((const GLuint *)src)[k]) + bv;

			octx->direct_elts[k] = v;
			m = MAX2(m, v);
		}
	}
	if (mapped)
		ctx->Driver.UnmapBuffer(ctx, bo, MAP_INTERNAL);
	*elts = octx->direct_elts;
	*mapped_bo = NULL;
	*maxv = m;
	return true;
}

/*
 * Fixed-function draws of position, normal, colour and texture unit 0
 * floats in fill mode on the GE, also indexed (Quake 3's glDrawElements):
 * straight from the arrays, without tnl's import and pipeline.  false: the
 * caller draws through tnl.
 */
bool ody_draw_direct(struct gl_context *ctx, const struct _mesa_prim *prims, unsigned nr_prims,
		     const struct _mesa_index_buffer *ib, bool primitive_restart,
		     unsigned num_instances)
{
	struct ody_context *octx = ody_context(ctx);
	const GLbitfield allowed = VERT_BIT_POS | VERT_BIT_NORMAL | VERT_BIT_COLOR0 | VERT_BIT_TEX0;
	const GLbitfield enabled = ctx->Array._DrawVAOEnabledAttribs;
	const bool old_mat = octx->vtx_materials, old_lines = octx->vtx_lines;
	const bool old_alpha = octx->vtx_alpha;
	struct gl_buffer_object *mapped[5];
	unsigned nmapped = 0, i;
	GLvector4f vpos, vcol, vtex, vnrm;
	const GLuint *elts = NULL;
	GLuint count = 0;
	bool lines = false, ok;

	if (primitive_restart || num_instances != 1 || octx->no_tcl || octx->no_direct || !(enabled & VERT_BIT_POS) || (enabled & ~allowed) ||
	    ctx->VertexProgram._VPMode != VP_MODE_FF || ctx->Polygon.FrontMode != GL_FILL ||
	    ctx->Polygon.BackMode != GL_FILL || (ctx->Texture._EnabledCoordUnits & ~1u) ||
	    (ctx->Light.Enabled && ctx->Light.ColorMaterialEnabled &&
	     util_bitcount(ctx->Transform.ClipPlanesEnabled) > 1) || !ody_direct_types(ctx))
		return false;
	for (i = 0; i < nr_prims; i++) {
		lines |= prims[i].mode < GL_TRIANGLES;
		if (!ib)
			count = MAX2(count, prims[i].start + prims[i].count);
	}
	octx->vtx_materials = false;
	octx->vtx_lines = lines;
	octx->vtx_alpha = false;
	if (old_mat || old_lines != lines || old_alpha)
		octx->state_dirty = octx->full_dirty = true;
	ody_render_validate(ctx);
	if (octx->fallback || !octx->hw_tcl || octx->hw.ge.sclip)
		return false;
	if (!_mesa_check_conditional_render(ctx))
		return true;
	if (ib) {
		struct gl_buffer_object *ibo = NULL;
		GLuint maxv;

		if (!ody_direct_elts(ctx, prims, nr_prims, ib, &maxv, &elts, &ibo))
			return false;
		if (ibo)
			mapped[nmapped++] = ibo;
		count = maxv + 1;
	}

	ok = ody_direct_attr(ctx, VERT_ATTRIB_POS, count, &vpos, mapped, &nmapped) &&
	     ody_direct_attr(ctx, VERT_ATTRIB_COLOR0, count, &vcol, mapped, &nmapped) &&
	     (!ctx->Texture._EnabledCoordUnits ||
	      ody_direct_attr(ctx, VERT_ATTRIB_TEX0, count, &vtex, mapped, &nmapped)) &&
	     (!octx->hw.ge.lit ||
	      ody_direct_attr(ctx, VERT_ATTRIB_NORMAL, count, &vnrm, mapped, &nmapped));
	if (ok) {
		octx->tri_flags = ctx->Light.Enabled && ctx->Light.Model.TwoSide ? ODY_TRI_TWOSIDE : 0;
		if (ctx->Polygon.CullFlag && ctx->Polygon.CullFaceMode == GL_FRONT_AND_BACK)
			octx->tri_flags |= ODY_TRI_CULL_ALL;
		octx->edge_hw = false;
		octx->edge_array = false;
		octx->edge_every = false;
		if (octx->stats_on)
			ody_stats_draw(octx);
		octx->vtx_cur = 0;
		octx->tcl_pos = &vpos;
		octx->tcl_col = &vcol;
		octx->tcl_tex = ctx->Texture._EnabledCoordUnits ? &vtex : NULL;
		octx->tcl_nrm = octx->hw.ge.lit ? &vnrm : NULL;
		ody_tcl_prims(ctx, prims, nr_prims, elts);
		octx->tcl_pos = octx->tcl_col = octx->tcl_tex = octx->tcl_nrm = NULL;
	}
	octx->tcl_col_ub = NULL;
	for (i = 0; i < nmapped; i++)
		ctx->Driver.UnmapBuffer(ctx, mapped[i], MAP_INTERNAL);
	return ok;
}

static void ody_run_pipeline(struct gl_context *ctx)
{
	struct ody_context *octx = ody_context(ctx);
	struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
	const bool old_mat = octx->vtx_materials, old_lines = octx->vtx_lines;
	const bool old_alpha = octx->vtx_alpha;
	unsigned a;

	/*
	 * materials changing per vertex are not in the GE captures; colour
	 * index materials do nothing in RGBA (mesa-demos geartrain)
	 */
	octx->vtx_materials = false;
	octx->vtx_lines = false;
	octx->vtx_alpha = false;
	for (a = 0; a < VB->PrimitiveCount; a++)
		if (VB->Primitive[a].mode < GL_TRIANGLES)
			octx->vtx_lines = true;
	for (a = _TNL_FIRST_MAT; ctx->Light.Enabled && a < _TNL_ATTRIB_MAT_FRONT_INDEXES; a++)
		if (VB->AttribPtr[a] && VB->AttribPtr[a]->stride)
			octx->vtx_materials = true;
	/* colour material on the lit clip path: the lit alpha is the vertex alpha */
	if (ctx->Light.Enabled && ctx->Light.ColorMaterialEnabled &&
	    util_bitcount(ctx->Transform.ClipPlanesEnabled) > 1) {
		const GLvector4f *c = VB->AttribPtr[_TNL_ATTRIB_COLOR0];

		for (a = 0; c && c->size > 3 && a < (c->stride ? VB->Count : 1); a++)
			if (ody_vec(c, a)[3] != 1.0f)
				octx->vtx_alpha = true;
	}
	/* inputs of the GE program choice: a change validates again */
	if (old_mat != octx->vtx_materials || old_lines != octx->vtx_lines ||
	    old_alpha != octx->vtx_alpha)
		octx->state_dirty = octx->full_dirty = true;

	ody_render_validate(ctx);
	octx->tri_flags = 0;
	octx->edge_hw = false;
	octx->edge_array = false;
	if (!octx->fallback) {
		const GLvector4f *ef = VB->AttribPtr[_TNL_ATTRIB_EDGEFLAG];

		if (ctx->Light.Enabled && ctx->Light.Model.TwoSide)
			octx->tri_flags |= ODY_TRI_TWOSIDE;
		/* unfilled modes per face and their offsets on the board with edge-flag words (T) */
		octx->edge_hw = VB->EdgeFlag != NULL;
		octx->edge_every = ef && ef->stride;
		/* the GE path only: tnl's clipped vertices have no attribute entry */
		octx->edge_array = !VB->EdgeFlag && octx->edge_every && octx->hw_tcl;
		if (ctx->Polygon.CullFlag && ctx->Polygon.CullFaceMode == GL_FRONT_AND_BACK)
			octx->tri_flags |= ODY_TRI_CULL_ALL;
	}
	_tnl_run_pipeline(ctx);
}

void ody_render_state_changed(struct gl_context *ctx)
{
	(void)ctx;
}

void ody_init_render(struct gl_context *ctx)
{
	TNLcontext *tnl = TNL_CONTEXT(ctx);

	ody_render_tab_verts[GL_POLYGON + 1] = _tnl_render_tab_verts[GL_POLYGON + 1];
	ody_render_tab_elts[GL_POLYGON + 1] = _tnl_render_tab_elts[GL_POLYGON + 1];
	_tnl_init_vertices(ctx, ctx->Const.MaxArrayLockSize + 12, V_SIZE * sizeof(GLfloat));
	ody_set_render_funcs(ctx);
	_tnl_need_projected_coords(ctx, GL_FALSE);
	tnl->Driver.RunPipeline = ody_run_pipeline;
	_tnl_destroy_pipeline(ctx);
	_tnl_install_pipeline(ctx, ody_pipeline);
}

/* the software rasterizer for state the board cannot draw */
void ody_fallback(struct ody_context *octx, GLuint bit, bool on)
{
	struct gl_context *ctx = &octx->ctx;
	const GLuint old = octx->fallback;

	if (on)
		octx->fallback |= bit;
	else
		octx->fallback &= ~bit;
	if (!old == !octx->fallback)
		return;
	if (octx->fallback) {
		ody_cmd_flush(octx);
		_swsetup_Wakeup(ctx);
		_tnl_need_projected_coords(ctx, GL_TRUE);
		if (!octx->warned_fallback && getenv("ODYSSEY_DEBUG")) {
			fprintf(stderr, "odyssey: software fallback 0x%x\n", octx->fallback);
			octx->warned_fallback = true;
		}
	} else {
		_swrast_flush(ctx);
		ody_set_render_funcs(ctx);
		_tnl_need_projected_coords(ctx, GL_FALSE);
		_tnl_invalidate_vertex_state(ctx, ~0);
		_tnl_invalidate_vertices(ctx, ~0);
		octx->vtx_attrs = ~0u;
	}
}

/* ODYSSEY_STATS=1: pipeline runs on the GE, swrast and per refusing GE check */
void ody_stats_draw(struct ody_context *octx)
{
	unsigned i;

	if (octx->fallback) {
		octx->stats_swrast++;
		return;
	}
	if (octx->hw_tcl) {
		octx->stats_ge++;
		return;
	}
	for (i = 0; i < octx->nstats; i++)
		if (octx->ge_stats[i].line == octx->sw_why)
			break;
	if (i == octx->nstats) {
		if (octx->nstats == octx->stats_cap) {
			unsigned cap = octx->stats_cap ? 2 * octx->stats_cap : 16;
			struct ody_stat_line *p = realloc(octx->ge_stats, cap * sizeof(*p));

			if (!p)
				return;
			octx->ge_stats = p;
			octx->stats_cap = cap;
		}
		octx->ge_stats[octx->nstats++] = (struct ody_stat_line){ octx->sw_why, 0 };
	}
	octx->ge_stats[i].draws++;
}

void ody_stats_print(struct ody_context *octx, bool final)
{
	unsigned i;

	if (!octx->stats_on)
		return;
	fprintf(stderr, "odyssey stats: GE %llu, swrast %llu\n",
		(unsigned long long)octx->stats_ge, (unsigned long long)octx->stats_swrast);
	for (i = 0; i < octx->nstats; i++)
		fprintf(stderr, "odyssey stats: software transform %llu (odyssey_ge.c:%d)\n",
			(unsigned long long)octx->ge_stats[i].draws, octx->ge_stats[i].line);
	if (octx->stats) {
		const uint64_t *st = octx->st;

		fprintf(stderr, "odyssey stats: %llu words in %llu submits; validate %llu words / %llu "
			"(ge %llu, raster %llu, texture %llu in %llu), %llu texture-only; GE vertices %llu words in %llu draws\n",
			(unsigned long long)st[ODY_ST_WORDS], (unsigned long long)st[ODY_ST_SUBMITS],
			(unsigned long long)st[ODY_ST_VALIDATE], (unsigned long long)st[ODY_ST_NVALIDATE],
			(unsigned long long)st[ODY_ST_GE], (unsigned long long)st[ODY_ST_RASTER],
			(unsigned long long)st[ODY_ST_TEX], (unsigned long long)st[ODY_ST_NTEX],
			(unsigned long long)st[ODY_ST_NTEXONLY],
			(unsigned long long)st[ODY_ST_TCL], (unsigned long long)st[ODY_ST_NTCL]);
		fprintf(stderr, "odyssey stats: %llu ms in %llu batch slot waits, %llu ms in %llu drains\n",
			(unsigned long long)st[ODY_ST_QWAIT_NS] / 1000000, (unsigned long long)st[ODY_ST_NQWAIT],
			(unsigned long long)st[ODY_ST_DRAIN_NS] / 1000000, (unsigned long long)st[ODY_ST_NDRAIN]);
	}
	if (!final)
		return;
	free(octx->ge_stats);
	octx->ge_stats = NULL;
	octx->nstats = octx->stats_cap = 0;
}
