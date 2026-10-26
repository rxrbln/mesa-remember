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
 * \file verite_reg.h
 * Pixel engine register fields carried by the context and texture packets,
 * and the pitch encoding of the pixel engine.
 */

#ifndef VERITE_REG_H
#define VERITE_REG_H

#include <stdbool.h>

/* DstMode */
#define VERITE_DST_ALU_SHIFT		0
#define VERITE_DST_ALU_MASK		(0xf << 0)
#define VERITE_DST_BLEND_SRC_SHIFT	4
#define VERITE_DST_BLEND_DST_SHIFT	8
#define VERITE_DST_ZMODE_SHIFT		12
#define VERITE_DST_ZWRITE		(1u << 16)
#define VERITE_DST_BLEND_EN		(1u << 19)
#define VERITE_DST_DITHER		(1u << 20)
#define VERITE_DST_FOG			(1u << 21)
#define VERITE_DST_BGR			(1u << 24)
#define VERITE_DST_TRANSP_REJECT	(1u << 25)

/* ALUMode: function of source S and destination D */
#define VERITE_ALU_CLEAR		0x0
#define VERITE_ALU_COPY			0xc
#define VERITE_ALU_NOOP			0xa

/* BlendSrcFunc */
#define VERITE_BSRC_DST_COLOR		0
#define VERITE_BSRC_OM_DST_COLOR	1
#define VERITE_BSRC_SRC_ALPHA		2
#define VERITE_BSRC_OM_SRC_ALPHA	3
#define VERITE_BSRC_DST_ALPHA		4
#define VERITE_BSRC_OM_DST_ALPHA	5
#define VERITE_BSRC_ZERO		6
#define VERITE_BSRC_ONE			7
#define VERITE_BSRC_SRC_ALPHA_SAT	8
#define VERITE_BSRC_SRC_COLOR		10
#define VERITE_BSRC_OM_SRC_COLOR	11

/* BlendDstFunc */
#define VERITE_BDST_SRC_COLOR		0
#define VERITE_BDST_OM_SRC_COLOR	1
#define VERITE_BDST_SRC_ALPHA		2
#define VERITE_BDST_OM_SRC_ALPHA	3
#define VERITE_BDST_DST_ALPHA		4
#define VERITE_BDST_OM_DST_ALPHA	5
#define VERITE_BDST_ZERO		6
#define VERITE_BDST_ONE			7
#define VERITE_BDST_SRC_ALPHA_SAT	8
#define VERITE_BDST_DST_COLOR		10
#define VERITE_BDST_OM_DST_COLOR	11

/* ZBufMode */
#define VERITE_Z_ALWAYS			0	/* without depth read */
#define VERITE_Z_LESS			1
#define VERITE_Z_EQUAL			2
#define VERITE_Z_LEQUAL			3
#define VERITE_Z_GREATER		4
#define VERITE_Z_NOTEQUAL		5
#define VERITE_Z_GEQUAL			6
#define VERITE_Z_NEVER			7

/* SrcMode, the format comes from the texture packet */
#define VERITE_SRC_FUNC_SHIFT		4
#define VERITE_SRC_FUNC_NONE		0
#define VERITE_SRC_FUNC_REPLACE		1
#define VERITE_SRC_FUNC_DECAL		2
#define VERITE_SRC_FUNC_MODULATE	3
#define VERITE_SRC_FILTER		(1u << 7)
#define VERITE_SRC_BGR			(1u << 13)
#define VERITE_SRC_UCLAMP		(1u << 15)
#define VERITE_SRC_VCLAMP		(1u << 16)

/* Vertex formats of the triangle packets, see VERITE_VTX_ATTR/GEOM */
#define VERITE_GEOM_XY			0
#define VERITE_GEOM_XYZ			1
#define VERITE_GEOM_XYUVQ		2
#define VERITE_GEOM_XYZUVQ		3

#define VERITE_ATTR_NONE		0
#define VERITE_ATTR_K			1
#define VERITE_ATTR_KA			2
#define VERITE_ATTR_F			3
#define VERITE_ATTR_KF			4
#define VERITE_ATTR_KAF			5

#define VERITE_VTX_FMT(geom, attr)	(1 + 6 * (geom) + (attr))

/* Window coordinates must stay well inside the microcode's range */
#define VERITE_MAX_COORD		32000.0f
#define VERITE_MAX_DIM			2048
#define VERITE_TEX_MAX_LOG2		11

/*
 * The pixel engine address of a row is the base plus Y shifted by the
 * shifts of two 3 bit stride codes; only sums of them are valid pitches.
 */
static inline unsigned
verite_stride_pitch(unsigned c0, unsigned c1)
{
   static const unsigned char stride0[8][2] = {
      { 0, 0 }, { 8, 0 }, { 9, 0 }, { 10, 0 }, { 2, 0 }, { 8, 9 }, { 9, 6 }, { 10, 7 },
   };
   static const unsigned char stride1[8] = { 0, 4, 5, 6, 7, 10, 11, 12 };
   unsigned p = 0;

   if (stride0[c0][0])
      p += 1u << stride0[c0][0];
   if (stride0[c0][1])
      p += 1u << stride0[c0][1];
   if (stride1[c1])
      p += 1u << stride1[c1];
   return p;
}

/* Smallest encodable pitch of at least row_bytes, 0 if there is none */
static inline unsigned
verite_encodable_pitch(unsigned row_bytes)
{
   unsigned best = 0, c0, c1;

   for (c0 = 0; c0 < 8; c0++)
      for (c1 = 0; c1 < 8; c1++) {
         const unsigned p = verite_stride_pitch(c0, c1);

         if (p && p >= row_bytes && (!best || p < best))
            best = p;
      }
   return best;
}

static inline bool
verite_pitch_ok(unsigned pitch)
{
   return pitch && verite_encodable_pitch(pitch) == pitch;
}

#endif
