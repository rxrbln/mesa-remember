/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 *
 * PackTSPSmoothGetI, the smooth shading clipper, the shared exponent and
 * MIP-map coefficient packing follow Source/dshade.c and Source/dtex.c:
 * Copyright 1995-2022 Imagination Technologies, MIT license.
 */

/**
 * \file pcx_tsp.c
 * TSP parameter blocks: flat, flat highlight, smooth (shared hue and an
 * intensity plane), textured with the shared exponent, MIP-map
 * coefficient, and the extra pass blocks (vertex fog, smooth highlight).
 */

#include <math.h>
#include "pcx_scene.h"

#define MIN2(a, b) ((a) < (b) ? (a) : (b))

/* Source/dshade.c */
#define DOWNGRADE_TO_FLAT	0.375f
#define INTENSITY_OVERFLOW	0.21875f
#define SMALL_FLOAT_VALUE	1.0e-20f

#define GET_R(c)	(((c) >> 16) & 0xff)
#define GET_G(c)	(((c) >> 8) & 0xff)
#define GET_B(c)	((c) & 0xff)

unsigned
pcx_tsp_dwords(const struct pcx_state *st)
{
   switch (st->kind) {
   case PCX_K_FLAT:
      return st->highlight ? 4 : 2;
   case PCX_K_SMOOTH:
      return st->vset ? 6 : 4;
   case PCX_K_TEX:
      return st->highlight ? 10 : 8;
   default:
      return (st->vset ? 12 : 10) + (st->highlight ? 2 : 0);
   }
}

/* The flat highlight word serves a textured object with one specular colour */
bool
pcx_spec_const(const struct pcx_setup *t)
{
   return !(((t->v[0]->spec ^ t->v[1]->spec) | (t->v[0]->spec ^ t->v[2]->spec)) & 0xffffff);
}

/* AVERAGE_RBG_TO_555_TOP (Source/sglmacro.h) */
uint32_t
pcx_avg_555_top(uint32_t c0, uint32_t c1, uint32_t c2)
{
   uint32_t rb = c0, gt = c0 & 0xff00ff00u;

   rb += c1;
   gt += c1 & 0xff00ff00u;
   rb += c2;
   gt += c2 & 0xff00ff00u;
   rb -= gt;
   gt *= 85 * 4;
   rb *= 42;
   return (rb & 0x7c000000u) | (gt & 0x03e00000u) | ((rb & 0xf800u) << 6);
}

/*
 * PackTSPSmoothGetI (Source/dshade.c): one 555 colour of the summed hue,
 * scaled to the brightest channel, and three intensities: inten[0] and
 * inten[1] the deltas of vertices 0 and 1 to vertex 2 (times 1/det),
 * inten[2] the absolute intensity of vertex 0
 */
uint32_t
pcx_smooth_get_i(uint32_t c0, uint32_t c1, uint32_t c2, float inv_det,
                 float inten[3])
{
   int rt, gt, bt, i0, i1, i2, n, total, scale;
   float largest, iscale, isd;

   rt = GET_R(c0);
   gt = GET_G(c0);
   bt = GET_B(c0);
   i0 = rt + gt + bt;
   i1 = GET_R(c1);
   rt += i1;
   n = GET_G(c1);
   gt += n;
   i1 += n;
   n = GET_B(c1);
   bt += n;
   i1 += n;
   i2 = GET_R(c2);
   rt += i2;
   n = GET_G(c2);
   gt += n;
   i2 += n;
   n = GET_B(c2);
   bt += n;
   i2 += n;

   if (rt > gt)
      largest = rt > bt ? rt : bt;
   else if (gt > bt)
      largest = gt;
   else if (bt > 0)
      largest = bt;
   else {
      inten[0] = inten[1] = inten[2] = 0.0f;
      return 0;
   }

   total = rt + gt + bt;
   scale = pcx_trunci((256.0f * 255.0f) / largest);
   iscale = largest * (1.0f / 255.0f) / (float) total;

   rt = (scale * rt) >> 1;
   gt = (scale * gt) >> 6;
   bt = (scale * bt) >> 11;

   isd = iscale * inv_det;
   inten[0] = (float) (i0 - i2) * isd;
   inten[1] = (float) (i1 - i2) * isd;
   inten[2] = (float) i0 * iscale;
   return (rt & (0x1f << 10)) | (gt & (0x1f << 5)) | bt;
}

