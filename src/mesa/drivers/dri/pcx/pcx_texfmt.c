/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pcx_texfmt.c
 * Twiddled texture maps (Source/txmops.c, Source/texapi.c layouts).
 */

#include <math.h>
#include <string.h>
#include "pcx_texfmt.h"

void
pcx_tex_layout(struct pcx_texlayout *l, unsigned log2, bool mipmap,
               enum pcx_texfmt fmt)
{
   const uint32_t n2 = 1u << (2 * log2);
   unsigned i;

   memset(l, 0, sizeof(*l));
   l->log2 = log2;
   l->fmt = fmt;
   l->mipmap = mipmap && fmt != PCX_TF_332;
   if (!l->mipmap) {
      l->span = fmt == PCX_TF_332 ? n2 / 2 : n2;
      return;
   }
   for (i = 0; i <= log2; i++) {
      l->level_off[i] = PCX_MIP_ALIGN_U16 + pcx_map_offset[i];
      l->level_bank[i] = i & 1;
   }
   l->span = PCX_MIP_ALIGN_U16 + pcx_map_offset[log2] + n2;
}

uint32_t
pcx_tex_control(const struct pcx_texlayout *l, uint32_t base_u16)
{
   uint32_t w = ((l->log2 - PCX_MIN_TEX_LOG2) << PCX_TEX_SIZE_SHIFT);

   if (l->fmt != PCX_TF_332)
      w |= PCX_TEX_16BIT;
   if (l->fmt == PCX_TF_4444 || l->fmt == PCX_TF_444)
      w |= PCX_TEX_4444;
   if (l->mipmap) {
      w |= PCX_TEX_MIPMAPPED;
      base_u16 += PCX_MIP_ALIGN_U16;
   }
   return w | (base_u16 & PCX_TEX_ADDR_MASK);
}

/* spread[x]: the bits of x at the even positions */
static uint16_t spread[256];

static void
init_spread(void)
{
   unsigned x, i;

   for (x = 0; x < 256; x++) {
      uint16_t r = 0;

      for (i = 0; i < 8; i++)
         r |= ((x >> i) & 1u) << (2 * i);
      spread[x] = r;
   }
}

/* Twid(): x in the odd bits, y in the even bits */
uint32_t
pcx_twiddle(unsigned x, unsigned y)
{
   if (!spread[1])
      init_spread();
   return ((uint32_t) spread[x & 0xff] << 1) | spread[y & 0xff];
}

/* Map coordinate to image coordinate for one direction */
static inline int
place(unsigned mode, unsigned X, unsigned w, unsigned n)
{
   unsigned x;

   switch (mode) {
   case PCX_PLACE_MIRROR:
      x = X % (2 * w);
      return x < w ? (int) x : (int) (2 * w - 1 - x);
   case PCX_PLACE_EDGE:
      if (X < w)
         return X;
      return X < w + (n - w) / 2 ? (int) w - 1 : 0;
   case PCX_PLACE_BORDER:
      return X < w ? (int) X : -1;
   case PCX_PLACE_EDGE_HALF:
      if (X < w)
         return X;
      return X < w + (n - w) / 2 ? -2 - (int) (w - 1) : -2;
   default:
      return X % w;
   }
}

static inline void
modify(uint8_t c[4], enum pcx_texmod mod, uint8_t ref)
{
   unsigned m = c[0] > c[1] ? c[0] : c[1];

   m = m > c[2] ? m : c[2];
   switch (mod) {
   case PCX_TEXMOD_ADD:
   case PCX_TEXMOD_ADD_ALPHA:
      if (m) {
         c[0] = (c[0] * 255 + m / 2) / m;
         c[1] = (c[1] * 255 + m / 2) / m;
         c[2] = (c[2] * 255 + m / 2) / m;
      }
      c[3] = mod == PCX_TEXMOD_ADD ? m : (m * c[3] + 127) / 255;
      break;
   case PCX_TEXMOD_MODULATE:
      c[3] = 255 - ((c[0] * 77 + c[1] * 150 + c[2] * 29) >> 8);
      c[0] = c[1] = c[2] = 0;
      break;
   case PCX_TEXMOD_MODULATE_INV:
      c[3] = (c[0] * 77 + c[1] * 150 + c[2] * 29) >> 8;
      c[0] = c[1] = c[2] = 0;
      break;
   case PCX_TEXMOD_UNPREMUL:
      if (c[3]) {
         unsigned i;

         for (i = 0; i < 3; i++) {
            const unsigned v = (c[i] * 255 + c[3] / 2) / c[3];

            c[i] = v > 255 ? 255 : v;
         }
      }
      break;
   case PCX_TEXMOD_ATEST:
      if (c[3] < ref)
         c[3] = 0;
      break;
   case PCX_TEXMOD_ATEST_OPAQUE:
      c[3] = c[3] < ref ? 0 : 255;
      break;
   default:
      break;
   }
}

static inline uint16_t
texel(const uint8_t *c, enum pcx_texfmt fmt)
{
   switch (fmt) {
   case PCX_TF_4444:
      return ((15 - (c[3] >> 4)) << 12) | ((c[0] >> 4) << 8) |
             ((c[1] >> 4) << 4) | (c[2] >> 4);
   case PCX_TF_444:
      return ((c[0] >> 4) << 8) | ((c[1] >> 4) << 4) | (c[2] >> 4);
   case PCX_TF_1555:
      return (c[3] < 128 ? 0x8000 : 0) | ((c[0] >> 3) << 10) |
             ((c[1] >> 3) << 5) | (c[2] >> 3);
   case PCX_TF_332:
      return (c[0] & 0xe0) | ((c[1] >> 3) & 0x1c) | (c[2] >> 6);
   default:
      return ((c[0] >> 3) << 10) | ((c[1] >> 3) << 5) | (c[2] >> 3);
   }
}

