/* -*- c-basic-offset: 3 -*- */
/**************************************************************************

Copyright 2000, 2001 ATI Technologies Inc., Ontario, Canada, and
                     VA Linux Systems Inc., Fremont, California.
Copyright 2026 René Rebe <rene@exactco.de>

All Rights Reserved.

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
on the rights to use, copy, modify, merge, publish, distribute, sub
license, and/or sell copies of the Software, and to permit persons to whom
the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice (including the next
paragraph) shall be included in all copies or substantial portions of the
Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
ATI, VA LINUX SYSTEMS AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Keith Whitwell <keith@tungstengraphics.com>
 *
 */

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/colormac.h"
#include "main/macros.h"
#include "main/state.h"

#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"

#include "r128_context.h"
#include "r128_tris.h"
#include "r128_state.h"
#include "r128_tex.h"
#include "r128_ioctl.h"

static const GLuint hw_prim[GL_POLYGON+1] = {
   R128_CCE_VC_CNTL_PRIM_TYPE_POINT,
   R128_CCE_VC_CNTL_PRIM_TYPE_LINE,
   R128_CCE_VC_CNTL_PRIM_TYPE_LINE,
   R128_CCE_VC_CNTL_PRIM_TYPE_LINE,
   R128_CCE_VC_CNTL_PRIM_TYPE_TRI_LIST,
   R128_CCE_VC_CNTL_PRIM_TYPE_TRI_LIST,
   R128_CCE_VC_CNTL_PRIM_TYPE_TRI_LIST,
   R128_CCE_VC_CNTL_PRIM_TYPE_TRI_LIST,
   R128_CCE_VC_CNTL_PRIM_TYPE_TRI_LIST,
   R128_CCE_VC_CNTL_PRIM_TYPE_TRI_LIST,
};

static void r128RasterPrimitive( struct gl_context *ctx, GLuint hwprim );
static void r128RenderPrimitive( struct gl_context *ctx, GLenum prim );
static void r128ChooseEltMode( struct gl_context *ctx );


/***********************************************************************
 *                    Emit primitives as inline vertices               *
 ***********************************************************************/
	
#define HAVE_QUADS 0
#define HAVE_LINES 1
#define HAVE_POINTS 1
#define CTX_ARG r128ContextPtr rmesa
#define GET_VERTEX_DWORDS() rmesa->vertex_size
#define ALLOC_VERTS( n, size ) r128AllocDmaLow( rmesa, (n), (size) * 4 )
#undef LOCAL_VARS
#define LOCAL_VARS						\
   r128ContextPtr rmesa = R128_CONTEXT(ctx);			\
   const char *vertptr = rmesa->verts;
#define VERT(x) (r128Vertex *)(vertptr + ((x) * vertsize * 4))
#define VERTEX r128Vertex
#undef TAG
#define TAG(x) r128_##x
#include "tnl_dd/t_dd_triemit.h"
#undef TAG
#undef LOCAL_VARS


/***********************************************************************
 *          Macros for t_dd_tritmp.h to draw basic primitives          *
 ***********************************************************************/

#define TRI( a, b, c )				\
do {						\
   if (DO_FALLBACK)				\
      rmesa->draw_tri( rmesa, a, b, c );	\
   else						\
      r128_triangle( rmesa, a, b, c );		\
} while (0)

#define QUAD( a, b, c, d )			\
do {						\
   if (DO_FALLBACK) {				\
      rmesa->draw_tri( rmesa, a, b, d );	\
      rmesa->draw_tri( rmesa, b, c, d );	\
   } else 					\
      r128_quad( rmesa, a, b, c, d );		\
} while (0)

#define LINE( v0, v1 )				\
do {						\
   if (DO_FALLBACK)				\
      rmesa->draw_line( rmesa, v0, v1 );	\
   else 					\
      r128_line( rmesa, v0, v1 );		\
} while (0)

#define POINT( v0 )				\
do {						\
   if (DO_FALLBACK)				\
      rmesa->draw_point( rmesa, v0 );		\
   else 					\
      r128_point( rmesa, v0 );			\
} while (0)


/***********************************************************************
 *              Build render functions from dd templates               *
 ***********************************************************************/

#define R128_OFFSET_BIT	0x01
#define R128_TWOSIDE_BIT	0x02
#define R128_UNFILLED_BIT	0x04
#define R128_FALLBACK_BIT	0x08
#define R128_MAX_TRIFUNC	0x10


static struct {
   tnl_points_func	        points;
   tnl_line_func		line;
   tnl_triangle_func	triangle;
   tnl_quad_func		quad;
} rast_tab[R128_MAX_TRIFUNC];


#define DO_FALLBACK (IND & R128_FALLBACK_BIT)
#define DO_OFFSET   (IND & R128_OFFSET_BIT)
#define DO_UNFILLED (IND & R128_UNFILLED_BIT)
#define DO_TWOSIDE  (IND & R128_TWOSIDE_BIT)
#define DO_FLAT      0
#define DO_TRI       1
#define DO_QUAD      1
#define DO_LINE      1
#define DO_POINTS    1
#define DO_FULL_QUAD 1

#define HAVE_SPEC   1
#define HAVE_BACK_COLORS  0
#define HAVE_HW_FLATSHADE 1
#define VERTEX r128Vertex
#define TAB rast_tab

/* vertex Z is in [0,1], the template scales the units by _MRD */
#define DEPTH_SCALE rmesa->depth_scale
#define UNFILLED_TRI unfilled_tri
#define UNFILLED_QUAD unfilled_quad
#define VERT_X(_v) _v->v.x
#define VERT_Y(_v) _v->v.y
#define VERT_Z(_v) _v->v.z
/* The area sign of a winding flips with the window system y flip */
#define AREA_IS_CCW( a ) (rmesa->draw_y_up ? (a) < 0 : (a) > 0)
#define GET_VERTEX(e) (rmesa->verts + (e * rmesa->vertex_size * sizeof(int)))

#define VERT_SET_RGBA( v, c )  					\
do {								\
   r128_color_t *color = (r128_color_t *)&((v)->ui[coloroffset]);	\
   UNCLAMPED_FLOAT_TO_UBYTE(color->red, (c)[0]);		\
   UNCLAMPED_FLOAT_TO_UBYTE(color->green, (c)[1]);		\
   UNCLAMPED_FLOAT_TO_UBYTE(color->blue, (c)[2]);		\
   UNCLAMPED_FLOAT_TO_UBYTE(color->alpha, (c)[3]);		\
} while (0)

#define VERT_COPY_RGBA( v0, v1 ) v0->ui[coloroffset] = v1->ui[coloroffset]