/*
 * Colours that no shared hue represents: the largest per channel
 * difference of the chromaticities above 1/8 (black vertices carry none)
 */
bool
pcx_hue_differs(uint32_t c0, uint32_t c1, uint32_t c2)
{
   const uint32_t c[3] = { c0, c1, c2 };
   float h[3][3];
   unsigned i, j, k, n = 0;

   for (i = 0; i < 3; i++) {
      const int r = GET_R(c[i]), g = GET_G(c[i]), b = GET_B(c[i]);
      const int sum = r + g + b;

      if (sum < 24)
         continue;
      h[n][0] = (float) r / sum;
      h[n][1] = (float) g / sum;
      h[n][2] = (float) b / sum;
      n++;
   }
   for (i = 0; i < n; i++)
      for (j = i + 1; j < n; j++)
         for (k = 0; k < 3; k++)
            if (fabsf(h[i][k] - h[j][k]) > 0.125f)
               return true;
   return false;
}

/* SmoothShadingClipper (Source/dshade.c): an on screen representative point */
static void
smooth_clip(int *px, int *py, float *pbase, float t1, float t2)
{
   int x = *px, y = *py;
   float base = *pbase;

   if (y < 0) {
      base -= t1 * y;
      y = 0;
   } else if (y > 1023) {
      base += t1 * (1023 - y);
      y = 1023;
   }
   if (x < 0) {
      base -= t2 * x;
      x = 0;
   } else if (x > 1023) {
      base += t2 * (1023 - x);
      x = 1023;
   }
   if (fabsf(base) > 1.0f) {
      const float target = base < 0.0f ? -1.0f : 1.0f;
      float end;

      if (fabsf(t1) >= 1.0e-20f) {
         end = (target - base) / t1 + y;
         if (end < 0) {
            base -= y * t1;
            y = 0;
         } else if (end > 1023) {
            base += (1023 - y) * t1;
            y = 1023;
         } else {
            *px = x;
            *py = pcx_trunci(end);
            *pbase = target;
            return;
         }
      }
      if (fabsf(t2) >= 1.0e-20f) {
         end = (target - base) / t2 + x;
         if (end < 0) {
            base -= x * t2;
            x = 0;
         } else if (end > 1023) {
            base += (1023 - x) * t2;
            x = 1023;
         } else {
            *px = pcx_trunci(end);
            *py = y;
            *pbase = target;
            return;
         }
      }
      base = base < -1.0f ? -1.0f : 1.0f;
   }
   *px = x;
   *py = y;
   *pbase = base;
}

/* ConvertIntensitiesToFixedPoint: base 2.14, gradients 16.16 */
static inline void
smooth_fixed(float base, float t1, float t2, uint32_t out[2])
{
   out[0] = (uint32_t) (int32_t) lrintf(base * 16384.0f) & 0xffff;
   out[1] = ((uint32_t) (int32_t) lrintf(t2 * 65536.0f) & 0xffff) |
            ((uint32_t) (int32_t) lrintf(t1 * 65536.0f) << 16);
}

/*
 * Smooth shading words: the representative point, then base intensity
 * with the 555 colour and the two gradients; small or overflowing
 * triangles get the average colour at a constant intensity (PackTSPSmooth)
 */
