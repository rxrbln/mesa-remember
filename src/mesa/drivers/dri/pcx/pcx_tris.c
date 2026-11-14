/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pcx_tris.c
 * tnl primitives into the scene: triangles, planar quads and polygons as
 * one object, lines and points as quads, the t_dd templates for two-sided
 * lighting, polygon offset and unfilled polygons, swrast fallbacks.
 */

#include <math.h>

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/colormac.h"
#include "main/macros.h"
#include "main/state.h"
#include "util/os_time.h"
#include "util/u_endian.h"

#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"
#include "tnl/t_vertex.h"

#include "pcx_context.h"
#include "pcx_ioctl.h"
#include "pcx_state.h"
#include "pcx_tris.h"

static void pcxRasterPrimitive(struct gl_context *ctx, GLenum prim);
static void pcxRenderPrimitive(struct gl_context *ctx, GLenum prim);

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

/* Volume pass triangle into the capture (x, y, D) */
static void
vcapture(struct pcx_context *pmesa, const struct pcx_vert *a, const struct pcx_vert *b,
         const struct pcx_vert *c)
{
   const struct pcx_vert *v[3] = { a, b, c };
   const float ws = pmesa->st.wscale;
   unsigned i;
   float *t;

   if (pmesa->nvtris == pmesa->vtris_cap) {
      const uint32_t cap = pmesa->vtris_cap ? 2 * pmesa->vtris_cap : 256;
      float *n = realloc(pmesa->vtris, (size_t) cap * 9 * sizeof(float));

      if (!n)
         return;
      pmesa->vtris = n;
      pmesa->vtris_cap = cap;
   }
   t = pmesa->vtris + 9 * pmesa->nvtris++;
   for (i = 0; i < 3; i++) {
      t[3 * i] = v[i]->x;
      t[3 * i + 1] = v[i]->y;
      t[3 * i + 2] = ws != 0.0f ? v[i]->rhw * ws + v[i]->z : v[i]->z;
   }
}

/* The volumes of the capture in the open scene, packed at their first use */
static bool
vset_ready(struct pcx_context *pmesa)
{
   uint16_t *set = pmesa->vlight ? &pmesa->vset_light : &pmesa->vset_shadow;

   pmesa->vlit = true;
   if (!*set && pmesa->nvtris) {
      struct pcx_scene *s = &pmesa->scene;

      *set = pcx_scene_new_vset(s, pmesa->vlight);
      if (*set && !pcx_volumes_build(s, pmesa->vtris, pmesa->nvtris, *set, &pmesa->vstats)) {
         *set = 0;
         if (pcxSceneFull(pmesa)) {
            *set = pcx_scene_new_vset(s, pmesa->vlight);
            if (*set && !pcx_volumes_build(s, pmesa->vtris, pmesa->nvtris, *set,
                                           &pmesa->vstats))
               *set = 0;
         }
      }
   }
   pmesa->st.vset = *set;
   /* inside no volume: nothing to draw */
   return *set || !pmesa->vlight;
}

/*
 * A depth tested draw with another depth mapping than the scene's: the
 * first one sets the mapping and the background depth (the depth clear
 * value), a later change starts a depth layer (the depths do not compare)
 */
void
pcx_scene_depth_start(struct pcx_context *pmesa)
{
   const int old = pmesa->scene_polarity;

   pmesa->scene_polarity = pmesa->polarity;
   if (old) {
      pcxSceneLayer(pmesa, 0.0f, false);
   } else {
      uint32_t i;

      if (!pmesa->scene.layers && pmesa->scene.bg_depth != pcx_clear_d(pmesa)) {
         pcxSceneQuiesce(pmesa);
         pcx_scene_set_bg_depth(&pmesa->scene, pcx_clear_d(pmesa));
      }
      for (i = 0; i < pmesa->nzclears && pmesa->scene_polarity; i++)
         pcxSceneZClear(pmesa, &pmesa->zclears[i], pmesa->polarity);
   }
}

/* The open scene, its texture reference, depth mapping and filter */
static inline bool
pcx_ready(struct pcx_context *pmesa)
{
   struct pcx_tex_variant *v = pmesa->texvar;

   if (unlikely(!pmesa->scene_open) && !pcxSceneOpen(pmesa))
      return false;
   if (unlikely(pmesa->vmode == PCX_VMODE_LIT)) {
      if (!vset_ready(pmesa))
         return false;
   } else {
      pmesa->st.vset = 0;
   }
   if (v && unlikely(v->scene_gen != pmesa->scene_gen)) {
      pcxSceneRefBo(pmesa, v->bo);
      v->scene_gen = pmesa->scene_gen;
      if (pmesa->scene_filter < 0)
         pmesa->scene_filter = pmesa->tex_filter;
   }
   if (pmesa->st.depth == PCX_DEPTH_TEST && pmesa->scene_polarity != pmesa->polarity)
      pcx_scene_depth_start(pmesa);
   pmesa->scene_fogged |= pmesa->fog_on;
   return true;
}

/*
 * Lit pass folding (PCX2_002, stencil shadow / light volumes): the
 * ambient pass's opaque objects are recorded by their screen vertices; a
 * lit pass object (additive, stencil EQUAL / NOTEQUAL 0) over the same
 * vertices becomes an opaque shadow flagged object at the same depth with
 * the ambient colours as base and its own as the colour added outside the
 * shadow, the later object winning the depth tie: ambient + light, exact,
 * where the additive approximation would darken.  One light per object.
 */
static uint64_t
fold_key(const struct pcx_vert **v, unsigned n)
{
   uint64_t h = 1469598103934665603ull ^ n;
   unsigned i;

   for (i = 0; i < n; i++) {
      h = (h ^ pcx_fui(v[i]->x)) * 1099511628211ull;
      h = (h ^ pcx_fui(v[i]->y)) * 1099511628211ull;
      h = (h ^ pcx_fui(v[i]->z)) * 1099511628211ull;
   }
   return h;
}

static bool
fold_scene(struct pcx_context *pmesa)
{
   if (pmesa->fold_gen != pmesa->scene_gen) {
      if (pmesa->fold_ht)
         _mesa_hash_table_u64_clear(pmesa->fold_ht);
      pmesa->nfold = pmesa->nfold_v = 0;
      pmesa->fold_gen = pmesa->scene_gen;
   }
   if (!pmesa->fold_ht)
      pmesa->fold_ht = _mesa_hash_table_u64_create(NULL);
   return pmesa->fold_ht != NULL;
}

