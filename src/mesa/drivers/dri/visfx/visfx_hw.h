/* SPDX-License-Identifier: MIT */
/*
 * HP VISUALIZE-FX5/FX10 command stream registers and field encodings
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * From hp-visualize/docs (HP-UX 11.11 driver RE, items verified / inferred / open);
 * open fields are named where the code stops.
 */
#ifndef VISFX_HW_H
#define VISFX_HW_H

#include <stdint.h>

/* header: count << 27 | flags << 24 | register, data to consecutive registers (command-stream.md) */
#define VISFX_PKT_MAX			31
#define VISFX_PKT(n, reg)		(((uint32_t)(n) << 27) | ((uint32_t)(reg) & 0xffffff))
/* flag 2: all words to the same register (0x1aee2338, gl.md, inferred) */
#define VISFX_PKT_REPEAT(n, reg)	(VISFX_PKT(n, reg) | (2u << 24))
#define VISFX_PKT_COUNT(h)		((h) >> 27)
#define VISFX_PKT_FLAGS(h)		(((h) >> 24) & 7)
#define VISFX_PKT_REG(h)		((h) & 0xffffff)

#define VISFX_XY(x, y)			(((uint32_t)(x) << 16) | ((uint32_t)(y) & 0xffff))
/* origin words (0xa00818) carry y in the high half */
#define VISFX_YX(x, y)			(((uint32_t)(y) << 16) | ((uint32_t)(x) & 0xffff))

/* screen to screen copy, legoFbToFb_FullDepthBlt: source, destination, size + start */
#define VISFX_RECT_SRC			0xb3c010
#define VISFX_RECT_DST			0xb3c000
#define VISFX_RECT_SIZE_START		0xb3cc08
#define VISFX_RECT_SIZE			0xb3c008
#define VISFX_RECT_DST_START		0xb3cc00	/* destination + start (legoCopyTexels) */

/* 2D solid fill, legoSolid_PolyFillRect (x-2d.md, verified) */
#define VISFX_ROP			0x921110
#define  VISFX_ROP_ENABLE		0x02000000	/* | GX function, only when not GXcopy */
#define VISFX_OP_MARK			0x921114
#define  VISFX_OP_BEGIN			0x80000001
#define  VISFX_OP_END			0x00000000
#define VISFX_REG_9211E8		0x9211e8
#define VISFX_CMD			0xa00808
/* bits 15..12: extra destination buffers at the 0x921194.. page distances (stereo.md) */
/*
 * ctx+0x170 of legoInitMiscHardware: bit 31 3D fragment path, bits 21..16 ctx+0x12c = 7 for
 * RGBA visuals (ctx+0x3ac != 0), together with 0xcc1000 = 0x38; colour index: 0x80000000, 0xe74
 */
