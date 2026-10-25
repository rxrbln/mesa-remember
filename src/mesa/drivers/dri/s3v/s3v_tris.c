/*
 * Author: Max Lingua <sunmax@libero.it>
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * Primitive setup of the DRI2 port: the triangle register values are
 * computed as by the experimental driver, the render functions are built
 * from the tnl_dd templates.
 */

#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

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

#include "s3v_context.h"
#include "s3v_ioctl.h"
#include "s3v_tex.h"
#include "s3v_tris.h"
#include "s3v_vb.h"

static void s3vRenderPrimitive( struct gl_context *ctx, GLenum prim );

/***********************************************************************
 *                    Triangle register setup                          *
 ***********************************************************************/

/* Saturating conversion, extreme 1/w values exceed the fixed point range */
static inline int32_t
s3v_fixed( double f )
{
   if (f >= 2147483647.0)
      return INT32_MAX;
   if (f <= -2147483648.0)
      return INT32_MIN;
   return (int32_t) f;
}

/* TBU/TBV: texel offset inside the wrap period, (4 + s).(16 - s) */
static inline GLuint
s3v_tex_base( double base, int lvl )
{
   const int size = 1 << lvl;
   const int t = ((int) fmod( base, size ) + size) % size;

   return t << (16 - lvl);
}

/* Colors are 8.7 fixed point, two components per register */
static inline GLuint
s3v_pack_delta( int hi, int lo )
{
   return ((hi << 16) & 0xffff0000) | (lo & 0xffff);
}

/**
 * GL's lambda (GL 1.2 3.8.5) at the centroid, from the plane equations of
 * u/w, v/w and 1/w in window coordinates, u and v in texels of the base
 * level.  Returns GL_FALSE for degenerate triangles.
 */
static GLboolean
s3v_tri_lambda( s3vContextPtr vmesa, const s3vVertex *v0,
		const s3vVertex *v1, const s3vVertex *v2, GLfloat *lambda )
{
   const struct s3v_tex_level *base = &vmesa->CurrentTexObj->levels[0];
   const GLfloat x1 = v1->v.x - v0->v.x, y1 = v1->v.y - v0->v.y;
   const GLfloat x2 = v2->v.x - v0->v.x, y2 = v2->v.y - v0->v.y;
   const GLfloat area = x1 * y2 - x2 * y1;
   const GLfloat q0 = v0->v.w, q1 = v1->v.w, q2 = v2->v.w;
   const GLfloat qc = (q0 + q1 + q2) * (1.0f / 3.0f);
   GLfloat u0, u1, u2, t0, t1, t2, uc, tc, ia;
   GLfloat dqdx, dqdy, dudx, dudy, dtdx, dtdy, rho2;

   if (area == 0.0f || !(qc > 0.0f))
      return GL_FALSE;

   /* No texture coordinates in the vertices, they are constant */
   if (vmesa->vertex_size <= 5) {
      *lambda = -FLT_MAX;
      return GL_TRUE;
   }

   u0 = v0->v.s * q0 * base->width;
   u1 = v1->v.s * q1 * base->width;
   u2 = v2->v.s * q2 * base->width;
   t0 = v0->v.t * q0 * base->height;
   t1 = v1->v.t * q1 * base->height;
   t2 = v2->v.t * q2 * base->height;
   uc = (u0 + u1 + u2) * (1.0f / 3.0f) / qc;
   tc = (t0 + t1 + t2) * (1.0f / 3.0f) / qc;

   ia = 1.0f / area;
   dqdx = ((q1 - q0) * y2 - (q2 - q0) * y1) * ia;
   dqdy = ((q2 - q0) * x1 - (q1 - q0) * x2) * ia;
   dudx = (((u1 - u0) * y2 - (u2 - u0) * y1) * ia - uc * dqdx) / qc;
   dudy = (((u2 - u0) * x1 - (u1 - u0) * x2) * ia - uc * dqdy) / qc;
   dtdx = (((t1 - t0) * y2 - (t2 - t0) * y1) * ia - tc * dqdx) / qc;
   dtdy = (((t2 - t0) * x1 - (t1 - t0) * x2) * ia - tc * dqdy) / qc;

   rho2 = MAX2( dudx * dudx + dtdx * dtdx, dudy * dudy + dtdy * dtdy );
   *lambda = rho2 > 0.0f ? 0.5f * log2f( rho2 ) : -FLT_MAX;
   return GL_TRUE;
}

