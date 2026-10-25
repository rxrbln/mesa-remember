/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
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
 * GARETH HUGHES BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *	Leif Delgass <ldelgass@retinalburn.net>
 *	José Fonseca <j_r_fonseca@yahoo.co.uk>
 */

#include "main/glheader.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "main/state.h"
#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"
#include "tnl/t_vertex.h"

#include "i128_context.h"
#include "i128_ioctl.h"
#include "i128_state.h"
#include "i128_tris.h"
#include "i128_vb.h"

static void i128RenderPrimitive( struct gl_context *ctx, GLenum prim );

/***********************************************************************
 *                    Triangle packet emission                         *
 ***********************************************************************/

/* Packet header lengths are 16 bit */
#define I128_PKT_MAX_NDW	0xffff

/*
 * Room for ndw dwords of vertices in the open triangle packet, opening one
 * behind the dirty state first.  Returns NULL if nothing can be drawn
 * (no render target, empty scissor, buffers exceeding video memory).
 */
static GLuint *i128AllocTriangles( i128ContextPtr mmesa, GLuint ndw )
{
   struct i128_cmdbuf *cb = &mmesa->cmdbuf;
   const unsigned max_dw = MIN2( I128_CMDBUF_FLUSH_DWORDS,
				 mmesa->i128Screen->max_submit / 4 );
   GLuint *p;

   if ( mmesa->tri_hdr != ~0u &&
	(I128_PKT_NDW( cb->buf[mmesa->tri_hdr] ) + ndw > I128_PKT_MAX_NDW ||
	 cb->used + ndw > max_dw) )
      FLUSH_BATCH( mmesa );

   if ( mmesa->tri_hdr == ~0u ) {
      if ( !mmesa->draw_rb || !mmesa->draw_rb->bo ||
	   !i128EmitHwState( mmesa, ndw + 2 ) )
	 return NULL;
      p = i128_cmdbuf_packet( cb, I128_PKT_TRIANGLES, 1 );
      if ( !p )
	 return NULL;
      p[0] = mmesa->tri_fmt;
      mmesa->tri_hdr = cb->used - 2;
   }

   p = i128_cmdbuf_extend( cb, mmesa->tri_hdr, ndw );
   if ( !p )
      FLUSH_BATCH( mmesa );
   return p;
}

/* Bounds the kernel checks, see drm-uapi/i128_drm.h */
static inline GLboolean i128VertexOk( const i128Vertex *v, GLuint fmt )
{
   if ( !(fabsf( v->f[I128_VTX_X] ) <= 4096.0f) ||
	!(fabsf( v->f[I128_VTX_Y] ) <= 4096.0f) )
      return GL_FALSE;
   if ( (fmt & I128_TRI_W) &&
	!(v->f[I128_VTX_W] >= 1.0f / 65536.0f && v->f[I128_VTX_W] <= 65536.0f) )
      return GL_FALSE;
   if ( (fmt & I128_TRI_UV) &&
	(!(fabsf( v->f[I128_VTX_U] ) <= 32768.0f) ||
	 !(fabsf( v->f[I128_VTX_V] ) <= 32768.0f)) )
      return GL_FALSE;
   return GL_TRUE;
}

/* Z leaves [0, 1] by polygon offset, the depth buffer clamps alike */
static inline GLuint *i128EmitVertex( GLuint *vb, const i128Vertex *v,
				      GLuint fmt, const GLfloat *uv_bias )
{
   *vb++ = v->ui[I128_VTX_X];
   *vb++ = v->ui[I128_VTX_Y];
   *(GLfloat *) vb++ = CLAMP( v->f[I128_VTX_Z], 0.0f, 1.0f );
   if ( fmt & I128_TRI_W )
      *vb++ = v->ui[I128_VTX_W];
   *vb++ = v->ui[I128_VTX_C];
   if ( fmt & I128_TRI_S )
      *vb++ = v->ui[I128_VTX_S];
   if ( fmt & I128_TRI_UV ) {
      *(GLfloat *) vb++ = v->f[I128_VTX_U] - uv_bias[0];
      *(GLfloat *) vb++ = v->f[I128_VTX_V] - uv_bias[1];
   }
   return vb;
}