#define  VISFX_CMD_3D			0x80070000
#define  VISFX_CMD_EXTRA_BUFFERS(n)	((uint32_t)(n) << 12)
#define VISFX_BUF_DISTANCE(k)		(0x921194 + 4 * ((k) - 1))	/* buffer k = 1..3 */
#define VISFX_MAX_TARGETS		4
#define  VISFX_CMD_SOLID		0x05000880
#define VISFX_PIX_OFFSET		0xa00818
#define VISFX_COPY_MASK			0xa0082c
#define VISFX_FG			0xa0083c
#define VISFX_PMASK			0xa0084c
/* 24 bit drawables: plane mask with the top byte set (legoSolid_PolyFillRect) */
#define  VISFX_PMASK_24			0xff000000
#define VISFX_CLIP_REC			0xa0086c
#define VISFX_DST_DESC			0xa008a0	/* window / aperture descriptor */
#define VISFX_DST_BMAP			0xa008a4
#define VISFX_SRC_BMAP			0xa008a8
#define VISFX_SRC_FMT			0xa0080c	/* source format << 24 */
/* ctx+0x158 of legoSetupHardwareAccess: 0x94 untextured (legoInitMiscHardware), role inferred */
#define VISFX_FRAG_SRC			0xa00858
#define  VISFX_FRAG_SRC_DEFAULT		0x00000094
#define VISFX_ORIGIN3D			0x920818	/* 0xa00818 with x negated (legoSetupHardwareAccess) */
#define VISFX_ZBUF(k)			(0x9211c4 + 4 * (k))	/* Z descriptor per buffer record */
#define VISFX_FC_MODE			0x9211d8	/* 0 normal, 0x20000 fast clear write, 0x60000 resolve */
#define  VISFX_FC_WRITE			0x20000
#define  VISFX_FC_RESOLVE		0x60000
#define VISFX_ZCLEAR			0x921108	/* the Z clear word (bind and doFastZClear) */
/* Z / clip plane surface of 3D and the 2D clip gate: fbm 2 for windows, aux Z per drawable (gl-min-depth.md) */
#define VISFX_ZBIND			0x92113c
/* Z word bit 7: the clip plane write gate, 1 = writable */
#define  VISFX_Z_GATE			0x80
/* Z word bits 6..4: fast clear tag; 0x9211d8 0xff0a0000 = tag compare on (initFastClears) */
#define  VISFX_Z_TAG(t)			((uint32_t)(t) << 4)
#define  VISFX_Z_TAG_MASK		0x70
#define  VISFX_FC_TAGS			0xff0a0000
/* rectangle engine self copy of makeZPixelsReal: size, origin, source + start */
#define VISFX_RECT_SIZE2		0xb24000
#define VISFX_RECT_ORIGIN2		0xb20000
#define VISFX_RECT_SRC_START		0xb3cc10
/* Z word: depth << 8 | stencil (doFastZClear clear word, inferred layout) */
#define VISFX_ZWORD(z24, s)		(((uint32_t)(z24) << 8) | ((uint32_t)(s) & 0xff))
/* clip extents: 0xac1050 first corner, 0xac1054 second (x << 16 | y) */
#define VISFX_CLIP_MIN			0xac1050
#define VISFX_ENGINE_CTRL		0xb08000
/* rectangle port: origin, size; start (clearBufferRects, gl.md) */
#define VISFX_RECT_FILL			0xb2c800

/* fragment operations, legoUpdateFragOpState (gl-3d-state.md, verified) */
#define VISFX_GL_BLEND			0xd21110
#define  VISFX_BLEND_STENCIL_TEST	(1u << 28)	/* updateStencilTestEnable */
#define  VISFX_BLEND_DEPTH_TEST		(1u << 27)
#define  VISFX_BLEND_ENABLE		(1u << 25)
#define  VISFX_BLEND_MODE_LOGIC		(0u << 8)
#define  VISFX_BLEND_MODE_BLEND		(2u << 8)
#define  VISFX_BLEND_SRC(f)		((uint32_t)(f) << 4)
#define  VISFX_BLEND_DST(f)		((uint32_t)(f))
#define VISFX_GL_DEPTH			0xd21120
#define  VISFX_DEPTH_FUNC(f)		((uint32_t)(f) << 28)
#define  VISFX_DEPTH_WRITE		(1u << 20)
#define  VISFX_DEPTH_BIT9		(1u << 9)
#define  VISFX_DEPTH_BIT8		(1u << 8)
#define  VISFX_DEPTH_STENCIL_WMASK(m)	((uint32_t)(m) & 0xf)
#define VISFX_GL_STENCIL		0xd21124
#define  VISFX_STENCIL_FAIL(op)		((uint32_t)(op) << 28)
#define  VISFX_STENCIL_ZFAIL(op)	((uint32_t)(op) << 24)
#define  VISFX_STENCIL_ZPASS(op)	((uint32_t)(op) << 20)
#define  VISFX_STENCIL_FUNC(f)		((uint32_t)(f) << 16)
/* bits 11..8 value mask, 3..0 reference and REPLACE value (glStencilFunc packing, gl-stencil.md) */
#define  VISFX_STENCIL_MASK(m)		(((uint32_t)(m) & 0xf) << 8)
#define  VISFX_STENCIL_REF(r)		((uint32_t)(r) & 0xf)
/* 4 bit stencil: ref, value and write mask masked with 0xf by the HP driver (verified) */
#define  VISFX_STENCIL_BITS		4
#define VISFX_GL_ALPHA			0xd21128
#define  VISFX_ALPHA_FUNC(f)		((uint32_t)(f) << 16)
/* reference: int(ref * 65280.0), 8.8 fixed point */
#define  VISFX_ALPHA_REF_SCALE		65280.0f
#define VISFX_GL_FOG_COLOR		0xd21134
/* GL_OCCLUSION_TEST_HP (gl-occlusion.md): reset / mode written, results read back */
#define VISFX_GL_OCCL_RESET		0xd21180	/* always 0 */
#define VISFX_GL_OCCL_MODE		0xd21184	/* 0 off; HP's caller value is open */
#define  VISFX_OCCL_ON			1		/* inferred */
#define VISFX_GL_OCCL_RESULT(k)		(0xd21804 + 4 * (k))
#define VISFX_GL_OCCL_RESULT4		0xd21840
#define VISFX_GL_VIS_COUNT(k)		(0xd21900 + 4 * (k))	/* visibility counters, semantics open */
/* colour mask at the 0x400000 alias of the 2D plane mask: A << 24 | R << 16 | G << 8 | B */
#define VISFX_GL_CMASK			0xe0084c