#define VERT_SET_SPEC( v0, c )					\
do {								\
   if (havespec) {						\
      r128_color_t *spec = (r128_color_t *)&((v0)->ui[specoffset]); \
      UNCLAMPED_FLOAT_TO_UBYTE(spec->red, (c)[0]);		\
      UNCLAMPED_FLOAT_TO_UBYTE(spec->green, (c)[1]);		\
      UNCLAMPED_FLOAT_TO_UBYTE(spec->blue, (c)[2]);		\
   }								\
} while (0)
#define VERT_COPY_SPEC( v0, v1 )			\
do {							\
   if (havespec) {					\
      r128_color_t *spec0 = (r128_color_t *)&((v0)->ui[specoffset]); \
      r128_color_t *spec1 = (r128_color_t *)&((v1)->ui[specoffset]); \
      spec0->red   = spec1->red;			\
      spec0->green = spec1->green;			\
      spec0->blue  = spec1->blue; 			\
   }							\
} while (0)

/* These don't need LE32_TO_CPU() as they are used to save and restore
 * colors which are already in the correct format.
 */
#define VERT_SAVE_RGBA( idx )    color[idx] = v[idx]->ui[coloroffset]
#define VERT_RESTORE_RGBA( idx ) v[idx]->ui[coloroffset] = color[idx]
#define VERT_SAVE_SPEC( idx )    if (havespec) spec[idx] = v[idx]->ui[specoffset]
#define VERT_RESTORE_SPEC( idx ) if (havespec) v[idx]->ui[specoffset] = spec[idx]


#define LOCAL_VARS(n)						\
   r128ContextPtr rmesa = R128_CONTEXT(ctx);			\
   GLuint color[n] = { 0 };					\
   GLuint spec[n] = { 0 };					\
   GLuint coloroffset = rmesa->coloroffset;			\
   GLuint specoffset = rmesa->specoffset;			\
   GLboolean havespec = (rmesa->specoffset != 0);		\
   (void) color; (void) spec; (void) specoffset;		\
   (void) coloroffset; (void) havespec;

/***********************************************************************
 *                Helpers for rendering unfilled primitives            *
 ***********************************************************************/

#define RASTERIZE(x) if (rmesa->hw_primitive != hw_prim[x]) \
                        r128RasterPrimitive( ctx, hw_prim[x] )
#define RENDER_PRIMITIVE rmesa->render_primitive
#define IND R128_FALLBACK_BIT
#define TAG(x) x
#include "tnl_dd/t_dd_unfilled.h"
#undef IND


/***********************************************************************
 *                      Generate GL render functions                   *
 ***********************************************************************/


#define IND (0)
#define TAG(x) x
#include "tnl_dd/t_dd_tritmp.h"

#define IND (R128_OFFSET_BIT)
#define TAG(x) x##_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (R128_TWOSIDE_BIT)
#define TAG(x) x##_twoside
#include "tnl_dd/t_dd_tritmp.h"

#define IND (R128_TWOSIDE_BIT|R128_OFFSET_BIT)
#define TAG(x) x##_twoside_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (R128_UNFILLED_BIT)
#define TAG(x) x##_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (R128_OFFSET_BIT|R128_UNFILLED_BIT)
#define TAG(x) x##_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (R128_TWOSIDE_BIT|R128_UNFILLED_BIT)
#define TAG(x) x##_twoside_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (R128_TWOSIDE_BIT|R128_OFFSET_BIT|R128_UNFILLED_BIT)
#define TAG(x) x##_twoside_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (R128_FALLBACK_BIT)
#define TAG(x) x##_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (R128_OFFSET_BIT|R128_FALLBACK_BIT)
#define TAG(x) x##_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (R128_TWOSIDE_BIT|R128_FALLBACK_BIT)
#define TAG(x) x##_twoside_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (R128_TWOSIDE_BIT|R128_OFFSET_BIT|R128_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (R128_UNFILLED_BIT|R128_FALLBACK_BIT)
#define TAG(x) x##_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (R128_OFFSET_BIT|R128_UNFILLED_BIT|R128_FALLBACK_BIT)
#define TAG(x) x##_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (R128_TWOSIDE_BIT|R128_UNFILLED_BIT|R128_FALLBACK_BIT)
#define TAG(x) x##_twoside_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (R128_TWOSIDE_BIT|R128_OFFSET_BIT|R128_UNFILLED_BIT| \
	     R128_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_unfilled_fallback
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
}



/***********************************************************************
 *                    Rasterization fallback helpers                   *
 ***********************************************************************/


/* This code is hit only when a mix of accelerated and unaccelerated
 * primitives are being drawn, and only for the unaccelerated
 * primitives.
 */
static void
r128_fallback_tri( r128ContextPtr rmesa,
		     r128Vertex *v0,
		     r128Vertex *v1,
		     r128Vertex *v2 )
{
   struct gl_context *ctx = &rmesa->glCtx;
   SWvertex v[3];
   _swsetup_Translate( ctx, v0, &v[0] );
   _swsetup_Translate( ctx, v1, &v[1] );
   _swsetup_Translate( ctx, v2, &v[2] );
   _swrast_render_start( ctx );
   _swrast_Triangle( ctx, &v[0], &v[1], &v[2] );
   _swrast_render_finish( ctx );
}


static void
r128_fallback_line( r128ContextPtr rmesa,
		    r128Vertex *v0,
		    r128Vertex *v1 )
{
   struct gl_context *ctx = &rmesa->glCtx;
   SWvertex v[2];
   _swsetup_Translate( ctx, v0, &v[0] );
   _swsetup_Translate( ctx, v1, &v[1] );
   _swrast_render_start( ctx );
   _swrast_Line( ctx, &v[0], &v[1] );
   _swrast_render_finish( ctx );
}


static void
r128_fallback_point( r128ContextPtr rmesa,
		     r128Vertex *v0 )
{
   struct gl_context *ctx = &rmesa->glCtx;
   SWvertex v[1];
   _swsetup_Translate( ctx, v0, &v[0] );
   _swrast_render_start( ctx );
   _swrast_Point( ctx, &v[0] );
   _swrast_render_finish( ctx );
}



/**********************************************************************/
/*               Render unclipped begin/end objects                   */
/**********************************************************************/

#define RENDER_POINTS( start, count )		\
   for ( ; start < count ; start++)		\
      r128_point( rmesa, VERT(ELT(start)) )
#define RENDER_LINE( v0, v1 ) \
   r128_line( rmesa, VERT(v0), VERT(v1) )
#define RENDER_TRI( v0, v1, v2 )  \
   r128_triangle( rmesa, VERT(v0), VERT(v1), VERT(v2) )
#define RENDER_QUAD( v0, v1, v2, v3 ) \
   r128_quad( rmesa, VERT(v0), VERT(v1), VERT(v2), VERT(v3) )
