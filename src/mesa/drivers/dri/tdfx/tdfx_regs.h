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
 * Banshee/Avenger/Napalm 3D register fields, as programmed by Glide3.
 */

#ifndef TDFX_REGS_H
#define TDFX_REGS_H

#define SST_BIT(n)			(1u << (n))

/* command FIFO packets */
#define SSTCP_PKT1			1
#define SSTCP_PKT3			3
#define SSTCP_PKT4			4
#define SSTCP_REG_SHIFT			3
#define SSTCP_CHIP_SHIFT		11
#define SSTCP_PKT1_INC			SST_BIT(15)
#define SSTCP_PKT1_NWORDS_SHIFT		16
#define SSTCP_PKT4_MASK_SHIFT		15
#define SSTCP_PKT3_BDDBDD		(0 << 3)
#define SSTCP_PKT3_BDDDDD		(1 << 3)
#define SSTCP_PKT3_DDDDDD		(2 << 3)
#define SSTCP_PKT3_NUMVERTEX_SHIFT	6
#define SSTCP_PKT3_MAXVERTEX		15
#define SSTCP_PKT3_PMASK_SHIFT		10
#define SSTCP_PKT3_SMODE_SHIFT		22
#define SSTCP_PKT3_PACKEDCOLOR		SST_BIT(28)

#define SST_CHIP_FBI			0x1
#define SST_CHIP_TMU0			0x2
#define SST_CHIP_TMU1			0x4

/* packet 3 setup mode */
#define SST_SMODE_FAN			0x01
#define SST_SMODE_CULL_ENABLE		0x02
#define SST_SMODE_CULL_NEGATIVE		0x04
#define SST_SMODE_PINGPONG_DISABLE	0x08

/* triangle setup parameters, also the packet 3 parameter mask */
#define SST_SETUP_RGB			SST_BIT(0)
#define SST_SETUP_A			SST_BIT(1)
#define SST_SETUP_Z			SST_BIT(2)
#define SST_SETUP_Wfbi			SST_BIT(3)
#define SST_SETUP_W0			SST_BIT(4)
#define SST_SETUP_ST0			SST_BIT(5)
#define SST_SETUP_W1			SST_BIT(6)
#define SST_SETUP_ST1			SST_BIT(7)

/*
 * Combine units (spec 8.20, 8.67): ((other or zero) - (local or zero)) *
 * factor + (zero, c_local or a_local), optionally inverted.  The factor
 * is the mselect input with reverse_blend set, one minus it otherwise.
 * The controls have the same layout in the color and alpha units of
 * fbzColorPath and textureMode.
 */
#define SST_CU_ZERO_OTHER		SST_BIT(0)
#define SST_CU_SUB_CLOCAL		SST_BIT(1)
#define SST_CU_MSELECT_SHIFT		2
#define SST_CU_MSEL(m)			((m) << SST_CU_MSELECT_SHIFT)
#define SST_CU_REVERSE_BLEND		SST_BIT(5)
#define SST_CU_ADD_CLOCAL		SST_BIT(6)
#define SST_CU_ADD_ALOCAL		SST_BIT(7)
#define SST_CU_INVERT_OUTPUT		SST_BIT(8)
#define SST_CU_MASK			0x1ff
#define SST_CU_M_ZERO			0
#define SST_CU_M_CLOCAL			1
#define SST_CU_M_AOTHER			2
#define SST_CU_M_ALOCAL			3
#define SST_CU_M_TEXA			4	/* FBI: texture alpha */
#define SST_CU_M_TEXRGB			5	/* FBI color: texture RGB */
#define SST_CU_M_DETAIL			4	/* TMU: detail factor */
#define SST_CU_M_LODFRAC		5	/* TMU: LOD fraction */
#define SST_CU_M_ITERA			6	/* VSA-100 alpha units */
#define SST_CU_M_EXT			7	/* VSA-100: combineMode selects */

/* fbzColorPath */
#define SST_RGBSELECT_SHIFT		0
#define SST_ASELECT_SHIFT		2
#define SST_SELECT_ITER			0
#define SST_SELECT_TREX			1
#define SST_SELECT_COLOR1		2
#define SST_LOCALSELECT			SST_BIT(4)	/* color0, else iterated */
#define SST_ALOCALSELECT_SHIFT		5
#define SST_CC_SHIFT			8
#define SST_CCA_SHIFT			17
#define SST_PARMADJUST			SST_BIT(26)
#define SST_ENTEXTUREMAP		SST_BIT(27)

