/*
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
 * THE AUTHORS AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

/**
 * \file myst_tris.c
 * Triangle setup of the Mystique driver: the MGA-1064SG/2164W have no setup
 * engine, a triangle is drawn as up to two trapezoids of the drawing engine
 * with integer Bresenham edges (2164W manual 4.5.5) and plane equation
 * gradients for color, depth and texture coordinates, programmed as the
 * Matrox Win9x Direct3D HAL does (traced, tools/mystemu/NOTES.md).
 */

#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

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

#include "myst_context.h"
#include "myst_fog.h"
#include "myst_ioctl.h"
#include "myst_tex.h"
#include "myst_tris.h"
#include "myst_vb.h"

static void mystRenderPrimitive( struct gl_context *ctx, GLenum prim );

/***********************************************************************
 *                    Trapezoid register setup                         *
 ***********************************************************************/

/* Registers of one triangle at most, see mystEmitTriangle */
#define MYST_TRI_REGS		44

/* Saturating conversion, extreme gradients exceed the fixed point range */
static inline GLuint
myst_fixed( double f )
{
   if (f >= 2147483647.0)
      return INT32_MAX;
   if (f <= -2147483648.0)
      return (GLuint) INT32_MIN;
   return (GLuint) (int32_t) lrint( f );
}

/* Bresenham edge from (xa, ya) down to (xb, yb), 2164W 4.5.5.1 */
struct myst_edge {
   GLint x, dy;
   GLuint err, nadx;
   GLboolean neg;
};

static inline void
myst_edge( struct myst_edge *e, GLint xa, GLint ya, GLint xb, GLint yb )
{
   const GLint dx = xb - xa;

   e->x = xa;
   e->dy = yb - ya;
   e->neg = dx < 0;
   e->nadx = (GLuint) -abs( dx );
   e->err = (GLuint) (e->neg ? dx + e->dy - 1 : -dx);
}

static inline void
myst_left_edge( mystContextPtr mmesa, const struct myst_edge *e )
{
   mystReg( mmesa, MYST_FXLEFT, e->x );
   mystReg( mmesa, MYST_AR0, e->dy );
   mystReg( mmesa, MYST_AR1, e->err );
   mystReg( mmesa, MYST_AR2, e->nadx );
}

static inline void
myst_right_edge( mystContextPtr mmesa, const struct myst_edge *e )
{
   mystReg( mmesa, MYST_FXRIGHT, e->x );
   mystReg( mmesa, MYST_AR6, e->dy );
   mystReg( mmesa, MYST_AR4, e->err );
   mystReg( mmesa, MYST_AR5, e->nadx );
}

/* Start the engine on lines rows, texture sizes rewritten as the HAL does */
static inline void
myst_trapezoid( mystContextPtr mmesa, const struct myst_edge *l,
		const struct myst_edge *r, GLint lines )
{
   mystReg( mmesa, MYST_SGN, (l->neg ? MYST_SGN_SDXL : 0) |
			     (r->neg ? MYST_SGN_SDXR : 0) );
   if (mmesa->tex_enabled) {
      mystReg( mmesa, MYST_TEXWIDTH, mmesa->texwidth_trap );
      mystReg( mmesa, MYST_TEXHEIGHT, mmesa->texheight_trap );
   }
   mystReg( mmesa, MYST_LEN + MYST_EXEC, lines );
}

/**
 * GL's lambda (GL 1.2 3.8.5) at the centroid, from the plane equations of
 * u/w, v/w and 1/w in window coordinates, u and v in texels of the base
 * level.  Returns GL_FALSE for degenerate triangles.
 */