static GLuint i128VertexDwords( GLuint fmt )
{
   return 4 + !!(fmt & I128_TRI_W) + !!(fmt & I128_TRI_S) +
	  2 * !!(fmt & I128_TRI_UV);
}

/* Half a texel of the level the engine picks per pixel, estimated from the
 * triangle's texel to pixel ratio as GL's lambda (exact for constant scale)
 */
static void i128MipBias( const i128ContextPtr mmesa, const i128Vertex *v0,
			 const i128Vertex *v1, const i128Vertex *v2,
			 GLfloat *bias )
{
   const GLfloat w = 1 << mmesa->uv_log2[0], h = 1 << mmesa->uv_log2[1];
   const GLfloat dx1 = v1->f[I128_VTX_X] - v0->f[I128_VTX_X];
   const GLfloat dy1 = v1->f[I128_VTX_Y] - v0->f[I128_VTX_Y];
   const GLfloat dx2 = v2->f[I128_VTX_X] - v0->f[I128_VTX_X];
   const GLfloat dy2 = v2->f[I128_VTX_Y] - v0->f[I128_VTX_Y];
   const GLfloat ds1 = (v1->f[I128_VTX_U] - v0->f[I128_VTX_U]) * w;
   const GLfloat ds2 = (v2->f[I128_VTX_U] - v0->f[I128_VTX_U]) * w;
   const GLfloat dt1 = (v1->f[I128_VTX_V] - v0->f[I128_VTX_V]) * h;
   const GLfloat dt2 = (v2->f[I128_VTX_V] - v0->f[I128_VTX_V]) * h;
   const GLfloat det = dx1 * dy2 - dx2 * dy1;
   const GLfloat sx = ds1 * dy2 - ds2 * dy1, tx = dt1 * dy2 - dt2 * dy1;
   const GLfloat sy = ds2 * dx1 - ds1 * dx2, ty = dt2 * dx1 - dt1 * dx2;
   GLfloat rho2;
   int level;

   bias[0] = mmesa->uv_bias[0];
   bias[1] = mmesa->uv_bias[1];
   if ( det == 0.0f )
      return;
   rho2 = MAX2( sx * sx + tx * tx, sy * sy + ty * ty ) / (det * det);
   /* floor(2 lambda), halved after rounding for the nearest level */
   level = ilogbf( mmesa->uv_mip_linear ? rho2 : 2.0f * rho2 );
   if ( level <= 0 || level == FP_ILOGBNAN )
      return;
   level = MIN2( level / 2, mmesa->uv_max_level );
   bias[0] = 0.5f / (1 << MAX2( mmesa->uv_log2[0] - level, 0 ));
   bias[1] = 0.5f / (1 << MAX2( mmesa->uv_log2[1] - level, 0 ));
}

static void i128_fallback_tri( i128ContextPtr mmesa, i128Vertex *v0,
			       i128Vertex *v1, i128Vertex *v2 );

static void i128_draw_triangle( i128ContextPtr mmesa,
				i128Vertex *v0, i128Vertex *v1, i128Vertex *v2 )
{
   const GLuint fmt = mmesa->tri_fmt;
   const GLfloat *uv_bias = mmesa->uv_bias;
   GLfloat mip_bias[2];
   GLuint *vb;

   if ( mmesa->cull_all )
      return;

   if ( !i128VertexOk( v0, fmt ) || !i128VertexOk( v1, fmt ) ||
	!i128VertexOk( v2, fmt ) ) {
      i128_fallback_tri( mmesa, v0, v1, v2 );
      return;
   }

   vb = i128AllocTriangles( mmesa, 3 * i128VertexDwords( fmt ) );
   if ( !vb )
      return;
   if ( mmesa->uv_max_level && (fmt & I128_TRI_UV) ) {
      i128MipBias( mmesa, v0, v1, v2, mip_bias );
      uv_bias = mip_bias;
   }
   vb = i128EmitVertex( vb, v0, fmt, uv_bias );
   vb = i128EmitVertex( vb, v1, fmt, uv_bias );
   i128EmitVertex( vb, v2, fmt, uv_bias );
}