/**
 * Compute the register block of one triangle, see S3VIRGE_PKT_TRI.  The
 * engine draws dy02 rows upwards from YSTART; x is 12.20 (S11.20), z 16.15
 * and the colors 8.7 fixed point.  Rows are covered when their center is
 * inside, start values are taken at the center of the first row.  In a row
 * the engine covers the pixels whose left corner lies between the edges and
 * evaluates attributes there, relative to the edge (measured): x is moved
 * half a pixel left for GL's pixel centers.
 */
static void
s3v_draw_triangle( s3vContextPtr vmesa, s3vVertex *v0, s3vVertex *v1,
		   s3vVertex *v2 )
{
   const GLboolean tex = vmesa->tri_prim != S3VIRGE_TRI_GOURAUD;
   const GLfloat h = vmesa->draw_rb->base.Base.Height;
   const s3vVertex *vv[3] = { v0, v1, v2 }, *v[3];
   int64_t x[3], y[3], z[3], dy01, dy02, dy12;
   int64_t delt01 = 0, delt02, delt12 = 0, tmp;
   GLfloat fy[3], fd01, fd02, fd12, ydiff, wpx;
   GLuint lr, *b;
   int i, c[3][4];
   int ctmp[4], cx[4] = { 0, 0, 0, 0 };

   /* Sort by window y, ascending, flipped to rows below */
   for (i = 0; i < 3; i++)
      fy[i] = vv[i]->v.y;
   if (fy[1] > fy[0]) {
      if (fy[2] > fy[0]) {
	 v[0] = vv[0];
	 v[1] = fy[1] > fy[2] ? vv[2] : vv[1];
	 v[2] = fy[1] > fy[2] ? vv[1] : vv[2];
      } else {
	 v[0] = vv[2];
	 v[1] = vv[0];
	 v[2] = vv[1];
      }
   } else {
      if (fy[2] > fy[0]) {
	 v[0] = vv[1];
	 v[1] = vv[0];
	 v[2] = vv[2];
      } else {
	 v[0] = fy[2] > fy[1] ? vv[1] : vv[2];
	 v[1] = fy[2] > fy[1] ? vv[2] : vv[1];
	 v[2] = vv[0];
      }
   }

   for (i = 0; i < 3; i++) {
      x[i] = s3v_fixed( (v[i]->v.x - 0.5f) * 1024.0 * 1024.0 );
      fy[i] = h - v[i]->v.y;
      /* lowest row whose center lies above the vertex */
      y[i] = (int) ceilf( fy[i] - 0.5f ) - 1;
      z[i] = s3v_fixed( v[i]->v.z * 65535.0 * 32768.0 );
   }

   dy02 = y[0] - y[2];
   if (dy02 <= 0)
      return;
   dy01 = y[0] - y[1];
   dy12 = y[1] - y[2];

   /* Slopes per row over the vertex distances */
   fd02 = fy[0] - fy[2];
   fd01 = fy[0] - fy[1];
   fd12 = fy[1] - fy[2];
   ydiff = fy[0] - ((GLfloat) y[0] + 0.5f);
   delt02 = s3v_fixed( (x[2] - x[0]) / fd02 );
   if (fd01 > 0.0f)
      delt01 = s3v_fixed( (x[1] - x[0]) / fd01 );
   if (fd12 > 0.0f)
      delt12 = s3v_fixed( (x[2] - x[1]) / fd12 );

   /* Width at the middle vertex, the sign selects the scan direction */
   tmp = x[1] - s3v_fixed( fd01 * delt02 + x[0] );
   if (tmp > 0) {
      lr = 0x80000000;
   } else {
      tmp = -tmp;
      lr = 0;
   }
   wpx = tmp / (1024.0f * 1024.0f);

   if (vmesa->tex_lod) {
      GLfloat lambda;

      if (s3v_tri_lambda( vmesa, v0, v1, v2, &lambda ))
	 s3vSelectTexLevel( vmesa, lambda );
   }

   if (tex) {
      const GLboolean has_st = vmesa->vertex_size > 5;
      const int lvl = vmesa->tex_level;
      const GLboolean affine = vmesa->s3vScreen->tri_affine &&
	 v[0]->v.w == v[1]->v.w && v[0]->v.w == v[2]->v.w;
      const GLboolean wrap = (vmesa->cmd & S3VIRGE_CMD_TEX_WRAP) != 0;
      const double size = 1 << lvl;
      double su[3], sv[3], ru[3], rv[3], rw[3], scale, baseu, basev;
      double duy, dvy, dwy, dux = 0, dvx = 0, dwx = 0;
      GLuint tbu, tbv;

      for (i = 0; i < 3; i++) {
	 su[i] = has_st ? v[i]->v.s * vmesa->tex_scale_s : 0.0;
	 sv[i] = has_st ? v[i]->v.t * vmesa->tex_scale_t : 0.0;
      }

      /* Without wrapping the engine samples the texture at 8 to 9 texture
       * widths (measured): bias the coordinates, beyond is border color.
       * Linear mode ignores TBU/TBV, U and V carry the offsets.
       */
      if (affine) {
	 baseu = wrap ? floor( MIN3( su[0], su[1], su[2] ) / size ) * size :
			-8.0 * size;
	 basev = wrap ? floor( MIN3( sv[0], sv[1], sv[2] ) / size ) * size :
			-8.0 * size;
	 tbu = tbv = 0;
	 /* U = texel * 2^(27 - s), measured */
	 scale = ldexp( 1.0, 27 - lvl );
	 for (i = 0; i < 3; i++)
	    rw[i] = 1.0;
      } else {
	 const double wmax = MAX3( v[0]->v.w, v[1]->v.w, v[2]->v.w );

	 baseu = wrap ? floor( MIN3( su[0], su[1], su[2] ) ) : 0.0;
	 basev = wrap ? floor( MIN3( sv[0], sv[1], sv[2] ) ) : 0.0;
	 tbu = wrap ? s3v_tex_base( baseu, lvl ) : 8 << 16;
	 tbv = wrap ? s3v_tex_base( basev, lvl ) : 8 << 16;
	 /* U*W / W = texel / 128, levels below 8x8 count as 8x8 (measured);
	  * W relative to the nearest vertex in S12.19 */
	 scale = ldexp( 1.0, 20 + MAX2( lvl, 3 ) - lvl );
	 for (i = 0; i < 3; i++)
	    rw[i] = v[i]->v.w / wmax;
      }
      for (i = 0; i < 3; i++) {
	 ru[i] = (su[i] - baseu) * rw[i] * scale;
	 rv[i] = (sv[i] - basev) * rw[i] * scale;
	 rw[i] *= ldexp( 1.0, 27 );
      }

      duy = (ru[2] - ru[0]) / fd02;
      dvy = (rv[2] - rv[0]) / fd02;
      dwy = (rw[2] - rw[0]) / fd02;
      if (wpx >= 1.0f) {
	 dux = (ru[1] - (fd01 * duy + ru[0])) / wpx;
	 dvx = (rv[1] - (fd01 * dvy + rv[0])) / wpx;
	 dwx = (rw[1] - (fd01 * dwy + rw[0])) / wpx;
      }

      b = s3vAllocVerts( vmesa, affine ? vmesa->tri_prim - 4 : vmesa->tri_prim,
			 S3VIRGE_TRI_TEX_DWORDS );

      /* Start values on the 02 edge at the first row center */
      *b++ = tbv;
      *b++ = tbu;
      *b++ = s3v_fixed( dwx );
      *b++ = s3v_fixed( dwy );
      *b++ = s3v_fixed( rw[0] + ydiff * dwy );
      *b++ = 0;			/* no mip level interpolation */
      *b++ = s3v_fixed( dvx );
      *b++ = s3v_fixed( dux );
      *b++ = 0;
      *b++ = s3v_fixed( dvy );
      *b++ = s3v_fixed( duy );
      *b++ = 0;
      *b++ = s3v_fixed( rv[0] + ydiff * dvy );
      *b++ = s3v_fixed( ru[0] + ydiff * duy );
   } else {
      b = s3vAllocVerts( vmesa, vmesa->tri_prim, S3VIRGE_TRI_GOURAUD_DWORDS );
   }

   /* Colors in A R G B order of the register pairs */
   for (i = 0; i < 3; i++) {
      c[i][0] = v[i]->v.color[3];
      c[i][1] = v[i]->v.color[0];
      c[i][2] = v[i]->v.color[1];
      c[i][3] = v[i]->v.color[2];
   }
   for (i = 0; i < 4; i++) {
      ctmp[i] = (int) (((c[2][i] - c[0][i]) << 7) / fd02);
      if (wpx >= 1.0f)
	 cx[i] = (int) (((c[1][i] << 7) - (fd01 * ctmp[i] + (c[0][i] << 7))) /
			wpx);
   }

   *b++ = s3v_pack_delta( cx[2], cx[3] );		/* GBX */
   *b++ = s3v_pack_delta( cx[0], cx[1] );		/* ARX */
   *b++ = s3v_pack_delta( ctmp[2], ctmp[3] );		/* GBY */
   *b++ = s3v_pack_delta( ctmp[0], ctmp[1] );		/* ARY */
   *b++ = (((int) (ydiff * ctmp[2] + (c[0][2] << 7)) << 16) & 0x7fff0000) |
	  ((int) (ydiff * ctmp[3] + (c[0][3] << 7)) & 0x7fff);
   *b++ = (((int) (ydiff * ctmp[0] + (c[0][0] << 7)) << 16) & 0x7fff0000) |
	  ((int) (ydiff * ctmp[1] + (c[0][1] << 7)) & 0x7fff);

   {
      const int64_t deltzy = s3v_fixed( (z[2] - z[0]) / fd02 );
      const int64_t deltzx = wpx >= 1.0f ?
	 s3v_fixed( (z[1] - (fd01 * deltzy + z[0])) / wpx ) : 0;

      *b++ = deltzx;
      *b++ = deltzy;
      *b++ = s3v_fixed( deltzy * ydiff + z[0] );
   }
   *b++ = delt12;
   *b++ = s3v_fixed( x[1] + (fy[1] - ((GLfloat) y[1] + 0.5f)) * delt12 );
   *b++ = delt01;
   *b++ = s3v_fixed( x[0] + ydiff * delt01 );
   *b++ = delt02;
   *b++ = s3v_fixed( x[0] + ydiff * delt02 );
   *b++ = y[0];
   *b = ((dy01 & 0x7ff) << 16) | (dy12 & 0x7ff) | lr;
}