static GLboolean
myst_tri_lambda( mystContextPtr mmesa, const mystVertex *v0,
		 const mystVertex *v1, const mystVertex *v2, GLfloat *lambda )
{
   const mystTextureObjectPtr t = mmesa->CurrentTexObj;
   const GLboolean rect = t->base.Target == GL_TEXTURE_RECTANGLE;
   const GLfloat sw = rect ? 1.0f : t->levels[0].width;
   const GLfloat sh = rect ? 1.0f : t->levels[0].height;
   const GLfloat x1 = v1->v.x - v0->v.x, y1 = v1->v.y - v0->v.y;
   const GLfloat x2 = v2->v.x - v0->v.x, y2 = v2->v.y - v0->v.y;
   const GLfloat area = x1 * y2 - x2 * y1;
   const GLboolean hq = mmesa->tex_has_q;
   const GLfloat q0 = v0->v.w * (hq ? v0->v.q : 1.0f);
   const GLfloat q1 = v1->v.w * (hq ? v1->v.q : 1.0f);
   const GLfloat q2 = v2->v.w * (hq ? v2->v.q : 1.0f);
   const GLfloat qc = (q0 + q1 + q2) * (1.0f / 3.0f);
   GLfloat u0, u1, u2, t0, t1, t2, uc, tc, ia;
   GLfloat dqdx, dqdy, dudx, dudy, dtdx, dtdy, rho2;

   if (area == 0.0f || !(qc > 0.0f))
      return GL_FALSE;

   /* No texture coordinates in the vertices, they are constant */
   if (mmesa->vertex_size <= 5) {
      *lambda = -FLT_MAX;
      return GL_TRUE;
   }

   u0 = v0->v.s * v0->v.w * sw;
   u1 = v1->v.s * v1->v.w * sw;
   u2 = v2->v.s * v2->v.w * sw;
   t0 = v0->v.t * v0->v.w * sh;
   t1 = v1->v.t * v1->v.w * sh;
   t2 = v2->v.t * v2->v.w * sh;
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

/* Plane equation of one attribute in buffer coordinates */
struct myst_plane {
   double dx, dy, start;
};

static inline void
myst_plane( struct myst_plane *p, const double a[3], const double fx[3],
	    const double fy[3], double ia, double cx, double cy )
{
   const double a1 = a[1] - a[0], a2 = a[2] - a[0];

   p->dx = (a1 * (fy[2] - fy[0]) - a2 * (fy[1] - fy[0])) * ia;
   p->dy = (a2 * (fx[1] - fx[0]) - a1 * (fx[2] - fx[0])) * ia;
   p->start = a[0] + p->dx * (cx - fx[0]) + p->dy * (cy - fy[0]);
}

/* The color registers hold 24 bit 9.15, slopes of slivers must not wrap;
 * written sign extended like the HAL does
 */
static inline GLuint
myst_color_slope( double v )
{
   return myst_fixed( CLAMP( v, -8388607.0, 8388607.0 ) );
}

static inline GLuint
myst_clamp_start( double v, double max )
{
   return myst_fixed( CLAMP( v, 0.0, max ) );
}

static GLboolean
myst_alpha_passes( GLenum func, GLubyte a, GLubyte ref )
{
   switch (func) {
   case GL_NEVER:
      return GL_FALSE;
   case GL_LESS:
      return a < ref;
   case GL_EQUAL:
      return a == ref;
   case GL_LEQUAL:
      return a <= ref;
   case GL_GREATER:
      return a > ref;
   case GL_NOTEQUAL:
      return a != ref;
   case GL_GEQUAL:
      return a >= ref;
   default:
      return GL_TRUE;
   }
}

/**
 * Texel alpha is keyed by the engine, fragment alpha times a vertex alpha
 * other than 1 needs swrast.  A vertex alpha alone decides for the whole
 * primitive when it is constant (flat shading included), varying alpha
 * needs swrast.  Logic ops take one color per primitive.
 */
static enum myst_alpha_result
myst_alpha_check( mystContextPtr mmesa, mystVertex *const *v, int n )
{
   GLboolean equal = GL_TRUE, opaque = GL_TRUE;
   const GLubyte a = v[0]->v.color[3];
   int i;

   if (mmesa->logic_dwgctl) {
      for (i = 1; i < n; i++)
	 if ((v[i]->ui[4] ^ v[0]->ui[4]) & 0x00ffffff)
	    return MYST_SOFTWARE;
      return MYST_DRAW;
   }
   mmesa->trans = 0;
   if (mmesa->alpha_mode == MYST_ALPHA_OFF)
      return MYST_DRAW;

   /* Lightmaps: the pattern of the pass's key plane; the planes hold the
    * texel darkness alone, tinted vertex colors go to swrast in one pass
    */
   if (mmesa->alpha_mode == MYST_ALPHA_LIGHTMAP) {
      static const GLuint pattern[MYST_LIGHTMAP_PLANES] = { 0x1, 0x5, 0xc, 0x9 };

      if (!mmesa->tex_key)
	 return MYST_SOFTWARE;
      if (mmesa->alpha_modulate) {
	 for (i = 0; i < n; i++) {
	    const GLubyte *c = v[i]->v.color;

	    if (MIN3( c[0], c[1], c[2] ) < 248)
	       return mmesa->lm_plane == mmesa->lm_first ? MYST_SOFTWARE : MYST_SKIP;
	 }
      }
      if (mmesa->lm_plane < 0)
	 return MYST_SKIP;
      mmesa->trans = pattern[mmesa->lm_plane] << MYST_TRANS_SHIFT;
      return MYST_DRAW;
   }

   /* Additive: at most half the pixels, fewer for dark (or transparent)
    * vertex colors; the key drops the dark texels
    */
   if (mmesa->alpha_mode == MYST_ALPHA_ADDITIVE) {
      GLuint sum = 0;

      if (mmesa->alpha_tex && !mmesa->alpha_modulate) {
	 sum = 255;
      } else {
	 for (i = 0; i < n; i++) {
	    const GLubyte *c = v[i]->v.color;
	    GLuint b = MAX3( c[0], c[1], c[2] );

	    sum += mmesa->additive_alpha ? b * c[3] / 255 : b;
	 }
	 sum /= n;
      }
      /* Black adds nothing, any other color draws on an eighth at least */
      if (!sum)
	 return MYST_SKIP;
      mmesa->trans = (sum < 48 ? 0x7 : sum < 96 ? 0x3 : 0x1) << MYST_TRANS_SHIFT;
      return MYST_DRAW;
   }

   /* 2x modulating: dark and bright texels (the key drops those near 1/2)
    * or vertex colors darken and brighten the destination on a quarter of
    * the pixels, colors near 1/2 change it little: an eighth
    */
   if (mmesa->alpha_mode == MYST_ALPHA_MOD2X) {
      GLuint sum = 0;

      if (!mmesa->alpha_tex) {
	 for (i = 0; i < n; i++)
	    sum += MAX3( v[i]->v.color[0], v[i]->v.color[1], v[i]->v.color[2] );
	 sum /= n;
      }
      mmesa->trans = (mmesa->alpha_tex ||
		      fabsf( sum - 127.5f ) >= MYST_MOD2X_KEY * 255.0f ?
		      0x3 : 0x7) << MYST_TRANS_SHIFT;
      return MYST_DRAW;
   }

   /* Coverage nearest to the mean alpha: 1/2, 1/4 or 1/8 of the pixels of
    * the 4x4 patterns, the HAL's thresholds (it drops alpha below 16);
    * texel alpha by the key, unless it replaces the fragment alpha
    */
   if (mmesa->alpha_mode == MYST_ALPHA_STIPPLE) {
      GLuint sum = 0;

      if (mmesa->alpha_tex && !mmesa->alpha_modulate)
	 return MYST_DRAW;
      for (i = 0; i < n; i++)
	 sum += v[i]->v.color[3];
      sum /= n;
      /* Transparent draws nothing, any other alpha an eighth at least */
      if (!sum || (mmesa->alpha_test_key &&
		   !myst_alpha_passes( mmesa->alpha_func, sum, mmesa->alpha_ref )))
	 return MYST_SKIP;
      mmesa->trans = (sum < 48 ? 0x7 : sum < 96 ? 0x3 : sum < 192 ? 0x1 : 0) <<
		     MYST_TRANS_SHIFT;
      return MYST_DRAW;
   }

   for (i = 0; i < n; i++) {
      equal &= v[i]->v.color[3] == a;
      opaque &= v[i]->v.color[3] == 255;
   }
   if (mmesa->alpha_tex)
      return !mmesa->alpha_modulate || opaque ? MYST_DRAW : MYST_SOFTWARE;
   if (!equal)
      return MYST_SOFTWARE;
   if (mmesa->alpha_mode == MYST_ALPHA_TEST)
      return myst_alpha_passes( mmesa->alpha_func, a, mmesa->alpha_ref ) ?
	     MYST_DRAW : MYST_SKIP;
   return a == 255 ? MYST_DRAW : a == 0 ? MYST_SKIP : MYST_SOFTWARE;
}

/**
 * Draw one triangle.  Vertices are rounded to the pixel whose center
 * covers them by GL's rules, rows below the top vertex down to the bottom
 * one are drawn, pixels from the left edge up to the right edge.  The
 * engine starts the attributes at the top vertex pixel and steps them per
 * pixel and row; start values are taken at that pixel's center.
 */
static void
myst_tri_hw( mystContextPtr mmesa, mystVertex *v0, mystVertex *v1,
	     mystVertex *v2 )
{
   const GLfloat h = mmesa->draw_rb->base.Base.Height;
   const mystVertex *vv[3] = { v0, v1, v2 }, *v[3], *tmp;
   const GLboolean tex = mmesa->tex_enabled;
   const GLboolean zbuf = (mmesa->dwgctl & 0x770) !=
			  (MYST_ATYPE_I | MYST_ZMODE_NOZCMP);
   struct myst_edge e02, e01, e12;
   double fx[3], fy[3], a[3], area, ia, cx, cy;
   struct myst_plane p;
   GLint x[3], y[3], cross;
   GLuint dwgctl;
   int i, c;

   if (mmesa->draw_nothing)
      return;

   if (mmesa->tex_lod) {
      GLfloat lambda;

      if (myst_tri_lambda( mmesa, v0, v1, v2, &lambda ))
	 mystSelectTexLevel( mmesa, lambda );
   }

   /* Sort top to bottom by rounded buffer row, flipped from GL's y up */
   for (i = 0; i < 3; i++) {
      v[i] = vv[i];
      fx[i] = vv[i]->v.x;
      fy[i] = h - vv[i]->v.y;
   }
#define MYST_SWAP(i, j) do {						\
      double ft;							\
      tmp = v[i]; v[i] = v[j]; v[j] = tmp;				\
      ft = fx[i]; fx[i] = fx[j]; fx[j] = ft;				\
      ft = fy[i]; fy[i] = fy[j]; fy[j] = ft;				\
   } while (0)
   if (fy[1] < fy[0])
      MYST_SWAP(0, 1);
   if (fy[2] < fy[1])
      MYST_SWAP(1, 2);
   if (fy[1] < fy[0])
      MYST_SWAP(0, 1);
#undef MYST_SWAP

   for (i = 0; i < 3; i++) {
      x[i] = (GLint) ceil( fx[i] - 0.5 );
      y[i] = (GLint) ceil( fy[i] - 0.5 );
   }
   if (y[2] <= y[0])
      return;

   /* > 0 with the middle vertex right of the long edge */
   cross = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
   if (!cross)
      return;

   area = (fx[1] - fx[0]) * (fy[2] - fy[0]) - (fx[2] - fx[0]) * (fy[1] - fy[0]);
   ia = area != 0.0 ? 1.0 / area : 0.0;
   /* The engine starts at the left edge's top: the other top vertex of a
    * flat top left of the first one
    */
   cx = (cross < 0 && y[1] == y[0] ? x[1] : x[0]) + 0.5;
   cy = y[0] + 0.5;

   mystReserveRegs( mmesa, MYST_TRI_REGS );

   dwgctl = mmesa->logic_dwgctl ? mmesa->logic_dwgctl :
	    (tex ? (mmesa->dwgctl & ~0xf) | MYST_OPCOD_TEXTURE_TRAP :
		   mmesa->dwgctl) | mmesa->trans;
   if (dwgctl != mmesa->cur_dwgctl) {
      mystReg( mmesa, MYST_DWGCTL, dwgctl );
      mmesa->cur_dwgctl = dwgctl;
   }

   /* Logic ops draw the constant foreground color, no Z (RSTR) */
   if (mmesa->logic_dwgctl) {
      const GLuint cpp = mmesa->draw_rb->cpp;
      GLuint fcol = mystPackColor( cpp, v[0]->v.color[0], v[0]->v.color[1],
				   v[0]->v.color[2], v[0]->v.color[3] );

      if (cpp == 2)
	 fcol = (fcol & 0xffff) | (fcol << 16);
      mystReg( mmesa, MYST_FCOL, fcol );
      goto edges;
   }

   /* depth 16.15 of the 16 bit Z */
   if (zbuf) {
      for (i = 0; i < 3; i++)
	 a[i] = v[i]->v.z * (65535.0 * 32768.0);
      myst_plane( &p, a, fx, fy, ia, cx, cy );
      mystReg( mmesa, MYST_DR0, myst_clamp_start( p.start, 2147483647.0 ) );
      mystSlope( mmesa, 0, MYST_DR2, myst_fixed( p.dx ) );
      mystSlope( mmesa, 1, MYST_DR3, myst_fixed( p.dy ) );
   }

   /* colors 9.15, start, d/dx, d/dy */
   for (c = 0; c < 3; c++) {
      static const GLuint reg[3] = { MYST_DR4, MYST_DR8, MYST_DR12 };

      for (i = 0; i < 3; i++)
	 a[i] = (mmesa->spec_add ?
		 MIN2( v[i]->v.color[c] + v[i]->ub4[5][c], 255 ) :
		 v[i]->v.color[c]) * 32768.0;
      myst_plane( &p, a, fx, fy, ia, cx, cy );
      mystReg( mmesa, reg[c], myst_clamp_start( p.start, 255.0 * 32768.0 + 32767.0 ) );
      mystSlope( mmesa, 2 + 2 * c, reg[c] + 8, myst_color_slope( p.dx ) );
      mystSlope( mmesa, 3 + 2 * c, reg[c] + 12, myst_color_slope( p.dy ) );
   }

   /* s/q, t/q, q in 8.24, s and t normalized to the stored level, q the
    * 1/w (times the texture q) relative to the largest one
    */
   if (tex) {
      const GLboolean has_st = mmesa->vertex_size > 5;
      double s[3], t[3], q[3], qmax = 0.0, s0 = 0.0, t0 = 0.0;

      for (i = 0; i < 3; i++) {
	 q[i] = v[i]->v.w * (mmesa->tex_has_q ? v[i]->v.q : 1.0f);
	 qmax = MAX2( qmax, fabs( q[i] ) );
      }
      for (i = 0; i < 3; i++) {
	 const double tq = mmesa->tex_has_q && v[i]->v.q != 0.0f ?
			   v[i]->v.q : 1.0;

	 /* s and t divided by the texture q per vertex, the plane of
	  * s * q / q interpolates s
	  */
	 s[i] = has_st ? v[i]->v.s / tq * mmesa->tex_scale_s : 0.0;
	 t[i] = has_st ? v[i]->v.t / tq * mmesa->tex_scale_t : 0.0;
	 q[i] = qmax > 0.0 ? q[i] / qmax : 1.0;
      }
      /* Whole periods do not change repeating textures */
      if (!(mmesa->texctl & MYST_TC_CLAMPU))
	 s0 = floor( MIN3( s[0], s[1], s[2] ) );
      if (!(mmesa->texctl & MYST_TC_CLAMPV))
	 t0 = floor( MIN3( t[0], t[1], t[2] ) );
      for (i = 0; i < 3; i++)
	 a[i] = (s[i] - s0) * q[i] * 16777216.0;
      myst_plane( &p, a, fx, fy, ia, cx, cy );
      mystReg( mmesa, MYST_TMR0, myst_fixed( p.dx ) );
      mystReg( mmesa, MYST_TMR1, myst_fixed( p.dy ) );
      mystReg( mmesa, MYST_TMR6, myst_fixed( p.start ) );
      for (i = 0; i < 3; i++)
	 a[i] = (t[i] - t0) * q[i] * 16777216.0;
      myst_plane( &p, a, fx, fy, ia, cx, cy );
      mystReg( mmesa, MYST_TMR2, myst_fixed( p.dx ) );
      mystReg( mmesa, MYST_TMR3, myst_fixed( p.dy ) );
      mystReg( mmesa, MYST_TMR7, myst_fixed( p.start ) );
      for (i = 0; i < 3; i++)
	 a[i] = q[i] * 16777216.0;
      myst_plane( &p, a, fx, fy, ia, cx, cy );
      mystReg( mmesa, MYST_TMR4, myst_fixed( p.dx ) );
      mystReg( mmesa, MYST_TMR5, myst_fixed( p.dy ) );
      mystReg( mmesa, MYST_TMR8, myst_fixed( p.start ) );
   }

   /* Edges and the one or two trapezoids */
edges:
   myst_edge( &e02, x[0], y[0], x[2], y[2] );
   myst_edge( &e01, x[0], y[0], x[1], y[1] );
   myst_edge( &e12, x[1], y[1], x[2], y[2] );
   mystReg( mmesa, MYST_YDST, y[0] );

   if (cross > 0) {
      myst_left_edge( mmesa, &e02 );
      if (y[1] > y[0]) {
	 myst_right_edge( mmesa, &e01 );
	 myst_trapezoid( mmesa, &e02, &e01, y[1] - y[0] );
      }
      if (y[2] > y[1]) {
	 myst_right_edge( mmesa, &e12 );
	 myst_trapezoid( mmesa, &e02, &e12, y[2] - y[1] );
      }
   } else {
      myst_right_edge( mmesa, &e02 );
      if (y[1] > y[0]) {
	 myst_left_edge( mmesa, &e01 );
	 myst_trapezoid( mmesa, &e01, &e02, y[1] - y[0] );
      }
      if (y[2] > y[1]) {
	 myst_left_edge( mmesa, &e12 );
	 myst_trapezoid( mmesa, &e12, &e02, y[2] - y[1] );
      }
   }
}

