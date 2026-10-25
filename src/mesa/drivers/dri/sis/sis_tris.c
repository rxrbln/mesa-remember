/**************************************************************************

Copyright 2000 Silicon Integrated Systems Corp, Inc., HsinChu, Taiwan.
Copyright 2003 Eric Anholt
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
ERIC ANHOLT OR SILICON INTEGRATED SYSTEMS CORP BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Sung-Ching Lin <sclin@sis.com.tw>
 *   Eric Anholt <anholt@FreeBSD.org>
 */

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/colormac.h"
#include "main/macros.h"
#include "main/state.h"
#include "util/u_endian.h"

#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"
#include "tnl/t_vertex.h"

#include "sis_context.h"
#include "sis_ioctl.h"
#include "sis_tris.h"
#include "sis_state.h"
#include "sis_span.h"
#include "sis_tex.h"

static const GLuint hw_prim[GL_POLYGON+1] = {
   SIS_PRIM_POINTS,		/* GL_POINTS */
   SIS_PRIM_LINES,		/* GL_LINES */
   SIS_PRIM_LINES,		/* GL_LINE_LOOP */
   SIS_PRIM_LINES,		/* GL_LINE_STRIP */
   SIS_PRIM_TRIANGLES,		/* GL_TRIANGLES */
   SIS_PRIM_TRIANGLES,		/* GL_TRIANGLE_STRIP */
   SIS_PRIM_TRIANGLES,		/* GL_TRIANGLE_FAN */
   SIS_PRIM_TRIANGLES,		/* GL_QUADS */
   SIS_PRIM_TRIANGLES,		/* GL_QUAD_STRIP */
   SIS_PRIM_TRIANGLES		/* GL_POLYGON */
};

static void sisRasterPrimitive( struct gl_context *ctx, GLuint hwprim );
static void sisRenderPrimitive( struct gl_context *ctx, GLenum prim );

/***********************************************************************
 *                    Emit primitives as inline vertices               *
 ***********************************************************************/

#define HAVE_QUADS 0
#define HAVE_LINES 1
#define HAVE_POINTS 1
#define CTX_ARG sisContextPtr smesa
#define GET_VERTEX_DWORDS() smesa->vertex_size
#define ALLOC_VERTS( n, size ) sisAllocDmaLow( smesa, n * size * sizeof(int) )
#undef LOCAL_VARS
#define LOCAL_VARS						\
   sisContextPtr smesa = SIS_CONTEXT(ctx);			\
   const char *vertptr = (const char *)smesa->verts;
#define VERT(x) (sisVertex *)(vertptr + (x * vertsize * sizeof(int)))
#define VERTEX sisVertex
#undef TAG
#define TAG(x) sis_##x
#include "tnl_dd/t_dd_triemit.h"
#undef TAG
#undef LOCAL_VARS

/***********************************************************************
 *     SiS 6326: sorted primitives, each after its direction dword     *
 ***********************************************************************/

/* A flat primitive takes the colors of its provoking (last) vertex, the
 * fog factor in the specular alpha stays per vertex
 */
static inline GLuint *
sis6326_copy_vertex( const sisContextPtr smesa, GLuint *vb,
		     const sisVertex *v, const sisVertex *pv )
{
   memcpy( vb, v, smesa->vertex_size * 4 );
   if (pv) {
      vb[smesa->coloroffset] = pv->ui[smesa->coloroffset];
      if (smesa->specoffset)
	 vb[smesa->specoffset] = (vb[smesa->specoffset] & 0xff000000) |
				 (pv->ui[smesa->specoffset] & 0x00ffffff);
   }
   return vb + smesa->vertex_size;
}

/*
 * The engine does not order vertices: top to bottom, the direction dword
 * set for a middle vertex left of the long edge.  Culling is done here,
 * zero area triangles draw nothing.
 */
