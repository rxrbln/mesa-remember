/*
 * Copyright 2026 René Rebe <rene@exactco.de>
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
 * \file verite_swap.h
 * Byte order of CPU accesses to video memory.
 *
 * The engine is big-endian: in a 32 bit engine word E the left pixel or
 * texel occupies the most significant bits.  The aperture presents E on the
 * (little-endian) PCI bus after the MemEndian swap of
 * VERITE_PARAM_APERTURE_SWAP; a big-endian host additionally sees the bus
 * word byte reversed in a 32 bit load.  All of these are byte permutations
 * of 32 bit words, so conversions between the host view of a mapping and a
 * native host array of pixels are byte permutations of 32 bit host values
 * as well.  Surfaces are 4 byte aligned with pitches of multiples of 4.
 */

#ifndef VERITE_SWAP_H
#define VERITE_SWAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "util/u_endian.h"

enum verite_perm_kind {
   VERITE_PERM_IDENTITY,
   VERITE_PERM_BSWAP32,
   VERITE_PERM_ROR16,
   VERITE_PERM_BSWAP16,		/* bytes swapped inside both half words */
   VERITE_PERM_GENERIC,
};

/* Byte i (bits 8i+7..8i) of the result is byte b[i] of the source */
struct verite_perm {
   uint8_t b[4];
   enum verite_perm_kind kind;
};

static inline void
verite_perm_classify(struct verite_perm *p)
{
   static const uint8_t ident[4] = { 0, 1, 2, 3 }, bswap[4] = { 3, 2, 1, 0 };
   static const uint8_t ror16[4] = { 2, 3, 0, 1 }, bswap16[4] = { 1, 0, 3, 2 };

   if (!memcmp(p->b, ident, 4))
      p->kind = VERITE_PERM_IDENTITY;
   else if (!memcmp(p->b, bswap, 4))
      p->kind = VERITE_PERM_BSWAP32;
   else if (!memcmp(p->b, ror16, 4))
      p->kind = VERITE_PERM_ROR16;
   else if (!memcmp(p->b, bswap16, 4))
      p->kind = VERITE_PERM_BSWAP16;
   else
      p->kind = VERITE_PERM_GENERIC;
}

static inline struct verite_perm
verite_perm_make(uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3)
{
   struct verite_perm p = { { b0, b1, b2, b3 }, VERITE_PERM_GENERIC };

   verite_perm_classify(&p);
   return p;
}

/* a after b */
static inline struct verite_perm
verite_perm_compose(struct verite_perm a, struct verite_perm b)
{
   struct verite_perm p;
   unsigned i;

   for (i = 0; i < 4; i++)
      p.b[i] = b.b[a.b[i]];
   verite_perm_classify(&p);
   return p;
}

static inline struct verite_perm
verite_perm_invert(struct verite_perm a)
{
   struct verite_perm p;
   unsigned i;

   for (i = 0; i < 4; i++)
      p.b[a.b[i]] = i;
   verite_perm_classify(&p);
   return p;
}

static inline uint32_t
verite_perm_word(const struct verite_perm *p, uint32_t v)
{
   switch (p->kind) {
   case VERITE_PERM_IDENTITY:
      return v;
   case VERITE_PERM_BSWAP32:
      return __builtin_bswap32(v);
   case VERITE_PERM_ROR16:
      return (v >> 16) | (v << 16);
   case VERITE_PERM_BSWAP16:
      return ((v & 0xff00ff00u) >> 8) | ((v & 0x00ff00ffu) << 8);
   default:
      return ((v >> (8 * p->b[0])) & 0xff) |
             ((v >> (8 * p->b[1])) & 0xff) << 8 |
             ((v >> (8 * p->b[2])) & 0xff) << 16 |
             ((v >> (8 * p->b[3])) & 0xff) << 24;
   }
}

/* Host 32 bit load of the aperture as a function of the engine word */
static inline struct verite_perm
verite_perm_aperture(unsigned mode)
{
   struct verite_perm bus;

   switch (mode) {
   case 1:
      bus = verite_perm_make(3, 2, 1, 0);
      break;
   case 2:
      bus = verite_perm_make(1, 0, 3, 2);
      break;
   case 3:
      bus = verite_perm_make(2, 3, 0, 1);
      break;
   default:
      bus = verite_perm_make(0, 1, 2, 3);
      break;
   }
   if (UTIL_ARCH_BIG_ENDIAN)
      bus = verite_perm_compose(verite_perm_make(3, 2, 1, 0), bus);
   return bus;
}

/* Host 32 bit value of a native host array of cpp byte elements */
static inline struct verite_perm
verite_perm_native(unsigned cpp)
{
   if (UTIL_ARCH_BIG_ENDIAN || cpp == 4)
      return verite_perm_make(0, 1, 2, 3);
   return cpp == 2 ? verite_perm_make(2, 3, 0, 1) : verite_perm_make(3, 2, 1, 0);
}

/* Native array to the host view of the aperture (inverse: view to native) */
static inline struct verite_perm
verite_perm_upload(unsigned cpp, unsigned aperture)
{
   return verite_perm_compose(verite_perm_aperture(aperture),
                              verite_perm_invert(verite_perm_native(cpp)));
}

/* Copy whole 32 bit words, bytes is a multiple of 4 */
static inline void
verite_copy_perm(void *dst, const void *src, size_t bytes,
                 const struct verite_perm *p)
{
   uint8_t *d = dst;
   const uint8_t *s = src;
   size_t i;

   if (p->kind == VERITE_PERM_IDENTITY) {
      memcpy(dst, src, bytes);
      return;
   }
   for (i = 0; i + 4 <= bytes; i += 4) {
      uint32_t v;

      memcpy(&v, s + i, 4);
      v = verite_perm_word(p, v);
      memcpy(d + i, &v, 4);
   }
}

#endif