/* myst_alpha_check of a constant color, for glBitmap */
enum myst_alpha_result
mystAlphaCheckColor( mystContextPtr mmesa, const GLubyte color[4] )
{
   mystVertex v, *pv = &v;

   memset( &v, 0, sizeof(v) );
   memcpy( v.v.color, color, 4 );
   return myst_alpha_check( mmesa, &pv, 1 );
}

static void myst_fallback_tri( mystContextPtr mmesa, mystVertex *v0,
			       mystVertex *v1, mystVertex *v2 );
static void myst_fallback_line( mystContextPtr mmesa, mystVertex *v0,
				mystVertex *v1 );
static void myst_fallback_point( mystContextPtr mmesa, mystVertex *v0 );

static void
mystEmitTriangle( mystContextPtr mmesa, mystVertex *v0, mystVertex *v1,
		  mystVertex *v2 )
{
   mystVertex *const v[3] = { v0, v1, v2 };

   switch (myst_alpha_check( mmesa, v, 3 )) {
   case MYST_DRAW:
      myst_tri_hw( mmesa, v0, v1, v2 );
      break;
   case MYST_SOFTWARE:
      myst_fallback_tri( mmesa, v0, v1, v2 );
      break;
   default:
      break;
   }
}

static void
myst_draw_triangle( mystContextPtr mmesa, mystVertex *v0, mystVertex *v1,
		    mystVertex *v2 )
{
   mystEmitTriangle( mmesa, v0, v1, v2 );
}