static void
sis6326_triangle( sisContextPtr smesa, sisVertex *v0, sisVertex *v1,
		  sisVertex *v2 )
{
   const sisVertex *pv = smesa->flat_shade ? v2 : NULL;
   const sisVertex *v[3] = { v0, v1, v2 }, *t;
   const GLfloat cc = (v0->v.x - v2->v.x) * (v1->v.y - v2->v.y) -
		      (v0->v.y - v2->v.y) * (v1->v.x - v2->v.x);
   GLfloat cross;
   GLuint *vb;

   if (!(cc != 0.0f) || (smesa->cull_faces & (1 << (cc > 0.0f))))
      return;

   if (v[0]->v.y > v[1]->v.y) { t = v[0]; v[0] = v[1]; v[1] = t; }
   if (v[1]->v.y > v[2]->v.y) { t = v[1]; v[1] = v[2]; v[2] = t; }
   if (v[0]->v.y > v[1]->v.y) { t = v[0]; v[0] = v[1]; v[1] = t; }
   cross = (v[2]->v.x - v[0]->v.x) * (v[1]->v.y - v[0]->v.y) -
	   (v[1]->v.x - v[0]->v.x) * (v[2]->v.y - v[0]->v.y);

   vb = sisAllocDmaLow( smesa, (1 + 3 * smesa->vertex_size) * 4 );
   *vb++ = cross > 0.0f;
   vb = sis6326_copy_vertex( smesa, vb, v[0], pv );
   vb = sis6326_copy_vertex( smesa, vb, v[1], pv );
   sis6326_copy_vertex( smesa, vb, v[2], pv );
}

static void
sis6326_quad( sisContextPtr smesa, sisVertex *v0, sisVertex *v1,
	      sisVertex *v2, sisVertex *v3 )
{
   sis6326_triangle( smesa, v0, v1, v3 );
   sis6326_triangle( smesa, v1, v2, v3 );
}

/* Clipped polygons as fans of sorted triangles, the provoking vertex last
 * like fast_clipped_poly of t_dd_triemit.h
 */
static void
sis6326_fast_clipped_poly( struct gl_context *ctx, const GLuint *elts,
			   GLuint n )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   const GLuint stride = smesa->vertex_size * sizeof(int);
   GLubyte *verts = (GLubyte *) smesa->verts;
   sisVertex *start = (sisVertex *) (verts + elts[0] * stride);
   GLuint i;

   for (i = 2; i < n; i++)
      sis6326_triangle( smesa, (sisVertex *) (verts + elts[i - 1] * stride),
			(sisVertex *) (verts + elts[i] * stride), start );
}

/*
 * Direction dword set for Y major lines; the engine draws only a few
 * pixels of lines running against X (X major) or Y (Y major)
 */
static void
sis6326_line( sisContextPtr smesa, sisVertex *v0, sisVertex *v1 )
{
   const sisVertex *pv = smesa->flat_shade ? v1 : NULL;
   const GLboolean ymajor = fabsf(v1->v.y - v0->v.y) > fabsf(v1->v.x - v0->v.x);
   GLuint *vb = sisAllocDmaLow( smesa, (1 + 2 * smesa->vertex_size) * 4 );

   if (ymajor ? v1->v.y < v0->v.y : v1->v.x < v0->v.x) {
      sisVertex *t = v0;

      v0 = v1;
      v1 = t;
   }
   *vb++ = ymajor;
   vb = sis6326_copy_vertex( smesa, vb, v0, pv );
   sis6326_copy_vertex( smesa, vb, v1, pv );
}

static void
sis6326_point( sisContextPtr smesa, sisVertex *v0 )
{
   GLuint *vb = sisAllocDmaLow( smesa, (1 + smesa->vertex_size) * 4 );

   *vb++ = 0;
   sis6326_copy_vertex( smesa, vb, v0, NULL );
}

/***********************************************************************
 *          Macros for t_dd_tritmp.h to draw basic primitives          *
 ***********************************************************************/

#define TRI( a, b, c )				\
do {						\
   if (DO_FALLBACK)				\
      smesa->draw_tri( smesa, a, b, c );	\
   else if (smesa->is6326)			\
      sis6326_triangle( smesa, a, b, c );	\
   else						\
      sis_triangle( smesa, a, b, c );		\
} while (0)