static void
fold_record(struct pcx_context *pmesa, const struct pcx_vert **v, unsigned n,
            const struct pcx_vert *pv)
{
   struct pcx_fold_rec *r;
   unsigned i;

   if (!fold_scene(pmesa))
      return;
   if (pmesa->nfold == pmesa->fold_cap) {
      const uint32_t cap = pmesa->fold_cap ? 2 * pmesa->fold_cap : 256;
      struct pcx_fold_rec *nr = realloc(pmesa->fold_recs, cap * sizeof(*nr));

      if (!nr)
         return;
      pmesa->fold_recs = nr;
      pmesa->fold_cap = cap;
   }
   if (pmesa->nfold_v + n > pmesa->fold_v_cap) {
      uint32_t cap = pmesa->fold_v_cap ? 2 * pmesa->fold_v_cap : 1024;
      float *np;
      uint32_t *nc;

      while (cap < pmesa->nfold_v + n)
         cap *= 2;
      np = realloc(pmesa->fold_pos, (size_t) cap * 3 * sizeof(*np));
      if (!np)
         return;
      pmesa->fold_pos = np;
      nc = realloc(pmesa->fold_col, (size_t) cap * sizeof(*nc));
      if (!nc)
         return;
      pmesa->fold_col = nc;
      pmesa->fold_v_cap = cap;
   }
   r = &pmesa->fold_recs[pmesa->nfold];
   r->pos0 = pmesa->nfold_v;
   r->n = n;
   r->pv_color = pv->color;
   r->depth_bias = pmesa->st.depth_bias;
   r->layer = pmesa->scene.layers;
   r->anchored = false;
   r->tex = pmesa->st.kind >= PCX_K_TEX && !pmesa->st.const_uv ? pmesa->tex : NULL;
   r->texword = r->tex ? pmesa->st.texword : 0;
   r->kind = pmesa->st.kind;
   r->folded = false;
   for (i = 0; i < n; i++) {
      float *p = pmesa->fold_pos + 3 * (size_t) (r->pos0 + i);

      p[0] = v[i]->x;
      p[1] = v[i]->y;
      p[2] = v[i]->z;
      pmesa->fold_col[r->pos0 + i] = r->kind == PCX_K_SMOOTH || r->kind == PCX_K_TEX_SMOOTH ?
                                     v[i]->color : pv->color;
   }
   pmesa->nfold_v += n;
   _mesa_hash_table_u64_insert(pmesa->fold_ht, fold_key(v, n),
                               (void *) (uintptr_t) ++pmesa->nfold);
}

static bool
fold_lit(struct pcx_context *pmesa, const struct pcx_vert **v, unsigned n,
         const struct pcx_vert *pv)
{
   const struct pcx_state *lst = &pmesa->st;
   const struct pcx_tex_obj *tex = lst->kind >= PCX_K_TEX && !lst->const_uv ? pmesa->tex : NULL;
   struct pcx_vert stackc[8], *c = stackc;
   const struct pcx_vert *stackp[8], **p = stackp;
   struct pcx_fold_rec *r;
   struct pcx_state st;
   uintptr_t idx;
   unsigned i;
   bool ok;

   if (!pmesa->st.vset || !fold_scene(pmesa))
      return false;
   idx = (uintptr_t) _mesa_hash_table_u64_search(pmesa->fold_ht, fold_key(v, n));
   if (!idx || idx > pmesa->nfold)
      goto miss;
   r = &pmesa->fold_recs[idx - 1];
   if (r->folded || r->n != n || r->tex != tex)
      goto miss;
   for (i = 0; i < n; i++) {
      const float *q = pmesa->fold_pos + 3 * (size_t) (r->pos0 + i);

      if (q[0] != v[i]->x || q[1] != v[i]->y || q[2] != v[i]->z)
         goto miss;
   }
   if (n > ARRAY_SIZE(stackc)) {
      c = malloc(n * (sizeof(*c) + sizeof(*p)));
      if (!c)
         return false;
      p = (const struct pcx_vert **) (c + n);
   }
   /* the ambient colours as the base, in the specular RGB */
   for (i = 0; i < n; i++) {
      c[i] = *v[i];
      c[i].spec = (c[i].spec & 0xff000000u) | (pmesa->fold_col[r->pos0 + i] & 0xffffffu);
      /* (SRC_ALPHA, ONE): the light scaled by its alpha */
      if (pmesa->fold_alpha) {
         const uint32_t a = c[i].color >> 24, x = c[i].color;

         c[i].color = 0xff000000u | (((x >> 16 & 0xff) * a + 127) / 255) << 16 |
                      (((x >> 8 & 0xff) * a + 127) / 255) << 8 | ((x & 0xff) * a + 127) / 255;
      }
      p[i] = &c[i];
   }
   /* opaque: the white texel of the translucent untextured kinds goes */
   st = *lst;
   {
      const bool smooth = lst->kind == PCX_K_SMOOTH || lst->kind == PCX_K_TEX_SMOOTH ||
                          r->kind == PCX_K_SMOOTH || r->kind == PCX_K_TEX_SMOOTH;

      /* the ambient's texture variant: the lit pass's may carry the additive rewrite */
      st.kind = tex ? (smooth ? PCX_K_TEX_SMOOTH : PCX_K_TEX) :
                smooth ? PCX_K_SMOOTH : PCX_K_FLAT;
      st.const_uv = false;
      st.texword = r->texword;
      st.ctrl &= ~(PCX_TSP_BLEND_ONE_SRC | PCX_TSP_BLEND_ONE_DST);
   }
   st.pass = PCX_PASS_OPAQUE;
   st.ctrl &= ~PCX_TSP_TRANS;
   st.alpha = PCX_ALPHA_CONST;
   st.gtrans = 0;
   st.sortable = false;
   st.tie_first = false;
   st.fold = true;
   {
      const struct pcx_vert *fpv = &c[n - 1];

      for (i = 0; i < n; i++)
         if (pv == v[i])
            fpv = &c[i];
      ok = n == 3 && !pv ? pcx_tri(&pmesa->scene, &st, p[0], p[1], p[2]) :
           pcx_poly(&pmesa->scene, &st, p, n, fpv);
   }
   if (c != stackc)
      free(c);
   /* full: a new scene holds no ambient object to fold into */
   if (!ok) {
      pcxSceneFull(pmesa);
      return false;
   }
   r->folded = ok;
   pmesa->perf.folds += ok;
   return ok;

miss:
   pmesa->perf.fold_misses++;
   return false;
}

