/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file lynx3d_texlayout.h
 * Texture memory layout (D3D-NOTES "Tiling", the kernel's
 * lynx3d_tex_extent): uncompressed levels in 16 byte x 8 row tiles, DXT
 * in 8x8 texel tiles of 2x2 blocks, both row major inside and between
 * tiles; the engine reads at least 8 x 8 texels per level (CMD0 log2
 * sizes >= 3), levels follow each other from the largest down to 1 x 1.
 * OPEN: the addressing of levels below 8 texels, they are 8 x 8 here.
 */

#ifndef LYNX3D_TEXLAYOUT_H
#define LYNX3D_TEXLAYOUT_H

#include <stdint.h>
#include "lynx3d_reg.h"

#define LYNX3D_TEX_MIN_LOG2	3

struct lynx3d_level_layout {
   unsigned w, h;		/* texels the engine reads, >= 8 */
   unsigned bw;			/* texels per block side, 4 for DXT */
   unsigned bbytes;		/* bytes per block */
   unsigned tw, th;		/* blocks per tile */
   unsigned bx;			/* blocks per row */
   uint32_t size;		/* bytes */
};

static inline unsigned
lynx3d_texfmt_bits(unsigned hwfmt)
{
   static const uint8_t bits[8] = { 32, 16, 16, 16, 8, 4, 8, 8 };

   return bits[hwfmt & 7];
}

static inline struct lynx3d_level_layout
lynx3d_level_layout(unsigned hwfmt, unsigned log2w, unsigned log2h, unsigned level)
{
   struct lynx3d_level_layout l;
   const unsigned lw = log2w > level ? log2w - level : 0;
   const unsigned lh = log2h > level ? log2h - level : 0;
   const unsigned bits = lynx3d_texfmt_bits(hwfmt);

   l.w = 1u << (lw > LYNX3D_TEX_MIN_LOG2 ? lw : LYNX3D_TEX_MIN_LOG2);
   l.h = 1u << (lh > LYNX3D_TEX_MIN_LOG2 ? lh : LYNX3D_TEX_MIN_LOG2);
   if (hwfmt >= LYNX3D_TEXFMT_DXT1) {
      l.bw = 4;
      l.bbytes = bits * 2;
      l.tw = l.th = 2;
   } else {
      l.bw = 1;
      l.bbytes = bits / 8;
      l.tw = 16 / l.bbytes;
      l.th = 8;
   }
   /* CI8 rows narrower than a 16 byte tile row are padded to it */
   l.w = (l.w + l.tw * l.bw - 1) / (l.tw * l.bw) * (l.tw * l.bw);
   l.bx = l.w / l.bw;
   l.size = l.w * l.h * bits / 8;
   return l;
}

/* Byte offset of block (x, y) in its level */
static inline uint32_t
lynx3d_block_offset(const struct lynx3d_level_layout *l, unsigned x, unsigned y)
{
   const unsigned tile = (y / l->th) * (l->bx / l->tw) + x / l->tw;

   return (tile * l->tw * l->th + (y % l->th) * l->tw + x % l->tw) * l->bbytes;
}

static inline unsigned
lynx3d_tex_levels(unsigned log2w, unsigned log2h)
{
   return (log2w > log2h ? log2w : log2h) + 1;
}

/* Level offsets of the chain of n levels, returns its size */
static inline uint32_t
lynx3d_tex_chain(unsigned hwfmt, unsigned log2w, unsigned log2h, unsigned n,
                 uint32_t *offsets)
{
   uint32_t size = 0;
   unsigned i;

   for (i = 0; i < n; i++) {
      const struct lynx3d_level_layout l = lynx3d_level_layout(hwfmt, log2w, log2h, i);

      if (offsets)
         offsets[i] = size;
      size += l.size;
   }
   return size;
}

#endif
