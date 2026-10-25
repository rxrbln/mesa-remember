/* -*- mode: c; c-basic-offset: 3 -*-
 *
 * Copyright 2000 VA Linux Systems Inc., Fremont, California.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * VA LINUX SYSTEMS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF
 * OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/* New fixes:
 *	Daniel Borca <dborca@users.sourceforge.net>, 19 Jul 2004
 *
 * Authors:
 *    Keith Whitwell <keith@tungstengraphics.com>
 */

#include <string.h>

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "main/framebuffer.h"
#include "main/state.h"

#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "swrast_setup/ss_context.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"

#include "tdfx_tris.h"
#include "tdfx_state.h"
#include "tdfx_vb.h"
#include "tdfx_render.h"


static void tdfxRasterPrimitive( struct gl_context *ctx, GLenum prim );
static void tdfxRenderPrimitive( struct gl_context *ctx, GLenum prim );

static GLenum reduced_prim[GL_POLYGON+1] = {
   GL_POINTS,
   GL_LINES,
   GL_LINES,
   GL_LINES,
   GL_TRIANGLES,
   GL_TRIANGLES,
   GL_TRIANGLES,
   GL_TRIANGLES,
   GL_TRIANGLES,
   GL_TRIANGLES
};

/***********************************************************************
 *          Macros for t_dd_tritmp.h to draw basic primitives          *
 ***********************************************************************/

#define TRI( a, b, c )				\
do {						\
   if (DO_FALLBACK)				\
      fxMesa->draw_triangle( fxMesa, a, b, c );	\
   else						\
      tdfx_hw_tri( fxMesa, a, b, c );		\
} while (0)					\

#define QUAD( a, b, c, d )			\
do {						\
   if (DO_FALLBACK) {				\
      fxMesa->draw_triangle( fxMesa, a, b, d );	\
      fxMesa->draw_triangle( fxMesa, b, c, d );	\
   } else {					\
      tdfx_hw_quad( fxMesa, a, b, c, d );	\
   }						\
} while (0)

#define LINE( v0, v1 )				\
do {						\
   if (DO_FALLBACK)				\
      fxMesa->draw_line( fxMesa, v0, v1 );	\
   else						\
      tdfx_hw_line( fxMesa, v0, v1 );		\
} while (0)

#define POINT( v0 )				\
do {						\
   if (DO_FALLBACK)				\
      fxMesa->draw_point( fxMesa, v0 );		\
   else						\
      tdfx_hw_point( fxMesa, v0 );		\
} while (0)


/***********************************************************************
 *              Fallback to swrast for basic primitives                *
 ***********************************************************************/

/* Build an SWvertex from a hardware vertex. 
 *
 * This code is hit only when a mix of accelerated and unaccelerated
 * primitives are being drawn, and only for the unaccelerated
 * primitives.  
 */
static void
tdfx_translate_vertex( struct gl_context *ctx, const tdfxVertex *src, SWvertex *dst)
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   const struct tdfx_vertex_format *fmt = &fxMesa->vtx;
   GLfloat w = 1.0f;

   /* hardware coordinates run top to bottom */
   dst->attrib[VARYING_SLOT_POS][0] = src->x - TRI_X_OFFSET;
   dst->attrib[VARYING_SLOT_POS][1] = fxMesa->height - (src->y - TRI_Y_OFFSET);
   dst->attrib[VARYING_SLOT_POS][2] = src->z;
   dst->attrib[VARYING_SLOT_POS][3] = 1.0f;

   dst->color[0] = (src->argb >> 16) & 0xff;
   dst->color[1] = (src->argb >> 8) & 0xff;
   dst->color[2] = src->argb & 0xff;
   dst->color[3] = src->argb >> 24;

   if (fmt->rhw >= 0) {
      dst->attrib[VARYING_SLOT_POS][3] = src->data[fmt->rhw];
      w = 1.0f / src->data[fmt->rhw];
   }

   /* vertex fog factor, or the eye distance approximated by w */
   dst->attrib[VARYING_SLOT_FOGC][0] = fmt->fog >= 0 ? src->data[fmt->fog] :
                                       fmt->rhw >= 0 ? w : 0.0f;
   dst->attrib[VARYING_SLOT_FOGC][1] = 0.0f;
   dst->attrib[VARYING_SLOT_FOGC][2] = 0.0f;
   dst->attrib[VARYING_SLOT_FOGC][3] = 1.0f;

   if (fmt->st0 >= 0) {
      GLfloat *tc = dst->attrib[VARYING_SLOT_TEX0 + fxMesa->tmu_source[0]];

      tc[0] = src->data[fmt->st0] * w / fxMesa->sScale0;
      tc[1] = src->data[fmt->st0 + 1] * w / fxMesa->tScale0;
      tc[2] = 0.0f;
      tc[3] = fmt->w0 >= 0 ? src->data[fmt->w0] * w : 1.0f;
   }

   if (fmt->st1 >= 0) {
      GLfloat *tc = dst->attrib[VARYING_SLOT_TEX0 + fxMesa->tmu_source[1]];

      tc[0] = src->data[fmt->st1] * w / fxMesa->sScale1;
      tc[1] = src->data[fmt->st1 + 1] * w / fxMesa->tScale1;
      tc[2] = 0.0f;
      tc[3] = fmt->w1 >= 0 ? src->data[fmt->w1] * w : 1.0f;
   }

   dst->pointSize = ctx->Point.Size;
}