static inline void
s3v_draw_quad( s3vContextPtr vmesa, s3vVertex *v0, s3vVertex *v1,
	       s3vVertex *v2, s3vVertex *v3 )
{
   s3v_draw_triangle( vmesa, v0, v1, v3 );
   s3v_draw_triangle( vmesa, v1, v2, v3 );
}

static inline void
s3v_offset_vertex( s3vVertex *dst, const s3vVertex *src, GLfloat dx,
		   GLfloat dy )
{
   *dst = *src;
   dst->v.x += dx;
   dst->v.y += dy;
}

/* Points and lines are drawn as quads, the engine line mode is not used */
static void
s3v_draw_point( s3vContextPtr vmesa, s3vVertex *tmp )
{
   const GLfloat sz = 0.5 * CLAMP(vmesa->glCtx.Point.Size,
				  vmesa->glCtx.Const.MinPointSize,
				  vmesa->glCtx.Const.MaxPointSize);
   s3vVertex q[4];

   s3v_offset_vertex( &q[0], tmp, -sz, -sz );
   s3v_offset_vertex( &q[1], tmp, sz, -sz );
   s3v_offset_vertex( &q[2], tmp, sz, sz );
   s3v_offset_vertex( &q[3], tmp, -sz, sz );
   s3v_draw_quad( vmesa, &q[0], &q[1], &q[2], &q[3] );
}