/* A recorded opaque object with these screen vertices and depth plane, unused */
static bool
anchor_lookup(struct pcx_context *pmesa, const struct pcx_vert **v, unsigned n)
{
   struct pcx_fold_rec *r;
   uintptr_t idx;
   unsigned i;

   pmesa->anchor_seen = true;
   if (!fold_scene(pmesa))
      return false;
   idx = (uintptr_t) _mesa_hash_table_u64_search(pmesa->fold_ht, fold_key(v, n));
   if (!idx || idx > pmesa->nfold)
      goto miss;
   r = &pmesa->fold_recs[idx - 1];
   if (r->anchored || r->n != n || r->depth_bias != pmesa->st.depth_bias ||
       r->layer != pmesa->scene.layers)
      goto miss;
   for (i = 0; i < n; i++) {
      const float *q = pmesa->fold_pos + 3 * (size_t) (r->pos0 + i);

      if (q[0] != v[i]->x || q[1] != v[i]->y || q[2] != v[i]->z)
         goto miss;
   }
   r->anchored = true;
   pmesa->anchor_hit = true;
   pmesa->perf.anchors++;
   return true;
miss:
   pmesa->perf.anchor_misses++;
   return false;
}

static void
pcx_emit_tri(struct pcx_context *pmesa, pcxVertex *v0, pcxVertex *v1,
             pcxVertex *v2)
{
   if (unlikely(pmesa->vmode == PCX_VMODE_CAPTURE || pmesa->vmode == PCX_VMODE_IGNORE)) {
      if (pmesa->vmode == PCX_VMODE_CAPTURE)
         vcapture(pmesa, &v0->v, &v1->v, &v2->v);
      return;
   }
   if (pmesa->skip || !pcx_ready(pmesa))
      return;
   if (unlikely(pmesa->fold_mode || pmesa->anchor_mode)) {
      const struct pcx_vert *v[3] = { &v0->v, &v1->v, &v2->v };

      if (pmesa->fold_mode == PCX_FOLD_RECORD || pmesa->anchor_mode == PCX_ANCHOR_RECORD)
         fold_record(pmesa, v, 3, v[2]);
      else if (pmesa->fold_mode == PCX_FOLD_LIT && fold_lit(pmesa, v, 3, NULL))
         return;
      if (pmesa->anchor_mode == PCX_ANCHOR_LOOKUP)
         pmesa->scene.next_anchored = anchor_lookup(pmesa, v, 3);
   }
   if (!pcx_tri(&pmesa->scene, &pmesa->st, &v0->v, &v1->v, &v2->v) &&
       pcxSceneFull(pmesa) && pcx_ready(pmesa))
      pcx_tri(&pmesa->scene, &pmesa->st, &v0->v, &v1->v, &v2->v);
   pmesa->scene.next_anchored = false;
}

static void
pcx_emit_poly(struct pcx_context *pmesa, const struct pcx_vert **v, unsigned n,
              const struct pcx_vert *pv)
{
   if (unlikely(pmesa->vmode == PCX_VMODE_CAPTURE || pmesa->vmode == PCX_VMODE_IGNORE)) {
      unsigned i;

      /* volume faces; lines and points (quads too) have no volume */
      for (i = 2; pmesa->vmode == PCX_VMODE_CAPTURE && i < n &&
                  pmesa->reduced_primitive == GL_TRIANGLES; i++)
         vcapture(pmesa, v[0], v[i - 1], v[i]);
      return;
   }
   if (pmesa->skip || !pcx_ready(pmesa))
      return;
   if (unlikely(pmesa->fold_mode || pmesa->anchor_mode)) {
      if (pmesa->fold_mode == PCX_FOLD_RECORD || pmesa->anchor_mode == PCX_ANCHOR_RECORD)
         fold_record(pmesa, v, n, pv);
      else if (pmesa->fold_mode == PCX_FOLD_LIT && fold_lit(pmesa, v, n, pv))
         return;
      if (pmesa->anchor_mode == PCX_ANCHOR_LOOKUP)
         pmesa->scene.next_anchored = anchor_lookup(pmesa, v, n);
   }
   if (!pcx_poly(&pmesa->scene, &pmesa->st, v, n, pv) &&
       pcxSceneFull(pmesa) && pcx_ready(pmesa))
      pcx_poly(&pmesa->scene, &pmesa->st, v, n, pv);
   pmesa->scene.next_anchored = false;
}

/* v3 on the plane of v0..v2 for an attribute, 1/256 of its range */
static inline bool
on_plane(float l0, float l1, float l2, float a0, float a1, float a2, float a3)
{
   const float lo = pcx_minf(pcx_minf(a0, a1), pcx_minf(a2, a3));
   const float hi = pcx_maxf(pcx_maxf(a0, a1), pcx_maxf(a2, a3));

   return fabsf(l0 * a0 + l1 * a1 + l2 * a2 - a3) <= (hi - lo) * (1.0f / 256.0f) +
                                                    fabsf(a3) * 1e-5f + 1e-12f;
}

