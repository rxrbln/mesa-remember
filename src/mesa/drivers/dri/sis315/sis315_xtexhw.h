/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_xtexhw.h
 * The vendor ICD's extra textures (SiSCheckExtraTexture, 3D-NOTES
 * "Stipples and smooth points"): polygon stipple 32x32 and line stipple
 * 16x1 A1R5G5B5 masks, the 16x16 ARGB8888 smooth point disc.  The extra
 * texture takes the stage after the user textures, 0x8b04 bit 28 + stage
 * marks it.  Plain C without Mesa, shared with the host tests.
 */

#ifndef SIS315_XTEXHW_H
#define SIS315_XTEXHW_H

#include "sis315_stream.h"

/* SiSCheckExtraTexture flags (ctx+0x161e8), LPATTERN is the 330 0x8b38 path */
enum sis315_xtex_kind {
   SIS315_XTEX_NONE = 0,
   SIS315_XTEX_PSMOOTH = 1,
   SIS315_XTEX_LSTIPPLE = 2,
   SIS315_XTEX_PSTIPPLE = 4,
   SIS315_XTEX_LPATTERN = 0x10,
};

/* Texture bytes; the kernel checks max(pitch, 4 * width) of the last row */
#define SIS315_XTEX_PST_PITCH		64
#define SIS315_XTEX_PST_BYTES		(31 * 64 + 128)
#define SIS315_XTEX_LST_PITCH		32
#define SIS315_XTEX_LST_BYTES		64
#define SIS315_XTEX_PSM_PITCH		64
#define SIS315_XTEX_PSM_BYTES		(16 * 64)

/* Vendor words of a stage without texture use (Init310HW3D stages 1-3) */
#define SIS315_XTEX_COMB_PASS_COLOR	0x14515400u
#define SIS315_XTEX_COMB_PASS_ALPHA	0x18c6a000u

/* 0x8b04 bit 7 and 0x8b38 of __glSiSSetLinePattern (330 class, STATIC) */
#define SIS315_EN1_LINE_PATTERN		(1u << 7)
#define SIS315_LPATTERN_OFF		0x00008000u

static inline uint32_t
sis315_lpattern_word(uint16_t pattern, unsigned factor)
{
   return (uint32_t) pattern << 16 | 0x8000u | ((factor - 1) & 0xff);
}

static inline void
sis315_put16le(uint8_t *p, uint16_t v)
{
   p[0] = v & 0xff;
   p[1] = v >> 8;
}

/*
 * SiSCreatePolygonStippleTexture: 0xffff for a set bit, row r = pattern
 * row r (window y mod 32 from the bottom), bit 31 of a row word = x 0
 */
static inline void
sis315_xtex_pstipple(uint8_t *t, const uint32_t *rows)
{
   unsigned r, c;

   memset(t, 0, SIS315_XTEX_PST_BYTES);
   for (r = 0; r < 32; r++)
      for (c = 0; c < 32; c++)
         if (rows[r] & (0x80000000u >> c))
            sis315_put16le(t + r * SIS315_XTEX_PST_PITCH + 2 * c, 0xffff);
}

/* SiSCreateLineStippleTexture: texel i = pattern bit i */
static inline void
sis315_xtex_lstipple(uint8_t *t, uint16_t pattern)
{
   unsigned i;

   memset(t, 0, SIS315_XTEX_LST_BYTES);
   for (i = 0; i < 16; i++)
      sis315_put16le(t + 2 * i, (pattern >> i) & 1 ? 0xffff : 0);
}