/* rasterisation, legoUpdateRastState (gl-3d-state.md, verified) */
#define VISFX_GA_POLYMODE		0xcb0008
#define  VISFX_POLY_FRONT(m)		((uint32_t)(m) << 30)
#define  VISFX_POLY_BACK(m)		((uint32_t)(m) << 28)
#define  VISFX_POLY_CW			(1u << 27)
#define  VISFX_POLY_CULL_BACK		(1u << 26)	/* gl-raster2.md, no separate enable */
#define  VISFX_POLY_CULL_FRONT		(1u << 25)
#define  VISFX_POLY_LIGHTING		(1u << 5)	/* GL_LIGHTING (gl-light2.md) */
#define  VISFX_POLY_BASE		(1u << 11)	/* set in every HP state (legoInitGaState) */
#define  VISFX_POLY_PROJECTIVE		(1u << 0)	/* w row of projection or modelview not (0,0,0,1) (gl-min-fog.md) */
#define  VISFX_POLY_TEXSTATE		(1u << 1)	/* set by every texture update (legoUpdateTextureState, role open) */
#define  VISFX_POLY_TEXMAT		(1u << 15)	/* texture matrix 0xc80300 applied */
#define  VISFX_POLY_DSTREAD		(1u << 8)	/* blend or alpha test: destination read (gl-min-blend.md, inferred role) */
/* fog mode bits 30..28, light model bits 7 / 3 / 25, bit 0 lighting active (inferred) */
#define VISFX_GA_LIGHT_FOG		0xcb0010
#define  VISFX_LF_SPOT(m)		((uint32_t)(m) << 16)	/* bit i: GL_LIGHTi spot light */
#define  VISFX_LF_POSITIONAL(m)		((uint32_t)(m) << 8)	/* bit i: GL_LIGHTi positional */
#define  VISFX_LF_BASE			(1u << 4)	/* set in every HP state */
#define VISFX_GA_RAST			0xcb0018
/* enabled clip planes: depw count,26,3 into byte ctx+0x1bc (0xb7598), bits 31..29 of the word */
#define  VISFX_RAST_CLIP_COUNT(n)	((uint32_t)(n) << 29)
#define  VISFX_RAST_CM_FRONT		(1u << 26)	/* colour material faces and attributes */
#define  VISFX_RAST_CM_BACK		(1u << 25)
#define  VISFX_RAST_CM_AMBIENT		(1u << 24)
#define  VISFX_RAST_CM_DIFFUSE		(1u << 23)
#define  VISFX_RAST_CM_SPECULAR		(1u << 22)
#define  VISFX_RAST_CM_EMISSION		(1u << 21)
#define  VISFX_RAST_ATTEN(m)		((uint32_t)(m) << 8)	/* bit i: GL_LIGHTi attenuated */
#define  VISFX_RAST_LIGHTS(m)		((uint32_t)(m))		/* bit i: GL_LIGHTi enabled */
#define  VISFX_RAST_FLAT		(1u << 20)
#define  VISFX_RAST_BASE		(1u << 19)	/* set in every HP state */
#define  VISFX_RAST_OFS_LINE		(1u << 17)
#define  VISFX_RAST_OFS_FILL		(1u << 16)
/* point offset as bit 18 of the 18..16 group 0xe0040c tests (inferred) */
#define  VISFX_RAST_OFS_POINT		(1u << 18)
/* fog: one hot mode in 0xcb0010, code in 0xce5800 bits 1..0, colour, 5 parameter floats */
#define  VISFX_FOG_EXP2			(1u << 30)
#define  VISFX_FOG_EXP			(1u << 29)
#define  VISFX_FOG_LINEAR		(1u << 28)
#define VISFX_GA_FOG_PARAMS		0xc80e18
/* scissor merged into the clip rectangle, x1 << 16 | y1, x2 << 16 | y2 (legoWindowSetup) */
#define VISFX_SCISSOR_MIN		0xe00900
#define VISFX_SCISSOR_MAX		0xe00904
#define VISFX_GA_POFS_FACTOR		0xc80f4c
#define VISFX_GA_POFS_UNITS		0xc80f8c
#define VISFX_GA_POINT_SIZE		0xcc0410	/* the same float to 0xcc0410 and 0xcc0414 */
#define VISFX_GA_LINE_WIDTH		0xcc0418
#define  VISFX_SIZE_MIN			1.0f
#define  VISFX_SIZE_MAX			768.0f
#define VISFX_GL_LSTIPPLE		0xd01200	/* (factor - 1) << 16 | pattern */
/* polygon stipple (gl-raster2.md): enable in 0xe00404 (other fields 0 as legoInitMiscHardware) */
#define VISFX_GL_RAST_ENABLE		0xe00404
#define  VISFX_RENA_PSTIPPLE		(1u << 10)
#define  VISFX_RENA_TEX			(1u << 28)	/* set with texturing (legoUpdateTextureState) */
#define  VISFX_RENA_FOG			(1u << 22)	/* set while fog is on (gl-min-fog.md) */
#define  VISFX_RENA_ALPHA_TEST		(1u << 16)	/* GL_ALPHA_TEST (legoUpdateFragOpState, gl-3d-state.md) */
/* 2D aliases X's setupHardware and HP's clear path write: 0 and 1 (gl-2d-handover.md) */
#define VISFX_2D_TEX_CTRL		0x8e5800
#define VISFX_2D_RAST_ENABLE		0xa00404
/* pattern rows from the window bottom, MSB the leftmost pixel (both inferred), 8 per packet */
#define VISFX_GL_PSTIPPLE(k)		(0xd20480 + 0x20 * (k))
#define VISFX_RAST_CTRL			0xe0040c
#define  VISFX_RCTL_POFS		(1u << 27)
#define  VISFX_RCTL_TEX			(1u << 23)	/* set with texturing, bits 26..24 clear */
#define  VISFX_RCTL_POINT_SMOOTH	(1u << 16)
#define  VISFX_RCTL_LINE_SMOOTH		(1u << 8)
#define  VISFX_RCTL_WIDE_LINES		(1u << 9)	/* aliased width > 1 (updateLineWidthAndSmoothEnable) */
#define  VISFX_RCTL_WIDE_POINTS		(1u << 17)	/* size > 1 (updatePointSizeAndSmoothEnable) */
#define  VISFX_RCTL_LINES		(1u << 13)	/* GL_LINES with stipple: restart per segment */
#define  VISFX_RCTL_LINE_STIPPLE	(1u << 10)	/* line stipple enable (gl-raster2.md) */
#define  VISFX_RCTL_BASE		0x00300006	/* legoInitMiscHardware shadow */
#define VISFX_RAST_CTRL_LATCH		0xe00120	/* 2 after every 0xe0040c write */
/* three repeated zero words to 0xee2338, then 0xee231c: bit 2 = mode != GL_POLYGON (gl-min-draw.md) */
#define VISFX_RAST_CULL_PRE		0xee2338
#define VISFX_RAST_CULL			0xee231c
#define  VISFX_RCULL_NOT_POLYGON	(1u << 2)

