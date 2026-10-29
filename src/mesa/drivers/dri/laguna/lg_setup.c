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
 * \file lg_setup.c
 * CL-GD5465 triangle setup as computed by the Cirrus D3D HAL (CLVMD3D.DLL
 * v1.70c), see docs/cl-gd5465/3D-NOTES.md: the long edge from the top to
 * the bottom vertex, span widths, row counts and every attribute as start
 * value at the long edge on the first row, step along that edge per row and
 * step per pixel.  Perspective texturing uses the HAL's quadratic through
 * the vertices and edge midpoints.  Lines step one pixel along the major
 * axis with per step gradients, points are single pixels.
 */

#include <math.h>

#include "drm-uapi/laguna_drm.h"
#include "lg_setup.h"

#define LG_X_BIAS		0xffff		/* first pixel = ceil(x) */
#define LG_X_FLAGS		0x20000000
#define LG_X_RIGHT_MAJOR	0x80000000

/* Header flags of the vendor's line and point packets */
#define LG_LINE_FLAGS	(LAGUNA_PRIM_GOURAUD | LAGUNA_PRIM_Z | \
			 LAGUNA_PRIM_SPECULAR | LAGUNA_PRIM_PERSPECTIVE | \
			 LAGUNA_PRIM_TEXTURE | LAGUNA_PRIM_MODULATE | \
			 LAGUNA_PRIM_ALPHA | LAGUNA_PRIM_BLEND)
#define LG_POINT_FLAGS	(LAGUNA_PRIM_Z | LAGUNA_PRIM_SPECULAR | \
			 LAGUNA_PRIM_TEXTURE | LAGUNA_PRIM_MODULATE | \
			 LAGUNA_PRIM_ALPHA | LAGUNA_PRIM_BLEND)

/* 16.16, wrapping modulo 2^32 like the HAL's __ftol: the engine's
 * accumulators wrap, so sliver gradients stay exact at the sampled pixels */
static inline int32_t
lg_fix(double f)
{
   f *= 65536.0;
   if (!(fabs(f) < 9.2e18))
      return f > 0.0 ? INT32_MAX : INT32_MIN;
   return (int32_t) (uint32_t) (uint64_t) llrint(f);
}

/* Unsigned 16.16 for depth, z * 65536 in 16.16 */
static inline uint32_t
lg_ufix(double f)
{
   f *= 65536.0;
   if (f >= 4294967295.0)
      return 0xffffffffu;
   if (f <= 0.0)
      return 0;
   return (uint32_t) llrint(f);
}

struct lg_plane {
   double ex1, ey1, ex2, ey2, inv;	/* edge vectors of the sorted vertices */
   double x0, y0;
   double xs, ys;			/* start: long edge on the first row */
   double slope;			/* long edge dx per row */
   int right;
};

static void
lg_grad(const struct lg_plane *p, double a0, double a1, double a2,
        double *start, double *edge, double *dx)
{
   const double d1 = a1 - a0, d2 = a2 - a0;
   const double gx = (d1 * p->ey2 - d2 * p->ey1) * p->inv;
   const double gy = (d2 * p->ex1 - d1 * p->ex2) * p->inv;

   *start = a0 + (p->xs - p->x0) * gx + (p->ys - p->y0) * gy;
   *edge = gy + p->slope * gx;
   *dx = p->right ? -gx : gx;
}

/* start, edge step, pixel step of one attribute */
static uint32_t *
lg_emit3(uint32_t *w, const struct lg_plane *p, double a0, double a1,
         double a2, double scale, double bias)
{
   double s, e, d;

   lg_grad(p, a0, a1, a2, &s, &e, &d);
   s += bias;
   if (bias > 0.0 && s >= 256.0)
      s = 255.99998;
   w[0] = lg_fix(s * scale);
   w[3] = lg_fix(e * scale);
   w[6] = lg_fix(d * scale);
   return w;
}

/* Three attributes interleaved: starts, edge steps, pixel steps */
static uint32_t *
lg_emit_rgb(uint32_t *w, const struct lg_plane *p, const double a[3][3],
            double bias)
{
   int i;

   for (i = 0; i < 3; i++)
      lg_emit3(w + i, p, a[0][i], a[1][i], a[2][i], 1.0, bias);
   return w + 9;
}

/*
 * Quadratic through the perspective correct values at the vertices and
 * the edge midpoints (CLVMD3D 0xb00ba300), coefficients relative to v0.
 */