static inline void
myst_draw_quad( mystContextPtr mmesa, mystVertex *v0, mystVertex *v1,
		mystVertex *v2, mystVertex *v3 )
{
   mystEmitTriangle( mmesa, v0, v1, v3 );
   mystEmitTriangle( mmesa, v1, v2, v3 );
}

/* Lines and points as quads, decided as a whole */
static inline void
myst_quad_hw( mystContextPtr mmesa, mystVertex *v0, mystVertex *v1,
	      mystVertex *v2, mystVertex *v3 )
{
   myst_tri_hw( mmesa, v0, v1, v3 );
   myst_tri_hw( mmesa, v1, v2, v3 );
}

static inline void
myst_offset_vertex( mystVertex *dst, const mystVertex *src, GLfloat dx,
		    GLfloat dy )
{
   *dst = *src;
   dst->v.x += dx;
   dst->v.y += dy;
}

/* Points and lines are drawn as quads */
static void
myst_draw_point( mystContextPtr mmesa, mystVertex *tmp )
{
   const GLfloat sz = 0.5 * CLAMP(mmesa->glCtx.Point.Size,
				  mmesa->glCtx.Const.MinPointSize,
				  mmesa->glCtx.Const.MaxPointSize);
   mystVertex q[4];

   switch (myst_alpha_check( mmesa, &tmp, 1 )) {
   case MYST_SOFTWARE:
      myst_fallback_point( mmesa, tmp );
      return;
   case MYST_SKIP:
      return;
   default:
      break;
   }

   myst_offset_vertex( &q[0], tmp, -sz, -sz );
   myst_offset_vertex( &q[1], tmp, sz, -sz );
   myst_offset_vertex( &q[2], tmp, sz, sz );
   myst_offset_vertex( &q[3], tmp, -sz, sz );
   myst_quad_hw( mmesa, &q[0], &q[1], &q[2], &q[3] );
}

