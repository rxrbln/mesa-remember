/*
 * Copyright 2000-2001 VA Linux Systems, Inc.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * on the rights to use, copy, modify, merge, publish, distribute, sub
 * license, and/or sell copies of the Software, and to permit persons to whom
 * the Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.  IN NO EVENT SHALL
 * VA LINUX SYSTEMS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors:
 *    Keith Whitwell <keith@tungstengraphics.com>
 */

#include "main/mtypes.h"
#include "util/u_endian.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "main/state.h"
#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"
#include "tnl/t_vertex.h"

#include "mgacontext.h"
#include "mgaioctl.h"
#include "mgatris.h"
#include "mgavb.h"


static void mgaRenderPrimitive( struct gl_context *ctx, GLenum prim );

/***********************************************************************
 *                 Functions to draw basic primitives                  *
 ***********************************************************************/


/* The vertex buffer holds the engine's little-endian words */
static inline GLuint
mga_le_float( GLfloat f )
{
   fi_type u;

   u.f = f;
   return util_cpu_to_le32(u.u);
}

#define EMIT_VERT( j, vb, vertex_size, v )	\
do {						\
   for ( j = 0 ; j < vertex_size ; j++ )	\
      vb[j] = util_cpu_to_le32((v)->ui[j]);			\
   vb += vertex_size;				\
} while (0)

static inline void mga_draw_triangle( mgaContextPtr mmesa,
					   mgaVertexPtr v0,
					   mgaVertexPtr v1,
					   mgaVertexPtr v2 )
{
   GLuint vertex_size = mmesa->vertex_size;
   GLuint *vb = mgaAllocDmaLow( mmesa, 3 * 4 * vertex_size );
   int j;

   EMIT_VERT( j, vb, vertex_size, v0 );
   EMIT_VERT( j, vb, vertex_size, v1 );
   EMIT_VERT( j, vb, vertex_size, v2 );
}


static inline void mga_draw_quad( mgaContextPtr mmesa,
				       mgaVertexPtr v0,
				       mgaVertexPtr v1,
				       mgaVertexPtr v2,
				       mgaVertexPtr v3 )
{
   GLuint vertex_size = mmesa->vertex_size;
   GLuint *vb = mgaAllocDmaLow( mmesa, 6 * 4 * vertex_size );
   int j;

   EMIT_VERT( j, vb, vertex_size, v0 );
   EMIT_VERT( j, vb, vertex_size, v1 );
   EMIT_VERT( j, vb, vertex_size, v3 );
   EMIT_VERT( j, vb, vertex_size, v1 );
   EMIT_VERT( j, vb, vertex_size, v2 );
   EMIT_VERT( j, vb, vertex_size, v3 );
}


static inline void mga_draw_point( mgaContextPtr mmesa,
					mgaVertexPtr tmp )
{
   const GLfloat sz = 0.5 * CLAMP(mmesa->glCtx.Point.Size,
                                  mmesa->glCtx.Const.MinPointSize,
                                  mmesa->glCtx.Const.MaxPointSize);
   const int vertex_size = mmesa->vertex_size;
   GLuint *vb = mgaAllocDmaLow( mmesa, 6 * 4 * vertex_size );
   int j;
   
#if 0
   v0->v.x += PNT_X_OFFSET - TRI_X_OFFSET;
   v0->v.y += PNT_Y_OFFSET - TRI_Y_OFFSET;
#endif

   /* Draw a point as two triangles.
    */
   vb[0] = mga_le_float(tmp->v.x - sz);
   vb[1] = mga_le_float(tmp->v.y - sz);
   for (j = 2 ; j < vertex_size ; j++) 
      vb[j] = util_cpu_to_le32(tmp->ui[j]);
   vb += vertex_size;

   vb[0] = mga_le_float(tmp->v.x + sz);
   vb[1] = mga_le_float(tmp->v.y - sz);
   for (j = 2 ; j < vertex_size ; j++) 
      vb[j] = util_cpu_to_le32(tmp->ui[j]);
   vb += vertex_size;

   vb[0] = mga_le_float(tmp->v.x + sz);
   vb[1] = mga_le_float(tmp->v.y + sz);
   for (j = 2 ; j < vertex_size ; j++) 
      vb[j] = util_cpu_to_le32(tmp->ui[j]);
   vb += vertex_size;

   vb[0] = mga_le_float(tmp->v.x + sz);
   vb[1] = mga_le_float(tmp->v.y + sz);
   for (j = 2 ; j < vertex_size ; j++) 
      vb[j] = util_cpu_to_le32(tmp->ui[j]);
   vb += vertex_size;

   vb[0] = mga_le_float(tmp->v.x - sz);
   vb[1] = mga_le_float(tmp->v.y + sz);
   for (j = 2 ; j < vertex_size ; j++) 
      vb[j] = util_cpu_to_le32(tmp->ui[j]);
   vb += vertex_size;

   vb[0] = mga_le_float(tmp->v.x - sz);
   vb[1] = mga_le_float(tmp->v.y - sz);
   for (j = 2 ; j < vertex_size ; j++) 
      vb[j] = util_cpu_to_le32(tmp->ui[j]);

#if 0
   v0->v.x -= PNT_X_OFFSET - TRI_X_OFFSET;
   v0->v.y -= PNT_Y_OFFSET - TRI_Y_OFFSET;
#endif
}