static void
pack_smooth(const struct pcx_setup *t, uint32_t c0, uint32_t c1, uint32_t c2,
            uint32_t *rep, uint32_t *s1, uint32_t *s2)
{
   float inten[3], t1, t2, base;
   uint32_t col16, fx[2];
   int nx, ny;

   if (t->inv_det > DOWNGRADE_TO_FLAT)
      goto flat;

   col16 = pcx_smooth_get_i(c0, c1, c2, t->inv_det, inten);
   t2 = t->adj[0][0] * inten[0] + t->adj[0][1] * inten[1];
   t1 = t->adj[1][0] * inten[0] + t->adj[1][1] * inten[1];
   if (fabsf(t1) > INTENSITY_OVERFLOW || fabsf(t2) > INTENSITY_OVERFLOW)
      goto flat;

   /* intensity at the pixel the point names, the planes are sampled at -0.5 */
   nx = pcx_floori(pcx_maxf(pcx_minf(t->x[0] + 0.5f, 65536.0f), -65536.0f));
   ny = pcx_floori(pcx_maxf(pcx_minf(t->y[0] + 0.5f, 65536.0f), -65536.0f));
   base = inten[2] + t2 * (nx - t->x[0]) + t1 * (ny - t->y[0]);
   if (((nx | ny) & ~1023) || fabsf(base) > 1.0f)
      smooth_clip(&nx, &ny, &base, t1, t2);

   smooth_fixed(base, t1, t2, fx);
   *rep = (uint32_t) ny | ((uint32_t) nx << 16);
   *s1 = fx[0] | (col16 << 16);
   *s2 = fx[1];
   return;

flat:
   *rep = 0;
   *s1 = 0x4000 | pcx_avg_555_top(c0, c1, c2);
   *s2 = 0;
}

/* IMPLEMENT_HIGHLIGHT: 555 at bits 30:16 */
static inline uint32_t
highlight_word(uint32_t h)
{
   return ((h << 7) & 0x7c000000u) | ((h << 10) & 0x03e00000u) |
          ((h << 13) & 0x001f0000u);
}

/* IMPLEMENT_AVG_VERTEX_TRANS: average alpha, inverted into bits 16:13 */
static inline uint32_t
avg_vertex_trans(uint32_t c0, uint32_t c1, uint32_t c2)
{
   uint32_t a = (c0 >> 24) + (c1 >> 24) + (c2 >> 24);

   a *= 2 * 85;
   a &= 0xf << PCX_TSP_GTRANS_SHIFT;
   return (0xfu << PCX_TSP_GTRANS_SHIFT) - a;
}

static inline unsigned
max3(unsigned a, unsigned b, unsigned c)
{
   unsigned m = a > b ? a : b;

   return m > c ? m : c;
}

static inline uint32_t
max_channel(uint32_t c)
{
   return max3(GET_R(c), GET_G(c), GET_B(c));
}

/* Per channel saturating sum of the rgb of b into a */
static inline uint32_t
sat_add(uint32_t a, uint32_t b)
{
   uint32_t r = a & 0xff000000u;
   unsigned i;

   for (i = 0; i < 24; i += 8) {
      const unsigned c = ((a >> i) & 0xff) + ((b >> i) & 0xff);

      r |= (c > 255 ? 255u : c) << i;
   }
   return r;
}

/* Colour scaled by 255 / m (additive approximation) */
static inline uint32_t
normalise(uint32_t c, unsigned m)
{
   unsigned r, g, b;

   if (!m)
      return c & 0xff000000u;
   r = MIN2((GET_R(c) * 255 + m / 2) / m, 255);
   g = MIN2((GET_G(c) * 255 + m / 2) / m, 255);
   b = MIN2((GET_B(c) * 255 + m / 2) / m, 255);
   return (c & 0xff000000u) | (r << 16) | (g << 8) | b;
}

/*
 * Texture forms a..f over p..r with the shared exponent, the pmip word,
 * in words 2..7 (PackTSPTex / PackTSPMipMapTex); returns the exponent
 */