#define QUAD( a, b, c, d )			\
do {						\
   if (DO_FALLBACK) {				\
      smesa->draw_tri( smesa, a, b, d );	\
      smesa->draw_tri( smesa, b, c, d );	\
   } else if (smesa->is6326)			\
      sis6326_quad( smesa, a, b, c, d );	\
   else						\
      sis_quad( smesa, a, b, c, d );		\
} while (0)

#define LINE( v0, v1 )				\
do {						\
   if (DO_FALLBACK)				\
      smesa->draw_line( smesa, v0, v1 );	\
   else if (smesa->is6326)			\
      sis6326_line( smesa, v0, v1 );		\
   else						\
      sis_line( smesa, v0, v1 );		\
} while (0)

#define POINT( v0 )				\
do {						\
   if (DO_FALLBACK)				\
      smesa->draw_point( smesa, v0 );		\
   else if (smesa->is6326)			\
      sis6326_point( smesa, v0 );		\
   else						\
      sis_point( smesa, v0 );			\
} while (0)

/***********************************************************************
 *              Build render functions from dd templates               *
 ***********************************************************************/

#define SIS_OFFSET_BIT 		0x01
#define SIS_TWOSIDE_BIT		0x02
#define SIS_UNFILLED_BIT	0x04
#define SIS_FALLBACK_BIT	0x08
#define SIS_MAX_TRIFUNC		0x10


static struct {
   tnl_points_func	        points;
   tnl_line_func		line;
   tnl_triangle_func	triangle;
   tnl_quad_func		quad;
} rast_tab[SIS_MAX_TRIFUNC];


#define DO_FALLBACK (IND & SIS_FALLBACK_BIT)
#define DO_OFFSET   (IND & SIS_OFFSET_BIT)
#define DO_UNFILLED (IND & SIS_UNFILLED_BIT)
#define DO_TWOSIDE  (IND & SIS_TWOSIDE_BIT)
#define DO_FLAT      0
#define DO_TRI       1
#define DO_QUAD      1
#define DO_LINE      1
#define DO_POINTS    1
#define DO_FULL_QUAD 1

#define HAVE_SPEC   1
#define HAVE_BACK_COLORS  0
#define HAVE_HW_FLATSHADE 1
#define VERTEX sisVertex
#define TAB rast_tab

/* vertex Z is in [0, z_scale], the template scales the units by _MRD */
#define DEPTH_SCALE smesa->z_scale
#define UNFILLED_TRI unfilled_tri
#define UNFILLED_QUAD unfilled_quad
#define VERT_X(_v) _v->v.x
#define VERT_Y(_v) _v->v.y
#define VERT_Z(_v) _v->v.z
#define AREA_IS_CCW( a ) (a > 0)
#define GET_VERTEX(e) (smesa->verts + (e * smesa->vertex_size * sizeof(int)))

#define VERT_SET_RGBA( v, c )  					\
do {								\
   sis_color_t *color = (sis_color_t *)&((v)->ui[coloroffset]);	\
   UNCLAMPED_FLOAT_TO_UBYTE(color->red, (c)[0]);		\
   UNCLAMPED_FLOAT_TO_UBYTE(color->green, (c)[1]);		\
   UNCLAMPED_FLOAT_TO_UBYTE(color->blue, (c)[2]);		\
   UNCLAMPED_FLOAT_TO_UBYTE(color->alpha, (c)[3]);		\
} while (0)

#define VERT_COPY_RGBA( v0, v1 ) v0->ui[coloroffset] = v1->ui[coloroffset]

#define VERT_SET_SPEC( v, c )					\
do {								\
   if (specoffset != 0) {					\
      sis_color_t *spec = (sis_color_t *)&((v)->ui[specoffset]); \
      UNCLAMPED_FLOAT_TO_UBYTE(spec->red, (c)[0]);		\
      UNCLAMPED_FLOAT_TO_UBYTE(spec->green, (c)[1]);		\
      UNCLAMPED_FLOAT_TO_UBYTE(spec->blue, (c)[2]);		\
   }								\
} while (0)
#define VERT_COPY_SPEC( v0, v1 )				\
do {								\
   if (specoffset != 0) {					\
      sis_color_t *spec0 = (sis_color_t *)&((v0)->ui[specoffset]); \
      sis_color_t *spec1 = (sis_color_t *)&((v1)->ui[specoffset]); \
      spec0->red   = spec1->red;				\
      spec0->green = spec1->green;				\
      spec0->blue  = spec1->blue; 				\
   }								\
} while (0)