static void 
tdfx_fallback_tri( tdfxContextPtr fxMesa, 
		   tdfxVertex *v0, 
		   tdfxVertex *v1, 
		   tdfxVertex *v2 )
{
   struct gl_context *ctx = &fxMesa->glCtx;
   SWvertex v[3];
   tdfx_translate_vertex( ctx, v0, &v[0] );
   tdfx_translate_vertex( ctx, v1, &v[1] );
   tdfx_translate_vertex( ctx, v2, &v[2] );
   _swrast_render_start( ctx );
   _swrast_Triangle( ctx, &v[0], &v[1], &v[2] );
   _swrast_render_finish( ctx );
}


static void 
tdfx_fallback_line( tdfxContextPtr fxMesa,
		    tdfxVertex *v0,
		    tdfxVertex *v1 )
{
   struct gl_context *ctx = &fxMesa->glCtx;
   SWvertex v[2];
   tdfx_translate_vertex( ctx, v0, &v[0] );
   tdfx_translate_vertex( ctx, v1, &v[1] );
   _swrast_render_start( ctx );
   _swrast_Line( ctx, &v[0], &v[1] );
   _swrast_render_finish( ctx );
}


static void 
tdfx_fallback_point( tdfxContextPtr fxMesa, 
		     tdfxVertex *v0 )
{
   struct gl_context *ctx = &fxMesa->glCtx;
   SWvertex v[1];
   tdfx_translate_vertex( ctx, v0, &v[0] );
   _swrast_render_start( ctx );
   _swrast_Point( ctx, &v[0] );
   _swrast_render_finish( ctx );
}

/***********************************************************************
 *                 Functions to draw basic primitives                  *
 ***********************************************************************/

#define DO_FALLBACK 0

/* Need to do clip loop at each triangle when mixing swrast and hw
 * rendering.  These functions are only used when mixed-mode rendering
 * is occurring.
 */
static void tdfx_draw_triangle( tdfxContextPtr fxMesa,
				tdfxVertexPtr v0,
				tdfxVertexPtr v1,
				tdfxVertexPtr v2 )
{
   TRI( v0, v1, v2 );
}

static void tdfx_draw_line( tdfxContextPtr fxMesa,
			    tdfxVertexPtr v0,
			    tdfxVertexPtr v1 )
{
   /* No support for wide lines (avoid wide/aa line fallback).
    */
   LINE(v0, v1);
}

static void tdfx_draw_point( tdfxContextPtr fxMesa,
			     tdfxVertexPtr v0 )
{
   /* No support for wide points.
    */
   POINT( v0 );
}

#undef DO_FALLBACK


#define TDFX_UNFILLED_BIT    0x1
#define TDFX_OFFSET_BIT	     0x2
#define TDFX_TWOSIDE_BIT     0x4
#define TDFX_FLAT_BIT        0x8
#define TDFX_FALLBACK_BIT    0x10
#define TDFX_MAX_TRIFUNC     0x20

static struct {
   tnl_points_func	        points;
   tnl_line_func		line;
   tnl_triangle_func	triangle;
   tnl_quad_func		quad;
} rast_tab[TDFX_MAX_TRIFUNC];

#define DO_FALLBACK (IND & TDFX_FALLBACK_BIT)
#define DO_OFFSET   (IND & TDFX_OFFSET_BIT)
#define DO_UNFILLED (IND & TDFX_UNFILLED_BIT)
#define DO_TWOSIDE  (IND & TDFX_TWOSIDE_BIT)
#define DO_FLAT     (IND & TDFX_FLAT_BIT)
#define DO_TRI       1
#define DO_QUAD      1
#define DO_LINE      1
#define DO_POINTS    1
#define DO_FULL_QUAD 1

