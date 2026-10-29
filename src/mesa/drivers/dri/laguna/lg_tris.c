/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * Primitive emission of the CL-GD5465 DRI2 driver: triangles through the
 * HAL setup of lg_setup.c, the render functions built from the tnl_dd
 * templates as in the s3v driver by Max Lingua <sunmax@libero.it>.
 */

#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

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

#include "lg_context.h"
#include "lg_ioctl.h"
#include "lg_tex.h"
#include "lg_tris.h"
#include "lg_vb.h"

static void lgRenderPrimitive( struct gl_context *ctx, GLenum prim );

/***********************************************************************
 *                    Triangle setup                                   *
 ***********************************************************************/

/* W ratios of the HAL: affine up to 1.03, quadratic up to 1.8, beyond the
 * triangle is subdivided (CLVMD3D LinearRatio / MaxWRatio defaults)
 */
#define LG_LINEAR_RATIO		1.03f
#define LG_MAX_W_RATIO		1.8f
#define LG_MAX_SUBDIV		3

/**
 * GL's lambda (GL 1.2 3.8.5) at the centroid, from the plane equations of
 * u/w, v/w and 1/w in window coordinates, u and v in texels of the base
 * level.  Returns GL_FALSE for degenerate triangles.
 */
static GLboolean
lg_tri_lambda( lgContextPtr lmesa, const lgVertex *v0,
	       const lgVertex *v1, const lgVertex *v2, GLfloat *lambda )
{
   const struct lg_tex_level *base = &lmesa->CurrentTexObj->levels[0];
   const GLfloat x1 = v1->v.x - v0->v.x, y1 = v1->v.y - v0->v.y;
   const GLfloat x2 = v2->v.x - v0->v.x, y2 = v2->v.y - v0->v.y;
   const GLfloat area = x1 * y2 - x2 * y1;
   const GLfloat q0 = v0->v.w, q1 = v1->v.w, q2 = v2->v.w;
   const GLfloat qc = (q0 + q1 + q2) * (1.0f / 3.0f);
   GLfloat u0, u1, u2, t0, t1, t2, uc, tc, ia;
   GLfloat dqdx, dqdy, dudx, dudy, dtdx, dtdy, rho2;

   if (area == 0.0f || !(qc > 0.0f))
      return GL_FALSE;

   if (!lmesa->has_tex) {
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

/* Window coordinates (y up, centers at .5) to the engine's (y down,
 * centers on integers)
 */
static inline void
lg_convert( const lgContextPtr lmesa, const lgVertex *v, struct lg_vtx *o,
	    GLfloat h )
{
   o->x = v->v.x - 0.5f;
   o->y = h - v->v.y - 0.5f;
   o->z = v->v.z;
   o->rhw = v->v.w;
   o->r = v->v.color[0];
   o->g = v->v.color[1];
   o->b = v->v.color[2];
   o->a = v->v.color[3];
   o->sr = v->v.specular[0];
   o->sg = v->v.specular[1];
   o->sb = v->v.specular[2];
   o->sa = v->v.specular[3];
   o->u = lmesa->has_tex ? v->v.s : 0.0f;
   o->v = lmesa->has_tex ? v->v.t : 0.0f;

   /* Multiplying blend: black, alpha 1 - luminance (dst * src) or the
    * luminance (dst * (1 - src)) of the fragment colour; textured the
    * texture carries it (the vertex colour is taken white)
    */
   if (lmesa->mul_blend) {
      const GLuint l = (o->r * 77 + o->g * 151 + o->b * 28) >> 8;

      o->a = (lmesa->setup.flags & LAGUNA_PRIM_TEXTURE) ? 255 :
	     lmesa->mul_blend == 2 ? l : 255 - l;
      o->r = o->g = o->b = 0;
   }
}

/*
 * Flat shading: the provoking vertex's specular colour on every vertex, the
 * render templates copy only the primary colour and clipping interpolates
 */
static void
lg_flat_specular( const lgContextPtr lmesa, struct lg_vtx *a,
		  struct lg_vtx *b, struct lg_vtx *c )
{
   const struct lg_vtx *pv = lmesa->glCtx.Light.ProvokingVertex ==
      GL_FIRST_VERTEX_CONVENTION ? a : c ? c : b;
   struct lg_vtx *v[3] = { a, b, c };
   int i;

   for (i = 0; i < 3 && v[i]; i++) {
      v[i]->sr = pv->sr;
      v[i]->sg = pv->sg;
      v[i]->sb = pv->sb;
   }
}

/* Point at t from a to b, texture coordinates perspective correct */
static void
lg_lerp( struct lg_vtx *o, const struct lg_vtx *a, const struct lg_vtx *b,
	 float t )
{
   const float wa = a->rhw, wb = b->rhw;
   const float w = wa + (wb - wa) * t;

   o->x = a->x + (b->x - a->x) * t;
   o->y = a->y + (b->y - a->y) * t;
   o->z = a->z + (b->z - a->z) * t;
   o->rhw = w;
#define LG_LERP_UB(f) o->f = (uint8_t) lrintf( a->f + (b->f - a->f) * t )
   LG_LERP_UB(r); LG_LERP_UB(g); LG_LERP_UB(b); LG_LERP_UB(a);
   LG_LERP_UB(sr); LG_LERP_UB(sg); LG_LERP_UB(sb); LG_LERP_UB(sa);
#undef LG_LERP_UB
   if (w > 0.0f) {
      o->u = (a->u * wa + (b->u * wb - a->u * wa) * t) / w;
      o->v = (a->v * wa + (b->v * wb - a->v * wa) * t) / w;
   } else {
      o->u = a->u + (b->u - a->u) * t;
      o->v = a->v + (b->v - a->v) * t;
   }
}

/* Sutherland-Hodgman against one edge: inside where sign * (coord - lim) <= 0 */
static unsigned
lg_clip_edge( struct lg_vtx *out, const struct lg_vtx *in, unsigned n,
	      int axis, float lim, float sign )
{
   unsigned i, m = 0;

   for (i = 0; i < n; i++) {
      const struct lg_vtx *p = &in[i], *q = &in[(i + 1) % n];
      const float dp = sign * ((axis ? p->y : p->x) - lim);
      const float dq = sign * ((axis ? q->y : q->x) - lim);

      if (dp <= 0.0f)
	 out[m++] = *p;
      if ((dp <= 0.0f) != (dq <= 0.0f))
	 lg_lerp( &out[m++], p, q, dp / (dp - dq) );
   }
   return m;
}

/*
 * Pixels primitives may cover: the scissor rectangle inside the render
 * target.  Returns GL_FALSE if it is empty.
 */
static GLboolean
lg_clip_rect( const lgContextPtr lmesa, GLint *x0, GLint *x1, GLint *y0,
	      GLint *y1 )
{
   const struct lg_renderbuffer *rb = lmesa->draw_rb;

   if (lmesa->draw_none)
      return GL_FALSE;
   *x0 = MAX2( lmesa->clip_x0, 0 );
   *x1 = MIN2( lmesa->clip_x1, (GLint) rb->base.Base.Width );
   *y0 = MAX2( lmesa->clip_y0, 0 );
   *y1 = MIN2( lmesa->clip_y1, (GLint) rb->base.Base.Height );
   if ((LG_DEBUG & DEBUG_VERBOSE_PRIM) && !(*x0 < *x1 && *y0 < *y1))
      fprintf( stderr, "laguna: empty clip %d..%d x %d..%d (buffer %ux%u)\n",
	       lmesa->clip_x0, lmesa->clip_x1, lmesa->clip_y0, lmesa->clip_y1,
	       rb->base.Base.Width, rb->base.Base.Height );
   return *x0 < *x1 && *y0 < *y1;
}

/*
 * Right clip edge relative to the last pixel center: the engine leaves out
 * a pixel whose center is on the right edge (top-left rule, gl-tex-probe
 * RECT=31 lost its last column), 1/256 past it draws the column; the
 * kernel's span bound overestimates by a pixel when the left edge
 * fraction is below that, then the center itself, last a 1/16 pullback
 * for fixed point overshoot.
 */
static const float lg_right_edge[] = { 1.0f / 256.0f, 0.0f, -0.0625f };

/* Setup words of a triangle the kernel accepts, 0 if it draws nothing */
static GLuint
lg_setup_checked( lgContextPtr lmesa, const struct lg_setup *s,
		  const struct lg_vtx *a, const struct lg_vtx *b,
		  const struct lg_vtx *c, GLuint *w )
{
   const struct lg_renderbuffer *rb = lmesa->draw_rb;
   GLuint n = lg_setup_triangle( s, a, b, c, w );

   if (n && !lg_setup_check( w, rb->base.Base.Height,
			     rb->base.Base.Width - 1 ))
      return ~0u;
   return n;
}

/*
 * The kernel rejects triangles reaching outside the render target, so they
 * are clipped to it and the scissor rectangle here: x0-0.5 .. just past
 * the last pixel center x1-1 (lg_right_edge), y0-0.5 .. y1-0.5.
 */
static void
lg_emit_tri( lgContextPtr lmesa, uint32_t flags, const struct lg_vtx *a,
	     const struct lg_vtx *b, const struct lg_vtx *c )
{
   struct lg_setup s = lmesa->setup;
   struct lg_vtx p[2][9];
   /* A triangle clipped by 4 edges is a fan of up to 5 */
   GLuint w[5 * LG_TRI_MAX_DWORDS], n, i, m, used;
   GLint cx0, cx1, cy0, cy1;
   float xmin, xmax, ymin, ymax;
   int pass;

   if (!lg_clip_rect( lmesa, &cx0, &cx1, &cy0, &cy1 ))
      return;
   xmin = cx0 - 0.5f;
   xmax = cx1 - 1.0f;
   ymin = cy0 - 0.5f;
   ymax = cy1 - 0.5f;

   s.flags = flags;
   if (MIN3( a->x, b->x, c->x ) >= xmin && MAX3( a->x, b->x, c->x ) <= xmax &&
       MIN3( a->y, b->y, c->y ) >= ymin && MAX3( a->y, b->y, c->y ) <= ymax) {
      n = lg_setup_checked( lmesa, &s, a, b, c, w );
      if (n != ~0u) {
	 if (n)
	    memcpy( lgAllocVerts( lmesa, n ), w, n * 4 );
	 return;
      }
   }

   for (pass = 0; pass < ARRAY_SIZE(lg_right_edge); pass++) {
      GLboolean ok = GL_TRUE;

      p[0][0] = *a;
      p[0][1] = *b;
      p[0][2] = *c;
      m = lg_clip_edge( p[1], p[0], 3, 0, xmin, -1.0f );
      m = lg_clip_edge( p[0], p[1], m, 0, xmax + lg_right_edge[pass], 1.0f );
      m = lg_clip_edge( p[1], p[0], m, 1, ymin, -1.0f );
      m = lg_clip_edge( p[0], p[1], m, 1, ymax, 1.0f );

      for (i = 2, used = 0; ok && i < m; i++) {
	 n = lg_setup_checked( lmesa, &s, &p[0][0], &p[0][i - 1], &p[0][i],
			       w + used );
	 if (n == ~0u)
	    ok = GL_FALSE;
	 else
	    used += n;
      }
      if (ok) {
	 if (used)
	    memcpy( lgAllocVerts( lmesa, used ), w, used * 4 );
	 return;
      }
   }
   if (LG_DEBUG & DEBUG_VERBOSE_FALLBACK)
      fprintf( stderr, "laguna: triangle outside the kernel bounds dropped\n" );
}

/* Screen midpoint, texture coordinates perspective correct */
static inline void
lg_mid( struct lg_vtx *m, const struct lg_vtx *a, const struct lg_vtx *b )
{
   const float wa = a->rhw, wb = b->rhw, iw = 1.0f / (wa + wb);

   m->x = (a->x + b->x) * 0.5f;
   m->y = (a->y + b->y) * 0.5f;
   m->z = (a->z + b->z) * 0.5f;
   m->rhw = (wa + wb) * 0.5f;
   m->r = (a->r + b->r) >> 1;
   m->g = (a->g + b->g) >> 1;
   m->b = (a->b + b->b) >> 1;
   m->a = (a->a + b->a) >> 1;
   m->sr = (a->sr + b->sr) >> 1;
   m->sg = (a->sg + b->sg) >> 1;
   m->sb = (a->sb + b->sb) >> 1;
   m->sa = (a->sa + b->sa) >> 1;
   m->u = (a->u * wa + b->u * wb) * iw;
   m->v = (a->v * wa + b->v * wb) * iw;
}

static void
lg_tri_textured( lgContextPtr lmesa, const struct lg_vtx *a,
		 const struct lg_vtx *b, const struct lg_vtx *c, int depth )
{
   const float wmin = MIN3( a->rhw, b->rhw, c->rhw );
   const float wmax = MAX3( a->rhw, b->rhw, c->rhw );
   uint32_t flags = lmesa->setup.flags;

   if (!lmesa->tex_persp || !(wmin > 0.0f) || wmax <= wmin * LG_LINEAR_RATIO) {
      flags &= ~LAGUNA_PRIM_PERSPECTIVE;
   } else if (wmax > wmin * LG_MAX_W_RATIO && depth < LG_MAX_SUBDIV) {
      struct lg_vtx ab, bc, ca;

      lg_mid( &ab, a, b );
      lg_mid( &bc, b, c );
      lg_mid( &ca, c, a );
      lg_tri_textured( lmesa, a, &ab, &ca, depth + 1 );
      lg_tri_textured( lmesa, &ab, b, &bc, depth + 1 );
      lg_tri_textured( lmesa, &ca, &bc, c, depth + 1 );
      lg_tri_textured( lmesa, &ab, &bc, &ca, depth + 1 );
      return;
   } else {
      flags |= LAGUNA_PRIM_PERSPECTIVE;
   }
   lg_emit_tri( lmesa, flags, a, b, c );
}

static void
lg_draw_triangle( lgContextPtr lmesa, lgVertex *v0, lgVertex *v1,
		  lgVertex *v2 )
{
   const GLfloat h = lmesa->draw_rb->base.Base.Height;
   struct lg_vtx a, b, c;

   if (lmesa->tex_lod) {
      GLfloat lambda;

      if (lg_tri_lambda( lmesa, v0, v1, v2, &lambda ))
	 lgSelectTexLevel( lmesa, lambda );
   }

   lg_convert( lmesa, v0, &a, h );
   lg_convert( lmesa, v1, &b, h );
   lg_convert( lmesa, v2, &c, h );
   if (!(lmesa->setup.flags & LAGUNA_PRIM_GOURAUD))
      lg_flat_specular( lmesa, &a, &b, &c );

   if (lmesa->setup.flags & LAGUNA_PRIM_TEXTURE)
      lg_tri_textured( lmesa, &a, &b, &c, 0 );
   else
      lg_emit_tri( lmesa, lmesa->setup.flags, &a, &b, &c );
}

static inline void
lg_draw_quad( lgContextPtr lmesa, lgVertex *v0, lgVertex *v1,
	       lgVertex *v2, lgVertex *v3 )
{
   lg_draw_triangle( lmesa, v0, v1, v3 );
   lg_draw_triangle( lmesa, v1, v2, v3 );
}

static inline void
lg_offset_vertex( lgVertex *dst, const lgVertex *src, GLfloat dx,
		   GLfloat dy )
{
   *dst = *src;
   dst->v.x += dx;
   dst->v.y += dy;
}

/* Liang-Barsky against the box of pixel centers, attributes interpolated */
static GLboolean
lg_clip_line( struct lg_vtx *a, struct lg_vtx *b, float xmin, float xmax,
	      float ymin, float ymax )
{
   const struct lg_vtx a0 = *a, b0 = *b;
   const float dx = b0.x - a0.x, dy = b0.y - a0.y;
   const float p[4] = { -dx, dx, -dy, dy };
   const float q[4] = { a0.x - xmin, xmax - a0.x, a0.y - ymin, ymax - a0.y };
   float t0 = 0.0f, t1 = 1.0f;
   int i;

   for (i = 0; i < 4; i++) {
      float t;

      if (p[i] == 0.0f) {
	 if (q[i] < 0.0f)
	    return GL_FALSE;
	 continue;
      }
      t = q[i] / p[i];
      if (p[i] < 0.0f)
	 t0 = MAX2( t0, t );
      else
	 t1 = MIN2( t1, t );
      if (t0 > t1)
	 return GL_FALSE;
   }
   if (t0 > 0.0f)
      lg_lerp( a, &a0, &b0, t0 );
   if (t1 < 1.0f)
      lg_lerp( b, &a0, &b0, t1 );
   return GL_TRUE;
}

/*
 * One pixel wide line clipped to the scissor rectangle, ends in its outer
 * half pixel moved onto the edge pixels; the kernel bounds every
 * step position inside the render target, the box shrinks by 1/16 if
 * fixed point stepping overshoots.
 */
static void
lg_emit_line( lgContextPtr lmesa, uint32_t flags, const struct lg_vtx *a,
	      const struct lg_vtx *b )
{
   const struct lg_renderbuffer *rb = lmesa->draw_rb;
   const int maxx = rb->base.Base.Width - 1;
   struct lg_setup s = lmesa->setup;
   GLuint w[LG_LINE_MAX_DWORDS], n;
   GLint x0, x1, y0, y1;
   int pass;

   if (!lg_clip_rect( lmesa, &x0, &x1, &y0, &y1 ))
      return;

   s.flags = flags;
   for (pass = 0; pass < 2; pass++) {
      const float in = pass * 0.0625f;
      struct lg_vtx p = *a, q = *b;

      if (!lg_clip_line( &p, &q, x0 - 0.5f, x1 - 0.5f, y0 - 0.5f, y1 - 0.5f ))
	 return;
      /* The engine truncates positions (gl-line-pos-probe): +0.5 lights
       * the pixel holding the GL coordinate, y ties stay with the upper
       * GL row like points; ends on the edge pixels
       */
      p.x = CLAMP( p.x + 0.5f, x0 + in, x1 - 1 - in );
      q.x = CLAMP( q.x + 0.5f, x0 + in, x1 - 1 - in );
      p.y = CLAMP( p.y + 0.5f - 1.0f / 65536.0f, y0 + in, y1 - 1 - in );
      q.y = CLAMP( q.y + 0.5f - 1.0f / 65536.0f, y0 + in, y1 - 1 - in );
      n = lg_setup_line( &s, &p, &q, w );
      if (!n)
	 return;
      if (lg_setup_check_line( w, rb->base.Base.Height, maxx )) {
	 memcpy( lgAllocVerts( lmesa, n ), w, n * 4 );
	 return;
      }
   }
   if (LG_DEBUG & DEBUG_VERBOSE_FALLBACK)
      fprintf( stderr, "laguna: line outside the kernel bounds dropped\n" );
}

static void
lg_line_textured( lgContextPtr lmesa, const struct lg_vtx *a,
		  const struct lg_vtx *b, int depth )
{
   const float wmin = MIN2( a->rhw, b->rhw ), wmax = MAX2( a->rhw, b->rhw );
   uint32_t flags = lmesa->setup.flags;

   if (!lmesa->tex_persp || !(wmin > 0.0f) || wmax <= wmin * LG_LINEAR_RATIO) {
      flags &= ~LAGUNA_PRIM_PERSPECTIVE;
   } else if (wmax > wmin * LG_MAX_W_RATIO && depth < LG_MAX_SUBDIV) {
      struct lg_vtx m;

      lg_mid( &m, a, b );
      lg_line_textured( lmesa, a, &m, depth + 1 );
      lg_line_textured( lmesa, &m, b, depth + 1 );
      return;
   } else {
      flags |= LAGUNA_PRIM_PERSPECTIVE;
   }
   lg_emit_line( lmesa, flags, a, b );
}

/* Points of one pixel and lines of one pixel width are engine primitives,
 * larger ones quads
 */
static void
lg_draw_point( lgContextPtr lmesa, lgVertex *tmp )
{
   const GLfloat sz = 0.5 * CLAMP(lmesa->glCtx.Point.Size,
				  lmesa->glCtx.Const.MinPointSize,
				  lmesa->glCtx.Const.MaxPointSize);
   lgVertex q[4];

   if (sz < 0.75f) {
      const struct lg_renderbuffer *rb = lmesa->draw_rb;
      struct lg_vtx v;
      GLuint w[LG_POINT_MAX_DWORDS], n;
      GLint x0, x1, y0, y1, px, py;

      if (!lg_clip_rect( lmesa, &x0, &x1, &y0, &y1 ))
	 return;
      /* No derivatives: the base level */
      if (lmesa->tex_lod)
	 lgSelectTexLevel( lmesa, 0.0f );
      lg_convert( lmesa, tmp, &v, rb->base.Base.Height );
      /* Window x on a pixel border belongs to the right pixel as in GL */
      v.x += 1.0f / 65536.0f;
      n = lg_setup_point( &lmesa->setup, &v, w );
      px = (int32_t) w[1] >> 16;
      py = (int32_t) w[2] >> 16;
      if (px < x0 || px >= x1 || py < y0 || py >= y1)
	 return;
      /* A rounding engine could step past the last column or row:
       * those points are drawn as quads
       */
      if (lg_setup_check_point( w, rb->base.Base.Height,
				rb->base.Base.Width - 1 )) {
	 memcpy( lgAllocVerts( lmesa, n ), w, n * 4 );
	 return;
      }
   }

   lg_offset_vertex( &q[0], tmp, -sz, -sz );
   lg_offset_vertex( &q[1], tmp, sz, -sz );
   lg_offset_vertex( &q[2], tmp, sz, sz );
   lg_offset_vertex( &q[3], tmp, -sz, sz );
   lg_draw_quad( lmesa, &q[0], &q[1], &q[2], &q[3] );
}

static void
lg_draw_line( lgContextPtr lmesa, lgVertex *v0, lgVertex *v1 )
{
   const GLfloat width = CLAMP(lmesa->glCtx.Line.Width,
			       lmesa->glCtx.Const.MinLineWidth,
			       lmesa->glCtx.Const.MaxLineWidth);
   GLfloat dx = v0->v.x - v1->v.x, dy = v0->v.y - v1->v.y;
   GLfloat ix = width * 0.5f, iy = 0;
   lgVertex q[4];

   if (width < 1.5f) {
      const GLfloat h = lmesa->draw_rb->base.Base.Height;
      struct lg_vtx a, b;

      /* GL 1.2 3.4.1 lambda along the line */
      if (lmesa->tex_lod && lmesa->has_tex) {
	 const struct lg_tex_level *base = &lmesa->CurrentTexObj->levels[0];
	 const GLfloat len = MAX2( fabsf( dx ), fabsf( dy ) );
	 const GLfloat du = (v0->v.s - v1->v.s) * base->width;
	 const GLfloat dv = (v0->v.t - v1->v.t) * base->height;

	 if (len > 0.0f)
	    lgSelectTexLevel( lmesa, 0.5f * log2f( (du * du + dv * dv) /
						   (len * len) ) );
      }
      lg_convert( lmesa, v0, &a, h );
      lg_convert( lmesa, v1, &b, h );
      if (!(lmesa->setup.flags & LAGUNA_PRIM_GOURAUD))
	 lg_flat_specular( lmesa, &a, &b, NULL );
      if (lmesa->setup.flags & LAGUNA_PRIM_TEXTURE)
	 lg_line_textured( lmesa, &a, &b, 0 );
      else
	 lg_emit_line( lmesa, lmesa->setup.flags, &a, &b );
      return;
   }

   if (dx * dx > dy * dy) {
      iy = ix;
      ix = 0;
   }

   lg_offset_vertex( &q[0], v0, -ix, -iy );
   lg_offset_vertex( &q[1], v1, -ix, -iy );
   lg_offset_vertex( &q[2], v1, ix, iy );
   lg_offset_vertex( &q[3], v0, ix, iy );
   lg_draw_quad( lmesa, &q[0], &q[1], &q[2], &q[3] );
}

/***********************************************************************
 *          Macros for t_dd_tritmp.h to draw basic primitives          *
 ***********************************************************************/

#define TRI( a, b, c )				\
do {						\
   if (DO_FALLBACK)				\
      lmesa->draw_tri( lmesa, a, b, c );	\
   else						\
      lg_draw_triangle( lmesa, a, b, c );	\
} while (0)

#define QUAD( a, b, c, d )			\
do {						\
   if (DO_FALLBACK) {				\
      lmesa->draw_tri( lmesa, a, b, d );	\
      lmesa->draw_tri( lmesa, b, c, d );	\
   } else {					\
      lg_draw_quad( lmesa, a, b, c, d );	\
   }						\
} while (0)

#define LINE( v0, v1 )				\
do {						\
   if (DO_FALLBACK)				\
      lmesa->draw_line( lmesa, v0, v1 );	\
   else						\
      lg_draw_line( lmesa, v0, v1 );		\
} while (0)

#define POINT( v0 )				\
do {						\
   if (DO_FALLBACK)				\
      lmesa->draw_point( lmesa, v0 );		\
   else						\
      lg_draw_point( lmesa, v0 );		\
} while (0)


/***********************************************************************
 *              Fallback to swrast for basic primitives                *
 ***********************************************************************/

static void
lg_fallback_tri( lgContextPtr lmesa, lgVertex *v0, lgVertex *v1,
		  lgVertex *v2 )
{
   struct gl_context *ctx = &lmesa->glCtx;
   SWvertex v[3];

   FLUSH_BATCH( lmesa );
   _swsetup_Translate( ctx, v0, &v[0] );
   _swsetup_Translate( ctx, v1, &v[1] );
   _swsetup_Translate( ctx, v2, &v[2] );
   _swrast_render_start( ctx );
   _swrast_Triangle( ctx, &v[0], &v[1], &v[2] );
   _swrast_render_finish( ctx );
}

static void
lg_fallback_line( lgContextPtr lmesa, lgVertex *v0, lgVertex *v1 )
{
   struct gl_context *ctx = &lmesa->glCtx;
   SWvertex v[2];

   FLUSH_BATCH( lmesa );
   _swsetup_Translate( ctx, v0, &v[0] );
   _swsetup_Translate( ctx, v1, &v[1] );
   _swrast_render_start( ctx );
   _swrast_Line( ctx, &v[0], &v[1] );
   _swrast_render_finish( ctx );
}

static void
lg_fallback_point( lgContextPtr lmesa, lgVertex *v0 )
{
   struct gl_context *ctx = &lmesa->glCtx;
   SWvertex v[1];

   FLUSH_BATCH( lmesa );
   _swsetup_Translate( ctx, v0, &v[0] );
   _swrast_render_start( ctx );
   _swrast_Point( ctx, &v[0] );
   _swrast_render_finish( ctx );
}

/***********************************************************************
 *              Build render functions from dd templates               *
 ***********************************************************************/

#define LG_UNFILLED_BIT	0x1
#define LG_OFFSET_BIT		0x2
#define LG_TWOSIDE_BIT		0x4
#define LG_FLAT_BIT		0x8
#define LG_FALLBACK_BIT	0x10
#define LG_MAX_TRIFUNC		0x20

static struct {
   tnl_points_func	points;
   tnl_line_func	line;
   tnl_triangle_func	triangle;
   tnl_quad_func	quad;
} rast_tab[LG_MAX_TRIFUNC];

#define DO_FALLBACK (IND & LG_FALLBACK_BIT)
#define DO_OFFSET   (IND & LG_OFFSET_BIT)
#define DO_UNFILLED (IND & LG_UNFILLED_BIT)
#define DO_TWOSIDE  (IND & LG_TWOSIDE_BIT)
#define DO_FLAT     (IND & LG_FLAT_BIT)
#define DO_TRI       1
#define DO_QUAD      1
#define DO_LINE      1
#define DO_POINTS    1
#define DO_FULL_QUAD 1

#define HAVE_BACK_COLORS  0
#define HAVE_SPEC         1
#define HAVE_HW_FLATSHADE 0
#define VERTEX lgVertex
#define TAB rast_tab

#define DEPTH_SCALE 1.0
#define UNFILLED_TRI unfilled_tri
#define UNFILLED_QUAD unfilled_quad
#define VERT_X(_v) _v->v.x
#define VERT_Y(_v) _v->v.y
#define VERT_Z(_v) _v->v.z
/* Window coordinates are not flipped, y points up as in swrast */
#define AREA_IS_CCW( a ) (a < 0)
#define GET_VERTEX(e) ((lgVertex *) (lmesa->verts + \
				      (e * lmesa->vertex_size * sizeof(int))))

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