#define VERT_SAVE_RGBA( idx )    color[idx] = v[idx]->ui[coloroffset]
#define VERT_RESTORE_RGBA( idx ) v[idx]->ui[coloroffset] = color[idx]
#define VERT_SAVE_SPEC( idx )    if (specoffset != 0) spec[idx] = v[idx]->ui[specoffset]
#define VERT_RESTORE_SPEC( idx ) if (specoffset != 0) v[idx]->ui[specoffset] = spec[idx]

#define LOCAL_VARS(n)						\
   sisContextPtr smesa = SIS_CONTEXT(ctx);			\
   GLuint color[n] = { 0 };					\
   GLuint spec[n] = { 0 };					\
   GLuint coloroffset = smesa->coloroffset;			\
   GLuint specoffset = smesa->specoffset;			\
   (void) color; (void) spec; (void) coloroffset; (void) specoffset;

/***********************************************************************
 *                Helpers for rendering unfilled primitives            *
 ***********************************************************************/

#define RASTERIZE(x) if (smesa->hw_primitive != hw_prim[x]) \
                        sisRasterPrimitive( ctx, hw_prim[x] )
#define RENDER_PRIMITIVE smesa->render_primitive
#define IND SIS_FALLBACK_BIT
#define TAG(x) x
#include "tnl_dd/t_dd_unfilled.h"
#undef IND


/***********************************************************************
 *                      Generate GL render functions                   *
 ***********************************************************************/


#define IND (0)
#define TAG(x) x
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS_OFFSET_BIT)
#define TAG(x) x##_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS_TWOSIDE_BIT)
#define TAG(x) x##_twoside
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS_TWOSIDE_BIT|SIS_OFFSET_BIT)
#define TAG(x) x##_twoside_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS_UNFILLED_BIT)
#define TAG(x) x##_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS_OFFSET_BIT|SIS_UNFILLED_BIT)
#define TAG(x) x##_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS_TWOSIDE_BIT|SIS_UNFILLED_BIT)
#define TAG(x) x##_twoside_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS_TWOSIDE_BIT|SIS_OFFSET_BIT|SIS_UNFILLED_BIT)
#define TAG(x) x##_twoside_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS_FALLBACK_BIT)
#define TAG(x) x##_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS_OFFSET_BIT|SIS_FALLBACK_BIT)
#define TAG(x) x##_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS_TWOSIDE_BIT|SIS_FALLBACK_BIT)
#define TAG(x) x##_twoside_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS_TWOSIDE_BIT|SIS_OFFSET_BIT|SIS_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS_UNFILLED_BIT|SIS_FALLBACK_BIT)
#define TAG(x) x##_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS_OFFSET_BIT|SIS_UNFILLED_BIT|SIS_FALLBACK_BIT)
#define TAG(x) x##_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS_TWOSIDE_BIT|SIS_UNFILLED_BIT|SIS_FALLBACK_BIT)
#define TAG(x) x##_twoside_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS_TWOSIDE_BIT|SIS_OFFSET_BIT|SIS_UNFILLED_BIT| \
	     SIS_FALLBACK_BIT)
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
sis_fallback_tri( sisContextPtr smesa,
		  sisVertex *v0,
		  sisVertex *v1,
		  sisVertex *v2 )
{
   struct gl_context *ctx = &smesa->glCtx;
   SWvertex v[3];

   FLUSH_BATCH( smesa );
   _swsetup_Translate( ctx, v0, &v[0] );
   _swsetup_Translate( ctx, v1, &v[1] );
   _swsetup_Translate( ctx, v2, &v[2] );
   _swrast_render_start( ctx );
   _swrast_Triangle( ctx, &v[0], &v[1], &v[2] );
   _swrast_render_finish( ctx );
}