#define HAVE_SPEC   0
#define HAVE_HW_FLATSHADE 0
#define HAVE_BACK_COLORS  0
#define VERTEX tdfxVertex
#define TAB rast_tab

/* vertex z is in depth buffer units, the offset unit is one of them */
#define DEPTH_SCALE (1.0f / ctx->DrawBuffer->_MRD)
#define UNFILLED_TRI unfilled_tri
#define UNFILLED_QUAD unfilled_quad
#define VERT_X(_v) _v->x
#define VERT_Y(_v) _v->y
#define VERT_Z(_v) _v->z
/* the y flip to top to bottom buffers reverses the area sign */
#define AREA_IS_CCW( a ) (a > 0)
#define GET_VERTEX(e) TDFX_VERTEX(fxMesa, e)

#define VERT_SET_RGBA( dst, f )			\
do {						\
   GLubyte _c[4];				\
   UNCLAMPED_FLOAT_TO_UBYTE(_c[0], f[0]);	\
   UNCLAMPED_FLOAT_TO_UBYTE(_c[1], f[1]);	\
   UNCLAMPED_FLOAT_TO_UBYTE(_c[2], f[2]);	\
   UNCLAMPED_FLOAT_TO_UBYTE(_c[3], f[3]);	\
   dst->argb = TDFX_PACK_ARGB(_c[0], _c[1], _c[2], _c[3]); \
} while (0)

#define VERT_COPY_RGBA( v0, v1 ) 		\
   v0->argb = v1->argb

#define VERT_SAVE_RGBA( idx )  			\
   color[idx] = v[idx]->argb

#define VERT_RESTORE_RGBA( idx )		\
   v[idx]->argb = color[idx]

#define LOCAL_VARS(n)					\
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);		\
   GLuint color[n] = { 0 };				\
   (void) color;



/***********************************************************************
 *            Functions to draw basic unfilled primitives              *
 ***********************************************************************/

#define RASTERIZE(x) if (fxMesa->raster_primitive != reduced_prim[x]) \
                        tdfxRasterPrimitive( ctx, reduced_prim[x] )
#define RENDER_PRIMITIVE fxMesa->render_primitive
#define IND TDFX_FALLBACK_BIT
#define TAG(x) x
#include "tnl_dd/t_dd_unfilled.h"
#undef IND

/***********************************************************************
 *                 Functions to draw GL primitives                     *
 ***********************************************************************/

#define IND (0)
#define TAG(x) x
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_OFFSET_BIT)
#define TAG(x) x##_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_TWOSIDE_BIT)
#define TAG(x) x##_twoside
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_TWOSIDE_BIT|TDFX_OFFSET_BIT)
#define TAG(x) x##_twoside_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_UNFILLED_BIT)
#define TAG(x) x##_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_OFFSET_BIT|TDFX_UNFILLED_BIT)
#define TAG(x) x##_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_TWOSIDE_BIT|TDFX_UNFILLED_BIT)
#define TAG(x) x##_twoside_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_TWOSIDE_BIT|TDFX_OFFSET_BIT|TDFX_UNFILLED_BIT)
#define TAG(x) x##_twoside_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_FALLBACK_BIT)
#define TAG(x) x##_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_OFFSET_BIT|TDFX_FALLBACK_BIT)
#define TAG(x) x##_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_TWOSIDE_BIT|TDFX_FALLBACK_BIT)
#define TAG(x) x##_twoside_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_TWOSIDE_BIT|TDFX_OFFSET_BIT|TDFX_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_UNFILLED_BIT|TDFX_FALLBACK_BIT)
#define TAG(x) x##_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_OFFSET_BIT|TDFX_UNFILLED_BIT|TDFX_FALLBACK_BIT)
#define TAG(x) x##_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_TWOSIDE_BIT|TDFX_UNFILLED_BIT|TDFX_FALLBACK_BIT)
#define TAG(x) x##_twoside_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_TWOSIDE_BIT|TDFX_OFFSET_BIT|TDFX_UNFILLED_BIT| \
	     TDFX_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"


/* Tdfx doesn't support provoking-vertex flat-shading?
 */