static void
s3v_draw_line( s3vContextPtr vmesa, s3vVertex *v0, s3vVertex *v1 )
{
   const GLfloat width = CLAMP(vmesa->glCtx.Line.Width,
			       vmesa->glCtx.Const.MinLineWidth,
			       vmesa->glCtx.Const.MaxLineWidth);
   GLfloat dx = v0->v.x - v1->v.x, dy = v0->v.y - v1->v.y;
   GLfloat ix = width * 0.5f, iy = 0;
   s3vVertex q[4];

   if (dx * dx > dy * dy) {
      iy = ix;
      ix = 0;
   }

   s3v_offset_vertex( &q[0], v0, -ix, -iy );
   s3v_offset_vertex( &q[1], v1, -ix, -iy );
   s3v_offset_vertex( &q[2], v1, ix, iy );
   s3v_offset_vertex( &q[3], v0, ix, iy );
   s3v_draw_quad( vmesa, &q[0], &q[1], &q[2], &q[3] );
}

/***********************************************************************
 *          Macros for t_dd_tritmp.h to draw basic primitives          *
 ***********************************************************************/

#define TRI( a, b, c )				\
do {						\
   if (DO_FALLBACK)				\
      vmesa->draw_tri( vmesa, a, b, c );	\
   else						\
      s3v_draw_triangle( vmesa, a, b, c );	\
} while (0)

#define QUAD( a, b, c, d )			\
do {						\
   if (DO_FALLBACK) {				\
      vmesa->draw_tri( vmesa, a, b, d );	\
      vmesa->draw_tri( vmesa, b, c, d );	\
   } else {					\
      s3v_draw_quad( vmesa, a, b, c, d );	\
   }						\
} while (0)