static void
myst_draw_line( mystContextPtr mmesa, mystVertex *v0, mystVertex *v1 )
{
   const GLfloat width = CLAMP(mmesa->glCtx.Line.Width,
			       mmesa->glCtx.Const.MinLineWidth,
			       mmesa->glCtx.Const.MaxLineWidth);
   GLfloat dx = v0->v.x - v1->v.x, dy = v0->v.y - v1->v.y;
   GLfloat ix = width * 0.5f, iy = 0;
   mystVertex *const v[2] = { v0, v1 };
   mystVertex q[4];

   switch (myst_alpha_check( mmesa, v, 2 )) {
   case MYST_SOFTWARE:
      myst_fallback_line( mmesa, v0, v1 );
      return;
   case MYST_SKIP:
      return;
   default:
      break;
   }

   if (dx * dx > dy * dy) {
      iy = ix;
      ix = 0;
   }

   myst_offset_vertex( &q[0], v0, -ix, -iy );
   myst_offset_vertex( &q[1], v1, -ix, -iy );
   myst_offset_vertex( &q[2], v1, ix, iy );
   myst_offset_vertex( &q[3], v0, ix, iy );
   myst_quad_hw( mmesa, &q[0], &q[1], &q[2], &q[3] );
}

/***********************************************************************
 *          Macros for t_dd_tritmp.h to draw basic primitives          *
 ***********************************************************************/

#define TRI( a, b, c )				\
do {						\
   if (DO_FALLBACK)				\
      mmesa->draw_tri( mmesa, a, b, c );	\
   else						\
      mystEmitTriangle( mmesa, a, b, c );	\
} while (0)

#define QUAD( a, b, c, d )			\
do {						\
   if (DO_FALLBACK) {				\
      mmesa->draw_tri( mmesa, a, b, d );	\
      mmesa->draw_tri( mmesa, b, c, d );	\
   } else {					\
      myst_draw_quad( mmesa, a, b, c, d );	\
   }						\
} while (0)

#define LINE( v0, v1 )				\
do {						\
   if (DO_FALLBACK)				\
      mmesa->draw_line( mmesa, v0, v1 );	\
   else						\
      myst_draw_line( mmesa, v0, v1 );		\
} while (0)

#define POINT( v0 )				\
do {						\
   if (DO_FALLBACK)				\
      mmesa->draw_point( mmesa, v0 );		\
   else						\
      myst_draw_point( mmesa, v0 );		\
} while (0)


/***********************************************************************
 *              Fallback to swrast for basic primitives                *
 ***********************************************************************/

static void
myst_fallback_tri( mystContextPtr mmesa, mystVertex *v0, mystVertex *v1,
		   mystVertex *v2 )
{
   struct gl_context *ctx = &mmesa->glCtx;
   SWvertex v[3];

   FLUSH_BATCH( mmesa );
   _swsetup_Translate( ctx, v0, &v[0] );
   _swsetup_Translate( ctx, v1, &v[1] );
   _swsetup_Translate( ctx, v2, &v[2] );
   if (ctx->Fog.Enabled)
      mystFogClearCoord( ctx, v, 3 );
   _swrast_render_start( ctx );
   _swrast_Triangle( ctx, &v[0], &v[1], &v[2] );
   _swrast_render_finish( ctx );
}

static void
myst_fallback_line( mystContextPtr mmesa, mystVertex *v0, mystVertex *v1 )
{
   struct gl_context *ctx = &mmesa->glCtx;
   SWvertex v[2];

   FLUSH_BATCH( mmesa );
   _swsetup_Translate( ctx, v0, &v[0] );
   _swsetup_Translate( ctx, v1, &v[1] );
   if (ctx->Fog.Enabled)
      mystFogClearCoord( ctx, v, 2 );
   _swrast_render_start( ctx );
   _swrast_Line( ctx, &v[0], &v[1] );
   _swrast_render_finish( ctx );
}

static void
myst_fallback_point( mystContextPtr mmesa, mystVertex *v0 )
{
   struct gl_context *ctx = &mmesa->glCtx;
   SWvertex v[1];

   FLUSH_BATCH( mmesa );
   _swsetup_Translate( ctx, v0, &v[0] );
   if (ctx->Fog.Enabled)
      mystFogClearCoord( ctx, v, 1 );
   _swrast_render_start( ctx );
   _swrast_Point( ctx, &v[0] );
   _swrast_render_finish( ctx );
}