static void i128_draw_quad( i128ContextPtr mmesa,
			    i128Vertex *v0, i128Vertex *v1,
			    i128Vertex *v2, i128Vertex *v3 )
{
   i128_draw_triangle( mmesa, v0, v1, v3 );
   i128_draw_triangle( mmesa, v1, v2, v3 );
}

/* Points and lines are drawn as triangles regardless of polygon culling */
static void i128_draw_quad_nocull( i128ContextPtr mmesa,
				   i128Vertex *v0, i128Vertex *v1,
				   i128Vertex *v2, i128Vertex *v3 )
{
   const GLboolean cull_all = mmesa->cull_all;
   const GLuint ctrl = mmesa->setup.ctrl_3d;

   if ( ctrl & I128_TC_BCE ) {
      FLUSH_BATCH( mmesa );
      mmesa->setup.ctrl_3d &= ~I128_TC_BCE;
      mmesa->dirty |= I128_UPLOAD_CONTEXT;
   }
   mmesa->cull_all = GL_FALSE;
   i128_draw_quad( mmesa, v0, v1, v2, v3 );
   mmesa->cull_all = cull_all;
   if ( ctrl & I128_TC_BCE ) {
      FLUSH_BATCH( mmesa );
      mmesa->setup.ctrl_3d = ctrl;
      mmesa->dirty |= I128_UPLOAD_CONTEXT;
   }
}

static void i128_draw_point( i128ContextPtr mmesa, i128Vertex *v0 )
{
   const GLfloat sz = 0.5f * CLAMP( mmesa->glCtx.Point.Size,
				    mmesa->glCtx.Const.MinPointSize,
				    mmesa->glCtx.Const.MaxPointSize );
   i128Vertex v[4];
   unsigned i;

   for ( i = 0 ; i < 4 ; i++ ) {
      v[i] = *v0;
      v[i].f[I128_VTX_X] += (i == 1 || i == 2) ? sz : -sz;
      v[i].f[I128_VTX_Y] += (i >= 2) ? sz : -sz;
   }
   i128_draw_quad_nocull( mmesa, &v[0], &v[1], &v[2], &v[3] );
}

/* A line as a quad of the line width across its minor axis */
static void i128_draw_line( i128ContextPtr mmesa, i128Vertex *v0,
			    i128Vertex *v1 )
{
   const GLfloat width = CLAMP( mmesa->glCtx.Line.Width,
				mmesa->glCtx.Const.MinLineWidth,
				mmesa->glCtx.Const.MaxLineWidth );
   const GLfloat dx = v0->f[I128_VTX_X] - v1->f[I128_VTX_X];
   const GLfloat dy = v0->f[I128_VTX_Y] - v1->f[I128_VTX_Y];
   GLfloat ix = width * 0.5f, iy = 0.0f;
   i128Vertex v[4];

   if ( dx * dx > dy * dy ) {
      iy = ix;
      ix = 0.0f;
   }

   v[0] = *v0; v[1] = *v1; v[2] = *v1; v[3] = *v0;
   v[0].f[I128_VTX_X] -= ix; v[0].f[I128_VTX_Y] -= iy;
   v[1].f[I128_VTX_X] -= ix; v[1].f[I128_VTX_Y] -= iy;
   v[2].f[I128_VTX_X] += ix; v[2].f[I128_VTX_Y] += iy;
   v[3].f[I128_VTX_X] += ix; v[3].f[I128_VTX_Y] += iy;
   i128_draw_quad_nocull( mmesa, &v[0], &v[1], &v[2], &v[3] );
}

/***********************************************************************
 *          Macros for t_dd_tritmp.h to draw basic primitives          *
 ***********************************************************************/

#define TRI( a, b, c )				\
do {						\
   if (DO_FALLBACK)				\
      mmesa->draw_tri( mmesa, a, b, c );	\
   else						\
      i128_draw_triangle( mmesa, a, b, c );	\
} while (0)

