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
 * \file dri_depthsort.c
 * Painter's order for hardware without a depth buffer (nv1; design in
 * docs/nv1/MESA-NOTES.md §14K.5): centroid
 * depth order, refined by the exact depth relation of every pair of
 * primitives that overlap on screen.
 * Pairs are found through a grid of screen tiles, related by their depth
 * ranges or, where those overlap, by the depth planes over the polygon
 * intersection; a topological sort keeps the centroid order where no
 * relation forces otherwise.  Intersecting primitives and cycles leave
 * the order unresolved.
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "dri_depthsort.h"

#define EPS_Z		1e-5f	/* coplanar below this depth difference */
#define EPS_AREA	0.25f	/* overlap below a quarter pixel: touching */
#define TILE_MIN	32.0f
#define GRID_MAX	64	/* tiles per axis */

struct sinfo {
   float xmin, xmax, ymin, ymax;
   float dmin, dmax, dc;	/* farness: z, or -z for GREATER */
   float pa, pb, pc;		/* farness plane d = pa x + pb y + pc */
   bool plane;
};

struct edge {
   uint32_t from, to;
};

struct ctx {
   const struct dri_depthsort_item *it;
   struct sinfo *si;
   float sign;
   bool strict;
   struct edge *e;
   size_t ne, maxe;
   bool conflict;
};

static float
area2(const float *x, const float *y, unsigned n)
{
   float a = 0.0f;
   unsigned i;

   for (i = 0; i < n; i++) {
      const unsigned j = (i + 1) % n;

      a += x[i] * y[j] - x[j] * y[i];
   }
   return a;
}

static void
info(const struct dri_depthsort_item *it, float sign, struct sinfo *s)
{
   float sum = 0.0f;
   unsigned i;

   s->xmin = s->xmax = it->x[0];
   s->ymin = s->ymax = it->y[0];
   s->dmin = s->dmax = sign * it->z[0];
   for (i = 0; i < it->n; i++) {
      const float d = sign * it->z[i];

      s->xmin = fminf(s->xmin, it->x[i]);
      s->xmax = fmaxf(s->xmax, it->x[i]);
      s->ymin = fminf(s->ymin, it->y[i]);
      s->ymax = fmaxf(s->ymax, it->y[i]);
      s->dmin = fminf(s->dmin, d);
      s->dmax = fmaxf(s->dmax, d);
      sum += d;
   }
   s->dc = sum / it->n;
   s->plane = false;
   if (it->n >= 3) {
      const float x1 = it->x[1] - it->x[0], y1 = it->y[1] - it->y[0];
      const float x2 = it->x[2] - it->x[0], y2 = it->y[2] - it->y[0];
      const float d1 = sign * (it->z[1] - it->z[0]);
      const float d2 = sign * (it->z[2] - it->z[0]);
      const float det = x1 * y2 - x2 * y1;

      if (fabsf(det) > 1e-6f) {
         s->pa = (d1 * y2 - d2 * y1) / det;
         s->pb = (d2 * x1 - d1 * x2) / det;
         s->pc = sign * it->z[0] - s->pa * it->x[0] - s->pb * it->y[0];
         s->plane = true;
      }
   }
}

/* Sutherland-Hodgman of the convex polygon (x, y, n) against clip */
static unsigned
clip_poly(float *x, float *y, unsigned n, const struct dri_depthsort_item *c,
          float orient)
{
   float ox[16], oy[16];
   unsigned e, i;

   for (e = 0; e < c->n && n; e++) {
      const unsigned f = (e + 1) % c->n;
      const float ex = c->x[f] - c->x[e], ey = c->y[f] - c->y[e];
      unsigned m = 0;

      for (i = 0; i < n; i++) {
         const unsigned j = (i + 1) % n;
         const float di = orient * (ex * (y[i] - c->y[e]) - ey * (x[i] - c->x[e]));
         const float dj = orient * (ex * (y[j] - c->y[e]) - ey * (x[j] - c->x[e]));

         if (di >= 0.0f && m < 16) {
            ox[m] = x[i];
            oy[m++] = y[i];
         }
         if ((di >= 0.0f) != (dj >= 0.0f) && m < 16) {
            const float t = di / (di - dj);

            ox[m] = x[i] + t * (x[j] - x[i]);
            oy[m++] = y[i] + t * (y[j] - y[i]);
         }
      }
      memcpy(x, ox, m * sizeof(float));
      memcpy(y, oy, m * sizeof(float));
      n = m;
   }
   return n;
}

