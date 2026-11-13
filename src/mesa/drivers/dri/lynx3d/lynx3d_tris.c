/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file lynx3d_tris.c
 * Software T&L primitives for the hardware setup engine.
 *
 * tnl builds window space vertices; they go into the stream converted to
 * the engine's D3D layout (x, y, z, 1/w, diffuse, specular, s/w, t/w) as
 * LYNX3D_VERTS packets.  Triangle lists load all three vertex sets per
 * triangle, unclipped strips, fans and quads one vertex set per triangle
 * (vertex set rotation).  Faces are culled on the CPU (no culling in the
 * engine), lines and points are drawn as triangles, scissors and
 * viewports beyond the render target are clipped in window space.
 */

#include <math.h>

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/colormac.h"
#include "main/macros.h"
#include "main/state.h"
#include "util/u_endian.h"
#include "util/u_math.h"

#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"
#include "tnl/t_vertex.h"

#include "lynx3d_context.h"
#include "lynx3d_ioctl.h"
#include "lynx3d_span.h"
#include "lynx3d_state.h"
#include "lynx3d_tris.h"

static void lynx3dRasterPrimitive(struct gl_context *ctx, GLenum prim);
static void lynx3dRenderPrimitive(struct gl_context *ctx, GLenum prim);

static const GLenum reduced_prim[GL_POLYGON + 1] = {
   GL_POINTS, GL_LINES, GL_LINES, GL_LINES, GL_TRIANGLES, GL_TRIANGLES,
   GL_TRIANGLES, GL_TRIANGLES, GL_TRIANGLES, GL_TRIANGLES,
};

/***********************************************************************
 *                    Hardware vertices in the stream                  *
 ***********************************************************************/

/*
 * Texture coordinates of one triangle (D3D-NOTES "Texture coordinates"):
 * S, T are texels times the 1/W register; 1/W is 16 for affine triangles
 * (equal rhw), else the rhw scaled so the largest lies in [16, 32); u, v
 * move by an even integer to stay positive in wrap and mirror modes.
 * Float bit patterns compare as integers where they are positive.
 */
struct lynx3d_tp {
   float scale;		/* 0: affine */
   float bu, bv;
   float bu2, bv2;	/* texture 2 */
};

#define LYNX3D_F_2		0x40000000	/* 2.0f */

/* Even integer at or below u, for |u| < 2^22 (no x87 rounding mode switch) */
static inline float
lynx3d_even_floor(float u)
{
   union { float f; int32_t i; } m;
   int32_t r;

   m.f = u + 12582912.0f;	/* 1.5 * 2^23: the integer in the low mantissa */
   r = m.i - 0x4b400000;
   if ((float) r > u)
      r--;
   return (float) (r & ~1);
}

/* Rebase of three coordinates: none while all lie in [0, 2) */
static inline float
lynx3d_rebase3(float a, float b, float c)
{
   if ((uint32_t) fui(a) < LYNX3D_F_2 && (uint32_t) fui(b) < LYNX3D_F_2 &&
       (uint32_t) fui(c) < LYNX3D_F_2)
      return 0.0f;
   return lynx3d_even_floor(MIN3(a, b, c));
}

/* 2^(4 - (e - 127)) for the largest biased exponent e, 0 when all are equal */
static inline float
lynx3d_rhw_scale(float r0, float r1, float r2)
{
   const uint32_t b0 = fui(r0), b1 = fui(r1), b2 = fui(r2);
   uint32_t e;

   if (b0 == b1 && b1 == b2)
      return 0.0f;
   e = MAX3(b0, b1, b2) >> 23;
   if (e < 4)
      e = 4;
   return uif((258 - e) << 23);
}

typedef void (*lynx3d_tp_func)(const struct lynx3d_context *, const lynx3dVertex *,
                               const lynx3dVertex *, const lynx3dVertex *,
                               struct lynx3d_tp *);
typedef uint32_t *(*lynx3d_attr_func)(const struct lynx3d_context *, uint32_t *,
                                      const lynx3dVertex *, const struct lynx3d_tp *);

static void
lynx3d_tp_none(const struct lynx3d_context *lmesa, const lynx3dVertex *a,
               const lynx3dVertex *b, const lynx3dVertex *c, struct lynx3d_tp *p)
{
   p->scale = p->bu = p->bv = p->bu2 = p->bv2 = 0.0f;
}

static void
lynx3d_tp_tex(const struct lynx3d_context *lmesa, const lynx3dVertex *a,
              const lynx3dVertex *b, const lynx3dVertex *c, struct lynx3d_tp *p)
{
   p->scale = lynx3d_rhw_scale(a->v.w, b->v.w, c->v.w);
   p->bu = p->bv = p->bu2 = p->bv2 = 0.0f;
   if (lmesa->rebase) {
      p->bu = lynx3d_rebase3(a->v.s, b->v.s, c->v.s);
      p->bv = lynx3d_rebase3(a->v.t, b->v.t, c->v.t);
   }
}

static void
lynx3d_tp_tex2(const struct lynx3d_context *lmesa, const lynx3dVertex *a,
               const lynx3dVertex *b, const lynx3dVertex *c, struct lynx3d_tp *p)
{
   lynx3d_tp_tex(lmesa, a, b, c, p);
   if (lmesa->rebase2) {
      p->bu2 = lynx3d_rebase3(a->v.s2, b->v.s2, c->v.s2);
      p->bv2 = lynx3d_rebase3(a->v.t2, b->v.t2, c->v.t2);
   }
}

/* Projective: rhw * q, coordinates s / q */
static void
lynx3d_tp_ptex(const struct lynx3d_context *lmesa, const lynx3dVertex *a,
               const lynx3dVertex *b, const lynx3dVertex *c, struct lynx3d_tp *p)
{
   p->scale = lynx3d_rhw_scale(a->v.w * a->v.q, b->v.w * b->v.q, c->v.w * c->v.q);
   p->bu = p->bv = p->bu2 = p->bv2 = 0.0f;
   if (lmesa->rebase) {
      p->bu = lynx3d_rebase3(a->v.s / a->v.q, b->v.s / b->v.q, c->v.s / c->v.q);
      p->bv = lynx3d_rebase3(a->v.t / a->v.q, b->v.t / b->v.q, c->v.t / c->v.q);
   }
   if (lmesa->tex2 && lmesa->rebase2) {
      p->bu2 = lynx3d_rebase3(a->v.s2, b->v.s2, c->v.s2);
      p->bv2 = lynx3d_rebase3(a->v.t2, b->v.t2, c->v.t2);
   }
}

static inline bool
lynx3d_tp_equal(const struct lynx3d_context *lmesa, const struct lynx3d_tp *p)
{
   return lmesa->tp_scale == p->scale && lmesa->tp_bu == p->bu &&
          lmesa->tp_bv == p->bv && lmesa->tp_bu2 == p->bu2 && lmesa->tp_bv2 == p->bv2;
}

static inline void
lynx3d_tp_store(struct lynx3d_context *lmesa, const struct lynx3d_tp *p)
{
   lmesa->tp_scale = p->scale;
   lmesa->tp_bu = p->bu;
   lmesa->tp_bv = p->bv;
   lmesa->tp_bu2 = p->bu2;
   lmesa->tp_bv2 = p->bv2;
}

/*
 * The validator wants x in [0, stride), y in [0, rows); y below 2.45e-4
 * skips the top line (vendor erratum).  Positive floats order as integers.
 */
static inline uint32_t *
lynx3d_emit_xyz(const struct lynx3d_context *lmesa, uint32_t *o,
                const lynx3dVertex *v)
{
   const int32_t x = v->ui[0], y = v->ui[1], z = v->ui[2];

   o[0] = x < 0 ? 0 : x > lmesa->xmax_bits ? lmesa->xmax_bits : x;
   o[1] = y < lmesa->ymin_bits ? 0 : y > lmesa->ymax_bits ? lmesa->ymax_bits : y;
   o[2] = z < 0 ? 0 : z > lmesa->zmax_bits ? lmesa->zmax_bits : z;
   return o + 3;
}

/* X major lines: y in the x register, x in the y register */
static inline uint32_t *
lynx3d_emit_yx(const struct lynx3d_context *lmesa, uint32_t *o,
               const lynx3dVertex *v)
{
   const int32_t x = v->ui[0], y = v->ui[1], z = v->ui[2];

   o[0] = y < lmesa->ymin_bits ? 0 : y > lmesa->ymax_bits ? lmesa->ymax_bits : y;
   o[1] = x < 0 ? 0 : x > lmesa->xmax_bits ? lmesa->xmax_bits : x;
   o[2] = z < 0 ? 0 : z > lmesa->zmax_bits ? lmesa->zmax_bits : z;
   return o + 3;
}