static void
lg_quad_fit(const double px[3], const double py[3], const double t[3],
            const double w[3], double c[6])
{
   static const int pair[6][2] = { {0, 0}, {1, 1}, {2, 2}, {0, 1}, {1, 2}, {0, 2} };
   double m[6][7];
   int i, j, k;

   for (i = 0; i < 6; i++) {
      const int a = pair[i][0], b = pair[i][1];
      const double x = (px[a] + px[b]) * 0.5 - px[0];
      const double y = (py[a] + py[b]) * 0.5 - py[0];

      m[i][0] = 1.0;
      m[i][1] = x;
      m[i][2] = y;
      m[i][3] = x * x;
      m[i][4] = x * y;
      m[i][5] = y * y;
      m[i][6] = (t[a] * w[a] + t[b] * w[b]) / (w[a] + w[b]);
   }

   /* Gauss elimination with partial pivoting */
   for (i = 0; i < 6; i++) {
      int piv = i;

      for (j = i + 1; j < 6; j++)
         if (fabs(m[j][i]) > fabs(m[piv][i]))
            piv = j;
      for (k = 0; k < 7; k++) {
         const double tmp = m[i][k];

         m[i][k] = m[piv][k];
         m[piv][k] = tmp;
      }
      if (m[i][i] == 0.0) {
         for (k = 0; k < 6; k++)
            c[k] = k ? 0.0 : t[0];
         return;
      }
      for (j = i + 1; j < 6; j++) {
         const double f = m[j][i] / m[i][i];

         for (k = i; k < 7; k++)
            m[j][k] -= f * m[i][k];
      }
   }
   for (i = 5; i >= 0; i--) {
      double s = m[i][6];

      for (k = i + 1; k < 6; k++)
         s -= m[i][k] * c[k];
      c[i] = s / m[i][i];
   }
}

/* V, U start and first differences, then the second differences */
static uint32_t *
lg_emit_persp(uint32_t *w, const struct lg_plane *p, const double px[3],
              const double py[3], const double tu[3], const double tv[3],
              const double rhw[3])
{
   const double s = p->slope, x = p->xs - px[0], y = p->ys - py[0];
   double c[2][6], f[2], fe[2], fx[2], dde[2], ddx[2], dxe[2];
   int i;

   lg_quad_fit(px, py, tv, rhw, c[0]);
   lg_quad_fit(px, py, tu, rhw, c[1]);
   for (i = 0; i < 2; i++) {
      const double *k = c[i];
      const double gx = k[1] + k[3] * (2.0 * x + 1.0) + k[4] * y;

      f[i] = k[0] + k[1] * x + k[2] * y + k[3] * x * x + k[4] * x * y +
             k[5] * y * y;
      fe[i] = k[1] * s + k[2] + k[3] * (2.0 * x * s + s * s) +
              k[4] * (x + s * y + s) + k[5] * (2.0 * y + 1.0);
      ddx[i] = 2.0 * k[3];
      dde[i] = 2.0 * (k[3] * s * s + k[4] * s + k[5]);
      dxe[i] = 2.0 * k[3] * s + k[4];
      fx[i] = p->right ? -(gx - 2.0 * k[3]) : gx;
      if (p->right)
         dxe[i] = -dxe[i];
   }
   w[0] = lg_fix(f[0]);
   w[1] = lg_fix(f[1]);
   w[2] = lg_fix(fe[0]);
   w[3] = lg_fix(fe[1]);
   w[4] = lg_fix(fx[0]);
   w[5] = lg_fix(fx[1]);
   w[6] = lg_fix(dde[0] * 256.0);
   w[7] = lg_fix(dde[1] * 256.0);
   w[8] = lg_fix(ddx[0] * 256.0);
   w[9] = lg_fix(ddx[1] * 256.0);
   w[10] = lg_fix(dxe[0] * 256.0);
   w[11] = lg_fix(dxe[1] * 256.0);
   return w + 12;
}

static uint32_t
lg_words(uint32_t f)
{
   const uint32_t alpha = !!(f & LAGUNA_PRIM_ALPHA);
   uint32_t n = 11;

   if (f & LAGUNA_PRIM_GOURAUD)
      n += 6;
   if (f & LAGUNA_PRIM_Z)
      n += 3;
   if (f & LAGUNA_PRIM_TEXTURE)
      n += (f & LAGUNA_PRIM_PERSPECTIVE) ? 12 : 6;
   n += 3 * alpha;
   if (f & LAGUNA_PRIM_SPECULAR)
      n += 9 + alpha;
   return n;
}

