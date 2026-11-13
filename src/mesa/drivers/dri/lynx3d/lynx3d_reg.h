/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file lynx3d_reg.h
 * Lynx3D family 3D register fields (docs/lynx3d/3D-NOTES.md, databook
 * chapter 25) and the parameters still open in the vendor driver RE.
 */

#ifndef LYNX3D_REG_H
#define LYNX3D_REG_H

#include <stdbool.h>
#include <stdint.h>
#include "drm-uapi/lynx3d_drm.h"

/* 3D_Command_Set_0, DPRDC */
#define LYNX3D_CMD0_MAG_SEP		(1u << 31)
#define LYNX3D_CMD0_ZFUNC(f)		((uint32_t) (f) << 28)
#define LYNX3D_CMD0_ZWRITE		(1u << 27)
#define LYNX3D_CMD0_ZENABLE		(1u << 26)
#define LYNX3D_CMD0_MIPMAP		(1u << 25)
#define LYNX3D_CMD0_TEXTURE		(1u << 24)
#define LYNX3D_CMD0_MAG_LINEAR		(1u << 23)
#define LYNX3D_CMD0_TEX2_WRAP(m)	((uint32_t) (m) << 16)
#define LYNX3D_CMD0_TEX1_WRAP(m)	((uint32_t) (m) << 14)
#define LYNX3D_CMD0_FILTER(f)		((uint32_t) (f) << 11)
#define LYNX3D_CMD0_TEXFMT(f)		((uint32_t) (f) << 8)
#define LYNX3D_CMD0_LOG2W(n)		((uint32_t) (n) << 4)
#define LYNX3D_CMD0_LOG2H(n)		((uint32_t) (n))

#define LYNX3D_WRAP_BORDER		0
#define LYNX3D_WRAP_REPEAT		1
#define LYNX3D_WRAP_CLAMP		2
#define LYNX3D_WRAP_MIRROR		3

/* D3D-NOTES "Texture filter": the odd codes are bilinear */
#define LYNX3D_FILTER_NEAREST		0
#define LYNX3D_FILTER_LINEAR		1
#define LYNX3D_FILTER_MIP_NEAREST	2	/* GL_NEAREST_MIPMAP_NEAREST */
#define LYNX3D_FILTER_LINEAR_MIP_NEAREST 3
#define LYNX3D_FILTER_MIP_LINEAR	4	/* GL_NEAREST_MIPMAP_LINEAR */
#define LYNX3D_FILTER_TRILINEAR		5

#define LYNX3D_TEXFMT_ARGB8888		0
#define LYNX3D_TEXFMT_ARGB4444		1
#define LYNX3D_TEXFMT_ARGB1555		2
#define LYNX3D_TEXFMT_RGB565		3
#define LYNX3D_TEXFMT_CI8		4
#define LYNX3D_TEXFMT_DXT1		5
#define LYNX3D_TEXFMT_DXT23		6	/* DXT2 and DXT3, code 7 unused by the vendor */

/* Lynx3D 0820 texture combine, CMD0 [21:17] (D3D-NOTES section 3) */
#define LYNX3D_CMD0_COMBINE_MASK	(0x1fu << 17)
#define LYNX3D_C0820_DECAL		0x000000	/* colour, alpha = texture */
#define LYNX3D_C0820_MODULATE		0x020000	/* colour modulate, alpha = texture */
#define LYNX3D_C0820_DECALALPHA		0x140000	/* lerp by texture alpha, alpha = diffuse */
#define LYNX3D_C0820_MODULATEALPHA	0x260000	/* colour and alpha modulate */
#define LYNX3D_C0820_UNTEXTURED		0x100000

#define LYNX3D_ZFUNC_ALWAYS		7