static inline uint32_t *
lynx3d_emit_st(const struct lynx3d_context *lmesa, uint32_t *o, float w,
               float u, float t)
{
   o[0] = fui(w);
   o[1] = fui((u * lmesa->tex_w - lmesa->texel_off) * w);
   o[2] = fui((t * lmesa->tex_h - lmesa->texel_off) * w);
   return o + 3;
}

/* Attribute emitters per FVF: diffuse, [specular], [1/W, S, T] */
static uint32_t *
lynx3d_attr_c(const struct lynx3d_context *lmesa, uint32_t *o,
              const lynx3dVertex *v, const struct lynx3d_tp *p)
{
   o[0] = v->v.color;
   return o + 1;
}

static uint32_t *
lynx3d_attr_cs(const struct lynx3d_context *lmesa, uint32_t *o,
               const lynx3dVertex *v, const struct lynx3d_tp *p)
{
   o[0] = v->v.color;
   o[1] = v->v.spec;
   return o + 2;
}

static uint32_t *
lynx3d_attr_ct(const struct lynx3d_context *lmesa, uint32_t *o,
               const lynx3dVertex *v, const struct lynx3d_tp *p)
{
   o[0] = v->v.color;
   return lynx3d_emit_st(lmesa, o + 1, p->scale != 0.0f ? v->v.w * p->scale :
                         LYNX3D_AFFINE_W, v->v.s - p->bu, v->v.t - p->bv);
}

static uint32_t *
lynx3d_attr_cst(const struct lynx3d_context *lmesa, uint32_t *o,
                const lynx3dVertex *v, const struct lynx3d_tp *p)
{
   o[0] = v->v.color;
   o[1] = v->v.spec;
   return lynx3d_emit_st(lmesa, o + 2, p->scale != 0.0f ? v->v.w * p->scale :
                         LYNX3D_AFFINE_W, v->v.s - p->bu, v->v.t - p->bv);
}

static uint32_t *
lynx3d_attr_cpt(const struct lynx3d_context *lmesa, uint32_t *o,
                const lynx3dVertex *v, const struct lynx3d_tp *p)
{
   const float iq = 1.0f / v->v.q;

   o[0] = v->v.color;
   return lynx3d_emit_st(lmesa, o + 1, p->scale != 0.0f ? v->v.w * v->v.q * p->scale :
                         LYNX3D_AFFINE_W, v->v.s * iq - p->bu, v->v.t * iq - p->bv);
}

static uint32_t *
lynx3d_attr_cspt(const struct lynx3d_context *lmesa, uint32_t *o,
                 const lynx3dVertex *v, const struct lynx3d_tp *p)
{
   const float iq = 1.0f / v->v.q;

   o[0] = v->v.color;
   o[1] = v->v.spec;
   return lynx3d_emit_st(lmesa, o + 2, p->scale != 0.0f ? v->v.w * v->v.q * p->scale :
                         LYNX3D_AFFINE_W, v->v.s * iq - p->bu, v->v.t * iq - p->bv);
}

/* Texture 2: S2, T2 with the 1/W of texture 1 */
static inline uint32_t *
lynx3d_emit_st2(const struct lynx3d_context *lmesa, uint32_t *o,
                const lynx3dVertex *v, const struct lynx3d_tp *p)
{
   const float w = uif(o[-3]);

   o[0] = fui(((v->v.s2 - p->bu2) * lmesa->tex2_w - lmesa->texel_off) * w);
   o[1] = fui(((v->v.t2 - p->bv2) * lmesa->tex2_h - lmesa->texel_off) * w);
   return o + 2;
}

static uint32_t *
lynx3d_attr_ct2(const struct lynx3d_context *lmesa, uint32_t *o,
                const lynx3dVertex *v, const struct lynx3d_tp *p)
{
   return lynx3d_emit_st2(lmesa, lynx3d_attr_ct(lmesa, o, v, p), v, p);
}

static uint32_t *
lynx3d_attr_cst2(const struct lynx3d_context *lmesa, uint32_t *o,
                 const lynx3dVertex *v, const struct lynx3d_tp *p)
{
   return lynx3d_emit_st2(lmesa, lynx3d_attr_cst(lmesa, o, v, p), v, p);
}

static uint32_t *
lynx3d_attr_cpt2(const struct lynx3d_context *lmesa, uint32_t *o,
                 const lynx3dVertex *v, const struct lynx3d_tp *p)
{
   return lynx3d_emit_st2(lmesa, lynx3d_attr_cpt(lmesa, o, v, p), v, p);
}

static uint32_t *
lynx3d_attr_cspt2(const struct lynx3d_context *lmesa, uint32_t *o,
                  const lynx3dVertex *v, const struct lynx3d_tp *p)
{
   return lynx3d_emit_st2(lmesa, lynx3d_attr_cspt(lmesa, o, v, p), v, p);
}

#define EMIT_ATTR_V(l, o, v, p) ((lynx3d_attr_func) (l)->emit_attr)(l, o, v, p)
#define TRI_PARAMS(l, a, b, c, p) ((lynx3d_tp_func) (l)->tri_params)(l, a, b, c, p)

/* Go: ALL_GO (the vendor never sets XY_GO), perspective, flat colour set */
static inline uint32_t
lynx3d_go(const struct lynx3d_context *lmesa, const struct lynx3d_tp *p,
          unsigned flat_set)
{
   uint32_t go = lmesa->go_base;

   if (p->scale == 0.0f)
      go |= LYNX3D_GO_PERSP_OFF;
   if (lmesa->flat)
      go |= LYNX3D_GO_FLAT | LYNX3D_GO_FLAT_V(flat_set);
   return go;
}

/*
 * CMD1 [2:0] of the next draws: with the state block pending it carries
 * the command, else a CMD1 write switches it
 */
static void
lynx3d_set_draw(struct lynx3d_context *lmesa, uint32_t cmd)
{
   lmesa->hw_draw = cmd;
   if (!lmesa->dirty && lynx3dReserve(lmesa, 2))
      lynx3d_reg(&lmesa->cmdbuf, LYNX3D_REG_CMD1, lmesa->cmd1 | LYNX3D_CMD1_DRAW(cmd));
}

static inline void
lynx3d_tri_draw(struct lynx3d_context *lmesa)
{
   if (lmesa->hw_draw != lmesa->tri_cmd)
      lynx3d_set_draw(lmesa, lmesa->tri_cmd);
}

static uint32_t *
lynx3d_emit_all(struct lynx3d_context *lmesa, uint32_t *p,
                const struct lynx3d_tp *tp, unsigned flat)
{
   unsigned i;

   *p++ = LYNX3D_VERTS(LYNX3D_VS_ALL, lmesa->fvf, lynx3d_go(lmesa, tp, flat));
   for (i = 0; i < 3; i++)
      p = lynx3d_emit_xyz(lmesa, p, lmesa->hwset[i]);
   for (i = 0; i < 3; i++)
      p = EMIT_ATTR_V(lmesa, p, lmesa->hwset[i], tp);
   lynx3d_tp_store(lmesa, tp);
   lmesa->hwset_gen = lmesa->gen;
   return p;
}

/*
 * Triangle with the provoking vertex v2: one vertex packet where the sets
 * hold the other two (strips and fans through tnl's clip path, indexed
 * lists), else all three sets
 */
static void
lynx3d_emit_tri(struct lynx3d_context *lmesa, const lynx3dVertex *v0,
                const lynx3dVertex *v1, const lynx3dVertex *v2)
{
   const lynx3dVertex *const v[3] = { v0, v1, v2 };
   struct lynx3d_tp tp;
   unsigned hit = 0, miss = 0, nmiss = 0, i, j, pv = 2;
   uint32_t *p;

   lynx3d_tri_draw(lmesa);
   p = lynx3dReserve(lmesa, 1 + 3 * lmesa->hw_vsize);
   if (!p)
      return;
   /* The dd templates change vertices in place (two-sided colours, offset) */
   if (lmesa->hwset_gen == lmesa->gen && lmesa->RenderIndex == 0) {
      for (i = 0; i < 3; i++) {
         for (j = 0; j < 3; j++)
            if (lmesa->hwset[j] == v[i])
               break;
         if (j < 3) {
            hit |= 1u << j;
            if (i == 2)
               pv = j;
         } else {
            miss = i;
            nmiss++;
         }
      }
   }
   if (nmiss == 1 && (hit == 3 || hit == 5 || hit == 6)) {
      const unsigned s = hit == 3 ? 2 : hit == 5 ? 1 : 0;
      const lynx3dVertex *old = lmesa->hwset[s];

      lmesa->hwset[s] = v[miss];
      TRI_PARAMS(lmesa, lmesa->hwset[0], lmesa->hwset[1], lmesa->hwset[2], &tp);
      if (lynx3d_tp_equal(lmesa, &tp)) {
         *p++ = LYNX3D_VERTS(s, lmesa->fvf, lynx3d_go(lmesa, &tp, miss == 2 ? s : pv));
         p = lynx3d_emit_xyz(lmesa, p, v[miss]);
         p = EMIT_ATTR_V(lmesa, p, v[miss], &tp);
         lynx3dCommit(lmesa, p);
         return;
      }
      lmesa->hwset[s] = old;
   }
   lmesa->hwset[0] = v0;
   lmesa->hwset[1] = v1;
   lmesa->hwset[2] = v2;
   TRI_PARAMS(lmesa, v0, v1, v2, &tp);
   lynx3dCommit(lmesa, lynx3d_emit_all(lmesa, p, &tp, 2));
}