#define QUAD( a, b, c, d )			\
do {						\
   if (DO_FALLBACK) {				\
      mmesa->draw_tri( mmesa, a, b, d );	\
      mmesa->draw_tri( mmesa, b, c, d );	\
   } else {					\
      i128_draw_quad( mmesa, a, b, c, d );	\
   }						\
} while (0)

#define LINE( v0, v1 )				\
do {						\
   if (DO_FALLBACK)				\
      mmesa->draw_line( mmesa, v0, v1 );	\
   else						\
      i128_draw_line( mmesa, v0, v1 );		\
} while (0)

#define POINT( v0 )				\
do {						\
   if (DO_FALLBACK)				\
      mmesa->draw_point( mmesa, v0 );		\
   else						\
      i128_draw_point( mmesa, v0 );		\
} while (0)


/***********************************************************************
 *              Fallback to swrast for basic primitives                *
 ***********************************************************************/

/* This code is hit only when a mix of accelerated and unaccelerated
 * primitives are being drawn, and only for the unaccelerated
 * primitives.
 */

static void
i128_fallback_tri( i128ContextPtr mmesa,
		   i128Vertex *v0, i128Vertex *v1, i128Vertex *v2 )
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
i128_fallback_line( i128ContextPtr mmesa, i128Vertex *v0, i128Vertex *v1 )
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
i128_fallback_point( i128ContextPtr mmesa, i128Vertex *v0 )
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

#define I128_UNFILLED_BIT	0x1
#define I128_OFFSET_BIT		0x2
#define I128_TWOSIDE_BIT	0x4
#define I128_FLAT_BIT		0x8
#define I128_FALLBACK_BIT	0x10
#define I128_MAX_TRIFUNC	0x20

static struct {
   tnl_points_func	points;
   tnl_line_func	line;
   tnl_triangle_func	triangle;
   tnl_quad_func	quad;
} rast_tab[I128_MAX_TRIFUNC];

#define DO_FALLBACK (IND & I128_FALLBACK_BIT)
#define DO_OFFSET   (IND & I128_OFFSET_BIT)
#define DO_UNFILLED (IND & I128_UNFILLED_BIT)
#define DO_TWOSIDE  (IND & I128_TWOSIDE_BIT)
#define DO_FLAT     (IND & I128_FLAT_BIT)
#define DO_TRI       1
#define DO_QUAD      1
#define DO_LINE      1
#define DO_POINTS    1
#define DO_FULL_QUAD 1

#define HAVE_BACK_COLORS  0
#define HAVE_SPEC         1
#define HAVE_HW_FLATSHADE 0
#define VERTEX i128Vertex
#define TAB rast_tab

/* Vertex Z is in [0, 1], the template scales the units by _MRD */
#define DEPTH_SCALE 1.0
#define UNFILLED_TRI unfilled_tri
#define UNFILLED_QUAD unfilled_quad
#define VERT_X(_v) (_v)->f[I128_VTX_X]
#define VERT_Y(_v) (_v)->f[I128_VTX_Y]
#define VERT_Z(_v) (_v)->f[I128_VTX_Z]
#define AREA_IS_CCW( a ) (a > 0)
#define GET_VERTEX(e) (mmesa->verts + (e * mmesa->vertex_size * sizeof(int)))

/* Diffuse BGRA, specular BGR in little-endian dwords */
#define VERT_SET_RGBA( v, c )						\
do {									\
   UNCLAMPED_FLOAT_TO_UBYTE( (v)->ub4[I128_VTX_C][2], (c)[0] );		\
   UNCLAMPED_FLOAT_TO_UBYTE( (v)->ub4[I128_VTX_C][1], (c)[1] );		\
   UNCLAMPED_FLOAT_TO_UBYTE( (v)->ub4[I128_VTX_C][0], (c)[2] );		\
   UNCLAMPED_FLOAT_TO_UBYTE( (v)->ub4[I128_VTX_C][3], (c)[3] );		\
} while (0)

#define VERT_COPY_RGBA( v0, v1 ) (v0)->ui[I128_VTX_C] = (v1)->ui[I128_VTX_C]