#define LINE( v0, v1 )				\
do {						\
   if (DO_FALLBACK)				\
      vmesa->draw_line( vmesa, v0, v1 );	\
   else						\
      s3v_draw_line( vmesa, v0, v1 );		\
} while (0)

#define POINT( v0 )				\
do {						\
   if (DO_FALLBACK)				\
      vmesa->draw_point( vmesa, v0 );		\
   else						\
      s3v_draw_point( vmesa, v0 );		\
} while (0)


/***********************************************************************
 *              Fallback to swrast for basic primitives                *
 ***********************************************************************/

static void
s3v_fallback_tri( s3vContextPtr vmesa, s3vVertex *v0, s3vVertex *v1,
		  s3vVertex *v2 )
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
s3v_fallback_line( s3vContextPtr vmesa, s3vVertex *v0, s3vVertex *v1 )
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
s3v_fallback_point( s3vContextPtr vmesa, s3vVertex *v0 )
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

#define S3V_UNFILLED_BIT	0x1
#define S3V_OFFSET_BIT		0x2
#define S3V_TWOSIDE_BIT		0x4
#define S3V_FLAT_BIT		0x8
#define S3V_FALLBACK_BIT	0x10
#define S3V_MAX_TRIFUNC		0x20

static struct {
   tnl_points_func	points;
   tnl_line_func	line;
   tnl_triangle_func	triangle;
   tnl_quad_func	quad;
} rast_tab[S3V_MAX_TRIFUNC];

#define DO_FALLBACK (IND & S3V_FALLBACK_BIT)
#define DO_OFFSET   (IND & S3V_OFFSET_BIT)
#define DO_UNFILLED (IND & S3V_UNFILLED_BIT)
#define DO_TWOSIDE  (IND & S3V_TWOSIDE_BIT)
#define DO_FLAT     (IND & S3V_FLAT_BIT)
#define DO_TRI       1
#define DO_QUAD      1
#define DO_LINE      1
#define DO_POINTS    1
#define DO_FULL_QUAD 1

#define HAVE_BACK_COLORS  0
#define HAVE_SPEC         0
#define HAVE_HW_FLATSHADE 0
#define VERTEX s3vVertex
#define TAB rast_tab

#define DEPTH_SCALE 1.0
#define UNFILLED_TRI unfilled_tri
#define UNFILLED_QUAD unfilled_quad
#define VERT_X(_v) _v->v.x
#define VERT_Y(_v) _v->v.y
#define VERT_Z(_v) _v->v.z
/* Window coordinates are not flipped, y points up as in swrast */
#define AREA_IS_CCW( a ) (a < 0)
#define GET_VERTEX(e) ((s3vVertex *) (vmesa->verts + \
				      (e * vmesa->vertex_size * sizeof(int))))

#define VERT_SET_RGBA( vtx, c )					\
do {								\
   UNCLAMPED_FLOAT_TO_UBYTE((vtx)->v.color[0], (c)[0]);		\
   UNCLAMPED_FLOAT_TO_UBYTE((vtx)->v.color[1], (c)[1]);		\
   UNCLAMPED_FLOAT_TO_UBYTE((vtx)->v.color[2], (c)[2]);		\
   UNCLAMPED_FLOAT_TO_UBYTE((vtx)->v.color[3], (c)[3]);		\
} while (0)

#define VERT_COPY_RGBA( v0, v1 ) v0->ui[4] = v1->ui[4]
#define VERT_SAVE_RGBA( idx )    color[idx] = v[idx]->ui[4]
#define VERT_RESTORE_RGBA( idx ) v[idx]->ui[4] = color[idx]

#define LOCAL_VARS(n)					\
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);		\
   GLuint color[n] = { 0 };				\
   (void) color;

/***********************************************************************
 *            Functions to draw basic unfilled primitives              *
 ***********************************************************************/

#define RASTERIZE(x) if (vmesa->raster_primitive != x) \
                        s3vRasterPrimitive( ctx, x )
#define RENDER_PRIMITIVE vmesa->render_primitive
#define IND S3V_FALLBACK_BIT
#define TAG(x) x
#include "tnl_dd/t_dd_unfilled.h"
#undef IND

/***********************************************************************
 *                      Generate GL render functions                   *
 ***********************************************************************/