/* fogMode */
#define SST_ENFOGGING			SST_BIT(0)
#define SST_FOGADD			SST_BIT(1)
#define SST_FOGMULT			SST_BIT(2)
#define SST_FOG_Z			SST_BIT(4)
#define SST_FOG_CONSTANT		SST_BIT(5)
#define SST_FOG_DITHER			SST_BIT(6)
#define SST_FOG_ZONES			SST_BIT(7)
#define SST_RGB_BLEND_REVERSE		SST_BIT(8)
#define SST_RGB_BLEND_SUB		SST_BIT(9)
#define SST_A_BLEND_REVERSE		SST_BIT(10)
#define SST_A_BLEND_SUB			SST_BIT(11)

/* fogTable */
#define SST_FOG_TABLE_ENTRIES		64

/* alphaMode */
#define SST_ENALPHAFUNC			SST_BIT(0)
#define SST_ALPHAFUNC_SHIFT		1
#define SST_ALPHAFUNC			(0x7 << SST_ALPHAFUNC_SHIFT)
#define SST_ALPHAFUNC_GT		SST_BIT(3)
#define SST_ENALPHABLEND		SST_BIT(4)
#define SST_RGBSRCFACT_SHIFT		8
#define SST_RGBDSTFACT_SHIFT		12
#define SST_ASRCFACT_SHIFT		16
#define SST_ADSTFACT_SHIFT		20
#define SST_BLENDFACT_MASK		0xffff00
#define SST_ALPHAREF_SHIFT		24
#define SST_ALPHAREF			(0xffu << SST_ALPHAREF_SHIFT)

/* alpha blending factors (spec 8.22.2) */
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

/* fbzMode */
#define SST_ENRECTCLIP			SST_BIT(0)
#define SST_ENCHROMAKEY			SST_BIT(1)
#define SST_ENSTIPPLE			SST_BIT(2)
#define SST_WBUFFER			SST_BIT(3)
#define SST_ENDEPTHBUFFER		SST_BIT(4)
#define SST_ZFUNC_SHIFT			5
#define SST_ZFUNC			(0x7 << SST_ZFUNC_SHIFT)
#define SST_ENDITHER			SST_BIT(8)
#define SST_RGBWRMASK			SST_BIT(9)
#define SST_ZAWRMASK			SST_BIT(10)
#define SST_DITHER2x2			SST_BIT(11)
#define SST_ENSTIPPLEPATTERN		SST_BIT(12)
#define SST_ENZBIAS			SST_BIT(16)
#define SST_ENALPHABUFFER		SST_BIT(18)
#define SST_ENDITHERSUBTRACT		SST_BIT(19)
#define SST_ZCOMPARE_TO_ZACOLOR		SST_BIT(20)
#define SST_DEPTH_FLOAT_SEL		SST_BIT(21)

/* fastfillCMD */
#define SST_FASTFILL_NODITHER		SST_BIT(0)

/* zaColor */
#define SST_ZACOLOR_DEPTH		0xffffff
#define SST_ZACOLOR_ALPHA_SHIFT		24

/* chromaRange */
#define SST_ENCHROMARANGE		SST_BIT(28)

/* clipLeftRight, clipBottomTop */
#define SST_CLIPLEFT_SHIFT		16
#define SST_CLIPBOTTOM_SHIFT		16

/* renderMode (Napalm) */
#define SST_RM_BPP			(0x3 << 0)
#define SST_RM_16BPP			0
#define SST_RM_32BPP			2
#define SST_RM_RED_WMASK		SST_BIT(17)
#define SST_RM_GREEN_WMASK		SST_BIT(18)
#define SST_RM_BLUE_WMASK		SST_BIT(19)
#define SST_RM_ALPHA_WMASK		SST_BIT(20)
#define SST_RM_RGBA_WMASK		(SST_RM_RED_WMASK | SST_RM_GREEN_WMASK | \
					 SST_RM_BLUE_WMASK | SST_RM_ALPHA_WMASK)