unsigned
lg_setup_triangle(const struct lg_setup *s, const struct lg_vtx *va,
                  const struct lg_vtx *vb, const struct lg_vtx *vc,
                  uint32_t *out)
{
   const struct lg_vtx *v[3] = { va, vb, vc }, *t;
   const uint32_t f = s->flags;
   struct lg_plane p;
   double yc[3], sl_up = 0.0, sl_lo = 0.0, w0, wm, dw_up, dw_lo;
   double px[3], py[3];
   int upper, lower, total, i;
   uint32_t *w = out + 1;

   /* Top, middle and bottom vertex; of two on the top row the left one
    * starts the long edge, of two on the bottom row the left one ends it
    */
   for (i = 0; i < 2; i++) {
      int j;

      for (j = 0; j < 2 - i; j++) {
         if (v[j]->y > v[j + 1]->y ||
             (v[j]->y == v[j + 1]->y && v[j]->x > v[j + 1]->x)) {
            t = v[j];
            v[j] = v[j + 1];
            v[j + 1] = t;
         }
      }
   }
   if (v[1]->y == v[2]->y && v[1]->x < v[2]->x) {
      t = v[1];
      v[1] = v[2];
      v[2] = t;
   }

   for (i = 0; i < 3; i++) {
      px[i] = v[i]->x;
      py[i] = v[i]->y;
      yc[i] = ceil(py[i]);
   }
   total = (int) (yc[2] - yc[0]);
   if (total <= 0 || py[2] == py[0])
      return 0;

   p.x0 = px[0];
   p.y0 = py[0];
   p.ex1 = px[1] - px[0];
   p.ey1 = py[1] - py[0];
   p.ex2 = px[2] - px[0];
   p.ey2 = py[2] - py[0];
   {
      const double det = p.ex1 * p.ey2 - p.ex2 * p.ey1;

      if (det == 0.0)
         return 0;
      p.inv = 1.0 / det;
   }
   p.slope = p.ex2 / p.ey2;
   p.ys = yc[0];
   p.xs = px[0] + (p.ys - py[0]) * p.slope;
   if (py[1] > py[0])
      sl_up = p.ex1 / p.ey1;
   if (py[2] > py[1])
      sl_lo = (px[2] - px[1]) / (py[2] - py[1]);

   upper = (int) (yc[1] - yc[0]) - 1;
   lower = (int) (yc[2] - yc[1]);

   /* The middle vertex left of the long edge: spans run leftwards */
   p.right = px[1] < px[0] + p.ey1 * p.slope;

   if (upper < 0) {
      /* No row above the middle vertex: one part on the lower edge */
      const double xe = px[1] + (p.ys - py[1]) * sl_lo;

      w0 = (p.right ? p.xs - xe : xe - p.xs) + 1.0;
      wm = w0;
      dw_up = p.right ? p.slope - sl_lo : sl_lo - p.slope;
      dw_lo = 0.0;
      upper = total - 1;
      lower = 0;
   } else {
      const double xe = px[0] + (p.ys - py[0]) * sl_up;

      w0 = (p.right ? p.xs - xe : xe - p.xs) + 1.0;
      dw_up = p.right ? p.slope - sl_up : sl_up - p.slope;
      if (lower > 0) {
         const double xl = px[0] + (yc[1] - py[0]) * p.slope;
         const double xm = px[1] + (yc[1] - py[1]) * sl_lo;

         wm = (p.right ? xl - xm : xm - xl) + 1.0;
         dw_lo = p.right ? p.slope - sl_lo : sl_lo - p.slope;
      } else {
         wm = 1.0;
         dw_lo = 0.0;
         upper = total - 1;
      }
   }

   w[0] = ((uint32_t) (lg_fix(p.xs) + LG_X_BIAS) & 0x0fffffff) | LG_X_FLAGS |
          (p.right ? LG_X_RIGHT_MAJOR : 0);
   w[1] = (uint32_t) (int32_t) p.ys << 16;
   w[5] = lg_fix(p.slope);
   w[6] = ((uint32_t) lower << 16) | (uint32_t) upper;
   w[7] = lg_fix(w0);
   w[8] = lg_fix(wm);
   w[9] = lg_fix(dw_up);
   w[10] = lg_fix(dw_lo);

   /* Diffuse colour: start values, then the gradients when Gouraud */
   {
      double c[3][3];

      for (i = 0; i < 3; i++) {
         c[i][0] = v[i]->r;
         c[i][1] = v[i]->g;
         c[i][2] = v[i]->b;
      }
      if (f & LAGUNA_PRIM_GOURAUD) {
         uint32_t tmp[9];

         lg_emit_rgb(tmp, &p, (const double (*)[3]) c, 0.0);
         for (i = 0; i < 3; i++) {
            w[2 + i] = tmp[i];
            w[11 + i] = tmp[3 + i];
            w[14 + i] = tmp[6 + i];
         }
         w += 17;
      } else {
         /* Flat: the colour of the provoking vertex vc */
         w[2] = lg_fix(vc->r);
         w[3] = lg_fix(vc->g);
         w[4] = lg_fix(vc->b);
         w += 11;
      }
   }

   if (f & LAGUNA_PRIM_Z) {
      double st, e, d;

      lg_grad(&p, v[0]->z, v[1]->z, v[2]->z, &st, &e, &d);
      w[0] = lg_ufix(st * 65536.0);
      w[1] = lg_fix(e * 65536.0);
      w[2] = lg_fix(d * 65536.0);
      w += 3;
   }

   if (f & LAGUNA_PRIM_TEXTURE) {
      double tu[3], tv[3];

      for (i = 0; i < 3; i++) {
         tu[i] = v[i]->u * s->tex_w;
         tv[i] = v[i]->v * s->tex_h;
      }
      if (f & LAGUNA_PRIM_PERSPECTIVE) {
         const double rhw[3] = { v[0]->rhw, v[1]->rhw, v[2]->rhw };

         w = lg_emit_persp(w, &p, px, py, tu, tv, rhw);
      } else {
         double sv, ev, dv, su, eu, du;

         lg_grad(&p, tv[0], tv[1], tv[2], &sv, &ev, &dv);
         lg_grad(&p, tu[0], tu[1], tu[2], &su, &eu, &du);
         w[0] = lg_fix(sv);
         w[1] = lg_fix(su);
         w[2] = lg_fix(ev);
         w[3] = lg_fix(eu);
         w[4] = lg_fix(dv);
         w[5] = lg_fix(du);
         w += 6;
      }
   }

   /* Interpolated alpha (blending) or fog factor, 1..256 */
   if (f & LAGUNA_PRIM_ALPHA) {
      double a[3];

      for (i = 0; i < 3; i++)
         a[i] = (f & LAGUNA_PRIM_BLEND) ? v[i]->a : v[i]->sa;
      /* Interpolated with flat shading too: GL fog does not depend on the
       * shade model (the HAL flattens it), flat blend alpha comes equal
       */
      {
         uint32_t tmp[7];

         lg_emit3(tmp, &p, a[0], a[1], a[2], 1.0, 1.0);
         w[0] = tmp[0];
         w[1] = tmp[3];
         w[2] = tmp[6];
      }
      w += 3;
   }

   if (f & LAGUNA_PRIM_SPECULAR) {
      double c[3][3];

      if (f & LAGUNA_PRIM_ALPHA)
         *w++ = 0;
      if (f & LAGUNA_PRIM_GOURAUD) {
         for (i = 0; i < 3; i++) {
            c[i][0] = v[i]->sr;
            c[i][1] = v[i]->sg;
            c[i][2] = v[i]->sb;
         }
         w = lg_emit_rgb(w, &p, (const double (*)[3]) c, 0.0);
      } else {
         w[0] = lg_fix(vc->sr);
         w[1] = lg_fix(vc->sg);
         w[2] = lg_fix(vc->sb);
         for (i = 3; i < 9; i++)
            w[i] = 0;
         w += 9;
      }
   }

   out[0] = LAGUNA_PRIM_TRIANGLE | f | lg_words(f);
   return 1 + lg_words(f);
}