#define IND (0)
#define TAG(x) x
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_OFFSET_BIT)
#define TAG(x) x##_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_TWOSIDE_BIT)
#define TAG(x) x##_twoside
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_TWOSIDE_BIT|S3V_OFFSET_BIT)
#define TAG(x) x##_twoside_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_UNFILLED_BIT)
#define TAG(x) x##_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_OFFSET_BIT|S3V_UNFILLED_BIT)
#define TAG(x) x##_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_TWOSIDE_BIT|S3V_UNFILLED_BIT)
#define TAG(x) x##_twoside_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_TWOSIDE_BIT|S3V_OFFSET_BIT|S3V_UNFILLED_BIT)
#define TAG(x) x##_twoside_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_FALLBACK_BIT)
#define TAG(x) x##_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_OFFSET_BIT|S3V_FALLBACK_BIT)
#define TAG(x) x##_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_TWOSIDE_BIT|S3V_FALLBACK_BIT)
#define TAG(x) x##_twoside_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_TWOSIDE_BIT|S3V_OFFSET_BIT|S3V_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_UNFILLED_BIT|S3V_FALLBACK_BIT)
#define TAG(x) x##_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_OFFSET_BIT|S3V_UNFILLED_BIT|S3V_FALLBACK_BIT)
#define TAG(x) x##_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_TWOSIDE_BIT|S3V_UNFILLED_BIT|S3V_FALLBACK_BIT)
#define TAG(x) x##_twoside_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_TWOSIDE_BIT|S3V_OFFSET_BIT|S3V_UNFILLED_BIT| \
	     S3V_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"


/* Flat shaded versions
 */
#define IND (S3V_FLAT_BIT)
#define TAG(x) x##_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_OFFSET_BIT|S3V_FLAT_BIT)
#define TAG(x) x##_offset_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_TWOSIDE_BIT|S3V_FLAT_BIT)
#define TAG(x) x##_twoside_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_TWOSIDE_BIT|S3V_OFFSET_BIT|S3V_FLAT_BIT)
#define TAG(x) x##_twoside_offset_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_UNFILLED_BIT|S3V_FLAT_BIT)
#define TAG(x) x##_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_OFFSET_BIT|S3V_UNFILLED_BIT|S3V_FLAT_BIT)
#define TAG(x) x##_offset_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_TWOSIDE_BIT|S3V_UNFILLED_BIT|S3V_FLAT_BIT)
#define TAG(x) x##_twoside_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_TWOSIDE_BIT|S3V_OFFSET_BIT|S3V_UNFILLED_BIT|S3V_FLAT_BIT)
#define TAG(x) x##_twoside_offset_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_FALLBACK_BIT|S3V_FLAT_BIT)
#define TAG(x) x##_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_OFFSET_BIT|S3V_FALLBACK_BIT|S3V_FLAT_BIT)
#define TAG(x) x##_offset_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_TWOSIDE_BIT|S3V_FALLBACK_BIT|S3V_FLAT_BIT)
#define TAG(x) x##_twoside_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_TWOSIDE_BIT|S3V_OFFSET_BIT|S3V_FALLBACK_BIT|S3V_FLAT_BIT)
#define TAG(x) x##_twoside_offset_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_UNFILLED_BIT|S3V_FALLBACK_BIT|S3V_FLAT_BIT)
#define TAG(x) x##_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_OFFSET_BIT|S3V_UNFILLED_BIT|S3V_FALLBACK_BIT|S3V_FLAT_BIT)
#define TAG(x) x##_offset_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_TWOSIDE_BIT|S3V_UNFILLED_BIT|S3V_FALLBACK_BIT|S3V_FLAT_BIT)
#define TAG(x) x##_twoside_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (S3V_TWOSIDE_BIT|S3V_OFFSET_BIT|S3V_UNFILLED_BIT| \
	     S3V_FALLBACK_BIT|S3V_FLAT_BIT)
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

#define VERT(x) (s3vVertex *)(vertptr + ((x)*vertex_size*sizeof(int)))
#define RENDER_POINTS( start, count )		\
   for ( ; start < count ; start++)		\
      s3v_draw_point( vmesa, VERT(ELT(start)) );
#define RENDER_LINE( v0, v1 ) \
   s3v_draw_line( vmesa, VERT(v0), VERT(v1) )
#define RENDER_TRI( v0, v1, v2 )  \
   s3v_draw_triangle( vmesa, VERT(v0), VERT(v1), VERT(v2) )
#define RENDER_QUAD( v0, v1, v2, v3 ) \
   s3v_draw_quad( vmesa, VERT(v0), VERT(v1), VERT(v2), VERT(v3) )