/* one-time init words of legoInitMiscHardware / legoInitGaState (gl-min-draw.md, roles open) */
#define VISFX_INIT_AA0408		0xaa0408
#define VISFX_INIT_CC1000		0xcc1000
#define  VISFX_INIT_CC1000_VAL		0x00000038	/* RGBA; 0xe74 (colour index) writes raw values */
#define VISFX_INIT_D0013C		0xd0013c
#define VISFX_INIT_D01208		0xd01208
#define VISFX_INIT_ZMAX			0xd0120c	/* zmax << 8 */
#define VISFX_INIT_E00408		0xe00408
#define  VISFX_INIT_E00408_VAL		0x02100000
#define VISFX_INIT_8E5290		0x8e5290
#define VISFX_INIT_8E52E0		0x8e52e0
#define VISFX_INIT_8E5070		0x8e5070
#define VISFX_RAST_PARAMS		0xee23c0	/* 3 words, env defaults 8,8,6,8 / 4,4,8,6 / 0,0,4,6 */
#define VISFX_INIT_CB4000		0xcb4000
#define VISFX_GA_SNAP_NEG		0xc80e30	/* -1.5 * 2^24 (snap bias, inferred) */
#define VISFX_GA_SNAP_POS		0xc80e2c	/* +1.5 * 2^24 */
#define VISFX_GA_SUBPIX		0xc80e34	/* 16.0 (sub-pixel scale, inferred) */
#define VISFX_GA_SUBPIX_INV		0xc80f0c	/* 0.125 */
#define VISFX_INIT_C80774		0xc80774
#define VISFX_INIT_C80778		0xc80778
#define VISFX_INIT_C80E7C		0xc80e7c
#define VISFX_INIT_ONES			0xc901e0	/* 8 registers of 1.0 */

