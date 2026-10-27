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
 * \file tdfx_regs.h
 * Banshee/Voodoo3 (Avenger) and VSA-100 (Napalm) 3D register fields.
 *
 * Section and page numbers refer to the Voodoo3 specification (Avenger
 * High Performance Graphics Engine, revision 1.0, 1999).  VSA-100
 * additions are taken from the Glide3 h5 sources.
 */

#ifndef TDFX_REGS_H
#define TDFX_REGS_H

#define SST_BIT(n)			(1u << (n))

/* command FIFO packets (12.1.4, 12.1.6, 12.1.7, p. 167-170) */
#define SSTCP_PKT1			1
#define SSTCP_PKT3			3
#define SSTCP_PKT4			4
#define SSTCP_REG_SHIFT			3
#define SSTCP_CHIP_SHIFT		11
#define SSTCP_PKT1_INC			SST_BIT(15)
#define SSTCP_PKT1_NWORDS_SHIFT		16
#define SSTCP_PKT4_MASK_SHIFT		15
#define SSTCP_PKT3_BDDBDD		(0 << 3)	/* independent triangles */
#define SSTCP_PKT3_BDDDDD		(1 << 3)	/* new strip or fan */
#define SSTCP_PKT3_DDDDDD		(2 << 3)	/* continued strip */
#define SSTCP_PKT3_NUMVERTEX_SHIFT	6
#define SSTCP_PKT3_MAXVERTEX		15
#define SSTCP_PKT3_PMASK_SHIFT		10
#define SSTCP_PKT3_SMODE_SHIFT		22
#define SSTCP_PKT3_PACKEDCOLOR		SST_BIT(28)

#define SST_CHIP_FBI			0x1
#define SST_CHIP_TMU0			0x2
#define SST_CHIP_TMU1			0x4

/* sSetupMode strip mode and culling (8.50, p. 125), packet 3 smode */
#define SST_SMODE_FAN			0x01
#define SST_SMODE_CULL_ENABLE		0x02
#define SST_SMODE_CULL_NEGATIVE		0x04
#define SST_SMODE_PINGPONG_DISABLE	0x08

/* sSetupMode parameters, the packet 3 parameter mask */
#define SST_SETUP_RGB			SST_BIT(0)
#define SST_SETUP_A			SST_BIT(1)
#define SST_SETUP_Z			SST_BIT(2)
#define SST_SETUP_Wfbi			SST_BIT(3)
#define SST_SETUP_W0			SST_BIT(4)
#define SST_SETUP_ST0			SST_BIT(5)
#define SST_SETUP_W1			SST_BIT(6)
#define SST_SETUP_ST1			SST_BIT(7)

/*
 * Combine units (8.20, p. 98-100; 8.67, p. 132-133):
 * ((other or zero) - (local or zero)) * factor + (zero, c_local or
 * a_local), optionally inverted.  The factor is the mselect input with
 * reverse_blend set, one minus it otherwise.  The controls have the same
 * layout in the color and alpha units of fbzColorPath and textureMode.
 */
#define SST_CU_ZERO_OTHER		SST_BIT(0)
#define SST_CU_SUB_CLOCAL		SST_BIT(1)
#define SST_CU_MSELECT_SHIFT		2
#define SST_CU_MSEL(m)			((m) << SST_CU_MSELECT_SHIFT)
#define SST_CU_REVERSE_BLEND		SST_BIT(5)
#define SST_CU_ADD_CLOCAL		SST_BIT(6)
#define SST_CU_ADD_ALOCAL		SST_BIT(7)
#define SST_CU_INVERT_OUTPUT		SST_BIT(8)
#define SST_CU_M_ZERO			0
#define SST_CU_M_CLOCAL			1
#define SST_CU_M_AOTHER			2
#define SST_CU_M_ALOCAL			3
#define SST_CU_M_TEXA			4	/* FBI: texture alpha */
#define SST_CU_M_TEXRGB			5	/* FBI color: texture RGB */
#define SST_CU_M_LODFRAC		5	/* TMU: LOD fraction */
#define SST_CU_M_ITERA			6	/* VSA-100 TMU alpha: iterated */
#define SST_CU_M_EXT			7	/* VSA-100: combineMode select */