#define IND (TDFX_FLAT_BIT)
#define TAG(x) x##_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_OFFSET_BIT|TDFX_FLAT_BIT)
#define TAG(x) x##_offset_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_TWOSIDE_BIT|TDFX_FLAT_BIT)
#define TAG(x) x##_twoside_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_TWOSIDE_BIT|TDFX_OFFSET_BIT|TDFX_FLAT_BIT)
#define TAG(x) x##_twoside_offset_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_UNFILLED_BIT|TDFX_FLAT_BIT)
#define TAG(x) x##_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_OFFSET_BIT|TDFX_UNFILLED_BIT|TDFX_FLAT_BIT)
#define TAG(x) x##_offset_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_TWOSIDE_BIT|TDFX_UNFILLED_BIT|TDFX_FLAT_BIT)
#define TAG(x) x##_twoside_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_TWOSIDE_BIT|TDFX_OFFSET_BIT|TDFX_UNFILLED_BIT|TDFX_FLAT_BIT)
#define TAG(x) x##_twoside_offset_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_FALLBACK_BIT|TDFX_FLAT_BIT)
#define TAG(x) x##_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_OFFSET_BIT|TDFX_FALLBACK_BIT|TDFX_FLAT_BIT)
#define TAG(x) x##_offset_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_TWOSIDE_BIT|TDFX_FALLBACK_BIT|TDFX_FLAT_BIT)
#define TAG(x) x##_twoside_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_TWOSIDE_BIT|TDFX_OFFSET_BIT|TDFX_FALLBACK_BIT|TDFX_FLAT_BIT)
#define TAG(x) x##_twoside_offset_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_UNFILLED_BIT|TDFX_FALLBACK_BIT|TDFX_FLAT_BIT)
#define TAG(x) x##_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_OFFSET_BIT|TDFX_UNFILLED_BIT|TDFX_FALLBACK_BIT|TDFX_FLAT_BIT)
#define TAG(x) x##_offset_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_TWOSIDE_BIT|TDFX_UNFILLED_BIT|TDFX_FALLBACK_BIT|TDFX_FLAT_BIT)
#define TAG(x) x##_twoside_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (TDFX_TWOSIDE_BIT|TDFX_OFFSET_BIT|TDFX_UNFILLED_BIT| \
	     TDFX_FALLBACK_BIT|TDFX_FLAT_BIT)
#define TAG(x) x##_twoside_offset_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"


static void init_rast_tab( void )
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

   init_flat();
   init_offset_flat();
   init_twoside_flat();
   init_twoside_offset_flat();
   init_unfilled_flat();
   init_offset_unfilled_flat();
   init_twoside_unfilled_flat();
   init_twoside_offset_unfilled_flat();
   init_fallback_flat();
   init_offset_fallback_flat();
   init_twoside_fallback_flat();
   init_twoside_offset_fallback_flat();
   init_unfilled_fallback_flat();
   init_offset_unfilled_fallback_flat();
   init_twoside_unfilled_fallback_flat();
   init_twoside_offset_unfilled_fallback_flat();
}


/**********************************************************************/
/*                 Render whole begin/end objects                     */
/**********************************************************************/


/*
 * Accelerated vertex buffer rendering when renderindex == 0 and there is
 * no clipping, elts is NULL for consecutive vertices.
 */
#define VERT(e)		TDFX_VERTEX(fxMesa, elts ? elts[e] : (e))

static void render_points( struct gl_context *ctx, GLuint start, GLuint count,
			   const GLuint *elts )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   GLuint i;

   tdfxRenderPrimitive( ctx, GL_POINTS );
   for (i = start; i < count; i++)
      tdfx_hw_point( fxMesa, VERT(i) );
}

static void render_lines( struct gl_context *ctx, GLuint start, GLuint count,
			  const GLuint *elts )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   GLuint i;

   tdfxRenderPrimitive( ctx, GL_LINES );
   for (i = start + 1; i < count; i += 2)
      tdfx_hw_line( fxMesa, VERT(i - 1), VERT(i) );
}

static void render_line_strip( struct gl_context *ctx, GLuint start,
			       GLuint count, const GLuint *elts )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   GLuint i;

   tdfxRenderPrimitive( ctx, GL_LINE_STRIP );
   for (i = start + 1; i < count; i++)
      tdfx_hw_line( fxMesa, VERT(i - 1), VERT(i) );
}

static void render_line_loop( struct gl_context *ctx, GLuint start,
			      GLuint count, GLuint flags, const GLuint *elts )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   GLuint i = start + 1;

   tdfxRenderPrimitive( ctx, GL_LINE_LOOP );
   if (!(flags & PRIM_BEGIN))
      i++;
   for (; i < count; i++)
      tdfx_hw_line( fxMesa, VERT(i - 1), VERT(i) );
   if ((flags & PRIM_END) && count - start > 1)
      tdfx_hw_line( fxMesa, VERT(count - 1), VERT(start) );
}