static inline void mga_draw_line( mgaContextPtr mmesa,
				      mgaVertexPtr v0,
				      mgaVertexPtr v1 )
{
   GLuint vertex_size = mmesa->vertex_size;
   GLuint *vb = mgaAllocDmaLow( mmesa, 6 * 4 * vertex_size );
   GLfloat dx, dy, ix, iy;
   const GLfloat width = CLAMP(mmesa->glCtx.Line.Width,
                               mmesa->glCtx.Const.MinLineWidth,
                               mmesa->glCtx.Const.MaxLineWidth);
   GLint j;

#if 0
   v0->v.x += LINE_X_OFFSET - TRI_X_OFFSET;
   v0->v.y += LINE_Y_OFFSET - TRI_Y_OFFSET;
   v1->v.x += LINE_X_OFFSET - TRI_X_OFFSET;
   v1->v.y += LINE_Y_OFFSET - TRI_Y_OFFSET;
#endif

   dx = v0->v.x - v1->v.x;
   dy = v0->v.y - v1->v.y;
   
   ix = width * .5; iy = 0;
   if (dx * dx > dy * dy) {
      iy = ix; ix = 0;
   }

   vb[0] = mga_le_float(v0->v.x - ix);
   vb[1] = mga_le_float(v0->v.y - iy);
   for (j = 2 ; j < vertex_size ; j++) 
      vb[j] = util_cpu_to_le32(v0->ui[j]);
   vb += vertex_size;

   vb[0] = mga_le_float(v1->v.x + ix);
   vb[1] = mga_le_float(v1->v.y + iy);
   for (j = 2 ; j < vertex_size ; j++) 
      vb[j] = util_cpu_to_le32(v1->ui[j]);
   vb += vertex_size;

   vb[0] = mga_le_float(v0->v.x + ix);
   vb[1] = mga_le_float(v0->v.y + iy);
   for (j = 2 ; j < vertex_size ; j++) 
      vb[j] = util_cpu_to_le32(v0->ui[j]);
   vb += vertex_size;
	 
   vb[0] = mga_le_float(v0->v.x - ix);
   vb[1] = mga_le_float(v0->v.y - iy);
   for (j = 2 ; j < vertex_size ; j++) 
      vb[j] = util_cpu_to_le32(v0->ui[j]);
   vb += vertex_size;

   vb[0] = mga_le_float(v1->v.x - ix);
   vb[1] = mga_le_float(v1->v.y - iy);
   for (j = 2 ; j < vertex_size ; j++) 
      vb[j] = util_cpu_to_le32(v1->ui[j]);
   vb += vertex_size;

   vb[0] = mga_le_float(v1->v.x + ix);
   vb[1] = mga_le_float(v1->v.y + iy);
   for (j = 2 ; j < vertex_size ; j++) 
      vb[j] = util_cpu_to_le32(v1->ui[j]);
   vb += vertex_size;

#if 0
   v0->v.x -= LINE_X_OFFSET - TRI_X_OFFSET;
   v0->v.y -= LINE_Y_OFFSET - TRI_Y_OFFSET;
   v1->v.x -= LINE_X_OFFSET - TRI_X_OFFSET;
   v1->v.y -= LINE_Y_OFFSET - TRI_Y_OFFSET;
#endif
}

/***********************************************************************
 *          Macros for t_dd_tritmp.h to draw basic primitives          *
 ***********************************************************************/

#define TRI( a, b, c )				\
do {						\
   if (DO_FALLBACK)				\
      mmesa->draw_tri( mmesa, a, b, c );	\
   else						\
      mga_draw_triangle( mmesa, a, b, c );	\
} while (0)

#define QUAD( a, b, c, d )			\
do {						\
   if (DO_FALLBACK) {				\
      mmesa->draw_tri( mmesa, a, b, d );	\
      mmesa->draw_tri( mmesa, b, c, d );	\
   } else {					\
      mga_draw_quad( mmesa, a, b, c, d );	\
   }						\
} while (0)

#define LINE( v0, v1 )				\
do {						\
   if (DO_FALLBACK)				\
      mmesa->draw_line( mmesa, v0, v1 );	\
   else {					\
      mga_draw_line( mmesa, v0, v1 );		\
   }						\
} while (0)

#define POINT( v0 )				\
do {						\
   if (DO_FALLBACK)				\
      mmesa->draw_point( mmesa, v0 );		\
   else {					\
      mga_draw_point( mmesa, v0 );		\
   }						\
} while (0)


/***********************************************************************
 *              Fallback to swrast for basic primitives                *
 ***********************************************************************/

/* This code is hit only when a mix of accelerated and unaccelerated
 * primitives are being drawn, and only for the unaccelerated
 * primitives.  
 */

static void 
mga_fallback_tri( mgaContextPtr mmesa, 
		   mgaVertex *v0, 
		   mgaVertex *v1, 
		   mgaVertex *v2 )
{
   struct gl_context *ctx = &mmesa->glCtx;
   SWvertex v[3];

   FLUSH_BATCH( mmesa );
   _swsetup_Translate( ctx, v0, &v[0] );
   _swsetup_Translate( ctx, v1, &v[1] );
   _swsetup_Translate( ctx, v2, &v[2] );
   _swrast_render_start( ctx );
   _swrast_Triangle( ctx, &v[0], &v[1], &v[2] );
   _swrast_render_finish( ctx );
}