/* stencilMode, stencilOp (Napalm) */
#define SST_STENCIL_REF_SHIFT		0
#define SST_STENCIL_MASK_SHIFT		8
#define SST_STENCIL_WMASK_SHIFT		16
#define SST_STENCIL_WMASK		(0xff << SST_STENCIL_WMASK_SHIFT)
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

/* combineMode (Napalm), FBI interpretation */
#define SST_CM_CC_OTHERSELECT_IRGB	(0 << 0)
#define SST_CM_CC_OTHERSELECT_TRGB	(1 << 0)
#define SST_CM_CC_OTHERSELECT_C1_RGB	(2 << 0)
#define SST_CM_CC_OTHERSELECT_IA	(4 << 0)
#define SST_CM_CC_OTHERSELECT_TA	(5 << 0)
#define SST_CM_CC_OTHERSELECT_C1_A	(6 << 0)
#define SST_CM_CC_OTHERSELECT_ZERO	(7 << 0)
#define SST_CM_CC_LOCALSELECT_IRGB	(0 << 3)
#define SST_CM_CC_LOCALSELECT_C0_RGB	(1 << 3)
#define SST_CM_CC_LOCALSELECT_TRGB	(2 << 3)
#define SST_CM_CC_LOCALSELECT_IA	(3 << 3)
#define SST_CM_CC_LOCALSELECT_C0_A	(4 << 3)
#define SST_CM_CC_LOCALSELECT_TA	(5 << 3)
#define SST_CM_CC_LOCALSELECT_ZERO	(6 << 3)
#define SST_CM_CC_MSELECT_7_IRGB	(0 << 6)
#define SST_CM_CC_MSELECT_7_C1_RGB	(1 << 6)
#define SST_CM_CC_MSELECT_7_IA		(2 << 6)
#define SST_CM_CC_MSELECT_7_C1_A	(3 << 6)
#define SST_CM_CC_MASK			0x0000ffff
#define SST_CM_CCA_OTHERSELECT_IA	(0 << 16)
#define SST_CM_CCA_OTHERSELECT_TA	(1 << 16)
#define SST_CM_CCA_OTHERSELECT_C1_A	(2 << 16)
#define SST_CM_CCA_LOCALSELECT_IA	(0 << 18)
#define SST_CM_CCA_LOCALSELECT_C0_A	(1 << 18)
#define SST_CM_CCA_LOCALSELECT_TA	(4 << 18)
#define SST_CM_CCA_LOCALSELECT_ZERO	(5 << 18)
#define SST_CM_CCA_MASK			0x1fff0000

/* combineMode fields shared by FBI (CC/CCA) and TMU (TC/TCA) */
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
#define SST_CM_C_INVERT_ADD_LOCAL	SST_BIT(13)
#define SST_CM_C_OUTSHIFT_SHIFT		14
#define SST_CM_A_INVERT_OTHER_SHIFT	21
#define SST_CM_A_INVERT_LOCAL_SHIFT	23
#define SST_CM_A_INVERT_ADD_LOCAL	SST_BIT(25)
#define SST_CM_A_OUTSHIFT_SHIFT		26
#define SST_CM_ENABLE_TWO_PIXELS_PER_CLOCK SST_BIT(29)
#define SST_CM_DISABLE_CHROMA_SUBSTITUTION SST_BIT(30)
#define SST_CM_USE_COMBINE_MODE		SST_BIT(31)