/* Secondary colour RGB, byte 3 is the fog factor */
#define VERT_SET_SPEC( vtx, c )					\
do {								\
   UNCLAMPED_FLOAT_TO_UBYTE((vtx)->v.specular[0], (c)[0]);	\
   UNCLAMPED_FLOAT_TO_UBYTE((vtx)->v.specular[1], (c)[1]);	\
   UNCLAMPED_FLOAT_TO_UBYTE((vtx)->v.specular[2], (c)[2]);	\
} while (0)

#define VERT_COPY_SPEC( v0, v1 )		\
do {						\
   v0->v.specular[0] = v1->v.specular[0];	\
   v0->v.specular[1] = v1->v.specular[1];	\
   v0->v.specular[2] = v1->v.specular[2];	\
} while (0)

#define VERT_SAVE_SPEC( idx )    spec[idx] = v[idx]->ui[5]
#define VERT_RESTORE_SPEC( idx ) v[idx]->ui[5] = spec[idx]

#define LOCAL_VARS(n)					\
   lgContextPtr lmesa = LG_CONTEXT(ctx);		\
   GLuint color[n] = { 0 }, spec[n] = { 0 };		\
   (void) color; (void) spec;

/***********************************************************************
 *            Functions to draw basic unfilled primitives              *
 ***********************************************************************/

