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
 * \file pm2_tris.c
 * Primitives: software T&L vertices are fed to the Delta setup unit, which
 * computes the edge, color, depth, fog and texture gradients of triangles
 * and lines (TVP4020 PRM 5.2, p.42-47).  Points and wide lines are drawn as
 * quads.  The three Delta vertex stores are tracked so strips and fans
 * load one vertex per triangle.
 */

#include <math.h>
#include <string.h>
#include <strings.h>

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "main/framebuffer.h"
#include "main/state.h"
#include "util/u_math.h"

#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"
#include "tnl/t_vertex.h"

#include "drm-uapi/glint_drm.h"
#include "pm2_context.h"
#include "pm2_regs.h"

static void pm2RasterPrimitive(struct gl_context *ctx, GLenum prim);
static void pm2RenderPrimitive(struct gl_context *ctx, GLenum prim);

static const GLenum reduced_prim[GL_POLYGON + 1] = {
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

static const GLuint pm2_vertex_store[3] = {
   PM2_V0FLOAT, PM2_V1FLOAT, PM2_V2FLOAT
};

/* Dwords of one vertex: color, fog, x, y, z and s, t, q */
#define PM2_VERTEX_DWORDS	(1 + 8 + 1 + 3 + 1 + 3)	/* unit 1 on the Permedia 3 */


/* ================================================================
 * Software rasterization of single primitives
 */

/* swrast stays started over consecutive software primitives */
static void
pm2SwStart(pm2ContextPtr pm2)
{
   if (pm2->sw_active)
      return;
   _swrast_render_start(&pm2->glCtx);
   pm2->sw_active = GL_TRUE;
}

void
pm2SwFinish(pm2ContextPtr pm2)
{
   if (!pm2->sw_active)
      return;
   pm2->sw_active = GL_FALSE;
   _swrast_render_finish(&pm2->glCtx);
}

static void
pm2_sw_tri(pm2ContextPtr pm2, pm2Vertex *v0, pm2Vertex *v1, pm2Vertex *v2)
{
   struct gl_context *ctx = &pm2->glCtx;
   SWvertex v[3];

   _swsetup_Translate(ctx, v0, &v[0]);
   _swsetup_Translate(ctx, v1, &v[1]);
   _swsetup_Translate(ctx, v2, &v[2]);
   pm2SwStart(pm2);
   _swrast_Triangle(ctx, &v[0], &v[1], &v[2]);
}

static void
pm2_sw_line(pm2ContextPtr pm2, pm2Vertex *v0, pm2Vertex *v1)
{
   struct gl_context *ctx = &pm2->glCtx;
   SWvertex v[2];

   _swsetup_Translate(ctx, v0, &v[0]);
   _swsetup_Translate(ctx, v1, &v[1]);
   pm2SwStart(pm2);
   _swrast_Line(ctx, &v[0], &v[1]);
}

static void
pm2_sw_point(pm2ContextPtr pm2, pm2Vertex *v0)
{
   struct gl_context *ctx = &pm2->glCtx;
   SWvertex v[1];

   _swsetup_Translate(ctx, v0, &v[0]);
   pm2SwStart(pm2);
   _swrast_Point(ctx, &v[0]);
}


/* ================================================================
 * Hardware primitives
 */

static uint32_t *
pm2_emit_vertex(const pm2ContextPtr pm2, uint32_t *p, GLuint store,
                const pm2Vertex *v)
{
   const GLfloat *f = v->f;

   *p++ = GLINT_CMD_INCREMENT(store + PM2_VS_R, 8);
   *p++ = fui(f[PM2_V_R]);
   *p++ = fui(f[PM2_V_G]);
   *p++ = fui(f[PM2_V_B]);
   *p++ = fui(f[PM2_V_A]);
   *p++ = fui(pm2->fog_enabled ? f[PM2_V_F] : 1.0f);
   *p++ = fui(f[PM2_V_X]);
   *p++ = fui(f[PM2_V_Y]);
   *p++ = fui(f[PM2_V_Z]);

   /* Perspective correct: s/w, t/w, q/w, normalized by the Delta unit */
   if (pm2->tex_enabled) {
      const GLfloat w = f[PM2_V_W];
      const GLfloat q = pm2->tex_has_q ? f[pm2->tex_q] : 1.0f;

      /* Permedia 3: map units, 1.0 the map size */
      const GLfloat unit = pm2->pm3 ? 1.0f : PM2_DELTA_ST_UNIT;

      const GLfloat kw = w * pm2->tex_k;

      *p++ = GLINT_CMD_INCREMENT(store + PM2_VS_S, 3);
      *p++ = fui((f[PM2_V_S] * pm2->tex_scale_s - pm2->tex_off_s * q) * kw * unit);
      *p++ = fui((f[PM2_V_T] * pm2->tex_scale_t - pm2->tex_off_t * q) * kw * unit);
      *p++ = fui(q * kw);
      /* 3D: unit 1 indexes the depth by r/w */
      if (pm2->tex_q == PM2_V_Q3) {
         const GLfloat kw1 = w * pm2->tex1_k;

         *p++ = GLINT_CMD_INCREMENT(store + PM3_VS_S1, 3);
         *p++ = fui((f[PM2_V_R3] - pm2->tex_off_r * q) * kw1);
         *p++ = fui(0.0f);
         *p++ = fui(q * kw1);
      }
   }
   /* Permedia 3 unit 1: s1/w, t1/w, q1/w in the Fixed store of the vertex */
   if (pm2->tex1_enabled) {
      const GLfloat w = f[PM2_V_W] * pm2->tex1_k;
      const GLfloat q = pm2->tex1_has_q ? f[PM2_V_Q1] : 1.0f;

      *p++ = GLINT_CMD_INCREMENT(store + PM3_VS_S1, 3);
      *p++ = fui((f[PM2_V_S1] - pm2->tex1_off_s * q) * w);
      *p++ = fui((f[PM2_V_T1] - pm2->tex1_off_t * q) * w);
      *p++ = fui(q * w);
   }
   return p;
}

/* Load the vertices into Delta stores, keeping those already loaded */
static uint32_t *
pm2_load_vertices(pm2ContextPtr pm2, uint32_t *p, pm2Vertex **v, GLuint n)
{
   GLuint used = 0, need = (1 << n) - 1;
   GLuint i, s;

   if (!pm2->slot_reuse)
      pm2->slot_gen++;

   for (i = 0; i < n; i++) {
      for (s = 0; s < 3; s++) {
         if (!(used & (1 << s)) && pm2->slot[s] == v[i] &&
             pm2->slot_valid[s] == pm2->slot_gen) {
            used |= 1 << s;
            need &= ~(1 << i);
            break;
         }
      }
   }

   for (i = 0; i < n; i++) {
      if (!(need & (1 << i)))
         continue;
      for (s = 0; used & (1 << s); s++)
         ;
      used |= 1 << s;
      p = pm2_emit_vertex(pm2, p, pm2_vertex_store[s], v[i]);
      pm2->slot[s] = v[i];
      pm2->slot_valid[s] = pm2->slot_gen;
   }
   return p;
}

/* Vertex coordinates are loaded into V0 and V1 for DrawLine01 */
static uint32_t *
pm2_load_line(pm2ContextPtr pm2, uint32_t *p, pm2Vertex *v0, pm2Vertex *v1)
{
   pm2Vertex *v[2] = { v0, v1 };
   GLuint i;

   for (i = 0; i < 2; i++) {
      if (pm2->slot_reuse && pm2->slot[i] == v[i] &&
          pm2->slot_valid[i] == pm2->slot_gen)
         continue;
      p = pm2_emit_vertex(pm2, p, pm2_vertex_store[i], v[i]);
      pm2->slot[i] = v[i];
      pm2->slot_valid[i] = pm2->slot_gen;
   }
   return p;
}

static GLboolean
pm2_alpha_pass(GLenum func, GLubyte a, GLubyte ref)
{
   switch (func) {
   case GL_NEVER:    return GL_FALSE;
   case GL_LESS:     return a < ref;
   case GL_EQUAL:    return a == ref;
   case GL_LEQUAL:   return a <= ref;
   case GL_GREATER:  return a > ref;
   case GL_NOTEQUAL: return a != ref;
   case GL_GEQUAL:   return a >= ref;
   default:          return GL_TRUE;
   }
}

static GLubyte
pm2_vertex_alpha(const pm2Vertex *v)
{
   GLubyte a;

   UNCLAMPED_FLOAT_TO_UBYTE(a, v->f[PM2_V_A]);
   return a;
}

/* Chroma bounds of the texel alpha for fragment alpha = texel * vertex alpha */
static void
pm2_alpha_bounds(pm2ContextPtr pm2, GLubyte va)
{
   pm2->alpha_scaled = va;
   pm2->dirty |= PM2_UPLOAD_ALPHA;
   pm2UpdateAlphaTest(pm2);
}

/*
 * Per primitive decisions: alpha varying across a primitive where it
 * matters and alpha tests decided on the CPU.  Returns 0 to draw in
 * hardware, 1 to skip, 2 for software rasterization.
 */
static int
pm2_prim_alpha(pm2ContextPtr pm2, pm2Vertex **v, GLuint n)
{
   GLubyte a0 = 0;
   GLuint i;

   if (!pm2->alpha_varies && pm2->alpha_test == PM2_ALPHA_OFF)
      return 0;

   a0 = pm2_vertex_alpha(v[0]);
   if (pm2->alpha_varies) {
      for (i = 1; i < n; i++)
         if (pm2_vertex_alpha(v[i]) != a0)
            return 2;
   }

   switch (pm2->alpha_test) {
   case PM2_ALPHA_CPU:
      return pm2_alpha_pass(pm2->alpha_func, a0, pm2->alpha_ref) ? 0 : 1;
   case PM2_ALPHA_CHROMA:
      if (pm2->alpha_modulate) {
         if (!a0)
            return pm2_alpha_pass(pm2->alpha_func, 0, pm2->alpha_ref) ? 0 : 1;
         if (a0 != pm2->alpha_scaled)
            pm2_alpha_bounds(pm2, a0);
      }
      return 0;
   default:
      return 0;
   }
}

/* Unit 0 coordinate c divided by q */
static GLfloat
pm3_coord(const pm2ContextRec *pm2, const pm2Vertex *v, GLuint c)
{
   const GLfloat q = pm2->tex_has_q && v->f[pm2->tex_q] != 0.0f ?
                    v->f[pm2->tex_q] : 1.0f;

   return v->f[c] / q;
}

/* Unit 1 coordinate c divided by q1 */
static GLfloat
pm3_coord1(const pm2ContextRec *pm2, const pm2Vertex *v, GLuint c)
{
   const GLfloat q = pm2->tex1_has_q && v->f[PM2_V_Q1] != 0.0f ? v->f[PM2_V_Q1] : 1.0f;

   return v->f[c] / q;
}

/* Whole periods to move coordinates in [min, max] by, outside +-range */
static GLfloat
pm2_period_offset(GLfloat min, GLfloat max, GLfloat period, GLfloat range)
{
   if (period == 0.0f || (min >= -range && max <= range))
      return 0.0f;
   return floorf(min / period) * period;
}

/*
 * Texture coordinates of repeated maps far from the origin are moved by
 * whole periods: the Permedia 2 coordinate range ends at +-2048 texels,
 * Permedia 3 mirrored repeat samples within 8 map units (measured).
 */
static void
pm2_repeat_offset(pm2ContextPtr pm2, pm2Vertex **v, GLuint n)
{
   GLfloat smin = 0.0f, tmin = 0.0f, smax = 0.0f, tmax = 0.0f;
   GLfloat off_s, off_t;
   GLuint i;

   /* offsets of an earlier repeated texture */
   if (!(pm2->tex_period_s || pm2->tex_period_t || pm2->tex1_period_s ||
         pm2->tex1_period_t || pm2->tex_period_r)) {
      if (pm2->tex_off_s || pm2->tex_off_t || pm2->tex_off_r ||
          pm2->tex1_off_s || pm2->tex1_off_t) {
         pm2->tex_off_s = pm2->tex_off_t = pm2->tex_off_r = 0.0f;
         pm2->tex1_off_s = pm2->tex1_off_t = 0.0f;
         pm2->slot_gen++;
      }
      return;
   }

   for (i = 0; i < n; i++) {
      const GLfloat s = pm3_coord(pm2, v[i], PM2_V_S) * pm2->tex_scale_s;
      const GLfloat t = pm3_coord(pm2, v[i], PM2_V_T) * pm2->tex_scale_t;

      smin = i ? MIN2(smin, s) : s;
      smax = i ? MAX2(smax, s) : s;
      tmin = i ? MIN2(tmin, t) : t;
      tmax = i ? MAX2(tmax, t) : t;
   }

   const GLfloat range = pm2->pm3 ? 2.0f : 1024.0f;

   off_s = pm2_period_offset(smin, smax, pm2->tex_period_s * pm2->tex_scale_s, range);
   off_t = pm2_period_offset(tmin, tmax, pm2->tex_period_t * pm2->tex_scale_t, range);
   if (off_s != pm2->tex_off_s || off_t != pm2->tex_off_t) {
      pm2->tex_off_s = off_s;
      pm2->tex_off_t = off_t;
      pm2->slot_gen++;
   }

   /* 3D: r in map units */
   if (pm2->tex_q == PM2_V_Q3) {
      GLfloat rmin = 0.0f, rmax = 0.0f, off_r;

      for (i = 0; i < n; i++) {
         const GLfloat r = pm3_coord(pm2, v[i], PM2_V_R3);

         rmin = i ? MIN2(rmin, r) : r;
         rmax = i ? MAX2(rmax, r) : r;
      }
      off_r = pm2_period_offset(rmin, rmax, pm2->tex_period_r, range);
      if (off_r != pm2->tex_off_r) {
         pm2->tex_off_r = off_r;
         pm2->slot_gen++;
      }
   }

   /* Permedia 3 unit 1, in map units */
   if (pm2->tex1_enabled) {
      for (i = 0; i < n; i++) {
         const GLfloat s = pm3_coord1(pm2, v[i], PM2_V_S1);
         const GLfloat t = pm3_coord1(pm2, v[i], PM2_V_T1);

         smin = i ? MIN2(smin, s) : s;
         smax = i ? MAX2(smax, s) : s;
         tmin = i ? MIN2(tmin, t) : t;
         tmax = i ? MAX2(tmax, t) : t;
      }
      off_s = pm2_period_offset(smin, smax, pm2->tex1_period_s, range);
      off_t = pm2_period_offset(tmin, tmax, pm2->tex1_period_t, range);
      if (off_s != pm2->tex1_off_s || off_t != pm2->tex1_off_t) {
         pm2->tex1_off_s = off_s;
         pm2->tex1_off_t = off_t;
         pm2->slot_gen++;
      }
   }
}

/*
 * Permedia 3 texture coordinates within the sampled range (measured with
 * tools/gl-wrap-probe): clamped axes in [-8, 8) map units, mirrored repeat
 * spans below 6 so the offset brings them there, repeat unlimited
 */
static GLboolean
pm3_tex_range_ok(const pm2ContextRec *pm2, pm2Vertex **v, GLuint n)
{
   const GLuint c0[3] = { PM2_V_S, PM2_V_T, PM2_V_R3 };
   const GLfloat p0[3] = { pm2->tex_period_s, pm2->tex_period_t, pm2->tex_period_r };
   const GLuint c1[2] = { PM2_V_S1, PM2_V_T1 };
   const GLfloat p1[2] = { pm2->tex1_period_s, pm2->tex1_period_t };
   GLuint a, i;

   for (a = 0; a < (pm2->tex_q == PM2_V_Q3 ? 3u : 2u) && pm2->tex_enabled; a++) {
      GLfloat min = 0.0f, max = 0.0f;

      if (p0[a] == 1.0f)
         continue;
      for (i = 0; i < n; i++) {
         const GLfloat c = pm3_coord(pm2, v[i], c0[a]);

         min = i ? MIN2(min, c) : c;
         max = i ? MAX2(max, c) : c;
      }
      if (p0[a] == 0.0f ? (min < -8.0f || max >= 7.875f) : max - min >= 6.0f)
         return GL_FALSE;
   }
   for (a = 0; a < 2 && pm2->tex1_enabled; a++) {
      GLfloat min = 0.0f, max = 0.0f;

      if (p1[a] == 1.0f)
         continue;
      for (i = 0; i < n; i++) {
         const GLfloat c = pm3_coord1(pm2, v[i], c1[a]);

         min = i ? MIN2(min, c) : c;
         max = i ? MAX2(max, c) : c;
      }
      if (p1[a] == 0.0f ? (min < -8.0f || max >= 7.875f) : max - min >= 6.0f)
         return GL_FALSE;
   }
   return GL_TRUE;
}

#define PM3_STQ_MAX		1.875f

/* Power of two scale bringing m within PM3_STQ_MAX, k kept while it fits */
static GLfloat
pm3_stq_scale(GLfloat k, GLfloat m)
{
   GLuint i;

   if (m * k <= PM3_STQ_MAX && (k >= 1.0f || m * k * 2.0f > PM3_STQ_MAX))
      return k;
   k = 1.0f;
   for (i = 0; i < 64 && m * k > PM3_STQ_MAX; i++)
      k *= 0.5f;
   return k;
}

/*
 * Permedia 3: S, T, Q given to the Delta unit (s/w, t/w, q/w) beyond +-2
 * sample wrong texels (measured with tools/gl-wrap-probe, the texture space
 * s/q is not limited).  Each unit's values of a primitive are scaled by
 * a common power of two, which keeps s/q.
 */
static void
pm3_stq_normalize(pm2ContextPtr pm2, pm2Vertex **v, GLuint n)
{
   GLfloat m0 = 0.0f, m1 = 0.0f, k0, k1;
   GLuint i;

   for (i = 0; i < n; i++) {
      const GLfloat *f = v[i]->f;
      const GLfloat w = f[PM2_V_W];
      const GLfloat q = pm2->tex_has_q ? f[pm2->tex_q] : 1.0f;

      m0 = MAX2(m0, fabsf((f[PM2_V_S] * pm2->tex_scale_s - pm2->tex_off_s * q) * w));
      m0 = MAX2(m0, fabsf((f[PM2_V_T] * pm2->tex_scale_t - pm2->tex_off_t * q) * w));
      m0 = MAX2(m0, fabsf(q * w));
      if (pm2->tex_q == PM2_V_Q3) {
         m1 = MAX2(m1, fabsf((f[PM2_V_R3] - pm2->tex_off_r * q) * w));
         m1 = MAX2(m1, fabsf(q * w));
      } else if (pm2->tex1_enabled) {
         const GLfloat q1 = pm2->tex1_has_q ? f[PM2_V_Q1] : 1.0f;

         m1 = MAX2(m1, fabsf((f[PM2_V_S1] - pm2->tex1_off_s * q1) * w));
         m1 = MAX2(m1, fabsf((f[PM2_V_T1] - pm2->tex1_off_t * q1) * w));
         m1 = MAX2(m1, fabsf(q1 * w));
      }
   }
   k0 = pm3_stq_scale(pm2->tex_k, m0);
   k1 = pm3_stq_scale(pm2->tex1_k, m1);
   if (k0 != pm2->tex_k || k1 != pm2->tex1_k) {
      pm2->tex_k = k0;
      pm2->tex1_k = k1;
      pm2->slot_gen++;
   }
}

/*
 * Permedia 3 level of detail of a triangle for one unit (s, t at float
 * index c, c + 1, q at c + 2), the nearest level in 8.8 fixed point as
 * the Windows driver sends it with two textures
 */
static GLuint
pm3_tri_lod(const pm2ContextRec *pm2, pm2Vertex **v, GLuint c, GLboolean has_q,
            GLfloat w0, GLfloat h0, GLfloat bias, GLuint levels)
{
   GLfloat st[3][2], r = -1.0f, lod;
   GLuint i;

   for (i = 0; i < 3; i++) {
      const GLfloat q = has_q && v[i]->f[c + 2] != 0.0f ? v[i]->f[c + 2] : 1.0f;

      st[i][0] = v[i]->f[c] / q * w0;
      st[i][1] = v[i]->f[c + 1] / q * h0;
   }
   for (i = 0; i < 3; i++) {
      const GLuint j = (i + 1) % 3;
      const GLfloat dx = v[j]->f[PM2_V_X] - v[i]->f[PM2_V_X];
      const GLfloat dy = v[j]->f[PM2_V_Y] - v[i]->f[PM2_V_Y];
      const GLfloat ds = st[j][0] - st[i][0], dt = st[j][1] - st[i][1];
      const GLfloat len2 = dx * dx + dy * dy;

      if (len2 > 1e-6f)
         r = MAX2(r, (ds * ds + dt * dt) / len2);
   }
   lod = r > 0.0f ? 0.5f * log2f(r) + bias : 0.0f;
   lod = CLAMP(floorf(lod + 0.5f), 0.0f, (GLfloat) (levels - 1));
   return (GLuint) lod << 8;
}

static void
pm2_hw_tri_emit(pm2ContextPtr pm2, pm2Vertex **v)
{
   uint32_t *p;

   if (pm2->tex_enabled) {
      if (pm2->tex_lod &&
          pm2SelectTexLevel(pm2, pm2TriangleLod(pm2, v[0], v[1], v[2])))
         pm2->slot_gen++;
      pm2_repeat_offset(pm2, v, 3);
      if (pm2->pm3)
         pm3_stq_normalize(pm2, v, 3);
   }

   p = pm2AllocRegs(pm2, 3 * PM2_VERTEX_DWORDS + 2 + 4);
   if (!p)
      return;
   p = pm2_load_vertices(pm2, p, v, 3);
   if (pm2->tex_lod_tri) {
      p = pm2_out(p, PM3_LOD, pm3_tri_lod(pm2, v, PM2_V_S, pm2->tex_has_q,
                                          pm2->tex_level0_w, pm2->tex_level0_h,
                                          pm2->tex_lod_bias, pm2->tex->num_levels));
      p = pm2_out(p, PM3_LOD1, pm3_tri_lod(pm2, v, PM2_V_S1, pm2->tex1_has_q,
                                           pm2->tex1_level0_w, pm2->tex1_level0_h,
                                           pm2->tex1_lod_bias, pm2->tex1_levels));
   }
   p = pm2_out(p, PM2_DRAWTRIANGLE, pm2->draw_cmd);
   pm2CommitRegs(pm2, p);
}

static void
pm2_hw_tri(pm2ContextPtr pm2, pm2Vertex *v0, pm2Vertex *v1, pm2Vertex *v2)
{
   pm2Vertex *v[3] = { v0, v1, v2 };

   /* Culling in the hardware coordinates, y grows downwards */
   if (pm2->cull) {
      const GLfloat cc = (v0->f[PM2_V_X] - v2->f[PM2_V_X]) *
                         (v1->f[PM2_V_Y] - v2->f[PM2_V_Y]) -
                         (v0->f[PM2_V_Y] - v2->f[PM2_V_Y]) *
                         (v1->f[PM2_V_X] - v2->f[PM2_V_X]);
      const GLboolean front = pm2->front_ccw ? cc < 0.0f : cc > 0.0f;

      if (pm2->cull & (front ? 2 : 1))
         return;
   }

   switch (pm2_prim_alpha(pm2, v, 3)) {
   case 1:
      return;
   case 2:
      pm2_sw_tri(pm2, v0, v1, v2);
      return;
   }
   /* coordinates the Permedia 3 can not sample */
   if (pm2->pm3 && pm2->tex_enabled && !pm3_tex_range_ok(pm2, v, 3)) {
      pm2_sw_tri(pm2, v0, v1, v2);
      return;
   }
   pm2SwFinish(pm2);
   pm2_hw_tri_emit(pm2, v);
}

static void
pm2_hw_quad(pm2ContextPtr pm2, pm2Vertex *v0, pm2Vertex *v1, pm2Vertex *v2,
            pm2Vertex *v3)
{
   pm2_hw_tri(pm2, v0, v1, v3);
   pm2_hw_tri(pm2, v1, v2, v3);
}

/* Square of size around the vertex position as two triangles */
static void
pm2_hw_quad_around(pm2ContextPtr pm2, const pm2Vertex *c, GLfloat dx0,
                   GLfloat dy0, GLfloat dx1, GLfloat dy1)
{
   pm2Vertex q[4];
   GLuint i;

   for (i = 0; i < 4; i++)
      q[i] = *c;
   q[0].f[PM2_V_X] += -dx0 - dx1;
   q[0].f[PM2_V_Y] += -dy0 - dy1;
   q[1].f[PM2_V_X] += dx0 - dx1;
   q[1].f[PM2_V_Y] += dy0 - dy1;
   q[2].f[PM2_V_X] += dx0 + dx1;
   q[2].f[PM2_V_Y] += dy0 + dy1;
   q[3].f[PM2_V_X] += -dx0 + dx1;
   q[3].f[PM2_V_Y] += -dy0 + dy1;

   /* the stack vertices must not be found in the stores later */
   pm2->slot_gen++;
   pm2_hw_tri(pm2, &q[0], &q[1], &q[3]);
   pm2_hw_tri(pm2, &q[1], &q[2], &q[3]);
   pm2->slot_gen++;
}

static void
pm2_hw_point(pm2ContextPtr pm2, pm2Vertex *v0)
{
   const GLfloat r = 0.5f * CLAMP(pm2->glCtx.Point.Size, 1.0f,
                                  pm2->glCtx.Const.MaxPointSize);
   const GLuint cull = pm2->cull;

   /* GL points are not culled, their texture coordinate is constant */
   pm2->cull = 0;
   if (pm2->tex_enabled && pm2->tex_lod)
      pm2SelectTexLevel(pm2, -1.0f);
   pm2_hw_quad_around(pm2, v0, r, 0.0f, 0.0f, r);
   pm2->cull = cull;
}

static void
pm2_hw_line(pm2ContextPtr pm2, pm2Vertex *v0, pm2Vertex *v1)
{
   const GLfloat width = pm2->glCtx.Line.Width;
   pm2Vertex *v[2] = { v0, v1 };
   uint32_t *p;

   switch (pm2_prim_alpha(pm2, v, 2)) {
   case 1:
      return;
   case 2:
      pm2_sw_line(pm2, v0, v1);
      return;
   }

   /* Wide aliased lines extend across their minor axis (GL 1.2 3.4.2) */
   if (width > 1.5f) {
      const GLfloat dx = v1->f[PM2_V_X] - v0->f[PM2_V_X];
      const GLfloat dy = v1->f[PM2_V_Y] - v0->f[PM2_V_Y];
      const GLfloat hw = 0.5f * MIN2(width, pm2->glCtx.Const.MaxLineWidth);
      const GLboolean xmajor = fabsf(dx) >= fabsf(dy);
      pm2Vertex q[4];
      const GLuint cull = pm2->cull;
      GLuint i;

      for (i = 0; i < 4; i++)
         q[i] = *v[i >> 1];
      for (i = 0; i < 4; i++) {
         const GLfloat side = (i == 0 || i == 3) ? -hw : hw;

         if (xmajor)
            q[i].f[PM2_V_Y] += side;
         else
            q[i].f[PM2_V_X] += side;
      }
      pm2->cull = 0;
      pm2->slot_gen++;
      pm2_hw_tri(pm2, &q[0], &q[1], &q[3]);
      pm2_hw_tri(pm2, &q[1], &q[2], &q[3]);
      pm2->slot_gen++;
      pm2->cull = cull;
      return;
   }

   if (pm2->pm3 && pm2->tex_enabled && !pm3_tex_range_ok(pm2, v, 2)) {
      pm2_sw_line(pm2, v0, v1);
      return;
   }
   pm2SwFinish(pm2);
   if (pm2->tex_enabled) {
      if (pm2->tex_lod && pm2SelectTexLevel(pm2, pm2LineLod(pm2, v0, v1)))
         pm2->slot_gen++;
      pm2_repeat_offset(pm2, v, 2);
      if (pm2->pm3)
         pm3_stq_normalize(pm2, v, 2);
   }

   p = pm2AllocRegs(pm2, 2 * PM2_VERTEX_DWORDS + 2);
   if (!p)
      return;
   p = pm2_load_line(pm2, p, v0, v1);
   p = pm2_out(p, PM2_DRAWLINE01,
               (pm2->draw_cmd & ~PM2_RENDER_TRAPEZOID) | PM2_RENDER_LINE);
   pm2CommitRegs(pm2, p);
}


/* ================================================================
 * Permedia 3 antialiased points and lines
 *
 * Drawn as the Windows OpenGL driver does (tmp/pm3-re/FIELDS.md): raw
 * rasterizer trapezoids with AntialiasMode on, Y stepped in sub-scanlines
 * (4, 8 for GL_NICEST), the coverage scales the fragment alpha for the
 * application's blending; points widen by the point table.  Colors and
 * depth go to the color and Z DDAs (x.15 colors, 32.32 depth units,
 * measured with tools/pm3-drm-test 29); depths below 1 are not written by
 * the hardware and are raised to 1.
 */

/* Texturing and fog would need the raw S, T, Q and F DDAs */
static GLboolean
pm3_aa_ok(const pm2ContextRec *pm2)
{
   return !pm2->tex_enabled && !pm2->fog_enabled;
}

static uint32_t *
pm3_out_fixed64(uint32_t *p, GLuint tag, double v)
{
   const int64_t f = (int64_t) llrint(v * 4294967296.0);

   p = pm2_out(p, tag, (uint32_t) ((uint64_t) f >> 32));
   return pm2_out(p, tag + 1, (uint32_t) f);
}

/* Color and depth DDAs from a value at (x, y) and its gradients per pixel and per step */
static uint32_t *
pm3_out_dda(const pm2ContextRec *pm2, uint32_t *p, const GLfloat *c,
            const GLfloat *dcdx, const GLfloat *dcdy, GLfloat z, GLfloat dzdx,
            GLfloat dzdy)
{
   const GLfloat zmax = pm2->glCtx.DrawBuffer->_DepthMaxF;
   GLuint i;

   for (i = 0; i < 4; i++) {
      /* the DDA truncates: start half a unit up to round */
      p = pm2_out(p, PM2_RSTART + 3 * i,
                  (uint32_t) lrintf((CLAMP(c[i], 0.0f, 1.0f) * 255.0f + 0.5f) * 32768.0f));
      p = pm2_out(p, PM2_RSTART + 3 * i + 1, (uint32_t) (int32_t) lrintf(dcdx[i] * 255.0f * 32768.0f));
      p = pm2_out(p, PM2_RSTART + 3 * i + 2, (uint32_t) (int32_t) lrintf(dcdy[i] * 255.0f * 32768.0f));
   }
   p = pm3_out_fixed64(p, PM2_ZSTARTU, CLAMP(z * zmax, 1.0f, zmax));
   p = pm3_out_fixed64(p, PM2_ZSTARTU + 2, dzdx * zmax);
   return pm3_out_fixed64(p, PM2_ZSTARTU + 4, dzdy * zmax);
}

/* The ICD's point table (0x1017bc20): 32 half width steps in 1/8 pixel */
static void
pm3_point_table(GLfloat size, GLuint sub, uint32_t *table)
{
   const int n = (int) (sub * size / 2.0f);
   const int first = (n == 1 || ((int) (sub * size) & 1)) ? 0 : 1;
   const GLfloat r = (GLfloat) n / sub;
   GLfloat wprev = 0.0f, err = 0.0f;
   int i, k = 0;

   memset(table, 0, 4 * sizeof(uint32_t));
   for (i = n - 1; i >= first && k < 32; i--, k++) {
      const GLfloat y = (i - 0.5f) / sub;
      const GLfloat w = r * r > y * y ? sqrtf(r * r - y * y) : 0.0f;
      const GLfloat d = w - wprev + err;
      const int v = CLAMP((int) (8.0f * d), 0, 15);

      table[k >> 3] |= (uint32_t) v << ((k & 7) * 4);
      err = d - v / 8.0f;
      wprev = w;
   }
}

static void
pm3_aa_point(pm2ContextPtr pm2, pm2Vertex *v)
{
   struct gl_context *ctx = &pm2->glCtx;
   const GLfloat zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
   const GLfloat size = ctx->Point.Size;
   /* diameters 0.25-8 in 1/8 with 8 sub-scanlines, else 0.5-16 in 1/4 */
   const GLuint sub = ctx->Hint.PointSmooth == GL_NICEST && size <= 8.0f ? 8 : 4;
   const GLfloat s = CLAMP(floorf(size * sub + 0.5f), 2.0f, 64.0f) / sub;
   uint32_t *p;
   GLuint i;

   if (!pm3_aa_ok(pm2)) {
      pm2_sw_point(pm2, v);
      return;
   }
   pm2SwFinish(pm2);
   p = pm2AllocRegs(pm2, 2 * (4 + 1 + 12 + 6 + 7 + 2));
   if (!p)
      return;
   if (s != pm2->aa_point_size || sub != pm2->aa_point_s) {
      uint32_t table[4];

      pm3_point_table(s, sub, table);
      for (i = 0; i < 4; i++)
         p = pm2_out(p, PM3_POINTTABLE0 + i, table[i]);
      pm2->aa_point_size = s;
      pm2->aa_point_s = sub;
   }
   p = pm2_out(p, PM3_ANTIALIASMODE, 1);
   p = pm3_out_dda(pm2, p, &v->f[PM2_V_R], zero, zero, v->f[PM2_V_Z], 0.0f, 0.0f);
   p = pm2_out(p, PM2_STARTXDOM, (uint32_t) lrintf(v->f[PM2_V_X] * 65536.0f));
   p = pm2_out(p, PM2_STARTXSUB, (uint32_t) lrintf(v->f[PM2_V_X] * 65536.0f));
   p = pm2_out(p, PM2_DXDOM, 0);
   p = pm2_out(p, PM2_DXSUB, 0);
   p = pm2_out(p, PM2_STARTY, (uint32_t) (int32_t) lrintf((v->f[PM2_V_Y] - s / 2.0f -
                                                           1.0f / sub) * 65536.0f));
   p = pm2_out(p, PM2_DY, 0x10000 / sub);
   p = pm2_out(p, PM2_COUNT, (GLuint) (sub * s + 1.0f));
   p = pm2_out(p, PM2_RENDER, PM2_RENDER_TRAPEZOID | PM3_RENDER_ANTIALIAS |
               PM3_RENDER_POINTTABLE | (sub == 8 ? PM3_RENDER_AA_QUALITY : 0));
   p = pm2_out(p, PM3_FLUSHSPAN, 0);
   p = pm2_out(p, PM3_ANTIALIASMODE, 0);
   pm2CommitRegs(pm2, p);
}

struct pm3_edge {
   GLfloat x0, y0, x1, y1;
};

static GLfloat
pm3_edge_x(const struct pm3_edge *e, GLfloat y)
{
   return e->y1 == e->y0 ? e->x0 : e->x0 + (y - e->y0) * (e->x1 - e->x0) / (e->y1 - e->y0);
}

static GLfloat
pm3_edge_dx(const struct pm3_edge *e)
{
   return e->y1 == e->y0 ? 0.0f : (e->x1 - e->x0) / (e->y1 - e->y0);
}

/*
 * Smooth line: a rectangle of the width (1-10 in 1/4, no extension along
 * the line) in up to three trapezoid sections, samples on the 1/sub
 * scanline grid; left chain dominant, colors and depth along the line
 */
static void
pm3_aa_line(pm2ContextPtr pm2, pm2Vertex *v0, pm2Vertex *v1)
{
   struct gl_context *ctx = &pm2->glCtx;
   const GLuint sub = ctx->Hint.LineSmooth == GL_NICEST ? 8 : 4;
   const GLfloat width = ctx->Line.Width <= 1.0f ? 1.0f :
                         MIN2(1.0f + floorf(4.0f * (ctx->Line.Width - 1.0f) + 0.5f) / 4.0f, 10.0f);
   const GLfloat x0 = v0->f[PM2_V_X], y0 = v0->f[PM2_V_Y];
   const GLfloat dx = v1->f[PM2_V_X] - x0, dy = v1->f[PM2_V_Y] - y0;
   const GLfloat len2 = dx * dx + dy * dy;
   GLfloat q[4][2], px, py, dcdx[4], dcdy[4], dzdx, dzdy, ys[4], lp;
   struct pm3_edge left[3], right[3];
   GLuint nl = 0, nr = 0, top = 0, bot = 0, i, li = 0, ri = 0;
   GLboolean started = GL_FALSE;
   uint32_t *p;
   int k, kend;

   if (!pm3_aa_ok(pm2) || ctx->Line.StippleFlag) {
      pm2_sw_line(pm2, v0, v1);
      return;
   }
   /* degenerate (the ICD drops below a quarter pixel, piglit line-smooth-coverage not) */
   if (len2 < 1e-6f)
      return;

   lp = 0.5f * width / sqrtf(len2);
   px = -dy * lp;
   py = dx * lp;
   q[0][0] = x0 + px;           q[0][1] = y0 + py;
   q[1][0] = x0 + dx + px;      q[1][1] = y0 + dy + py;
   q[2][0] = x0 + dx - px;      q[2][1] = y0 + dy - py;
   q[3][0] = x0 - px;           q[3][1] = y0 - py;
   for (i = 1; i < 4; i++) {
      if (q[i][1] < q[top][1] || (q[i][1] == q[top][1] && q[i][0] < q[top][0]))
         top = i;
      if (q[i][1] > q[bot][1])
         bot = i;
   }
   /* the two chains from the top to the bottom corner */
   {
      struct pm3_edge a[3], b[3];
      GLuint na = 0, nb = 0, j;

      for (j = top; j != bot; j = (j + 1) & 3)
         a[na++] = (struct pm3_edge) { q[j][0], q[j][1], q[(j + 1) & 3][0], q[(j + 1) & 3][1] };
      for (j = top; j != bot; j = (j + 3) & 3)
         b[nb++] = (struct pm3_edge) { q[j][0], q[j][1], q[(j + 3) & 3][0], q[(j + 3) & 3][1] };
      /* the chain whose first edge runs further left is the left one */
      const GLfloat ya = MIN2(a[0].y1, b[0].y1);
      const GLfloat ym = q[top][1] + 0.5f * (ya - q[top][1]);
      const GLboolean a_left = ya == q[top][1] ? a[0].x1 < b[0].x1 :
                               pm3_edge_x(&a[0], ym) < pm3_edge_x(&b[0], ym);

      for (j = 0; j < na; j++)
         (a_left ? left : right)[j] = a[j];
      for (j = 0; j < nb; j++)
         (a_left ? right : left)[j] = b[j];
      nl = a_left ? na : nb;
      nr = a_left ? nb : na;
   }

   /* attributes along the line, constant across it */
   for (i = 0; i < 4; i++) {
      const GLfloat d = v1->f[PM2_V_R + i] - v0->f[PM2_V_R + i];

      dcdx[i] = d * dx / len2;
      dcdy[i] = d * dy / len2;
   }
   dzdx = (v1->f[PM2_V_Z] - v0->f[PM2_V_Z]) * dx / len2;
   dzdy = (v1->f[PM2_V_Z] - v0->f[PM2_V_Z]) * dy / len2;

   pm2SwFinish(pm2);
   /* one reservation: a flush must not split the primitive */
   p = pm2AllocRegs(pm2, 2 * (1 + 12 + 6 + 8 + 2 * 10 + 2));
   if (!p)
      return;
   k = (int) ceilf(q[top][1] * sub);
   kend = (int) ceilf(q[bot][1] * sub);
   while (k < kend && li < nl && ri < nr) {
      const struct pm3_edge *l = &left[li], *r = &right[ri];
      const int lend = (int) ceilf(l->y1 * sub), rend = (int) ceilf(r->y1 * sub);
      const int end = MIN2(MIN2(lend, rend), kend);
      const GLfloat y = (GLfloat) k / sub;
      const GLfloat xl = pm3_edge_x(l, y), dxl = pm3_edge_dx(l) / sub;
      GLfloat c[4], dcdyd[4], t;

      if (end > k) {
         /* values at the dominant edge, steps along it per sub-scanline */
         t = ((xl - x0) * dx + (y - y0) * dy) / len2;
         for (i = 0; i < 4; i++) {
            c[i] = v0->f[PM2_V_R + i] + t * (v1->f[PM2_V_R + i] - v0->f[PM2_V_R + i]);
            dcdyd[i] = dcdy[i] / sub + dcdx[i] * dxl;
         }
         if (!started) {
            p = pm2_out(p, PM3_ANTIALIASMODE, 1);
            p = pm3_out_dda(pm2, p, c, dcdx, dcdyd,
                            v0->f[PM2_V_Z] + t * (v1->f[PM2_V_Z] - v0->f[PM2_V_Z]),
                            dzdx, dzdy / sub + dzdx * dxl);
            p = pm2_out(p, PM2_STARTXDOM, (uint32_t) (int32_t) lrintf(xl * 65536.0f));
            p = pm2_out(p, PM2_DXDOM, (uint32_t) (int32_t) lrintf(dxl * 65536.0f));
            p = pm2_out(p, PM2_STARTXSUB, (uint32_t) (int32_t) lrintf(pm3_edge_x(r, y) * 65536.0f));
            p = pm2_out(p, PM2_DXSUB, (uint32_t) (int32_t) lrintf(pm3_edge_dx(r) / sub * 65536.0f));
            p = pm2_out(p, PM2_STARTY, (uint32_t) (int32_t) (k * (0x10000 / (int) sub)));
            p = pm2_out(p, PM2_DY, 0x10000 / sub);
            p = pm2_out(p, PM2_COUNT, end - k);
            p = pm2_out(p, PM2_RENDER, PM2_RENDER_TRAPEZOID | PM3_RENDER_ANTIALIAS |
                        (sub == 8 ? PM3_RENDER_AA_QUALITY : 0));
            started = GL_TRUE;
         } else if (ys[0] != l->y0) {
            /* a new dominant edge: its start, steps and the per step gradients */
            for (i = 0; i < 4; i++)
               p = pm2_out(p, PM2_RSTART + 3 * i + 2,
                           (uint32_t) (int32_t) lrintf(dcdyd[i] * 255.0f * 32768.0f));
            p = pm3_out_fixed64(p, PM2_ZSTARTU + 4,
                                (dzdy / sub + dzdx * dxl) * ctx->DrawBuffer->_DepthMaxF);
            if (ys[1] != r->y0) {
               /* both edges change: the dominant one continues, the sub one restarts */
               p = pm2_out(p, PM2_DXDOM, (uint32_t) (int32_t) lrintf(dxl * 65536.0f));
               p = pm2_out(p, PM2_STARTXSUB, (uint32_t) (int32_t) lrintf(pm3_edge_x(r, y) * 65536.0f));
               p = pm2_out(p, PM2_DXSUB, (uint32_t) (int32_t) lrintf(pm3_edge_dx(r) / sub * 65536.0f));
               p = pm2_out(p, PM2_CONTINUENEWSUB, end - k);
            } else {
               p = pm2_out(p, PM2_STARTXDOM, (uint32_t) (int32_t) lrintf(xl * 65536.0f));
               p = pm2_out(p, PM2_DXDOM, (uint32_t) (int32_t) lrintf(dxl * 65536.0f));
               p = pm2_out(p, PM2_CONTINUENEWDOM, end - k);
            }
         } else {
            p = pm2_out(p, PM2_STARTXSUB, (uint32_t) (int32_t) lrintf(pm3_edge_x(r, y) * 65536.0f));
            p = pm2_out(p, PM2_DXSUB, (uint32_t) (int32_t) lrintf(pm3_edge_dx(r) / sub * 65536.0f));
            p = pm2_out(p, PM2_CONTINUENEWSUB, end - k);
         }
         ys[0] = l->y0;
         ys[1] = r->y0;
         k = end;
      }
      if (lend <= end)
         li++;
      if (rend <= end)
         ri++;
   }
   if (started) {
      p = pm2_out(p, PM3_FLUSHSPAN, 0);
      p = pm2_out(p, PM3_ANTIALIASMODE, 0);
   }
   pm2CommitRegs(pm2, p);
}


/* ================================================================
 * Macros for t_dd_tritmp.h
 */

#define TRI(a, b, c)					\
do {							\
   if (DO_FALLBACK)					\
      pm2->draw_tri(pm2, a, b, c);			\
   else							\
      pm2_hw_tri(pm2, a, b, c);				\
} while (0)

#define QUAD(a, b, c, d)				\
do {							\
   if (DO_FALLBACK) {					\
      pm2->draw_tri(pm2, a, b, d);			\
      pm2->draw_tri(pm2, b, c, d);			\
   } else {						\
      pm2_hw_quad(pm2, a, b, c, d);			\
   }							\
} while (0)

#define LINE(v0, v1)					\
do {							\
   if (DO_FALLBACK)					\
      pm2->draw_line(pm2, v0, v1);			\
   else							\
      pm2_hw_line(pm2, v0, v1);				\
} while (0)

#define POINT(v0)					\
do {							\
   if (DO_FALLBACK)					\
      pm2->draw_point(pm2, v0);				\
   else							\
      pm2_hw_point(pm2, v0);				\
} while (0)

#define PM2_OFFSET_BIT		0x01
#define PM2_TWOSIDE_BIT		0x02
#define PM2_UNFILLED_BIT	0x04
#define PM2_FLAT_BIT		0x08
#define PM2_FALLBACK_BIT	0x10
#define PM2_MAX_TRIFUNC		0x20

static struct {
   tnl_points_func points;
   tnl_line_func line;
   tnl_triangle_func triangle;
   tnl_quad_func quad;
} rast_tab[PM2_MAX_TRIFUNC];

#define DO_FALLBACK	(IND & PM2_FALLBACK_BIT)
#define DO_OFFSET	(IND & PM2_OFFSET_BIT)
#define DO_UNFILLED	(IND & PM2_UNFILLED_BIT)
#define DO_TWOSIDE	(IND & PM2_TWOSIDE_BIT)
#define DO_FLAT		(IND & PM2_FLAT_BIT)
#define DO_TRI		1
#define DO_QUAD		1
#define DO_LINE		1
#define DO_POINTS	1
#define DO_FULL_QUAD	1

#define HAVE_SPEC		0
#define HAVE_HW_FLATSHADE	0
#define HAVE_BACK_COLORS	0
#define VERTEX pm2Vertex
#define TAB rast_tab

/* vertex z is 0 .. 1, the offset unit is the minimum resolvable depth: the
 * 15 bit depth of a buffer with stencil resolves half the visual's 16 bits */
#define DEPTH_SCALE (pm2->depth_rb && pm2->depth_rb->stencil ? 2.0f : 1.0f)
#define UNFILLED_TRI unfilled_tri
#define UNFILLED_QUAD unfilled_quad
#define VERT_X(_v) (_v)->f[PM2_V_X]
#define VERT_Y(_v) (_v)->f[PM2_V_Y]
#define VERT_Z(_v) (_v)->f[PM2_V_Z]
/* hardware y grows downwards */
#define AREA_IS_CCW(a) (a > 0)
#define GET_VERTEX(e) PM2_VERTEX(pm2, e)

#define VERT_SET_RGBA(v, c)				\
do {							\
   (v)->f[PM2_V_R] = (c)[0];				\
   (v)->f[PM2_V_G] = (c)[1];				\
   (v)->f[PM2_V_B] = (c)[2];				\
   (v)->f[PM2_V_A] = (c)[3];				\
} while (0)

#define VERT_COPY_RGBA(v0, v1)				\
   memcpy(&(v0)->f[PM2_V_R], &(v1)->f[PM2_V_R], 4 * sizeof(GLfloat))

#define VERT_SAVE_RGBA(idx)				\
   memcpy(color[idx], &v[idx]->f[PM2_V_R], 4 * sizeof(GLfloat))

#define VERT_RESTORE_RGBA(idx)				\
   memcpy(&v[idx]->f[PM2_V_R], color[idx], 4 * sizeof(GLfloat))

#define LOCAL_VARS(n)					\
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);		\
   GLfloat color[n][4] = { { 0 } };			\
   (void) color;