/* transform, legoValidateXformLights (gl-xform.md, gl-left.md) */
#define VISFX_GA_MATRIX_A		0xc80340	/* 16 floats, object to window V * P * MV */
#define VISFX_GA_MATRIX_B		0xc802c0	/* 16 floats, modelview (gl-left.md) */
#define VISFX_GA_DEPTH_RANGE		0xc803c0	/* near * S, far * S */
/* S: the 24 bit Z maximum (legoInit, gl-left.md) */
#define  VISFX_ZMAX			16777215.0f
#define VISFX_GA_VIEWPORT		0xc803c8	/* 4 floats, word layout open */

/* primitives, legoGaBegin / legoGaEnd (gl-vertex.md, verified) */
#define VISFX_GA_PRIM			0xcb0020	/* raw GL mode, GL_POINTS .. GL_POLYGON */
#define VISFX_GA_END			0xca0800
/* current edge flag 0 / 1: _hpDSM_glEdgeFlag, legoGaSetVapiState; GL_LINE polygons hide 0 edges */
#define VISFX_GA_EDGEFLAG		0xca0400
#define  VISFX_GA_END_WORD		0xdeadbeef

/* immediate mode attribute registers, legoInitGaState table (gl-vertex.md, verified) */
#define VISFX_GA_NORMAL			0xca2080	/* 3 floats */
#define VISFX_GA_RGB			0xca2100	/* 3 floats */
#define VISFX_GA_POS3			0xca2200	/* 3 floats */
#define VISFX_GA_TEX4			0xca3040	/* 4 floats strq */
#define VISFX_GA_RGBA			0xca3100	/* 4 floats */
#define VISFX_GA_POS4			0xca3200	/* 4 floats */
#define VISFX_GA_PACKED_RGB		0xee235c	/* glColor3ub: r << 24 | g << 16 | b << 8 */
#define VISFX_GA_PACKED_RGBA		0xee2360	/* glColor4ub: r << 24 | g << 16 | b << 8 | a */