static void render_triangles( struct gl_context *ctx, GLuint start,
			      GLuint count, const GLuint *elts )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   GLuint i;

   tdfxRenderPrimitive( ctx, GL_TRIANGLES );
   for (i = start + 2; i < count; i += 3)
      tdfx_hw_tri( fxMesa, VERT(i - 2), VERT(i - 1), VERT(i) );
}

static void render_tri_strip( struct gl_context *ctx, GLuint start,
			      GLuint count, const GLuint *elts )
{
   tdfxRenderPrimitive( ctx, GL_TRIANGLE_STRIP );
   tdfx_hw_strip( TDFX_CONTEXT(ctx), elts, start, count - start );
}

static void render_tri_fan( struct gl_context *ctx, GLuint start,
			    GLuint count, const GLuint *elts )
{
   tdfxRenderPrimitive( ctx, GL_TRIANGLE_FAN );
   tdfx_hw_fan( TDFX_CONTEXT(ctx), elts, start, count - start );
}

static void render_quads( struct gl_context *ctx, GLuint start, GLuint count,
			  const GLuint *elts )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   GLuint i;

   tdfxRenderPrimitive( ctx, GL_QUADS );
   for (i = start + 3; i < count; i += 4)
      tdfx_hw_quad( fxMesa, VERT(i - 3), VERT(i - 2), VERT(i - 1), VERT(i) );
}

static void render_quad_strip( struct gl_context *ctx, GLuint start,
			       GLuint count, const GLuint *elts )
{
   tdfxRenderPrimitive( ctx, GL_QUAD_STRIP );
   count -= (count - start) & 1;
   tdfx_hw_strip( TDFX_CONTEXT(ctx), elts, start, count - start );
}

static void render_poly( struct gl_context *ctx, GLuint start, GLuint count,
			 const GLuint *elts )
{
   tdfxRenderPrimitive( ctx, GL_POLYGON );
   tdfx_hw_fan( TDFX_CONTEXT(ctx), elts, start, count - start );
}

static void render_noop( struct gl_context *ctx, GLuint start, GLuint count,
			 GLuint flags )
{
   (void) (ctx && start && count && flags);
}

#undef VERT

#define RENDER_FUNCS(prim)						\
static void tdfx_render_##prim##_verts( struct gl_context *ctx,	\
					GLuint start, GLuint count,	\
					GLuint flags )			\
{									\
   (void) flags;							\
   render_##prim( ctx, start, count, NULL );				\
}									\
static void tdfx_render_##prim##_elts( struct gl_context *ctx,		\
				       GLuint start, GLuint count,	\
				       GLuint flags )			\
{									\
   (void) flags;							\
   render_##prim( ctx, start, count, TNL_CONTEXT(ctx)->vb.Elts );	\
}

RENDER_FUNCS(points)
RENDER_FUNCS(lines)
RENDER_FUNCS(line_strip)
RENDER_FUNCS(triangles)
RENDER_FUNCS(tri_strip)
RENDER_FUNCS(tri_fan)
RENDER_FUNCS(quads)
RENDER_FUNCS(quad_strip)
RENDER_FUNCS(poly)

static void tdfx_render_line_loop_verts( struct gl_context *ctx, GLuint start,
					 GLuint count, GLuint flags )
{
   render_line_loop( ctx, start, count, flags, NULL );
}

static void tdfx_render_line_loop_elts( struct gl_context *ctx, GLuint start,
					GLuint count, GLuint flags )
{
   render_line_loop( ctx, start, count, flags, TNL_CONTEXT(ctx)->vb.Elts );
}

static tnl_render_func tdfx_render_tab_verts[GL_POLYGON+2] =
{
   tdfx_render_points_verts,
   tdfx_render_lines_verts,
   tdfx_render_line_loop_verts,
   tdfx_render_line_strip_verts,
   tdfx_render_triangles_verts,
   tdfx_render_tri_strip_verts,
   tdfx_render_tri_fan_verts,
   tdfx_render_quads_verts,
   tdfx_render_quad_strip_verts,
   tdfx_render_poly_verts,
   render_noop,
};

static tnl_render_func tdfx_render_tab_elts[GL_POLYGON+2] =
{
   tdfx_render_points_elts,
   tdfx_render_lines_elts,
   tdfx_render_line_loop_elts,
   tdfx_render_line_strip_elts,
   tdfx_render_triangles_elts,
   tdfx_render_tri_strip_elts,
   tdfx_render_tri_fan_elts,
   tdfx_render_quads_elts,
   tdfx_render_quad_strip_elts,
   tdfx_render_poly_elts,
   render_noop,
};