/* SiSCreatePointSmoothTexture: the vendor's alpha disc, RGB 0 */
static inline void
sis315_xtex_psmooth(uint8_t *t)
{
   static const uint8_t q[8][8] = {	/* upper left quadrant */
      { 0x00, 0x00, 0x00, 0x00, 0x30, 0x97, 0xdb, 0xfb },
      { 0x00, 0x00, 0x09, 0x9a, 0xfe, 0xff, 0xff, 0xff },
      { 0x00, 0x09, 0xbf, 0xff, 0xff, 0xff, 0xff, 0xff },
      { 0x00, 0x9a, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff },
      { 0x2e, 0xfe, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff },
      { 0x98, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff },
      { 0xdb, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff },
      { 0xfb, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff },
   };
   unsigned r, c;

   memset(t, 0, SIS315_XTEX_PSM_BYTES);
   for (r = 0; r < 16; r++)
      for (c = 0; c < 16; c++)
         t[r * SIS315_XTEX_PSM_PITCH + 4 * c + 3] =
            q[r < 8 ? r : 15 - r][c < 8 ? c : 15 - c];
}

/*
 * Stage block of SiSPickTextureProcs for the extra texture: repeat, one
 * level, nearest
 */
static inline void
sis315_xtex_unit(enum sis315_xtex_kind kind, unsigned bo, uint32_t offset,
                 struct sis315_texunit *t)
{
   memset(t, 0, sizeof(*t));
   t->ctl = SIS315_WRAP_S_REPEAT | SIS315_WRAP_T_REPEAT;
   t->nlevels = 1;
   t->bo = bo;
   t->level_offset[0] = offset;
   switch (kind) {
   case SIS315_XTEX_PSTIPPLE:
      t->ctl |= SIS315_TEXFMT_A1R5G5B5 << 24;
      t->size = 32 << 12 | 32;
      t->pitch[0] = SIS315_XTEX_PST_PITCH;
      break;
   case SIS315_XTEX_LSTIPPLE:
      t->ctl |= SIS315_TEXFMT_A1R5G5B5 << 24;
      t->size = 16 << 12 | 1;
      t->pitch[0] = SIS315_XTEX_LST_PITCH;
      break;
   default:
      t->ctl |= SIS315_TEXFMT_A8R8G8B8 << 24;
      t->size = 16 << 12 | 16;
      t->pitch[0] = SIS315_XTEX_PSM_PITCH;
      break;
   }
}

/* 0x8b00 / 0x8b04 with the extra texture in stage `stage` */
static inline void
sis315_xtex_enables(enum sis315_xtex_kind kind, unsigned stage, uint32_t *en0,
                    uint32_t *en1)
{
   if (kind == SIS315_XTEX_LPATTERN) {
      *en1 |= SIS315_EN1_LINE_PATTERN;
   } else if (kind != SIS315_XTEX_NONE) {
      *en0 = (*en0 & ~(SIS315_EN0_TEX_A | SIS315_EN0_STAGES(7))) |
             SIS315_EN0_TEX_B | SIS315_EN0_STAGES(stage + 1);
      *en1 |= 1u << (28 + stage);
   }
}

/* Mask stage combiner: previous colour, alpha * texel alpha for the disc */
static inline void
sis315_xtex_comb(enum sis315_xtex_kind kind, unsigned stage, uint32_t *color,
                 uint32_t *alpha)
{
   *color = SIS315_XTEX_COMB_PASS_COLOR;
   *alpha = kind == SIS315_XTEX_PSMOOTH ?
            sis315_comb_alpha(SIS315_AARG(SIS315_CSRC_PREVIOUS, 0),
                              SIS315_AARG_ZERO,
                              SIS315_AARG(SIS315_CSRC_TEXTURE(stage), 0),
                              SIS315_AARG_ZERO, false, 0) :
            SIS315_XTEX_COMB_PASS_ALPHA;
}

/* Polygon stipple coordinates of a top-down vertex, window height h */
static inline void
sis315_xtex_pst_coord(float x, float y, float h, bool flip, float *s, float *t)
{
   *s = (x + 0.5f) * (1.0f / 32.0f);
   *t = (flip ? h - 0.5f - y : y + 0.5f) * (1.0f / 32.0f);
}

/* Line stipple: fragments along the major axis, the counter carries on */
static inline float
sis315_xtex_line_len(float x0, float y0, float x1, float y1)
{
   const float dx = x1 > x0 ? x1 - x0 : x0 - x1;
   const float dy = y1 > y0 ? y1 - y0 : y0 - y1;

   return dx > dy ? dx : dy;
}

#endif
