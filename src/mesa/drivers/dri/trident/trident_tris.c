// SPDX-License-Identifier: MIT
/*
 * Triangle/line/point rendering for the Trident classic DRI driver.
 * Copyright 2026 René Rebe <rene@exactco.de>  (modeled on i810 by K. Whitwell)
 *
 * Triangles and quads are queued as kernel vertices (struct drm_trident_vertex)
 * in the engine's fixed point formats, as the vendor driver's setup produces
 * them (docs/trident-3d/3D-NOTES.md); lines and points have no traced engine
 * path and go to swrast.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "main/state.h"
#include "util/rounding.h"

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

/* Whole pixel in 12.4, on the render target (the vendor snaps likewise) */
static inline GLuint trident_coord(GLfloat c, GLuint max)
{
	GLint i = (GLint)_mesa_lroundevenf(c);

	return (GLuint)CLAMP(i, 0, (GLint)max) << 4;
}

static void trident_draw_triangle(tridentContextPtr tmesa,
				  tridentVertexPtr v0, tridentVertexPtr v1,
				  tridentVertexPtr v2)
{
	const tridentVertex *v[3] = { v0, v1, v2 };
	const struct trident_renderbuffer *rb = tmesa->draw_rb;
	const GLboolean tex = tmesa->vertex_tex && tmesa->CurrentTexObj;
	const GLboolean persp = tex &&
		(tmesa->ctx_flags & TRIDENT_CTX_PERSPECTIVE);
	struct drm_trident_vertex *out;
	GLfloat scale = 1.0f, soff = 0.0f, toff = 0.0f, tw = 0.0f, th = 0.0f;
	GLfloat a = trident_area(v0, v1, v2);
	GLuint argb = v2->v.color;
	GLboolean flat = tmesa->glCtx.Light.ShadeModel == GL_FLAT;
	int i;

	if ((a < 0 && tmesa->cull_neg_area) || (a > 0 && tmesa->cull_pos_area))
		return;
	if (!rb || !tridentReserveVertices(tmesa, TRIDENT_TRI_DWORDS))
		return;

	if (tex) {
		tw = (GLfloat)(1 << tmesa->CurrentTexObj->log2w) * 16.0f;
		th = (GLfloat)(1 << tmesa->CurrentTexObj->log2h) * 16.0f;
		/* integer wrap offset keeps the 12.4 texel coordinates small */
		soff = floorf(MIN3(v0->v.s, v1->v.s, v2->v.s));
		toff = floorf(MIN3(v0->v.t, v1->v.t, v2->v.t));
	}
	if (persp) {
		int e;

		/* 1/w normalised so the largest lands in [0.5, 1) */
		frexpf(MAX3(v0->v.w, v1->v.w, v2->v.w), &e);
		scale = ldexpf(1.0f, -e);
	}

	out = (struct drm_trident_vertex *)(tmesa->vb + tmesa->vb_used);
	for (i = 0; i < 3; i++) {
		const GLfloat rhw = persp ? v[i]->v.w * scale : 1.0f;

		out[i].x = trident_coord(v[i]->v.x, rb->base.Base.Width);
		out[i].y = trident_coord(v[i]->v.y, rb->base.Base.Height);
		out[i].z = (GLuint)(CLAMP(v[i]->v.z, 0.0f, 1.0f) * 1048576.0f);
		/* GL_FLAT takes the provoking (last) vertex colour */
		out[i].argb = flat ? argb : v[i]->v.color;
		out[i].u = tex ? (GLint)_mesa_lroundevenf((v[i]->v.s - soff) * tw * rhw) : 0;
		out[i].v = tex ? (GLint)_mesa_lroundevenf((v[i]->v.t - toff) * th * rhw) : 0;
		out[i].w = persp ? (GLuint)(rhw * 32768.0f) : 0;
	}
	tmesa->vb_used += TRIDENT_TRI_DWORDS;
}

static inline void trident_draw_quad(tridentContextPtr tmesa,
				     tridentVertexPtr v0, tridentVertexPtr v1,
				     tridentVertexPtr v2, tridentVertexPtr v3)
{
	trident_draw_triangle(tmesa, v0, v1, v3);
	trident_draw_triangle(tmesa, v1, v2, v3);
}

/* Lines and points: no verified GE path, render via swrast. */
static void trident_fallback_line(tridentContextPtr tmesa,
				  tridentVertexPtr v0, tridentVertexPtr v1);
static void trident_fallback_point(tridentContextPtr tmesa,
				   tridentVertexPtr v0);

#define trident_draw_line  trident_fallback_line
#define trident_draw_point trident_fallback_point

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

#define HAVE_SPEC         0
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

#define VERT_SET_SPEC(v, c)
#define VERT_COPY_SPEC(v0, v1)
#define VERT_SAVE_SPEC(idx)
#define VERT_RESTORE_SPEC(idx)

#define LOCAL_VARS(n)						\
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);		\
	GLuint color[n] = { 0 };				\
	(void)color;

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

/* Projective texture coordinates need the software rasterizer */
static void tridentRenderStart(struct gl_context *ctx)
{
	TNLcontext *tnl = TNL_CONTEXT(ctx);

	if (!tridentSetVertexFormat(ctx)) {
		FALLBACK(TRIDENT_CONTEXT(ctx), TRIDENT_FALLBACK_TEXTURE, GL_TRUE);
		tnl->Driver.Render.Start(ctx);
	}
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
	"Rasterization disabled",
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
			tridentFlushCmdBuf(tmesa);
			_swsetup_Wakeup(ctx);
			tmesa->RenderIndex = ~0;
			if (getenv("TRIDENT_DEBUG_FALLBACK"))
				fprintf(stderr, "trident: fallback %s\n",
					getFallbackString(bit));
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
