/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright 2026 René Rebe <rene@exactco.de>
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

#include <math.h>
#include <string.h>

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

#include "verite_context.h"
#include "verite_ioctl.h"
#include "verite_state.h"
#include "verite_tris.h"
#include "verite_vb.h"

static void veriteRenderPrimitive( struct gl_context *ctx, GLenum prim );

/***********************************************************************
 *                    Primitive packet emission                        *
 ***********************************************************************/

/* Packet header lengths are 16 bit */
#define VERITE_PKT_MAX_NDW	0xffff

/* Vertices of one strip or fan packet, even to keep the strip parity */
#define VERITE_MAX_LIST_VERTS	1024

/*
 * Room for ndw dwords of vertices in a primitive packet of the given type
 * behind the dirty state.  Triangles are appended to an open triangle
 * packet, strips and fans start a new packet with the format dword.
 * Returns NULL if nothing can be drawn (no render target, empty scissor,
 * buffers exceeding video memory).
 */
static GLuint *veriteAllocPrims( veriteContextPtr vmesa, GLuint type, GLuint ndw )
{
   struct verite_cmdbuf *cb = &vmesa->cmdbuf;
   const unsigned max_dw = MIN2( VERITE_CMDBUF_FLUSH_DWORDS,
				 vmesa->veriteScreen->max_submit / 4 );
   GLuint *p;

   if ( vmesa->prim_hdr != ~0u &&
	(type != VERITE_PKT_TRIANGLES ||
	 VERITE_PKT_TYPE( cb->buf[vmesa->prim_hdr] ) != VERITE_PKT_TRIANGLES ||
	 VERITE_PKT_NDW( cb->buf[vmesa->prim_hdr] ) + ndw > VERITE_PKT_MAX_NDW ||
	 cb->used + ndw > max_dw) )
      FLUSH_BATCH( vmesa );

   if ( vmesa->prim_hdr == ~0u ) {
      if ( !vmesa->draw_rb || !vmesa->draw_rb->bo ||
	   !veriteEmitHwState( vmesa, ndw + 2 ) )
	 return NULL;
      p = verite_cmdbuf_packet( cb, type, 1 );
      if ( !p )
	 return NULL;
      p[0] = vmesa->vtx_fmt;
      vmesa->prim_hdr = cb->used - 2;
   }

   p = verite_cmdbuf_extend( cb, vmesa->prim_hdr, ndw );
   if ( !p || type != VERITE_PKT_TRIANGLES )
      FLUSH_BATCH( vmesa );
   return p;
}

/* Window coordinates the microcode handles, positive perspective terms */
static inline GLboolean veriteVertexOk( const veriteVertex *v, GLuint emit )
{
   if ( !(fabsf( v->f[VERITE_VTX_X] ) < VERITE_MAX_COORD) ||
	!(fabsf( v->f[VERITE_VTX_Y] ) < VERITE_MAX_COORD) )
      return GL_FALSE;
   if ( (emit & VERITE_EMIT_UV) && !(v->f[VERITE_VTX_W] > 0.0f) )
      return GL_FALSE;
   if ( (emit & VERITE_EMIT_PROJ) && !(v->f[VERITE_VTX_Q] > 0.0f) )
      return GL_FALSE;
   return GL_TRUE;
}

/* Perspective term of a vertex: 1/w, times q of projective coordinates */
static inline GLfloat veriteVertexQ( const veriteVertex *v, GLuint emit )
{
   if ( emit & VERITE_EMIT_PROJ )
      return v->f[VERITE_VTX_W] * v->f[VERITE_VTX_Q];
   return v->f[VERITE_VTX_W];
}

/*
 * One packet vertex: [R G B | R A G B] [F] X Y [Z] [U V Q], colours and
 * fog 0 ... 255, Z 0 ... 65535.  The microcode multiplies U and V by Q and
 * divides by the interpolated Q, so Q may be scaled per primitive (to at
 * most 1.0 for the precision of the microcode).
 */
static inline GLfloat *veriteEmitVertex( GLfloat *out, const veriteVertex *v,
					 GLuint emit, GLfloat qscale )
{
   GLuint r = v->ub4[VERITE_VTX_C][0];
   GLuint g = v->ub4[VERITE_VTX_C][1];
   GLuint b = v->ub4[VERITE_VTX_C][2];

   if ( emit & VERITE_EMIT_SPEC ) {
      r = MIN2( r + v->ub4[VERITE_VTX_S][0], 255 );
      g = MIN2( g + v->ub4[VERITE_VTX_S][1], 255 );
      b = MIN2( b + v->ub4[VERITE_VTX_S][2], 255 );
   }
   if ( emit & VERITE_EMIT_WHITE )
      r = g = b = 255;

   *out++ = (GLfloat) r;
   if ( emit & VERITE_EMIT_ALPHA )
      *out++ = (emit & VERITE_EMIT_OPAQUE) ? 255.0f :
	       (GLfloat) v->ub4[VERITE_VTX_C][3];
   *out++ = (GLfloat) g;
   *out++ = (GLfloat) b;

   if ( emit & VERITE_EMIT_FOG )
      *out++ = (GLfloat) v->ub4[VERITE_VTX_S][VERITE_VTX_FOG_BYTE];

   *out++ = v->f[VERITE_VTX_X];
   *out++ = v->f[VERITE_VTX_Y];

   /* Z leaves [0, 1] by polygon offset, the depth buffer clamps alike */
   if ( emit & VERITE_EMIT_Z )
      *out++ = CLAMP( v->f[VERITE_VTX_Z], 0.0f, 1.0f ) * 65535.0f;

   if ( emit & VERITE_EMIT_UV ) {
      if ( emit & VERITE_EMIT_PROJ ) {
	 const GLfloat q = v->f[VERITE_VTX_Q];

	 *out++ = v->f[VERITE_VTX_U] / q;
	 *out++ = v->f[VERITE_VTX_V] / q;
      } else {
	 *out++ = v->f[VERITE_VTX_U];
	 *out++ = v->f[VERITE_VTX_V];
      }
      *out++ = veriteVertexQ( v, emit ) * qscale;
   }
   return out;
}