/* 2D clip extents fully open, legoWindowSetup (gl-3d-state.md, verified) */
#define VISFX_CLIP_OPEN_MAX		0x7fff7fff
/* downloadTexels2D's second clip corner */
#define VISFX_CLIP_TEXEL_MAX		0x7ffe7ffe

/* texturing, legoUpdateTextureState / changeTextureMap (gl-texture.md) */
#define VISFX_TEX_CTRL			0xce5800	/* ctx+0x1ec, big endian word (gl-min-draw.md section 7) */
#define  VISFX_TEXC_ENABLE		(1u << 0)	/* texture enable (inferred role), bits 9..8 clear */
#define  VISFX_TEXC_FOG(c)		((uint32_t)(c) << 24)	/* fog code: 1 linear, 2 exp, 3 exp2 */
#define VISFX_TEX_FRAG			0xce5850	/* ctx+0x158, also 0xa00858 (legoUpdateTextureState) */
#define  VISFX_TEXF_WIDE		(1u << 30)	/* width >= 1024 */
#define  VISFX_TEXF_CPP(v)		((uint32_t)(v) << 28)	/* table 3,0,1,0,2 by bytes per texel */
#define  VISFX_TEXF_LOG2MAX(k)		((uint32_t)(k) << 24)	/* log2 largest dimension, min == mag */
#define  VISFX_TEXF_LOG2(w, h, d)	((uint32_t)(w) << 8 | (uint32_t)(h) << 4 | (uint32_t)(d))
/* closing pair of every legoUpdateTextureState / legoCopyTexels: texture commit (inferred role) */
#define VISFX_TEX_COMMIT0		0xce5860	/* 0 */
#define VISFX_TEX_COMMIT1		0xe00850	/* 1 */
#define VISFX_GA_TEX_SCALE		0xc803b4	/* w, h, d / largest dimension (inferred role) */
#define VISFX_GA_TEX_OFFSET		0xc803a8	/* 3 words, 0 */
#define VISFX_TEX_PARAM			0xce5810
#define  VISFX_TEXP_TARGET(t)		((uint32_t)(t) << 23)	/* 0 1D, 1 2D, 2 3D */
#define  VISFX_TEXP_BIT22		(1u << 22)		/* set on every update: enable (inferred) */
#define  VISFX_TEXP_MIN(f)		((uint32_t)(f) << 19)
#define  VISFX_TEXP_MAG_LINEAR		(1u << 18)
#define  VISFX_TEXP_FMT_HI(v)		((uint32_t)(v) << 15)	/* bits 17..15 per format code */
#define  VISFX_TEXP_FMT_HI_MASK		(7u << 15)
#define  VISFX_TEXP_FMT_LO(v)		((uint32_t)(v) << 12)	/* bits 14..12, code 2: 4 */
#define  VISFX_TEXP_FMT_LO_MASK		(7u << 12)
#define  VISFX_TEXP_WRAP_S(w)		((uint32_t)(w) << 8)
#define  VISFX_TEXP_WRAP_T(w)		((uint32_t)(w) << 5)
#define  VISFX_TEXP_WRAP_R(w)		((uint32_t)(w) << 2)
#define  VISFX_TEXP_WRAP_MASK		((7u << 8) | (7u << 5) | (7u << 2))
#define  VISFX_TEXP_FIELDS		(VISFX_TEXP_TARGET(3) | VISFX_TEXP_BIT22 | VISFX_TEXP_MIN(7) | \
					 VISFX_TEXP_MAG_LINEAR | VISFX_TEXP_FMT_HI_MASK | \
					 VISFX_TEXP_WRAP_MASK)