/* A quad the depth plane and the TSP forms of its first three vertices describe */
static bool
quad_planar(const struct pcx_context *pmesa, const struct pcx_vert *v0,
            const struct pcx_vert *v1, const struct pcx_vert *v2,
            const struct pcx_vert *v3)
{
   const struct pcx_state *st = &pmesa->st;
   const float ex = v1->x - v0->x, ey = v1->y - v0->y;
   const float fx = v2->x - v0->x, fy = v2->y - v0->y;
   const float gx = v3->x - v0->x, gy = v3->y - v0->y;
   const float det = ex * fy - ey * fx;
   float l1, l2, l0;

   if (fabsf(det) < 1.0f)
      return false;
   l1 = (gx * fy - gy * fx) / det;
   l2 = (ex * gy - ey * gx) / det;
   l0 = 1.0f - l1 - l2;
   if (st->kind == PCX_K_SMOOTH || st->kind == PCX_K_TEX_SMOOTH)
      if (v0->color != v1->color || v0->color != v2->color || v0->color != v3->color ||
          ((st->hl_pass || st->add_spec) && (v0->spec != v1->spec ||
                                             v0->spec != v2->spec || v0->spec != v3->spec)))
         return false;
   if (st->fog_pass && ((v0->spec ^ v1->spec) | (v0->spec ^ v2->spec) |
                        (v0->spec ^ v3->spec)) >> 24)
      return false;
   if (st->depth == PCX_DEPTH_TEST && st->wscale == 0.0f &&
       !on_plane(l0, l1, l2, v0->z, v1->z, v2->z, v3->z))
      return false;
   if ((st->wscale != 0.0f || st->kind >= PCX_K_TEX) &&
       !on_plane(l0, l1, l2, v0->rhw, v1->rhw, v2->rhw, v3->rhw))
      return false;
   if (st->kind >= PCX_K_TEX && !st->const_uv &&
       (!on_plane(l0, l1, l2, v0->s * v0->rhw, v1->s * v1->rhw, v2->s * v2->rhw, v3->s * v3->rhw) ||
        !on_plane(l0, l1, l2, v0->t * v0->rhw, v1->t * v1->rhw, v2->t * v2->rhw, v3->t * v3->rhw) ||
        (st->proj && !on_plane(l0, l1, l2, v0->q * v0->rhw, v1->q * v1->rhw,
                               v2->q * v2->rhw, v3->q * v3->rhw))))
      return false;
   return true;
}

/* v3 on the depth plane of v0..v2 (positions and depth only) */
static bool
quad_zplanar(const struct pcx_context *pmesa, const struct pcx_vert *v0,
             const struct pcx_vert *v1, const struct pcx_vert *v2,
             const struct pcx_vert *v3)
{
   const float ex = v1->x - v0->x, ey = v1->y - v0->y;
   const float fx = v2->x - v0->x, fy = v2->y - v0->y;
   const float gx = v3->x - v0->x, gy = v3->y - v0->y;
   const float det = ex * fy - ey * fx;
   float l1, l2;

   if (pmesa->st.depth != PCX_DEPTH_TEST || fabsf(det) < 1.0f)
      return false;
   l1 = (gx * fy - gy * fx) / det;
   l2 = (ex * gy - ey * gx) / det;
   if (pmesa->st.wscale != 0.0f)
      return on_plane(1.0f - l1 - l2, l1, l2, v0->rhw, v1->rhw, v2->rhw, v3->rhw);
   return on_plane(1.0f - l1 - l2, l1, l2, v0->z, v1->z, v2->z, v3->z);
}

/* GL_QUADS: flat colour of v3; one object where planar (PackISPPolygon) */
static void
pcx_quad(struct pcx_context *pmesa, pcxVertex *v0, pcxVertex *v1,
         pcxVertex *v2, pcxVertex *v3)
{
   const struct pcx_vert *p[4] = { &v0->v, &v1->v, &v2->v, &v3->v };

   if (pmesa->polygons && quad_planar(pmesa, &v0->v, &v1->v, &v2->v, &v3->v)) {
      pcx_emit_poly(pmesa, p, 4, &v3->v);
      return;
   }
   /* a quad planar in depth: its two triangles on the quad's depth plane */
   if (quad_zplanar(pmesa, &v0->v, &v1->v, &v2->v, &v3->v) && pcx_ready(pmesa))
      pcx_scene_zplane(&pmesa->scene, &pmesa->st, p, 4);
   pcx_emit_tri(pmesa, v0, v1, v3);
   pcx_emit_tri(pmesa, v1, v2, v3);
   pcx_scene_zplane_clear(&pmesa->scene);
}

/* Line and point quads: face culling applies to polygons only */
static inline void
pcx_emit_quad_nocull(struct pcx_context *pmesa, const struct pcx_vert **p,
                     const struct pcx_vert *pv)
{
   const uint8_t cull = pmesa->st.cull;

   pmesa->st.cull = 0;
   pcx_emit_poly(pmesa, p, 4, pv);
   pmesa->st.cull = cull;
}

/* Non-antialiased wide lines: offsets across the minor axis, flat colour of v1 */
static void
pcx_line(struct pcx_context *pmesa, pcxVertex *v0, pcxVertex *v1)
{
   const float hw = pmesa->line_width * 0.5f;
   struct pcx_vert q[4];
   const struct pcx_vert *p[4] = { &q[0], &q[1], &q[2], &q[3] };
   float dx = 0.0f, dy = 0.0f;

   if (fabsf(v1->v.x - v0->v.x) >= fabsf(v1->v.y - v0->v.y))
      dy = hw;
   else
      dx = hw;
   q[0] = v0->v;
   q[1] = v1->v;
   q[2] = v1->v;
   q[3] = v0->v;
   q[0].x -= dx;
   q[0].y -= dy;
   q[1].x -= dx;
   q[1].y -= dy;
   q[2].x += dx;
   q[2].y += dy;
   q[3].x += dx;
   q[3].y += dy;
   pcx_emit_quad_nocull(pmesa, p, &v1->v);
}

static void
pcx_point(struct pcx_context *pmesa, pcxVertex *v0)
{
   const float h = pmesa->point_size * 0.5f;
   struct pcx_vert q[4];
   const struct pcx_vert *p[4] = { &q[0], &q[1], &q[2], &q[3] };
   unsigned i;

   for (i = 0; i < 4; i++) {
      q[i] = v0->v;
      q[i].x += (i == 1 || i == 2) ? h : -h;
      q[i].y += (i >= 2) ? h : -h;
   }
   pcx_emit_quad_nocull(pmesa, p, &v0->v);
}

/***********************************************************************
 *          Macros for t_dd_tritmp.h to draw basic primitives          *
 ***********************************************************************/

#define TRI(a, b, c)		pcx_emit_tri(pmesa, a, b, c)
#define QUAD(a, b, c, d)	pcx_quad(pmesa, a, b, c, d)
#define LINE(v0, v1)		pcx_line(pmesa, v0, v1)
#define POINT(v0)		pcx_point(pmesa, v0)

#define PCX_OFFSET_BIT		0x01
#define PCX_TWOSIDE_BIT		0x02
#define PCX_UNFILLED_BIT	0x04
#define PCX_FALLBACK_BIT	0x08
#define PCX_MAX_TRIFUNC		0x08