static void verite_fallback_tri( veriteContextPtr vmesa, veriteVertex *v0,
				 veriteVertex *v1, veriteVertex *v2 );

/*
 * Mipmap level for a primitive from the texel to pixel area ratio (no LOD
 * unit; GL_LINEAR between levels becomes the nearest level).  A level
 * change closes the open primitive packet and re-emits the texture state.
 */
static void verite_choose_level( veriteContextPtr vmesa, const veriteVertex *v0,
				 const veriteVertex *v1, const veriteVertex *v2 )
{
   veriteTexObjPtr t = vmesa->CurrentTexObj;
   GLfloat ex, ey, fx, fy, eu, ev, fu, fv, apix, atex, lambda;
   GLuint mode;
   GLint level;

   if ( !vmesa->tex_mip || !t )
      return;

   ex = v1->f[VERITE_VTX_X] - v0->f[VERITE_VTX_X];
   ey = v1->f[VERITE_VTX_Y] - v0->f[VERITE_VTX_Y];
   fx = v2->f[VERITE_VTX_X] - v0->f[VERITE_VTX_X];
   fy = v2->f[VERITE_VTX_Y] - v0->f[VERITE_VTX_Y];
   apix = fabsf( ex * fy - ey * fx );

   eu = (v1->f[VERITE_VTX_U] - v0->f[VERITE_VTX_U]) * vmesa->tex_base_w;
   ev = (v1->f[VERITE_VTX_V] - v0->f[VERITE_VTX_V]) * vmesa->tex_base_h;
   fu = (v2->f[VERITE_VTX_U] - v0->f[VERITE_VTX_U]) * vmesa->tex_base_w;
   fv = (v2->f[VERITE_VTX_V] - v0->f[VERITE_VTX_V]) * vmesa->tex_base_h;
   atex = fabsf( eu * fv - ev * fu );

   if ( !(apix > 0.0f) || !(atex > apix) )
      lambda = 0.0f;
   else
      lambda = 0.5f * log2f( atex / apix );
   lambda = CLAMP( lambda, vmesa->tex_min_lod, vmesa->tex_max_lod );
   /* nearest level with the GL round half down rule: ceil(l + 1/2) - 1 */
   level = CLAMP( (GLint) ceilf( lambda + 0.5f ) - 1, 0,
		  t->lastLevel - t->firstLevel );

   mode = (vmesa->src_mode & ~VERITE_SRC_FILTER) |
	  (lambda > 0.0f ? vmesa->tex_min_linear : vmesa->tex_mag_linear);
   level += t->firstLevel;
   if ( t->level == level && vmesa->src_mode == mode )
      return;
   t->level = level;
   vmesa->src_mode = mode;
   vmesa->prim_hdr = ~0u;
   vmesa->dirty |= VERITE_UPLOAD_TEXTURE;
}

static void verite_draw_triangle( veriteContextPtr vmesa,
				  veriteVertex *v0, veriteVertex *v1,
				  veriteVertex *v2 )
{
   const GLuint emit = vmesa->emit;
   GLfloat qscale = 1.0f;
   GLfloat *vb;

   if ( vmesa->cull_mask ) {
      const GLfloat ex = v0->f[VERITE_VTX_X] - v2->f[VERITE_VTX_X];
      const GLfloat ey = v0->f[VERITE_VTX_Y] - v2->f[VERITE_VTX_Y];
      const GLfloat fx = v1->f[VERITE_VTX_X] - v2->f[VERITE_VTX_X];
      const GLfloat fy = v1->f[VERITE_VTX_Y] - v2->f[VERITE_VTX_Y];
      const GLuint back = (ex * fy - ey * fx > 0.0f) ^
			  _mesa_polygon_get_front_bit( &vmesa->glCtx );

      if ( vmesa->cull_mask & (back ? 0x2 : 0x1) )
	 return;
   }

   if ( !veriteVertexOk( v0, emit ) || !veriteVertexOk( v1, emit ) ||
	!veriteVertexOk( v2, emit ) ) {
      verite_fallback_tri( vmesa, v0, v1, v2 );
      return;
   }

   verite_choose_level( vmesa, v0, v1, v2 );
   vb = (GLfloat *) veriteAllocPrims( vmesa, VERITE_PKT_TRIANGLES,
				      3 * vmesa->vtx_words );
   if ( !vb )
      return;
   if ( emit & VERITE_EMIT_UV )
      qscale = 1.0f / MAX3( veriteVertexQ( v0, emit ), veriteVertexQ( v1, emit ),
			    veriteVertexQ( v2, emit ) );
   vb = veriteEmitVertex( vb, v0, emit, qscale );
   vb = veriteEmitVertex( vb, v1, emit, qscale );
   veriteEmitVertex( vb, v2, emit, qscale );
}