static unsigned
pack_tex(const struct pcx_state *st, const struct pcx_setup *t,
         const float U[3], const float V[3], const float W[3], uint32_t texword,
         bool mipmap, uint32_t *out)
{
   const float (*adj)[3] = t->adj;
   float a, b, c, d, e, f, p, q, r, off0, off1, lt, lb, comp = 0.0f;
   int exp;
   union { float f; int32_t l; } te;

   off0 = U[0] - U[2];
   off1 = U[1] - U[2];
   a = adj[0][0] * off0 + adj[0][1] * off1;
   b = adj[1][0] * off0 + adj[1][1] * off1;
   c = adj[2][0] * U[0] + adj[2][1] * U[1] + adj[2][2] * U[2];
   off0 = V[0] - V[2];
   off1 = V[1] - V[2];
   d = adj[0][0] * off0 + adj[0][1] * off1;
   e = adj[1][0] * off0 + adj[1][1] * off1;
   f = adj[2][0] * V[0] + adj[2][1] * V[1] + adj[2][2] * V[2];
   off0 = W[0] - W[2];
   off1 = W[1] - W[2];
   p = adj[0][0] * off0 + adj[0][1] * off1;
   q = adj[1][0] * off0 + adj[1][1] * off1;
   r = adj[2][0] * W[0] + adj[2][1] * W[1] + adj[2][2] * W[2];

   if (mipmap) {
      /*
       * The hardware divides a per object constant by W^2: GL's derivative
       * numerators at the centroid (the vendor's: at the screen origin)
       */
      const float k = st->lod_centroid ? 1.0f / 3.0f : 0.0f;
      const float xc = (t->x[0] + t->x[1] + t->x[2]) * k;
      const float yc = (t->y[0] + t->y[1] + t->y[2]) * k;
      float dudx = fabsf(a * r - p * c + (a * q - p * b) * yc);
      float dvdx = fabsf(d * r - p * f + (d * q - p * e) * yc);
      float dudy = fabsf(b * r - q * c + (b * p - q * a) * xc);
      float dvdy = fabsf(e * r - q * f + (e * p - q * d) * xc);
      float ax, ay;

      ax = dudx < dvdx ? (1.0f - 0.585786f) * dudx + dvdx :
                         dudx + (1.0f - 0.585786f) * dvdx;
      ay = dudy < dvdy ? (1.0f - 0.585786f) * dudy + dvdy :
                         dudy + (1.0f - 0.585786f) * dvdy;
      comp = ax > ay ? ax : ay;
   }

   c *= 1.0f / PCX_CAMERA_SCALE;
   f *= 1.0f / PCX_CAMERA_SCALE;
   r *= 1.0f / PCX_CAMERA_SCALE;

   lt = SMALL_FLOAT_VALUE;
   lt = pcx_maxf(lt, fabsf(a));
   lt = pcx_maxf(lt, fabsf(b));
   lt = pcx_maxf(lt, fabsf(c));
   lt = pcx_maxf(lt, fabsf(d));
   lt = pcx_maxf(lt, fabsf(e));
   lt = pcx_maxf(lt, fabsf(f));
   lb = pcx_maxf(fabsf(p), pcx_maxf(fabsf(q), fabsf(r)));

   lt = 1.0f / lt;
   te.f = lb * lt;
   exp = 126 - ((te.l >> 23) & 0xff);
   lt *= 32767.0f;
   a *= lt;
   b *= lt;
   c *= lt;
   d *= lt;
   e *= lt;
   f *= lt;
   if (exp > -127 && exp < 128) {
      te.l = (exp + 127) << 23;
      lt *= te.f;
   } else {
      lt *= ldexpf(1.0f, exp);
   }
   p *= lt;
   q *= lt;
   r *= lt;

   int32_t ia = pcx_trunci(a), ib = pcx_trunci(b), ic = pcx_trunci(c);
   int32_t id = pcx_trunci(d), ie = pcx_trunci(e), iff = pcx_trunci(f);
   int32_t ip = pcx_trunci(p), iq = pcx_trunci(q), ir = pcx_trunci(r);
   uint32_t pmip = 0;

   if (mipmap) {
      union { float f; int32_t l; } mm = { .f = comp * lt * lt };
      int mant = ((mm.l >> 16) & 0x7f) + 128;
      int mexp = (mm.l >> 23) - 126 + st->mip_bias;

      if (exp > 15)
         mexp -= (exp - 15) << 1;
      mexp = mexp < 0 ? 0 : mexp > 63 ? 63 : mexp;
      pmip = ((uint32_t) mant << PCX_TSP_PMIP_M_SHIFT) |
             ((uint32_t) mexp << PCX_TSP_PMIP_E_SHIFT);
   }
   if (exp > 15) {
      ip >>= exp - 15;
      iq >>= exp - 15;
      ir >>= exp - 15;
      exp = 15;
   } else if (exp < 0) {
      ia >>= -exp;
      ib >>= -exp;
      ic >>= -exp;
      id >>= -exp;
      ie >>= -exp;
      iff >>= -exp;
      exp = 0;
   }

   out[2] = pcx_le32(pmip | ((uint32_t) ir & 0xffff));
   out[3] = pcx_le32(((uint32_t) iq << 16) | ((uint32_t) ip & 0xffff));
   out[4] = pcx_le32((texword << 16) | ((uint32_t) ic & 0xffff));
   out[5] = pcx_le32(((uint32_t) ib << 16) | ((uint32_t) ia & 0xffff));
   out[6] = pcx_le32((texword & 0xffff0000u) | ((uint32_t) iff & 0xffff));
   out[7] = pcx_le32(((uint32_t) ie << 16) | ((uint32_t) id & 0xffff));
   return exp;
}