static struct {
   tnl_points_func	points;
   tnl_line_func	line;
   tnl_triangle_func	triangle;
   tnl_quad_func	quad;
} rast_tab[PCX_MAX_TRIFUNC];

#define DO_FALLBACK  0
#define DO_OFFSET    (IND & PCX_OFFSET_BIT)
#define DO_UNFILLED  (IND & PCX_UNFILLED_BIT)
#define DO_TWOSIDE   (IND & PCX_TWOSIDE_BIT)
#define DO_FLAT      0
#define DO_TRI       1
#define DO_QUAD      1
#define DO_LINE      1
#define DO_POINTS    1
#define DO_FULL_QUAD 1

#define HAVE_SPEC         1
#define HAVE_BACK_COLORS  0
#define HAVE_HW_FLATSHADE 1
#define VERTEX            pcxVertex
#define TAB               rast_tab

/* vertex z is the depth value D: offsets in D units, reversed for D = s (1 - z) */
#define DEPTH_SCALE   (PCX_DEPTH_SCALE)
#define REVERSE_DEPTH (pmesa->depth_reverse)
#define UNFILLED_TRI unfilled_tri
#define UNFILLED_QUAD unfilled_quad
#define VERT_X(_v) _v->v.x
#define VERT_Y(_v) _v->v.y
#define VERT_Z(_v) _v->v.z
/* the template's facing sense with y down coordinates (verified by the twoside scene) */
#define AREA_IS_CCW(a) ((a) > 0)
#define GET_VERTEX(e) ((pcxVertex *) (pmesa->verts + ((e) * pmesa->vertex_size * sizeof(int))))

#define VERT_SET_RGBA(v, c)					\
do {								\
   GLubyte _r, _g, _b, _a;					\
   UNCLAMPED_FLOAT_TO_UBYTE(_r, (c)[0]);			\
   UNCLAMPED_FLOAT_TO_UBYTE(_g, (c)[1]);			\
   UNCLAMPED_FLOAT_TO_UBYTE(_b, (c)[2]);			\
   UNCLAMPED_FLOAT_TO_UBYTE(_a, (c)[3]);			\
   (v)->ui[PCX_V_COLOR] = ((uint32_t) _a << 24) | ((uint32_t) _r << 16) | \
                          ((uint32_t) _g << 8) | _b;		\
} while (0)
#define VERT_COPY_RGBA(v0, v1) (v0)->ui[PCX_V_COLOR] = (v1)->ui[PCX_V_COLOR]
#define VERT_SAVE_RGBA(idx)    color[idx] = v[idx]->ui[PCX_V_COLOR]
#define VERT_RESTORE_RGBA(idx) v[idx]->ui[PCX_V_COLOR] = color[idx]

/* the back secondary colour keeps the fog factor in the alpha byte */
#define VERT_SET_SPEC(v, c)					\
do {								\
   GLubyte _r, _g, _b;						\
   UNCLAMPED_FLOAT_TO_UBYTE(_r, (c)[0]);			\
   UNCLAMPED_FLOAT_TO_UBYTE(_g, (c)[1]);			\
   UNCLAMPED_FLOAT_TO_UBYTE(_b, (c)[2]);			\
   (v)->ui[PCX_V_SPEC] = ((v)->ui[PCX_V_SPEC] & 0xff000000) |	\
                         ((uint32_t) _r << 16) | ((uint32_t) _g << 8) | _b; \
} while (0)
#define VERT_COPY_SPEC(v0, v1) (v0)->ui[PCX_V_SPEC] = (v1)->ui[PCX_V_SPEC]
#define VERT_SAVE_SPEC(idx)    spec[idx] = v[idx]->ui[PCX_V_SPEC]
#define VERT_RESTORE_SPEC(idx) v[idx]->ui[PCX_V_SPEC] = spec[idx]

#define LOCAL_VARS(n)						\
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);		\
   GLuint color[n] = { 0 }, spec[n] = { 0 };			\
   (void) color; (void) spec;

#define RASTERIZE(x) if (pmesa->reduced_primitive != reduced_prim[x]) \
                        pcxRasterPrimitive(ctx, reduced_prim[x])
#define RENDER_PRIMITIVE pmesa->render_primitive
#define TAG(x) x
#define IND 0
#include "tnl_dd/t_dd_unfilled.h"
#undef IND

#define IND (0)
#define TAG(x) x
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PCX_OFFSET_BIT)
#define TAG(x) x##_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PCX_TWOSIDE_BIT)
#define TAG(x) x##_twoside
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PCX_TWOSIDE_BIT|PCX_OFFSET_BIT)
#define TAG(x) x##_twoside_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PCX_UNFILLED_BIT)
#define TAG(x) x##_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PCX_OFFSET_BIT|PCX_UNFILLED_BIT)
#define TAG(x) x##_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PCX_TWOSIDE_BIT|PCX_UNFILLED_BIT)
#define TAG(x) x##_twoside_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (PCX_TWOSIDE_BIT|PCX_OFFSET_BIT|PCX_UNFILLED_BIT)
#define TAG(x) x##_twoside_offset_unfilled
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
}

/***********************************************************************
 *                     Unclipped primitive runs                        *
 ***********************************************************************/

#define VERT(i) ((pcxVertex *) (vertptr + (size_t) (elt ? elt[i] : (i)) * vertsize))

#define RENDER_LOCALS							\
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);			\
   const GLubyte *vertptr = pmesa->verts;				\
   const size_t vertsize = pmesa->vertex_size * sizeof(GLuint);	\
   (void) pmesa; (void) vertptr; (void) vertsize

static void
pcx_render_points(struct gl_context *ctx, GLuint start, GLuint count,
                  const GLuint *elt)
{
   RENDER_LOCALS;
   GLuint i;

   pcxRenderPrimitive(ctx, GL_POINTS);
   for (i = start; i < count; i++)
      pcx_point(pmesa, VERT(i));
}

static void
pcx_render_lines(struct gl_context *ctx, GLuint start, GLuint count,
                 const GLuint *elt)
{
   RENDER_LOCALS;
   GLuint i;

   pcxRenderPrimitive(ctx, GL_LINES);
   for (i = start + 1; i < count; i += 2)
      pcx_line(pmesa, VERT(i - 1), VERT(i));
}