#define VERT_SET_SPEC( v, c )						\
do {									\
   UNCLAMPED_FLOAT_TO_UBYTE( (v)->ub4[I128_VTX_S][2], (c)[0] );		\
   UNCLAMPED_FLOAT_TO_UBYTE( (v)->ub4[I128_VTX_S][1], (c)[1] );		\
   UNCLAMPED_FLOAT_TO_UBYTE( (v)->ub4[I128_VTX_S][0], (c)[2] );		\
} while (0)

#define VERT_COPY_SPEC( v0, v1 )					\
do {									\
   (v0)->ub4[I128_VTX_S][0] = (v1)->ub4[I128_VTX_S][0];			\
   (v0)->ub4[I128_VTX_S][1] = (v1)->ub4[I128_VTX_S][1];			\
   (v0)->ub4[I128_VTX_S][2] = (v1)->ub4[I128_VTX_S][2];			\
} while (0)

#define VERT_SAVE_RGBA( idx )    color[idx] = v[idx]->ui[I128_VTX_C]
#define VERT_RESTORE_RGBA( idx ) v[idx]->ui[I128_VTX_C] = color[idx]
#define VERT_SAVE_SPEC( idx )    spec[idx] = v[idx]->ui[I128_VTX_S]
#define VERT_RESTORE_SPEC( idx ) v[idx]->ui[I128_VTX_S] = spec[idx]

#define LOCAL_VARS(n)					\
   i128ContextPtr mmesa = I128_CONTEXT(ctx);		\
   GLuint color[n] = { 0 };				\
   GLuint spec[n] = { 0 };				\
   (void) color; (void) spec;

/***********************************************************************
 *            Functions to draw basic unfilled primitives              *
 ***********************************************************************/

#define RASTERIZE(x) if (mmesa->hw_primitive != x) \
                        i128RasterPrimitive( ctx, x )
#define RENDER_PRIMITIVE mmesa->render_primitive
#define IND I128_FALLBACK_BIT
#define TAG(x) x
#include "tnl_dd/t_dd_unfilled.h"
#undef IND

/***********************************************************************
 *                 Functions to draw GL primitives                     *
 ***********************************************************************/

#define IND (0)
#define TAG(x) x
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_OFFSET_BIT)
#define TAG(x) x##_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_TWOSIDE_BIT)
#define TAG(x) x##_twoside
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_TWOSIDE_BIT|I128_OFFSET_BIT)
#define TAG(x) x##_twoside_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_UNFILLED_BIT)
#define TAG(x) x##_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_OFFSET_BIT|I128_UNFILLED_BIT)
#define TAG(x) x##_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_TWOSIDE_BIT|I128_UNFILLED_BIT)
#define TAG(x) x##_twoside_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_TWOSIDE_BIT|I128_OFFSET_BIT|I128_UNFILLED_BIT)
#define TAG(x) x##_twoside_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_FALLBACK_BIT)
#define TAG(x) x##_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_OFFSET_BIT|I128_FALLBACK_BIT)
#define TAG(x) x##_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_TWOSIDE_BIT|I128_FALLBACK_BIT)
#define TAG(x) x##_twoside_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_TWOSIDE_BIT|I128_OFFSET_BIT|I128_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_UNFILLED_BIT|I128_FALLBACK_BIT)
#define TAG(x) x##_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_OFFSET_BIT|I128_UNFILLED_BIT|I128_FALLBACK_BIT)
#define TAG(x) x##_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_TWOSIDE_BIT|I128_UNFILLED_BIT|I128_FALLBACK_BIT)
#define TAG(x) x##_twoside_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_TWOSIDE_BIT|I128_OFFSET_BIT|I128_UNFILLED_BIT|I128_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_FLAT_BIT)
#define TAG(x) x##_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_OFFSET_BIT|I128_FLAT_BIT)
#define TAG(x) x##_offset_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_TWOSIDE_BIT|I128_FLAT_BIT)
#define TAG(x) x##_twoside_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_TWOSIDE_BIT|I128_OFFSET_BIT|I128_FLAT_BIT)
#define TAG(x) x##_twoside_offset_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_UNFILLED_BIT|I128_FLAT_BIT)
#define TAG(x) x##_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_OFFSET_BIT|I128_UNFILLED_BIT|I128_FLAT_BIT)
#define TAG(x) x##_offset_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_TWOSIDE_BIT|I128_UNFILLED_BIT|I128_FLAT_BIT)
#define TAG(x) x##_twoside_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_TWOSIDE_BIT|I128_OFFSET_BIT|I128_UNFILLED_BIT|I128_FLAT_BIT)
#define TAG(x) x##_twoside_offset_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_FALLBACK_BIT|I128_FLAT_BIT)
#define TAG(x) x##_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_OFFSET_BIT|I128_FALLBACK_BIT|I128_FLAT_BIT)
#define TAG(x) x##_offset_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_TWOSIDE_BIT|I128_FALLBACK_BIT|I128_FLAT_BIT)
#define TAG(x) x##_twoside_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_TWOSIDE_BIT|I128_OFFSET_BIT|I128_FALLBACK_BIT|I128_FLAT_BIT)
#define TAG(x) x##_twoside_offset_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_UNFILLED_BIT|I128_FALLBACK_BIT|I128_FLAT_BIT)
#define TAG(x) x##_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_OFFSET_BIT|I128_UNFILLED_BIT|I128_FALLBACK_BIT|I128_FLAT_BIT)
#define TAG(x) x##_offset_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_TWOSIDE_BIT|I128_UNFILLED_BIT|I128_FALLBACK_BIT|I128_FLAT_BIT)
#define TAG(x) x##_twoside_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (I128_TWOSIDE_BIT|I128_OFFSET_BIT|I128_UNFILLED_BIT|I128_FALLBACK_BIT|I128_FLAT_BIT)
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