/* ================================================================
 * Unfilled primitives
 */

#define RASTERIZE(x) if (pm2->raster_primitive != reduced_prim[x])	\
                        pm2RasterPrimitive(ctx, reduced_prim[x])
#define RENDER_PRIMITIVE pm2->render_primitive
#define IND PM2_FALLBACK_BIT
#define TAG(x) x
#include "tnl_dd/t_dd_unfilled.h"
#undef IND


/* ================================================================
 * GL primitives
 */

#define IND (0)
#define TAG(x) x
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_OFFSET_BIT)
#define TAG(x) x##_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_TWOSIDE_BIT)
#define TAG(x) x##_twoside
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_TWOSIDE_BIT|PM2_OFFSET_BIT)
#define TAG(x) x##_twoside_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_UNFILLED_BIT)
#define TAG(x) x##_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_OFFSET_BIT|PM2_UNFILLED_BIT)
#define TAG(x) x##_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_TWOSIDE_BIT|PM2_UNFILLED_BIT)
#define TAG(x) x##_twoside_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_TWOSIDE_BIT|PM2_OFFSET_BIT|PM2_UNFILLED_BIT)
#define TAG(x) x##_twoside_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_FALLBACK_BIT)
#define TAG(x) x##_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_OFFSET_BIT|PM2_FALLBACK_BIT)
#define TAG(x) x##_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_TWOSIDE_BIT|PM2_FALLBACK_BIT)
#define TAG(x) x##_twoside_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_TWOSIDE_BIT|PM2_OFFSET_BIT|PM2_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_UNFILLED_BIT|PM2_FALLBACK_BIT)
#define TAG(x) x##_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_OFFSET_BIT|PM2_UNFILLED_BIT|PM2_FALLBACK_BIT)
#define TAG(x) x##_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_TWOSIDE_BIT|PM2_UNFILLED_BIT|PM2_FALLBACK_BIT)
#define TAG(x) x##_twoside_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_TWOSIDE_BIT|PM2_OFFSET_BIT|PM2_UNFILLED_BIT|PM2_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_FLAT_BIT)
#define TAG(x) x##_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_OFFSET_BIT|PM2_FLAT_BIT)
#define TAG(x) x##_offset_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_TWOSIDE_BIT|PM2_FLAT_BIT)
#define TAG(x) x##_twoside_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_TWOSIDE_BIT|PM2_OFFSET_BIT|PM2_FLAT_BIT)
#define TAG(x) x##_twoside_offset_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_UNFILLED_BIT|PM2_FLAT_BIT)
#define TAG(x) x##_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_OFFSET_BIT|PM2_UNFILLED_BIT|PM2_FLAT_BIT)
#define TAG(x) x##_offset_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_TWOSIDE_BIT|PM2_UNFILLED_BIT|PM2_FLAT_BIT)
#define TAG(x) x##_twoside_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_TWOSIDE_BIT|PM2_OFFSET_BIT|PM2_UNFILLED_BIT|PM2_FLAT_BIT)
#define TAG(x) x##_twoside_offset_unfilled_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_FALLBACK_BIT|PM2_FLAT_BIT)
#define TAG(x) x##_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_OFFSET_BIT|PM2_FALLBACK_BIT|PM2_FLAT_BIT)
#define TAG(x) x##_offset_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_TWOSIDE_BIT|PM2_FALLBACK_BIT|PM2_FLAT_BIT)
#define TAG(x) x##_twoside_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_TWOSIDE_BIT|PM2_OFFSET_BIT|PM2_FALLBACK_BIT|PM2_FLAT_BIT)
#define TAG(x) x##_twoside_offset_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_UNFILLED_BIT|PM2_FALLBACK_BIT|PM2_FLAT_BIT)
#define TAG(x) x##_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_OFFSET_BIT|PM2_UNFILLED_BIT|PM2_FALLBACK_BIT|PM2_FLAT_BIT)
#define TAG(x) x##_offset_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_TWOSIDE_BIT|PM2_UNFILLED_BIT|PM2_FALLBACK_BIT|PM2_FLAT_BIT)
#define TAG(x) x##_twoside_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PM2_TWOSIDE_BIT|PM2_OFFSET_BIT|PM2_UNFILLED_BIT| \
             PM2_FALLBACK_BIT|PM2_FLAT_BIT)