/*
 * Vertex v into set s and a draw of the three sets, flat colour from set
 * flat; all three are sent where the engine does not hold the others with
 * the coordinate parameters of this triangle.
 */
static void
lynx3d_set_vertex(struct lynx3d_context *lmesa, unsigned s, const lynx3dVertex *v,
                  unsigned flat)
{
   struct lynx3d_tp tp;
   uint32_t *p;

   lynx3d_tri_draw(lmesa);
   lmesa->hwset[s] = v;
   p = lynx3dReserve(lmesa, 1 + 3 * lmesa->hw_vsize);
   if (!p)
      return;
   TRI_PARAMS(lmesa, lmesa->hwset[0], lmesa->hwset[1], lmesa->hwset[2], &tp);
   if (lmesa->hwset_gen == lmesa->gen && lynx3d_tp_equal(lmesa, &tp)) {
      *p++ = LYNX3D_VERTS(s, lmesa->fvf, lynx3d_go(lmesa, &tp, flat));
      p = lynx3d_emit_xyz(lmesa, p, v);
      p = EMIT_ATTR_V(lmesa, p, v, &tp);
   } else {
      p = lynx3d_emit_all(lmesa, p, &tp, flat);
   }
   lynx3dCommit(lmesa, p);
}

/* A set changed without a draw: the engine copy is stale */
static inline void
lynx3d_skip_vertex(struct lynx3d_context *lmesa, unsigned s, const lynx3dVertex *v)
{
   lmesa->hwset[s] = v;
   lmesa->hwset_gen = 0;
}

/***********************************************************************
 *                  Window space clipping (scissor)                    *
 ***********************************************************************/

struct lynx3d_cv {
   float x, y, z, w;
   float st[5];		/* s, t, q, s2, t2 times 1/w: linear in window space */
   float c[8];		/* diffuse and specular bytes */
};

static void
lynx3d_to_cv(const struct lynx3d_context *lmesa, const lynx3dVertex *v,
             struct lynx3d_cv *c)
{
   unsigned i;

   c->x = v->v.x;
   c->y = v->v.y;
   c->z = v->v.z;
   c->w = v->v.w;
   if (lmesa->vtx_tex) {
      c->st[0] = v->v.s * v->v.w;
      c->st[1] = v->v.t * v->v.w;
      c->st[2] = (lmesa->vtx_ptex ? v->v.q : 1.0f) * v->v.w;
      c->st[3] = lmesa->tex2 ? v->v.s2 * v->v.w : 0.0f;
      c->st[4] = lmesa->tex2 ? v->v.t2 * v->v.w : 0.0f;
   } else {
      c->st[0] = c->st[1] = c->st[2] = c->st[3] = c->st[4] = 0.0f;
   }
   for (i = 0; i < 4; i++) {
      c->c[i] = (v->v.color >> (8 * i)) & 0xff;
      c->c[4 + i] = (v->v.spec >> (8 * i)) & 0xff;
   }
}

static void
lynx3d_from_cv(const struct lynx3d_context *lmesa, const struct lynx3d_cv *c,
               lynx3dVertex *v)
{
   uint32_t col = 0, spec = 0;
   unsigned i;

   v->v.x = c->x;
   v->v.y = c->y;
   v->v.z = c->z;
   v->v.w = c->w;
   if (lmesa->vtx_tex) {
      const float iw = c->w != 0.0f ? 1.0f / c->w : 0.0f;

      v->v.s = c->st[0] * iw;
      v->v.t = c->st[1] * iw;
      if (lmesa->vtx_ptex)
         v->v.q = c->st[2] * iw;
      if (lmesa->tex2) {
         v->v.s2 = c->st[3] * iw;
         v->v.t2 = c->st[4] * iw;
      }
   }
   for (i = 0; i < 4; i++) {
      col |= (uint32_t) (c->c[i] + 0.5f) << (8 * i);
      spec |= (uint32_t) (c->c[4 + i] + 0.5f) << (8 * i);
   }
   v->v.color = col;
   v->v.spec = spec;
}

static void
lynx3d_cv_lerp(struct lynx3d_cv *d, const struct lynx3d_cv *a,
               const struct lynx3d_cv *b, float t)
{
   unsigned i;

   d->x = a->x + (b->x - a->x) * t;
   d->y = a->y + (b->y - a->y) * t;
   d->z = a->z + (b->z - a->z) * t;
   d->w = a->w + (b->w - a->w) * t;
   for (i = 0; i < 5; i++)
      d->st[i] = a->st[i] + (b->st[i] - a->st[i]) * t;
   for (i = 0; i < 8; i++)
      d->c[i] = a->c[i] + (b->c[i] - a->c[i]) * t;
}

/* Polygon in against one edge: keep where sign * (coord - bound) <= 0 */
static unsigned
lynx3d_clip_edge(const struct lynx3d_cv *in, unsigned n, struct lynx3d_cv *out,
                 bool y, float bound, float sign)
{
   unsigned i, m = 0;

   for (i = 0; i < n; i++) {
      const struct lynx3d_cv *a = &in[i], *b = &in[(i + 1) % n];
      const float da = sign * ((y ? a->y : a->x) - bound);
      const float db = sign * ((y ? b->y : b->x) - bound);

      if (da <= 0.0f)
         out[m++] = *a;
      if ((da <= 0.0f) != (db <= 0.0f))
         lynx3d_cv_lerp(&out[m++], a, b, da / (da - db));
   }
   return m;
}

static void
lynx3d_clip_tri(struct lynx3d_context *lmesa, const lynx3dVertex *v0,
                const lynx3dVertex *v1, const lynx3dVertex *v2)
{
   struct lynx3d_cv a[8], b[8];
   const lynx3dVertex *v[3] = { v0, v1, v2 };
   const unsigned vsize = lmesa->vertex_size;
   unsigned i, n = 3;

   for (i = 0; i < 3; i++)
      lynx3d_to_cv(lmesa, v[i], &a[i]);
   /* Flat shading: every piece keeps the provoking colours */
   if (lmesa->flat)
      for (i = 0; i < 2; i++)
         memcpy(a[i].c, a[2].c, sizeof(a[i].c));

   n = lynx3d_clip_edge(a, n, b, false, lmesa->clip_x0, -1.0f);
   n = lynx3d_clip_edge(b, n, a, false, lmesa->clip_x1, 1.0f);
   n = lynx3d_clip_edge(a, n, b, true, lmesa->clip_y0, -1.0f);
   n = lynx3d_clip_edge(b, n, a, true, lmesa->clip_y1, 1.0f);
   if (n < 3)
      return;

   if (lmesa->clip_verts_size < n) {
      free(lmesa->clip_verts);
      lmesa->clip_verts = malloc(n * sizeof(lynx3dVertex));
      lmesa->clip_verts_size = lmesa->clip_verts ? n : 0;
      if (!lmesa->clip_verts)
         return;
   }
   for (i = 0; i < n; i++) {
      lynx3dVertex *cv = &lmesa->clip_verts[i];

      memcpy(cv, v0, vsize * 4);
      lynx3d_from_cv(lmesa, &a[i], cv);
   }
   for (i = 2; i < n; i++)
      lynx3d_emit_tri(lmesa, &lmesa->clip_verts[0], &lmesa->clip_verts[i - 1],
                      &lmesa->clip_verts[i]);
   /* The pieces live in clip_verts only until the next clip */
   lmesa->hwset_gen = 0;
}

static inline bool
lynx3d_inside(const struct lynx3d_context *lmesa, const lynx3dVertex *v)
{
   return v->v.x >= lmesa->clip_x0 && v->v.x <= lmesa->clip_x1 &&
          v->v.y >= lmesa->clip_y0 && v->v.y <= lmesa->clip_y1;
}