#define INIT(x) do {					\
   r128RenderPrimitive( ctx, x );			\
} while (0)
#undef LOCAL_VARS
#define LOCAL_VARS						\
    r128ContextPtr rmesa = R128_CONTEXT(ctx);		\
    const GLuint vertsize = rmesa->vertex_size;		\
    const char *vertptr = (char *)rmesa->verts;		\
    const GLuint * const elt = TNL_CONTEXT(ctx)->vb.Elts;	\
    (void) elt;
#define RESET_STIPPLE
#define RESET_OCCLUSION
#define PRESERVE_VB_DEFS
#define ELT(x) (x)
#define TAG(x) r128_##x##_verts
#include "tnl/t_vb_rendertmp.h"
#undef ELT
#undef TAG
#define TAG(x) r128_##x##_elts
#define ELT(x) elt[x]
#include "tnl/t_vb_rendertmp.h"


/**********************************************************************/
/*        Render as indices into the vertices of the pipeline run     */
/**********************************************************************/

/* Unclipped points, also called for clipped vertex buffers */
static void r128_elt_points( struct gl_context *ctx, GLuint first,
			     GLuint last )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
   GLuint i;

   for (i = first; i < last; i++) {
      GLuint e = VB->Elts ? VB->Elts[i] : i;

      if (VB->ClipMask[e] == 0 && r128ReserveElts(rmesa, 1))
	 R128_EMIT_ELT(rmesa, e);
   }
}

static void r128_elt_line( struct gl_context *ctx, GLuint e0, GLuint e1 )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   if (r128ReserveElts(rmesa, 2)) {
      R128_EMIT_ELT(rmesa, e0);
      R128_EMIT_ELT(rmesa, e1);
   }
}

static void r128_elt_triangle( struct gl_context *ctx, GLuint e0, GLuint e1,
			       GLuint e2 )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   if (r128ReserveElts(rmesa, 3)) {
      R128_EMIT_ELT(rmesa, e0);
      R128_EMIT_ELT(rmesa, e1);
      R128_EMIT_ELT(rmesa, e2);
   }
}

/* Split like r128_quad() */
static void r128_elt_quad( struct gl_context *ctx, GLuint e0, GLuint e1,
			   GLuint e2, GLuint e3 )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   if (r128ReserveElts(rmesa, 6)) {
      R128_EMIT_ELT(rmesa, e0);
      R128_EMIT_ELT(rmesa, e1);
      R128_EMIT_ELT(rmesa, e3);
      R128_EMIT_ELT(rmesa, e1);
      R128_EMIT_ELT(rmesa, e2);
      R128_EMIT_ELT(rmesa, e3);
   }
}

#define RENDER_POINTS( start, count ) r128_elt_points( ctx, start, count )
#define RENDER_LINE( v0, v1 ) r128_elt_line( ctx, v0, v1 )
#define RENDER_TRI( v0, v1, v2 ) r128_elt_triangle( ctx, v0, v1, v2 )
#define RENDER_QUAD( v0, v1, v2, v3 ) r128_elt_quad( ctx, v0, v1, v2, v3 )
#define INIT(x) r128RenderPrimitive( ctx, x )
#undef LOCAL_VARS
#define LOCAL_VARS						\
    const GLuint * const elt = TNL_CONTEXT(ctx)->vb.Elts;	\
    (void) elt;
#define RESET_STIPPLE
#define PRESERVE_VB_DEFS
#define ELT(x) (x)
#define TAG(x) r128_##x##_idx_verts
#include "tnl/t_vb_rendertmp.h"
#undef ELT
#undef TAG
#define TAG(x) r128_##x##_idx_elts
#define ELT(x) elt[x]
#include "tnl/t_vb_rendertmp.h"

/* The templates order the vertices for the provoking vertex convention,
 * runs of indices only match the last vertex one
 */
#define R128_LAST_PV( ctx ) \
   ((ctx)->Light.ProvokingVertex == GL_LAST_VERTEX_CONVENTION_EXT)

/* Indices start..count of unclipped vertices, flushed in whole primitives
 * of unit indices
 */
static void r128_elt_run( r128ContextPtr rmesa, const GLuint *elts,
			  GLuint start, GLuint count, GLuint unit )
{
   const GLuint max = R128_MAX_INDICES / unit * unit;
   GLuint i, j, k, nr;
   uint16_t *buf;

   for (j = start; j < count; j += nr) {
      nr = MIN2(max, count - j);
      if (!r128ReserveElts(rmesa, nr))
	 return;

      buf = rmesa->elt_buf;
      k = rmesa->elt_used;
      if (elts) {
	 for (i = j; i < j + nr; i++)
	    buf[k++ ^ R128_ELT_XOR] = elts[i];
      } else {
	 for (i = j; i < j + nr; i++)
	    buf[k++ ^ R128_ELT_XOR] = i;
      }
      rmesa->elt_used = k;
   }
}

static void r128_elt_list( struct gl_context *ctx, const GLuint *elts,
			   GLuint start, GLuint count, GLenum prim,
			   GLuint unit )
{
   r128RenderPrimitive( ctx, prim );
   r128_elt_run( R128_CONTEXT(ctx), elts, start,
		 count - (count - start) % unit, unit );
}

#define R128_ELT_LIST( name, prim, unit )				\
static void r128_list_##name##_verts( struct gl_context *ctx,		\
				      GLuint start, GLuint count,	\
				      GLuint flags )			\
{									\
   if (R128_LAST_PV(ctx))						\
      r128_elt_list( ctx, NULL, start, count, prim, unit );		\
   else									\
      r128_render_##name##_idx_verts( ctx, start, count, flags );	\
}									\
static void r128_list_##name##_elts( struct gl_context *ctx,		\
				     GLuint start, GLuint count,	\
				     GLuint flags )			\
{									\
   if (R128_LAST_PV(ctx))						\
      r128_elt_list( ctx, TNL_CONTEXT(ctx)->vb.Elts, start, count,	\
		     prim, unit );					\
   else									\
      r128_render_##name##_idx_elts( ctx, start, count, flags );	\
}

R128_ELT_LIST( points, GL_POINTS, 1 )
R128_ELT_LIST( lines, GL_LINES, 2 )
R128_ELT_LIST( triangles, GL_TRIANGLES, 3 )


/**********************************************************************/
/*                 Hardware strips, fans and line strips              */
/**********************************************************************/

/* Draw vertices start + skip..count of unclipped vertices, as indices or
 * vertices, as one hardware strip; a fan repeats start first, close
 * appends start for line loops.  Longer strips continue in further packets
 * overlapping by the vertices the next primitive needs.
 */