#define TAG(x) x##_twoside_offset_unfilled_fallback_flat
#include "tnl_dd/t_dd_tritmp.h"


static void
init_rast_tab(void)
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


/* ================================================================
 * Render unclipped begin/end objects
 */

#define VERT(x) PM2_VERTEX(pm2, x)
#define RENDER_POINTS(start, count)		\
   for (; start < count; start++)		\
      pm2_hw_point(pm2, VERT(start))
#define RENDER_LINE(v0, v1) \
   pm2_hw_line(pm2, VERT(v0), VERT(v1))
#define RENDER_TRI(v0, v1, v2) \
   pm2_hw_tri(pm2, VERT(v0), VERT(v1), VERT(v2))
#define RENDER_QUAD(v0, v1, v2, v3) \
   pm2_hw_quad(pm2, VERT(v0), VERT(v1), VERT(v2), VERT(v3))
#define INIT(x) pm2RenderPrimitive(ctx, x)
#undef LOCAL_VARS
#define LOCAL_VARS						\
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);			\
   const GLuint * const elt = TNL_CONTEXT(ctx)->vb.Elts;	\
   (void) elt;
#define RESET_STIPPLE
#define RESET_OCCLUSION
#define PRESERVE_VB_DEFS
#define ELT(x) (x)
#define TAG(x) pm2_##x##_verts
#include "tnl/t_vb_rendertmp.h"
#undef ELT
#undef TAG
#define TAG(x) pm2_##x##_elts
#define ELT(x) elt[x]
#include "tnl/t_vb_rendertmp.h"