#define VISFX_TEX_LEVELS		0xce5060	/* bits 28..24 level count - 1, others open (gl-tex3.md) */
#define  VISFX_TEXL_COUNT(n)		((uint32_t)((n) - 1) << 24)
#define  VISFX_TEXL_COUNT_MASK		(0x1fu << 24)
/* level descriptor of the mip level with largest dimension 2^k (changeTextureMap, gl-left.md) */
#define VISFX_TEX_LEVEL(k)		(0xce5300 + 4 * (k))
#define VISFX_TEX_ENV			0xd20420	/* per mode / format code fields, meaning open */
#define VISFX_TEX_BORDER		0xce5650	/* border colour, packed per format code */
#define VISFX_TEX_ENV_COLOR		0xd21140	/* A << 24 | R << 16 | G << 8 | B */
#define VISFX_GA_TEX_MATRIX		0xc80300	/* 16 floats, texture matrix (inferred) */
/* texgen plane coefficient k of coordinate j (S, T, R, Q), single word packets (gl-xform.md) */
#define VISFX_GA_TEXGEN(j, k)		(0xc807c0 + 4 * (j) + 0x10 * (k))
/* 0xcb0008 texture fields: coordinate count, min != mag, texgen S/T/R/Q enables 19..16 */
#define  VISFX_POLY_TEX_COORDS(n)	((uint32_t)(n) << 20)
#define  VISFX_POLY_TEX_MINMAG		((1u << 22) | (1u << 13))
#define  VISFX_POLY_TEXGEN(j)		(1u << (19 - (j)))
#define  VISFX_TEX_CODE_RGBA		1
#define  VISFX_TEX_CODE_RGB		2

/* texel upload, kdsmTexelWritePrep / kdsmTexelWriteRGBA (gl-texture.md, verified) */
#define VISFX_HOST_DATA			0xa60000
#define VISFX_HOST_START		0xac1000	/* y << 16 | x of the next row */
#define VISFX_BYTE_LANE_W		0xa4303c
#define  VISFX_LANE_DEFAULT		0x1b1b1b1b
#define  VISFX_LANE_TEX_RGBA		0xc6c6c6c6
#define  VISFX_CMD_TEX_RGBA		0x40000000
#define VISFX_TEX_BURST			30

/* retargeter: 8 units of 14 words, program and vertex input per unit (misc-final.md) */
#define VISFX_RT_SLOTS			8
#define VISFX_RT_INPUT(n)		(0xdc2000 + 0x38 * (n))
#define VISFX_RT_PROG(n)		(0xdc3000 + 0x38 * (n))	/* 14 program words per unit */
/* default component k: destination program word, value (legoInitRetargeter) */
#define VISFX_RT_DEFAULT_DST(k)		(0xdc4000 + 4 * (k))
#define VISFX_RT_DEFAULT_VAL(k)		(0xdc4020 + 4 * (k))

/* glDrawPixels(GL_DEPTH_COMPONENT), legoDrawPixelsPipe / dsmPixelDrawZoomDepthColor (gl-drawpixels.md) */
#define VISFX_PIX_FRAG_COLOR		0x900140	/* RGBA floats of the fragments */
#define VISFX_PIX_RAST_CTRL		0xa0040c	/* 0 during the stream, then the 0xe0040c shadow */
#define VISFX_PIX_DEPTH_CMD		6		/* last word of a pixel packet */

#endif