/***********************************************************************
 *              Build render functions from dd templates               *
 ***********************************************************************/

#define MYST_UNFILLED_BIT	0x1
#define MYST_OFFSET_BIT		0x2
#define MYST_TWOSIDE_BIT	0x4
#define MYST_FLAT_BIT		0x8
#define MYST_FALLBACK_BIT	0x10
#define MYST_MAX_TRIFUNC	0x20

static struct {
   tnl_points_func	points;
   tnl_line_func	line;
   tnl_triangle_func	triangle;
   tnl_quad_func	quad;
} rast_tab[MYST_MAX_TRIFUNC];

#define DO_FALLBACK (IND & MYST_FALLBACK_BIT)
#define DO_OFFSET   (IND & MYST_OFFSET_BIT)
#define DO_UNFILLED (IND & MYST_UNFILLED_BIT)
#define DO_TWOSIDE  (IND & MYST_TWOSIDE_BIT)
#define DO_FLAT     (IND & MYST_FLAT_BIT)
#define DO_TRI       1
#define DO_QUAD      1
#define DO_LINE      1
#define DO_POINTS    1
#define DO_FULL_QUAD 1

#define HAVE_BACK_COLORS  0
#define HAVE_SPEC         1
#define HAVE_HW_FLATSHADE 0
#define VERTEX mystVertex
#define TAB rast_tab

#define DEPTH_SCALE 1.0
#define UNFILLED_TRI unfilled_tri
#define UNFILLED_QUAD unfilled_quad
#define VERT_X(_v) _v->v.x
#define VERT_Y(_v) _v->v.y
#define VERT_Z(_v) _v->v.z
/* Window coordinates are not flipped, y points up as in swrast */
#define AREA_IS_CCW( a ) (a < 0)
#define GET_VERTEX(e) ((mystVertex *) (mmesa->verts + \
				       (e * mmesa->vertex_size * sizeof(int))))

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

/* The secondary color is in the vertex (in place of s) with spec_add only */
#define VERT_SET_SPEC( vtx, c )					\
do {								\
   if (mmesa->spec_add) {					\
      UNCLAMPED_FLOAT_TO_UBYTE((vtx)->ub4[5][0], (c)[0]);	\
      UNCLAMPED_FLOAT_TO_UBYTE((vtx)->ub4[5][1], (c)[1]);	\
      UNCLAMPED_FLOAT_TO_UBYTE((vtx)->ub4[5][2], (c)[2]);	\
   }								\
} while (0)
#define VERT_COPY_SPEC( v0, v1 )				\
do {								\
   if (mmesa->spec_add)						\
      v0->ui[5] = v1->ui[5];					\
} while (0)
#define VERT_SAVE_SPEC( idx )					\
do {								\
   if (mmesa->spec_add)						\
      spec[idx] = v[idx]->ui[5];				\
} while (0)
#define VERT_RESTORE_SPEC( idx )				\
do {								\
   if (mmesa->spec_add)						\
      v[idx]->ui[5] = spec[idx];				\
} while (0)

#define LOCAL_VARS(n)					\
   mystContextPtr mmesa = MYST_CONTEXT(ctx);		\
   GLuint color[n] = { 0 }, spec[n] = { 0 };		\
   (void) color; (void) spec;

/***********************************************************************
 *            Functions to draw basic unfilled primitives              *
 ***********************************************************************/

#define RASTERIZE(x) if (mmesa->raster_primitive != x) \
                        mystRasterPrimitive( ctx, x )
#define RENDER_PRIMITIVE mmesa->render_primitive
#define IND MYST_FALLBACK_BIT
#define TAG(x) x
#include "tnl_dd/t_dd_unfilled.h"
#undef IND

/***********************************************************************
 *                      Generate GL render functions                   *
 ***********************************************************************/

#define IND (0)
#define TAG(x) x
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_OFFSET_BIT)
#define TAG(x) x##_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_TWOSIDE_BIT)
#define TAG(x) x##_twoside
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_TWOSIDE_BIT|MYST_OFFSET_BIT)
#define TAG(x) x##_twoside_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_UNFILLED_BIT)
#define TAG(x) x##_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_OFFSET_BIT|MYST_UNFILLED_BIT)
#define TAG(x) x##_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_TWOSIDE_BIT|MYST_UNFILLED_BIT)
#define TAG(x) x##_twoside_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_TWOSIDE_BIT|MYST_OFFSET_BIT|MYST_UNFILLED_BIT)
#define TAG(x) x##_twoside_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_FALLBACK_BIT)
#define TAG(x) x##_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_OFFSET_BIT|MYST_FALLBACK_BIT)
#define TAG(x) x##_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_TWOSIDE_BIT|MYST_FALLBACK_BIT)
#define TAG(x) x##_twoside_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_TWOSIDE_BIT|MYST_OFFSET_BIT|MYST_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_UNFILLED_BIT|MYST_FALLBACK_BIT)
#define TAG(x) x##_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_OFFSET_BIT|MYST_UNFILLED_BIT|MYST_FALLBACK_BIT)
#define TAG(x) x##_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_TWOSIDE_BIT|MYST_UNFILLED_BIT|MYST_FALLBACK_BIT)
#define TAG(x) x##_twoside_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_TWOSIDE_BIT|MYST_OFFSET_BIT|MYST_UNFILLED_BIT| \
	     MYST_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"


/* Flat shaded versions
 */