static void 
mga_fallback_line( mgaContextPtr mmesa,
		    mgaVertex *v0,
		    mgaVertex *v1 )
{
   struct gl_context *ctx = &mmesa->glCtx;
   SWvertex v[2];

   FLUSH_BATCH( mmesa );
   _swsetup_Translate( ctx, v0, &v[0] );
   _swsetup_Translate( ctx, v1, &v[1] );
   _swrast_render_start( ctx );
   _swrast_Line( ctx, &v[0], &v[1] );
   _swrast_render_finish( ctx );
}


static void 
mga_fallback_point( mgaContextPtr mmesa, 
		     mgaVertex *v0 )
{
   struct gl_context *ctx = &mmesa->glCtx;
   SWvertex v[1];

   FLUSH_BATCH( mmesa );
   _swsetup_Translate( ctx, v0, &v[0] );
   _swrast_render_start( ctx );
   _swrast_Point( ctx, &v[0] );
   _swrast_render_finish( ctx );
}

/***********************************************************************
 *              Build render functions from dd templates               *
 ***********************************************************************/


#define MGA_UNFILLED_BIT    0x1
#define MGA_OFFSET_BIT	    0x2
#define MGA_TWOSIDE_BIT     0x4
#define MGA_FLAT_BIT        0x8	/* mga can't flatshade? */
#define MGA_FALLBACK_BIT    0x10
#define MGA_MAX_TRIFUNC     0x20

static struct {
   tnl_points_func	        points;
   tnl_line_func		line;
   tnl_triangle_func	triangle;
   tnl_quad_func		quad;
} rast_tab[MGA_MAX_TRIFUNC];

#define DO_FALLBACK (IND & MGA_FALLBACK_BIT)
#define DO_OFFSET   (IND & MGA_OFFSET_BIT)
#define DO_UNFILLED (IND & MGA_UNFILLED_BIT)
#define DO_TWOSIDE  (IND & MGA_TWOSIDE_BIT)
#define DO_FLAT     (IND & MGA_FLAT_BIT)
#define DO_TRI       1
#define DO_QUAD      1
#define DO_LINE      1
#define DO_POINTS    1
#define DO_FULL_QUAD 1

#define HAVE_BACK_COLORS  0
#define HAVE_SPEC         1
#define HAVE_HW_FLATSHADE 0
#define VERTEX mgaVertex
#define TAB rast_tab


/* Interpolated 24 bit depth resolves 2 LSB near the near plane */
#define DEPTH_SCALE (mmesa->depth_rb && mmesa->depth_rb->cpp == 4 ? 2.0 : 1.0)
#define UNFILLED_TRI unfilled_tri
#define UNFILLED_QUAD unfilled_quad
#define VERT_X(_v) _v->v.x
#define VERT_Y(_v) _v->v.y
#define VERT_Z(_v) _v->v.z
#define AREA_IS_CCW( a ) (a > 0)
#define GET_VERTEX(e) (mmesa->verts + (e * mmesa->vertex_size * sizeof(int)))

#define VERT_SET_RGBA( v, c )  					\
do {								\
   mga_color_t *color = (mga_color_t *)&((v)->ui[4]);	\
   UNCLAMPED_FLOAT_TO_UBYTE(color->red, (c)[0]);		\
   UNCLAMPED_FLOAT_TO_UBYTE(color->green, (c)[1]);		\
   UNCLAMPED_FLOAT_TO_UBYTE(color->blue, (c)[2]);		\
   UNCLAMPED_FLOAT_TO_UBYTE(color->alpha, (c)[3]);		\
} while (0)

#define VERT_COPY_RGBA( v0, v1 ) v0->ui[4] = v1->ui[4]

#define VERT_SET_SPEC( v0, c )					\
do {								\
   UNCLAMPED_FLOAT_TO_UBYTE(v0->v.specular.red, (c)[0]);	\
   UNCLAMPED_FLOAT_TO_UBYTE(v0->v.specular.green, (c)[1]);	\
   UNCLAMPED_FLOAT_TO_UBYTE(v0->v.specular.blue, (c)[2]);	\
} while (0)

#define VERT_COPY_SPEC( v0, v1 )		\
do {						\
   v0->v.specular.red   = v1->v.specular.red;	\
   v0->v.specular.green = v1->v.specular.green;	\
   v0->v.specular.blue  = v1->v.specular.blue;	\
} while (0)

#define VERT_SAVE_RGBA( idx )    color[idx] = v[idx]->ui[4]
#define VERT_RESTORE_RGBA( idx ) v[idx]->ui[4] = color[idx]
#define VERT_SAVE_SPEC( idx )    spec[idx] = v[idx]->ui[5]
#define VERT_RESTORE_SPEC( idx ) v[idx]->ui[5] = spec[idx]

#define LOCAL_VARS(n)					\
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);		\
   GLuint color[n] = { 0 };				\
   GLuint spec[n] = { 0 };				\
   (void) color; (void) spec;