/**********************************************************************/
/*                   Render clipped primitives                        */
/**********************************************************************/



static void tdfxRenderClippedPoly( struct gl_context *ctx, const GLuint *elts, 
				   GLuint n )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct vertex_buffer *VB = &tnl->vb;
   GLuint prim = fxMesa->render_primitive;

   /* Render the new vertices as an unclipped polygon. 
    */
   {
      GLuint *tmp = VB->Elts;
      VB->Elts = (GLuint *)elts;
      tnl->Driver.Render.PrimTabElts[GL_POLYGON]( ctx, 0, n, PRIM_BEGIN|PRIM_END );
      VB->Elts = tmp;
   }

   /* Restore the render primitive
    */
   if (prim != GL_POLYGON)
      tnl->Driver.Render.PrimitiveNotify( ctx, prim );
}

static void tdfxRenderClippedLine( struct gl_context *ctx, GLuint ii, GLuint jj )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   tnl->Driver.Render.Line( ctx, ii, jj );
}

static void tdfxFastRenderClippedPoly( struct gl_context *ctx,
				       const GLuint *elts, GLuint n )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT( ctx );

   if (n == 3)
      tdfx_hw_tri( fxMesa, TDFX_VERTEX(fxMesa, elts[0]),
		   TDFX_VERTEX(fxMesa, elts[1]), TDFX_VERTEX(fxMesa, elts[2]) );
   else
      tdfx_hw_fan( fxMesa, elts, 0, n );
}

/**********************************************************************/
/*                    Choose render functions                         */
/**********************************************************************/


#define DD_FLATSHADE         (1 << 0)
#define DD_TRI_LIGHT_TWOSIDE (1 << 1)
#define DD_TRI_UNFILLED      (1 << 2)
#define DD_TRI_SMOOTH        (1 << 3)
#define DD_TRI_STIPPLE       (1 << 4)
#define DD_TRI_OFFSET        (1 << 5)
#define DD_LINE_SMOOTH       (1 << 6)
#define DD_LINE_STIPPLE      (1 << 7)
#define DD_POINT_SMOOTH      (1 << 8)

#define POINT_FALLBACK (DD_POINT_SMOOTH)
#define LINE_FALLBACK (DD_LINE_STIPPLE)
#define TRI_FALLBACK (DD_TRI_SMOOTH)
#define ANY_FALLBACK_FLAGS (POINT_FALLBACK|LINE_FALLBACK|TRI_FALLBACK|DD_TRI_STIPPLE)
#define ANY_RASTER_FLAGS (DD_FLATSHADE|DD_TRI_LIGHT_TWOSIDE|DD_TRI_OFFSET| \
			  DD_TRI_UNFILLED)


/* All state referenced below:
 */
#define _TDFX_NEW_RENDERSTATE (_NEW_LINE |			\
			       _NEW_POINT |			\
			       _NEW_POLYGON |			\
			       _NEW_LIGHT |			\
			       _NEW_PROGRAM |			\
			       _NEW_POLYGONSTIPPLE)

GLuint
tdfxTriangleCaps( const struct gl_context *ctx )
{
   return ((ctx->Light.ShadeModel == GL_FLAT) ? DD_FLATSHADE : 0) |
          ((ctx->Light.Enabled &&
            ctx->Light.Model.TwoSide) ? DD_TRI_LIGHT_TWOSIDE : 0) |
          ((ctx->Polygon.FrontMode != GL_FILL ||
            ctx->Polygon.BackMode != GL_FILL) ? DD_TRI_UNFILLED : 0) |
          (ctx->Polygon.SmoothFlag ? DD_TRI_SMOOTH : 0) |
          (ctx->Polygon.StippleFlag ? DD_TRI_STIPPLE : 0) |
          ((ctx->Polygon.OffsetPoint ||
            ctx->Polygon.OffsetLine ||
            ctx->Polygon.OffsetFill) ? DD_TRI_OFFSET : 0) |
          (ctx->Line.SmoothFlag ? DD_LINE_SMOOTH : 0) |
          (ctx->Line.StippleFlag ? DD_LINE_STIPPLE : 0) |
          (ctx->Point.SmoothFlag ? DD_POINT_SMOOTH : 0);
}

GLboolean
tdfxNeedExtraVertexState( const struct gl_context *ctx )
{
   return (tdfxTriangleCaps(ctx) & (DD_TRI_LIGHT_TWOSIDE|DD_TRI_UNFILLED)) != 0;
}