static void r128_native_prim( struct gl_context *ctx, const GLuint *elts,
			      GLuint start, GLuint count, GLuint hwprim,
			      GLuint skip, GLboolean close )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   const GLboolean fan = hwprim == R128_CCE_VC_CNTL_PRIM_TYPE_TRI_FAN;
   const GLuint keep = hwprim == R128_CCE_VC_CNTL_PRIM_TYPE_TRI_STRIP ? 2 : 1;
   const GLuint vertsize = rmesa->vertex_size;
   const char *vertptr = rmesa->verts;
   GLuint max, i, j, n, nr;
   GLboolean last;

   /* Even, so continued triangle strips keep their winding */
   if (rmesa->elts_mode)
      max = R128_MAX_INDICES - 2;
   else
      max = (rmesa->vert_total / (vertsize * 4) - 2) & ~1;

   r128RasterPrimitive( ctx, hwprim );

   for (j = start + skip; ; j += nr - keep) {
      nr = MIN2(max, count - j);
      last = j + nr == count;
      n = fan + nr + (last && close);

      if (rmesa->elts_mode) {
	 if (!r128ReserveElts(rmesa, n))
	    return;
	 if (fan)
	    R128_EMIT_ELT(rmesa, elts ? elts[start] : start);
	 for (i = j; i < j + nr; i++)
	    R128_EMIT_ELT(rmesa, elts ? elts[i] : i);
	 if (last && close)
	    R128_EMIT_ELT(rmesa, elts ? elts[start] : start);
      } else {
	 GLuint *vb = r128AllocDmaLow( rmesa, n, vertsize * 4 );
	 GLuint k;

	 if (fan)
	    COPY_DWORDS( k, vb, vertsize, VERT(elts ? elts[start] : start) );
	 for (i = j; i < j + nr; i++)
	    COPY_DWORDS( k, vb, vertsize, VERT(elts ? elts[i] : i) );
	 if (last && close)
	    COPY_DWORDS( k, vb, vertsize, VERT(elts ? elts[start] : start) );
      }

      /* A packet holds one strip */
      r128FlushVertices( rmesa );
      if (last)
	 break;
   }
}

#define R128_SMOOTH( ctx ) ((ctx)->Light.ShadeModel == GL_SMOOTH)

/* The hardware takes the colour of flat shaded primitives from their last
 * vertex (R128_FLAT_SHADE_VERTEX_OGL), strips and fans follow the GL last
 * vertex convention, quad strips and polygons do not
 */
static void r128_line_strip_native( struct gl_context *ctx,
				    const GLuint *elts, GLuint start,
				    GLuint count, GLuint flags )
{
   r128RenderPrimitive( ctx, GL_LINE_STRIP );
   if (start + 1 < count)
      r128_native_prim( ctx, elts, start, count,
			R128_CCE_VC_CNTL_PRIM_TYPE_POLY_LINE, 0, GL_FALSE );
}

static void r128_line_loop_native( struct gl_context *ctx,
				   const GLuint *elts, GLuint start,
				   GLuint count, GLuint flags )
{
   const GLuint skip = (flags & PRIM_BEGIN) ? 0 : 1;
   const GLboolean close = (flags & PRIM_END) != 0;

   r128RenderPrimitive( ctx, GL_LINE_LOOP );
   if (start + 1 < count && count - start - skip + close >= 2)
      r128_native_prim( ctx, elts, start, count,
			R128_CCE_VC_CNTL_PRIM_TYPE_POLY_LINE, skip, close );
}

static void r128_tri_strip_native( struct gl_context *ctx,
				   const GLuint *elts, GLuint start,
				   GLuint count, GLuint flags )
{
   r128RenderPrimitive( ctx, GL_TRIANGLE_STRIP );
   if (start + 2 < count)
      r128_native_prim( ctx, elts, start, count,
			R128_CCE_VC_CNTL_PRIM_TYPE_TRI_STRIP, 0, GL_FALSE );
}

static void r128_tri_fan_native( struct gl_context *ctx,
				 const GLuint *elts, GLuint start,
				 GLuint count, GLuint flags )
{
   r128RenderPrimitive( ctx, GL_TRIANGLE_FAN );
   if (start + 2 < count)
      r128_native_prim( ctx, elts, start, count,
			R128_CCE_VC_CNTL_PRIM_TYPE_TRI_FAN, 1, GL_FALSE );
}

/* Smooth only, the same triangles in the same winding */
static void r128_quad_strip_native( struct gl_context *ctx,
				    const GLuint *elts, GLuint start,
				    GLuint count, GLuint flags )
{
   r128RenderPrimitive( ctx, GL_QUAD_STRIP );
   count -= (count - start) & 1;
   if (start + 3 < count)
      r128_native_prim( ctx, elts, start, count,
			R128_CCE_VC_CNTL_PRIM_TYPE_TRI_STRIP, 0, GL_FALSE );
}

static void r128_poly_native( struct gl_context *ctx,
			      const GLuint *elts, GLuint start,
			      GLuint count, GLuint flags )
{
   r128RenderPrimitive( ctx, GL_POLYGON );
   if (start + 2 < count)
      r128_native_prim( ctx, elts, start, count,
			R128_CCE_VC_CNTL_PRIM_TYPE_TRI_FAN, 1, GL_FALSE );
}

/* Native when the hardware matches the GL rules, else the templates */
#define R128_NATIVE( name, test )					\
static void r128_native_##name##_verts( struct gl_context *ctx,	\
					GLuint start, GLuint count,	\
					GLuint flags )			\
{									\
   if (test)								\
      r128_##name##_native( ctx, NULL, start, count, flags );		\
   else if (R128_CONTEXT(ctx)->elts_mode)				\
      r128_render_##name##_idx_verts( ctx, start, count, flags );	\
   else									\
      r128_render_##name##_verts( ctx, start, count, flags );		\
}									\
static void r128_native_##name##_elts( struct gl_context *ctx,		\
				       GLuint start, GLuint count,	\
				       GLuint flags )			\
{									\
   const GLuint *elts = TNL_CONTEXT(ctx)->vb.Elts;			\
									\
   if (test)								\
      r128_##name##_native( ctx, elts, start, count, flags );		\
   else if (R128_CONTEXT(ctx)->elts_mode)				\
      r128_render_##name##_idx_elts( ctx, start, count, flags );	\
   else									\
      r128_render_##name##_elts( ctx, start, count, flags );		\
}

R128_NATIVE( line_strip, R128_LAST_PV(ctx) )
R128_NATIVE( line_loop, R128_LAST_PV(ctx) )
R128_NATIVE( tri_strip, R128_LAST_PV(ctx) || R128_SMOOTH(ctx) )
R128_NATIVE( tri_fan, R128_LAST_PV(ctx) || R128_SMOOTH(ctx) )
R128_NATIVE( quad_strip, R128_SMOOTH(ctx) )
R128_NATIVE( poly, R128_SMOOTH(ctx) )