static inline float
rebase_of(const struct pcx_state *st, const struct pcx_vert *const *v, bool tc,
          float scale, float off)
{
   const unsigned mode = tc ? st->rebase_t : st->rebase_s;
   float m, k;
   unsigned i;

   if (!mode)
      return 0.0f;
   m = HUGE_VALF;
   for (i = 0; i < 3; i++) {
      const float c = tc ? v[i]->t : v[i]->s;
      const float x = (!st->proj || v[i]->q == 1.0f ? c : c / v[i]->q) * scale + off;

      m = pcx_minf(m, x);
   }
   k = floorf(m);
   if (mode == 2)
      k = 2.0f * floorf(0.5f * m);
   return k;
}

/* Per vertex u / w, v / w, q / w in texels of the map size (dtex.c) */
static void
tex_coords(const struct pcx_state *st, const struct pcx_setup *t,
           float U[3], float V[3], float W[3])
{
   const float hs = st->half_texel / st->tex_size;
   const float ks = rebase_of(st, t->v, false, st->us, st->uo);
   const float kt = rebase_of(st, t->v, true, st->vs, st->vo);
   const float its = 1.0f / st->tex_size;
   unsigned i;

   for (i = 0; i < 3; i++) {
      const struct pcx_vert *v = t->v[i];
      const float q = st->proj ? v->q : 1.0f;

      U[i] = (v->s * st->us + (st->uo - hs - ks) * q) * v->rhw;
      V[i] = (v->t * st->vs + (st->vo - hs - kt) * q) * v->rhw;
      W[i] = q * v->rhw * its;
   }
}