#define RASTERIZE(x) if (lmesa->raster_primitive != x) \
                        lgRasterPrimitive( ctx, x )
#define RENDER_PRIMITIVE lmesa->render_primitive
#define IND LG_FALLBACK_BIT
#define TAG(x) x
#include "tnl_dd/t_dd_unfilled.h"
#undef IND

/***********************************************************************
 *                      Generate GL render functions                   *
 ***********************************************************************/

#define IND (0)
#define TAG(x) x
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_OFFSET_BIT)
#define TAG(x) x##_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_TWOSIDE_BIT)
#define TAG(x) x##_twoside
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_TWOSIDE_BIT|LG_OFFSET_BIT)
#define TAG(x) x##_twoside_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_UNFILLED_BIT)
#define TAG(x) x##_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_OFFSET_BIT|LG_UNFILLED_BIT)
#define TAG(x) x##_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_TWOSIDE_BIT|LG_UNFILLED_BIT)
#define TAG(x) x##_twoside_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_TWOSIDE_BIT|LG_OFFSET_BIT|LG_UNFILLED_BIT)
#define TAG(x) x##_twoside_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_FALLBACK_BIT)
#define TAG(x) x##_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_OFFSET_BIT|LG_FALLBACK_BIT)
#define TAG(x) x##_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_TWOSIDE_BIT|LG_FALLBACK_BIT)
#define TAG(x) x##_twoside_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_TWOSIDE_BIT|LG_OFFSET_BIT|LG_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_UNFILLED_BIT|LG_FALLBACK_BIT)
#define TAG(x) x##_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_OFFSET_BIT|LG_UNFILLED_BIT|LG_FALLBACK_BIT)
#define TAG(x) x##_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_TWOSIDE_BIT|LG_UNFILLED_BIT|LG_FALLBACK_BIT)
#define TAG(x) x##_twoside_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_TWOSIDE_BIT|LG_OFFSET_BIT|LG_UNFILLED_BIT| \
	     LG_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"