static void r128_init_idx_tabs( void )
{
   static const struct {
      GLenum mode;
      tnl_render_func verts, elts;
   } native[] = {
      { GL_LINE_LOOP, r128_native_line_loop_verts, r128_native_line_loop_elts },
      { GL_LINE_STRIP, r128_native_line_strip_verts, r128_native_line_strip_elts },
      { GL_TRIANGLE_STRIP, r128_native_tri_strip_verts, r128_native_tri_strip_elts },
      { GL_TRIANGLE_FAN, r128_native_tri_fan_verts, r128_native_tri_fan_elts },
      { GL_QUAD_STRIP, r128_native_quad_strip_verts, r128_native_quad_strip_elts },
      { GL_POLYGON, r128_native_poly_verts, r128_native_poly_elts },
   };
   GLuint i;

   r128_render_tab_idx_verts[GL_POINTS] = r128_list_points_verts;
   r128_render_tab_idx_verts[GL_LINES] = r128_list_lines_verts;
   r128_render_tab_idx_verts[GL_TRIANGLES] = r128_list_triangles_verts;
   r128_render_tab_idx_elts[GL_POINTS] = r128_list_points_elts;
   r128_render_tab_idx_elts[GL_LINES] = r128_list_lines_elts;
   r128_render_tab_idx_elts[GL_TRIANGLES] = r128_list_triangles_elts;

   /* Unclipped vertex buffers, as vertices or indices */
   for (i = 0; i < ARRAY_SIZE(native); i++) {
      r128_render_tab_verts[native[i].mode] = native[i].verts;
      r128_render_tab_elts[native[i].mode] = native[i].elts;
      r128_render_tab_idx_verts[native[i].mode] = native[i].verts;
      r128_render_tab_idx_elts[native[i].mode] = native[i].elts;
   }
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
#define ANY_FALLBACK_FLAGS (POINT_FALLBACK|LINE_FALLBACK|TRI_FALLBACK)
#define ANY_RASTER_FLAGS (DD_TRI_LIGHT_TWOSIDE|DD_TRI_OFFSET|DD_TRI_UNFILLED)
#define _R128_NEW_RENDER_STATE (_NEW_LINE |			\
				_NEW_POINT |			\
				_NEW_POLYGON |			\
				_NEW_LIGHT |			\
				_NEW_PROGRAM |			\
				_NEW_POLYGONSTIPPLE)

void r128ChooseRenderState(struct gl_context *ctx)
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   GLuint flags =
      ((ctx->Light.ShadeModel == GL_FLAT) ? DD_FLATSHADE : 0) |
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
   GLuint index = 0;

   if (flags & (ANY_RASTER_FLAGS|ANY_FALLBACK_FLAGS)) {
      rmesa->draw_point = r128_point;
      rmesa->draw_line = r128_line;
      rmesa->draw_tri = r128_triangle;

      if (flags & ANY_RASTER_FLAGS) {
	 if (flags & DD_TRI_LIGHT_TWOSIDE) index |= R128_TWOSIDE_BIT;
	 if (flags & DD_TRI_OFFSET)        index |= R128_OFFSET_BIT;
	 if (flags & DD_TRI_UNFILLED)      index |= R128_UNFILLED_BIT;
      }

      /* Hook in fallbacks for specific primitives.
       */
      if (flags & (POINT_FALLBACK|LINE_FALLBACK|TRI_FALLBACK)) {
	 if (flags & POINT_FALLBACK) rmesa->draw_point = r128_fallback_point;
	 if (flags & LINE_FALLBACK)  rmesa->draw_line = r128_fallback_line;
	 if (flags & TRI_FALLBACK)   rmesa->draw_tri = r128_fallback_tri;
	 index |= R128_FALLBACK_BIT;
      }
   }

   if (index != rmesa->RenderIndex) {
      TNLcontext *tnl = TNL_CONTEXT(ctx);
      tnl->Driver.Render.Points = rast_tab[index].points;
      tnl->Driver.Render.Line = rast_tab[index].line;
      tnl->Driver.Render.ClippedLine = rast_tab[index].line;
      tnl->Driver.Render.Triangle = rast_tab[index].triangle;
      tnl->Driver.Render.Quad = rast_tab[index].quad;

      if (index == 0) {
	 tnl->Driver.Render.PrimTabVerts = r128_render_tab_verts;
	 tnl->Driver.Render.PrimTabElts = r128_render_tab_elts;
	 tnl->Driver.Render.ClippedPolygon = r128_fast_clipped_poly;
      } else {
	 tnl->Driver.Render.PrimTabVerts = _tnl_render_tab_verts;
	 tnl->Driver.Render.PrimTabElts = _tnl_render_tab_elts;
	 tnl->Driver.Render.ClippedPolygon = _tnl_RenderClippedPolygon;
	 tnl->Driver.Render.ClippedLine = _tnl_RenderClippedLine;
      }

      rmesa->RenderIndex = index;
   }
}

/**********************************************************************/
/*                 Validate state at pipeline start                   */
/**********************************************************************/

static void r128RunPipeline( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   r128PrepareRender( rmesa );
   r128DDValidateState( ctx );

   if (!rmesa->Fallback && rmesa->NewGLState) {
      if (rmesa->NewGLState & _R128_NEW_RENDER_STATE)
	 r128ChooseRenderState( ctx );

      rmesa->NewGLState = 0;
   }

   _tnl_run_pipeline( ctx );
}

/**********************************************************************/
/*                 High level hooks for t_vb_render.c                 */
/**********************************************************************/

/* This is called when Mesa switches between rendering triangle
 * primitives (such as GL_POLYGON, GL_QUADS, GL_TRIANGLE_STRIP, etc),
 * and lines, points and bitmaps.
 *
 * As the r128 uses triangles to render lines and points, it is
 * necessary to turn off hardware culling when rendering these
 * primitives.
 */

static void r128RasterPrimitive( struct gl_context *ctx, GLuint hwprim )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   GLuint gmc = rmesa->setup.dp_gui_master_cntl_c & ~R128_GMC_BRUSH_NONE;

   if ( ctx->Polygon.StippleFlag &&
	hwprim >= R128_CCE_VC_CNTL_PRIM_TYPE_TRI_LIST &&
	hwprim <= R128_CCE_VC_CNTL_PRIM_TYPE_TRI_STRIP ) {
      gmc |= R128_GMC_BRUSH_32x32_MONO_FG_LA;
   }
   else {
      gmc |= R128_GMC_BRUSH_SOLID_COLOR;
   }

   /* Vertex packets hold one primitive type */
   if (rmesa->hw_primitive != hwprim ||
       rmesa->setup.dp_gui_master_cntl_c != gmc) {
      FLUSH_BATCH( rmesa );
      rmesa->hw_primitive = hwprim;
   }

   if (rmesa->setup.dp_gui_master_cntl_c != gmc) {
      rmesa->setup.dp_gui_master_cntl_c = gmc;
      rmesa->dirty |= R128_UPLOAD_CONTEXT;
   }
}