/* ================================================================
 * Clipped primitives
 */

/*
 * The clipper puts the new vertices of every clipped primitive at the same
 * vertex buffer entries, the loaded Delta stores are no longer known
 */
static void
pm2RenderClippedPoly(struct gl_context *ctx, const GLuint *elts, GLuint n)
{
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   GLuint prim = pm2->render_primitive;

   pm2->slot_gen++;
   _tnl_RenderClippedPolygon(ctx, elts, n);
   if (prim != GL_POLYGON)
      tnl->Driver.Render.PrimitiveNotify(ctx, prim);
}

static void
pm2FastRenderClippedPoly(struct gl_context *ctx, const GLuint *elts, GLuint n)
{
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);
   GLuint i;

   pm2->slot_gen++;
   for (i = 2; i < n; i++)
      pm2_hw_tri(pm2, VERT(elts[0]), VERT(elts[i - 1]), VERT(elts[i]));
}

static void
pm2RenderClippedLine(struct gl_context *ctx, GLuint ii, GLuint jj)
{
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);

   pm2->slot_gen++;
   if (pm2->RenderIndex == 0)
      rast_tab[0].line(ctx, ii, jj);
   else
      _tnl_RenderClippedLine(ctx, ii, jj);
}


/* ================================================================
 * Render state
 */

