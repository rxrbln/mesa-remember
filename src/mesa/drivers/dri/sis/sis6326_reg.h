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

/* Stored depth is Z * 32768: window Z in [0, 1] is scaled up to use all
 * 16 bits
 */
#define S6326_Z_SCALE			(65535.0f / 32768.0f)

#endif /* _sis6326_reg_h_ */