/***********************************************************************
 *            Functions to draw basic unfilled primitives              *
 ***********************************************************************/

#define RASTERIZE(x) if (mmesa->raster_primitive != x) \
                        mgaRasterPrimitive( ctx, x, MGA_WA_TRIANGLES )
#define RENDER_PRIMITIVE mmesa->render_primitive
#define IND MGA_FALLBACK_BIT
#define TAG(x) x
#include "tnl_dd/t_dd_unfilled.h"
#undef IND

/***********************************************************************
 *                 Functions to draw GL primitives                     *
 ***********************************************************************/

#define IND (0)
#define TAG(x) x
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_OFFSET_BIT)
#define TAG(x) x##_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_TWOSIDE_BIT)
#define TAG(x) x##_twoside
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_TWOSIDE_BIT|MGA_OFFSET_BIT)
#define TAG(x) x##_twoside_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_UNFILLED_BIT)
#define TAG(x) x##_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_OFFSET_BIT|MGA_UNFILLED_BIT)
#define TAG(x) x##_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_TWOSIDE_BIT|MGA_UNFILLED_BIT)
#define TAG(x) x##_twoside_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_TWOSIDE_BIT|MGA_OFFSET_BIT|MGA_UNFILLED_BIT)
#define TAG(x) x##_twoside_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_FALLBACK_BIT)
#define TAG(x) x##_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_OFFSET_BIT|MGA_FALLBACK_BIT)
#define TAG(x) x##_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_TWOSIDE_BIT|MGA_FALLBACK_BIT)
#define TAG(x) x##_twoside_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_TWOSIDE_BIT|MGA_OFFSET_BIT|MGA_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_UNFILLED_BIT|MGA_FALLBACK_BIT)
#define TAG(x) x##_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_OFFSET_BIT|MGA_UNFILLED_BIT|MGA_FALLBACK_BIT)
#define TAG(x) x##_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_TWOSIDE_BIT|MGA_UNFILLED_BIT|MGA_FALLBACK_BIT)
#define TAG(x) x##_twoside_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_TWOSIDE_BIT|MGA_OFFSET_BIT|MGA_UNFILLED_BIT| \
	     MGA_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"


/* Mga doesn't support provoking-vertex flat-shading?
 */
#define IND (MGA_FLAT_BIT)
#define TAG(x) x##_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_OFFSET_BIT|MGA_FLAT_BIT)
#define TAG(x) x##_offset_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_TWOSIDE_BIT|MGA_FLAT_BIT)
#define TAG(x) x##_twoside_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_TWOSIDE_BIT|MGA_OFFSET_BIT|MGA_FLAT_BIT)
#define TAG(x) x##_twoside_offset_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_UNFILLED_BIT|MGA_FLAT_BIT)
#define TAG(x) x##_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_OFFSET_BIT|MGA_UNFILLED_BIT|MGA_FLAT_BIT)
#define TAG(x) x##_offset_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_TWOSIDE_BIT|MGA_UNFILLED_BIT|MGA_FLAT_BIT)
#define TAG(x) x##_twoside_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_TWOSIDE_BIT|MGA_OFFSET_BIT|MGA_UNFILLED_BIT|MGA_FLAT_BIT)
#define TAG(x) x##_twoside_offset_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_FALLBACK_BIT|MGA_FLAT_BIT)
#define TAG(x) x##_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_OFFSET_BIT|MGA_FALLBACK_BIT|MGA_FLAT_BIT)
#define TAG(x) x##_offset_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_TWOSIDE_BIT|MGA_FALLBACK_BIT|MGA_FLAT_BIT)
#define TAG(x) x##_twoside_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_TWOSIDE_BIT|MGA_OFFSET_BIT|MGA_FALLBACK_BIT|MGA_FLAT_BIT)
#define TAG(x) x##_twoside_offset_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_UNFILLED_BIT|MGA_FALLBACK_BIT|MGA_FLAT_BIT)
#define TAG(x) x##_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_OFFSET_BIT|MGA_UNFILLED_BIT|MGA_FALLBACK_BIT|MGA_FLAT_BIT)
#define TAG(x) x##_offset_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_TWOSIDE_BIT|MGA_UNFILLED_BIT|MGA_FALLBACK_BIT|MGA_FLAT_BIT)
#define TAG(x) x##_twoside_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MGA_TWOSIDE_BIT|MGA_OFFSET_BIT|MGA_UNFILLED_BIT| \
	     MGA_FALLBACK_BIT|MGA_FLAT_BIT)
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


#define VERT(x) (mgaVertex *)(vertptr + ((x)*vertex_size*sizeof(int)))
#define RENDER_POINTS( start, count )		\
   for ( ; start < count ; start++)		\
      mga_draw_point( mmesa, VERT(ELT(start)) );
#define RENDER_LINE( v0, v1 ) \
   mga_draw_line( mmesa, VERT(v0), VERT(v1) )
#define RENDER_TRI( v0, v1, v2 )  \
   mga_draw_triangle( mmesa, VERT(v0), VERT(v1), VERT(v2) )
#define RENDER_QUAD( v0, v1, v2, v3 ) \
   mga_draw_quad( mmesa, VERT(v0), VERT(v1), VERT(v2), VERT(v3) )