static void tdfxChooseRenderState(struct gl_context *ctx)
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   GLuint flags = tdfxTriangleCaps(ctx);
   GLuint index = 0;

   if (0) {
      fxMesa->draw_point = tdfx_draw_point;
      fxMesa->draw_line = tdfx_draw_line;
      fxMesa->draw_triangle = tdfx_draw_triangle;
      index |= TDFX_FALLBACK_BIT;
   }

   if (flags & (ANY_FALLBACK_FLAGS|ANY_RASTER_FLAGS)) {
      if (flags & ANY_RASTER_FLAGS) {
	 if (flags & DD_TRI_LIGHT_TWOSIDE)    index |= TDFX_TWOSIDE_BIT;
	 if (flags & DD_TRI_OFFSET)	      index |= TDFX_OFFSET_BIT;
	 if (flags & DD_TRI_UNFILLED)	      index |= TDFX_UNFILLED_BIT;
	 if (flags & DD_FLATSHADE)	      index |= TDFX_FLAT_BIT;
      }

      fxMesa->draw_point = tdfx_draw_point;
      fxMesa->draw_line = tdfx_draw_line;
      fxMesa->draw_triangle = tdfx_draw_triangle;

      /* Hook in fallbacks for specific primitives.
       *
       * DD_TRI_UNFILLED is here because the unfilled_tri functions use
       * fxMesa->draw_tri *always*, and thus can't use the multipass
       * approach to cliprects.
       *
       */
      if (flags & (POINT_FALLBACK|
		   LINE_FALLBACK|
		   TRI_FALLBACK|
		   DD_TRI_STIPPLE|
		   DD_TRI_UNFILLED))
      {
	 if (flags & POINT_FALLBACK)
	    fxMesa->draw_point = tdfx_fallback_point;

	 if (flags & LINE_FALLBACK)
	    fxMesa->draw_line = tdfx_fallback_line;

	 if (flags & TRI_FALLBACK)
	    fxMesa->draw_triangle = tdfx_fallback_tri;

	 if ((flags & DD_TRI_STIPPLE) && !fxMesa->haveHwStipple)
	    fxMesa->draw_triangle = tdfx_fallback_tri;

	 index |= TDFX_FALLBACK_BIT;
      }
   }

   if (fxMesa->RenderIndex != index) {
      fxMesa->RenderIndex = index;

      tnl->Driver.Render.Points = rast_tab[index].points;
      tnl->Driver.Render.Line = rast_tab[index].line;
      tnl->Driver.Render.Triangle = rast_tab[index].triangle;
      tnl->Driver.Render.Quad = rast_tab[index].quad;

      if (index == 0) {
	 tnl->Driver.Render.PrimTabVerts = tdfx_render_tab_verts;
	 tnl->Driver.Render.PrimTabElts = tdfx_render_tab_elts;
	 tnl->Driver.Render.ClippedLine = line; /* from tritmp.h */
	 tnl->Driver.Render.ClippedPolygon = tdfxFastRenderClippedPoly;
      } else {
	 tnl->Driver.Render.PrimTabVerts = _tnl_render_tab_verts;
	 tnl->Driver.Render.PrimTabElts = _tnl_render_tab_elts;
	 tnl->Driver.Render.ClippedLine = tdfxRenderClippedLine;
	 tnl->Driver.Render.ClippedPolygon = tdfxRenderClippedPoly;
      }
   }
}

/**********************************************************************/
/*                Use multipass rendering for cliprects               */
/**********************************************************************/



/**********************************************************************/
/*                Runtime render state and callbacks                  */
/**********************************************************************/

static void tdfxRunPipeline( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);

   tdfxPrepareRender( fxMesa );

   if (fxMesa->new_state) {
      tdfxDDUpdateHwState( ctx );
   }

   /* the window system front buffer is updated on flush */
   if (fxMesa->draw_rb && _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
      fxMesa->front_buffer_dirty = GL_TRUE;

   if (!fxMesa->Fallback && fxMesa->new_gl_state) {
      if (fxMesa->new_gl_state & _TDFX_NEW_RASTERSETUP)
	 tdfxChooseVertexState( ctx );
      
      if (fxMesa->new_gl_state & _TDFX_NEW_RENDERSTATE)
	 tdfxChooseRenderState( ctx );
      
      fxMesa->new_gl_state = 0;
   }

   _tnl_run_pipeline( ctx );
}