static void
pcx_render_line_strip(struct gl_context *ctx, GLuint start, GLuint count,
                      const GLuint *elt)
{
   RENDER_LOCALS;
   GLuint i;

   pcxRenderPrimitive(ctx, GL_LINE_STRIP);
   for (i = start + 1; i < count; i++)
      pcx_line(pmesa, VERT(i - 1), VERT(i));
}

static void
pcx_render_line_loop(struct gl_context *ctx, GLuint start, GLuint count,
                     GLuint flags, const GLuint *elt)
{
   RENDER_LOCALS;
   GLuint i;

   pcxRenderPrimitive(ctx, GL_LINE_LOOP);
   if (start + 1 >= count)
      return;
   if (flags & PRIM_BEGIN)
      pcx_line(pmesa, VERT(start), VERT(start + 1));
   for (i = start + 2; i < count; i++)
      pcx_line(pmesa, VERT(i - 1), VERT(i));
   if (flags & PRIM_END)
      pcx_line(pmesa, VERT(count - 1), VERT(start));
}

static void
pcx_render_triangles(struct gl_context *ctx, GLuint start, GLuint count,
                     const GLuint *elt)
{
   RENDER_LOCALS;
   GLuint i;

   pcxRenderPrimitive(ctx, GL_TRIANGLES);
   for (i = start + 2; i < count; i += 3)
      pcx_emit_tri(pmesa, VERT(i - 2), VERT(i - 1), VERT(i));
}

/* the newest vertex last: it is the provoking one */
static void
pcx_render_tri_strip(struct gl_context *ctx, GLuint start, GLuint count,
                     const GLuint *elt)
{
   RENDER_LOCALS;
   GLuint j;

   pcxRenderPrimitive(ctx, GL_TRIANGLE_STRIP);
   for (j = start + 2; j < count; j++) {
      const GLuint parity = (j - start) & 1;

      pcx_emit_tri(pmesa, VERT(j - 2 + parity), VERT(j - 1 - parity), VERT(j));
   }
}

static void
pcx_render_tri_fan(struct gl_context *ctx, GLuint start, GLuint count,
                   const GLuint *elt)
{
   RENDER_LOCALS;
   GLuint j;

   pcxRenderPrimitive(ctx, GL_TRIANGLE_FAN);
   for (j = start + 2; j < count; j++)
      pcx_emit_tri(pmesa, VERT(start), VERT(j - 1), VERT(j));
}

/* GL_POLYGON: one object, flat colour of the first vertex */
static void
pcx_render_poly_verts(struct pcx_context *pmesa, const GLuint *elt, GLuint start,
                      GLuint count)
{
   const GLubyte *vertptr = pmesa->verts;
   const size_t vertsize = pmesa->vertex_size * sizeof(GLuint);
   const struct pcx_vert *stackv[16], **v = stackv;
   const unsigned n = count - start;
   unsigned i;

   if (n < 3)
      return;
   if (n > ARRAY_SIZE(stackv)) {
      v = malloc(n * sizeof(*v));
      if (!v)
         return;
   }
   for (i = 0; i < n; i++)
      v[i] = &VERT(start + i)->v;
   if (!pmesa->polygons || (pmesa->st.kind != PCX_K_FLAT && pmesa->st.kind != PCX_K_TEX &&
                            n > 3)) {
      /* the fan on the polygon's depth plane (other passes may draw one object) */
      if (pcx_ready(pmesa))
         pcx_scene_zplane(&pmesa->scene, &pmesa->st, v, n);
      for (i = start + 2; i < count; i++)
         pcx_emit_tri(pmesa, VERT(i - 1), VERT(i), VERT(start));
      pcx_scene_zplane_clear(&pmesa->scene);
   } else {
      pcx_emit_poly(pmesa, v, n, v[0]);
   }
   if (v != stackv)
      free(v);
}

static void
pcx_render_poly(struct gl_context *ctx, GLuint start, GLuint count,
                const GLuint *elt)
{
   pcxRenderPrimitive(ctx, GL_POLYGON);
   pcx_render_poly_verts(PCX_CONTEXT(ctx), elt, start, count);
}

static void
pcx_render_quads(struct gl_context *ctx, GLuint start, GLuint count,
                 const GLuint *elt)
{
   RENDER_LOCALS;
   GLuint j;

   pcxRenderPrimitive(ctx, GL_QUADS);
   for (j = start + 3; j < count; j += 4)
      pcx_quad(pmesa, VERT(j - 3), VERT(j - 2), VERT(j - 1), VERT(j));
}

static void
pcx_render_quad_strip(struct gl_context *ctx, GLuint start, GLuint count,
                      const GLuint *elt)
{
   RENDER_LOCALS;
   GLuint j;

   pcxRenderPrimitive(ctx, GL_QUAD_STRIP);
   for (j = start + 3; j < count; j += 2)
      pcx_quad(pmesa, VERT(j - 1), VERT(j - 3), VERT(j - 2), VERT(j));
}

static void
pcx_render_noop(struct gl_context *ctx, GLuint start, GLuint count,
                GLuint flags)
{
}

#define RENDER_TABLE(TAG, ELTS)						\
static void TAG##_points(struct gl_context *ctx, GLuint s, GLuint c, GLuint f)	\
{ pcx_render_points(ctx, s, c, ELTS); }				\
static void TAG##_lines(struct gl_context *ctx, GLuint s, GLuint c, GLuint f)	\
{ pcx_render_lines(ctx, s, c, ELTS); }				\
static void TAG##_line_loop(struct gl_context *ctx, GLuint s, GLuint c, GLuint f) \
{ pcx_render_line_loop(ctx, s, c, f, ELTS); }			\
static void TAG##_line_strip(struct gl_context *ctx, GLuint s, GLuint c, GLuint f) \
{ pcx_render_line_strip(ctx, s, c, ELTS); }				\
static void TAG##_triangles(struct gl_context *ctx, GLuint s, GLuint c, GLuint f) \
{ pcx_render_triangles(ctx, s, c, ELTS); }				\
static void TAG##_tri_strip(struct gl_context *ctx, GLuint s, GLuint c, GLuint f) \
{ pcx_render_tri_strip(ctx, s, c, ELTS); }				\
static void TAG##_tri_fan(struct gl_context *ctx, GLuint s, GLuint c, GLuint f)	\
{ pcx_render_tri_fan(ctx, s, c, ELTS); }				\
static void TAG##_quads(struct gl_context *ctx, GLuint s, GLuint c, GLuint f)	\
{ pcx_render_quads(ctx, s, c, ELTS); }				\
static void TAG##_quad_strip(struct gl_context *ctx, GLuint s, GLuint c, GLuint f) \
{ pcx_render_quad_strip(ctx, s, c, ELTS); }				\
static void TAG##_poly(struct gl_context *ctx, GLuint s, GLuint c, GLuint f)	\
{ pcx_render_poly(ctx, s, c, ELTS); }				\
static tnl_render_func TAG##_tab[GL_POLYGON + 2] = {			\
   TAG##_points, TAG##_lines, TAG##_line_loop, TAG##_line_strip,	\
   TAG##_triangles, TAG##_tri_strip, TAG##_tri_fan, TAG##_quads,	\
   TAG##_quad_strip, TAG##_poly, pcx_render_noop,			\
};