static void verite_draw_quad( veriteContextPtr vmesa,
			      veriteVertex *v0, veriteVertex *v1,
			      veriteVertex *v2, veriteVertex *v3 )
{
   verite_draw_triangle( vmesa, v0, v1, v3 );
   verite_draw_triangle( vmesa, v1, v2, v3 );
}

/* Points and lines are drawn as triangles regardless of polygon culling */
static void verite_draw_quad_nocull( veriteContextPtr vmesa,
				     veriteVertex *v0, veriteVertex *v1,
				     veriteVertex *v2, veriteVertex *v3 )
{
   const GLuint cull_mask = vmesa->cull_mask;

   vmesa->cull_mask = 0;
   verite_draw_quad( vmesa, v0, v1, v2, v3 );
   vmesa->cull_mask = cull_mask;
}

static void verite_draw_point( veriteContextPtr vmesa, veriteVertex *v0 )
{
   const GLfloat sz = 0.5f * CLAMP( vmesa->glCtx.Point.Size,
				    vmesa->glCtx.Const.MinPointSize,
				    vmesa->glCtx.Const.MaxPointSize );
   veriteVertex v[4];
   unsigned i;

   for ( i = 0 ; i < 4 ; i++ ) {
      v[i] = *v0;
      v[i].f[VERITE_VTX_X] += (i == 1 || i == 2) ? sz : -sz;
      v[i].f[VERITE_VTX_Y] += (i >= 2) ? sz : -sz;
   }
   verite_draw_quad_nocull( vmesa, &v[0], &v[1], &v[2], &v[3] );
}

/* A line as a quad of the line width across its minor axis */
static void verite_draw_line( veriteContextPtr vmesa, veriteVertex *v0,
			      veriteVertex *v1 )
{
   const GLfloat width = CLAMP( vmesa->glCtx.Line.Width,
				vmesa->glCtx.Const.MinLineWidth,
				vmesa->glCtx.Const.MaxLineWidth );
   const GLfloat dx = v0->f[VERITE_VTX_X] - v1->f[VERITE_VTX_X];
   const GLfloat dy = v0->f[VERITE_VTX_Y] - v1->f[VERITE_VTX_Y];
   GLfloat ix = width * 0.5f, iy = 0.0f;
   veriteVertex v[4];

   if ( dx * dx > dy * dy ) {
      iy = ix;
      ix = 0.0f;
   }

   v[0] = *v0; v[1] = *v1; v[2] = *v1; v[3] = *v0;
   v[0].f[VERITE_VTX_X] -= ix; v[0].f[VERITE_VTX_Y] -= iy;
   v[1].f[VERITE_VTX_X] -= ix; v[1].f[VERITE_VTX_Y] -= iy;
   v[2].f[VERITE_VTX_X] += ix; v[2].f[VERITE_VTX_Y] += iy;
   v[3].f[VERITE_VTX_X] += ix; v[3].f[VERITE_VTX_Y] += iy;
   verite_draw_quad_nocull( vmesa, &v[0], &v[1], &v[2], &v[3] );
}

/***********************************************************************
 *          Macros for t_dd_tritmp.h to draw basic primitives          *
 ***********************************************************************/

#define TRI( a, b, c )				\
do {						\
   if (DO_FALLBACK)				\
      vmesa->draw_tri( vmesa, a, b, c );	\
   else						\
      verite_draw_triangle( vmesa, a, b, c );	\
} while (0)

#define QUAD( a, b, c, d )			\
do {						\
   if (DO_FALLBACK) {				\
      vmesa->draw_tri( vmesa, a, b, d );	\
      vmesa->draw_tri( vmesa, b, c, d );	\
   } else {					\
      verite_draw_quad( vmesa, a, b, c, d );	\
   }						\
} while (0)

#define LINE( v0, v1 )				\
do {						\
   if (DO_FALLBACK)				\
      vmesa->draw_line( vmesa, v0, v1 );	\
   else						\
      verite_draw_line( vmesa, v0, v1 );		\
} while (0)

#define POINT( v0 )				\
do {						\
   if (DO_FALLBACK)				\
      vmesa->draw_point( vmesa, v0 );		\
   else						\
      verite_draw_point( vmesa, v0 );		\
} while (0)


/***********************************************************************
 *              Fallback to swrast for basic primitives                *
 ***********************************************************************/

/* This code is hit only when a mix of accelerated and unaccelerated
 * primitives are being drawn, and only for the unaccelerated
 * primitives.
 */

static void
verite_fallback_tri( veriteContextPtr vmesa,
		   veriteVertex *v0, veriteVertex *v1, veriteVertex *v2 )
{
   struct gl_context *ctx = &vmesa->glCtx;
   SWvertex v[3];

   FLUSH_BATCH( vmesa );
   _swsetup_Translate( ctx, v0, &v[0] );
   _swsetup_Translate( ctx, v1, &v[1] );
   _swsetup_Translate( ctx, v2, &v[2] );
   _swrast_render_start( ctx );
   _swrast_Triangle( ctx, &v[0], &v[1], &v[2] );
   _swrast_render_finish( ctx );
}