/* combineMode, TMU interpretation */
#define SST_CM_TC_OTHERSELECT_OTHER_TRGB (0 << 0)
#define SST_CM_TC_OTHERSELECT_OTHER_TA	(1 << 0)
#define SST_CM_TC_OTHERSELECT_LOCAL_TRGB (2 << 0)
#define SST_CM_TC_OTHERSELECT_LOCAL_TA	(3 << 0)
#define SST_CM_TC_OTHERSELECT_IRGB	(4 << 0)
#define SST_CM_TC_OTHERSELECT_IA	(5 << 0)
#define SST_CM_TC_OTHERSELECT_CR_RGB	(6 << 0)
#define SST_CM_TC_OTHERSELECT_CR_A	(7 << 0)
#define SST_CM_TC_LOCALSELECT_LOCAL_TRGB (0 << 3)
#define SST_CM_TC_LOCALSELECT_LOCAL_TA	(1 << 3)
#define SST_CM_TC_LOCALSELECT_OTHER_TRGB (2 << 3)
#define SST_CM_TC_LOCALSELECT_OTHER_TA	(3 << 3)
#define SST_CM_TC_LOCALSELECT_IRGB	(4 << 3)
#define SST_CM_TC_LOCALSELECT_IA	(5 << 3)
#define SST_CM_TC_LOCALSELECT_CK_RGB	(6 << 3)
#define SST_CM_TC_LOCALSELECT_CK_A	(7 << 3)
#define SST_CM_TC_MSELECT_7_LOCAL_TRGB	(0 << 6)
#define SST_CM_TC_MSELECT_7_OTHER_TRGB	(2 << 6)
#define SST_CM_TC_MSELECT_7_IRGB	(4 << 6)
#define SST_CM_TC_MSELECT_7_IA		(5 << 6)
#define SST_CM_TC_MSELECT_7_CR_RGB	(6 << 6)
#define SST_CM_TC_MSELECT_7_CR_A	(7 << 6)
#define SST_CM_TCA_OTHERSELECT_OTHER_TA	(0 << 16)
#define SST_CM_TCA_OTHERSELECT_LOCAL_TA	(1 << 16)
#define SST_CM_TCA_OTHERSELECT_IA	(2 << 16)
#define SST_CM_TCA_OTHERSELECT_CR_A	(3 << 16)
#define SST_CM_TCA_LOCALSELECT_LOCAL_TA	(0 << 18)
#define SST_CM_TCA_LOCALSELECT_OTHER_TA	(1 << 18)
#define SST_CM_TCA_LOCALSELECT_IA	(2 << 18)
#define SST_CM_TCA_LOCALSELECT_CK_A	(3 << 18)

/* textureMode */
#define SST_TPERSP_ST			SST_BIT(0)
#define SST_TMINFILTER			SST_BIT(1)
#define SST_TMAGFILTER			SST_BIT(2)
#define SST_TCLAMPW			SST_BIT(3)
#define SST_TLODDITHER			SST_BIT(4)
#define SST_TNCCSELECT			SST_BIT(5)
#define SST_TCLAMPS			SST_BIT(6)
#define SST_TCLAMPT			SST_BIT(7)
#define SST_TFORMAT_SHIFT		8
#define SST_TFORMAT			(0xf << SST_TFORMAT_SHIFT)
#define SST_TC_SHIFT			12
#define SST_TCA_SHIFT			21
#define SST_TRILINEAR			SST_BIT(30)

/* texture formats (spec 8.67) */
#define SST_TEXFMT_ALPHA_8		2
#define SST_TEXFMT_INTENSITY_8		3
#define SST_TEXFMT_RGB_565		10
#define SST_TEXFMT_ARGB_1555		11
#define SST_TEXFMT_ARGB_4444		12
#define SST_TEXFMT_ALPHA_INTENSITY_88	13
#define SST_TEXFMT_ARGB_8888		15	/* VSA-100 */
#define SST_TEXFMT_BPP(f)		((f) < 8 ? 1 : (f) == 15 ? 4 : 2)

/* tLOD */
#define SST_LOD_FRACBITS		2
#define SST_LODMIN_SHIFT		0
#define SST_LODMIN			(0x3f << SST_LODMIN_SHIFT)
#define SST_LODMAX_SHIFT		6
#define SST_LODMAX			(0x3f << SST_LODMAX_SHIFT)
#define SST_LODBIAS_SHIFT		12
#define SST_LODBIAS			(0x3f << SST_LODBIAS_SHIFT)
#define SST_LOD_ODD			SST_BIT(18)
#define SST_LOD_TSPLIT			SST_BIT(19)
#define SST_LOD_S_IS_WIDER		SST_BIT(20)
#define SST_LOD_ASPECT_SHIFT		21
#define SST_LOD_ASPECT			(0x3 << SST_LOD_ASPECT_SHIFT)
#define SST_TMIRRORS			SST_BIT(28)
#define SST_TMIRRORT			SST_BIT(29)
#define SST_TBIG			SST_BIT(30)
#define SST_TLOD_MINMAX_INT(lodmin, lodmax) \
	(((lodmin) << (SST_LOD_FRACBITS + SST_LODMIN_SHIFT)) | \
	 ((lodmax) << (SST_LOD_FRACBITS + SST_LODMAX_SHIFT)))

#endif
