/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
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
 * \file pm2_regs.h
 * Permedia 2 (TI TVP4020) tags and register fields, after the TVP4020
 * Programmer's Reference Manual ("PRM p." = PDF page), and the Permedia 3
 * differences (pm3fb.h, the 3Dlabs Windows driver and measurements with
 * tools/pm3-drm-test).
 */

#ifndef PM2_REGS_H
#define PM2_REGS_H

/* Rasterizer (PRM p.233-249) */
#define PM2_STARTXDOM			0x000
#define PM2_DXDOM			0x001
#define PM2_STARTXSUB			0x002
#define PM2_DXSUB			0x003
#define PM2_STARTY			0x004
#define PM2_DY				0x005
#define PM2_COUNT			0x006
#define PM2_RENDER			0x007
#	define PM2_RENDER_AREASTIPPLE		(1 << 0)
#	define PM2_RENDER_FASTFILL		(1 << 3)
#	define PM2_RENDER_LINE			(0 << 6)
#	define PM2_RENDER_TRAPEZOID		(1 << 6)
#	define PM2_RENDER_POINT			(2 << 6)
#	define PM2_RENDER_RECTANGLE		(3 << 6)
#	define PM2_RENDER_TEXTURE		(1 << 13)
#	define PM2_RENDER_FOG			(1 << 14)
#	define PM2_RENDER_SUBPIXEL		(1 << 16)
#	define PM2_RENDER_INCREASEX		(1 << 21)
#	define PM2_RENDER_INCREASEY		(1 << 22)
#	define PM3_RENDER_ANTIALIAS		((1 << 8) | (1 << 15))	/* with coverage */
#	define PM3_RENDER_AA_QUALITY		(1 << 9)	/* 8 sub-scanlines */
#	define PM3_RENDER_POINTTABLE		(1 << 10)
#define PM2_CONTINUENEWDOM		0x009
#define PM2_CONTINUENEWSUB		0x00a
#define PM3_FLUSHSPAN			0x00c
#define PM3_POINTTABLE0			0x010	/* 4 words of 4 bit half width steps */
#define PM2_RASTERIZERMODE		0x014
#define PM2_WAITFORCOMPLETION		0x017
#define PM2_RECTANGLEORIGIN		0x01a
#define PM2_RECTANGLESIZE		0x01b

/* Scissor and stipple (PRM p.175, p.237-247) */
#define PM2_SCISSORMODE			0x030
#	define PM2_SCISSOR_USER			(1 << 0)
#define PM2_SCISSORMINXY		0x031
#define PM2_SCISSORMAXXY		0x032
#define PM2_AREASTIPPLEMODE		0x034
#define PM2_AREASTIPPLEPATTERN0		0x040

/* Texture address and read (PRM p.248-267) */
#define PM2_TEXTUREADDRESSMODE		0x070
#	define PM2_TAM_ENABLE			(1 << 0)
#	define PM2_TAM_PERSPECTIVE		(1 << 1)
/* Delta s, t per texel with perspective correction (measured: s/q in
 * units of 2048 texels; linear with Normalize takes 1024) */
#define PM2_DELTA_ST_UNIT		(1.0f / 2048.0f)
#define PM2_TEXTUREDATAFORMAT		0x0b2
#	define PM2_TDF_NOALPHA			(1 << 4)
#	define PM2_TDF_RGB			(1 << 5)
#	define PM2_TDF_FORMAT(f)		(((f) & 0xf) | (((f) & 0x10) << 2))
#define PM2_TEXELLUTMODE		0x0cf
#	define PM2_TRM_ENABLE			(1 << 0)
#	define PM2_TRM_SWRAP_SHIFT		1
#	define PM2_TRM_TWRAP_SHIFT		3
#	define PM2_TRM_CLAMP			0
#	define PM2_TRM_REPEAT			1
#	define PM2_TRM_MIRROR			2
#	define PM2_TRM_WIDTH_SHIFT		9
#	define PM2_TRM_HEIGHT_SHIFT		13
#	define PM2_TRM_BILINEAR			(1 << 17)
#	define PM2_TMF_SUBPATCH			(1 << 17)
#	define PM2_TMF_TEXEL_SIZE_SHIFT		19
#	define PM2_TEXEL_8			0
#	define PM2_TEXEL_16			1
#	define PM2_TEXEL_32			2