/* fbzColorPath (8.20, p. 97) */
#define SST_RGBSELECT_SHIFT		0
#define SST_ASELECT_SHIFT		2
#define SST_SELECT_TREX			1
#define SST_SELECT_COLOR1		2
#define SST_CC_SHIFT			8
#define SST_CCA_SHIFT			17
#define SST_PARMADJUST			SST_BIT(26)
#define SST_ENTEXTUREMAP		SST_BIT(27)

/* fogMode (8.21, p. 102), the blend equation bits are VSA-100 only */
#define SST_ENFOGGING			SST_BIT(0)
#define SST_FOG_DITHER			SST_BIT(6)
#define SST_FOG_ZONES			SST_BIT(7)
#define SST_RGB_BLEND_REVERSE		SST_BIT(8)
#define SST_RGB_BLEND_SUB		SST_BIT(9)
#define SST_A_BLEND_REVERSE		SST_BIT(10)
#define SST_A_BLEND_SUB			SST_BIT(11)

/* fogTable (8.38, p. 122) */
#define SST_FOG_TABLE_ENTRIES		64

/* alphaMode (8.22, p. 104) */
#define SST_ENALPHAFUNC			SST_BIT(0)
#define SST_ALPHAFUNC_SHIFT		1
#define SST_ALPHAFUNC_GT		(4 << SST_ALPHAFUNC_SHIFT)
#define SST_ENALPHABLEND		SST_BIT(4)
#define SST_RGBSRCFACT_SHIFT		8
#define SST_RGBDSTFACT_SHIFT		12
#define SST_ASRCFACT_SHIFT		16
#define SST_ADSTFACT_SHIFT		20
#define SST_ALPHAREF_SHIFT		24

/* alpha blending factors (8.22.2, p. 106) */
#define SST_A_ZERO			0x0
#define SST_A_SRC_ALPHA			0x1
#define SST_A_COLOR			0x2	/* of the other side */
#define SST_A_DST_ALPHA			0x3
#define SST_A_ONE			0x4
#define SST_A_OMSRC_ALPHA		0x5
#define SST_A_OM_COLOR			0x6
#define SST_A_OMDST_ALPHA		0x7
#define SST_A_SAME_COLOR		0x8	/* VSA-100, own side */
#define SST_A_OM_SAME_COLOR		0x9	/* VSA-100 */
#define SST_A_SATURATE			0xf	/* source factor only */

/* fbzMode (8.24, p. 112) */
#define SST_ENRECTCLIP			SST_BIT(0)
#define SST_WBUFFER			SST_BIT(3)	/* floating point W depth */
#define SST_ENSTIPPLE			SST_BIT(2)
#define SST_ENDEPTHBUFFER		SST_BIT(4)
#define SST_ZFUNC_SHIFT			5
#define SST_ENDITHER			SST_BIT(8)
#define SST_RGBWRMASK			SST_BIT(9)
#define SST_ZAWRMASK			SST_BIT(10)
#define SST_DITHER2x2			SST_BIT(11)
#define SST_ENSTIPPLEPATTERN		SST_BIT(12)
#define SST_DRAWBUFFER_SHIFT		14	/* Voodoo2: front 0, back 1 */
#define SST_ENZBIAS			SST_BIT(16)	/* zaColor[15:0] added */
#define SST_ENALPHABUFFER		SST_BIT(18)	/* aux holds alpha */
#define SST_ENDITHERSUBTRACT		SST_BIT(19)

/* fastfillCMD (8.18, p. 96) */
#define SST_FASTFILL_NODITHER		SST_BIT(0)

/* clipLeftRight, clipLowYHighY (8.37, p. 121) */
#define SST_CLIPLEFT_SHIFT		16
#define SST_CLIPBOTTOM_SHIFT		16

/* VSA-100 renderMode */
#define SST_RM_BPP			(0x3 << 0)
#define SST_RM_16BPP			0
#define SST_RM_32BPP			2
#define SST_RM_RED_WMASK		SST_BIT(17)
#define SST_RM_GREEN_WMASK		SST_BIT(18)
#define SST_RM_BLUE_WMASK		SST_BIT(19)
#define SST_RM_ALPHA_WMASK		SST_BIT(20)
#define SST_RM_RGBA_WMASK		(SST_RM_RED_WMASK | SST_RM_GREEN_WMASK | \
					 SST_RM_BLUE_WMASK | SST_RM_ALPHA_WMASK)

