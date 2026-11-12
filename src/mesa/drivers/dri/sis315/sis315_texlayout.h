/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_texlayout.h
 * Morton ("swizzled") texture layout of the 310 family, as the vendor
 * writes it (sisgl DoTexSwizzle, sisdx32 sub_baa729e0, docs/sis315
 * TILING-NOTES "Texture swizzle").  Elements are texels or DXT 4x4 blocks;
 * with m = log2 of the short side, x bits go to the even and y bits to the
 * odd index bits inside 2^m x 2^m squares, the squares follow each other
 * along the long axis.  Power of two sizes only, no pitch.
 */

#ifndef SIS315_TEXLAYOUT_H
#define SIS315_TEXLAYOUT_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* D3D HAL limit: only levels below 2048 in both dimensions are swizzled */
#define SIS315_SWZ_MAX_SIZE	2048u

/* Bit k of v to bit 2k, 16 bits */
static inline uint32_t
sis315_swz_spread(uint32_t v)
{
   v &= 0xffff;
   v = (v | (v << 8)) & 0x00ff00ffu;
   v = (v | (v << 4)) & 0x0f0f0f0fu;
   v = (v | (v << 2)) & 0x33333333u;
   v = (v | (v << 1)) & 0x55555555u;
   return v;
}

static inline bool
sis315_swz_pot(unsigned v)
{
   return v && !(v & (v - 1));
}

/* m of a w x h power of two element grid */
static inline unsigned
sis315_swz_log2_min(unsigned w, unsigned h)
{
   return __builtin_ctz(w < h ? w : h);
}

/* Element index of x, y (x < w, y < h); one of x >> m, y >> m is 0 */
static inline uint32_t
sis315_swz_index(uint32_t x, uint32_t y, unsigned m)
{
   const uint32_t mask = (1u << m) - 1;

   return sis315_swz_spread(x & mask) | sis315_swz_spread(y & mask) << 1 |
          ((x | y) >> m) << 2 * m;
}

/*
 * Linear w x h element rows (src_stride bytes apart) into the Morton layout
 * at dst; swap 2 / 4 reverses the bytes of each texel (big-endian hosts),
 * 0 copies elements as they are.
 */
static inline void
sis315_swizzle_level(uint8_t *dst, const uint8_t *src, int src_stride,
                     unsigned w, unsigned h, unsigned elem, unsigned swap)
{
   const unsigned m = sis315_swz_log2_min(w, h);
   const uint32_t lomask = (1u << 2 * m) - 1;
   const uint32_t even = 0x55555555u & lomask;
   unsigned x, y;

   for (y = 0; y < h; y++, src += src_stride) {
      const uint32_t row = sis315_swz_index(0, y, m);
      const uint8_t *s = src;
      uint32_t lo = 0, hi = 0;

      for (x = 0; x < w; x++, s += elem) {
         uint8_t *d = dst + (size_t) (row | hi | lo) * elem;

         if (swap == 2) {
            d[0] = s[1];
            d[1] = s[0];
         } else if (swap == 4) {
            d[0] = s[3];
            d[1] = s[2];
            d[2] = s[1];
            d[3] = s[0];
         } else {
            memcpy(d, s, elem);
         }

         /* Morton increment of the even bits, carry into the next square */
         lo = ((lo | (~even & lomask)) + 1) & even;
         if (!lo)
            hi += 1u << 2 * m;
      }
   }
}

#endif