#define DD_FLATSHADE		(1 << 0)
#define DD_TRI_LIGHT_TWOSIDE	(1 << 1)
#define DD_TRI_UNFILLED		(1 << 2)
#define DD_TRI_SMOOTH		(1 << 3)
#define DD_TRI_STIPPLE		(1 << 4)
#define DD_TRI_OFFSET		(1 << 5)
#define DD_LINE_SMOOTH		(1 << 6)
#define DD_LINE_STIPPLE		(1 << 7)
#define DD_POINT_SMOOTH		(1 << 8)

/* No antialiasing (Permedia 2), line stipple or 32x32 polygon stipple in hardware */
#define POINT_FALLBACK	(DD_POINT_SMOOTH)
#define LINE_FALLBACK	(DD_LINE_SMOOTH | DD_LINE_STIPPLE)
#define TRI_FALLBACK	(DD_TRI_SMOOTH | DD_TRI_STIPPLE)
#define ANY_FALLBACK_FLAGS (POINT_FALLBACK | LINE_FALLBACK | TRI_FALLBACK)
#define ANY_RASTER_FLAGS (DD_FLATSHADE | DD_TRI_LIGHT_TWOSIDE | DD_TRI_OFFSET | \
                          DD_TRI_UNFILLED)

#define _PM2_NEW_RENDER_STATE (_NEW_LINE | _NEW_POINT | _NEW_POLYGON | \
                               _NEW_LIGHT | _NEW_PROGRAM | \
                               _NEW_POLYGONSTIPPLE)