void
pcx_tsp_pack(const struct pcx_state *st, const struct pcx_setup *t,
             uint32_t *out)
{
   uint32_t ctrl = st->ctrl, col = t->color;
   uint32_t c0 = t->v[0]->color, c1 = t->v[1]->color, c2 = t->v[2]->color;
   bool smooth = st->kind == PCX_K_SMOOTH || st->kind == PCX_K_TEX_SMOOTH;
   unsigned kind = st->kind;
   uint32_t rep = 0, s1 = 0, s2 = 0, shadow555 = 0, b1 = 0, b2 = 0;
   /* smooth textured specular: the flat word unless the highlight pass takes it */
   const bool hlw = st->highlight && (!st->hl_pass || st->kind != PCX_K_TEX_SMOOTH ||
                                      pcx_spec_const(t));

   if (st->white) {
      c0 = (c0 & 0xff000000u) | 0xffffffu;
      c1 = (c1 & 0xff000000u) | 0xffffffu;
      c2 = (c2 & 0xff000000u) | 0xffffffu;
      col = (col & 0xff000000u) | 0xffffffu;
   } else if (st->add_spec && smooth) {
      c0 = sat_add(c0, t->v[0]->spec);
      c1 = sat_add(c1, t->v[1]->spec);
      c2 = sat_add(c2, t->v[2]->spec);
   }
   /* one colour: the flat block keeps 8 bits per channel */
   if (smooth && c0 == c1 && c1 == c2 &&
       (!st->fold || (!((t->v[0]->spec ^ t->v[1]->spec) & 0xffffff) &&
                      !((t->v[0]->spec ^ t->v[2]->spec) & 0xffffff)))) {
      smooth = false;
      kind = kind == PCX_K_SMOOTH ? PCX_K_FLAT : PCX_K_TEX;
      col = c0;
   }

   switch (st->alpha) {
   case PCX_ALPHA_VERTEX:
      ctrl |= smooth ? avg_vertex_trans(c0, c1, c2) : avg_vertex_trans(col, col, col);
      break;
   case PCX_ALPHA_LUM:
   case PCX_ALPHA_LUM_A: {
      /* additive: dst (1 - o) + rgb / o * o with the opacity o of the brightest channel */
      const unsigned m = smooth ? max3(max_channel(c0), max_channel(c1),
                                       max_channel(c2)) : max_channel(col);
      const unsigned a = st->alpha == PCX_ALPHA_LUM ? 255 :
                         smooth ? ((c0 >> 24) + (c1 >> 24) + (c2 >> 24)) / 3 : col >> 24;
      const unsigned o = (m * a + 127) / 255;

      ctrl |= (uint32_t) (15 - (o * 15 + 127) / 255) << PCX_TSP_GTRANS_SHIFT;
      col = normalise(col, m);
      c0 = normalise(c0, m);
      c1 = normalise(c1, m);
      c2 = normalise(c2, m);
      break;
   }
   case PCX_ALPHA_INVLUM:
   case PCX_ALPHA_LUM_DARK: {
      /* modulate: black over dst at the opacity 1 - luminance (or luminance) */
      const uint32_t c = smooth ? c0 : col;
      unsigned l = (GET_R(c) * 77 + GET_G(c) * 150 + GET_B(c) * 29) >> 8;

      if (st->alpha == PCX_ALPHA_LUM_DARK)
         l = 255 - l;
      ctrl |= (uint32_t) ((l * 15 + 127) / 255) << PCX_TSP_GTRANS_SHIFT;
      col = c0 = c1 = c2 = 0;
      smooth = false;
      kind = kind == PCX_K_TEX_SMOOTH ? PCX_K_TEX : kind;
      break;
   }
   case PCX_ALPHA_UNPREMUL: {
      const unsigned a = smooth ? ((c0 >> 24) + (c1 >> 24) + (c2 >> 24)) / 3 : col >> 24;

      ctrl |= (uint32_t) (15 - (a * 15 + 127) / 255) << PCX_TSP_GTRANS_SHIFT;
      col = normalise(col, a);
      c0 = normalise(c0, a);
      c1 = normalise(c1, a);
      c2 = normalise(c2, a);
      break;
   }
   default:
      ctrl |= (uint32_t) st->gtrans << PCX_TSP_GTRANS_SHIFT;
      break;
   }
   if (smooth)
      pack_smooth(t, c0, c1, c2, &rep, &s1, &s2);
   /*
    * Shadow / light volumes (MASK_SHADOW_FLAG): black base, the colour
    * added where the pixel is not in shadow (the 555 half of word 1, the
    * second smooth set); a folded lit pass keeps its ambient object's
    * colour (specular RGB) as the base: ambient + light outside, exact
    */
   if (st->vset) {
      ctrl |= PCX_TSP_SHADOW;
      if (!smooth) {
         shadow555 = ((GET_R(col) >> 3) << 10) | ((GET_G(col) >> 3) << 5) | (GET_B(col) >> 3);
         col = st->fold ? (col & 0xff000000u) | (t->spec & 0xffffffu) : col & 0xff000000u;
      } else if (st->fold) {
         uint32_t brep;

         pack_smooth(t, t->v[0]->spec, t->v[1]->spec, t->v[2]->spec, &brep, &b1, &b2);
         /* both sets share the reference pixel; else the base set is flat */
         if (brep != rep) {
            b1 = 0x4000 | pcx_avg_555_top(t->v[0]->spec, t->v[1]->spec, t->v[2]->spec);
            b2 = 0;
         }
      }
   }

   switch (kind) {
   case PCX_K_FLAT:
      out[0] = pcx_le32(ctrl | ((col >> 16) & 0xff) |
                        (st->highlight ? PCX_TSP_FLAT_HIGHLIGHT : 0));
      out[1] = pcx_le32((col << 16) | shadow555);
      if (st->highlight) {
         out[2] = pcx_le32(highlight_word(t->spec));
         out[3] = 0;
      }
      return;
   case PCX_K_SMOOTH:
      out[0] = pcx_le32(ctrl | PCX_TSP_SMOOTH);
      out[1] = pcx_le32(rep);
      if (st->vset) {
         out[2] = pcx_le32(b1);
         out[3] = pcx_le32(b2);
         out[4] = pcx_le32(s1);
         out[5] = pcx_le32(s2);
         return;
      }
      out[2] = pcx_le32(s1);
      out[3] = pcx_le32(s2);
      return;
   default:
      break;
   }

   unsigned exp = 0;

   if (st->const_uv) {
      out[2] = pcx_le32(1);
      out[3] = 0;
      out[4] = pcx_le32(st->texword << 16);
      out[5] = 0;
      out[6] = pcx_le32(st->texword & 0xffff0000u);
      out[7] = 0;
   } else {
      float U[3], V[3], W[3];

      tex_coords(st, t, U, V, W);
      exp = pack_tex(st, t, U, V, W, st->texword, st->mipmap, out);
   }

   if (kind == PCX_K_TEX_SMOOTH) {
      unsigned h = 10;

      out[0] = pcx_le32(ctrl | PCX_TSP_TEXTURE | PCX_TSP_SMOOTH |
                        (exp << PCX_TSP_EXP_SHIFT) | (hlw ? PCX_TSP_FLAT_HIGHLIGHT : 0));
      out[1] = pcx_le32(rep);
      if (st->vset) {
         out[8] = pcx_le32(b1);
         out[9] = pcx_le32(b2);
         out[10] = pcx_le32(s1);
         out[11] = pcx_le32(s2);
         h = 12;
      } else {
         out[8] = pcx_le32(s1);
         out[9] = pcx_le32(s2);
      }
      if (hlw) {
         out[h] = pcx_le32(highlight_word(t->spec));
         out[h + 1] = 0;
      }
      return;
   }
   out[0] = pcx_le32(ctrl | PCX_TSP_TEXTURE | (exp << PCX_TSP_EXP_SHIFT) |
                     ((col >> 16) & 0xff) | (hlw ? PCX_TSP_FLAT_HIGHLIGHT : 0));
   out[1] = pcx_le32((col << 16) | shadow555);
   if (hlw) {
      out[8] = pcx_le32(highlight_word(t->spec));
      out[9] = 0;
   }
}