static void
verite_fallback_line( veriteContextPtr vmesa, veriteVertex *v0, veriteVertex *v1 )
{
   struct gl_context *ctx = &vmesa->glCtx;
   SWvertex v[2];

   FLUSH_BATCH( vmesa );
   _swsetup_Translate( ctx, v0, &v[0] );
   _swsetup_Translate( ctx, v1, &v[1] );
   _swrast_render_start( ctx );
   _swrast_Line( ctx, &v[0], &v[1] );
   _swrast_render_finish( ctx );
}

static void
verite_fallback_point( veriteContextPtr vmesa, veriteVertex *v0 )
{
   struct gl_context *ctx = &vmesa->glCtx;
   SWvertex v[1];

   FLUSH_BATCH( vmesa );
   _swsetup_Translate( ctx, v0, &v[0] );
   _swrast_render_start( ctx );
   _swrast_Point( ctx, &v[0] );
   _swrast_render_finish( ctx );
}

/***********************************************************************
 *              Build render functions from dd templates               *
 ***********************************************************************/

#define VERITE_UNFILLED_BIT	0x1
#define VERITE_OFFSET_BIT		0x2
#define VERITE_TWOSIDE_BIT	0x4
#define VERITE_FLAT_BIT		0x8
#define VERITE_FALLBACK_BIT	0x10
#define VERITE_MAX_TRIFUNC	0x20

static struct {
   tnl_points_func	points;
   tnl_line_func	line;
   tnl_triangle_func	triangle;
   tnl_quad_func	quad;
} rast_tab[VERITE_MAX_TRIFUNC];

#define DO_FALLBACK (IND & VERITE_FALLBACK_BIT)
#define DO_OFFSET   (IND & VERITE_OFFSET_BIT)
#define DO_UNFILLED (IND & VERITE_UNFILLED_BIT)
#define DO_TWOSIDE  (IND & VERITE_TWOSIDE_BIT)
#define DO_FLAT     (IND & VERITE_FLAT_BIT)
#define DO_TRI       1
#define DO_QUAD      1
#define DO_LINE      1
#define DO_POINTS    1
#define DO_FULL_QUAD 1

#define HAVE_BACK_COLORS  0
#define HAVE_SPEC         1
#define HAVE_HW_FLATSHADE 0
#define VERTEX veriteVertex
#define TAB rast_tab

/* Vertex Z is in [0, 1], the template scales the units by _MRD */
#define DEPTH_SCALE 1.0
#define UNFILLED_TRI unfilled_tri
#define UNFILLED_QUAD unfilled_quad
#define VERT_X(_v) (_v)->f[VERITE_VTX_X]
#define VERT_Y(_v) (_v)->f[VERITE_VTX_Y]
#define VERT_Z(_v) (_v)->f[VERITE_VTX_Z]
#define AREA_IS_CCW( a ) (a > 0)
#define GET_VERTEX(e) (vmesa->verts + (e * vmesa->vertex_size * sizeof(int)))

/* Colour R G B A and specular R G B as bytes in memory order */
#define VERT_SET_RGBA( v, c )						\
do {									\
   UNCLAMPED_FLOAT_TO_UBYTE( (v)->ub4[VERITE_VTX_C][0], (c)[0] );	\
   UNCLAMPED_FLOAT_TO_UBYTE( (v)->ub4[VERITE_VTX_C][1], (c)[1] );	\
   UNCLAMPED_FLOAT_TO_UBYTE( (v)->ub4[VERITE_VTX_C][2], (c)[2] );	\
   UNCLAMPED_FLOAT_TO_UBYTE( (v)->ub4[VERITE_VTX_C][3], (c)[3] );	\
} while (0)

#define VERT_COPY_RGBA( v0, v1 ) (v0)->ui[VERITE_VTX_C] = (v1)->ui[VERITE_VTX_C]

#define VERT_SET_SPEC( v, c )						\
do {									\
   UNCLAMPED_FLOAT_TO_UBYTE( (v)->ub4[VERITE_VTX_S][0], (c)[0] );	\
   UNCLAMPED_FLOAT_TO_UBYTE( (v)->ub4[VERITE_VTX_S][1], (c)[1] );	\
   UNCLAMPED_FLOAT_TO_UBYTE( (v)->ub4[VERITE_VTX_S][2], (c)[2] );	\
} while (0)

#define VERT_COPY_SPEC( v0, v1 )					\
do {									\
   (v0)->ub4[VERITE_VTX_S][0] = (v1)->ub4[VERITE_VTX_S][0];		\
   (v0)->ub4[VERITE_VTX_S][1] = (v1)->ub4[VERITE_VTX_S][1];		\
   (v0)->ub4[VERITE_VTX_S][2] = (v1)->ub4[VERITE_VTX_S][2];		\
} while (0)