static void
sis_fallback_line( sisContextPtr smesa,
		   sisVertex *v0,
		   sisVertex *v1 )
{
   struct gl_context *ctx = &smesa->glCtx;
   SWvertex v[2];

   FLUSH_BATCH( smesa );
   _swsetup_Translate( ctx, v0, &v[0] );
   _swsetup_Translate( ctx, v1, &v[1] );
   _swrast_render_start( ctx );
   _swrast_Line( ctx, &v[0], &v[1] );
   _swrast_render_finish( ctx );
}


static void
sis_fallback_point( sisContextPtr smesa,
		    sisVertex *v0 )
{
   struct gl_context *ctx = &smesa->glCtx;
   SWvertex v[1];

   FLUSH_BATCH( smesa );
   _swsetup_Translate( ctx, v0, &v[0] );
   _swrast_render_start( ctx );
   _swrast_Point( ctx, &v[0] );
   _swrast_render_finish( ctx );
}



/**********************************************************************/
/*               Render unclipped begin/end objects                   */
/**********************************************************************/

#define IND 0
#define V(x) (sisVertex *)(vertptr + (x * vertsize * sizeof(int)))
#define RENDER_POINTS( start, count )		\
   for ( ; start < count ; start++)		\
      POINT( V(ELT(start)) )
#define RENDER_LINE( v0, v1 )         LINE( V(v0), V(v1) )
#define RENDER_TRI(  v0, v1, v2 )     TRI(  V(v0), V(v1), V(v2) )
#define RENDER_QUAD( v0, v1, v2, v3 ) QUAD( V(v0), V(v1), V(v2), V(v3) )
#define INIT(x) sisRenderPrimitive( ctx, x )
#undef LOCAL_VARS
#define LOCAL_VARS				\
    sisContextPtr smesa = SIS_CONTEXT(ctx);	\
    const GLuint vertsize = smesa->vertex_size;		\
    const char *vertptr = (char *)smesa->verts;		\
    const GLuint * const elt = TNL_CONTEXT(ctx)->vb.Elts;	\
    (void) elt;
#define RESET_STIPPLE
#define RESET_OCCLUSION
#define PRESERVE_VB_DEFS
#define ELT(x) (x)
#define TAG(x) sis_##x##_verts
#include "tnl/t_vb_rendertmp.h"
#undef ELT
#undef TAG
#define TAG(x) sis_##x##_elts
#define ELT(x) elt[x]
#include "tnl/t_vb_rendertmp.h"


/**********************************************************************/
/*                    Choose render functions                         */
/**********************************************************************/

#define DD_TRI_LIGHT_TWOSIDE (1 << 1)
#define DD_TRI_UNFILLED      (1 << 2)
#define DD_TRI_SMOOTH        (1 << 3)
#define DD_TRI_STIPPLE       (1 << 4)
#define DD_TRI_OFFSET        (1 << 5)
#define DD_LINE_SMOOTH       (1 << 6)
#define DD_LINE_STIPPLE      (1 << 7)
#define DD_POINT_SMOOTH      (1 << 8)
#define DD_LINE_WIDE         (1 << 9)
#define DD_POINT_WIDE        (1 << 10)

/* Lines and points are drawn one pixel wide by the hardware */
#define POINT_FALLBACK (DD_POINT_SMOOTH | DD_POINT_WIDE)
#define LINE_FALLBACK (DD_LINE_STIPPLE | DD_LINE_SMOOTH | DD_LINE_WIDE)
#define TRI_FALLBACK (DD_TRI_STIPPLE | DD_TRI_SMOOTH)
#define ANY_FALLBACK_FLAGS (POINT_FALLBACK | LINE_FALLBACK | TRI_FALLBACK)
#define ANY_RASTER_FLAGS (DD_TRI_LIGHT_TWOSIDE | DD_TRI_OFFSET | DD_TRI_UNFILLED)