/* 3D_Command_Set_1, DPRE0 */
#define LYNX3D_CMD1_OGL_VERTEX		(1u << 31)
#define LYNX3D_CMD1_PSR			(1u << 30)	/* point sample round up */
#define LYNX3D_CMD1_SPECULAR		(1u << 26)
#define LYNX3D_CMD1_DITHER		(1u << 25)
#define LYNX3D_CMD1_FBFMT(f)		((uint32_t) (f) << 21)
#define LYNX3D_CMD1_FOG_INDEX(i)	((uint32_t) (i) << 17)
#define LYNX3D_CMD1_FOG(m)		((uint32_t) (m) << 15)
#define LYNX3D_CMD1_DST_BLEND(f)	((uint32_t) (f) << 9)
#define LYNX3D_CMD1_SRC_BLEND(f)	((uint32_t) (f) << 5)
#define LYNX3D_CMD1_BLEND		(1u << 4)
#define LYNX3D_CMD1_DRAW(c)		((uint32_t) (c))

#define LYNX3D_FBFMT_565		0
#define LYNX3D_FBFMT_1555		1
#define LYNX3D_FBFMT_8888		2

/* Databook: 0x off, 10 local, 11 global (3D-NOTES lists them as 0, 1, 2) */
#define LYNX3D_FOG_OFF			0
#define LYNX3D_FOG_LOCAL		2
#define LYNX3D_FOG_GLOBAL		3

#define LYNX3D_DRAW_TRIANGLE		0
#define LYNX3D_DRAW_LINE_Y		1
#define LYNX3D_DRAW_LINE_X		2	/* x and y swapped in the vertices */
#define LYNX3D_DRAW_POINT		3
#define LYNX3D_DRAW_AA_OFFSET		4	/* 4 AA triangle, 5 / 6 AA lines */

/* Blend factors, databook chapter 25 table (3D-NOTES "Blend factor encodings") */
#define LYNX3D_BLEND_ZERO		0
#define LYNX3D_BLEND_ONE		1
#define LYNX3D_DBLEND_SRC_COLOR		2
#define LYNX3D_DBLEND_INV_SRC_COLOR	3
#define LYNX3D_BLEND_SRC_ALPHA		4
#define LYNX3D_BLEND_INV_SRC_ALPHA	5
#define LYNX3D_BLEND_DST_ALPHA		6
#define LYNX3D_BLEND_INV_DST_ALPHA	7
#define LYNX3D_DBLEND_DST_COLOR		8
#define LYNX3D_DBLEND_INV_DST_COLOR	9
#define LYNX3D_SBLEND_DST_COLOR		2
#define LYNX3D_SBLEND_INV_DST_COLOR	3
#define LYNX3D_SBLEND_SRC_ALPHA_SAT	8
#define LYNX3D_SBLEND_SRC_COLOR		9
#define LYNX3D_SBLEND_INV_SRC_COLOR	10

/* 3D_Command_Set_2, DPRE4 */
#define LYNX3D_CMD2_ZSIGN		(1u << 31)
#define LYNX3D_CMD2_FLUSH_Z		(1u << 30)
#define LYNX3D_CMD2_INIT_Z		(1u << 29)
#define LYNX3D_CMD2_ZMAP_BYPASS		(1u << 28)
#define LYNX3D_CMD2_TEX2_SIZE(w, h)	((uint32_t) (w) << 20 | (uint32_t) (h) << 16)
#define LYNX3D_CMD2_ALPHA(f)		((uint32_t) (f) << 16)
#define LYNX3D_CMD2_PSR		(1u << 8)	/* Caps3D bit 25 */
#define LYNX3D_CMD2_LOD_CLAMP		(1u << 4)
#define LYNX3D_CMD2_LOD_LEVEL(l)	((uint32_t) (l))

/* Texture 1 blending, DPRC8: op 4 bits, arguments 3 bit select + complement + replicate */
#define LYNX3D_TB_ALPHA_OP(o)		((uint32_t) (o) << 26)
#define LYNX3D_TB_ALPHA_ARG1(a)		((uint32_t) (a) << 21)
#define LYNX3D_TB_ALPHA_ARG2(a)		((uint32_t) (a) << 16)
#define LYNX3D_TB_COLOR_OP(o)		((uint32_t) (o) << 10)
#define LYNX3D_TB_COLOR_ARG1(a)		((uint32_t) (a) << 5)
#define LYNX3D_TB_COLOR_ARG2(a)		((uint32_t) (a))