/* Flat shaded versions
 */
#define IND (LG_FLAT_BIT)
#define TAG(x) x##_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_OFFSET_BIT|LG_FLAT_BIT)
#define TAG(x) x##_offset_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_TWOSIDE_BIT|LG_FLAT_BIT)
#define TAG(x) x##_twoside_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_TWOSIDE_BIT|LG_OFFSET_BIT|LG_FLAT_BIT)
#define TAG(x) x##_twoside_offset_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_UNFILLED_BIT|LG_FLAT_BIT)
#define TAG(x) x##_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_OFFSET_BIT|LG_UNFILLED_BIT|LG_FLAT_BIT)
#define TAG(x) x##_offset_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_TWOSIDE_BIT|LG_UNFILLED_BIT|LG_FLAT_BIT)
#define TAG(x) x##_twoside_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_TWOSIDE_BIT|LG_OFFSET_BIT|LG_UNFILLED_BIT|LG_FLAT_BIT)
#define TAG(x) x##_twoside_offset_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_FALLBACK_BIT|LG_FLAT_BIT)
#define TAG(x) x##_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_OFFSET_BIT|LG_FALLBACK_BIT|LG_FLAT_BIT)
#define TAG(x) x##_offset_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_TWOSIDE_BIT|LG_FALLBACK_BIT|LG_FLAT_BIT)
#define TAG(x) x##_twoside_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_TWOSIDE_BIT|LG_OFFSET_BIT|LG_FALLBACK_BIT|LG_FLAT_BIT)
#define TAG(x) x##_twoside_offset_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_UNFILLED_BIT|LG_FALLBACK_BIT|LG_FLAT_BIT)
#define TAG(x) x##_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_OFFSET_BIT|LG_UNFILLED_BIT|LG_FALLBACK_BIT|LG_FLAT_BIT)
#define TAG(x) x##_offset_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_TWOSIDE_BIT|LG_UNFILLED_BIT|LG_FALLBACK_BIT|LG_FLAT_BIT)
#define TAG(x) x##_twoside_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LG_TWOSIDE_BIT|LG_OFFSET_BIT|LG_UNFILLED_BIT| \
	     LG_FALLBACK_BIT|LG_FLAT_BIT)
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