/* Clip a segment's parameter range to the convex polygon */
static bool
clip_segment(const struct dri_depthsort_item *l, const struct dri_depthsort_item *c,
             float orient, float *t0, float *t1)
{
   const float dx = l->x[1] - l->x[0], dy = l->y[1] - l->y[0];
   unsigned e;

   *t0 = 0.0f;
   *t1 = 1.0f;
   for (e = 0; e < c->n; e++) {
      const unsigned f = (e + 1) % c->n;
      const float ex = c->x[f] - c->x[e], ey = c->y[f] - c->y[e];
      const float d0 = orient * (ex * (l->y[0] - c->y[e]) - ey * (l->x[0] - c->x[e]));
      const float dd = orient * (ex * dy - ey * dx);

      if (fabsf(dd) < 1e-12f) {
         if (d0 < 0.0f)
            return false;
         continue;
      }
      if (dd > 0.0f)
         *t0 = fmaxf(*t0, -d0 / dd);
      else
         *t1 = fminf(*t1, -d0 / dd);
   }
   return *t1 > *t0;
}

/*
 * -1: p is farther (drawn first), 1: q is farther, 0: no constraint,
 * 2: they intersect.
 */
static int
relate(struct ctx *c, uint32_t p, uint32_t q)
{
   const struct sinfo *a = &c->si[p], *b = &c->si[q];
   const struct dri_depthsort_item *ip = &c->it[p], *iq = &c->it[q];
   float mn = 1e30f, mx = -1e30f;
   unsigned k;

   if (a->dmin > b->dmax + EPS_Z)
      return -1;
   if (b->dmin > a->dmax + EPS_Z)
      return 1;

   if (ip->n >= 3 && iq->n >= 3) {
      float x[16], y[16];
      unsigned n;

      if (!a->plane || !b->plane)
         return 0;
      memcpy(x, ip->x, ip->n * sizeof(float));
      memcpy(y, ip->y, ip->n * sizeof(float));
      n = clip_poly(x, y, ip->n, iq,
                    area2(iq->x, iq->y, iq->n) < 0.0f ? -1.0f : 1.0f);
      if (n < 3 || fabsf(0.5f * area2(x, y, n)) < EPS_AREA)
         return 0;
      for (k = 0; k < n; k++) {
         const float d = (a->pa - b->pa) * x[k] + (a->pb - b->pb) * y[k] +
                         (a->pc - b->pc);

         mn = fminf(mn, d);
         mx = fmaxf(mx, d);
      }
   } else if (ip->n >= 3 || iq->n >= 3) {
      const bool pp = ip->n >= 3;
      const struct dri_depthsort_item *poly = pp ? ip : iq, *o = pp ? iq : ip;
      const struct sinfo *ps = pp ? a : b;
      const float orient = area2(poly->x, poly->y, poly->n) < 0.0f ? -1.0f : 1.0f;
      const unsigned e = o->n == 2 ? 1 : 0;
      float t[2] = { 0.0f, 0.0f };

      if (!ps->plane)
         return 0;
      if (o->n == 2) {
         if (!clip_segment(o, poly, orient, &t[0], &t[1]))
            return 0;
      } else {
         for (k = 0; k < poly->n; k++) {
            const unsigned f = (k + 1) % poly->n;

            if (orient * ((poly->x[f] - poly->x[k]) * (o->y[0] - poly->y[k]) -
                          (poly->y[f] - poly->y[k]) * (o->x[0] - poly->x[k])) < 0.0f)
               return 0;
         }
      }
      for (k = 0; k < 2; k++) {
         const float px = o->x[0] + t[k] * (o->x[e] - o->x[0]);
         const float py = o->y[0] + t[k] * (o->y[e] - o->y[0]);
         const float dz = c->sign * (o->z[0] + t[k] * (o->z[e] - o->z[0]));
         const float d = ps->pa * px + ps->pb * py + ps->pc - dz;

         /* as p minus q */
         mn = fminf(mn, pp ? d : -d);
         mx = fmaxf(mx, pp ? d : -d);
      }
   } else {
      return 0;
   }

   /* coplanar: the later on top, the earlier with a strict compare */
   if (mx <= EPS_Z && mn >= -EPS_Z)
      return (p < q) != c->strict ? -1 : 1;
   if (mn >= -EPS_Z)
      return -1;
   if (mx <= EPS_Z)
      return 1;
   /* slightly interpenetrating: the dominant side */
   if (-mn < 4.0f * EPS_Z)
      return -1;
   if (mx < 4.0f * EPS_Z)
      return 1;
   return 2;
}