void
sisChooseRenderState( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   sisContextPtr smesa = SIS_CONTEXT( ctx );
   GLuint flags =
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
      (ctx->Line.Width != 1.0F ? DD_LINE_WIDE : 0) |
      (ctx->Point.SmoothFlag ? DD_POINT_SMOOTH : 0) |
      ((ctx->Point.Size != 1.0F || ctx->Point._Attenuated ||
        ctx->Point.PointSprite) ? DD_POINT_WIDE : 0);
   GLuint index = 0;

   if (smesa->Fallback)
      return;

   if (flags & (ANY_RASTER_FLAGS|ANY_FALLBACK_FLAGS)) {

      if (flags & ANY_RASTER_FLAGS) {
	 if (flags & DD_TRI_LIGHT_TWOSIDE) index |= SIS_TWOSIDE_BIT;
	 if (flags & DD_TRI_OFFSET)        index |= SIS_OFFSET_BIT;
	 if (flags & DD_TRI_UNFILLED)      index |= SIS_UNFILLED_BIT;
      }

      smesa->draw_point = smesa->is6326 ? sis6326_point : sis_point;
      smesa->draw_line = smesa->is6326 ? sis6326_line : sis_line;
      smesa->draw_tri = smesa->is6326 ? sis6326_triangle : sis_triangle;
      /* Hook in fallbacks for specific primitives.
       */
      if (flags & ANY_FALLBACK_FLAGS) {
	 if (flags & POINT_FALLBACK)
            smesa->draw_point = sis_fallback_point;
	 if (flags & LINE_FALLBACK)
            smesa->draw_line = sis_fallback_line;
	 if (flags & TRI_FALLBACK)
            smesa->draw_tri = sis_fallback_tri;
	 index |= SIS_FALLBACK_BIT;
      }
   }

   if (index != smesa->RenderIndex) {
      smesa->RenderIndex = index;

      tnl->Driver.Render.Points = rast_tab[index].points;
      tnl->Driver.Render.Line = rast_tab[index].line;
      tnl->Driver.Render.ClippedLine = rast_tab[index].line;
      tnl->Driver.Render.Triangle = rast_tab[index].triangle;
      tnl->Driver.Render.Quad = rast_tab[index].quad;

      if (index == 0) {
	 tnl->Driver.Render.PrimTabVerts = sis_render_tab_verts;
	 tnl->Driver.Render.PrimTabElts = sis_render_tab_elts;
	 tnl->Driver.Render.ClippedPolygon = smesa->is6326 ?
	    sis6326_fast_clipped_poly : sis_fast_clipped_poly;
      } else {
	 tnl->Driver.Render.PrimTabVerts = _tnl_render_tab_verts;
	 tnl->Driver.Render.PrimTabElts = _tnl_render_tab_elts;
	 tnl->Driver.Render.ClippedPolygon = _tnl_RenderClippedPolygon;
      }
   }
}

/**********************************************************************/
/*                 High level hooks for t_vb_render.c                 */
/**********************************************************************/

/* This is called when Mesa switches between rendering triangle
 * primitives (such as GL_POLYGON, GL_QUADS, GL_TRIANGLE_STRIP, etc),
 * and lines, points and bitmaps.
 */

static void sisRasterPrimitive( struct gl_context *ctx, GLuint hwprim )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);

   if (smesa->hw_primitive != hwprim) {
      FLUSH_BATCH( smesa );
      smesa->hw_primitive = hwprim;
   }
}

static void sisRenderPrimitive( struct gl_context *ctx, GLenum prim )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);

   smesa->render_primitive = prim;

   if (prim >= GL_TRIANGLES && (ctx->Polygon.FrontMode != GL_FILL ||
				ctx->Polygon.BackMode != GL_FILL))
      return;
   sisRasterPrimitive( ctx, hw_prim[prim] );
}

#define EMIT_ATTR( ATTR, STYLE)						\
do {									\
   smesa->vertex_attrs[smesa->vertex_attr_count].attrib = (ATTR);	\
   smesa->vertex_attrs[smesa->vertex_attr_count].format = (STYLE);	\
   smesa->vertex_attr_count++;						\
} while (0)