#define VERT(x) (lgVertex *)(vertptr + ((x)*vertex_size*sizeof(int)))
#define RENDER_POINTS( start, count )		\
   for ( ; start < count ; start++)		\
      lg_draw_point( lmesa, VERT(ELT(start)) );
#define RENDER_LINE( v0, v1 ) \
   lg_draw_line( lmesa, VERT(v0), VERT(v1) )
#define RENDER_TRI( v0, v1, v2 )  \
   lg_draw_triangle( lmesa, VERT(v0), VERT(v1), VERT(v2) )
#define RENDER_QUAD( v0, v1, v2, v3 ) \
   lg_draw_quad( lmesa, VERT(v0), VERT(v1), VERT(v2), VERT(v3) )
#define INIT(x) lgRenderPrimitive( ctx, x )
#undef LOCAL_VARS
#define LOCAL_VARS						\
    lgContextPtr lmesa = LG_CONTEXT(ctx);			\
    GLubyte *vertptr = (GLubyte *)lmesa->verts;			\
    const GLuint vertex_size = lmesa->vertex_size;		\
    const GLuint * const elt = TNL_CONTEXT(ctx)->vb.Elts;	\
    (void) elt;
#define RESET_STIPPLE
#define RESET_OCCLUSION
#define PRESERVE_VB_DEFS
#define ELT(x) x
#define TAG(x) lg_##x##_verts
#include "tnl/t_vb_rendertmp.h"
#undef ELT
#undef TAG
#define TAG(x) lg_##x##_elts
#define ELT(x) elt[x]
#include "tnl/t_vb_rendertmp.h"