#define IND (MYST_FLAT_BIT)
#define TAG(x) x##_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_OFFSET_BIT|MYST_FLAT_BIT)
#define TAG(x) x##_offset_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_TWOSIDE_BIT|MYST_FLAT_BIT)
#define TAG(x) x##_twoside_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_TWOSIDE_BIT|MYST_OFFSET_BIT|MYST_FLAT_BIT)
#define TAG(x) x##_twoside_offset_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_UNFILLED_BIT|MYST_FLAT_BIT)
#define TAG(x) x##_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_OFFSET_BIT|MYST_UNFILLED_BIT|MYST_FLAT_BIT)
#define TAG(x) x##_offset_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_TWOSIDE_BIT|MYST_UNFILLED_BIT|MYST_FLAT_BIT)
#define TAG(x) x##_twoside_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_TWOSIDE_BIT|MYST_OFFSET_BIT|MYST_UNFILLED_BIT|MYST_FLAT_BIT)
#define TAG(x) x##_twoside_offset_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_FALLBACK_BIT|MYST_FLAT_BIT)
#define TAG(x) x##_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_OFFSET_BIT|MYST_FALLBACK_BIT|MYST_FLAT_BIT)
#define TAG(x) x##_offset_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_TWOSIDE_BIT|MYST_FALLBACK_BIT|MYST_FLAT_BIT)
#define TAG(x) x##_twoside_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_TWOSIDE_BIT|MYST_OFFSET_BIT|MYST_FALLBACK_BIT|MYST_FLAT_BIT)
#define TAG(x) x##_twoside_offset_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_UNFILLED_BIT|MYST_FALLBACK_BIT|MYST_FLAT_BIT)
#define TAG(x) x##_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_OFFSET_BIT|MYST_UNFILLED_BIT|MYST_FALLBACK_BIT|MYST_FLAT_BIT)
#define TAG(x) x##_offset_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_TWOSIDE_BIT|MYST_UNFILLED_BIT|MYST_FALLBACK_BIT|MYST_FLAT_BIT)
#define TAG(x) x##_twoside_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (MYST_TWOSIDE_BIT|MYST_OFFSET_BIT|MYST_UNFILLED_BIT| \
	     MYST_FALLBACK_BIT|MYST_FLAT_BIT)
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

#define VERT(x) (mystVertex *)(vertptr + ((x)*vertex_size*sizeof(int)))
#define RENDER_POINTS( start, count )		\
   for ( ; start < count ; start++)		\
      myst_draw_point( mmesa, VERT(ELT(start)) );
#define RENDER_LINE( v0, v1 ) \
   myst_draw_line( mmesa, VERT(v0), VERT(v1) )
#define RENDER_TRI( v0, v1, v2 )  \
   mystEmitTriangle( mmesa, VERT(v0), VERT(v1), VERT(v2) )
#define RENDER_QUAD( v0, v1, v2, v3 ) \
   myst_draw_quad( mmesa, VERT(v0), VERT(v1), VERT(v2), VERT(v3) )
#define INIT(x) mystRenderPrimitive( ctx, x )
#undef LOCAL_VARS
#define LOCAL_VARS						\
    mystContextPtr mmesa = MYST_CONTEXT(ctx);			\
    GLubyte *vertptr = (GLubyte *)mmesa->verts;			\
    const GLuint vertex_size = mmesa->vertex_size;		\
    const GLuint * const elt = TNL_CONTEXT(ctx)->vb.Elts;	\
    (void) elt;
#define RESET_STIPPLE
#define RESET_OCCLUSION
#define PRESERVE_VB_DEFS
#define ELT(x) x
#define TAG(x) myst_##x##_verts
#include "tnl/t_vb_rendertmp.h"
#undef ELT
#undef TAG
#define TAG(x) myst_##x##_elts
#define ELT(x) elt[x]
#include "tnl/t_vb_rendertmp.h"


/**********************************************************************/
/*                   Render clipped primitives                        */
/**********************************************************************/

static void mystRenderClippedPoly( struct gl_context *ctx, const GLuint *elts,
				   GLuint n )
{
   mystContextPtr mmesa = MYST_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   GLuint prim = mmesa->render_primitive;

   /* Render the new vertices as an unclipped polygon. */
   _tnl_RenderClippedPolygon( ctx, elts, n );

   /* Restore the render primitive */
   if (prim != GL_POLYGON)
      tnl->Driver.Render.PrimitiveNotify( ctx, prim );
}