#define INIT(x) s3vRenderPrimitive( ctx, x )
#undef LOCAL_VARS
#define LOCAL_VARS						\
    s3vContextPtr vmesa = S3V_CONTEXT(ctx);			\
    GLubyte *vertptr = (GLubyte *)vmesa->verts;			\
    const GLuint vertex_size = vmesa->vertex_size;		\
    const GLuint * const elt = TNL_CONTEXT(ctx)->vb.Elts;	\
    (void) elt;
#define RESET_STIPPLE
#define RESET_OCCLUSION
#define PRESERVE_VB_DEFS
#define ELT(x) x
#define TAG(x) s3v_##x##_verts
#include "tnl/t_vb_rendertmp.h"
#undef ELT
#undef TAG
#define TAG(x) s3v_##x##_elts
#define ELT(x) elt[x]
#include "tnl/t_vb_rendertmp.h"


/**********************************************************************/
/*                   Render clipped primitives                        */
/**********************************************************************/

static void s3vRenderClippedPoly( struct gl_context *ctx, const GLuint *elts,
				  GLuint n )
{
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   GLuint prim = vmesa->render_primitive;

   /* Render the new vertices as an unclipped polygon. */
   _tnl_RenderClippedPolygon( ctx, elts, n );

   /* Restore the render primitive */
   if (prim != GL_POLYGON)
      tnl->Driver.Render.PrimitiveNotify( ctx, prim );
}

static void s3vFastRenderClippedPoly( struct gl_context *ctx,
				      const GLuint *elts, GLuint n )
{
   s3vContextPtr vmesa = S3V_CONTEXT( ctx );
   GLubyte *vertptr = (GLubyte *)vmesa->verts;
   const GLuint vertex_size = vmesa->vertex_size;
   s3vVertex *start = VERT(elts[0]);
   GLuint i;

   for (i = 2 ; i < n ; i++)
      s3v_draw_triangle( vmesa, VERT(elts[i-1]), VERT(elts[i]), start );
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

void s3vChooseRenderState( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);
   /* The engine does not cull, the unfilled templates do */
   GLuint flags =
      ((ctx->Light.ShadeModel == GL_FLAT) ? DD_FLATSHADE : 0) |
      ((ctx->Light.Enabled &&
        ctx->Light.Model.TwoSide) ? DD_TRI_LIGHT_TWOSIDE : 0) |
      ((ctx->Polygon.FrontMode != GL_FILL ||
        ctx->Polygon.BackMode != GL_FILL ||
	ctx->Polygon.CullFlag) ? DD_TRI_UNFILLED : 0) |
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
      if (flags & DD_TRI_LIGHT_TWOSIDE)    index |= S3V_TWOSIDE_BIT;
      if (flags & DD_TRI_OFFSET)	   index |= S3V_OFFSET_BIT;
      if (flags & DD_TRI_UNFILLED)	   index |= S3V_UNFILLED_BIT;
      if (flags & DD_FLATSHADE)	   index |= S3V_FLAT_BIT;

      vmesa->draw_point = s3v_draw_point;
      vmesa->draw_line = s3v_draw_line;
      vmesa->draw_tri = s3v_draw_triangle;

      /* Hook in fallbacks for specific primitives. */
      if (flags & ANY_FALLBACK_FLAGS) {
	 if (flags & POINT_FALLBACK)
	    vmesa->draw_point = s3v_fallback_point;
	 if (flags & LINE_FALLBACK)
	    vmesa->draw_line = s3v_fallback_line;
	 if (flags & TRI_FALLBACK)
	    vmesa->draw_tri = s3v_fallback_tri;
	 index |= S3V_FALLBACK_BIT;
      }
   }

   if (vmesa->RenderIndex != index) {
      vmesa->RenderIndex = index;

      tnl->Driver.Render.Points = rast_tab[index].points;
      tnl->Driver.Render.Line = rast_tab[index].line;
      tnl->Driver.Render.Triangle = rast_tab[index].triangle;
      tnl->Driver.Render.Quad = rast_tab[index].quad;

      if (index == 0) {
	 tnl->Driver.Render.PrimTabVerts = s3v_render_tab_verts;
	 tnl->Driver.Render.PrimTabElts = s3v_render_tab_elts;
	 tnl->Driver.Render.ClippedLine = line; /* from tritmp.h */
	 tnl->Driver.Render.ClippedPolygon = s3vFastRenderClippedPoly;
      } else {
	 tnl->Driver.Render.PrimTabVerts = _tnl_render_tab_verts;
	 tnl->Driver.Render.PrimTabElts = _tnl_render_tab_elts;
	 tnl->Driver.Render.ClippedLine = _tnl_RenderClippedLine;
	 tnl->Driver.Render.ClippedPolygon = s3vRenderClippedPoly;
      }
   }
}