#define INIT(x) mgaRenderPrimitive( ctx, x )
#undef LOCAL_VARS
#define LOCAL_VARS						\
    mgaContextPtr mmesa = MGA_CONTEXT(ctx);			\
    GLubyte *vertptr = (GLubyte *)mmesa->verts;			\
    const GLuint vertex_size = mmesa->vertex_size;       	\
    const GLuint * const elt = TNL_CONTEXT(ctx)->vb.Elts;	\
    (void) elt;
#define RESET_STIPPLE 
#define RESET_OCCLUSION 
#define PRESERVE_VB_DEFS
#define ELT(x) x
#define TAG(x) mga_##x##_verts
#include "tnl/t_vb_rendertmp.h"
#undef ELT
#undef TAG
#define TAG(x) mga_##x##_elts
#define ELT(x) elt[x]
#include "tnl/t_vb_rendertmp.h"



/**********************************************************************/
/*      Indexed triangles of unclipped primitives (setup DMA)         */
/**********************************************************************/

/* Each vertex of the VB once, triangles as __u16 indices: strips, fans,
 * quads and display list (Elts) meshes no longer repeat vertex data.
 * Points and lines stay vertex lists.
 */
#define IDX_TRI( a, b, c ) do {				\
   GLushort *i_ = mgaAllocIdx( mmesa, 3 );		\
   if (!i_)						\
      return;						\
   i_[0] = (a); i_[1] = (b); i_[2] = (c);		\
} while (0)

#define IDX_QUAD( a, b, c, d ) do {			\
   GLushort *i_ = mgaAllocIdx( mmesa, 6 );		\
   if (!i_)						\
      return;						\
   i_[0] = (a); i_[1] = (b); i_[2] = (d);		\
   i_[3] = (b); i_[4] = (c); i_[5] = (d);		\
} while (0)

#define LAST_PV (ctx->Light.ProvokingVertex == GL_LAST_VERTEX_CONVENTION_EXT)
#define QUAD_LAST_PV (LAST_PV || !ctx->Const.QuadsFollowProvokingVertexConvention)

#define IDX_TEMPLATE( TAG, ELT, LIST )					\
static void TAG(triangles)( struct gl_context *ctx, GLuint start,	\
                            GLuint count, GLuint flags )		\
{									\
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);				\
   const GLuint * const elt = TNL_CONTEXT(ctx)->vb.Elts;		\
   GLuint j;								\
   (void) elt;								\
   mgaRenderPrimitive( ctx, GL_TRIANGLES );				\
   if (!mgaVtxIndexedBegin( mmesa, TNL_CONTEXT(ctx)->vb.Count )) {	\
      LIST[GL_TRIANGLES]( ctx, start, count, flags );			\
      return;								\
   }									\
   for (j = start + 2; j < count; j += 3) {				\
      if (LAST_PV)							\
         IDX_TRI( ELT(j-2), ELT(j-1), ELT(j) );				\
      else								\
         IDX_TRI( ELT(j-1), ELT(j), ELT(j-2) );				\
   }									\
}									\
									\
static void TAG(tri_strip)( struct gl_context *ctx, GLuint start,	\
                            GLuint count, GLuint flags )		\
{									\
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);				\
   const GLuint * const elt = TNL_CONTEXT(ctx)->vb.Elts;		\
   GLuint j, parity = 0;						\
   (void) elt;								\
   mgaRenderPrimitive( ctx, GL_TRIANGLE_STRIP );			\
   if (!mgaVtxIndexedBegin( mmesa, TNL_CONTEXT(ctx)->vb.Count )) {	\
      LIST[GL_TRIANGLE_STRIP]( ctx, start, count, flags );		\
      return;								\
   }									\
   for (j = start + 2; j < count; j++, parity ^= 1) {			\
      if (LAST_PV)							\
         IDX_TRI( ELT(j-2+parity), ELT(j-1-parity), ELT(j) );		\
      else								\
         IDX_TRI( ELT(j-1+parity), ELT(j-parity), ELT(j-2) );		\
   }									\
}									\
									\
static void TAG(tri_fan)( struct gl_context *ctx, GLuint start,		\
                          GLuint count, GLuint flags )			\
{									\
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);				\
   const GLuint * const elt = TNL_CONTEXT(ctx)->vb.Elts;		\
   GLuint j;								\
   (void) elt;								\
   mgaRenderPrimitive( ctx, GL_TRIANGLE_FAN );				\
   if (!mgaVtxIndexedBegin( mmesa, TNL_CONTEXT(ctx)->vb.Count )) {	\
      LIST[GL_TRIANGLE_FAN]( ctx, start, count, flags );		\
      return;								\
   }									\
   for (j = start + 2; j < count; j++) {				\
      if (LAST_PV)							\
         IDX_TRI( ELT(start), ELT(j-1), ELT(j) );			\
      else								\
         IDX_TRI( ELT(j), ELT(start), ELT(j-1) );			\
   }									\
}									\
									\