/* Triangle without culling, clipped where the state needs it */
static void
lynx3d_draw_tri(struct lynx3d_context *lmesa, const lynx3dVertex *v0,
                const lynx3dVertex *v1, const lynx3dVertex *v2)
{
   if (lmesa->clip_tris &&
       !(lynx3d_inside(lmesa, v0) && lynx3d_inside(lmesa, v1) &&
         lynx3d_inside(lmesa, v2))) {
      lynx3d_clip_tri(lmesa, v0, v1, v2);
      return;
   }
   lynx3d_emit_tri(lmesa, v0, v1, v2);
}

/***********************************************************************
 *                       Triangles, quads, culling                     *
 ***********************************************************************/

/* Twice the signed window area, y down */
static inline float
lynx3d_area(const lynx3dVertex *v0, const lynx3dVertex *v1,
            const lynx3dVertex *v2)
{
   return (v0->v.x - v2->v.x) * (v1->v.y - v2->v.y) -
          (v0->v.y - v2->v.y) * (v1->v.x - v2->v.x);
}

static inline bool
lynx3d_culled(const struct lynx3d_context *lmesa, float cc)
{
   return cc > 0.0f ? lmesa->cull_pos : cc < 0.0f ? lmesa->cull_neg : true;
}

static void
lynx3d_tri(struct lynx3d_context *lmesa, lynx3dVertex *v0, lynx3dVertex *v1,
           lynx3dVertex *v2)
{
   if (!lynx3d_culled(lmesa, lynx3d_area(v0, v1, v2)))
      lynx3d_draw_tri(lmesa, v0, v1, v2);
}

/* Quad as (v0 v1 v3), (v1 v2 v3): set 0 replaced, v3 provoking in set 2 */
static void
lynx3d_quad(struct lynx3d_context *lmesa, lynx3dVertex *v0, lynx3dVertex *v1,
            lynx3dVertex *v2, lynx3dVertex *v3)
{
   const float cc = (v0->v.x - v2->v.x) * (v1->v.y - v3->v.y) -
                    (v0->v.y - v2->v.y) * (v1->v.x - v3->v.x);

   if (lynx3d_culled(lmesa, cc))
      return;
   if (lmesa->clip_tris) {
      lynx3d_draw_tri(lmesa, v0, v1, v3);
      lynx3d_draw_tri(lmesa, v1, v2, v3);
      return;
   }
   lynx3d_emit_tri(lmesa, v0, v1, v3);
   lynx3d_set_vertex(lmesa, 0, v2, 2);
}

/***********************************************************************
 *                  Lines and points as triangles                      *
 ***********************************************************************/

/* Corners a0 a1 (from v0) b0 b1 (from v1): (a0 a1 b0), then b1 into set 0 */
static void
lynx3d_quad4(struct lynx3d_context *lmesa, lynx3dVertex *q)
{
   if (lmesa->clip_tris) {
      lynx3d_draw_tri(lmesa, &q[0], &q[1], &q[2]);
      lynx3d_draw_tri(lmesa, &q[3], &q[1], &q[2]);
      return;
   }
   lynx3d_emit_tri(lmesa, &q[0], &q[1], &q[2]);
   lynx3d_set_vertex(lmesa, 0, &q[3], 2);
   lmesa->hwset_gen = 0;
}

/*
 * One pixel lines by draw command 1 (Y major) / 2 (X major, x and y
 * swapped in the vertex registers), 5 / 6 antialiased, the endpoints
 * ordered by the major axis (vendor sub_baa01850); the third set repeats
 * the end so the engine holds three valid sets
 */
static void
lynx3d_hw_line(struct lynx3d_context *lmesa, const lynx3dVertex *v0,
               const lynx3dVertex *v1)
{
   const bool xmajor = fabsf(v1->v.x - v0->v.x) > fabsf(v1->v.y - v0->v.y);
   const bool swap = xmajor ? v1->v.x < v0->v.x : v1->v.y < v0->v.y;
   const lynx3dVertex *a = swap ? v1 : v0, *b = swap ? v0 : v1;
   const uint32_t cmd = (xmajor ? LYNX3D_DRAW_LINE_X : LYNX3D_DRAW_LINE_Y) +
                        (lmesa->line_aa ? LYNX3D_DRAW_AA_OFFSET : 0);
   struct lynx3d_tp tp;
   unsigned i;
   uint32_t *p;

   if (lmesa->hw_draw != cmd)
      lynx3d_set_draw(lmesa, cmd);
   p = lynx3dReserve(lmesa, 1 + 3 * lmesa->hw_vsize);
   if (!p)
      return;
   lmesa->hwset[0] = a;
   lmesa->hwset[1] = b;
   lmesa->hwset[2] = b;
   TRI_PARAMS(lmesa, a, b, b, &tp);
   /* GL's flat colour is the second vertex's */
   *p++ = LYNX3D_VERTS(LYNX3D_VS_ALL, lmesa->fvf, lynx3d_go(lmesa, &tp, swap ? 0 : 1));
   for (i = 0; i < 3; i++)
      p = xmajor ? lynx3d_emit_yx(lmesa, p, lmesa->hwset[i]) :
                   lynx3d_emit_xyz(lmesa, p, lmesa->hwset[i]);
   for (i = 0; i < 3; i++)
      p = EMIT_ATTR_V(lmesa, p, lmesa->hwset[i], &tp);
   lynx3dCommit(lmesa, p);
   lmesa->hwset_gen = 0;
   lmesa->point_gen = 0;
}

/* One pixel points by draw command 3 from set 0, the sets primed once */
static void
lynx3d_hw_point(struct lynx3d_context *lmesa, const lynx3dVertex *v)
{
   struct lynx3d_tp tp;
   unsigned i;
   uint32_t *p;

   if (lmesa->hw_draw != LYNX3D_DRAW_POINT)
      lynx3d_set_draw(lmesa, LYNX3D_DRAW_POINT);
   p = lynx3dReserve(lmesa, 1 + 3 * lmesa->hw_vsize);
   if (!p)
      return;
   TRI_PARAMS(lmesa, v, v, v, &tp);
   if (lmesa->point_gen == lmesa->gen) {
      *p++ = LYNX3D_VERTS(LYNX3D_VS_V0, lmesa->fvf, lynx3d_go(lmesa, &tp, 0));
      p = lynx3d_emit_xyz(lmesa, p, v);
      p = EMIT_ATTR_V(lmesa, p, v, &tp);
   } else {
      *p++ = LYNX3D_VERTS(LYNX3D_VS_ALL, lmesa->fvf, lynx3d_go(lmesa, &tp, 0));
      for (i = 0; i < 3; i++)
         p = lynx3d_emit_xyz(lmesa, p, v);
      for (i = 0; i < 3; i++)
         p = EMIT_ATTR_V(lmesa, p, v, &tp);
      lmesa->point_gen = lmesa->gen;
   }
   lynx3dCommit(lmesa, p);
   lmesa->hwset_gen = 0;
}

static void
lynx3d_line(struct lynx3d_context *lmesa, lynx3dVertex *v0, lynx3dVertex *v1)
{
   const unsigned vsize = lmesa->vertex_size * 4;
   const float hw = lmesa->line_width * 0.5f;
   lynx3dVertex q[4];
   float dx = 0.0f, dy = 0.0f;

   if (lmesa->hw_line_on && !lmesa->clip_tris) {
      lynx3d_hw_line(lmesa, v0, v1);
      return;
   }
   if (fabsf(v1->v.x - v0->v.x) >= fabsf(v1->v.y - v0->v.y))
      dy = hw;
   else
      dx = hw;

   memcpy(&q[0], v0, vsize);
   memcpy(&q[1], v0, vsize);
   memcpy(&q[2], v1, vsize);
   memcpy(&q[3], v1, vsize);
   q[0].v.x -= dx;
   q[0].v.y -= dy;
   q[1].v.x += dx;
   q[1].v.y += dy;
   q[2].v.x -= dx;
   q[2].v.y -= dy;
   q[3].v.x += dx;
   q[3].v.y += dy;
   lynx3d_quad4(lmesa, q);
}

static void
lynx3d_point(struct lynx3d_context *lmesa, lynx3dVertex *v0)
{
   const unsigned vsize = lmesa->vertex_size * 4;
   const float h = lmesa->point_size * 0.5f;
   lynx3dVertex q[4];
   unsigned i;

   if (lmesa->hw_point_on && (!lmesa->clip_tris || lynx3d_inside(lmesa, v0))) {
      lynx3d_hw_point(lmesa, v0);
      return;
   }
   for (i = 0; i < 4; i++) {
      memcpy(&q[i], v0, vsize);
      q[i].v.x += (i & 1) ? h : -h;
      q[i].v.y += (i & 2) ? h : -h;
   }
   lynx3d_quad4(lmesa, q);
}