#define VERT_SAVE_RGBA( idx )    color[idx] = v[idx]->ui[VERITE_VTX_C]
#define VERT_RESTORE_RGBA( idx ) v[idx]->ui[VERITE_VTX_C] = color[idx]
#define VERT_SAVE_SPEC( idx )    spec[idx] = v[idx]->ui[VERITE_VTX_S]
#define VERT_RESTORE_SPEC( idx ) v[idx]->ui[VERITE_VTX_S] = spec[idx]

#define LOCAL_VARS(n)					\
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);		\
   GLuint color[n] = { 0 };				\
   GLuint spec[n] = { 0 };				\
   (void) color; (void) spec;

/***********************************************************************
 *            Functions to draw basic unfilled primitives              *
 ***********************************************************************/

#define RASTERIZE(x) if (vmesa->hw_primitive != x) \
                        veriteRasterPrimitive( ctx, x )
#define RENDER_PRIMITIVE vmesa->render_primitive
#define IND VERITE_FALLBACK_BIT
#define TAG(x) x
#include "tnl_dd/t_dd_unfilled.h"
#undef IND

/***********************************************************************
 *                 Functions to draw GL primitives                     *
 ***********************************************************************/

#define IND (0)
#define TAG(x) x
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_OFFSET_BIT)
#define TAG(x) x##_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_TWOSIDE_BIT)
#define TAG(x) x##_twoside
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_TWOSIDE_BIT|VERITE_OFFSET_BIT)
#define TAG(x) x##_twoside_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_UNFILLED_BIT)
#define TAG(x) x##_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_OFFSET_BIT|VERITE_UNFILLED_BIT)
#define TAG(x) x##_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_TWOSIDE_BIT|VERITE_UNFILLED_BIT)
#define TAG(x) x##_twoside_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_TWOSIDE_BIT|VERITE_OFFSET_BIT|VERITE_UNFILLED_BIT)
#define TAG(x) x##_twoside_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_FALLBACK_BIT)
#define TAG(x) x##_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_OFFSET_BIT|VERITE_FALLBACK_BIT)
#define TAG(x) x##_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_TWOSIDE_BIT|VERITE_FALLBACK_BIT)
#define TAG(x) x##_twoside_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_TWOSIDE_BIT|VERITE_OFFSET_BIT|VERITE_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_UNFILLED_BIT|VERITE_FALLBACK_BIT)
#define TAG(x) x##_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_OFFSET_BIT|VERITE_UNFILLED_BIT|VERITE_FALLBACK_BIT)
#define TAG(x) x##_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_TWOSIDE_BIT|VERITE_UNFILLED_BIT|VERITE_FALLBACK_BIT)
#define TAG(x) x##_twoside_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_TWOSIDE_BIT|VERITE_OFFSET_BIT|VERITE_UNFILLED_BIT|VERITE_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_FLAT_BIT)
#define TAG(x) x##_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_OFFSET_BIT|VERITE_FLAT_BIT)
#define TAG(x) x##_offset_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_TWOSIDE_BIT|VERITE_FLAT_BIT)
#define TAG(x) x##_twoside_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_TWOSIDE_BIT|VERITE_OFFSET_BIT|VERITE_FLAT_BIT)
#define TAG(x) x##_twoside_offset_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_UNFILLED_BIT|VERITE_FLAT_BIT)
#define TAG(x) x##_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_OFFSET_BIT|VERITE_UNFILLED_BIT|VERITE_FLAT_BIT)
#define TAG(x) x##_offset_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_TWOSIDE_BIT|VERITE_UNFILLED_BIT|VERITE_FLAT_BIT)
#define TAG(x) x##_twoside_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_TWOSIDE_BIT|VERITE_OFFSET_BIT|VERITE_UNFILLED_BIT|VERITE_FLAT_BIT)
#define TAG(x) x##_twoside_offset_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_FALLBACK_BIT|VERITE_FLAT_BIT)
#define TAG(x) x##_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_OFFSET_BIT|VERITE_FALLBACK_BIT|VERITE_FLAT_BIT)
#define TAG(x) x##_offset_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_TWOSIDE_BIT|VERITE_FALLBACK_BIT|VERITE_FLAT_BIT)
#define TAG(x) x##_twoside_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_TWOSIDE_BIT|VERITE_OFFSET_BIT|VERITE_FALLBACK_BIT|VERITE_FLAT_BIT)
#define TAG(x) x##_twoside_offset_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_UNFILLED_BIT|VERITE_FALLBACK_BIT|VERITE_FLAT_BIT)
#define TAG(x) x##_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_OFFSET_BIT|VERITE_UNFILLED_BIT|VERITE_FALLBACK_BIT|VERITE_FLAT_BIT)
#define TAG(x) x##_offset_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_TWOSIDE_BIT|VERITE_UNFILLED_BIT|VERITE_FALLBACK_BIT|VERITE_FLAT_BIT)
#define TAG(x) x##_twoside_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (VERITE_TWOSIDE_BIT|VERITE_OFFSET_BIT|VERITE_UNFILLED_BIT|VERITE_FALLBACK_BIT|VERITE_FLAT_BIT)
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

#define VERT(x) (veriteVertex *)(vertptr + ((x)*vertex_size*sizeof(int)))
#define RENDER_POINTS( start, count )		\
   for ( ; start < count ; start++)		\
      verite_draw_point( vmesa, VERT(ELT(start)) );