static void TAG(poly)( struct gl_context *ctx, GLuint start,		\
                       GLuint count, GLuint flags )			\
{									\
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);				\
   const GLuint * const elt = TNL_CONTEXT(ctx)->vb.Elts;		\
   GLuint j;								\
   (void) elt;								\
   mgaRenderPrimitive( ctx, GL_POLYGON );				\
   if (!mgaVtxIndexedBegin( mmesa, TNL_CONTEXT(ctx)->vb.Count )) {	\
      LIST[GL_POLYGON]( ctx, start, count, flags );			\
      return;								\
   }									\
   for (j = start + 2; j < count; j++)					\
      IDX_TRI( ELT(j-1), ELT(j), ELT(start) );				\
}									\
									\
static void TAG(quads)( struct gl_context *ctx, GLuint start,		\
                        GLuint count, GLuint flags )			\
{									\
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);				\
   const GLuint * const elt = TNL_CONTEXT(ctx)->vb.Elts;		\
   GLuint j;								\
   (void) elt;								\
   mgaRenderPrimitive( ctx, GL_QUADS );					\
   if (!mgaVtxIndexedBegin( mmesa, TNL_CONTEXT(ctx)->vb.Count )) {	\
      LIST[GL_QUADS]( ctx, start, count, flags );			\
      return;								\
   }									\
   for (j = start + 3; j < count; j += 4) {				\
      if (QUAD_LAST_PV)							\
         IDX_QUAD( ELT(j-3), ELT(j-2), ELT(j-1), ELT(j) );		\
      else								\
         IDX_QUAD( ELT(j-2), ELT(j-1), ELT(j), ELT(j-3) );		\
   }									\
}									\
									\
static void TAG(quad_strip)( struct gl_context *ctx, GLuint start,	\
                             GLuint count, GLuint flags )		\
{									\
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);				\
   const GLuint * const elt = TNL_CONTEXT(ctx)->vb.Elts;		\
   GLuint j;								\
   (void) elt;								\
   mgaRenderPrimitive( ctx, GL_QUAD_STRIP );				\
   if (!mgaVtxIndexedBegin( mmesa, TNL_CONTEXT(ctx)->vb.Count )) {	\
      LIST[GL_QUAD_STRIP]( ctx, start, count, flags );			\
      return;								\
   }									\
   for (j = start + 3; j < count; j += 2) {				\
      if (QUAD_LAST_PV)							\
         IDX_QUAD( ELT(j-1), ELT(j-3), ELT(j-2), ELT(j) );		\
      else								\
         IDX_QUAD( ELT(j-2), ELT(j), ELT(j-1), ELT(j-3) );		\
   }									\
}

#define IDX_VERT(x) (x)
#define IDX_ELT(x) elt[x]
#define IDX_TAG_VERTS(x) mga_idx_##x##_verts
#define IDX_TAG_ELTS(x) mga_idx_##x##_elts
IDX_TEMPLATE( IDX_TAG_VERTS, IDX_VERT, mga_render_tab_verts )
IDX_TEMPLATE( IDX_TAG_ELTS, IDX_ELT, mga_render_tab_elts )

static tnl_render_func mga_idx_tab_verts[GL_POLYGON + 2] = {
   mga_render_points_verts, mga_render_lines_verts,
   mga_render_line_loop_verts, mga_render_line_strip_verts,
   mga_idx_triangles_verts, mga_idx_tri_strip_verts, mga_idx_tri_fan_verts,
   mga_idx_quads_verts, mga_idx_quad_strip_verts, mga_idx_poly_verts,
   mga_render_noop_verts
};

static tnl_render_func mga_idx_tab_elts[GL_POLYGON + 2] = {
   mga_render_points_elts, mga_render_lines_elts,
   mga_render_line_loop_elts, mga_render_line_strip_elts,
   mga_idx_triangles_elts, mga_idx_tri_strip_elts, mga_idx_tri_fan_elts,
   mga_idx_quads_elts, mga_idx_quad_strip_elts, mga_idx_poly_elts,
   mga_render_noop_elts
};

/**********************************************************************/
/*                   Render clipped primitives                        */
/**********************************************************************/



static void mgaRenderClippedPoly( struct gl_context *ctx, const GLuint *elts, GLuint n )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   GLuint prim = mmesa->render_primitive;

   /* Render the new vertices as an unclipped polygon. 
    */
   _tnl_RenderClippedPolygon( ctx, elts, n );

   /* Restore the render primitive
    */
   if (prim != GL_POLYGON)
      tnl->Driver.Render.PrimitiveNotify( ctx, prim );
}