/* Color formats of DitherMode, AlphaBlendMode, TextureDataFormat (PRM p.173, p.193) */
#define PM2_FMT_8888			0
#define PM2_FMT_5551			1
#define PM2_FMT_4444			2
#define PM2_FMT_565			16

/* YUV unit, chroma test (PRM p.104-106, p.279) */
#define PM2_YUVMODE			0x1e0
#	define PM2_YUV_TEST_ACCEPT		(1 << 1)
#	define PM2_YUV_TEST_REJECT		(2 << 1)
#define PM2_CHROMAUPPERBOUND		0x1e1
#define PM2_CHROMALOWERBOUND		0x1e2

/* Texture color, fog (PRM p.120-121, p.211, p.261) */
#define PM2_TEXTURECOLORMODE		0x0d0
#	define PM2_TCM_ENABLE			(1 << 0)
#	define PM2_TCM_MODULATE			(0 << 1)
#	define PM2_TCM_DECAL			(1 << 1)
#	define PM2_TCM_COPY			(3 << 1)
#define PM2_FOGMODE			0x0d2
#define PM2_FOGCOLOR			0x0d3

/* Color DDA (PRM p.114-117, p.177-182) */
#define PM2_RSTART			0x0f0	/* R, G, B, A: start, dx, dyDom, x.15 */
#define PM2_COLORDDAMODE		0x0fc
#	define PM2_CDDA_ENABLE			(1 << 0)
#	define PM2_CDDA_GOURAUD			(1 << 1)
#define PM2_CONSTANTCOLOR		0x0fd
#define PM3_ANTIALIASMODE		0x101	/* bit 0: coverage into alpha */

/* Blend, dither, logic op (PRM p.172-173, p.192-193, p.231) */
#define PM2_ALPHABLENDMODE		0x102
#	define PM2_ABM_ENABLE			(1 << 0)
#	define PM2_ABM_OP_SHIFT			1
#	define PM2_ABM_FORMAT(f)		((((f) & 0xf) << 8) | (((f) & 0x10) << 12))
#	define PM2_ABM_NOALPHA			(1 << 12)
#	define PM2_ABM_RGB			(1 << 13)
#	define PM2_ABM_RAMP			(1 << 14)
/* GLINT factor encoding: source factor bits 1-4, destination bits 5-7 */
#define PM2_DITHERMODE			0x103
#	define PM2_DITHER_UNIT			(1 << 0)
#	define PM2_DITHER_ENABLE		(1 << 1)
#	define PM2_DITHER_FORMAT(f)		((((f) & 0xf) << 2) | (((f) & 0x10) << 12))
#	define PM2_DITHER_RGB			(1 << 10)
#define PM2_FBSOFTWAREWRITEMASK		0x104
#define PM2_LOGICALOPMODE		0x105
#	define PM2_LOGICOP_ENABLE		(1 << 0)
#	define PM2_LOGICOP_SHIFT		1

