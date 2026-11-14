/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pcx_hw.h
 * PowerVR Series 1 (PCX1 / PCX2) hardware definitions: registers, ISP
 * plane opcodes, region stream words, TSP and texture control words
 * (powervr-series1 Documentation/PCX-Hardware-Reference.md, values from
 * the Imagination SGL sources Source/pcx/hwtexas.h, Source/pvrlims.h).
 */

#ifndef PCX_HW_H
#define PCX_HW_H

#include <stdint.h>

#define PCX_VENDOR_NEC		0x1033
#define PCX_DEVICE_PCX1		0x002a
#define PCX_DEVICE_PCX2		0x0046

/* Register DWORD indices (BAR0) */
#define PCX_REG_SOFTRESET	0x002
#define PCX_REG_INTSTATUS	0x003
#define PCX_REG_STARTRENDER	0x005
#define PCX_REG_FOGAMOUNT	0x006
#define PCX_REG_OBJECT_OFFSET	0x007
#define PCX_REG_FOGCOL		0x00e
#define PCX_REG_CAMERA		0x00f
#define PCX_REG_PACKMODE	0x010
#define PCX_REG_LSTRIDE		0x012
#define PCX_REG_SOFADDR		0x013
#define PCX_REG_XCLIP		0x014
#define PCX_REG_IEEEFP		0x018
#define PCX_REG_BILINEAR	0x019
#define PCX_REG_FASTFOG		0x01d

#define PCX_PACKMODE_8888	0x0
#define PCX_PACKMODE_888	0x1
#define PCX_PACKMODE_565	0x2
#define PCX_PACKMODE_555	0x3
#define PCX_PACKMODE_DITHER	0x10

#define PCX_XCLIP_LEFT_EN	(1u << 12)
#define PCX_XCLIP_RIGHT_EN	(1u << 28)
#define PCX_XCLIP_RIGHT_SHIFT	16
#define PCX_XCLIP_MAX		1023

#define PCX_FOGCOL_BIT24	0x01000000u

/* BILINEAR register filter field, PCX2 global filter */
#define PCX_FILTER_BILINEAR	0x0
#define PCX_FILTER_ADAPTIVE	0x1
#define PCX_FILTER_POINT	0x3

#define PCX_CAMERA_SCALE	1023
#define PCX_FOG_ENTRIES		128

/* ISP plane opcodes (Source/hwinterf.h) */
#define PCX_ISP_FORW_VISIB	0x0
#define PCX_ISP_FORW_INVIS	0x1
#define PCX_ISP_FORW_PERP	0x2
#define PCX_ISP_TEST_SHAD_FORW	0x3
#define PCX_ISP_TEST_SHAD_PERP	0x4
#define PCX_ISP_REV_VISIB	0x5
#define PCX_ISP_REV_INVIS	0x6
#define PCX_ISP_FORW_VISIB_FP	0x8
#define PCX_ISP_FORW_INVIS_FP	0x9
#define PCX_ISP_TEST_SHAD_FORW_FP 0xb
#define PCX_ISP_TEST_SHADOW_REV	0xd
#define PCX_ISP_TEST_LIGHT_REV	0xe
#define PCX_ISP_BEGIN_TRANS	0xf

/* PCX1 (and PCX2 with IEEEFP.0 = 0) plane: opcode in word 0 [29:26] */
#define PCX1_ISP_INSTR_SHIFT	26
#define PCX1_TAG_UPPER6		0x3f000

/* PCX2_002 float to 20 bit converter erratum (Source/pmsabre.h) */
#define PCX_MAGIC_FLOAT_FIX	1.862645149231e-09f
#define PCX_MAGIC_FLOAT_FIX_BITS	0x31000000u	/* 2^-29 */
/* depth plane overflow guard of the 20 bit A / B (Source/disp.c) */
#define PCX_PLANE_MAGIC		1024.0f
/* hardware edge scale bound (Source/simulat3/hwsabren.c MAX_CENTRE) */
#define PCX_MAX_CENTRE		1024.0f