static GLuint
pm2TriangleCaps(const struct gl_context *ctx)
{
   return ((ctx->Light.ShadeModel == GL_FLAT) ? DD_FLATSHADE : 0) |
          ((ctx->Light.Enabled && ctx->Light.Model.TwoSide) ?
           DD_TRI_LIGHT_TWOSIDE : 0) |
          ((ctx->Polygon.FrontMode != GL_FILL ||
            ctx->Polygon.BackMode != GL_FILL) ? DD_TRI_UNFILLED : 0) |
          (ctx->Polygon.SmoothFlag ? DD_TRI_SMOOTH : 0) |
          (ctx->Polygon.StippleFlag ? DD_TRI_STIPPLE : 0) |
          ((ctx->Polygon.OffsetPoint || ctx->Polygon.OffsetLine ||
            ctx->Polygon.OffsetFill) ? DD_TRI_OFFSET : 0) |
          (ctx->Line.SmoothFlag ? DD_LINE_SMOOTH : 0) |
          (ctx->Line.StippleFlag ? DD_LINE_STIPPLE : 0) |
          (ctx->Point.SmoothFlag ? DD_POINT_SMOOTH : 0);
}

static void
pm2ChooseRenderState(struct gl_context *ctx)
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);
   GLuint flags = pm2TriangleCaps(ctx);
   GLuint index = 0;

   pm2->draw_point = pm2_hw_point;
   pm2->draw_line = pm2_hw_line;
   pm2->draw_tri = pm2_hw_tri;

   if (flags & (ANY_FALLBACK_FLAGS | ANY_RASTER_FLAGS)) {
      if (flags & DD_TRI_LIGHT_TWOSIDE)
         index |= PM2_TWOSIDE_BIT;
      if (flags & DD_TRI_OFFSET)
         index |= PM2_OFFSET_BIT;
      if (flags & DD_TRI_UNFILLED)
         index |= PM2_UNFILLED_BIT;
      if (flags & DD_FLATSHADE)
         index |= PM2_FLAT_BIT;

      /* the unfilled functions always use draw_tri, see tdfx */
      if (flags & (ANY_FALLBACK_FLAGS | DD_TRI_UNFILLED)) {
         /* Permedia 3 antialiased points and unstippled lines in hardware */
         if (flags & POINT_FALLBACK)
            pm2->draw_point = pm2->pm3 ? pm3_aa_point : pm2_sw_point;
         if (flags & LINE_FALLBACK)
            pm2->draw_line = pm2->pm3 && !(flags & DD_LINE_STIPPLE) ?
                             pm3_aa_line : pm2_sw_line;
         if (flags & TRI_FALLBACK)
            pm2->draw_tri = pm2_sw_tri;
         index |= PM2_FALLBACK_BIT;
      }
   }

   if (pm2->RenderIndex != index) {
      pm2->RenderIndex = index;

      tnl->Driver.Render.Points = rast_tab[index].points;
      tnl->Driver.Render.Line = rast_tab[index].line;
      tnl->Driver.Render.Triangle = rast_tab[index].triangle;
      tnl->Driver.Render.Quad = rast_tab[index].quad;

      if (index == 0) {
         tnl->Driver.Render.PrimTabVerts = pm2_render_tab_verts;
         tnl->Driver.Render.PrimTabElts = pm2_render_tab_elts;
         tnl->Driver.Render.ClippedLine = pm2RenderClippedLine;
         tnl->Driver.Render.ClippedPolygon = pm2FastRenderClippedPoly;
      } else {
         tnl->Driver.Render.PrimTabVerts = _tnl_render_tab_verts;
         tnl->Driver.Render.PrimTabElts = _tnl_render_tab_elts;
         tnl->Driver.Render.ClippedLine = pm2RenderClippedLine;
         tnl->Driver.Render.ClippedPolygon = pm2RenderClippedPoly;
      }
   }
}