/***********************************************************************
 *          Macros for t_dd_tritmp.h to draw basic primitives          *
 ***********************************************************************/

#define TRI(a, b, c)						\
do {								\
   if (DO_FALLBACK)						\
      lmesa->draw_tri(lmesa, a, b, c);				\
   else								\
      lynx3d_tri(lmesa, a, b, c);				\
} while (0)

#define QUAD(a, b, c, d)					\
do {								\
   if (DO_FALLBACK) {						\
      lmesa->draw_tri(lmesa, a, b, d);				\
      lmesa->draw_tri(lmesa, b, c, d);				\
   } else							\
      lynx3d_quad(lmesa, a, b, c, d);				\
} while (0)

#define LINE(v0, v1)						\
do {								\
   if (DO_FALLBACK)						\
      lmesa->draw_line(lmesa, v0, v1);				\
   else								\
      lynx3d_line(lmesa, v0, v1);				\
} while (0)

#define POINT(v0)						\
do {								\
   if (DO_FALLBACK)						\
      lmesa->draw_point(lmesa, v0);				\
   else								\
      lynx3d_point(lmesa, v0);					\
} while (0)

/***********************************************************************
 *              Build render functions from dd templates               *
 ***********************************************************************/

#define LYNX3D_OFFSET_BIT	0x01
#define LYNX3D_TWOSIDE_BIT	0x02
#define LYNX3D_UNFILLED_BIT	0x04
#define LYNX3D_FALLBACK_BIT	0x08
#define LYNX3D_MAX_TRIFUNC	0x10

static struct {
   tnl_points_func	points;
   tnl_line_func	line;
   tnl_triangle_func	triangle;
   tnl_quad_func	quad;
} rast_tab[LYNX3D_MAX_TRIFUNC];

#define DO_FALLBACK (IND & LYNX3D_FALLBACK_BIT)
#define DO_OFFSET   (IND & LYNX3D_OFFSET_BIT)
#define DO_UNFILLED (IND & LYNX3D_UNFILLED_BIT)
#define DO_TWOSIDE  (IND & LYNX3D_TWOSIDE_BIT)
#define DO_FLAT      0
#define DO_TRI       1
#define DO_QUAD      1
#define DO_LINE      1
#define DO_POINTS    1
#define DO_FULL_QUAD 1

#define HAVE_SPEC         1
#define HAVE_BACK_COLORS  0
#define HAVE_HW_FLATSHADE 1
#define VERTEX            lynx3dVertex
#define TAB               rast_tab

/* Z in LSB units: offset units count LSBs */
#define DEPTH_SCALE (1.0f / ctx->DrawBuffer->_MRD)
#define UNFILLED_TRI unfilled_tri
#define UNFILLED_QUAD unfilled_quad
#define VERT_X(_v) _v->v.x
#define VERT_Y(_v) _v->v.y
#define VERT_Z(_v) _v->v.z
#define AREA_IS_CCW(a) ((a) > 0)
#define GET_VERTEX(e) (lmesa->verts + ((e) * lmesa->vertex_size * sizeof(int)))

/* Colours are host 0xAARRGGBB dwords on either byte order */
#define VERT_SET_RGBA(v, c)					\
do {								\
   GLubyte _r, _g, _b, _a;					\
   UNCLAMPED_FLOAT_TO_UBYTE(_r, (c)[0]);			\
   UNCLAMPED_FLOAT_TO_UBYTE(_g, (c)[1]);			\
   UNCLAMPED_FLOAT_TO_UBYTE(_b, (c)[2]);			\
   UNCLAMPED_FLOAT_TO_UBYTE(_a, (c)[3]);			\
   (v)->ui[LYNX3D_V_COLOR] = LYNX3D_PACK8888(_a, _r, _g, _b);	\
} while (0)

#define VERT_COPY_RGBA(v0, v1) (v0)->ui[LYNX3D_V_COLOR] = (v1)->ui[LYNX3D_V_COLOR]
#define VERT_SAVE_RGBA(idx)    color[idx] = v[idx]->ui[LYNX3D_V_COLOR]
#define VERT_RESTORE_RGBA(idx) v[idx]->ui[LYNX3D_V_COLOR] = color[idx]

/* The back secondary colour keeps the fog factor in the alpha byte */
#define VERT_SET_SPEC(v, c)					\
do {								\
   GLubyte _r, _g, _b;						\
   UNCLAMPED_FLOAT_TO_UBYTE(_r, (c)[0]);			\
   UNCLAMPED_FLOAT_TO_UBYTE(_g, (c)[1]);			\
   UNCLAMPED_FLOAT_TO_UBYTE(_b, (c)[2]);			\
   (v)->ui[LYNX3D_V_SPEC] = ((v)->ui[LYNX3D_V_SPEC] & 0xff000000) |	\
                            LYNX3D_PACK8888(0, _r, _g, _b);	\
} while (0)
#define VERT_COPY_SPEC(v0, v1) (v0)->ui[LYNX3D_V_SPEC] = (v1)->ui[LYNX3D_V_SPEC]
#define VERT_SAVE_SPEC(idx)    spec[idx] = v[idx]->ui[LYNX3D_V_SPEC]
#define VERT_RESTORE_SPEC(idx) v[idx]->ui[LYNX3D_V_SPEC] = spec[idx]

#define LOCAL_VARS(n)						\
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);		\
   GLuint color[n] = { 0 }, spec[n] = { 0 };			\
   (void) color; (void) spec;

/***********************************************************************
 *                Helpers for rendering unfilled primitives            *
 ***********************************************************************/

#define RASTERIZE(x) if (lmesa->reduced_primitive != reduced_prim[x]) \
                        lynx3dRasterPrimitive(ctx, reduced_prim[x])
#define RENDER_PRIMITIVE lmesa->render_primitive
#define TAG(x) x
#define IND LYNX3D_FALLBACK_BIT
#include "tnl_dd/t_dd_unfilled.h"
#undef IND

/***********************************************************************
 *                      Generate GL render functions                   *
 ***********************************************************************/

#define IND (0)
#define TAG(x) x
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LYNX3D_OFFSET_BIT)
#define TAG(x) x##_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LYNX3D_TWOSIDE_BIT)
#define TAG(x) x##_twoside
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LYNX3D_TWOSIDE_BIT|LYNX3D_OFFSET_BIT)
#define TAG(x) x##_twoside_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LYNX3D_UNFILLED_BIT)
#define TAG(x) x##_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LYNX3D_OFFSET_BIT|LYNX3D_UNFILLED_BIT)
#define TAG(x) x##_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LYNX3D_TWOSIDE_BIT|LYNX3D_UNFILLED_BIT)
#define TAG(x) x##_twoside_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LYNX3D_TWOSIDE_BIT|LYNX3D_OFFSET_BIT|LYNX3D_UNFILLED_BIT)
#define TAG(x) x##_twoside_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LYNX3D_FALLBACK_BIT)
#define TAG(x) x##_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LYNX3D_OFFSET_BIT|LYNX3D_FALLBACK_BIT)
#define TAG(x) x##_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LYNX3D_TWOSIDE_BIT|LYNX3D_FALLBACK_BIT)
#define TAG(x) x##_twoside_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LYNX3D_TWOSIDE_BIT|LYNX3D_OFFSET_BIT|LYNX3D_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LYNX3D_UNFILLED_BIT|LYNX3D_FALLBACK_BIT)
#define TAG(x) x##_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LYNX3D_OFFSET_BIT|LYNX3D_UNFILLED_BIT|LYNX3D_FALLBACK_BIT)
#define TAG(x) x##_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LYNX3D_TWOSIDE_BIT|LYNX3D_UNFILLED_BIT|LYNX3D_FALLBACK_BIT)
#define TAG(x) x##_twoside_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (LYNX3D_TWOSIDE_BIT|LYNX3D_OFFSET_BIT|LYNX3D_UNFILLED_BIT| \
             LYNX3D_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_unfilled_fallback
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
}

/***********************************************************************
 *                    Rasterization fallback helpers                   *
 ***********************************************************************/

static void
lynx3d_fallback_tri(struct lynx3d_context *lmesa, lynx3dVertex *v0,
                    lynx3dVertex *v1, lynx3dVertex *v2)
{
   struct gl_context *ctx = &lmesa->glCtx;
   SWvertex v[3];

   _swsetup_Translate(ctx, v0, &v[0]);
   _swsetup_Translate(ctx, v1, &v[1]);
   _swsetup_Translate(ctx, v2, &v[2]);
   _swrast_render_start(ctx);
   _swrast_Triangle(ctx, &v[0], &v[1], &v[2]);
   _swrast_render_finish(ctx);
}