/**********************************************************************/
/*                   Render clipped primitives                        */
/**********************************************************************/

static void lgRenderClippedPoly( struct gl_context *ctx, const GLuint *elts,
				  GLuint n )
{
   lgContextPtr lmesa = LG_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   GLuint prim = lmesa->render_primitive;

   /* Render the new vertices as an unclipped polygon. */
   _tnl_RenderClippedPolygon( ctx, elts, n );

   /* Restore the render primitive */
   if (prim != GL_POLYGON)
      tnl->Driver.Render.PrimitiveNotify( ctx, prim );
}

static void lgFastRenderClippedPoly( struct gl_context *ctx,
				      const GLuint *elts, GLuint n )
{
   lgContextPtr lmesa = LG_CONTEXT( ctx );
   GLubyte *vertptr = (GLubyte *)lmesa->verts;
   const GLuint vertex_size = lmesa->vertex_size;
   lgVertex *start = VERT(elts[0]);
   GLuint i;

   for (i = 2 ; i < n ; i++)
      lg_draw_triangle( lmesa, VERT(elts[i-1]), VERT(elts[i]), start );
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

void lgChooseRenderState( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   lgContextPtr lmesa = LG_CONTEXT(ctx);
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
      if (flags & DD_TRI_LIGHT_TWOSIDE)    index |= LG_TWOSIDE_BIT;
      if (flags & DD_TRI_OFFSET)	   index |= LG_OFFSET_BIT;
      if (flags & DD_TRI_UNFILLED)	   index |= LG_UNFILLED_BIT;
      if (flags & DD_FLATSHADE)	   index |= LG_FLAT_BIT;

      lmesa->draw_point = lg_draw_point;
      lmesa->draw_line = lg_draw_line;
      lmesa->draw_tri = lg_draw_triangle;

      /* Hook in fallbacks for specific primitives. */
      if (flags & ANY_FALLBACK_FLAGS) {
	 if (flags & POINT_FALLBACK)
	    lmesa->draw_point = lg_fallback_point;
	 if (flags & LINE_FALLBACK)
	    lmesa->draw_line = lg_fallback_line;
	 if (flags & TRI_FALLBACK)
	    lmesa->draw_tri = lg_fallback_tri;
	 index |= LG_FALLBACK_BIT;
      }
   }

   if (lmesa->RenderIndex != index) {
      lmesa->RenderIndex = index;

      tnl->Driver.Render.Points = rast_tab[index].points;
      tnl->Driver.Render.Line = rast_tab[index].line;
      tnl->Driver.Render.Triangle = rast_tab[index].triangle;
      tnl->Driver.Render.Quad = rast_tab[index].quad;

      if (index == 0) {
	 tnl->Driver.Render.PrimTabVerts = lg_render_tab_verts;
	 tnl->Driver.Render.PrimTabElts = lg_render_tab_elts;
	 tnl->Driver.Render.ClippedLine = line; /* from tritmp.h */
	 tnl->Driver.Render.ClippedPolygon = lgFastRenderClippedPoly;
      } else {
	 tnl->Driver.Render.PrimTabVerts = _tnl_render_tab_verts;
	 tnl->Driver.Render.PrimTabElts = _tnl_render_tab_elts;
	 tnl->Driver.Render.ClippedLine = _tnl_RenderClippedLine;
	 tnl->Driver.Render.ClippedPolygon = lgRenderClippedPoly;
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

/* Every primitive packet carries its type, nothing to switch in the hardware */
void lgRasterPrimitive( struct gl_context *ctx, GLenum prim )
{
   LG_CONTEXT( ctx )->raster_primitive = prim;
}

static void lgRenderPrimitive( struct gl_context *ctx, GLenum prim )
{
   lgContextPtr lmesa = LG_CONTEXT(ctx);
   GLuint rprim = reduced_prim[prim];

   lmesa->render_primitive = prim;

   if (rprim == GL_TRIANGLES && (ctx->Polygon.FrontMode != GL_FILL ||
				 ctx->Polygon.BackMode != GL_FILL))
      return;

   if (lmesa->raster_primitive != rprim)
      lgRasterPrimitive( ctx, rprim );
}

static void lgRenderStart( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);

   if (!lgSetVertexFormat( ctx )) {
      lgFallback( ctx, LG_FALLBACK_TEXTURE, GL_TRUE );
      tnl->Driver.Render.Start( ctx );
   }
}

static void lgRenderFinish( struct gl_context *ctx )
{
   if (LG_CONTEXT(ctx)->RenderIndex & LG_FALLBACK_BIT)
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
   "rasterization fallback option"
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

void lgFallback( struct gl_context *ctx, GLuint bit, GLboolean mode )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   lgContextPtr lmesa = LG_CONTEXT(ctx);
   GLuint oldfallback = lmesa->Fallback;

   if (mode) {
      lmesa->Fallback |= bit;
      if (oldfallback == 0) {
	 FLUSH_BATCH( lmesa );
	 _swsetup_Wakeup( ctx );
	 lmesa->RenderIndex = ~0;
	 lg_trace("F 0x%x %s\n", bit, getFallbackString(bit));
	 if (LG_DEBUG & DEBUG_VERBOSE_FALLBACK)
	    fprintf(stderr, "laguna begin rasterization fallback: 0x%x %s\n",
		    bit, getFallbackString(bit));
      }
   } else {
      lmesa->Fallback &= ~bit;
      if (oldfallback == bit) {
	 _swrast_flush( ctx );
	 tnl->Driver.Render.Start = lgRenderStart;
	 tnl->Driver.Render.PrimitiveNotify = lgRenderPrimitive;
	 tnl->Driver.Render.Finish = lgRenderFinish;
	 tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
	 tnl->Driver.Render.CopyPV = _tnl_copy_pv;
	 tnl->Driver.Render.Interp = _tnl_interp;
	 _tnl_invalidate_vertex_state( ctx, ~0 );
	 _tnl_invalidate_vertices( ctx, ~0 );
	 lmesa->vertex_size = 0;
	 lmesa->NewGLState |= _NEW_POLYGON | _NEW_LIGHT | _NEW_LINE |
			      _NEW_POINT;
	 if (LG_DEBUG & DEBUG_VERBOSE_FALLBACK)
	    fprintf(stderr, "laguna end rasterization fallback: 0x%x %s\n",
		    bit, getFallbackString(bit));
      }
   }
}

void lgInitTriFuncs( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   lgContextPtr lmesa = LG_CONTEXT(ctx);
   static int firsttime = 1;

   if (firsttime) {
      init_rast_tab();
      firsttime = 0;
   }

   lmesa->RenderIndex = ~0;

   tnl->Driver.Render.Start              = lgRenderStart;
   tnl->Driver.Render.Finish             = lgRenderFinish;
   tnl->Driver.Render.PrimitiveNotify    = lgRenderPrimitive;
   tnl->Driver.Render.ResetLineStipple   = _swrast_ResetLineStipple;
   tnl->Driver.Render.BuildVertices      = _tnl_build_vertices;
   tnl->Driver.Render.CopyPV             = _tnl_copy_pv;
   tnl->Driver.Render.Interp             = _tnl_interp;
}