#define RENDER_LINE( v0, v1 ) \
   verite_draw_line( vmesa, VERT(v0), VERT(v1) )
#define RENDER_TRI( v0, v1, v2 )  \
   verite_draw_triangle( vmesa, VERT(v0), VERT(v1), VERT(v2) )
#define RENDER_QUAD( v0, v1, v2, v3 ) \
   verite_draw_quad( vmesa, VERT(v0), VERT(v1), VERT(v2), VERT(v3) )
#define INIT(x) veriteRenderPrimitive( ctx, x )
#undef LOCAL_VARS
#define LOCAL_VARS						\
    veriteContextPtr vmesa = VERITE_CONTEXT(ctx);			\
    GLubyte *vertptr = (GLubyte *)vmesa->verts;			\
    const GLuint vertex_size = vmesa->vertex_size;		\
    const GLuint * const elt = TNL_CONTEXT(ctx)->vb.Elts;	\
    (void) elt;
#define RESET_STIPPLE
#define RESET_OCCLUSION
#define PRESERVE_VB_DEFS
#define ELT(x) x
#define TAG(x) verite_##x##_verts
#include "tnl/t_vb_rendertmp.h"
#undef ELT
#undef TAG
#define TAG(x) verite_##x##_elts
#define ELT(x) elt[x]
#include "tnl/t_vb_rendertmp.h"


/**********************************************************************/
/*            Strips and fans as microcode strip and fan packets      */
/**********************************************************************/

/*
 * Strip or fan of the vertices start ... count - 1 (indices through elts
 * if given) without culling, in packets of up to VERITE_MAX_LIST_VERTS
 * vertices.  Returns GL_FALSE if a vertex needs the triangle path.
 */
static GLboolean veriteEmitList( veriteContextPtr vmesa, GLuint type,
				 const GLuint *elts, GLuint start, GLuint count )
{
   const GLuint vertex_size = vmesa->vertex_size;
   const GLuint emit = vmesa->emit;
   GLubyte *vertptr = (GLubyte *) vmesa->verts;
   GLuint i, j, first, n;

#define LIST_VERT(i) VERT( elts ? elts[i] : (i) )

   for ( i = start ; i < count ; i++ )
      if ( !veriteVertexOk( LIST_VERT(i), emit ) )
	 return GL_FALSE;

   /* one level per strip, from its first triangle */
   if ( count - start >= 3 )
      verite_choose_level( vmesa, LIST_VERT(start), LIST_VERT(start + 1),
			   LIST_VERT(start + 2) );

   first = start;
   while ( count - first >= 3 ) {
      /* A fan chunk repeats the centre vertex in front */
      const GLboolean fan_cont = type == VERITE_PKT_FAN && first != start;
      GLfloat qscale = 1.0f, qmax = 0.0f;
      GLfloat *vb;

      n = MIN2( count - first, VERITE_MAX_LIST_VERTS - fan_cont );

      if ( emit & VERITE_EMIT_UV ) {
	 if ( fan_cont )
	    qmax = veriteVertexQ( LIST_VERT(start), emit );
	 for ( j = first ; j < first + n ; j++ )
	    qmax = MAX2( qmax, veriteVertexQ( LIST_VERT(j), emit ) );
	 qscale = 1.0f / qmax;
      }

      vb = (GLfloat *) veriteAllocPrims( vmesa, type,
					 (n + fan_cont) * vmesa->vtx_words );
      if ( !vb )
	 return GL_TRUE;
      if ( fan_cont )
	 vb = veriteEmitVertex( vb, LIST_VERT(start), emit, qscale );
      for ( j = first ; j < first + n ; j++ )
	 vb = veriteEmitVertex( vb, LIST_VERT(j), emit, qscale );

      if ( first + n >= count )
	 break;
      /* Continue with the last two (strip) or the last vertex (fan) */
      first += n - (type == VERITE_PKT_STRIP ? 2 : 1);
   }
#undef LIST_VERT
   return GL_TRUE;
}

#define VERITE_LIST_FUNCS( TAGX, ELTS )					\
static void verite_list_tri_strip_##TAGX( struct gl_context *ctx,	\
					  GLuint start, GLuint count,	\
					  GLuint flags )		\
{									\
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);			\
									\
   veriteRenderPrimitive( ctx, GL_TRIANGLE_STRIP );			\
   if ( vmesa->cull_mask || count - start < 3 ||			\
	!veriteEmitList( vmesa, VERITE_PKT_STRIP, ELTS, start, count ) ) \
      verite_render_tri_strip_##TAGX( ctx, start, count, flags );	\
}									\
									\
static void verite_list_tri_fan_##TAGX( struct gl_context *ctx,		\
					GLuint start, GLuint count,	\
					GLuint flags )			\
{									\
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);			\
									\
   veriteRenderPrimitive( ctx, GL_TRIANGLE_FAN );			\
   if ( vmesa->cull_mask || count - start < 3 ||			\
	!veriteEmitList( vmesa, VERITE_PKT_FAN, ELTS, start, count ) )	\
      verite_render_tri_fan_##TAGX( ctx, start, count, flags );		\
}									\
									\