/* ================================================================
 * Vertex format
 */

#define EMIT_ATTR(ATTR, STYLE)						\
do {									\
   pm2->vertex_attrs[pm2->vertex_attr_count].attrib = (ATTR);		\
   pm2->vertex_attrs[pm2->vertex_attr_count].format = (STYLE);		\
   pm2->vertex_attr_count++;						\
} while (0)

#define EMIT_PAD(N)							\
do {									\
   pm2->vertex_attrs[pm2->vertex_attr_count].attrib = 0;		\
   pm2->vertex_attrs[pm2->vertex_attr_count].format = EMIT_PAD;		\
   pm2->vertex_attrs[pm2->vertex_attr_count].offset = (N);		\
   pm2->vertex_attr_count++;						\
} while (0)

#define PM2_SETUP_FOG	0x1
#define PM2_SETUP_TEX	0x2
#define PM2_SETUP_TEXQ	0x4
#define PM2_SETUP_TEX1	0x8
#define PM2_SETUP_TEX1Q	0x10
#define PM2_SETUP_TEX3D	0x20

/* Fixed layout of PM2_V_SIZE floats, absent attributes are padding */
static void
pm2ChooseVertexFormat(struct gl_context *ctx)
{
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct vertex_buffer *VB = &tnl->vb;
   const GLbitfield64 inputs = tnl->render_inputs_bitset;
   GLuint index = 0;

   if (inputs & BITFIELD64_BIT(_TNL_ATTRIB_FOG))
      index |= PM2_SETUP_FOG;
   if (inputs & BITFIELD64_BIT(_TNL_ATTRIB_TEX0)) {
      index |= PM2_SETUP_TEX;
      if (VB->AttribPtr[_TNL_ATTRIB_TEX0]->size == 4)
         index |= PM2_SETUP_TEXQ;
   }
   if (inputs & BITFIELD64_BIT(_TNL_ATTRIB_TEX1)) {
      index |= PM2_SETUP_TEX1;
      if (VB->AttribPtr[_TNL_ATTRIB_TEX1]->size == 4)
         index |= PM2_SETUP_TEX1Q;
   } else if (pm2->tex_3d && (index & PM2_SETUP_TEX)) {
      index = (index & PM2_SETUP_FOG) | PM2_SETUP_TEX3D;
   }

   if (index == pm2->setup_index && pm2->vertex_size)
      return;

   pm2->vertex_attr_count = 0;
   EMIT_ATTR(_TNL_ATTRIB_POS, EMIT_4F_VIEWPORT);
   EMIT_ATTR(_TNL_ATTRIB_COLOR0, EMIT_4F);
   if (index & PM2_SETUP_FOG)
      EMIT_ATTR(_TNL_ATTRIB_FOG, EMIT_1F);
   else
      EMIT_PAD(4);
   if (index & PM2_SETUP_TEX3D) {
      /* s, t, r, q over the unit 1 coordinates */
      EMIT_ATTR(_TNL_ATTRIB_TEX0, EMIT_4F);
      EMIT_PAD(8);
   } else if (index & PM2_SETUP_TEXQ) {
      EMIT_ATTR(_TNL_ATTRIB_TEX0, EMIT_3F_XYW);
   } else if (index & PM2_SETUP_TEX) {
      EMIT_ATTR(_TNL_ATTRIB_TEX0, EMIT_2F);
      EMIT_PAD(4);
   } else {
      EMIT_PAD(12);
   }
   if (index & PM2_SETUP_TEX1Q) {
      EMIT_ATTR(_TNL_ATTRIB_TEX1, EMIT_3F_XYW);
   } else if (index & PM2_SETUP_TEX1) {
      EMIT_ATTR(_TNL_ATTRIB_TEX1, EMIT_2F);
      EMIT_PAD(4);
   } else if (!(index & PM2_SETUP_TEX3D)) {
      EMIT_PAD(12);
   }

   pm2->vertex_size = _tnl_install_attrs(ctx, pm2->vertex_attrs,
                                         pm2->vertex_attr_count,
                                         pm2->hw_viewport, 0);
   assert(pm2->vertex_size == PM2_V_SIZE * sizeof(GLfloat));
   pm2->setup_index = index;
   pm2->tex_has_q = (index & (PM2_SETUP_TEXQ | PM2_SETUP_TEX3D)) != 0;
   pm2->tex_q = index & PM2_SETUP_TEX3D ? PM2_V_Q3 : PM2_V_Q;
   pm2->tex1_has_q = (index & PM2_SETUP_TEX1Q) != 0;
}