static void mgaFastRenderClippedPoly( struct gl_context *ctx, const GLuint *elts, 
				       GLuint n )
{
   mgaContextPtr mmesa = MGA_CONTEXT( ctx );
   GLuint vertex_size = mmesa->vertex_size;
   GLuint *vb = mgaAllocDmaLow( mmesa, (n-2) * 3 * 4 * vertex_size );
   GLubyte *vertptr = (GLubyte *)mmesa->verts;			
   const GLuint *start = (const GLuint *)VERT(elts[0]);
   int i,j;

   for (i = 2 ; i < n ; i++) {
      EMIT_VERT( j, vb, vertex_size, (mgaVertexPtr) VERT(elts[i-1]) );
      EMIT_VERT( j, vb, vertex_size, (mgaVertexPtr) VERT(elts[i]) );
      EMIT_VERT( j, vb, vertex_size, (mgaVertexPtr) start );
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
#define LINE_FALLBACK (DD_LINE_SMOOTH | DD_LINE_STIPPLE)
#define TRI_FALLBACK (DD_TRI_SMOOTH | DD_TRI_UNFILLED)
#define ANY_FALLBACK_FLAGS (POINT_FALLBACK|LINE_FALLBACK|TRI_FALLBACK)
#define ANY_RASTER_FLAGS (DD_FLATSHADE|DD_TRI_LIGHT_TWOSIDE|DD_TRI_OFFSET| \
                          DD_TRI_UNFILLED)

void mgaChooseRenderState(struct gl_context *ctx)
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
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

   if (flags & (ANY_FALLBACK_FLAGS|ANY_RASTER_FLAGS|DD_TRI_STIPPLE)) {
      if (flags & ANY_RASTER_FLAGS) {
	 if (flags & DD_TRI_LIGHT_TWOSIDE)    index |= MGA_TWOSIDE_BIT;
	 if (flags & DD_TRI_OFFSET)	      index |= MGA_OFFSET_BIT;
	 if (flags & DD_TRI_UNFILLED)	      index |= MGA_UNFILLED_BIT;
	 if (flags & DD_FLATSHADE)	      index |= MGA_FLAT_BIT;
      }

      mmesa->draw_point = mga_draw_point;
      mmesa->draw_line = mga_draw_line;
      mmesa->draw_tri = mga_draw_triangle;

      /* Hook in fallbacks for specific primitives.
       */
      if (flags & ANY_FALLBACK_FLAGS)
      {
	 if (flags & POINT_FALLBACK) 
	    mmesa->draw_point = mga_fallback_point;
	 
	 if (flags & LINE_FALLBACK) 
	    mmesa->draw_line = mga_fallback_line;
	 
	 if (flags & TRI_FALLBACK) 
	    mmesa->draw_tri = mga_fallback_tri;
	 
	 index |= MGA_FALLBACK_BIT;
      }

      if ((flags & DD_TRI_STIPPLE) && !mmesa->haveHwStipple) {
	 mmesa->draw_tri = mga_fallback_tri;
	 index |= MGA_FALLBACK_BIT;
      }
   }

   if (mmesa->RenderIndex != index) {
      mmesa->RenderIndex = index;

      tnl->Driver.Render.Points = rast_tab[index].points;
      tnl->Driver.Render.Line = rast_tab[index].line;
      tnl->Driver.Render.Triangle = rast_tab[index].triangle;
      tnl->Driver.Render.Quad = rast_tab[index].quad;
         
      if (index == 0) {
	 const GLboolean idx = mmesa->vtx_bo && mmesa->mgaScreen->vertex_indexed &&
	                       mmesa->vertex_indexed;

	 tnl->Driver.Render.PrimTabVerts = idx ? mga_idx_tab_verts : mga_render_tab_verts;
	 tnl->Driver.Render.PrimTabElts = idx ? mga_idx_tab_elts : mga_render_tab_elts;
	 tnl->Driver.Render.ClippedLine = line; /* from tritmp.h */
	 tnl->Driver.Render.ClippedPolygon = mgaFastRenderClippedPoly;
      } else {
	 tnl->Driver.Render.PrimTabVerts = _tnl_render_tab_verts;
	 tnl->Driver.Render.PrimTabElts = _tnl_render_tab_elts;
	 tnl->Driver.Render.ClippedLine = _tnl_RenderClippedLine;
	 tnl->Driver.Render.ClippedPolygon = mgaRenderClippedPoly;
      }
   }
}

/**********************************************************************/
/*                Runtime render state and callbacks                  */
/**********************************************************************/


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



/* Always called between RenderStart and RenderFinish --> We already
 * hold the lock.
 */
void mgaRasterPrimitive( struct gl_context *ctx, GLenum prim, GLuint hwprim )
{
   mgaContextPtr mmesa = MGA_CONTEXT( ctx );

   FLUSH_BATCH( mmesa );

   /* Update culling */
   if (mmesa->raster_primitive != prim)
      mmesa->dirty |= MGA_UPLOAD_CONTEXT;

   mmesa->raster_primitive = prim;
/*     mmesa->hw_primitive = hwprim; */
   mmesa->hw_primitive = MGA_WA_TRIANGLES; /* disable mgarender.c for now */

   if (ctx->Polygon.StippleFlag && mmesa->haveHwStipple)
   {
      mmesa->dirty |= MGA_UPLOAD_CONTEXT;
      mmesa->setup.dwgctl &= ~(0xf<<20);
      if (mmesa->raster_primitive == GL_TRIANGLES)
	 mmesa->setup.dwgctl |= mmesa->poly_stipple;
   }
}



/* Determine the rasterized primitive when not drawing unfilled 
 * polygons.
 *
 * Used only for the default render stage which always decomposes
 * primitives to trianges/lines/points.  For the accelerated stage,
 * which renders strips as strips, the equivalent calculations are
 * performed in mgarender.c.
 */
static void mgaRenderPrimitive( struct gl_context *ctx, GLenum prim )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   GLuint rprim = reduced_prim[prim];

   mmesa->render_primitive = prim;

   if (rprim == GL_TRIANGLES && (ctx->Polygon.FrontMode != GL_FILL ||
				 ctx->Polygon.BackMode != GL_FILL))
      return;
       
   if (mmesa->raster_primitive != rprim) {
      mgaRasterPrimitive( ctx, rprim, MGA_WA_TRIANGLES );
   }
}