static void mystFastRenderClippedPoly( struct gl_context *ctx,
				       const GLuint *elts, GLuint n )
{
   mystContextPtr mmesa = MYST_CONTEXT( ctx );
   GLubyte *vertptr = (GLubyte *)mmesa->verts;
   const GLuint vertex_size = mmesa->vertex_size;
   mystVertex *start = VERT(elts[0]);
   GLuint i;

   for (i = 2 ; i < n ; i++)
      mystEmitTriangle( mmesa, VERT(elts[i-1]), VERT(elts[i]), start );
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

void mystChooseRenderState( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   mystContextPtr mmesa = MYST_CONTEXT(ctx);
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
      if (flags & DD_TRI_LIGHT_TWOSIDE)    index |= MYST_TWOSIDE_BIT;
      if (flags & DD_TRI_OFFSET)	   index |= MYST_OFFSET_BIT;
      if (flags & DD_TRI_UNFILLED)	   index |= MYST_UNFILLED_BIT;
      if (flags & DD_FLATSHADE)		   index |= MYST_FLAT_BIT;

      mmesa->draw_point = myst_draw_point;
      mmesa->draw_line = myst_draw_line;
      mmesa->draw_tri = myst_draw_triangle;

      /* Hook in fallbacks for specific primitives. */
      if (flags & ANY_FALLBACK_FLAGS) {
	 if (flags & POINT_FALLBACK)
	    mmesa->draw_point = myst_fallback_point;
	 if (flags & LINE_FALLBACK)
	    mmesa->draw_line = myst_fallback_line;
	 if (flags & TRI_FALLBACK)
	    mmesa->draw_tri = myst_fallback_tri;
	 index |= MYST_FALLBACK_BIT;
      }
   }

   if (mmesa->RenderIndex != index) {
      mmesa->RenderIndex = index;

      tnl->Driver.Render.Points = rast_tab[index].points;
      tnl->Driver.Render.Line = rast_tab[index].line;
      tnl->Driver.Render.Triangle = rast_tab[index].triangle;
      tnl->Driver.Render.Quad = rast_tab[index].quad;

      if (index == 0) {
	 tnl->Driver.Render.PrimTabVerts = myst_render_tab_verts;
	 tnl->Driver.Render.PrimTabElts = myst_render_tab_elts;
	 tnl->Driver.Render.ClippedLine = line; /* from tritmp.h */
	 tnl->Driver.Render.ClippedPolygon = mystFastRenderClippedPoly;
      } else {
	 tnl->Driver.Render.PrimTabVerts = _tnl_render_tab_verts;
	 tnl->Driver.Render.PrimTabElts = _tnl_render_tab_elts;
	 tnl->Driver.Render.ClippedLine = _tnl_RenderClippedLine;
	 tnl->Driver.Render.ClippedPolygon = mystRenderClippedPoly;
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

/* All primitives become trapezoids, nothing to switch in the hardware */
void mystRasterPrimitive( struct gl_context *ctx, GLenum prim )
{
   MYST_CONTEXT( ctx )->raster_primitive = prim;
}

static void mystRenderPrimitive( struct gl_context *ctx, GLenum prim )
{
   mystContextPtr mmesa = MYST_CONTEXT(ctx);
   GLuint rprim = reduced_prim[prim];

   mmesa->render_primitive = prim;

   if (rprim == GL_TRIANGLES && (ctx->Polygon.FrontMode != GL_FILL ||
				 ctx->Polygon.BackMode != GL_FILL))
      return;

   if (mmesa->raster_primitive != rprim)
      mystRasterPrimitive( ctx, rprim );
}

/* Lightmap blending: the vertex buffer once per occupied key plane */
static GLboolean mystLightmapPass( struct gl_context *ctx, GLuint pass )
{
   mystContextPtr mmesa = MYST_CONTEXT(ctx);
   const GLuint mask = mmesa->CurrentTexObj->key_plane_mask;
   GLint p = mmesa->lm_plane + 1;

   (void) pass;
   while (p < MYST_LIGHTMAP_PLANES && !(mask & (1u << p)))
      p++;
   if (p >= MYST_LIGHTMAP_PLANES)
      return GL_FALSE;
   mystSetLightmapPlane( mmesa, p );
   return GL_TRUE;
}

static void mystRenderStart( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   mystContextPtr mmesa = MYST_CONTEXT(ctx);

   if (!mystSetVertexFormat( ctx )) {
      mystFallback( ctx, MYST_FALLBACK_TEXTURE, GL_TRUE );
      tnl->Driver.Render.Start( ctx );
      return;
   }

   tnl->Driver.Render.Multipass = NULL;
   if (mmesa->alpha_mode == MYST_ALPHA_LIGHTMAP && mmesa->tex_key) {
      const GLuint mask = mmesa->CurrentTexObj->key_plane_mask;

      mystSetLightmapPlane( mmesa, mask ? ffs( mask ) - 1 : -1 );
      mmesa->lm_first = mmesa->lm_plane;
      if (mask)
	 tnl->Driver.Render.Multipass = mystLightmapPass;
   }
}

static void mystRenderFinish( struct gl_context *ctx )
{
   if (MYST_CONTEXT(ctx)->RenderIndex & MYST_FALLBACK_BIT)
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
   "Fog",
   "Stencil",
   "rasterization fallback option",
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

void mystFallback( struct gl_context *ctx, GLuint bit, GLboolean mode )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   mystContextPtr mmesa = MYST_CONTEXT(ctx);
   GLuint oldfallback = mmesa->Fallback;

   if (mode) {
      mmesa->Fallback |= bit;
      if (oldfallback == 0) {
	 FLUSH_BATCH( mmesa );
	 _swsetup_Wakeup( ctx );
	 mmesa->RenderIndex = ~0;
	 if (MYST_DEBUG & DEBUG_VERBOSE_FALLBACK)
	    fprintf(stderr, "mystique begin rasterization fallback: 0x%x %s\n",
		    bit, getFallbackString(bit));
      }
   } else {
      mmesa->Fallback &= ~bit;
      if (oldfallback == bit) {
	 _swrast_flush( ctx );
	 tnl->Driver.Render.Start = mystRenderStart;
	 tnl->Driver.Render.PrimitiveNotify = mystRenderPrimitive;
	 tnl->Driver.Render.Finish = mystRenderFinish;
	 tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
	 tnl->Driver.Render.CopyPV = _tnl_copy_pv;
	 tnl->Driver.Render.Interp = _tnl_interp;
	 _tnl_invalidate_vertex_state( ctx, ~0 );
	 _tnl_invalidate_vertices( ctx, ~0 );
	 mmesa->vertex_size = 0;
	 mmesa->NewGLState |= _NEW_POLYGON | _NEW_LIGHT | _NEW_LINE |
			      _NEW_POINT;
	 if (MYST_DEBUG & DEBUG_VERBOSE_FALLBACK)
	    fprintf(stderr, "mystique end rasterization fallback: 0x%x %s\n",
		    bit, getFallbackString(bit));
      }
   }
}

void mystInitTriFuncs( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   mystContextPtr mmesa = MYST_CONTEXT(ctx);
   static int firsttime = 1;

   if (firsttime) {
      init_rast_tab();
      firsttime = 0;
   }

   mmesa->RenderIndex = ~0;

   tnl->Driver.Render.Start              = mystRenderStart;
   tnl->Driver.Render.Finish             = mystRenderFinish;
   tnl->Driver.Render.PrimitiveNotify    = mystRenderPrimitive;
   tnl->Driver.Render.ResetLineStipple   = _swrast_ResetLineStipple;
   tnl->Driver.Render.BuildVertices      = _tnl_build_vertices;
   tnl->Driver.Render.CopyPV             = _tnl_copy_pv;
   tnl->Driver.Render.Interp             = _tnl_interp;
}