static void verite_list_poly_##TAGX( struct gl_context *ctx,		\
				     GLuint start, GLuint count,	\
				     GLuint flags )			\
{									\
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);			\
									\
   veriteRenderPrimitive( ctx, GL_POLYGON );				\
   if ( vmesa->cull_mask || count - start < 3 ||			\
	!veriteEmitList( vmesa, VERITE_PKT_FAN, ELTS, start, count ) )	\
      verite_render_poly_##TAGX( ctx, start, count, flags );		\
}									\
									\
static void verite_list_quad_strip_##TAGX( struct gl_context *ctx,	\
					   GLuint start, GLuint count,	\
					   GLuint flags )		\
{									\
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);			\
   const GLuint end = start + ((count - start) & ~1u);			\
									\
   veriteRenderPrimitive( ctx, GL_QUAD_STRIP );				\
   if ( vmesa->cull_mask || count - start < 4 ||			\
	!veriteEmitList( vmesa, VERITE_PKT_STRIP, ELTS, start, end ) )	\
      verite_render_quad_strip_##TAGX( ctx, start, count, flags );	\
}

#define LIST_ELTS (TNL_CONTEXT(ctx)->vb.Elts)
VERITE_LIST_FUNCS( verts, NULL )
VERITE_LIST_FUNCS( elts, LIST_ELTS )
#undef LIST_ELTS

static tnl_render_func verite_list_tab_verts[GL_POLYGON + 2];
static tnl_render_func verite_list_tab_elts[GL_POLYGON + 2];

static void init_list_tab( void )
{
   memcpy( verite_list_tab_verts, verite_render_tab_verts,
	   sizeof(verite_list_tab_verts) );
   memcpy( verite_list_tab_elts, verite_render_tab_elts,
	   sizeof(verite_list_tab_elts) );

   verite_list_tab_verts[GL_TRIANGLE_STRIP] = verite_list_tri_strip_verts;
   verite_list_tab_verts[GL_TRIANGLE_FAN] = verite_list_tri_fan_verts;
   verite_list_tab_verts[GL_POLYGON] = verite_list_poly_verts;
   verite_list_tab_verts[GL_QUAD_STRIP] = verite_list_quad_strip_verts;

   verite_list_tab_elts[GL_TRIANGLE_STRIP] = verite_list_tri_strip_elts;
   verite_list_tab_elts[GL_TRIANGLE_FAN] = verite_list_tri_fan_elts;
   verite_list_tab_elts[GL_POLYGON] = verite_list_poly_elts;
   verite_list_tab_elts[GL_QUAD_STRIP] = verite_list_quad_strip_elts;
}



/**********************************************************************/
/*                   Render clipped primitives                        */
/**********************************************************************/

static void veriteRenderClippedPoly( struct gl_context *ctx, const GLuint *elts,
				   GLuint n )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   GLuint prim = vmesa->render_primitive;

   /* Render the new vertices as an unclipped polygon.
    */
   _tnl_RenderClippedPolygon( ctx, elts, n );

   /* Restore the render primitive
    */
   if (prim != GL_POLYGON)
      tnl->Driver.Render.PrimitiveNotify( ctx, prim );
}

static void veriteFastRenderClippedPoly( struct gl_context *ctx,
				       const GLuint *elts, GLuint n )
{
   veriteContextPtr vmesa = VERITE_CONTEXT( ctx );
   const GLuint vertex_size = vmesa->vertex_size;
   GLubyte *vertptr = (GLubyte *)vmesa->verts;
   veriteVertex *start = VERT(elts[0]);
   GLuint i;

   for (i = 2 ; i < n ; i++)
      verite_draw_triangle( vmesa, VERT(elts[i-1]), VERT(elts[i]), start );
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

#define _VERITE_NEW_RENDER_STATE (_NEW_LINE |		\
				_NEW_POINT |		\
				_NEW_POLYGON |		\
				_NEW_LIGHT |		\
				_NEW_PROGRAM |		\
				_NEW_POLYGONSTIPPLE)

static void veriteChooseRenderState( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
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
      if (flags & DD_TRI_LIGHT_TWOSIDE)    index |= VERITE_TWOSIDE_BIT;
      if (flags & DD_TRI_OFFSET)	   index |= VERITE_OFFSET_BIT;
      if (flags & DD_TRI_UNFILLED)	   index |= VERITE_UNFILLED_BIT;
      if (flags & DD_FLATSHADE)		   index |= VERITE_FLAT_BIT;

      vmesa->draw_point = verite_draw_point;
      vmesa->draw_line = verite_draw_line;
      vmesa->draw_tri = verite_draw_triangle;

      /* Hook in fallbacks for specific primitives.
       */
      if (flags & ANY_FALLBACK_FLAGS) {
	 if (flags & POINT_FALLBACK)
	    vmesa->draw_point = verite_fallback_point;
	 if (flags & LINE_FALLBACK)
	    vmesa->draw_line = verite_fallback_line;
	 if (flags & TRI_FALLBACK)
	    vmesa->draw_tri = verite_fallback_tri;
	 index |= VERITE_FALLBACK_BIT;
      }
   }

   if (vmesa->RenderIndex != index) {
      vmesa->RenderIndex = index;

      tnl->Driver.Render.Points = rast_tab[index].points;
      tnl->Driver.Render.Line = rast_tab[index].line;
      tnl->Driver.Render.Triangle = rast_tab[index].triangle;
      tnl->Driver.Render.Quad = rast_tab[index].quad;

      if (index == 0) {
	 tnl->Driver.Render.PrimTabVerts = verite_list_tab_verts;
	 tnl->Driver.Render.PrimTabElts = verite_list_tab_elts;
	 tnl->Driver.Render.ClippedLine = line; /* from tritmp.h */
	 tnl->Driver.Render.ClippedPolygon = veriteFastRenderClippedPoly;
      } else {
	 tnl->Driver.Render.PrimTabVerts = _tnl_render_tab_verts;
	 tnl->Driver.Render.PrimTabElts = _tnl_render_tab_elts;
	 tnl->Driver.Render.ClippedLine = _tnl_RenderClippedLine;
	 tnl->Driver.Render.ClippedPolygon = veriteRenderClippedPoly;
      }
   }
}