/* Region (tile) header and object pointer words */
#define PCX_REG_COMPULSARY	0x40000000u
#define PCX_REG_YPOS_SHIFT	20
#define PCX_REG_XPOS_SHIFT	15
#define PCX_REG_YSIZE_SHIFT	5
#define PCX_OBJ_PCOUNT_SHIFT	19
#define PCX_OBJ_PCOUNT_MAX	0x3ff
#define PCX_OBJ_ADDR_MASK	0x7ffff
#define PCX_OBJ_VERY_LAST	0x80000000u

#define PCX_TILE_SHIFT		5
#define PCX_TILE		32
#define PCX_MAX_X_TILES		32
#define PCX_MAX_Y_TILES		128
#define PCX_MAX_DIM		1024
#define PCX_ISP_MAX_DWORDS	(PCX_OBJ_ADDR_MASK + 1)

/* Support object plane counts (Source/pvrlims.h) */
#define PCX_DUMMY_PLANES	8
#define PCX_DUMMY_PLANES_LARGE	32
#define PCX_TRANS_START_PLANES	2
#define PCX_PLANE_CACHE		1024

/* TSP control word (Source/pcx/hwtexas.h) */
#define PCX_TSP_TEXTURE		0x80000000u
#define PCX_TSP_SMOOTH		0x40000000u
#define PCX_TSP_DISABLE_FOG	0x20000000u
#define PCX_TSP_SHADOW		0x10000000u
/* PCX2_003 blend factors as Source/dtri.c 1472-1506 sets them (untested) */
#define PCX_TSP_BLEND_ONE_DST	0x08000000u	/* MASK_BLEND_ONE_OVER_ALPHA: dst factor 1 */
#define PCX_TSP_FLAT_HIGHLIGHT	0x04000000u
#define PCX_TSP_BLEND_ONE_SRC	0x02000000u	/* MASK_BLEND_ALPHA: src factor 1 */
#define PCX_TSP_EXP_SHIFT	18
#define PCX_TSP_BILINEAR	0x00020000u	/* PCX2_003 */
#define PCX_TSP_GTRANS_SHIFT	13
#define PCX_TSP_GTRANS_MASK	0x0001e000u
#define PCX_TSP_FLIP_U		0x00001000u
#define PCX_TSP_FLIP_V		0x00000800u
#define PCX_TSP_TRANS		0x00000400u

#define PCX_TSP_PMIP_M_SHIFT	24
#define PCX_TSP_PMIP_E_SHIFT	18

/* Texture control word */
#define PCX_TEX_MIPMAPPED	0x80000000u
#define PCX_TEX_16BIT		0x40000000u
#define PCX_TEX_SIZE_SHIFT	28
#define PCX_TEX_4444		0x08000000u
#define PCX_TEX_ADDR_MASK	0x00ffffffu

/* Local memory: two 2 MB banks, addresses in 16 bit words */
#define PCX_BIG_BANK		0x100000u
#define PCX_MIP_ALIGN_U16	170
#define PCX_MIN_TEX_LOG2	5
#define PCX_MAX_TEX_LOG2	8

/* MIP level L (log2 of the size) at MAP_OFFSET[L], odd L in the other bank */
static const uint16_t pcx_map_offset[9] = {
   0x0001, 0x0002, 0x0006, 0x0016, 0x0056, 0x0156, 0x0556, 0x1556, 0x5556
};

/* TSP tags are DWORD pair indices; the low tags are reserved on PCX2 */
#define PCX_TSP_FIRST_DWORD	16

/* Parameter memories and textures are little-endian on every host */
static inline uint32_t
pcx_le32(uint32_t v)
{
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
   return __builtin_bswap32(v);
#else
   return v;
#endif
}

static inline uint16_t
pcx_le16(uint16_t v)
{
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
   return __builtin_bswap16(v);
#else
   return v;
#endif
}

#endif
