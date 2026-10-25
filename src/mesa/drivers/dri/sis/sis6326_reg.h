/*
 * SiS 6326 3D register values (datasheet docs/sis6326.pdf, 8A00h-8A28h).
 *
 * Copyright 2005 Eric Anholt
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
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
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#ifndef _sis6326_reg_h_
#define _sis6326_reg_h_

/* 8A00h enable setting */
#define S6326_ENABLE_Dither		(1 << 0)
#define S6326_ENABLE_Transparency	(1 << 1)
#define S6326_ENABLE_Blend		(1 << 2)
#define S6326_ENABLE_Fog		(1 << 3)
#define S6326_ENABLE_Specular		(1 << 4)
#define S6326_ENABLE_LargeCache		(1 << 5)
#define S6326_ENABLE_TextureCache	(1 << 7)
#define S6326_ENABLE_TextureTransparency (1 << 8)
#define S6326_ENABLE_TexturePerspective	(1 << 9)
#define S6326_ENABLE_Texture		(1 << 10)
#define S6326_ENABLE_PrimSetup		(1 << 11)
#define S6326_ENABLE_AlphaBuffer	(1 << 16)
#define S6326_ENABLE_AlphaTest		(1 << 17)
#define S6326_ENABLE_AlphaWrite		(1 << 18)
#define S6326_ENABLE_ZTest		(1 << 20)
#define S6326_ENABLE_ZWrite		(1 << 21)

/* 8A04h Z set: test function D[18:16] */
#define S6326_Z_NEVER			0x00000000
#define S6326_Z_LESS			0x00010000
#define S6326_Z_EQUAL			0x00020000
#define S6326_Z_LEQUAL			0x00030000
#define S6326_Z_GREATER			0x00040000
#define S6326_Z_NOTEQUAL		0x00050000
#define S6326_Z_GEQUAL			0x00060000
#define S6326_Z_ALWAYS			0x00070000

/* 8A0Ch alpha set: test function D[26:24], reference D[23:16] */
#define S6326_ALPHA_NEVER		0x00000000
#define S6326_ALPHA_LESS		0x01000000
#define S6326_ALPHA_EQUAL		0x02000000
#define S6326_ALPHA_LEQUAL		0x03000000
#define S6326_ALPHA_GREATER		0x04000000
#define S6326_ALPHA_NOTEQUAL		0x05000000
#define S6326_ALPHA_GEQUAL		0x06000000
#define S6326_ALPHA_ALWAYS		0x07000000

/* 8A20h fog: D24 per vertex fog factor mode, D[23:0] colour */
#define S6326_FOG_VERTEX		0x01000000

/* 8A28h blend: destination factor D[31:28], source factor D[27:24] */
#define S6326_D_ZERO			0x00000000
#define S6326_D_ONE			0x10000000
#define S6326_D_SRC_COLOR		0x20000000
#define S6326_D_ONE_MINUS_SRC_COLOR	0x30000000
#define S6326_D_SRC_ALPHA		0x40000000
#define S6326_D_ONE_MINUS_SRC_ALPHA	0x50000000
#define S6326_D_DST_ALPHA		0x60000000
#define S6326_D_ONE_MINUS_DST_ALPHA	0x70000000
#define S6326_S_ZERO			0x00000000
#define S6326_S_ONE			0x01000000
#define S6326_S_SRC_ALPHA		0x04000000
#define S6326_S_ONE_MINUS_SRC_ALPHA	0x05000000
#define S6326_S_DST_ALPHA		0x06000000
#define S6326_S_ONE_MINUS_DST_ALPHA	0x07000000
#define S6326_S_DST_COLOR		0x08000000
#define S6326_S_ONE_MINUS_DST_COLOR	0x09000000
#define S6326_S_SRC_ALPHA_SATURATE	0x0a000000

/* 8A38h texture set: texel format D[31:24], mapping D[23:16], last
 * level D[11:8], magnification D3, minification D[2:0]
 */
#define S6326_TEXEL_RGB332		0x40000000
#define S6326_TEXEL_RGB565		0x51000000
#define S6326_TEXEL_ARGB1555		0x52000000
#define S6326_TEXEL_ARGB4444		0x53000000
#define S6326_TEXEL_ARGB8888		0x73000000
#define S6326_TEXEL_L8			0x33000000
#define S6326_TEXEL_AL88		0x3c000000
#define S6326_TEX_WRAP_U		0x00010000
#define S6326_TEX_WRAP_V		0x00020000
#define S6326_TEX_MIRROR_U		0x00040000
#define S6326_TEX_MIRROR_V		0x00080000
#define S6326_TEX_CLAMP_U		0x00100000
#define S6326_TEX_CLAMP_V		0x00200000
#define S6326_TEX_BORDER		0x00800000	/* border colour outside */
#define S6326_TEX_MAG_LINEAR		0x00000008
#define S6326_TEX_MIN_NEAREST		0
#define S6326_TEX_MIN_LINEAR		1
#define S6326_TEX_MIN_NEAREST_MIP_NEAREST 2
#define S6326_TEX_MIN_NEAREST_MIP_LINEAR 3
#define S6326_TEX_MIN_LINEAR_MIP_NEAREST 4
#define S6326_TEX_MIN_LINEAR_MIP_LINEAR	5

/* 8A3Ch texture blend: colour D[31:26] (luminance textures take Ltex *
 * Cr, Cr from 8A8Ch), alpha D[25:24]
 */
#define S6326_TB_C_TEX			0x00000000	/* Ctex */
#define S6326_TB_C_FRAG			0x04000000	/* Cpix */
#define S6326_TB_C_MODULATE		0x08000000	/* Cpix Ctex */
#define S6326_TB_C_DECAL		0x10000000	/* (1 - Atex) Cpix + Atex Ctex,
							 * (1 - L) Cpix + L Cr */
#define S6326_TB_A_TEX			0x00000000	/* Atex, Apix without alpha */
#define S6326_TB_A_FRAG			0x01000000	/* Apix */
#define S6326_TB_A_MODULATE		0x02000000	/* Apix Atex */

#define S6326_MAX_TEXTURE_LEVELS	10

/* Stored depth is Z * 32768: window Z in [0, 1] is scaled up to use all
 * 16 bits
 */
#define S6326_Z_SCALE			(65535.0f / 32768.0f)

#endif /* _sis6326_reg_h_ */