/**********************************************************************/
/*                 Validate state at pipeline start                   */
/**********************************************************************/

static void veriteRunPipeline( struct gl_context *ctx )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);

   veritePrepareRender( vmesa );
   veriteDDValidateState( ctx );

   if (!vmesa->Fallback && vmesa->NewGLState) {
      if (vmesa->NewGLState & _VERITE_NEW_RENDER_STATE)
	 veriteChooseRenderState( ctx );
      vmesa->NewGLState = 0;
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
void veriteRasterPrimitive( struct gl_context *ctx, GLuint prim )
{
   VERITE_CONTEXT(ctx)->hw_primitive = prim;
}

static void veriteRenderPrimitive( struct gl_context *ctx, GLenum prim )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);

   vmesa->render_primitive = prim;

   if (reduced_prim[prim] == GL_TRIANGLES &&
       (ctx->Polygon.FrontMode != GL_FILL || ctx->Polygon.BackMode != GL_FILL))
      return;

   veriteRasterPrimitive( ctx, reduced_prim[prim] );
}

static void veriteRenderStart( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);

   if (!veriteSetVertexFormat( ctx )) {
      veriteFallback( ctx, VERITE_FALLBACK_TEXTURE, GL_TRUE );
      tnl->Driver.Render.Start( ctx );
   }
}

static void veriteRenderFinish( struct gl_context *ctx )
{
   if (VERITE_CONTEXT(ctx)->RenderIndex & VERITE_FALLBACK_BIT)
      _swrast_flush( ctx );
}

/**********************************************************************/
/*               Manage total rasterization fallbacks                 */
/**********************************************************************/

static const char * const fallbackStrings[] = {
   "Texture mode",
   "Draw buffer",
   "glRenderMode(selection or feedback)",
   "glBlendFunc or glBlendEquation",
   "glAlphaFunc",
   "Separate specular colour with texture",
   "Fragment program",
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

void veriteFallback( struct gl_context *ctx, GLuint bit, GLboolean mode )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   GLuint oldfallback = vmesa->Fallback;

   if (mode) {
      vmesa->Fallback |= bit;
      if (oldfallback == 0) {
	 FLUSH_BATCH( vmesa );
	 _swsetup_Wakeup( ctx );
	 vmesa->RenderIndex = ~0;
	 if (VERITE_DEBUG & DEBUG_VERBOSE_FALLBACK)
	    fprintf(stderr, "VERITE begin rasterization fallback: 0x%x %s\n",
		    bit, getFallbackString(bit));
      }
   } else {
      vmesa->Fallback &= ~bit;
      if (oldfallback == bit) {
	 _swrast_flush( ctx );
	 tnl->Driver.Render.Start = veriteRenderStart;
	 tnl->Driver.Render.PrimitiveNotify = veriteRenderPrimitive;
	 tnl->Driver.Render.Finish = veriteRenderFinish;
	 tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
	 tnl->Driver.Render.CopyPV = _tnl_copy_pv;
	 tnl->Driver.Render.Interp = _tnl_interp;
	 _tnl_invalidate_vertex_state( ctx, ~0 );
	 _tnl_invalidate_vertices( ctx, ~0 );
	 vmesa->vertex_size = 0;
	 vmesa->RenderIndex = ~0;
	 vmesa->NewGLState |= _VERITE_NEW_RENDER_STATE;
	 if (VERITE_DEBUG & DEBUG_VERBOSE_FALLBACK)
	    fprintf(stderr, "VERITE end rasterization fallback: 0x%x %s\n",
		    bit, getFallbackString(bit));
      }
   }
}

/**********************************************************************/
/*                            Initialization.                         */
/**********************************************************************/

void veriteInitTriFuncs( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   static int firsttime = 1;

   if (firsttime) {
      init_rast_tab();
      init_list_tab();
      firsttime = 0;
   }

   vmesa->RenderIndex = ~0;

   tnl->Driver.RunPipeline = veriteRunPipeline;
   tnl->Driver.Render.Start = veriteRenderStart;
   tnl->Driver.Render.Finish = veriteRenderFinish;
   tnl->Driver.Render.PrimitiveNotify = veriteRenderPrimitive;
   tnl->Driver.Render.ResetLineStipple = _swrast_ResetLineStipple;
   tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
   tnl->Driver.Render.CopyPV = _tnl_copy_pv;
   tnl->Driver.Render.Interp = _tnl_interp;
}