/* ================================================================
 * Runtime render state and callbacks
 */

static void
pm2RunPipeline(struct gl_context *ctx)
{
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);

   pm2PrepareRender(pm2);
   pm2UpdateHwState(ctx);

   /* the window system front buffer is updated on flush */
   if (pm2->draw_rb && _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
      pm2->front_buffer_dirty = GL_TRUE;

   if (!pm2->Fallback && (pm2->new_render_state & _PM2_NEW_RENDER_STATE)) {
      pm2ChooseRenderState(ctx);
      pm2->new_render_state = 0;
   }

   _tnl_run_pipeline(ctx);
}

static void
pm2RenderStart(struct gl_context *ctx)
{
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct vertex_buffer *VB = &tnl->vb;

   VB->AttribPtr[VERT_ATTRIB_POS] = VB->NdcPtr;
   pm2ChooseVertexFormat(ctx);
   pm2->verts = (GLubyte *) tnl->clipspace.vertex_buf;

   /* vertex indices are reused by each pipeline run */
   pm2->slot_gen++;
   pm2->slot_reuse = pm2->RenderIndex == 0;
}

static void
pm2RenderFinish(struct gl_context *ctx)
{
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);

   pm2SwFinish(pm2);
   if (pm2->RenderIndex & PM2_FALLBACK_BIT)
      _swrast_flush(ctx);
}

/* Always called between RenderStart and RenderFinish */
static void
pm2RasterPrimitive(struct gl_context *ctx, GLenum prim)
{
   PM2_CONTEXT(ctx)->raster_primitive = prim;
}

static void
pm2RenderPrimitive(struct gl_context *ctx, GLenum prim)
{
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);
   GLuint rprim = reduced_prim[prim];

   pm2->render_primitive = prim;

   if (rprim == GL_TRIANGLES && (ctx->Polygon.FrontMode != GL_FILL ||
                                 ctx->Polygon.BackMode != GL_FILL))
      return;

   if (pm2->raster_primitive != rprim)
      pm2RasterPrimitive(ctx, rprim);
}


/* ================================================================
 * Whole software rasterization
 */

static const char *const fallbackStrings[] = {
   "texture target, format or size",
   "draw buffer",
   "separate specular color",
   "glRenderMode(selection or feedback)",
   "blend function or equation",
   "texture environment",
   "alpha test",
   "stencil",
   "hardware rasterization disabled",
   "mipmap levels blended at a clamped level of detail",
};

void
pm2Fallback(pm2ContextPtr pm2, GLuint bit, GLboolean mode)
{
   struct gl_context *ctx = &pm2->glCtx;
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   GLuint oldfallback = pm2->Fallback;
   GLuint index = ffs(bit) - 1;

   if (mode) {
      pm2->Fallback |= bit;
      if (oldfallback == 0) {
         pm2SwFinish(pm2);
         pm2FlushCmdBuf(pm2);
         _swsetup_Wakeup(ctx);
         pm2->RenderIndex = ~0;
      }
      if (!(oldfallback & bit) && (PM2_DEBUG & DEBUG_FALLBACKS))
         fprintf(stderr, "permedia: begin fallback 0x%x %s\n", bit,
                 index < ARRAY_SIZE(fallbackStrings) ? fallbackStrings[index] : "");
   } else {
      pm2->Fallback &= ~bit;
      if (oldfallback == bit) {
         _swrast_flush(ctx);
         tnl->Driver.Render.Start = pm2RenderStart;
         tnl->Driver.Render.PrimitiveNotify = pm2RenderPrimitive;
         tnl->Driver.Render.Finish = pm2RenderFinish;
         tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
         tnl->Driver.Render.CopyPV = _tnl_copy_pv;
         tnl->Driver.Render.Interp = _tnl_interp;

         _tnl_invalidate_vertex_state(ctx, ~0);
         _tnl_invalidate_vertices(ctx, ~0);
         pm2->vertex_size = 0;
         pm2->new_render_state |= _PM2_NEW_RENDER_STATE;
      }
      if ((oldfallback & bit) && (PM2_DEBUG & DEBUG_FALLBACKS))
         fprintf(stderr, "permedia: end fallback 0x%x %s\n", bit,
                 index < ARRAY_SIZE(fallbackStrings) ? fallbackStrings[index] : "");
   }
}


/* ================================================================
 * Initialization
 */

void
pm2InitTriFuncs(struct gl_context *ctx)
{
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   static int firsttime = 1;

   if (firsttime) {
      init_rast_tab();
      firsttime = 0;
   }

   pm2->RenderIndex = ~0;
   pm2->new_render_state = ~0;

   tnl->Driver.RunPipeline = pm2RunPipeline;
   tnl->Driver.Render.Start = pm2RenderStart;
   tnl->Driver.Render.Finish = pm2RenderFinish;
   tnl->Driver.Render.PrimitiveNotify = pm2RenderPrimitive;
   tnl->Driver.Render.ResetLineStipple = _swrast_ResetLineStipple;
   tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
   tnl->Driver.Render.CopyPV = _tnl_copy_pv;
   tnl->Driver.Render.Interp = _tnl_interp;

   _tnl_init_vertices(ctx, ctx->Const.MaxArrayLockSize + 12,
                      PM2_V_SIZE * sizeof(GLfloat));
   pm2->verts = (GLubyte *) tnl->clipspace.vertex_buf;
}