#define EMIT_PAD( N )							\
do {									\
   smesa->vertex_attrs[smesa->vertex_attr_count].attrib = 0;		\
   smesa->vertex_attrs[smesa->vertex_attr_count].format = EMIT_PAD;	\
   smesa->vertex_attrs[smesa->vertex_attr_count].offset = (N);		\
   smesa->vertex_attr_count++;						\
} while (0)

/**
 * Install the hardware vertex layout: x y z [rhw] color [specular/fog]
 * [u0 v0] [u1 v1] in hardware unit order.  Returns GL_FALSE for vertices
 * the hardware can not take.
 */
static GLboolean
sisSetVertexFormat( struct gl_context *ctx )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct vertex_buffer *VB = &tnl->vb;
   GLbitfield64 index_bitset = tnl->render_inputs_bitset;
   GLuint format = 0, i;

   VB->AttribPtr[VERT_ATTRIB_POS] = VB->NdcPtr;
   smesa->vertex_attr_count = 0;

   /* Perspective correct texturing needs rhw */
   if (smesa->tex[0].obj) {
      EMIT_ATTR( _TNL_ATTRIB_POS, EMIT_4F_VIEWPORT );
      format |= SIS_VTX_W;
      smesa->coloroffset = 4;
   } else {
      EMIT_ATTR( _TNL_ATTRIB_POS, EMIT_3F_VIEWPORT );
      smesa->coloroffset = 3;
   }

   /* Vertex dwords are host endian, the color is BGRA in a little-endian
    * dword with the fog factor in the specular alpha.
    */
#if UTIL_ARCH_LITTLE_ENDIAN
   EMIT_ATTR( _TNL_ATTRIB_COLOR0, EMIT_4UB_4F_BGRA );
#else
   EMIT_ATTR( _TNL_ATTRIB_COLOR0, EMIT_4UB_4F_ARGB );
#endif

   smesa->specoffset = 0;
   if (index_bitset & (BITFIELD64_BIT(_TNL_ATTRIB_COLOR1) |
		       BITFIELD64_BIT(_TNL_ATTRIB_FOG))) {
      format |= SIS_VTX_SPEC;
      smesa->specoffset = smesa->coloroffset + 1;
#if UTIL_ARCH_LITTLE_ENDIAN
      if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_COLOR1))
	 EMIT_ATTR( _TNL_ATTRIB_COLOR1, EMIT_3UB_3F_BGR );
      else
	 EMIT_PAD( 3 );
      if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_FOG))
	 EMIT_ATTR( _TNL_ATTRIB_FOG, EMIT_1UB_1F );
      else
	 EMIT_PAD( 1 );
#else
      if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_FOG))
	 EMIT_ATTR( _TNL_ATTRIB_FOG, EMIT_1UB_1F );
      else
	 EMIT_PAD( 1 );
      if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_COLOR1))
	 EMIT_ATTR( _TNL_ATTRIB_COLOR1, EMIT_3UB_3F_RGB );
      else
	 EMIT_PAD( 3 );
#endif
   }

   /* Projective texture coordinates are not supported by the hardware */
   for (i = 0; i < SIS_MAX_TEXTURES; i++) {
      const GLuint attr = _TNL_ATTRIB_TEX(smesa->tmu_source[i]);

      if (!smesa->tex[i].obj)
	 break;
      if (index_bitset & BITFIELD64_BIT(attr)) {
	 if (VB->AttribPtr[attr]->size > 3)
	    return GL_FALSE;
	 EMIT_ATTR( attr, EMIT_2F );
      } else {
	 EMIT_PAD( 2 * sizeof(GLfloat) );
      }
      format |= i ? SIS_VTX_UV1 : SIS_VTX_UV0;
   }

   if (format != smesa->vtx_format)
      FLUSH_BATCH( smesa );
   smesa->vtx_format = format;

   smesa->vertex_size = _tnl_install_attrs( ctx,
					    smesa->vertex_attrs,
					    smesa->vertex_attr_count,
					    smesa->ViewportMatrix.m, 0 ) / 4;
   smesa->verts = (GLubyte *) tnl->clipspace.vertex_buf;
   return GL_TRUE;
}

