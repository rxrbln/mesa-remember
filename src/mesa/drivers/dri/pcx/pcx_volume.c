/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pcx_volume.c
 * Shadow and light volumes from the triangles of GL stencil volume passes:
 * the ISP tests convex volumes given as their face planes (forward faces
 * bound the volume on the viewer's side, reverse faces behind, Source/
 * pkisp.c PackLightShadVolParams), so the triangles are grouped into
 * connected pieces in screen space (x, y, D), coplanar triangles merged
 * into faces, open boundaries closed by the plane of their loop, and every
 * convex piece becomes one volume.  The projection keeps planes planar and
 * convex sets convex (all vertices are in front of the eye after tnl's
 * clipping), so the tests run in screen space directly.
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "pcx_scene.h"

struct vb_vert {
   float p[3];			/* x, y, D * zk */
   uint32_t id;
};

struct vb_plane {
   float n[3], d;		/* outward: n . p - d <= 0 inside */
};

static int
cmp_vert(const void *a, const void *b)
{
   const struct vb_vert *u = a, *v = b;
   unsigned i;

   for (i = 0; i < 3; i++)
      if (u->p[i] != v->p[i])
         return u->p[i] < v->p[i] ? -1 : 1;
   return 0;
}

static uint32_t
uf_find(uint32_t *par, uint32_t x)
{
   while (par[x] != x) {
      par[x] = par[par[x]];
      x = par[x];
   }
   return x;
}

static inline void
sub3(float *r, const float *a, const float *b)
{
   r[0] = a[0] - b[0];
   r[1] = a[1] - b[1];
   r[2] = a[2] - b[2];
}