static void
lynx3d_fallback_line(struct lynx3d_context *lmesa, lynx3dVertex *v0,
                     lynx3dVertex *v1)
{
   struct gl_context *ctx = &lmesa->glCtx;
   SWvertex v[2];

   _swsetup_Translate(ctx, v0, &v[0]);
   _swsetup_Translate(ctx, v1, &v[1]);
   _swrast_render_start(ctx);
   _swrast_Line(ctx, &v[0], &v[1]);
   _swrast_render_finish(ctx);
}

static void
lynx3d_fallback_point(struct lynx3d_context *lmesa, lynx3dVertex *v0)
{
   struct gl_context *ctx = &lmesa->glCtx;
   SWvertex v[1];

   _swsetup_Translate(ctx, v0, &v[0]);
   _swrast_render_start(ctx);
   _swrast_Point(ctx, &v[0]);
   _swrast_render_finish(ctx);
}

/***********************************************************************
 *     Unclipped primitives: strips and fans by vertex set rotation    *
 ***********************************************************************/

#define VERT(i) ((lynx3dVertex *) (vertptr + (size_t) (elt ? elt[i] : (i)) * vertsize))

#define RENDER_LOCALS							\
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);			\
   const GLubyte *vertptr = lmesa->verts;				\
   const size_t vertsize = lmesa->vertex_size * sizeof(GLuint);	\
   (void) lmesa; (void) vertptr; (void) vertsize

static void
lynx3d_render_points(struct gl_context *ctx, GLuint start, GLuint count,
                     const GLuint *elt)
{
   RENDER_LOCALS;
   GLuint i;

   lynx3dRenderPrimitive(ctx, GL_POINTS);
   for (i = start; i < count; i++)
      lynx3d_point(lmesa, VERT(i));
}

static void
lynx3d_render_lines(struct gl_context *ctx, GLuint start, GLuint count,
                    const GLuint *elt)
{
   RENDER_LOCALS;
   GLuint i;

   lynx3dRenderPrimitive(ctx, GL_LINES);
   for (i = start + 1; i < count; i += 2)
      lynx3d_line(lmesa, VERT(i - 1), VERT(i));
}

static void
lynx3d_render_line_strip(struct gl_context *ctx, GLuint start, GLuint count,
                         const GLuint *elt)
{
   RENDER_LOCALS;
   GLuint i;

   lynx3dRenderPrimitive(ctx, GL_LINE_STRIP);
   for (i = start + 1; i < count; i++)
      lynx3d_line(lmesa, VERT(i - 1), VERT(i));
}

static void
lynx3d_render_line_loop(struct gl_context *ctx, GLuint start, GLuint count,
                        GLuint flags, const GLuint *elt)
{
   RENDER_LOCALS;
   GLuint i;

   lynx3dRenderPrimitive(ctx, GL_LINE_LOOP);
   if (start + 1 >= count)
      return;
   if (flags & PRIM_BEGIN)
      lynx3d_line(lmesa, VERT(start), VERT(start + 1));
   for (i = start + 2; i < count; i++)
      lynx3d_line(lmesa, VERT(i - 1), VERT(i));
   if (flags & PRIM_END)
      lynx3d_line(lmesa, VERT(count - 1), VERT(start));
}

static void
lynx3d_render_triangles(struct gl_context *ctx, GLuint start, GLuint count,
                        const GLuint *elt)
{
   RENDER_LOCALS;
   GLuint i;

   lynx3dRenderPrimitive(ctx, GL_TRIANGLES);
   for (i = start + 2; i < count; i += 3)
      lynx3d_tri(lmesa, VERT(i - 2), VERT(i - 1), VERT(i));
}

/* Triangle k of a strip: the newest vertex replaces set k % 3 */
static void
lynx3d_render_tri_strip(struct gl_context *ctx, GLuint start, GLuint count,
                        const GLuint *elt)
{
   RENDER_LOCALS;
   GLuint j;

   lynx3dRenderPrimitive(ctx, GL_TRIANGLE_STRIP);
   if (!lmesa->strips || lmesa->clip_tris) {
      for (j = start + 2; j < count; j++) {
         const GLuint parity = (j - start) & 1;

         lynx3d_tri(lmesa, VERT(j - 2 + parity), VERT(j - 1 - parity), VERT(j));
      }
      return;
   }

   lmesa->hwset_gen = 0;
   if (start + 2 < count) {
      lmesa->hwset[0] = VERT(start);
      lmesa->hwset[1] = VERT(start + 1);
   }
   for (j = start + 2; j < count; j++) {
      const GLuint parity = (j - start) & 1;
      const unsigned s = (j - start) % 3;
      lynx3dVertex *v = VERT(j);

      if (lynx3d_culled(lmesa, lynx3d_area(VERT(j - 2 + parity),
                                           VERT(j - 1 - parity), v)))
         lynx3d_skip_vertex(lmesa, s, v);
      else
         lynx3d_set_vertex(lmesa, s, v, s);
   }
}

/* Fans keep vertex 0 in set 0, the others alternate between sets 1 and 2 */
static void
lynx3d_render_fan(struct gl_context *ctx, GLuint start, GLuint count,
                  const GLuint *elt, bool polygon)
{
   RENDER_LOCALS;
   lynx3dVertex *v0 = VERT(start);
   GLuint j;

   if (!lmesa->strips || lmesa->clip_tris) {
      for (j = start + 2; j < count; j++) {
         if (polygon)
            lynx3d_tri(lmesa, VERT(j - 1), VERT(j), v0);
         else
            lynx3d_tri(lmesa, v0, VERT(j - 1), VERT(j));
      }
      return;
   }

   lmesa->hwset_gen = 0;
   if (start + 2 < count) {
      lmesa->hwset[0] = v0;
      lmesa->hwset[1] = VERT(start + 1);
   }
   for (j = start + 2; j < count; j++) {
      const unsigned s = 1 + ((j - start - 1) & 1);
      lynx3dVertex *v = VERT(j);

      if (lynx3d_culled(lmesa, lynx3d_area(v0, VERT(j - 1), v)))
         lynx3d_skip_vertex(lmesa, s, v);
      else
         lynx3d_set_vertex(lmesa, s, v, polygon ? 0 : s);
   }
}

static void
lynx3d_render_tri_fan(struct gl_context *ctx, GLuint start, GLuint count,
                      const GLuint *elt)
{
   lynx3dRenderPrimitive(ctx, GL_TRIANGLE_FAN);
   lynx3d_render_fan(ctx, start, count, elt, false);
}

static void
lynx3d_render_poly(struct gl_context *ctx, GLuint start, GLuint count,
                   const GLuint *elt)
{
   lynx3dRenderPrimitive(ctx, GL_POLYGON);
   lynx3d_render_fan(ctx, start, count, elt, true);
}

static void
lynx3d_render_quads(struct gl_context *ctx, GLuint start, GLuint count,
                    const GLuint *elt)
{
   RENDER_LOCALS;
   GLuint j;

   lynx3dRenderPrimitive(ctx, GL_QUADS);
   for (j = start + 3; j < count; j += 4)
      lynx3d_quad(lmesa, VERT(j - 3), VERT(j - 2), VERT(j - 1), VERT(j));
}

/* Smooth quad strips are triangle strips, flat ones need v(2i + 3) per quad */
static void
lynx3d_render_quad_strip(struct gl_context *ctx, GLuint start, GLuint count,
                         const GLuint *elt)
{
   RENDER_LOCALS;
   GLuint j;

   if (!lmesa->flat) {
      lynx3d_render_tri_strip(ctx, start, count - ((count - start) & 1), elt);
      lynx3dRenderPrimitive(ctx, GL_QUAD_STRIP);
      return;
   }
   lynx3dRenderPrimitive(ctx, GL_QUAD_STRIP);
   for (j = start + 3; j < count; j += 2)
      lynx3d_quad(lmesa, VERT(j - 1), VERT(j - 3), VERT(j - 2), VERT(j));
}

static void
lynx3d_render_noop(struct gl_context *ctx, GLuint start, GLuint count,
                   GLuint flags)
{
}