/**********************************************************************/
/*                Runtime render state and callbacks                  */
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

/* All primitives become triangles, nothing to switch in the hardware */
void s3vRasterPrimitive( struct gl_context *ctx, GLenum prim )
{
   S3V_CONTEXT( ctx )->raster_primitive = prim;
}

static void s3vRenderPrimitive( struct gl_context *ctx, GLenum prim )
{
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);
   GLuint rprim = reduced_prim[prim];

   vmesa->render_primitive = prim;

   if (rprim == GL_TRIANGLES && (ctx->Polygon.FrontMode != GL_FILL ||
				 ctx->Polygon.BackMode != GL_FILL))
      return;

   if (vmesa->raster_primitive != rprim)
      s3vRasterPrimitive( ctx, rprim );
}

static void s3vRenderStart( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);

   if (!s3vSetVertexFormat( ctx )) {
      s3vFallback( ctx, S3V_FALLBACK_TEXTURE, GL_TRUE );
      tnl->Driver.Render.Start( ctx );
   }
}

static void s3vRenderFinish( struct gl_context *ctx )
{
   if (S3V_CONTEXT(ctx)->RenderIndex & S3V_FALLBACK_BIT)
      _swrast_flush( ctx );
}

/**********************************************************************/
/*               Manage total rasterization fallbacks                 */
/**********************************************************************/

static const char * const fallbackStrings[] = {
   "Texture mode",
   "Draw buffer",
   "Blend function",
   "glRenderMode(selection or feedback)",
   "Alpha test",
   "Logic op",
   "Color mask",
   "Fog",
   "Stencil",
   "rasterization fallback option",
   "Depth test GL_NEVER",
   "Separate specular color"
};

static const char *getFallbackString( GLuint bit )
{
   int i = 0;

   while (bit > 1) {
      i++;
      bit >>= 1;
   }
   return fallbackStrings[i];
}

void s3vFallback( struct gl_context *ctx, GLuint bit, GLboolean mode )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);
   GLuint oldfallback = vmesa->Fallback;

   if (mode) {
      vmesa->Fallback |= bit;
      if (oldfallback == 0) {
	 FLUSH_BATCH( vmesa );
	 _swsetup_Wakeup( ctx );
	 vmesa->RenderIndex = ~0;
	 if (S3V_DEBUG & DEBUG_VERBOSE_FALLBACK)
	    fprintf(stderr, "s3virge begin rasterization fallback: 0x%x %s\n",
		    bit, getFallbackString(bit));
      }
   } else {
      vmesa->Fallback &= ~bit;
      if (oldfallback == bit) {
	 _swrast_flush( ctx );
	 tnl->Driver.Render.Start = s3vRenderStart;
	 tnl->Driver.Render.PrimitiveNotify = s3vRenderPrimitive;
	 tnl->Driver.Render.Finish = s3vRenderFinish;
	 tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
	 tnl->Driver.Render.CopyPV = _tnl_copy_pv;
	 tnl->Driver.Render.Interp = _tnl_interp;
	 _tnl_invalidate_vertex_state( ctx, ~0 );
	 _tnl_invalidate_vertices( ctx, ~0 );
	 vmesa->vertex_size = 0;
	 vmesa->NewGLState |= _NEW_POLYGON | _NEW_LIGHT | _NEW_LINE |
			      _NEW_POINT;
	 if (S3V_DEBUG & DEBUG_VERBOSE_FALLBACK)
	    fprintf(stderr, "s3virge end rasterization fallback: 0x%x %s\n",
		    bit, getFallbackString(bit));
      }
   }
}

void s3vInitTriFuncs( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);
   static int firsttime = 1;

   if (firsttime) {
      init_rast_tab();
      firsttime = 0;
   }

   vmesa->RenderIndex = ~0;

   tnl->Driver.Render.Start              = s3vRenderStart;
   tnl->Driver.Render.Finish             = s3vRenderFinish;
   tnl->Driver.Render.PrimitiveNotify    = s3vRenderPrimitive;
   tnl->Driver.Render.ResetLineStipple   = _swrast_ResetLineStipple;
   tnl->Driver.Render.BuildVertices      = _tnl_build_vertices;
   tnl->Driver.Render.CopyPV             = _tnl_copy_pv;
   tnl->Driver.Render.Interp             = _tnl_interp;
}