static void r128SetupAntialias( struct gl_context *ctx, GLenum prim )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   GLuint currAA, wantAA;
   
   currAA = (rmesa->setup.pm4_vc_fpu_setup & R128_EDGE_ANTIALIAS) != 0;
   if( prim >= GL_TRIANGLES )
      wantAA = ctx->Polygon.SmoothFlag;
   else if( prim >= GL_LINES )
      wantAA = ctx->Line.SmoothFlag;
   else
      wantAA = 0;
      
   if( wantAA != currAA )
   {
     FLUSH_BATCH( rmesa );
     rmesa->setup.pm4_vc_fpu_setup ^= R128_EDGE_ANTIALIAS;
     rmesa->dirty |= R128_UPLOAD_SETUP;
   }
}

static void r128RenderPrimitive( struct gl_context *ctx, GLenum prim )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   GLuint hw = hw_prim[prim];
   rmesa->render_primitive = prim;

   r128SetupAntialias( ctx, prim );
   
   if (prim >= GL_TRIANGLES && (ctx->Polygon.FrontMode != GL_FILL ||
				ctx->Polygon.BackMode != GL_FILL))
      return;
   r128RasterPrimitive( ctx, hw );
}

/* Attribute sizes in bytes */
#define EMIT_ATTR( ATTR, STYLE, VF, SIZE )				\
do {									\
   rmesa->vertex_attrs[rmesa->vertex_attr_count].attrib = (ATTR);	\
   rmesa->vertex_attrs[rmesa->vertex_attr_count].format = (STYLE);	\
   rmesa->vertex_attr_count++;						\
   vc_frmt |= (VF);							\
   offset += (SIZE);							\
} while (0)

#define EMIT_PAD( SIZE )						\
do {									\
   rmesa->vertex_attrs[rmesa->vertex_attr_count].attrib = 0;		\
   rmesa->vertex_attrs[rmesa->vertex_attr_count].format = EMIT_PAD;	\
   rmesa->vertex_attrs[rmesa->vertex_attr_count].offset = (SIZE);	\
   rmesa->vertex_attr_count++;						\
   offset += (SIZE);							\
} while (0)

/* ================================================================
 * Projective texture coordinates: with s' = s/q, t' = t/q and the vertex
 * 1/w' = q/w the hardware interpolates s'/w' / (1/w') = s/q perspective
 * correctly.  Both units share 1/w, so all of them need the same q.
 */

static inline const GLfloat *r128AttribElt( const GLvector4f *v, GLuint i )
{
   return (const GLfloat *) ((const GLubyte *) v->data + i * v->stride);
}

/* Scale the texture coordinates of vertex e, 1/w by 1/f */
static void r128ScaleVertexST( r128ContextPtr rmesa, GLuint e, GLfloat f )
{
   GLfloat *v = (GLfloat *) (rmesa->verts + e * rmesa->vertex_size * 4);
   GLuint k;

   for ( k = 0 ; k < 2 ; k++ ) {
      if ( rmesa->ptex_st[k] ) {
	 v[rmesa->ptex_st[k]] *= f;
	 v[rmesa->ptex_st[k] + 1] *= f;
      }
   }
}

static void r128FoldQ( r128ContextPtr rmesa, GLuint e, GLfloat q )
{
   GLfloat *v = (GLfloat *) (rmesa->verts + e * rmesa->vertex_size * 4);

   v[3] *= q;
   r128ScaleVertexST( rmesa, e, 1.0F / q );
}

/**
 * Decide on folding q of the hardware unit coordinates attr[] into 1/w.
 * \return GL_FALSE if the coordinates need the software rasterizer
 */
static GLboolean r128SetupProjTex( struct gl_context *ctx,
				   const GLuint *attr, GLuint nr )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
   const GLvector4f *v[2] = { NULL, NULL };
   GLboolean proj = GL_FALSE;
   GLuint i, k;

   rmesa->ptex = GL_FALSE;
   for ( k = 0 ; k < nr ; k++ ) {
      if ( VB->AttribPtr[attr[k]]->size == 4 ) {
	 v[k] = VB->AttribPtr[attr[k]];
	 rmesa->ptex_attr = attr[k];
      }
   }
   if ( !v[0] && !v[1] )
      return GL_TRUE;

   for ( i = 0 ; i < VB->Count ; i++ ) {
      const GLfloat q0 = v[0] ? r128AttribElt( v[0], i )[3] : 1.0F;
      const GLfloat q1 = v[1] ? r128AttribElt( v[1], i )[3] : 1.0F;

      if ( (nr == 2 && q0 != q1) || q0 == 0.0F || q1 == 0.0F )
	 return GL_FALSE;
      if ( q0 != 1.0F || q1 != 1.0F )
	 proj = GL_TRUE;
   }
   if ( !proj )
      return GL_TRUE;

   if ( !rmesa->ptex_q ) {
      rmesa->ptex_q = malloc( VB->Size * sizeof(GLfloat) );
      if ( !rmesa->ptex_q )
	 return GL_FALSE;
   }
   rmesa->ptex = GL_TRUE;
   return GL_TRUE;
}

/**
 * The texture unit samples 1/64 texel too low at positive coordinates and
 * exactly at negative ones (probed).  Repeating coordinates of the vertex
 * buffer are moved below zero by a whole (for mirrored: even) number of
 * texture sizes, clamped ones get the offset of the base level added.
 */
static void r128SetupTexShift( struct gl_context *ctx, const GLuint *attr,
			       GLuint nr )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
   GLuint i, j, k;

   for ( k = 0 ; k < nr ; k++ ) {
      const GLvector4f *v = VB->AttribPtr[attr[k]];

      for ( j = 0 ; j < 2 ; j++ ) {
	 GLfloat max = 0.0F, shift;

	 if ( !rmesa->st_wrap[k][j] ) {
	    rmesa->st_add[k][j] = rmesa->st_bias[k][j];
	    continue;
	 }
	 if ( j < v->size ) {
	    for ( i = 0 ; i < VB->Count ; i++ ) {
	       const GLfloat *c = r128AttribElt( v, i );
	       const GLfloat st = rmesa->ptex && v->size == 4 ?
				  c[j] / c[3] : c[j];

	       if ( i == 0 || st > max )
		  max = st;
	    }
	 }
	 shift = -(floorf( max ) + 1.0F);
	 if ( rmesa->st_wrap[k][j] == 2 && fmodf( shift, 2.0F ) )
	    shift -= 1.0F;
	 rmesa->st_add[k][j] = shift;
      }
   }
}