#define RENDER_TABLE(TAG, ELTS)						\
static void TAG##_points(struct gl_context *ctx, GLuint s, GLuint c, GLuint f)	\
{ lynx3d_render_points(ctx, s, c, ELTS); }				\
static void TAG##_lines(struct gl_context *ctx, GLuint s, GLuint c, GLuint f)	\
{ lynx3d_render_lines(ctx, s, c, ELTS); }				\
static void TAG##_line_loop(struct gl_context *ctx, GLuint s, GLuint c, GLuint f) \
{ lynx3d_render_line_loop(ctx, s, c, f, ELTS); }			\
static void TAG##_line_strip(struct gl_context *ctx, GLuint s, GLuint c, GLuint f) \
{ lynx3d_render_line_strip(ctx, s, c, ELTS); }				\
static void TAG##_triangles(struct gl_context *ctx, GLuint s, GLuint c, GLuint f) \
{ lynx3d_render_triangles(ctx, s, c, ELTS); }				\
static void TAG##_tri_strip(struct gl_context *ctx, GLuint s, GLuint c, GLuint f) \
{ lynx3d_render_tri_strip(ctx, s, c, ELTS); }				\
static void TAG##_tri_fan(struct gl_context *ctx, GLuint s, GLuint c, GLuint f)	\
{ lynx3d_render_tri_fan(ctx, s, c, ELTS); }				\
static void TAG##_quads(struct gl_context *ctx, GLuint s, GLuint c, GLuint f)	\
{ lynx3d_render_quads(ctx, s, c, ELTS); }				\
static void TAG##_quad_strip(struct gl_context *ctx, GLuint s, GLuint c, GLuint f) \
{ lynx3d_render_quad_strip(ctx, s, c, ELTS); }				\
static void TAG##_poly(struct gl_context *ctx, GLuint s, GLuint c, GLuint f)	\
{ lynx3d_render_poly(ctx, s, c, ELTS); }				\
static tnl_render_func TAG##_tab[GL_POLYGON + 2] = {			\
   TAG##_points, TAG##_lines, TAG##_line_loop, TAG##_line_strip,	\
   TAG##_triangles, TAG##_tri_strip, TAG##_tri_fan, TAG##_quads,	\
   TAG##_quad_strip, TAG##_poly, lynx3d_render_noop,			\
};

RENDER_TABLE(lynx3d_verts, NULL)
RENDER_TABLE(lynx3d_elts, TNL_CONTEXT(ctx)->vb.Elts)

/**********************************************************************/
/*                   Render clipped primitives                        */
/**********************************************************************/

static void
lynx3dRenderClippedPoly(struct gl_context *ctx, const GLuint *elts, GLuint n)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   const GLuint prim = lmesa->render_primitive;

   /* Clipped polygons are fans of the clipped vertices */
   if (lmesa->RenderIndex == 0 && n >= 3) {
      lynx3d_render_fan(ctx, 0, n, elts, true);
   } else {
      _tnl_RenderClippedPolygon(ctx, elts, n);
   }
   /* The next clipped polygon reuses the new vertices' slots */
   lmesa->hwset_gen = 0;
   if (prim != GL_POLYGON)
      tnl->Driver.Render.PrimitiveNotify(ctx, prim);
}

static void
lynx3dRenderClippedLine(struct gl_context *ctx, GLuint ii, GLuint jj)
{
   TNL_CONTEXT(ctx)->Driver.Render.Line(ctx, ii, jj);
}

/**********************************************************************/
/*                    Choose render functions                         */
/**********************************************************************/

#define DD_TRI_LIGHT_TWOSIDE (1 << 1)
#define DD_TRI_UNFILLED      (1 << 2)
#define DD_TRI_STIPPLE       (1 << 4)
#define DD_TRI_OFFSET        (1 << 5)
#define DD_LINE_STIPPLE      (1 << 7)
#define DD_POINT_ATTEN       (1 << 9)
#define ANY_FALLBACK_FLAGS (DD_TRI_STIPPLE | DD_LINE_STIPPLE | DD_POINT_ATTEN)
#define ANY_RASTER_FLAGS (DD_TRI_LIGHT_TWOSIDE | DD_TRI_OFFSET | DD_TRI_UNFILLED)

void
lynx3dChooseRenderState(struct gl_context *ctx)
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);
   const GLuint flags =
      ((ctx->Light.Enabled && ctx->Light.Model.TwoSide) ? DD_TRI_LIGHT_TWOSIDE : 0) |
      ((ctx->Polygon.FrontMode != GL_FILL || ctx->Polygon.BackMode != GL_FILL) ?
       DD_TRI_UNFILLED : 0) |
      (ctx->Polygon.StippleFlag ? DD_TRI_STIPPLE : 0) |
      ((ctx->Polygon.OffsetPoint || ctx->Polygon.OffsetLine ||
        ctx->Polygon.OffsetFill) ? DD_TRI_OFFSET : 0) |
      (ctx->Line.StippleFlag ? DD_LINE_STIPPLE : 0) |
      (ctx->Point._Attenuated ? DD_POINT_ATTEN : 0);
   GLuint index = 0;

   lmesa->draw_point = lynx3d_point;
   lmesa->draw_line = lynx3d_line;
   lmesa->draw_tri = lynx3d_tri;

   if (flags & (ANY_FALLBACK_FLAGS | ANY_RASTER_FLAGS)) {
      if (flags & DD_TRI_LIGHT_TWOSIDE)
         index |= LYNX3D_TWOSIDE_BIT;
      if (flags & DD_TRI_OFFSET)
         index |= LYNX3D_OFFSET_BIT;
      if (flags & DD_TRI_UNFILLED)
         index |= LYNX3D_UNFILLED_BIT;
      /* Stipples and attenuated points in swrast */
      if (flags & ANY_FALLBACK_FLAGS) {
         if (flags & DD_TRI_STIPPLE)
            lmesa->draw_tri = lynx3d_fallback_tri;
         if (flags & DD_LINE_STIPPLE)
            lmesa->draw_line = lynx3d_fallback_line;
         if (flags & DD_POINT_ATTEN)
            lmesa->draw_point = lynx3d_fallback_point;
         index |= LYNX3D_FALLBACK_BIT;
      }
   }

   if (lmesa->RenderIndex != index) {
      lmesa->RenderIndex = index;

      tnl->Driver.Render.Points = rast_tab[index].points;
      tnl->Driver.Render.Line = rast_tab[index].line;
      tnl->Driver.Render.Triangle = rast_tab[index].triangle;
      tnl->Driver.Render.Quad = rast_tab[index].quad;

      if (index == 0) {
         tnl->Driver.Render.PrimTabVerts = lynx3d_verts_tab;
         tnl->Driver.Render.PrimTabElts = lynx3d_elts_tab;
         tnl->Driver.Render.ClippedLine = rast_tab[index].line;
         tnl->Driver.Render.ClippedPolygon = lynx3dRenderClippedPoly;
      } else {
         tnl->Driver.Render.PrimTabVerts = _tnl_render_tab_verts;
         tnl->Driver.Render.PrimTabElts = _tnl_render_tab_elts;
         tnl->Driver.Render.ClippedLine = lynx3dRenderClippedLine;
         tnl->Driver.Render.ClippedPolygon = lynx3dRenderClippedPoly;
      }
   }
}

/**********************************************************************/
/*                 High level hooks for t_vb_render.c                 */
/**********************************************************************/

static void
lynx3dRasterPrimitive(struct gl_context *ctx, GLenum prim)
{
   LYNX3D_CONTEXT(ctx)->reduced_primitive = prim;
}

static void
lynx3dRenderPrimitive(struct gl_context *ctx, GLenum prim)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);
   const GLenum rprim = reduced_prim[prim];

   lmesa->render_primitive = prim;
   if (rprim == GL_TRIANGLES && (ctx->Polygon.FrontMode != GL_FILL ||
                                 ctx->Polygon.BackMode != GL_FILL))
      return;
   if (lmesa->reduced_primitive != rprim)
      lynx3dRasterPrimitive(ctx, rprim);
}

#define EMIT_ATTR(ATTR, STYLE)						\
do {									\
   lmesa->vertex_attrs[lmesa->vertex_attr_count].attrib = (ATTR);	\
   lmesa->vertex_attrs[lmesa->vertex_attr_count].format = (STYLE);	\
   lmesa->vertex_attr_count++;						\
} while (0)

#define EMIT_PAD(N)							\
do {									\
   lmesa->vertex_attrs[lmesa->vertex_attr_count].attrib = 0;		\
   lmesa->vertex_attrs[lmesa->vertex_attr_count].format = EMIT_PAD;	\
   lmesa->vertex_attrs[lmesa->vertex_attr_count].offset = (N);		\
   lmesa->vertex_attr_count++;						\
} while (0)

/*
 * tnl vertex and the hardware vertex of this run: FVF groups, Go bits and
 * the texture coordinate scale
 */