static inline float
dot3(const float *a, const float *b)
{
   return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

/* Add a plane unless a coplanar one is there; false when out of memory */
static bool
add_plane(struct vb_plane **pl, unsigned *n, unsigned *cap, const float *nrm,
          float d, float eps)
{
   const float len = sqrtf(dot3(nrm, nrm));
   struct vb_plane q;
   unsigned i;

   if (!(len > 0.0f))
      return true;
   q.n[0] = nrm[0] / len;
   q.n[1] = nrm[1] / len;
   q.n[2] = nrm[2] / len;
   q.d = d / len;
   for (i = 0; i < *n; i++)
      if (dot3((*pl)[i].n, q.n) > 0.9999f && fabsf((*pl)[i].d - q.d) < eps)
         return true;
   if (*n == *cap) {
      const unsigned c = *cap ? 2 * *cap : 16;
      struct vb_plane *np = realloc(*pl, c * sizeof(*np));

      if (!np)
         return false;
      *pl = np;
      *cap = c;
   }
   (*pl)[(*n)++] = q;
   return true;
}

struct vb_edge {
   uint32_t a, b;		/* vertex ids, a < b */
   uint32_t tri, k;		/* from vertex k to k + 1 of the triangle */
};

static int
cmp_edge(const void *x, const void *y)
{
   const struct vb_edge *u = x, *v = y;

   if (u->a != v->a)
      return u->a < v->a ? -1 : 1;
   return u->b < v->b ? -1 : u->b > v->b;
}

bool
pcx_volumes_build(struct pcx_scene *s, const float *tri, unsigned ntri,
                  uint16_t set, struct pcx_volstats *vs)
{
   /* D (0 .. 0.01) scaled to the pixel range for the geometry tests */
   const float zk = 1000.0f / 0.01f;
   const unsigned nv = 3 * ntri;
   struct vb_vert *v = malloc((size_t) nv * sizeof(*v));
   uint32_t *ids = malloc((size_t) nv * sizeof(*ids));
   uint32_t *par = malloc((size_t) nv * sizeof(*par));
   uint32_t *comp = malloc((size_t) ntri * sizeof(*comp));
   struct vb_edge *edges = malloc((size_t) nv * sizeof(*edges));
   struct vb_plane *pl = NULL;
   struct pcx_vface *faces = NULL;
   unsigned npl = 0, plcap = 0, i, j, nid = 0;
   bool ok = true;

   if (!v || !ids || !par || !comp || !edges) {
      ok = false;
      goto out;
   }
   /* shared vertices by position (1/16 pixel) */
   for (i = 0; i < nv; i++) {
      v[i].p[0] = floorf(tri[3 * i] * 16.0f + 0.5f) / 16.0f;
      v[i].p[1] = floorf(tri[3 * i + 1] * 16.0f + 0.5f) / 16.0f;
      v[i].p[2] = floorf(tri[3 * i + 2] * zk * 16.0f + 0.5f) / 16.0f;
      v[i].id = i;
   }
   qsort(v, nv, sizeof(*v), cmp_vert);
   for (i = 0; i < nv; i++) {
      if (i && cmp_vert(&v[i - 1], &v[i]))
         nid++;
      ids[v[i].id] = nid;
   }
   nid++;
   for (i = 0; i < nid; i++)
      par[i] = i;
   for (i = 0; i < ntri; i++) {
      const uint32_t a = uf_find(par, ids[3 * i]);

      par[uf_find(par, ids[3 * i + 1])] = a;
      par[uf_find(par, ids[3 * i + 2])] = a;
   }
   for (i = 0; i < ntri; i++)
      comp[i] = uf_find(par, ids[3 * i]);

   /* each piece once: the first triangle of a component carries it */
   for (i = 0; i < ntri; i++) {
      float c[3] = { 0, 0, 0 }, ext = 0.0f, eps;
      float lo[2] = { HUGE_VALF, HUGE_VALF }, hi[2] = { -HUGE_VALF, -HUGE_VALF };
      unsigned cnt = 0, ne = 0, nf = 0, k;
      bool convex = true, seen = false;

      for (j = 0; j < i && !seen; j++)
         seen = comp[j] == comp[i];
      if (seen)
         continue;

      for (j = i; j < ntri; j++) {
         if (comp[j] != comp[i])
            continue;
         for (k = 0; k < 3; k++) {
            const float *p = &tri[9 * j + 3 * k];

            c[0] += p[0];
            c[1] += p[1];
            c[2] += p[2] * zk;
            lo[0] = pcx_minf(lo[0], p[0]);
            lo[1] = pcx_minf(lo[1], p[1]);
            hi[0] = pcx_maxf(hi[0], p[0]);
            hi[1] = pcx_maxf(hi[1], p[1]);
         }
         cnt++;
      }
      c[0] /= 3 * cnt;
      c[1] /= 3 * cnt;
      c[2] /= 3 * cnt;
      for (j = i; j < ntri; j++)
         for (k = 0; comp[j] == comp[i] && k < 3; k++) {
            const float *p = &tri[9 * j + 3 * k];
            const float d[3] = { p[0] - c[0], p[1] - c[1], p[2] * zk - c[2] };

            ext = pcx_maxf(ext, sqrtf(dot3(d, d)));
         }
      eps = 1e-3f * ext + 1e-3f;

      /* faces: triangle planes oriented away from the centroid */
      npl = 0;
      for (j = i; j < ntri; j++) {
         const float *t = &tri[9 * j];
         const float p0[3] = { t[0], t[1], t[2] * zk };
         const float p1[3] = { t[3], t[4], t[5] * zk };
         const float p2[3] = { t[6], t[7], t[8] * zk };
         float e1[3], e2[3], n[3], d;

         if (comp[j] != comp[i])
            continue;
         sub3(e1, p1, p0);
         sub3(e2, p2, p0);
         n[0] = e1[1] * e2[2] - e1[2] * e2[1];
         n[1] = e1[2] * e2[0] - e1[0] * e2[2];
         n[2] = e1[0] * e2[1] - e1[1] * e2[0];
         if (!(sqrtf(dot3(n, n)) > 1e-6f * ext * ext))
            continue;
         d = dot3(n, p0);
         if (dot3(n, c) - d > 0.0f) {
            n[0] = -n[0];
            n[1] = -n[1];
            n[2] = -n[2];
            d = -d;
         }
         if (!add_plane(&pl, &npl, &plcap, n, d, eps)) {
            ok = false;
            goto out;
         }
         /* edges of the piece for the boundary */
         for (k = 0; k < 3; k++) {
            uint32_t a = ids[3 * j + k], b = ids[3 * j + (k + 1) % 3];

            if (a > b) {
               const uint32_t x = a;

               a = b;
               b = x;
            }
            edges[ne].a = a;
            edges[ne].b = b;
            edges[ne].tri = j;
            edges[ne].k = k;
            ne++;
         }
      }

      /* edges used once: an open boundary (clipped or uncapped), closed
       * by the plane through the boundary (Newell normal) */
      qsort(edges, ne, sizeof(*edges), cmp_edge);
      {
         float nn[3] = { 0, 0, 0 }, bc[3] = { 0, 0, 0 };
         unsigned nb = 0;

         for (j = 0; j < ne; j++) {
            const bool dup = (j > 0 && !cmp_edge(&edges[j - 1], &edges[j])) ||
                             (j + 1 < ne && !cmp_edge(&edges[j + 1], &edges[j]));
            const float *t = &tri[9 * edges[j].tri];
            const unsigned ka = edges[j].k, kb = (edges[j].k + 1) % 3;
            float pa[3], pb[3];

            if (dup)
               continue;
            /* in the triangle's winding: one loop direction for a consistent mesh */
            pa[0] = t[3 * ka];
            pa[1] = t[3 * ka + 1];
            pa[2] = t[3 * ka + 2] * zk;
            pb[0] = t[3 * kb];
            pb[1] = t[3 * kb + 1];
            pb[2] = t[3 * kb + 2] * zk;
            nn[0] += (pa[1] - pb[1]) * (pa[2] + pb[2]);
            nn[1] += (pa[2] - pb[2]) * (pa[0] + pb[0]);
            nn[2] += (pa[0] - pb[0]) * (pa[1] + pb[1]);
            for (k = 0; k < 3; k++)
               bc[k] += pa[k] + pb[k];
            nb++;
         }
         if (nb) {
            float d;

            bc[0] /= 2 * nb;
            bc[1] /= 2 * nb;
            bc[2] /= 2 * nb;
            /* oriented outward by the centroid below */
            if (!(sqrtf(dot3(nn, nn)) > 0.0f))
               sub3(nn, bc, c);
            d = dot3(nn, bc);
            if (dot3(nn, c) - d > 0.0f) {
               nn[0] = -nn[0];
               nn[1] = -nn[1];
               nn[2] = -nn[2];
               d = -d;
            }
            if (!add_plane(&pl, &npl, &plcap, nn, d, eps)) {
               ok = false;
               goto out;
            }
         }
      }

      /* convex: every vertex of the piece inside every face plane */
      for (k = 0; k < npl && convex; k++)
         for (j = i; j < ntri && convex; j++) {
            unsigned m;

            if (comp[j] != comp[i])
               continue;
            for (m = 0; m < 3; m++) {
               const float p[3] = { tri[9 * j + 3 * m], tri[9 * j + 3 * m + 1],
                                    tri[9 * j + 3 * m + 2] * zk };

               if (dot3(pl[k].n, p) - pl[k].d > 4.0f * eps)
                  convex = false;
            }
         }
      if (!convex || npl < 2) {
         vs->nonconvex++;
         continue;
      }

      /* screen planes: the viewer looks towards smaller D */
      faces = realloc(faces, npl * sizeof(*faces));
      if (!faces) {
         ok = false;
         goto out;
      }
      for (k = 0; k < npl; k++) {
         const float *n = pl[k].n;
         struct pcx_vface *f = &faces[nf];

         if (fabsf(n[2]) > 1e-3f) {
            /* D zk = (d - nx x - ny y) / nz, sampled at x' + 0.5 */
            const float iz = 1.0f / (n[2] * zk);
            const float a = -n[0] * iz, b = -n[1] * iz;
            const float cc = (pl[k].d - 0.5f * n[0] - 0.5f * n[1]) * iz;

            if (fabsf(a + b + cc * (1.0f / 1024.0f)) + fabsf(a) + fabsf(b) <= 1.0f / 1024.0f) {
               f->a = a;
               f->b = b;
               f->c = cc > 0.9f ? 0.9f : cc;
               f->kind = n[2] > 0.0f ? PCX_VF_FWD : PCX_VF_REV;
               nf++;
               continue;
            }
         }
         /* edge on (or too steep for the plane's 20 bit slopes): its line */
         if (fabsf(n[0]) + fabsf(n[1]) < 1e-6f)
            continue;
         f->a = -n[0];
         f->b = -n[1];
         f->c = pl[k].d - n[2] * c[2] - 0.5f * n[0] - 0.5f * n[1];
         f->kind = PCX_VF_PERP;
         nf++;
      }
      if (!pcx_volume(s, faces, nf, (int) floorf(lo[0]) - 1, (int) floorf(lo[1]) - 1,
                      (int) ceilf(hi[0]) + 1, (int) ceilf(hi[1]) + 1, set)) {
         ok = false;
         goto out;
      }
      vs->volumes++;
      vs->faces += nf;
   }
out:
   free(v);
   free(ids);
   free(par);
   free(comp);
   free(edges);
   free(pl);
   free(faces);
   return ok;
}