#define VERT(x) (i128Vertex *)(vertptr + ((x)*vertex_size*sizeof(int)))
#define RENDER_POINTS( start, count )		\
   for ( ; start < count ; start++)		\
      i128_draw_point( mmesa, VERT(ELT(start)) );
#define RENDER_LINE( v0, v1 ) \
   i128_draw_line( mmesa, VERT(v0), VERT(v1) )
#define RENDER_TRI( v0, v1, v2 )  \
   i128_draw_triangle( mmesa, VERT(v0), VERT(v1), VERT(v2) )
#define RENDER_QUAD( v0, v1, v2, v3 ) \
   i128_draw_quad( mmesa, VERT(v0), VERT(v1), VERT(v2), VERT(v3) )
#define INIT(x) i128RenderPrimitive( ctx, x )
#undef LOCAL_VARS
#define LOCAL_VARS						\
    i128ContextPtr mmesa = I128_CONTEXT(ctx);			\
    GLubyte *vertptr = (GLubyte *)mmesa->verts;			\
    const GLuint vertex_size = mmesa->vertex_size;		\
    const GLuint * const elt = TNL_CONTEXT(ctx)->vb.Elts;	\
    (void) elt;
#define RESET_STIPPLE
#define RESET_OCCLUSION
#define PRESERVE_VB_DEFS
#define ELT(x) x
#define TAG(x) i128_##x##_verts
#include "tnl/t_vb_rendertmp.h"
#undef ELT
#undef TAG
#define TAG(x) i128_##x##_elts
#define ELT(x) elt[x]
#include "tnl/t_vb_rendertmp.h"


/**********************************************************************/
/*                   Render clipped primitives                        */
/**********************************************************************/

static void i128RenderClippedPoly( struct gl_context *ctx, const GLuint *elts,
				   GLuint n )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);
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