/* Local buffer, stencil, depth (PRM p.189, p.224-230, p.251-253, p.276) */
#define PM2_LBREADMODE			0x110
#	define PM2_LBRM_READDEST		(1 << 10)
#define PM2_LBREADFORMAT		0x111
#	define PM2_LBF_DEPTH16			(0 << 0)
#	define PM2_LBF_DEPTH15			(3 << 0)
#	define PM2_LBF_STENCIL1			(3 << 2)
#define PM2_LBWRITEMODE			0x118
#define PM2_LBWRITEFORMAT		0x119
#define PM2_WINDOW			0x130
#	define PM2_WINDOW_FORCELBUPDATE		(1 << 3)
#	define PM2_WINDOW_LBUPDATE_REGS		(1 << 4)
#	define PM2_WINDOW_DISABLELBUPDATE	(1 << 18)
#define PM2_STENCILMODE			0x131
#	define PM2_SM_DPPASS_SHIFT		1
#	define PM2_SM_DPFAIL_SHIFT		4
#	define PM2_SM_SFAIL_SHIFT		7
#	define PM2_SM_FUNC_SHIFT		10
#	define PM2_SM_SOURCE_REG		(1 << 13)
#	define PM2_SOP_KEEP			0
#	define PM2_SOP_ZERO			1
#	define PM2_SOP_REPLACE			2
#	define PM2_SOP_INCR			3
#	define PM2_SOP_DECR			4
#	define PM2_SOP_INVERT			5
#define PM2_STENCILDATA			0x132
#define PM2_STENCIL			0x133
#define PM2_DEPTHMODE			0x134
#	define PM2_DM_ENABLE			(1 << 0)
#	define PM2_DM_WRITE			(1 << 1)
#	define PM2_DM_SOURCE_REG		(2 << 2)
#	define PM2_DM_FUNC_SHIFT		4
#define PM2_DEPTH			0x135
#define PM2_ZSTARTU			0x136	/* 32.32 in depth units: ZStart, dZdx, dZdyDom */

/* Frame buffer (PRM p.202-218) */
#define PM2_FBREADMODE			0x150
#	define PM2_FBRM_READSOURCE		(1 << 9)
#	define PM2_FBRM_READDEST		(1 << 10)
#define PM2_FBWRITEMODE			0x157
#define PM2_FBHARDWAREWRITEMASK		0x158
#define PM2_FBBLOCKCOLOR		0x159

/* Delta unit (PRM p.42-47, p.269-274) */
#define PM2_V0FLOAT			0x230
#define PM2_V1FLOAT			0x240
#define PM2_V2FLOAT			0x250
#	define PM2_VS_S				0
#	define PM2_VS_R				5
#	define PM2_VS_COUNT			13
#define PM2_DELTAMODE			0x260
#	define PM2_DELTA_DEPTH15		(0 << 2)
#	define PM2_DELTA_DEPTH16		(1 << 2)
#	define PM2_DELTA_FOG			(1 << 4)
#	define PM2_DELTA_TEXTURE		(1 << 5)
#	define PM2_DELTA_SMOOTH			(1 << 6)
#	define PM2_DELTA_DEPTH			(1 << 7)
#	define PM2_DELTA_SUBPIXEL		(1 << 10)
#	define PM2_DELTA_DIAMONDEXIT		(1 << 11)
#	define PM2_DELTA_CLAMP			(1 << 13)
#	define PM2_DELTA_TEX_NORMALIZE		(2 << 14)
#define PM2_DRAWTRIANGLE		0x261
#define PM2_DRAWLINE01			0x263

/* Permedia 3: the units above at the same tags unless listed here */
#	define PM3_DELTA_DEPTH24		(2 << 2)	/* 0 15, 1 16, 3 31 bit (measured) */
#	define PM3_LBF_DEPTH24			(1 << 0)	/* 0 16, 2 32, 3 15 bit (measured) */
/* stencil width, position counted from bit 16 (Windows OpenGL driver) */
#	define PM3_LBF_STENCIL8			((8 << 2) | ((24 - 16) << 6))
#	define PM3_SM_WIDTH8			(8 << 15)	/* StencilMode stencil width */
#	define PM3_LBWM_BYTEENABLES		(0xf << 24)	/* Windows driver */
#define PM3_FBDESTREADMODE		0x5dc
#	define PM3_FBDRM_READ			((1 << 0) | (1 << 8))	/* buffer 0 */
#define PM3_LBDESTREADMODE		0x6a0
#define PM3_ALPHABLENDCOLORMODE		0x5f4
#define PM3_ALPHABLENDALPHAMODE		0x5f5
#define PM3_MAX_COORD			4095	/* buffer widths, screen size */