static void r128BuildVertices( struct gl_context *ctx, GLuint start,
			       GLuint end, GLuint newinputs )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   GLuint i, k;

   _tnl_build_vertices( ctx, start, end, newinputs );

   if ( rmesa->ptex ) {
      const GLvector4f *v = TNL_CONTEXT(ctx)->vb.AttribPtr[rmesa->ptex_attr];

      for ( i = start ; i < end ; i++ ) {
	 rmesa->ptex_q[i] = r128AttribElt( v, i )[3];
	 r128FoldQ( rmesa, i, rmesa->ptex_q[i] );
      }
   }

   /* Interpolation and the folded q keep a constant offset */
   for ( k = 0 ; k < 2 ; k++ ) {
      const GLuint st = rmesa->ptex_st[k];
      GLfloat *v;

      if ( !st )
	 continue;
      for ( i = start ; i < end ; i++ ) {
	 v = (GLfloat *) (rmesa->verts + i * rmesa->vertex_size * 4);
	 v[st] += rmesa->st_add[k][0];
	 v[st + 1] += rmesa->st_add[k][1];
      }
   }
}

/* Clipping interpolates s, t and q linearly in clip space */
static void r128Interp( struct gl_context *ctx, GLfloat t, GLuint edst,
			GLuint eout, GLuint ein, GLboolean force_boundary )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   const GLuint e[2] = { eout, ein };
   GLfloat st[2][2][2], q;
   GLuint j, k;

   if ( !rmesa->ptex ) {
      _tnl_interp( ctx, t, edst, eout, ein, force_boundary );
      return;
   }

   for ( j = 0 ; j < 2 ; j++ ) {
      const GLfloat *v = (const GLfloat *)
	 (rmesa->verts + e[j] * rmesa->vertex_size * 4);

      for ( k = 0 ; k < 2 ; k++ ) {
	 if ( rmesa->ptex_st[k] ) {
	    st[j][k][0] = v[rmesa->ptex_st[k]];
	    st[j][k][1] = v[rmesa->ptex_st[k] + 1];
	 }
      }
      r128ScaleVertexST( rmesa, e[j], rmesa->ptex_q[e[j]] );
   }

   _tnl_interp( ctx, t, edst, eout, ein, force_boundary );

   for ( j = 0 ; j < 2 ; j++ ) {
      GLfloat *v = (GLfloat *) (rmesa->verts + e[j] * rmesa->vertex_size * 4);

      for ( k = 0 ; k < 2 ; k++ ) {
	 if ( rmesa->ptex_st[k] ) {
	    v[rmesa->ptex_st[k]] = st[j][k][0];
	    v[rmesa->ptex_st[k] + 1] = st[j][k][1];
	 }
      }
   }

   q = LINTERP( t, rmesa->ptex_q[eout], rmesa->ptex_q[ein] );
   rmesa->ptex_q[edst] = q;
   r128FoldQ( rmesa, edst, q );
}

static void r128RenderStart( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct vertex_buffer *VB = &tnl->vb;
   GLbitfield64 index_bitset = tnl->render_inputs_bitset;
   GLuint vc_frmt = 0;
   GLuint tex_attr[2], nr_tex = 0;
   GLuint offset = 0;
   GLuint i;

   /* Table fog needs no fog factor in the vertices */
   if (rmesa->table_fog)
      index_bitset &= ~BITFIELD64_BIT(_TNL_ATTRIB_FOG);

   /* Important: */
   VB->AttribPtr[VERT_ATTRIB_POS] = VB->NdcPtr;
   rmesa->vertex_attr_count = 0;
   rmesa->specoffset = 0;

   /* EMIT_ATTR's must be in order as they tell t_vertex.c how to
    * build up a hardware vertex.
    */
   if (index_bitset & BITFIELD64_RANGE(_TNL_ATTRIB_TEX0, _TNL_NUM_TEX))
      EMIT_ATTR( _TNL_ATTRIB_POS, EMIT_4F_VIEWPORT, R128_CCE_VC_FRMT_RHW, 16 );
   else
      EMIT_ATTR( _TNL_ATTRIB_POS, EMIT_3F_VIEWPORT, 0, 12 );

   /* Vertex dwords are host endian, the kernel stores them little-endian:
    * colors are BGRA in a little-endian dword
    */
   rmesa->coloroffset = offset / 4;
#if UTIL_ARCH_LITTLE_ENDIAN
   EMIT_ATTR( _TNL_ATTRIB_COLOR0, EMIT_4UB_4F_BGRA,
      R128_CCE_VC_FRMT_DIFFUSE_ARGB, 4 );
#else
   EMIT_ATTR( _TNL_ATTRIB_COLOR0, EMIT_4UB_4F_ARGB,
      R128_CCE_VC_FRMT_DIFFUSE_ARGB, 4 );
#endif

   /* The specular color shares its dword with the fog factor in alpha */
   if (index_bitset & (BITFIELD64_BIT(_TNL_ATTRIB_COLOR1) |
		       BITFIELD64_BIT(_TNL_ATTRIB_FOG))) {
      if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_COLOR1))
	 rmesa->specoffset = offset / 4;
#if UTIL_ARCH_LITTLE_ENDIAN
      if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_COLOR1))
	 EMIT_ATTR( _TNL_ATTRIB_COLOR1, EMIT_3UB_3F_BGR,
		    R128_CCE_VC_FRMT_SPEC_FRGB, 3 );
      else
	 EMIT_PAD( 3 );

      if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_FOG))
	 EMIT_ATTR( _TNL_ATTRIB_FOG, EMIT_1UB_1F, R128_CCE_VC_FRMT_SPEC_FRGB,
		    1 );
      else
	 EMIT_PAD( 1 );
#else
      if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_FOG))
	 EMIT_ATTR( _TNL_ATTRIB_FOG, EMIT_1UB_1F, R128_CCE_VC_FRMT_SPEC_FRGB,
		    1 );
      else
	 EMIT_PAD( 1 );

      if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_COLOR1))
	 EMIT_ATTR( _TNL_ATTRIB_COLOR1, EMIT_3UB_3F_RGB,
		    R128_CCE_VC_FRMT_SPEC_FRGB, 3 );
      else
	 EMIT_PAD( 3 );