/*
 * Line from the upper end (the first one on a horizontal line), dy >= |dx|
 * is y major; trunc(length) steps, gradients per unit of the major axis.
 * Perspective texturing is the HAL's quadratic forward difference through
 * both ends and the midpoint (CLVMD3D line setup, run-tri.py --prim).
 */
unsigned
lg_setup_line(const struct lg_setup *s, const struct lg_vtx *va,
              const struct lg_vtx *vb, uint32_t *out)
{
   const uint32_t f = s->flags & LG_LINE_FLAGS;
   const uint32_t alpha = !!(f & LAGUNA_PRIM_ALPHA);
   const struct lg_vtx *p = vb->y < va->y ? vb : va;
   const struct lg_vtx *q = vb->y < va->y ? va : vb;
   const double dx = q->x - p->x, dy = q->y - p->y;
   const int ymajor = dy >= fabs(dx);
   const double len = ymajor ? dy : fabs(dx);
   uint32_t *w = out + 1, n;
   double inv;

   if (!(len > 0.0) || len > 65535.0)
      return 0;
   inv = 1.0 / len;

   w[0] = lg_fix(p->x);
   w[1] = lg_fix(p->y);
   w[5] = ymajor ? lg_fix(dx * inv) : dx < 0.0 ? 0xffff0000 : 0x10000;
   w[6] = (uint32_t) len;
   w[7] = ymajor ? 0x10000 : lg_fix(dy * inv);
   if (f & LAGUNA_PRIM_GOURAUD) {
      w[2] = lg_fix(p->r);
      w[3] = lg_fix(p->g);
      w[4] = lg_fix(p->b);
      w[8] = lg_fix((q->r - p->r) * inv);
      w[9] = lg_fix((q->g - p->g) * inv);
      w[10] = lg_fix((q->b - p->b) * inv);
      w += 11;
   } else {
      w[2] = lg_fix(vb->r);
      w[3] = lg_fix(vb->g);
      w[4] = lg_fix(vb->b);
      w += 8;
   }

   if (f & LAGUNA_PRIM_Z) {
      w[0] = lg_ufix(p->z * 65536.0);
      w[1] = lg_fix((q->z - p->z) * inv * 65536.0);
      w += 2;
   }

   if (f & LAGUNA_PRIM_TEXTURE) {
      const double t0[2] = { p->v * s->tex_h, p->u * s->tex_w };
      const double t1[2] = { q->v * s->tex_h, q->u * s->tex_w };
      int i;

      for (i = 0; i < 2; i++)
         w[i] = lg_fix(t0[i]);
      if (f & LAGUNA_PRIM_PERSPECTIVE) {
         const double sw = p->rhw + q->rhw;

         for (i = 0; i < 2; i++) {
            const double m = sw > 0.0 ?
               (t0[i] * p->rhw + t1[i] * q->rhw) / sw : (t0[i] + t1[i]) * 0.5;
            const double c = 4.0 * (t1[i] + t0[i] - 2.0 * m) * inv * inv;

            w[2 + i] = lg_fix((t1[i] - t0[i]) * inv - c * (len - 1.0) * 0.5);
            w[4 + i] = lg_fix(c);
         }
         w += 6;
      } else {
         for (i = 0; i < 2; i++)
            w[2 + i] = lg_fix((t1[i] - t0[i]) * inv);
         w += 4;
      }
   }

   /* Alpha or fog factor, interpolated with flat shading too as in GL */
   if (alpha) {
      const double a0 = (f & LAGUNA_PRIM_BLEND) ? p->a : p->sa;
      const double a1 = (f & LAGUNA_PRIM_BLEND) ? q->a : q->sa;

      w[0] = lg_fix(a0);
      w[1] = lg_fix((a1 - a0) * inv);
      w[2] = 0;
      w += 3;
   }

   if (f & LAGUNA_PRIM_SPECULAR) {
      int i;

      if (alpha)
         *w++ = 0;
      if (f & LAGUNA_PRIM_GOURAUD) {
         w[0] = lg_fix(p->sr);
         w[1] = lg_fix(p->sg);
         w[2] = lg_fix(p->sb);
         w[3] = lg_fix((q->sr - p->sr) * inv);
         w[4] = lg_fix((q->sg - p->sg) * inv);
         w[5] = lg_fix((q->sb - p->sb) * inv);
      } else {
         w[0] = lg_fix(vb->sr);
         w[1] = lg_fix(vb->sg);
         w[2] = lg_fix(vb->sb);
         for (i = 3; i < 6; i++)
            w[i] = 0;
      }
      for (i = 6; i < 9; i++)
         w[i] = 0;
      w += 9;
   }

   n = w - out;
   out[0] = LAGUNA_PRIM_LINE | f | (n - 1);
   return n;
}