static void
lynx3dSetVertexFormat(struct gl_context *ctx)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct vertex_buffer *VB = &tnl->vb;
   const GLbitfield64 index_bitset = tnl->render_inputs_bitset;
   const bool spec = lmesa->cmd1 & (LYNX3D_CMD1_SPECULAR |
                                    LYNX3D_CMD1_FOG(LYNX3D_FOG_LOCAL));
   const struct lynx3d_tex_obj *t = lmesa->tex;

   VB->AttribPtr[VERT_ATTRIB_POS] = VB->NdcPtr;
   lmesa->vertex_attr_count = 0;

   EMIT_ATTR(_TNL_ATTRIB_POS, EMIT_4F_VIEWPORT);
#if UTIL_ARCH_LITTLE_ENDIAN
   EMIT_ATTR(_TNL_ATTRIB_COLOR0, EMIT_4UB_4F_BGRA);
   if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_COLOR1))
      EMIT_ATTR(_TNL_ATTRIB_COLOR1, EMIT_3UB_3F_BGR);
   else
      EMIT_PAD(3);
   if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_FOG))
      EMIT_ATTR(_TNL_ATTRIB_FOG, EMIT_1UB_1F);
   else
      EMIT_PAD(1);
#else
   EMIT_ATTR(_TNL_ATTRIB_COLOR0, EMIT_4UB_4F_ARGB);
   if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_FOG))
      EMIT_ATTR(_TNL_ATTRIB_FOG, EMIT_1UB_1F);
   else
      EMIT_PAD(1);
   if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_COLOR1))
      EMIT_ATTR(_TNL_ATTRIB_COLOR1, EMIT_3UB_3F_RGB);
   else
      EMIT_PAD(3);
#endif

   lmesa->vtx_tex = false;
   lmesa->vtx_ptex = false;
   if (t) {
      lmesa->vtx_tex = true;
      if (!(index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_TEX0))) {
         EMIT_PAD(3 * sizeof(GLfloat));
      } else if (VB->AttribPtr[_TNL_ATTRIB_TEX0]->size == 4) {
         EMIT_ATTR(_TNL_ATTRIB_TEX0, EMIT_3F_XYW);
         lmesa->vtx_ptex = true;
      } else {
         EMIT_ATTR(_TNL_ATTRIB_TEX0, EMIT_2F);
         if (lmesa->tex2)
            EMIT_PAD(sizeof(GLfloat));
      }
   }
   /* Texture 2 at s2, t2 (the q of texture 1 applies) */
   if (lmesa->tex2) {
      if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_TEX1))
         EMIT_ATTR(_TNL_ATTRIB_TEX1, EMIT_2F);
      else
         EMIT_PAD(2 * sizeof(GLfloat));
   }

   lmesa->vertex_size = _tnl_install_attrs(ctx, lmesa->vertex_attrs,
                                           lmesa->vertex_attr_count,
                                           lmesa->ViewportMatrix.m, 0) / 4;
   lmesa->verts = (GLubyte *) tnl->clipspace.vertex_buf;

   lmesa->fvf = LYNX3D_FVF_DIFFUSE | (spec ? LYNX3D_FVF_SPECULAR : 0);
   if (t)
      lmesa->fvf |= LYNX3D_FVF_TEX1;
   if (lmesa->tex2)
      lmesa->fvf |= LYNX3D_FVF_TEX2;
   lmesa->go_base = LYNX3D_GO_ALL | (lmesa->tex2 ? LYNX3D_GO_TWO_TEX : 0);
   lmesa->hw_vsize = lynx3d_fvf_dwords(lmesa->fvf);
   if (lmesa->tex2) {
      lmesa->tri_params = lmesa->vtx_ptex ? (void *) lynx3d_tp_ptex : (void *) lynx3d_tp_tex2;
      lmesa->emit_attr = lmesa->vtx_ptex ?
                         (spec ? (void *) lynx3d_attr_cspt2 : (void *) lynx3d_attr_cpt2) :
                         (spec ? (void *) lynx3d_attr_cst2 : (void *) lynx3d_attr_ct2);
   } else if (!t) {
      lmesa->tri_params = (void *) lynx3d_tp_none;
      lmesa->emit_attr = spec ? (void *) lynx3d_attr_cs : (void *) lynx3d_attr_c;
   } else if (lmesa->vtx_ptex) {
      lmesa->tri_params = (void *) lynx3d_tp_ptex;
      lmesa->emit_attr = spec ? (void *) lynx3d_attr_cspt : (void *) lynx3d_attr_cpt;
   } else {
      lmesa->tri_params = (void *) lynx3d_tp_tex;
      lmesa->emit_attr = spec ? (void *) lynx3d_attr_cst : (void *) lynx3d_attr_ct;
   }
   lmesa->flat = ctx->Light.ShadeModel == GL_FLAT;
   lmesa->hwset_gen = 0;
}

static void
lynx3dRenderStart(struct gl_context *ctx)
{
   lynx3dSetVertexFormat(ctx);
}

static void
lynx3dRenderFinish(struct gl_context *ctx)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);

   if (lmesa->RenderIndex & LYNX3D_FALLBACK_BIT)
      _swrast_flush(ctx);
}

/**********************************************************************/
/*           Transition to/from hardware rasterization.               */
/**********************************************************************/

static const char * const fallbackStrings[] = {
   "Texture",
   "Draw buffer",
   "glRenderMode(selection or feedback)",
   "Blend equation",
   "Logic op",
   "Partial colour mask",
   "Texture environment",
   "no_rast",
};

static const char *
getFallbackString(GLuint bit)
{
   int i = 0;

   while (bit > 1) {
      i++;
      bit >>= 1;
   }
   return fallbackStrings[i];
}

/* swrast rasterizes the whole run: the batch is submitted first */
static void
lynx3dSwRenderStart(struct gl_context *ctx)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);

   lynx3dFlushCmdBuf(lmesa);
   lmesa->sw_render_start(ctx);
}

void
lynx3dFallback(struct gl_context *ctx, GLuint bit, GLboolean mode)
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);
   const GLuint oldfallback = lmesa->Fallback;

   if (mode) {
      lmesa->Fallback |= bit;
      if (oldfallback == 0) {
         _swsetup_Wakeup(ctx);
         lmesa->sw_render_start = tnl->Driver.Render.Start;
         tnl->Driver.Render.Start = lynx3dSwRenderStart;
         lmesa->RenderIndex = ~0;
         if (LYNX3D_DEBUG & DEBUG_FALLBACKS)
            fprintf(stderr, "lynx3d: begin fallback 0x%x %s\n", bit,
                    getFallbackString(bit));
      }
   } else {
      lmesa->Fallback &= ~bit;
      if (oldfallback == bit) {
         _swrast_flush(ctx);
         tnl->Driver.Render.Start = lynx3dRenderStart;
         tnl->Driver.Render.PrimitiveNotify = lynx3dRenderPrimitive;
         tnl->Driver.Render.Finish = lynx3dRenderFinish;

         tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
         tnl->Driver.Render.CopyPV = _tnl_copy_pv;
         tnl->Driver.Render.Interp = _tnl_interp;

         _tnl_invalidate_vertex_state(ctx, ~0);
         _tnl_invalidate_vertices(ctx, ~0);
         lmesa->vertex_size = 0;
         lmesa->NewGLState |= _NEW_POLYGON | _NEW_LINE | _NEW_POINT;
         if (LYNX3D_DEBUG & DEBUG_FALLBACKS)
            fprintf(stderr, "lynx3d: end fallback 0x%x %s\n", bit,
                    getFallbackString(bit));
      }
   }
}

static void
lynx3dResetLineStipple(struct gl_context *ctx)
{
   _swrast_ResetLineStipple(ctx);
}

void
lynx3dInitTriFuncs(struct gl_context *ctx)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   static int firsttime = 1;

   if (firsttime) {
      init_rast_tab();
      firsttime = 0;
   }

   lmesa->RenderIndex = ~0;

   tnl->Driver.Render.Start = lynx3dRenderStart;
   tnl->Driver.Render.Finish = lynx3dRenderFinish;
   tnl->Driver.Render.PrimitiveNotify = lynx3dRenderPrimitive;
   tnl->Driver.Render.ResetLineStipple = lynx3dResetLineStipple;

   tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
   tnl->Driver.Render.CopyPV = _tnl_copy_pv;
   tnl->Driver.Render.Interp = _tnl_interp;

   _tnl_init_vertices(ctx, ctx->Const.MaxArrayLockSize + 12,
                      LYNX3D_MAX_VERTEX_DWORDS * sizeof(GLfloat));

   lmesa->verts = (GLubyte *) tnl->clipspace.vertex_buf;
}
