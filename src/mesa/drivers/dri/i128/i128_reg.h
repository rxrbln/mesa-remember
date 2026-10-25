/*
 * Number Nine Revolution IV (Imagine 128 Series 4, T2R4) 3D register bits
 * used in the context and texture packets.
 *
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * Field semantics as verified on a Revolution IV with the t2r4demo tools.
 */

#ifndef __I128_REG_H__
#define __I128_REG_H__

/* Compare operations of the depth, hither/yon and alpha tests: "fragment
 * OP reference"
 */
#define I128_CMP_NEVER		0
#define I128_CMP_ALWAYS		1
#define I128_CMP_LESS		2
#define I128_CMP_LEQUAL		3
#define I128_CMP_EQUAL		4
#define I128_CMP_GEQUAL		5
#define I128_CMP_GREATER	6
#define I128_CMP_NOTEQUAL	7

/* 3D_CTRL */
#define I128_TC_ZE		(1 << 0)	/* depth test, also hither/yon */
#define I128_TC_ZRO		(1 << 1)	/* depth read only */
#define I128_TC_FIS		(1 << 3)	/* table fog index: 0 1/W, 1 Z */
#define I128_TC_FSL		(1 << 4)	/* 1 table fog, 0 vertex fog */
#define I128_TC_ZOP_SHIFT	5
#define I128_TC_YOP_SHIFT	8
#define I128_TC_HOP_SHIFT	11
#define I128_TC_KYP		(1 << 14)
#define I128_TC_KYE		(1 << 15)
#define I128_TC_DOP		(1 << 16)	/* 8x8 dither */
#define I128_TC_RSL		(1 << 19)	/* vertex RGB instead of texel RGB */
#define I128_TC_SSC		(1 << 21)
#define I128_TC_CW		(1 << 22)	/* with BCE: cull counter-clockwise (y down) */
#define I128_TC_BCE		(1 << 23)	/* back face culling */
#define I128_TC_SH		(1 << 24)	/* vertex colours, else FORE */
#define I128_TC_SPE		(1 << 25)	/* add the specular colour */
#define I128_TC_RSC		(1 << 26)
#define I128_TC_FEN		(1 << 27)	/* fog */
#define I128_TC_ZS		(1 << 30)	/* Z in [0, 1] scaled to the depth */

/* ACNTRL */
#define I128_AC_SRC_SHIFT	0
#define I128_AC_DST_SHIFT	4
#define I128_BLEND_ZERO		0
#define I128_BLEND_ONE		1
#define I128_BLEND_OTHER_COLOR	2	/* DST_COLOR as source, SRC_COLOR as destination */
#define I128_BLEND_OM_OTHER_COLOR 3
#define I128_BLEND_SRC_ALPHA	4
#define I128_BLEND_OM_SRC_ALPHA	5
#define I128_BLEND_DST_ALPHA	6
#define I128_BLEND_OM_DST_ALPHA	7
#define I128_AC_DRE		(1 << 9)	/* destination alpha from ALPHA[15:8] */
#define I128_AC_BE		(1 << 10)	/* blending */
#define I128_AC_AOP_SHIFT	16
#define I128_AC_AEN		(1 << 19)	/* alpha test */
#define I128_AC_ASL		(1 << 24)	/* vertex alpha instead of texel alpha */
#define I128_AC_AMD		(1 << 25)	/* modulate the texel alpha */
#define I128_AC_DAB		(1 << 26)	/* decal by the texel alpha */

/* ALPHA */
#define I128_ALPHA_REF_SHIFT	16
#define I128_ALPHA_DST_SHIFT	8

/* TEX_CNTRL user bits, the kernel adds enable, sizes, levels and format */
#define I128_TX_NMG		(1 << 2)	/* nearest magnification */
#define I128_TX_MLM		(1 << 3)	/* mipmap linear, two passes */
#define I128_TX_NMN		(1 << 4)	/* nearest minification */
#define I128_TX_RM		(1 << 5)	/* modulate the texel RGB */
#define I128_TX_PM		(1 << 6)	/* perspective correction */
#define I128_TX_CCS		(1 << 7)	/* clamp to the border colour */
#define I128_TX_TCU		(1 << 8)	/* clamp U */
#define I128_TX_TCV		(1 << 9)	/* clamp V */
#define I128_TX_UVS		(1u << 31)	/* U, V in [0, 1] */

#endif /* __I128_REG_H__ */