#endif
   }

   /* Texture coordinates in hardware unit order, see tmu_source */
   for (i = 0; i < 2; i++) {
      const GLuint attr = _TNL_ATTRIB_TEX(rmesa->tmu_source[i]);

      rmesa->ptex_st[i] = 0;
      if (!(index_bitset & BITFIELD64_BIT(attr)))
	 continue;
      rmesa->ptex_st[i] = offset / 4;
      tex_attr[nr_tex++] = attr;
      EMIT_ATTR( attr, EMIT_2F,
		 i ? R128_CCE_VC_FRMT_S2_T2 : R128_CCE_VC_FRMT_S_T, 8 );
   }

   FALLBACK( rmesa, R128_FALLBACK_PROJTEX,
	     !r128SetupProjTex( ctx, tex_attr, nr_tex ) );
   r128SetupTexShift( ctx, tex_attr, nr_tex );

   /* Only need to change the vertex emit code if there has been a
    * statechange to a TNL index.
    */
   if (index_bitset != rmesa->tnl_state_bitset ||
       vc_frmt != rmesa->vertex_format) {
      FLUSH_BATCH( rmesa );
      rmesa->dirty |= R128_UPLOAD_CONTEXT;

      rmesa->vertex_size =
	 _tnl_install_attrs( ctx,
			     rmesa->vertex_attrs,
			     rmesa->vertex_attr_count,
			     rmesa->hw_viewport, 0 );
      rmesa->vertex_size >>= 2;

      rmesa->vertex_format = vc_frmt;
      rmesa->tnl_state_bitset = index_bitset;
   }

   r128ChooseEltMode( ctx );
}

/* Without raster fallbacks the primitives become indices into the vertices
 * of the pipeline run, clipped primitives are still sent as vertices
 */
static void r128ChooseEltMode( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   const GLuint count = tnl->vb.Count;

   rmesa->elts_mode = GL_FALSE;
   rmesa->vb_count = count;
   rmesa->vb_sent = GL_FALSE;
   rmesa->vb_bo = NULL;
   if (rmesa->Fallback || rmesa->RenderIndex != 0)
      return;

   /* Copied by the kernel or stored in a vertex buffer object */
   rmesa->elts_mode = rmesa->r128Screen->indexed &&
		      !(R128_DEBUG & DEBUG_NO_ELTS) &&
		      count && count <= 0xffff &&
		      (count * rmesa->vertex_size * 4 <=
		       rmesa->r128Screen->vertex_max ||
		       count * rmesa->vertex_size * 4 <= rmesa->vbo_size);

   if (rmesa->elts_mode) {
      tnl->Driver.Render.PrimTabVerts = r128_render_tab_idx_verts;
      tnl->Driver.Render.PrimTabElts = r128_render_tab_idx_elts;
      tnl->Driver.Render.Points = r128_elt_points;
      tnl->Driver.Render.Line = r128_elt_line;
      tnl->Driver.Render.Triangle = r128_elt_triangle;
      tnl->Driver.Render.Quad = r128_elt_quad;
   } else {
      tnl->Driver.Render.PrimTabVerts = r128_render_tab_verts;
      tnl->Driver.Render.PrimTabElts = r128_render_tab_elts;
      tnl->Driver.Render.Points = rast_tab[0].points;
      tnl->Driver.Render.Line = rast_tab[0].line;
      tnl->Driver.Render.Triangle = rast_tab[0].triangle;
      tnl->Driver.Render.Quad = rast_tab[0].quad;
   }
}

static void r128RenderFinish( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   /* The vertices of the run are not kept */
   if (rmesa->elt_used)
      r128FlushVertices( rmesa );
   rmesa->elts_mode = GL_FALSE;

   if (rmesa->RenderIndex & R128_FALLBACK_BIT)
      _swrast_flush( ctx );
}


/**********************************************************************/
/*           Transition to/from hardware rasterization.               */
/**********************************************************************/

static const char * const fallbackStrings[] = {
   "Texture mode",
   "glDrawBuffer(GL_FRONT_AND_BACK)",
   "glReadBuffer",
   "glEnable(GL_STENCIL) without hw stencil buffer",
   "glRenderMode(selection or feedback)",
   "glLogicOp (mode != GL_COPY)",
   "GL_SEPARATE_SPECULAR_COLOR",
   "glBlendEquation(mode != ADD)",
   "glBlendFunc",
   "Projective texture",
   "Rasterization disable",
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

void r128Fallback( struct gl_context *ctx, GLuint bit, GLboolean mode )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   GLuint oldfallback = rmesa->Fallback;

   if (mode) {
      rmesa->Fallback |= bit;
      if (oldfallback == 0) {
	 FLUSH_BATCH( rmesa );
	 _swsetup_Wakeup( ctx );
	 rmesa->RenderIndex = ~0;
	 if ( R128_DEBUG & DEBUG_VERBOSE_FALL ) {
	     fprintf(stderr, "R128 begin rasterization fallback: 0x%x %s\n",
		     bit, getFallbackString(bit));
	 }
      }
   }
   else {
      rmesa->Fallback &= ~bit;
      if (oldfallback == bit) {
	 _swrast_flush( ctx );
	 tnl->Driver.Render.Start = r128RenderStart;
	 tnl->Driver.Render.PrimitiveNotify = r128RenderPrimitive;
	 tnl->Driver.Render.Finish = r128RenderFinish;

	 tnl->Driver.Render.BuildVertices = r128BuildVertices;
	 tnl->Driver.Render.CopyPV = _tnl_copy_pv;
	 tnl->Driver.Render.Interp = r128Interp;

	 _tnl_invalidate_vertex_state( ctx, ~0 );
	 _tnl_invalidate_vertices( ctx, ~0 );
	 _tnl_install_attrs( ctx, 
			     rmesa->vertex_attrs, 
			     rmesa->vertex_attr_count,
			     rmesa->hw_viewport, 0 ); 

	 rmesa->tnl_state_bitset = ~0;
	 rmesa->NewGLState |= _R128_NEW_RENDER_STATE;
	 if ( R128_DEBUG & DEBUG_VERBOSE_FALL ) {
	     fprintf(stderr, "R128 end rasterization fallback: 0x%x %s\n",
		     bit, getFallbackString(bit));
	 }
      }
   }
}


/**********************************************************************/
/*                            Initialization.                         */
/**********************************************************************/

void r128InitTriFuncs( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   static int firsttime = 1;

   if (firsttime) {
      init_rast_tab();
      r128_init_idx_tabs();
      firsttime = 0;
   }

   tnl->Driver.RunPipeline = r128RunPipeline;
   tnl->Driver.Render.Start = r128RenderStart;
   tnl->Driver.Render.Finish = r128RenderFinish;
   tnl->Driver.Render.PrimitiveNotify = r128RenderPrimitive;
   tnl->Driver.Render.ResetLineStipple = _swrast_ResetLineStipple;
   tnl->Driver.Render.BuildVertices = r128BuildVertices;
   tnl->Driver.Render.CopyPV = _tnl_copy_pv;
   tnl->Driver.Render.Interp = r128Interp;

   _tnl_init_vertices( ctx, ctx->Const.MaxArrayLockSize + 12, 
		       (6 + 2 * ctx->Const.MaxTextureUnits) * sizeof(GLfloat) );
   rmesa->verts = (char *)tnl->clipspace.vertex_buf;
   rmesa->tnl_state_bitset = ~0;
   rmesa->RenderIndex = ~0;

   rmesa->NewGLState |= _R128_NEW_RENDER_STATE;
}