/* Vertex colors doubled with saturation for the G200 GL_COMBINE
 * RGB_SCALE 2 approximation, exact for colors up to 0.5
 */
static void mgaBuildVertices( struct gl_context *ctx, GLuint start,
                              GLuint end, GLuint newinputs )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   struct tnl_clipspace *vtx = GET_VERTEX_STATE(ctx);
   const unsigned alpha = UTIL_ARCH_LITTLE_ENDIAN ? 3 : 0;
   GLubyte *v = NULL;
   GLuint i, j;

   if (mmesa->setup_index)
      mgaEmitVertices( ctx, start, end );
   else
      _tnl_build_vertices( ctx, start, end, newinputs );
   if (!mmesa->color_scale2)
      return;

   for (i = 0; i < vtx->attr_count; i++) {
      if (vtx->attr[i].attrib == _TNL_ATTRIB_COLOR0)
         v = vtx->vertex_buf + start * vtx->vertex_size + vtx->attr[i].vertoffset;
   }
   if (!v)
      return;
   for (i = start; i < end; i++, v += vtx->vertex_size) {
      for (j = 0; j < 4; j++) {
         if (j != alpha)
            v[j] = v[j] > 127 ? 255 : v[j] << 1;
      }
   }
}

static void mgaRenderStart( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);

   /* new vertices: indexed triangles copy them again */
   MGA_CONTEXT(ctx)->ivtx_valid = GL_FALSE;

   /* Projective texture coordinates need the software rasterizer */
   if (!mgaSetVertexFormat( ctx )) {
      mgaFallback( ctx, MGA_FALLBACK_TEXTURE, GL_TRUE );
      tnl->Driver.Render.Start( ctx );
   }
}

static void mgaRenderFinish( struct gl_context *ctx )
{
   if (MGA_CONTEXT(ctx)->RenderIndex & MGA_FALLBACK_BIT)
      _swrast_flush( ctx );
}



/**********************************************************************/
/*               Manage total rasterization fallbacks                 */
/**********************************************************************/

static const char * const fallbackStrings[] = {
   "Texture mode",
   "glDrawBuffer(GL_FRONT_AND_BACK)",
   "read buffer",
   "glBlendFunc(GL_SRC_ALPHA_SATURATE, GL_ZERO)",
   "glRenderMode(selection or feedback)",
   "No hardware stencil",
   "glDepthFunc( GL_NEVER )",
   "Mixing GL_CLAMP_TO_EDGE and GL_CLAMP",
   "rasterization fallback option",
   "glCullFace(GL_FRONT_AND_BACK)"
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


void mgaFallback( struct gl_context *ctx, GLuint bit, GLboolean mode )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   GLuint oldfallback = mmesa->Fallback;

   if (mode) {
      mmesa->Fallback |= bit;
      if (oldfallback == 0) {
	 FLUSH_BATCH(mmesa);
	 _swsetup_Wakeup( ctx );
	 mmesa->RenderIndex = ~0;
         if (MGA_DEBUG & DEBUG_VERBOSE_FALLBACK) {
            fprintf(stderr, "MGA begin rasterization fallback: 0x%x %s\n",
                    bit, getFallbackString(bit));
         }
      }
   }
   else {
      mmesa->Fallback &= ~bit;
      if (oldfallback == bit) {
	 _swrast_flush( ctx );
	 tnl->Driver.Render.Start = mgaRenderStart;
	 tnl->Driver.Render.PrimitiveNotify = mgaRenderPrimitive;
	 tnl->Driver.Render.Finish = mgaRenderFinish;
	 tnl->Driver.Render.BuildVertices = mgaBuildVertices;
	 tnl->Driver.Render.CopyPV = _tnl_copy_pv;
	 tnl->Driver.Render.Interp = _tnl_interp;
	 _tnl_invalidate_vertex_state( ctx, ~0 );
	 _tnl_invalidate_vertices( ctx, ~0 );
	 mmesa->vertex_size = 0;
	 mmesa->NewGLState |= (_MGA_NEW_RENDERSTATE |
			       _MGA_NEW_RASTERSETUP);
         if (MGA_DEBUG & DEBUG_VERBOSE_FALLBACK) {
            fprintf(stderr, "MGA end rasterization fallback: 0x%x %s\n",
                    bit, getFallbackString(bit));
         }
      }
   }
}


void mgaDDInitTriFuncs( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   static int firsttime = 1;
   if (firsttime) {
      init_rast_tab();
      firsttime = 0;
   }

   mmesa->RenderIndex = ~0;
	
   tnl->Driver.Render.Start              = mgaRenderStart;
   tnl->Driver.Render.Finish             = mgaRenderFinish; 
   tnl->Driver.Render.PrimitiveNotify    = mgaRenderPrimitive;
   tnl->Driver.Render.ResetLineStipple   = _swrast_ResetLineStipple;
   tnl->Driver.Render.BuildVertices      = mgaBuildVertices;
   tnl->Driver.Render.CopyPV             = _tnl_copy_pv;
   tnl->Driver.Render.Interp             = _tnl_interp;
}