/* VSA-100 stencilMode, stencilOp */
#define SST_STENCIL_REF_SHIFT		0
#define SST_STENCIL_MASK_SHIFT		8
#define SST_STENCIL_WMASK_SHIFT		16
#define SST_STENCIL_ENABLE		SST_BIT(24)
#define SST_STENCIL_FUNC_SHIFT		25
#define SST_STENCIL_SFAIL_OP_SHIFT	0
#define SST_STENCIL_ZFAIL_OP_SHIFT	4
#define SST_STENCIL_ZPASS_OP_SHIFT	8
#define SST_STENCILOP_KEEP		0
#define SST_STENCILOP_ZERO		1
#define SST_STENCILOP_REPLACE		2
#define SST_STENCILOP_INCR_CLAMP	3
#define SST_STENCILOP_DECR_CLAMP	4
#define SST_STENCILOP_INVERT		5
#define SST_STENCILOP_INCR_WRAP		6
#define SST_STENCILOP_DECR_WRAP		7

/*
 * VSA-100 combineMode of a texture unit: operand selects and inversions
 * of the color (bits 15:0) and alpha (bits 28:16) units.
 */
#define SST_CM_INVERT_OTHER_X		0
#define SST_CM_INVERT_OTHER_ZERO_MINUS_X 1
#define SST_CM_INVERT_OTHER_ONE_MINUS_X	2
#define SST_CM_INVERT_OTHER_X_MINUS_HALF 3
#define SST_CM_INVERT_LOCAL_ZERO_MINUS_X 0
#define SST_CM_INVERT_LOCAL_X		1
#define SST_CM_INVERT_LOCAL_ONE_MINUS_X	2
#define SST_CM_INVERT_LOCAL_X_MINUS_HALF 3
#define SST_CM_C_INVERT_OTHER_SHIFT	9
#define SST_CM_C_INVERT_LOCAL_SHIFT	11
#define SST_CM_C_OUTSHIFT_SHIFT		14
#define SST_CM_A_INVERT_OTHER_SHIFT	21
#define SST_CM_A_INVERT_LOCAL_SHIFT	23
#define SST_CM_A_OUTSHIFT_SHIFT		26
#define SST_CM_DISABLE_CHROMA_SUBSTITUTION SST_BIT(30)
#define SST_CM_USE_COMBINE_MODE		SST_BIT(31)

/* textureMode (8.67, p. 130) */
#define SST_TPERSP_ST			SST_BIT(0)
#define SST_TMINFILTER			SST_BIT(1)
#define SST_TMAGFILTER			SST_BIT(2)
#define SST_TCLAMPW			SST_BIT(3)
#define SST_TLODDITHER			SST_BIT(4)
#define SST_TCLAMPS			SST_BIT(6)
#define SST_TCLAMPT			SST_BIT(7)
#define SST_TFORMAT_SHIFT		8
#define SST_TRILINEAR			SST_BIT(30)	/* textureMode */
#define SST_TC_SHIFT			12
#define SST_TCA_SHIFT			21

/* texture formats (8.67, p. 132) */
#define SST_TEXFMT_ALPHA_8		2
#define SST_TEXFMT_INTENSITY_8		3
#define SST_TEXFMT_RGB_565		10
#define SST_TEXFMT_ARGB_1555		11
#define SST_TEXFMT_ARGB_4444		12
#define SST_TEXFMT_ALPHA_INTENSITY_88	13
#define SST_TEXFMT_ARGB_8888		15	/* VSA-100 */
#define SST_TEXFMT_BPP(f)		((f) < 8 ? 1 : (f) == 15 ? 4 : 2)

/* tLOD (8.68, p. 133), LOD values in 4.2 fixed point */
#define SST_LOD_FRACBITS		2
#define SST_LODMIN_SHIFT		0
#define SST_LODMAX_SHIFT		6
#define SST_LODBIAS_SHIFT		12
#define SST_LOD_ODD			SST_BIT(18)	/* trilinear: odd levels */
#define SST_LOD_S_IS_WIDER		SST_BIT(20)
#define SST_LOD_ASPECT_SHIFT		21
#define SST_TMIRRORS			SST_BIT(28)
#define SST_TMIRRORT			SST_BIT(29)
#define SST_TBIG			SST_BIT(30)	/* VSA-100 2048 levels */
#define SST_TLOD_MINMAX_INT(lodmin, lodmax) \
	(((lodmin) << (SST_LOD_FRACBITS + SST_LODMIN_SHIFT)) | \
	 ((lodmax) << (SST_LOD_FRACBITS + SST_LODMAX_SHIFT)))

#endif