/*
 * Extra pass block (vertex fog, smooth highlight; Source/dtex.c
 * 2409-2669): rgb blended over by the per vertex fraction k through the
 * 32 x 32 ramp, perspective correct, fog never applied twice
 */
void
pcx_tsp_pack_extra(const struct pcx_state *st, const struct pcx_setup *t,
                   uint32_t texword, uint32_t rgb, const float k[3],
                   uint32_t *out)
{
   struct pcx_state ramp = *st;
   float U[3], V[3], W[3];
   unsigned i, exp;

   ramp.mipmap = false;
   ramp.mip_bias = 0;
   for (i = 0; i < 3; i++) {
      const float rhw = t->v[i]->rhw;
      const float kk = k[i] < 0.0f ? 0.0f : k[i] > 1.0f ? 1.0f : k[i];

      U[i] = (kk * 31.0f + 0.5f - st->half_texel) * rhw;
      V[i] = (16.0f - st->half_texel) * rhw;
      W[i] = rhw;
   }
   exp = pack_tex(&ramp, t, U, V, W, texword, false, out);
   out[0] = pcx_le32(PCX_TSP_TEXTURE | PCX_TSP_TRANS | PCX_TSP_DISABLE_FOG |
                     (st->ctrl & PCX_TSP_BILINEAR) |
                     (exp << PCX_TSP_EXP_SHIFT) | ((rgb >> 16) & 0xff));
   out[1] = pcx_le32(rgb << 16);
}