/*
 * The HAL biases the position by 0.5 - 2^-16, the engine truncates; the
 * blend header bit accompanies alpha and fog on points.
 */
unsigned
lg_setup_point(const struct lg_setup *s, const struct lg_vtx *v, uint32_t *out)
{
   uint32_t f = s->flags & LG_POINT_FLAGS;
   const uint32_t alpha = !!(f & LAGUNA_PRIM_ALPHA);
   uint32_t *w = out + 1, n;
   int i;

   w[0] = lg_fix(v->x + 0.5) - 1;
   w[1] = lg_fix(v->y + 0.5) - 1;
   w[2] = lg_fix(v->r);
   w[3] = lg_fix(v->g);
   w[4] = lg_fix(v->b);
   w += 5;

   if (f & LAGUNA_PRIM_Z)
      *w++ = lg_ufix(v->z * 65536.0);

   if (f & LAGUNA_PRIM_TEXTURE) {
      w[0] = lg_fix(v->v * s->tex_h);
      w[1] = lg_fix(v->u * s->tex_w);
      w += 2;
   }

   if (alpha) {
      w[0] = lg_fix((f & LAGUNA_PRIM_BLEND) ? v->a : v->sa);
      w[1] = 0;
      w[2] = 0;
      w += 3;
      f |= LAGUNA_PRIM_BLEND;
   }

   if (f & LAGUNA_PRIM_SPECULAR) {
      if (alpha)
         *w++ = 0;
      w[0] = lg_fix(v->sr);
      w[1] = lg_fix(v->sg);
      w[2] = lg_fix(v->sb);
      for (i = 3; i < 9; i++)
         w[i] = 0;
      w += 9;
   }

   n = w - out;
   out[0] = LAGUNA_PRIM_POINT | f | (n - 1);
   return n;
}