static void i128FastRenderClippedPoly( struct gl_context *ctx,
				       const GLuint *elts, GLuint n )
{
   i128ContextPtr mmesa = I128_CONTEXT( ctx );
   const GLuint vertex_size = mmesa->vertex_size;
   GLubyte *vertptr = (GLubyte *)mmesa->verts;
   i128Vertex *start = VERT(elts[0]);
   GLuint i;

   for (i = 2 ; i < n ; i++)
      i128_draw_triangle( mmesa, VERT(elts[i-1]), VERT(elts[i]), start );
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
#define TRI_FALLBACK (DD_TRI_SMOOTH | DD_TRI_STIPPLE)
#define ANY_FALLBACK_FLAGS (POINT_FALLBACK|LINE_FALLBACK|TRI_FALLBACK)
#define ANY_RASTER_FLAGS (DD_FLATSHADE|DD_TRI_LIGHT_TWOSIDE|DD_TRI_OFFSET| \
                          DD_TRI_UNFILLED)

#define _I128_NEW_RENDER_STATE (_NEW_LINE |		\
				_NEW_POINT |		\
				_NEW_POLYGON |		\
				_NEW_LIGHT |		\
				_NEW_PROGRAM |		\
				_NEW_POLYGONSTIPPLE)

static void i128ChooseRenderState( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   i128ContextPtr mmesa = I128_CONTEXT(ctx);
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

   if (flags & (ANY_FALLBACK_FLAGS|ANY_RASTER_FLAGS)) {
      if (flags & DD_TRI_LIGHT_TWOSIDE)    index |= I128_TWOSIDE_BIT;
      if (flags & DD_TRI_OFFSET)	   index |= I128_OFFSET_BIT;
      if (flags & DD_TRI_UNFILLED)	   index |= I128_UNFILLED_BIT;
      if (flags & DD_FLATSHADE)		   index |= I128_FLAT_BIT;

      mmesa->draw_point = i128_draw_point;
      mmesa->draw_line = i128_draw_line;
      mmesa->draw_tri = i128_draw_triangle;

      /* Hook in fallbacks for specific primitives.
       */
      if (flags & ANY_FALLBACK_FLAGS) {
	 if (flags & POINT_FALLBACK)
	    mmesa->draw_point = i128_fallback_point;
	 if (flags & LINE_FALLBACK)
	    mmesa->draw_line = i128_fallback_line;
	 if (flags & TRI_FALLBACK)
	    mmesa->draw_tri = i128_fallback_tri;
	 index |= I128_FALLBACK_BIT;
      }
   }

   if (mmesa->RenderIndex != index) {
      mmesa->RenderIndex = index;

      tnl->Driver.Render.Points = rast_tab[index].points;
      tnl->Driver.Render.Line = rast_tab[index].line;
      tnl->Driver.Render.Triangle = rast_tab[index].triangle;
      tnl->Driver.Render.Quad = rast_tab[index].quad;

      if (index == 0) {
	 tnl->Driver.Render.PrimTabVerts = i128_render_tab_verts;
	 tnl->Driver.Render.PrimTabElts = i128_render_tab_elts;
	 tnl->Driver.Render.ClippedLine = line; /* from tritmp.h */
	 tnl->Driver.Render.ClippedPolygon = i128FastRenderClippedPoly;
      } else {
	 tnl->Driver.Render.PrimTabVerts = _tnl_render_tab_verts;
	 tnl->Driver.Render.PrimTabElts = _tnl_render_tab_elts;
	 tnl->Driver.Render.ClippedLine = _tnl_RenderClippedLine;
	 tnl->Driver.Render.ClippedPolygon = i128RenderClippedPoly;
      }
   }
}

/**********************************************************************/
/*                 Validate state at pipeline start                   */
/**********************************************************************/

static void i128RunPipeline( struct gl_context *ctx )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);

   i128PrepareRender( mmesa );
   i128DDValidateState( ctx );

   if (!mmesa->Fallback && mmesa->NewGLState) {
      if (mmesa->NewGLState & _I128_NEW_RENDER_STATE)
	 i128ChooseRenderState( ctx );
      mmesa->NewGLState = 0;
   }

   _tnl_run_pipeline( ctx );
}

/**********************************************************************/
/*                 High level hooks for t_vb_render.c                 */
/**********************************************************************/