static void tdfxRenderStart( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);

   tdfxCheckTexSizes( ctx );

   tnl->Driver.Render.Multipass = NULL;
}



/* Always called between RenderStart and RenderFinish */
static void tdfxRasterPrimitive( struct gl_context *ctx, GLenum prim )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT( ctx );

   FLUSH_BATCH( fxMesa );

   fxMesa->raster_primitive = prim;

   /* polygon stipple only applies to triangles */
   if (ctx->Polygon.StippleFlag)
      tdfxUpdateFbzMode(ctx);
}



/* Determine the rasterized primitive when not drawing unfilled 
 * polygons.
 *
 * Used only for the default render stage which always decomposes
 * primitives to trianges/lines/points.  For the accelerated stage,
 * which renders strips as strips, the equivalent calculations are
 * performed in tdfx_render.c.
 */
static void tdfxRenderPrimitive( struct gl_context *ctx, GLenum prim )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   GLuint rprim = reduced_prim[prim];

   fxMesa->render_primitive = prim;

   if (rprim == GL_TRIANGLES && (tdfxTriangleCaps(ctx) & DD_TRI_UNFILLED))
      return;
       
   if (fxMesa->raster_primitive != rprim) {
      tdfxRasterPrimitive( ctx, rprim );
   }
}

static void tdfxRenderFinish( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);

   if (fxMesa->RenderIndex & TDFX_FALLBACK_BIT)
      _swrast_flush( ctx );
}


/**********************************************************************/
/*               Manage total rasterization fallbacks                 */
/**********************************************************************/

static const char *fallbackStrings[] = {
   "3D/Rect/Cube Texture map",
   "glDrawBuffer(GL_FRONT_AND_BACK)",
   "Separate specular color",
   "glEnable/Disable(GL_STENCIL_TEST)",
   "glRenderMode(selection or feedback)",
   "glLogicOp()",
   "Texture env mode",
   "Texture border",
   "glColorMask",
   "blend mode",
   "line stipple",
   "Rasterization disable"
};


static const char *getFallbackString(GLuint bit)
{
   int i = 0;
   while (bit > 1) {
      i++;
      bit >>= 1;
   }
   return fallbackStrings[i];
}


void tdfxFallback( struct gl_context *ctx, GLuint bit, GLboolean mode )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   GLuint oldfallback = fxMesa->Fallback;

   if (mode) {
      fxMesa->Fallback |= bit;
      if (oldfallback == 0) {
         /*printf("Go to software rendering, bit = 0x%x\n", bit);*/
	 FLUSH_BATCH(fxMesa);
	 _swsetup_Wakeup( ctx );
	 fxMesa->RenderIndex = ~0;
         if (TDFX_DEBUG & DEBUG_VERBOSE_FALL) {
            fprintf(stderr, "Tdfx begin software fallback: 0x%x %s\n",
                    bit, getFallbackString(bit));
         }
      }
   }
   else {
      fxMesa->Fallback &= ~bit;
      if (oldfallback == bit) {
         /*printf("Go to hardware rendering, bit = 0x%x\n", bit);*/
	 _swrast_flush( ctx );
	 tnl->Driver.Render.Start = tdfxRenderStart;
	 tnl->Driver.Render.PrimitiveNotify = tdfxRenderPrimitive;
	 tnl->Driver.Render.Finish = tdfxRenderFinish;
	 tnl->Driver.Render.BuildVertices = tdfxBuildVertices;
	 fxMesa->new_gl_state |= (_TDFX_NEW_RENDERSTATE|
				  _TDFX_NEW_RASTERSETUP);
         if (TDFX_DEBUG & DEBUG_VERBOSE_FALL) {
            fprintf(stderr, "Tdfx end software fallback: 0x%x %s\n",
                    bit, getFallbackString(bit));
         }
      }
   }
}


void tdfxDDInitTriFuncs( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   static int firsttime = 1;

   if (firsttime) {
      init_rast_tab();
      firsttime = 0;
   }

   fxMesa->RenderIndex = ~0;
	
   tnl->Driver.RunPipeline              = tdfxRunPipeline;
   tnl->Driver.Render.Start             = tdfxRenderStart;
   tnl->Driver.Render.Finish            = tdfxRenderFinish; 
   tnl->Driver.Render.PrimitiveNotify   = tdfxRenderPrimitive;
   tnl->Driver.Render.ResetLineStipple  = _swrast_ResetLineStipple;
   tnl->Driver.Render.BuildVertices     = tdfxBuildVertices;
   tnl->Driver.Render.Multipass		= NULL;
}