void
pcx_tex_build_level(const struct pcx_texplace *pl, const uint8_t *rgba,
                    unsigned stride, enum pcx_texfmt fmt, enum pcx_texmod mod,
                    uint8_t ref, uint16_t *out)
{
   const unsigned n = pl->n;
   unsigned X, Y;

   if (fmt == PCX_TF_332)
      memset(out, 0, (size_t) n * n);
   for (Y = 0; Y < n; Y++) {
      const int y = place(pl->place_t, Y, pl->h, n);

      for (X = 0; X < n; X++) {
         const int x = place(pl->place_s, X, pl->w, n);
         uint8_t c[4];

         if (x == -1 || y == -1) {
            memcpy(c, &pl->border, 4);
         } else if (x < -1 || y < -1) {
            /* GL_CLAMP pad: the clamped edge texel half way to the border */
            const int ex = x < -1 ? -2 - x : x, ey = y < -1 ? -2 - y : y;
            const uint8_t *e = rgba + (size_t) ey * stride + 4 * ex;
            const uint8_t *bc = (const uint8_t *) &pl->border;
            unsigned k;

            for (k = 0; k < 4; k++)
               c[k] = (e[k] + bc[k] + 1) >> 1;
         } else {
            memcpy(c, rgba + (size_t) y * stride + 4 * x, 4);
         }
         modify(c, mod, ref);
         if (fmt == PCX_TF_332) {
            uint16_t *w = &out[pcx_twiddle(X >> 1, Y)];

            *w |= (X & 1) ? texel(c, fmt) : texel(c, fmt) << 8;
         } else {
            out[pcx_twiddle(X, Y)] = texel(c, fmt);
         }
      }
   }
}

void
pcx_tex_build_block(const uint8_t *rgba, unsigned stride, unsigned b,
                    enum pcx_texfmt fmt, enum pcx_texmod mod, uint8_t ref,
                    bool white, uint16_t *out)
{
   unsigned x, y;

   for (y = 0; y < b; y++)
      for (x = 0; x < b; x++) {
         uint8_t c[4];

         memcpy(c, rgba + (size_t) y * stride + 4 * x, 4);
         if (white)
            c[0] = c[1] = c[2] = 255;
         modify(c, mod, ref);
         out[pcx_twiddle(x, y)] = texel(c, fmt);
      }
}

void
pcx_tex_pack_dwords(const uint16_t *words, unsigned count, uint32_t *dst)
{
   unsigned i;

   for (i = 0; i + 1 < count; i += 2)
      dst[i >> 1] = pcx_le32(((uint32_t) words[i] << 16) | words[i + 1]);
   if (count & 1)
      dst[count >> 1] = pcx_le32((uint32_t) words[count - 1] << 16);
}

void
pcx_tex_box(const uint8_t *src, unsigned w, unsigned h, unsigned stride,
            uint8_t *dst)
{
   const unsigned dw = w > 1 ? w / 2 : 1, dh = h > 1 ? h / 2 : 1;
   const unsigned sx = w > 1, sy = h > 1;
   unsigned x, y, i;

   for (y = 0; y < dh; y++) {
      const uint8_t *r0 = src + (size_t) (y << sy) * stride;
      const uint8_t *r1 = r0 + (sy ? stride : 0);

      for (x = 0; x < dw; x++) {
         const unsigned a = (x << sx) * 4, b = a + (sx ? 4 : 0);

         for (i = 0; i < 4; i++)
            dst[(y * dw + x) * 4 + i] =
               (r0[a + i] + r0[b + i] + r1[a + i] + r1[b + i] + 2) >> 2;
      }
   }
}

void
pcx_tex_resample(const uint8_t *src, unsigned w, unsigned h, unsigned stride,
                 uint8_t *dst, unsigned dw, unsigned dh)
{
   unsigned x, y, i;

   for (y = 0; y < dh; y++) {
      const float fy = fmaxf((y + 0.5f) * h / dh - 0.5f, 0.0f);
      const unsigned y0 = (unsigned) fy, y1 = y0 + 1 < h ? y0 + 1 : y0;
      const unsigned wy = (unsigned) ((fy - y0) * 256.0f);

      for (x = 0; x < dw; x++) {
         const float fx = fmaxf((x + 0.5f) * w / dw - 0.5f, 0.0f);
         const unsigned x0 = (unsigned) fx, x1 = x0 + 1 < w ? x0 + 1 : x0;
         const unsigned wx = (unsigned) ((fx - x0) * 256.0f);
         const uint8_t *a = src + (size_t) y0 * stride + 4 * x0;
         const uint8_t *b = src + (size_t) y0 * stride + 4 * x1;
         const uint8_t *c = src + (size_t) y1 * stride + 4 * x0;
         const uint8_t *d = src + (size_t) y1 * stride + 4 * x1;

         for (i = 0; i < 4; i++) {
            const unsigned t = a[i] * (256 - wx) + b[i] * wx;
            const unsigned u = c[i] * (256 - wx) + d[i] * wx;

            dst[((size_t) y * dw + x) * 4 + i] = (t * (256 - wy) + u * wy + 32768) >> 16;
         }
      }
   }
}