#define LYNX3D_TA_DIFFUSE		(0u << 2)
#define LYNX3D_TA_SPECULAR		(1u << 2)
#define LYNX3D_TA_TEXTURE		(2u << 2)
#define LYNX3D_TA_FACTOR		(3u << 2)
#define LYNX3D_TA_COMPLEMENT		(1u << 1)
#define LYNX3D_TA_REPLICATE		(1u << 0)

#define LYNX3D_TOP_SELECT1		0
#define LYNX3D_TOP_SELECT2		1
#define LYNX3D_TOP_MODULATE		2
#define LYNX3D_TOP_MODULATE2X		3
#define LYNX3D_TOP_MODULATE4X		4
#define LYNX3D_TOP_ADD			5
#define LYNX3D_TOP_ADDSIGNED		6
#define LYNX3D_TOP_BLEND_DIFFUSE_ALPHA	7
#define LYNX3D_TOP_BLEND_TEXTURE_ALPHA	8
#define LYNX3D_TOP_BLEND_FACTOR_ALPHA	9

/* DPR9C: alpha reference [15:8], morph alpha (texture factor) [7:0] */
#define LYNX3D_REG_ALPHA_REF		0x09c
#define LYNX3D_REG_CKEY_MASK		0x0a8
#define LYNX3D_REG_TEX2_BLEND		0x0bc	/* DPRBC, DPRC0 the base after it */
#define LYNX3D_REG_CLIP0		0x0ac	/* DPRAC = 0 (vendor) */
#define LYNX3D_REG_CLIP1		0x0b0	/* DPRB0 = (h - 1) << 16 | (w - 1) */
#define LYNX3D_REG_FOG_COLOR		0x0ec
#define LYNX3D_PALETTE_DWORDS		128	/* DPR300, RGB565 entry 2n in [15:0] */

/* Vertex data (D3D-NOTES "Vertex data", "Texture coordinates") */
#define LYNX3D_Z_MAX			65535.0f
#define LYNX3D_Y_MIN			2.45e-4f	/* smaller y: top line skipped */
#define LYNX3D_AFFINE_W			16.0f	/* 1/W with the perspective off */

/* Window coordinates: D3D pixel centres at integers */
#define LYNX3D_SUBPIXEL_X		(-0.5f)
#define LYNX3D_SUBPIXEL_Y		(-0.5f)

/* Engine draws past the surface: one line plus this many bytes unused */
#define LYNX3D_DRAW_SLACK		2048
#define LYNX3D_Z_EXTRA_LINES		100	/* vendor Z allocation */

/* Texture upload packets: staging chunk, offset / size unit (uAPI) */

#define LYNX3D_STAGING_SIZE		(256 * 1024)
#define LYNX3D_STAGING_MAX		8	/* chunks before a submission waits */
#define LYNX3D_UPLOAD_ALIGN		16

#define LYNX3D_MAX_TEXTURE_LOG2		8	/* 256 x 256 (D3DExtendedCaps) */
#define LYNX3D_MAX_LEVELS		(LYNX3D_MAX_TEXTURE_LOG2 + 1)
#define LYNX3D_MAX_STRIDE		0xfff	/* DPRD8 fields, pixels */

/* Chips */
struct lynx3d_chip {
   const char *name;
   unsigned id;		/* LYNX3D_CHIP_* */
   bool cmd2;		/* CMD2, DPRC8, DPR9C: alpha test, LOD clamp, IZ (0720) */
   bool ci8;		/* hardware palette (0720) */
   bool dxt;		/* DXT formats (0720) */
};

const struct lynx3d_chip *lynx3d_chip_lookup(unsigned id);

/* Vertex dwords of the hardware layout for the FVF groups */
static inline unsigned
lynx3d_fvf_dwords(uint32_t fvf)
{
   return 3 + ((fvf & LYNX3D_FVF_DIFFUSE) ? 1 : 0) +
          ((fvf & LYNX3D_FVF_SPECULAR) ? 1 : 0) +
          ((fvf & LYNX3D_FVF_TEX1) ? 3 : 0) +
          ((fvf & LYNX3D_FVF_TEX2) ? 2 : 0);
}

#endif