static bool
add_edge(struct ctx *c, uint32_t from, uint32_t to)
{
   if (c->ne == c->maxe) {
      size_t m = c->maxe ? c->maxe * 2 : 1024;
      struct edge *e = realloc(c->e, m * sizeof(*e));

      if (!e)
         return false;
      c->e = e;
      c->maxe = m;
   }
   c->e[c->ne].from = from;
   c->e[c->ne].to = to;
   c->ne++;
   return true;
}

struct skey {
   float d;
   uint32_t i;
};

static int
cmp_far(const void *pa, const void *pb)
{
   const struct skey *a = pa, *b = pb;

   if (a->d > b->d)
      return -1;
   if (a->d < b->d)
      return 1;
   return a->i < b->i ? -1 : a->i > b->i;
}

/* centroid order, far first, stable */
static bool
centroid_order(const struct sinfo *si, unsigned n, uint32_t *order)
{
   struct skey *k = malloc(n * sizeof(*k));
   unsigned i;

   if (!k)
      return false;
   for (i = 0; i < n; i++) {
      k[i].d = si[i].dc;
      k[i].i = i;
   }
   qsort(k, n, sizeof(*k), cmp_far);
   for (i = 0; i < n; i++)
      order[i] = k[i].i;
   free(k);
   return true;
}

/* min heap of node ranks */
static void
heap_push(uint32_t *h, unsigned *n, const uint32_t *rank, uint32_t v)
{
   unsigned i = (*n)++;

   while (i) {
      const unsigned p = (i - 1) / 2;

      if (rank[h[p]] <= rank[v])
         break;
      h[i] = h[p];
      i = p;
   }
   h[i] = v;
}

static uint32_t
heap_pop(uint32_t *h, unsigned *n, const uint32_t *rank)
{
   const uint32_t top = h[0], v = h[--(*n)];
   unsigned i = 0;

   for (;;) {
      unsigned l = 2 * i + 1, m = i;

      if (l >= *n)
         break;
      m = l;
      if (l + 1 < *n && rank[h[l + 1]] < rank[h[l]])
         m = l + 1;
      if (rank[v] <= rank[h[m]])
         break;
      h[i] = h[m];
      i = m;
   }
   if (*n)
      h[i] = v;
   return top;
}

static bool
finite_item(const struct dri_depthsort_item *it)
{
   unsigned i;

   if (!it->n || it->n > 4)
      return false;
   for (i = 0; i < it->n; i++)
      if (!isfinite(it->x[i]) || !isfinite(it->y[i]) || !isfinite(it->z[i]))
         return false;
   return true;
}

