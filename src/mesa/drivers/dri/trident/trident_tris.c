// SPDX-License-Identifier: MIT
/*
 * Triangle/line/point rendering for the Trident classic DRI driver.
 * Copyright 2026 René Rebe <rene@exactco.de>  (modeled on i810 by K. Whitwell)
 *
 * Triangles and quads go to the GE via tr_3d_triangle (trident_cmd); lines and
 * points fall back to swrast (no verified GE line/point path yet).  Depth test,
 * blending and texturing fall back to swrast where the chip lacks the hardware
 * (see trident_state.c) - documented limits, never silently wrong output.
 */
#include <math.h>

#include "main/glheader.h"
#include "main/mtypes.h"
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
#include "trident_tris.h"
#include "trident_vb.h"
#include "trident_state.h"
#include "trident_tex.h"

/* GE primitive classes (reduced) */
#define TRIDENT_PRIM_POINTS	0
#define TRIDENT_PRIM_LINES	1
#define TRIDENT_PRIM_TRIANGLES	2

static const GLuint hw_prim[GL_POLYGON + 1] = {
	TRIDENT_PRIM_POINTS, TRIDENT_PRIM_LINES, TRIDENT_PRIM_LINES,
	TRIDENT_PRIM_LINES, TRIDENT_PRIM_TRIANGLES, TRIDENT_PRIM_TRIANGLES,
	TRIDENT_PRIM_TRIANGLES, TRIDENT_PRIM_TRIANGLES, TRIDENT_PRIM_TRIANGLES,
	TRIDENT_PRIM_TRIANGLES,
};

static const GLenum reduced_prim[GL_POLYGON + 1] = {
	GL_POINTS, GL_LINES, GL_LINES, GL_LINES, GL_TRIANGLES, GL_TRIANGLES,
	GL_TRIANGLES, GL_TRIANGLES, GL_TRIANGLES, GL_TRIANGLES,
};

/***********************************************************************
 *                 Emit primitives to the GE                           *
 ***********************************************************************/

static inline int32_t f_16_16(GLfloat v)
{
	return (int32_t)lroundf(v * 65536.0f);
}

static inline void trident_fill_vertex(const tridentVertex *s,
				       struct tr_vertex *d, int textured)
{
	d->x = f_16_16(s->v.x);
	d->y = f_16_16(s->v.y);
	d->argb = s->v.color;
	d->z = f_16_16(s->v.z);
	if (textured) {
		d->u = f_16_16(s->v.u);
		d->v = f_16_16(s->v.v);
		d->w = f_16_16(s->v.w);	/* EMIT_4F_VIEWPORT w (1/clipw) */
	} else {
		d->u = d->v = 0;
		d->w = 0;
	}
}

static void trident_emit(tridentContextPtr tmesa, struct tr_cmd *tc)
{
	if (tmesa->draw_rb && tmesa->draw_rb->bo)
		trident_cmdbuf_add_bo(&tmesa->cmdbuf, tmesa->draw_rb->bo);
	trident_cmdbuf_append(&tmesa->cmdbuf, tc);
}

/* signed area*2 in screen space, 16.16 collapsed to float for the sign only */
static inline GLfloat trident_area(const tridentVertex *v0,
				   const tridentVertex *v1,
				   const tridentVertex *v2)
{
	GLfloat ex = v1->v.x - v0->v.x, ey = v1->v.y - v0->v.y;
	GLfloat fx = v2->v.x - v0->v.x, fy = v2->v.y - v0->v.y;
	return ex * fy - ey * fx;
}