/* Permedia 3 color formats of DitherMode and AlphaBlendColorMode (Windows driver) */
#define PM3_FMT_8888			0
#define PM3_FMT_565			3
#	define PM3_DITHER_FORMAT(f)		((f) << 2)

/* Permedia 3 Delta: the Windows driver's target chip 1 (bits 0-1) expects
 * other depth values, every depth saturates with the Permedia 2 ones (measured)
 */

/* Permedia 3 blend: GL factors per register, Windows OpenGL driver tables */
#	define PM3_ABM_ENABLE			(1 << 0)
#	define PM3_ABM_SRC_SHIFT		1
#	define PM3_ABM_DST_SHIFT		5
#	define PM3_ABCM_FORMAT_SHIFT		12
#	define PM3_ABCM_RGB			(1 << 16)
#	define PM3_ABCM_EQ_SHIFT		20
#	define PM3_ABAM_NODSTALPHA		(1 << 12)
#	define PM3_ABAM_EQ_SHIFT		17
#	define PM3_BLEND_EQ_ADD			0
#	define PM3_BLEND_EQ_SUBTRACT		1
#	define PM3_BLEND_EQ_REVSUBTRACT		2
#	define PM3_BLEND_EQ_MIN			3
#	define PM3_BLEND_EQ_MAX			4

/* Permedia 3 alpha test, GLINT layout: enable, GL function, 8 bit reference */
#define PM3_ALPHATESTMODE		0x100
#	define PM3_ATM_FUNC_SHIFT		1
#	define PM3_ATM_REF_SHIFT		4