bool
dri_depthsort(const struct dri_depthsort_item *it, unsigned n, unsigned flags,
              uint32_t *order)
{
   struct ctx c = { 0 };
   uint32_t *rank = NULL, *cnt = NULL, *list = NULL, *indeg = NULL;
   uint32_t *eoff = NULL, *eto = NULL, *heap = NULL;
   uint32_t *tx = NULL, *ty = NULL, *stamp = NULL, *start = NULL;
   float gx0 = 0, gy0 = 0, tile;
   unsigned gw, gh, i, j, k, nh = 0, out = 0;
   size_t total = 0;
   bool resolved = true, have_info = false;

   for (i = 0; i < n; i++)
      order[i] = i;
   if (n < 2)
      return true;
   for (i = 0; i < n; i++)
      if (!finite_item(&it[i]))
         return false;

   c.it = it;
   c.sign = flags & DRI_DEPTHSORT_GREATER ? -1.0f : 1.0f;
   c.strict = flags & DRI_DEPTHSORT_STRICT;
   c.si = malloc(n * sizeof(*c.si));
   rank = malloc(n * sizeof(*rank));
   if (!c.si || !rank)
      goto fail;

   for (i = 0; i < n; i++)
      info(&it[i], c.sign, &c.si[i]);
   have_info = true;

   /* centroid order, far first: the base the topological sort keeps */
   if (!centroid_order(c.si, n, order))
      goto fail;
   for (i = 0; i < n; i++)
      rank[order[i]] = i;

   {
      float x1, y1;

      gx0 = c.si[0].xmin;
      gy0 = c.si[0].ymin;
      x1 = c.si[0].xmax;
      y1 = c.si[0].ymax;
      for (i = 1; i < n; i++) {
         gx0 = fminf(gx0, c.si[i].xmin);
         gy0 = fminf(gy0, c.si[i].ymin);
         x1 = fmaxf(x1, c.si[i].xmax);
         y1 = fmaxf(y1, c.si[i].ymax);
      }
      tile = fmaxf(TILE_MIN, fmaxf(x1 - gx0, y1 - gy0) / GRID_MAX);
      gw = (unsigned) ((x1 - gx0) / tile) + 1;
      gh = (unsigned) ((y1 - gy0) / tile) + 1;
   }

   /* bin the bounding boxes: counts, offsets, lists */
   cnt = calloc((size_t) gw * gh + 1, sizeof(*cnt));
   tx = malloc(n * sizeof(*tx));
   ty = malloc(n * sizeof(*ty));
   stamp = calloc(n, sizeof(*stamp));
   start = malloc(n * sizeof(*start));
   if (!cnt || !tx || !ty || !stamp || !start)
      goto fail;
   for (i = 0; i < n; i++) {
      const unsigned tx0 = (unsigned) ((c.si[i].xmin - gx0) / tile);
      const unsigned tx1 = (unsigned) ((c.si[i].xmax - gx0) / tile);
      const unsigned ty0 = (unsigned) ((c.si[i].ymin - gy0) / tile);
      const unsigned ty1 = (unsigned) ((c.si[i].ymax - gy0) / tile);

      tx[i] = tx0;
      ty[i] = ty0;
      for (j = ty0; j <= ty1; j++)
         for (k = tx0; k <= tx1; k++)
            cnt[j * gw + k + 1]++;
   }
   for (i = 0; i < gw * gh; i++)
      cnt[i + 1] += cnt[i];
   total = cnt[gw * gh];
   list = malloc((total ? total : 1) * sizeof(*list));
   indeg = calloc((size_t) gw * gh, sizeof(*indeg));	/* fill cursor */
   if (!list || !indeg)
      goto fail;
   for (i = 0; i < n; i++) {
      const unsigned tx0 = (unsigned) ((c.si[i].xmin - gx0) / tile);
      const unsigned tx1 = (unsigned) ((c.si[i].xmax - gx0) / tile);
      const unsigned ty0 = (unsigned) ((c.si[i].ymin - gy0) / tile);
      const unsigned ty1 = (unsigned) ((c.si[i].ymax - gy0) / tile);

      for (j = ty0; j <= ty1; j++)
         for (k = tx0; k <= tx1; k++) {
            const unsigned t = j * gw + k;

            list[cnt[t] + indeg[t]++] = i;
         }
   }

   /*
    * Each overlapping pair once: in the tile of its overlap's corner, the
    * start column of one and the start row of one of them.  Only items
    * starting in the tile's row or column are paired with the others.
    */
   for (j = 0; j < gh; j++) {
      for (k = 0; k < gw; k++) {
         const unsigned t = j * gw + k;
         unsigned ns = 0, s;

         for (i = cnt[t]; i < cnt[t + 1]; i++)
            if (tx[list[i]] == k || ty[list[i]] == j) {
               stamp[list[i]] = t + 1;
               start[ns++] = list[i];
            }

         for (s = 0; s < ns; s++) {
            unsigned m;

            for (m = cnt[t]; m < cnt[t + 1]; m++) {
               const uint32_t p = start[s], q = list[m];
               const struct sinfo *a = &c.si[p], *b = &c.si[q];
               const float ox = fmaxf(a->xmin, b->xmin);
               const float oy = fmaxf(a->ymin, b->ymin);
               int r;

               /* a pair of two starting items is seen from the lower id */
               if (p == q || (stamp[q] == t + 1 && q < p))
                  continue;
               /* lines and points have zero width or height boxes */
               if (ox > fminf(a->xmax, b->xmax) || oy > fminf(a->ymax, b->ymax))
                  continue;
               if ((unsigned) ((ox - gx0) / tile) != k ||
                   (unsigned) ((oy - gy0) / tile) != j)
                  continue;
               r = relate(&c, p, q);
               if (r == 2) {
                  resolved = false;
                  r = rank[p] < rank[q] ? -1 : 1;
               }
               if (r == -1 && !add_edge(&c, p, q))
                  goto fail;
               if (r == 1 && !add_edge(&c, q, p))
                  goto fail;
            }
         }
      }
   }

   /* Kahn with the centroid rank as priority */
   free(indeg);
   indeg = calloc(n, sizeof(*indeg));
   eoff = calloc(n + 1, sizeof(*eoff));
   eto = malloc((c.ne ? c.ne : 1) * sizeof(*eto));
   heap = malloc(n * sizeof(*heap));
   if (!indeg || !eoff || !eto || !heap)
      goto fail;
   for (i = 0; i < c.ne; i++) {
      eoff[c.e[i].from + 1]++;
      indeg[c.e[i].to]++;
   }
   for (i = 0; i < n; i++)
      eoff[i + 1] += eoff[i];
   {
      uint32_t *cur = calloc(n, sizeof(*cur));

      if (!cur)
         goto fail;
      for (i = 0; i < c.ne; i++)
         eto[eoff[c.e[i].from] + cur[c.e[i].from]++] = c.e[i].to;
      free(cur);
   }

   for (i = 0; i < n; i++)
      if (!indeg[i])
         heap_push(heap, &nh, rank, i);

   while (out < n) {
      uint32_t v;

      if (!nh) {
         /* a cycle: release the farthest node still waiting */
         uint32_t best = UINT32_MAX;

         resolved = false;
         for (i = 0; i < n; i++)
            if (indeg[i] != UINT32_MAX && indeg[i] &&
                (best == UINT32_MAX || rank[i] < rank[best]))
               best = i;
         if (best == UINT32_MAX)
            break;
         indeg[best] = 0;
         heap_push(heap, &nh, rank, best);
      }
      v = heap_pop(heap, &nh, rank);
      if (indeg[v] == UINT32_MAX)
         continue;
      indeg[v] = UINT32_MAX;
      order[out++] = v;
      for (i = eoff[v]; i < eoff[v + 1]; i++) {
         const uint32_t w = eto[i];

         if (indeg[w] != UINT32_MAX && indeg[w] && --indeg[w] == 0)
            heap_push(heap, &nh, rank, w);
      }
   }

   free(c.si);
   free(rank);
   free(cnt);
   free(list);
   free(indeg);
   free(eoff);
   free(eto);
   free(heap);
   free(tx);
   free(ty);
   free(stamp);
   free(start);
   free(c.e);
   return resolved;

fail:
   /* out of memory: the centroid order */
   if (have_info)
      centroid_order(c.si, n, order);
   free(c.si);
   free(rank);
   free(cnt);
   free(list);
   free(indeg);
   free(eoff);
   free(eto);
   free(heap);
   free(tx);
   free(ty);
   free(stamp);
   free(start);
   free(c.e);
   return false;
}