RENDER_TABLE(pcx_verts, NULL)
RENDER_TABLE(pcx_elts, TNL_CONTEXT(ctx)->vb.Elts)

/* Clipped polygons are planar and convex: one object of the clipped vertices */
/*
 * A polygon in a vertex buffer that needs clipping: tnl draws it as fan
 * triangles and clipped pieces, which get the depth plane of the
 * polygon's unclipped vertices, the plane its other passes use (the whole
 * polygon when it is unclipped itself: Quake 2's lightmap pass over a
 * floor drawn as triangles next to a clipped one)
 */
static void
pcxClippedPrim(struct gl_context *ctx, GLuint start, GLuint end, GLuint prim, GLboolean begin)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   const struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
   const GLubyte *vertptr = pmesa->verts;
   const size_t vertsize = pmesa->vertex_size * sizeof(GLuint);
   const struct pcx_vert *stackv[16], **v = stackv;
   GLuint i, n = 0;

   if ((prim & PRIM_MODE_MASK) != GL_POLYGON || pmesa->Fallback)
      return;
   if (!begin) {
      pcx_scene_zplane_clear(&pmesa->scene);
      return;
   }
   if (end - start > ARRAY_SIZE(stackv) && !(v = malloc((end - start) * sizeof(*v))))
      return;
   for (i = start; i < end; i++) {
      const GLuint e = VB->Elts ? VB->Elts[i] : i;

      if (!VB->ClipMask[e])
         v[n++] = &((const pcxVertex *) (vertptr + (size_t) e * vertsize))->v;
   }
   if (n >= 3 && pcx_ready(pmesa))
      pcx_scene_zplane(&pmesa->scene, &pmesa->st, v, n);
   if (v != stackv)
      free(v);
}

static void
pcxRenderClippedPoly(struct gl_context *ctx, const GLuint *elts, GLuint n)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   const GLuint prim = pmesa->render_primitive;

   if (pmesa->RenderIndex == 0) {
      const GLubyte *vertptr = pmesa->verts;
      const size_t vertsize = pmesa->vertex_size * sizeof(GLuint);
      const struct pcx_vert *stackv[16], **v = stackv;
      unsigned i;

      if (n > ARRAY_SIZE(stackv) && !(v = malloc(n * sizeof(*v))))
         return;
      for (i = 0; i < n; i++)
         v[i] = &((pcxVertex *) (vertptr + (size_t) elts[i] * vertsize))->v;
      if (pmesa->polygons)
         pcx_emit_poly(pmesa, v, n, v[0]);
      else
         for (i = 2; i < n; i++)
            pcx_emit_tri(pmesa, (pcxVertex *) v[i - 1], (pcxVertex *) v[i],
                         (pcxVertex *) v[0]);
      if (v != stackv)
         free(v);
   } else {
      _tnl_RenderClippedPolygon(ctx, elts, n);
   }
   if (prim != GL_POLYGON)
      tnl->Driver.Render.PrimitiveNotify(ctx, prim);
}

static void
pcxRenderClippedLine(struct gl_context *ctx, GLuint ii, GLuint jj)
{
   TNL_CONTEXT(ctx)->Driver.Render.Line(ctx, ii, jj);
}

/**********************************************************************/
/*                    Choose render functions                         */
/**********************************************************************/

void
pcxChooseRenderState(struct gl_context *ctx)
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   GLuint index = 0;

   if (ctx->Light.Enabled && ctx->Light.Model.TwoSide)
      index |= PCX_TWOSIDE_BIT;
   if (ctx->Polygon.FrontMode != GL_FILL || ctx->Polygon.BackMode != GL_FILL)
      index |= PCX_UNFILLED_BIT;
   if (ctx->Polygon.OffsetPoint || ctx->Polygon.OffsetLine || ctx->Polygon.OffsetFill)
      index |= PCX_OFFSET_BIT;

   if (pmesa->RenderIndex != index) {
      pmesa->RenderIndex = index;
      tnl->Driver.Render.Points = rast_tab[index].points;
      tnl->Driver.Render.Line = rast_tab[index].line;
      tnl->Driver.Render.Triangle = rast_tab[index].triangle;
      tnl->Driver.Render.Quad = rast_tab[index].quad;
      if (index == 0) {
         tnl->Driver.Render.PrimTabVerts = pcx_verts_tab;
         tnl->Driver.Render.PrimTabElts = pcx_elts_tab;
         tnl->Driver.Render.ClippedLine = rast_tab[index].line;
      } else {
         tnl->Driver.Render.PrimTabVerts = _tnl_render_tab_verts;
         tnl->Driver.Render.PrimTabElts = _tnl_render_tab_elts;
         tnl->Driver.Render.ClippedLine = pcxRenderClippedLine;
      }
      tnl->Driver.Render.ClippedPolygon = pcxRenderClippedPoly;
   }
}

/**********************************************************************/
/*                 High level hooks for t_vb_render.c                 */
/**********************************************************************/

static void
pcxRasterPrimitive(struct gl_context *ctx, GLenum prim)
{
   PCX_CONTEXT(ctx)->reduced_primitive = prim;
}