static void sisRenderStart( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);

   if (!sisSetVertexFormat( ctx )) {
      sisFallback( ctx, SIS_FALLBACK_TEXTURE, GL_TRUE );
      tnl->Driver.Render.Start( ctx );
   }
}

static void sisRenderFinish( struct gl_context *ctx )
{
   if (SIS_CONTEXT(ctx)->RenderIndex & SIS_FALLBACK_BIT)
      _swrast_flush( ctx );
}

/**********************************************************************/
/*           Transition to/from hardware rasterization.               */
/**********************************************************************/

static const char * const fallbackStrings[] = {
   "Texture mode",
   "Texture 0 mode",
   "Texture 1 mode",
   "Texture 0 env",	/* Note: unused */
   "Texture 1 env",	/* Note: unused */
   "glDrawBuffer(GL_FRONT_AND_BACK)",
   "glEnable(GL_STENCIL) without hw stencil buffer",
   "write mask",
   "no_rast",
   "glRenderMode(selection or feedback)",
   "blend function or equation",
   "glCullFace(GL_FRONT_AND_BACK)",
   "fog coordinate",
   "logic op with destination alpha writes",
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

void sisFallback( struct gl_context *ctx, GLuint bit, GLboolean mode )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   GLuint oldfallback = smesa->Fallback;

   if (mode) {
      smesa->Fallback |= bit;
      if (oldfallback == 0) {
	 FLUSH_BATCH( smesa );
	 _swsetup_Wakeup( ctx );
	 smesa->RenderIndex = ~0;
         if (SIS_DEBUG & DEBUG_FALLBACKS) {
            fprintf(stderr, "SiS begin rasterization fallback: 0x%x %s\n",
                    bit, getFallbackString(bit));
         }
      }
   }
   else {
      smesa->Fallback &= ~bit;
      if (oldfallback == bit) {
	 _swrast_flush( ctx );
	 tnl->Driver.Render.Start = sisRenderStart;
	 tnl->Driver.Render.PrimitiveNotify = sisRenderPrimitive;
	 tnl->Driver.Render.Finish = sisRenderFinish;

	 tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
	 tnl->Driver.Render.CopyPV = _tnl_copy_pv;
	 tnl->Driver.Render.Interp = _tnl_interp;

	 _tnl_invalidate_vertex_state( ctx, ~0 );
	 _tnl_invalidate_vertices( ctx, ~0 );
	 smesa->vertex_size = 0;
	 smesa->NewGLState |= _NEW_POLYGON | _NEW_LINE | _NEW_POINT;
         if (SIS_DEBUG & DEBUG_FALLBACKS) {
            fprintf(stderr, "SiS end rasterization fallback: 0x%x %s\n",
                    bit, getFallbackString(bit));
         }
      }
   }
}


/**********************************************************************/
/*                            Initialization.                         */
/**********************************************************************/

#define SIS_MAX_VERTEX_SIZE	(10 * sizeof(GLfloat))

void sisInitTriFuncs( struct gl_context *ctx )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   static int firsttime = 1;

   if (firsttime) {
      init_rast_tab();
      firsttime = 0;
   }

   smesa->RenderIndex = ~0;

   tnl->Driver.Render.Start = sisRenderStart;
   tnl->Driver.Render.Finish = sisRenderFinish;
   tnl->Driver.Render.PrimitiveNotify = sisRenderPrimitive;
   tnl->Driver.Render.ResetLineStipple = _swrast_ResetLineStipple;

   tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
   tnl->Driver.Render.CopyPV = _tnl_copy_pv;
   tnl->Driver.Render.Interp = _tnl_interp;

   _tnl_init_vertices( ctx, ctx->Const.MaxArrayLockSize + 12,
		       SIS_MAX_VERTEX_SIZE );

   smesa->verts = (GLubyte *)tnl->clipspace.vertex_buf;
}