static const GLenum reduced_prim[GL_POLYGON+1] = {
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

/* All primitives are triangles in the same packet */
void i128RasterPrimitive( struct gl_context *ctx, GLuint prim )
{
   I128_CONTEXT(ctx)->hw_primitive = prim;
}

static void i128RenderPrimitive( struct gl_context *ctx, GLenum prim )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);

   mmesa->render_primitive = prim;

   if (reduced_prim[prim] == GL_TRIANGLES &&
       (ctx->Polygon.FrontMode != GL_FILL || ctx->Polygon.BackMode != GL_FILL))
      return;

   i128RasterPrimitive( ctx, reduced_prim[prim] );
}

static void i128RenderStart( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);

   /* Projective texture coordinates need the software rasterizer */
   if (!i128SetVertexFormat( ctx )) {
      i128Fallback( ctx, I128_FALLBACK_TEXTURE, GL_TRUE );
      tnl->Driver.Render.Start( ctx );
   }
}

static void i128RenderFinish( struct gl_context *ctx )
{
   if (I128_CONTEXT(ctx)->RenderIndex & I128_FALLBACK_BIT)
      _swrast_flush( ctx );
}

/**********************************************************************/
/*               Manage total rasterization fallbacks                 */
/**********************************************************************/

static const char * const fallbackStrings[] = {
   "Texture mode",
   "glDrawBuffer(GL_FRONT_AND_BACK)",
   "glReadBuffer",
   "glEnable(GL_STENCIL_TEST) without hw stencil buffer",
   "glRenderMode(selection or feedback)",
   "glColorMask (partial)",
   "glBlendEquation (mode != ADD)",
   "glBlendFunc",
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

void i128Fallback( struct gl_context *ctx, GLuint bit, GLboolean mode )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   i128ContextPtr mmesa = I128_CONTEXT(ctx);
   GLuint oldfallback = mmesa->Fallback;

   if (mode) {
      mmesa->Fallback |= bit;
      if (oldfallback == 0) {
	 FLUSH_BATCH( mmesa );
	 _swsetup_Wakeup( ctx );
	 mmesa->RenderIndex = ~0;
	 if (I128_DEBUG & DEBUG_VERBOSE_FALLBACK)
	    fprintf(stderr, "I128 begin rasterization fallback: 0x%x %s\n",
		    bit, getFallbackString(bit));
      }
   } else {
      mmesa->Fallback &= ~bit;
      if (oldfallback == bit) {
	 _swrast_flush( ctx );
	 tnl->Driver.Render.Start = i128RenderStart;
	 tnl->Driver.Render.PrimitiveNotify = i128RenderPrimitive;
	 tnl->Driver.Render.Finish = i128RenderFinish;
	 tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
	 tnl->Driver.Render.CopyPV = _tnl_copy_pv;
	 tnl->Driver.Render.Interp = _tnl_interp;
	 _tnl_invalidate_vertex_state( ctx, ~0 );
	 _tnl_invalidate_vertices( ctx, ~0 );
	 mmesa->vertex_size = 0;
	 mmesa->RenderIndex = ~0;
	 mmesa->NewGLState |= _I128_NEW_RENDER_STATE;
	 if (I128_DEBUG & DEBUG_VERBOSE_FALLBACK)
	    fprintf(stderr, "I128 end rasterization fallback: 0x%x %s\n",
		    bit, getFallbackString(bit));
      }
   }
}

/**********************************************************************/
/*                            Initialization.                         */
/**********************************************************************/

void i128InitTriFuncs( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   i128ContextPtr mmesa = I128_CONTEXT(ctx);
   static int firsttime = 1;

   if (firsttime) {
      init_rast_tab();
      firsttime = 0;
   }

   mmesa->RenderIndex = ~0;

   tnl->Driver.RunPipeline = i128RunPipeline;
   tnl->Driver.Render.Start = i128RenderStart;
   tnl->Driver.Render.Finish = i128RenderFinish;
   tnl->Driver.Render.PrimitiveNotify = i128RenderPrimitive;
   tnl->Driver.Render.ResetLineStipple = _swrast_ResetLineStipple;
   tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
   tnl->Driver.Render.CopyPV = _tnl_copy_pv;
   tnl->Driver.Render.Interp = _tnl_interp;
}