static void
pcxRenderPrimitive(struct gl_context *ctx, GLenum prim)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   const GLenum rprim = reduced_prim[prim];

   pmesa->render_primitive = prim;
   if (rprim == GL_TRIANGLES && (ctx->Polygon.FrontMode != GL_FILL ||
                                 ctx->Polygon.BackMode != GL_FILL))
      return;
   if (pmesa->reduced_primitive != rprim)
      pcxRasterPrimitive(ctx, rprim);
}

#define EMIT_ATTR(ATTR, STYLE)						\
do {									\
   pmesa->vertex_attrs[pmesa->vertex_attr_count].attrib = (ATTR);	\
   pmesa->vertex_attrs[pmesa->vertex_attr_count].format = (STYLE);	\
   pmesa->vertex_attr_count++;						\
} while (0)

#define EMIT_PAD(N)							\
do {									\
   pmesa->vertex_attrs[pmesa->vertex_attr_count].attrib = 0;		\
   pmesa->vertex_attrs[pmesa->vertex_attr_count].format = EMIT_PAD;	\
   pmesa->vertex_attrs[pmesa->vertex_attr_count].offset = (N);		\
   pmesa->vertex_attr_count++;						\
} while (0)

/* struct pcx_vert: x y D rhw, colour, specular + fog factor, s t q */
static void
pcxSetVertexFormat(struct gl_context *ctx)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct vertex_buffer *VB = &tnl->vb;
   const GLbitfield64 index_bitset = tnl->render_inputs_bitset;

   VB->AttribPtr[VERT_ATTRIB_POS] = VB->NdcPtr;
   pmesa->vertex_attr_count = 0;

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
   pmesa->st.proj = false;
   if (!(index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_TEX0))) {
      EMIT_PAD(3 * sizeof(GLfloat));
   } else if (VB->AttribPtr[_TNL_ATTRIB_TEX0]->size == 4) {
      EMIT_ATTR(_TNL_ATTRIB_TEX0, EMIT_3F_XYW);
      pmesa->st.proj = true;
   } else {
      EMIT_ATTR(_TNL_ATTRIB_TEX0, EMIT_2F);
      EMIT_PAD(sizeof(GLfloat));
   }

   pmesa->vertex_size = _tnl_install_attrs(ctx, pmesa->vertex_attrs,
                                           pmesa->vertex_attr_count,
                                           pmesa->ViewportMatrix.m, 0) / 4;
   pmesa->verts = (GLubyte *) tnl->clipspace.vertex_buf;
}

static void
pcxRenderStart(struct gl_context *ctx)
{
   if (PCX_DEBUG & DEBUG_STATS)
      PCX_CONTEXT(ctx)->t_draw = os_time_get_nano();
   pcxSetVertexFormat(ctx);
}

static void
pcxRenderFinish(struct gl_context *ctx)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);

   if ((PCX_DEBUG & DEBUG_STATS) && pmesa->t_draw) {
      pmesa->perf.ns_draw += os_time_get_nano() - pmesa->t_draw;
      pmesa->t_draw = 0;
   }
}

/**********************************************************************/
/*           Transition to/from hardware rasterization.               */
/**********************************************************************/

static const char * const fallbackStrings[] = {
   "Draw buffer",
   "glRenderMode(selection or feedback)",
   "Stencil",
   "Logic op",
   "Partial colour mask",
   "Texture target or unit",
   "no_rast",
   "Blend function or equation",
   "Stipple or antialiased primitives",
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

/* swrast draws over the scene rendered so far */
static void
pcxSwRenderStart(struct gl_context *ctx)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);

   pcxRenderScene(pmesa, PCX_R_FALLBACK);
   pmesa->sw_render_start(ctx);
}

void
pcxFallback(struct gl_context *ctx, GLuint bit, GLboolean mode)
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   const GLuint oldfallback = pmesa->Fallback;

   if (mode) {
      pmesa->Fallback |= bit;
      if (oldfallback == 0) {
         _swsetup_Wakeup(ctx);
         pmesa->sw_render_start = tnl->Driver.Render.Start;
         tnl->Driver.Render.Start = pcxSwRenderStart;
         pmesa->RenderIndex = ~0;
         if (PCX_DEBUG & DEBUG_FALLBACKS)
            fprintf(stderr, "pcx: begin fallback 0x%x %s\n", bit,
                    getFallbackString(bit));
      }
   } else {
      pmesa->Fallback &= ~bit;
      if (oldfallback == bit) {
         _swrast_flush(ctx);
         tnl->Driver.Render.Start = pcxRenderStart;
         tnl->Driver.Render.PrimitiveNotify = pcxRenderPrimitive;
         tnl->Driver.Render.Finish = pcxRenderFinish;
         tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
         tnl->Driver.Render.CopyPV = _tnl_copy_pv;
         tnl->Driver.Render.Interp = _tnl_interp;
         _tnl_invalidate_vertex_state(ctx, ~0);
         _tnl_invalidate_vertices(ctx, ~0);
         pmesa->vertex_size = 0;
         pmesa->NewGLState |= _NEW_POLYGON | _NEW_LINE | _NEW_POINT;
         if (PCX_DEBUG & DEBUG_FALLBACKS)
            fprintf(stderr, "pcx: end fallback 0x%x %s\n", bit,
                    getFallbackString(bit));
      }
   }
}

static void
pcxResetLineStipple(struct gl_context *ctx)
{
}

void
pcxInitTriFuncs(struct gl_context *ctx)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   static int firsttime = 1;

   if (firsttime) {
      init_rast_tab();
      firsttime = 0;
   }
   pmesa->RenderIndex = ~0;

   tnl->Driver.Render.Start = pcxRenderStart;
   tnl->Driver.Render.Finish = pcxRenderFinish;
   tnl->Driver.Render.PrimitiveNotify = pcxRenderPrimitive;
   tnl->Driver.Render.ResetLineStipple = pcxResetLineStipple;
   tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
   tnl->Driver.Render.CopyPV = _tnl_copy_pv;
   tnl->Driver.Render.Interp = _tnl_interp;
   tnl->Driver.Render.ClippedPrim = pcxClippedPrim;

   _tnl_init_vertices(ctx, ctx->Const.MaxArrayLockSize + 12,
                      PCX_VERTEX_DWORDS * sizeof(GLfloat));
   pmesa->verts = (GLubyte *) tnl->clipspace.vertex_buf;
}