/* Permedia 3 texture units (Windows OpenGL driver, tools/pm3-drm-test) */
#define PM3_TEXTURECOORDMODE		0x070
#	define PM3_TCM_ENABLE			(1 << 0)
#	define PM3_TCM_SWRAP_SHIFT		1	/* 0 clamp, 1 repeat, 2 mirror */
#	define PM3_TCM_TWRAP_SHIFT		3
#	define PM3_TCM_DEFAULT5			(1 << 5)
#	define PM3_TCM_LOD			((1 << 7) | (1 << 8))
#	define PM3_TCM_WIDTH_SHIFT		9
#	define PM3_TCM_HEIGHT_SHIFT		13
#	define PM3_TCM_2D			(1 << 17)
#	define PM3_TCM_UNIT1_SWRAP_SHIFT	18
#	define PM3_TCM_UNIT1_TWRAP_SHIFT	20
#define PM3_TEXTUREFILTERMODE		0x09c
#	define PM3_TFM_ENABLE			(1 << 0)
#	define PM3_TFM_FORMAT0_SHIFT		1
#	define PM3_TFM_ORDER0			(1 << 5)	/* B in the low bits */
#	define PM3_TFM_FORMAT1_SHIFT		9
#	define PM3_TFM_ORDER1			(1 << 13)
#	define PM3_TEXFMT_L4A4			0	/* measured: L bits 3:0, A 7:4 */
#	define PM3_TEXFMT_L8			1
#	define PM3_TEXFMT_I8			2
#	define PM3_TEXFMT_A8			3
#	define PM3_TEXFMT_B2G3R3		4	/* measured: R bits 7:5 with the order bit, alpha 1 */
#	define PM3_TEXFMT_L8A8			5
#	define PM3_TEXFMT_5551			6
#	define PM3_TEXFMT_565			7	/* measured, alpha 1 */
#	define PM3_TEXFMT_4444			8
#	define PM3_TEXFMT_X888			9
#	define PM3_TEXFMT_8888			0xa
#define PM3_TEXTUREAPPLICATIONMODE	0x0d0
#	define PM3_TAM_COMPOSITE		0x00042901	/* pass through the composite unit */
/* TextureApplicationMode (measured, tools/pm3-drm-test 19): A * (1 - I) + B * I */
#	define PM3_TAM_ENABLE			(1 << 0)
#	define PM3_TAM_CA_SHIFT			1	/* 0 Cf, 1 Af, 2 Cc, 3 Ac */
#	define PM3_TAM_CB_SHIFT			3	/* 0 Ct, 1 At, 2 Cc, 3 Ac */
#	define PM3_TAM_CI_SHIFT			5	/* 0 Af, 1 Ac, 2 Ct, 3 At */
#	define PM3_TAM_COP_SHIFT		8	/* 0 A, 1 B, 2 A+B, 3 A*B, 4 lerp */
#	define PM3_TAM_AA_SHIFT			11
#	define PM3_TAM_AB_SHIFT			13
#	define PM3_TAM_AI_SHIFT			15
#	define PM3_TAM_AOP_SHIFT		18
#	define PM3_TAM_OP_A			0
#	define PM3_TAM_OP_MODULATE		3
#	define PM3_TAM_OP_LERP			4
#	define PM3_TAM_SEL_CC			2
#	define PM3_TAM_SEL_AC			3
#	define PM3_TAM_I_CT			2
#	define PM3_TAM_I_AT			3
#define PM3_TEXTUREENVCOLOR		0x0d1
#define PM3_TEXTURECOMPOSITEMODE	0x660
#define PM3_TEXTURECOMPOSITECOLORMODE0	0x661
#define PM3_TEXTURECOMPOSITEALPHAMODE0	0x662
#define PM3_TEXTURECOMPOSITECOLORMODE1	0x663
#define PM3_TEXTURECOMPOSITEALPHAMODE1	0x664
#define PM3_TEXTURECOMPOSITEFACTOR0	0x665	/* constant of stage 0, ABGR (measured) */
#define PM3_TEXTURECOMPOSITEFACTOR1	0x666	/* of stage 1 */
#define PM3_TEXTUREBORDERCOLOR0		0x095	/* GL_CLAMP border, R in bits 7:0 */
#define PM3_TEXTUREBORDERCOLOR1		0x09f
/* composite stage fields, measured with tools/pm3-drm-test 25 */
#	define PM3_TC_ARG1_SHIFT		1
#	define PM3_TC_INV_ARG1			(1 << 5)	/* 1 - Arg1 */
#	define PM3_TC_ARG2_SHIFT		6
#	define PM3_TC_INV_ARG2			(1 << 10)
#	define PM3_TC_I_SHIFT			11
#	define PM3_TC_INV_I			(1 << 14)
#	define PM3_TC_SELECT_ARG2		(1 << 15)
#	define PM3_TC_OP_SHIFT			17
#	define PM3_TC_SCALE_SHIFT		21	/* 0 1/2, 1 1, 2 2, 3 4 */
#	define PM3_TC_DEFAULT			((1 << 0) | (1 << 16) | (1 << 21))	/* bit 16: Arg2 used */
#	define PM3_TC_PREV_COLOR		0
#	define PM3_TC_PREV_ALPHA		1
#	define PM3_TC_FRAG_COLOR		2
#	define PM3_TC_FRAG_ALPHA		3
#	define PM3_TC_CONST_COLOR		4
#	define PM3_TC_CONST_ALPHA		5
#	define PM3_TC_TEX0_COLOR		6
#	define PM3_TC_TEX0_ALPHA		7
#	define PM3_TC_TEX1_COLOR		8
#	define PM3_TC_TEX1_ALPHA		9
#	define PM3_TC_ZERO			10
#	define PM3_TC_I_PREV_ALPHA		0
#	define PM3_TC_I_FRAG_ALPHA		1
#	define PM3_TC_I_CONST_ALPHA		2
#	define PM3_TC_I_TEX0_ALPHA		3
#	define PM3_TC_I_TEX1_ALPHA		4
#	define PM3_TC_OP_ARG		0	/* Arg1, Arg2 with SELECT_ARG2 */
#	define PM3_TC_OP_ADD			1
#	define PM3_TC_OP_ADD_SIGNED		2	/* Arg1 + Arg2 - 0.5 */
#	define PM3_TC_OP_SUBTRACT		3	/* Arg1 - Arg2 */
#	define PM3_TC_OP_MODULATE		4
#	define PM3_TC_OP_LERP			5	/* Arg1 * (1 - I) + Arg2 * I */
#	define PM3_TC_OP_MODULATE_ADD_I	6	/* Arg1 * Arg2 + I */
#	define PM3_TC_OP_MODULATE_I_ADD	7	/* Arg1 * I + Arg2 */
#	define PM3_TC_OP_SCREEN		8	/* Arg1 + Arg2 - Arg1 * Arg2 */
#	define PM3_TC_OP_SIGNED_MODULATE	9	/* (Arg1 - 0.5) * (Arg2 - 0.5), wraps */
#define PM3_TEXTUREINDEXMODE0		0x667
#define PM3_TEXTUREINDEXMODE1		0x668
#define PM3_LOD				0x07a	/* per triangle LOD of unit 0, 8 fraction bits */
#define PM3_LOD1			0x089	/* of unit 1 */
#	define PM3_DELTA_TEXTURE1		(1 << 26)	/* S1, T1, Q1 in V0-V2 Fixed */
#	define PM3_DELTA_3D			(1 << 29)	/* 3D texture: S1 the r coordinate */
#	define PM3_VS_S1			(-0x30)	/* 0x200 group of the 0x230 store */
#define PM3_TEX1_SLOT			12	/* unit 1 levels in slots 12-15 */
#	define PM3_TIM_ENABLE			(1 << 0)
#	define PM3_TIM_WIDTH_SHIFT		1
#	define PM3_TIM_HEIGHT_SHIFT		5
#	define PM3_TIM_SWRAP_SHIFT		10	/* 0 clamp, 1 repeat, 2 mirror, 3 edge */
#	define PM3_TIM_TWRAP_SHIFT		12
#	define PM3_TIM_2D			(1 << 14)
#	define PM3_TIM_MAG_LINEAR		(1 << 15)
#	define PM3_TIM_MIN_SHIFT		16	/* GL filter order, NEAREST 0 */
#	define PM3_TIM_3D			(1 << 19)
#	define PM3_TIM_LOD			(1 << 20)
#	define PM3_TIM_DEFAULT21		(1 << 21)
#	define PM3_TRM_ENABLE			(1 << 0)
#	define PM3_TRM_WIDTH_SHIFT		1
#	define PM3_TRM_HEIGHT_SHIFT		5
#	define PM3_TRM_TEXELSIZE_SHIFT		9	/* 0 8, 1 16, 2 32 bit */
#	define PM3_TRM_BASELEVEL_SHIFT		13
#	define PM3_TRM_MAXLEVEL_SHIFT		17
#	define PM3_TRM_TYPE_SHIFT		23	/* 2 UYVY, 3 YUYV: B = Y, G = Cb, R = Cr */
#define PM3_YUVMODE			0x1e0	/* bit 0: YCbCr to RGB, full range BT.601 (measured) */
#define PM3_TEX_MAX_LEVELS		12	/* unit 0 level slots 0-11 */
#define PM3_TMW_PATCH2			(3 << 13)	/* TextureMapWidth 2x2 texel patches */
#define PM3_TEXTURELODBIASS		0x08a	/* signed, 8 fraction bits (measured) */
#define PM3_TEXTURELODBIAST		0x08b
#define PM3_LODRANGE0			0x669	/* minimum 11:0, maximum 23:12, 8 fraction bits */
#define PM3_LODRANGE1			0x66a

#endif