static void
lg_check_span(int64_t x, int64_t width, int right, int64_t *lo, int64_t *hi)
{
   const int64_t first = x >> 16, n = width >> 16 > 1 ? width >> 16 : 1;

   *lo = right ? first - n + 1 : first;
   *hi = right ? first : first + n - 1;
}

int
lg_setup_check(const uint32_t *pkt, unsigned height, int maxx)
{
   const uint32_t *w = pkt + 1;
   const int64_t xs = (int32_t) (w[0] << 4) >> 4, slope = (int32_t) w[5];
   const int32_t ys = (int32_t) w[1] >> 16;
   const uint32_t upper = w[6] & 0xffff, lower = w[6] >> 16;
   int64_t r[4], wd[4], lo, hi;
   int i, n = 2;

   if (ys < 0 || (uint64_t) ys + upper + 1 + lower > height)
      return 0;
   r[0] = 0;
   wd[0] = (int32_t) w[7];
   r[1] = upper;
   wd[1] = wd[0] + (int64_t) upper * (int32_t) w[9];
   if (lower) {
      r[2] = upper + 1;
      wd[2] = (int32_t) w[8];
      r[3] = upper + lower;
      wd[3] = wd[2] + (int64_t) (lower - 1) * (int32_t) w[10];
      n = 4;
   }
   for (i = 0; i < n; i++) {
      if (wd[i] < -0x10000)
         return 0;
      lg_check_span(xs + r[i] * slope, wd[i], w[0] >> 31, &lo, &hi);
      if (lo < 0 || hi > maxx)
         return 0;
   }
   return 1;
}

static int
lg_check_extent(int64_t xlo, int64_t xhi, int64_t ylo, int64_t yhi,
                unsigned height, int maxx)
{
   return (xlo >> 16) >= 0 && (xhi + 0xffff) >> 16 <= maxx &&
          (ylo >> 16) >= 0 && (yhi + 0xffff) >> 16 < (int64_t) height;
}

int
lg_setup_check_line(const uint32_t *pkt, unsigned height, int maxx)
{
   const uint32_t *w = pkt + 1;
   const int64_t x0 = (int32_t) w[0], y0 = (int32_t) w[1];
   const int64_t x1 = x0 + (int64_t) w[6] * (int32_t) w[5];
   const int64_t y1 = y0 + (int64_t) w[6] * (int32_t) w[7];

   return w[6] <= 4096 &&
          lg_check_extent(x0 < x1 ? x0 : x1, x0 < x1 ? x1 : x0,
                          y0 < y1 ? y0 : y1, y0 < y1 ? y1 : y0, height, maxx);
}

int
lg_setup_check_point(const uint32_t *pkt, unsigned height, int maxx)
{
   const int64_t x = (int32_t) pkt[1], y = (int32_t) pkt[2];

   return lg_check_extent(x, x, y, y, height, maxx);
}