static inline void trident_draw_triangle(tridentContextPtr tmesa,
					 tridentVertexPtr v0,
					 tridentVertexPtr v1,
					 tridentVertexPtr v2)
{
	uint32_t buf[3 * 8 * 2];
	struct tr_cmd tc;
	struct tr_vertex tv[3];
	int tex = tmesa->vertex_size > 5;
	GLfloat a = trident_area(v0, v1, v2);

	if ((a < 0 && tmesa->cull_neg_area) || (a > 0 && tmesa->cull_pos_area))
		return;

	trident_fill_vertex(v0, &tv[0], tex);
	trident_fill_vertex(v1, &tv[1], tex);
	trident_fill_vertex(v2, &tv[2], tex);

	/* No verified HW shade-mode flush (3D-NOTES §5 [O]); the GE gouraud-
	 * interpolates, so force GL_FLAT by replicating the provoking (last)
	 * vertex colour - correct without the open mode-word transport.
	 */
	if (tmesa->glCtx.Light.ShadeModel == GL_FLAT)
		tv[0].argb = tv[1].argb = tv[2].argb;

	tr_begin(&tc, buf, 3 * 8);
	/* depth-test draws are swrast-gated (no HW Z), so zenable=0 here */
	tr_3d_triangle(&tc, tv, tex, tex, 0);
	trident_emit(tmesa, &tc);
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

#define VERT_SET_RGBA(v, c)					\
do {								\
	GLubyte *vc = v->ub4[4];				\
	UNCLAMPED_FLOAT_TO_UBYTE(vc[2], (c)[0]); /* R -> byte2 */\
	UNCLAMPED_FLOAT_TO_UBYTE(vc[1], (c)[1]); /* G -> byte1 */\
	UNCLAMPED_FLOAT_TO_UBYTE(vc[0], (c)[2]); /* B -> byte0 */\
	UNCLAMPED_FLOAT_TO_UBYTE(vc[3], (c)[3]); /* A -> byte3 */\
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
	tmesa->hw_primitive = hw_prim[rprim];

	/* (re)assert the render target before a batch of GE primitives */
	if (rprim == GL_TRIANGLES)
		tridentEmitRenderTarget(tmesa);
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

static void tridentRunPipeline(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);

	tridentPrepareRender(tmesa);
	if (tmesa->new_state)
		tridentDDUpdateHWState(ctx);

	if (!tmesa->Fallback && tmesa->NewGLState) {
		if (tmesa->NewGLState & _TRIDENT_NEW_VERTEX)
			tridentChooseVertexState(ctx);
		if (tmesa->NewGLState & _TRIDENT_NEW_RENDER)
			tridentChooseRenderState(ctx);
		tmesa->NewGLState = 0;
	}
	_tnl_run_pipeline(ctx);
}

static void tridentRenderStart(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	TNLcontext *tnl = TNL_CONTEXT(ctx);
	GLboolean tex = ctx->Texture._EnabledCoordUnits != 0;
	GLboolean tex_ok = GL_FALSE;

	if (!tridentSetVertexFormat(ctx)) {
		FALLBACK(tmesa, TRIDENT_FALLBACK_TEXTURE, GL_TRUE);
		tnl->Driver.Render.Start(ctx);
		return;
	}

	/* HW texture: single unit 0, supported format -> bind; else swrast */
	if (tex)
		tex_ok = !(ctx->Texture._EnabledCoordUnits & ~1u) &&
			 trident_update_texture(ctx, 0);
	FALLBACK(tmesa, TRIDENT_FALLBACK_TEXTURE, tex && !tex_ok);
	if (tmesa->Fallback) {
		tnl->Driver.Render.Start(ctx);
		return;
	}

	tridentEmitRenderTarget(tmesa);
	if (tex_ok) {
		struct trident_texture_object *tObj =
			trident_tex_obj(ctx->Texture.Unit[0]._Current);
		uint32_t buf[8 * 2];
		struct tr_cmd tc;

		tr_begin(&tc, buf, 8);
		tr_3d_tex(&tc, &tObj->hwdesc);
		trident_cmdbuf_add_bo(&tmesa->cmdbuf, tObj->bo);
		trident_cmdbuf_append(&tmesa->cmdbuf, &tc);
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

static const char * const fallbackStrings[] = {
	"Texture", "glDrawBuffer(FRONT_AND_BACK)", "glReadBuffer",
	"Stencil", "glRenderMode", "glLogicOp", "Depth test",
	"Blend", "Rasterization disabled",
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
			tmesa->NewGLState |= (_TRIDENT_NEW_RENDER | _TRIDENT_NEW_VERTEX);
			(void)getFallbackString;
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

	tnl->Driver.RunPipeline = tridentRunPipeline;
	tnl->Driver.Render.Start = tridentRenderStart;
	tnl->Driver.Render.Finish = tridentRenderFinish;
	tnl->Driver.Render.PrimitiveNotify = tridentRenderPrimitive;
	tnl->Driver.Render.ResetLineStipple = _swrast_ResetLineStipple;
	tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
	tnl->Driver.Render.CopyPV = _tnl_copy_pv;
	tnl->Driver.Render.Interp = _tnl_interp;
}
