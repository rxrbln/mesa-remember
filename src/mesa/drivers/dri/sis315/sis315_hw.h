/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_hw.h
 * SiS 310 family 3D engine: command packets, registers and field encoders.
 *
 * Facts from docs/sis315 (3D-NOTES.md, TRACE-NOTES.md, QUEUE-NOTES.md),
 * STATIC or TRACED there; nothing here depends on Mesa, so the host test
 * tools/sis315/sis315-pkt-test.cc builds it alone.
 */

#ifndef SIS315_HW_H
#define SIS315_HW_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* Packet headers (QUEUE-NOTES "Packet framing") */
#define SIS315_PKT_REG(reg)		(0x36800000u | (reg))
#define SIS315_PKT_VERTEX		0xb68a0000u
#define SIS315_PKT_2D(type)		(0x968a0000u | (type))
#define SIS315_PKT_LEN(n)		(0x62100000u | (n))
#define SIS315_PKT_LEN_MAX		0xfffffu
#define SIS315_PKT_NIL			0x168f0000u

#define SIS315_2D_FILL			5

/* 3D registers */
#define SIS315_REG_8A84			0x8a84
#define SIS315_REG_8A88			0x8a88
#define SIS315_REG_8A8C			0x8a8c
#define SIS315_REG_8AA4			0x8aa4
#define SIS315_REG_8AA8			0x8aa8
#define SIS315_REG_VTX_MASK		0x8aac	/* one bit per vertex dword */
#define SIS315_REG_VTX_SLOT0		0x8ab0	/* component id nibbles 0..7 */
#define SIS315_REG_VTX_SLOT1		0x8ab4	/* nibbles 8..15 */
#define SIS315_REG_VTX_SLOT2		0x8ab8
#define SIS315_REG_VTX_SLOT3		0x8abc
#define SIS315_REG_VB_ADDR		0x8ac0	/* vertex data, bytes, 16 byte aligned */
#define SIS315_REG_VB_CTL		0x8ac8
#define SIS315_REG_VB_MODE		0x8ad0	/* 1 indexed, 0 packet mode */
#define SIS315_REG_8AD4			0x8ad4
#define SIS315_REG_8AD8			0x8ad8
#define SIS315_REG_VTX_8ADC		0x8adc
#define SIS315_REG_VTX_STRIDE		0x8ae0	/* [25:20] dwords per vertex */
#define SIS315_REG_8AE4			0x8ae4
#define SIS315_REG_PRIM			0x8ae8
#define SIS315_REG_ENABLE0		0x8b00
#define SIS315_REG_ENABLE1		0x8b04
#define SIS315_REG_ZSET			0x8b08
#define SIS315_REG_ZMASK		0x8b0c
#define SIS315_REG_ZADDR		0x8b14	/* VRAM offset >> 2 */
#define SIS315_REG_ALPHA		0x8b18
#define SIS315_REG_DSTSET		0x8b20
#define SIS315_REG_DSTMASK		0x8b24
#define SIS315_REG_DSTADDR		0x8b28	/* VRAM offset >> 1 */
#define SIS315_REG_8B2C			0x8b2c
#define SIS315_REG_8B30			0x8b30
#define SIS315_REG_8B38			0x8b38
#define SIS315_REG_FOG			0x8b3c
#define SIS315_REG_FOG_P0		0x8b40
#define SIS315_REG_FOG_P1		0x8b44
#define SIS315_REG_FOG_DENSITY		0x8b48
#define SIS315_REG_STENCIL		0x8b50
#define SIS315_REG_STENCIL_OP		0x8b54
#define SIS315_REG_BLEND		0x8b5c
#define SIS315_REG_BLEND_COLOR		0x8b60
#define SIS315_REG_CLIP_Y		0x8b64
#define SIS315_REG_CLIP_X		0x8b68
#define SIS315_REG_8B90			0x8b90
#define SIS315_REG_8B94			0x8b94
#define SIS315_REG_8B98			0x8b98
#define SIS315_REG_8B9C			0x8b9c
#define SIS315_REG_TEX_STAGE(s)		(0x8ba0 + 0x60 * (s))
#define SIS315_REG_TEXENV_COLOR		0x8d30
#define SIS315_REG_TEXCOMB_COLOR(s)	(0x8d34 + 4 * (s))
#define SIS315_REG_TEXCOMB_ALPHA(s)	(0x8d44 + 4 * (s))
#define SIS315_REG_END_LIST		0x8d60
#define SIS315_REG_END_PRIM		0x8d64
#define SIS315_REG_CLIPF(i)		(0x8d68 + 4 * (i))	/* 330: y0 y1 x0 x1 */
#define SIS315_REG_8D78			0x8d78
#define SIS315_REG_8D7C			0x8d7c
#define SIS315_REG_8D80			0x8d80
#define SIS315_REG_8D90(i)		(0x8d90 + 4 * (i))
#define SIS315_REG_8E90			0x8e90
#define SIS315_REG_TNL_9400		0x9400
#define SIS315_REG_TNL_9404		0x9404
#define SIS315_REG_9900			0x9900
#define SIS315_REG_9940(i)		(0x9940 + 4 * (i))
#define SIS315_REG_9A00			0x9a00
#define SIS315_REG_9A04			0x9a04

/* Texture stage block offsets */
#define SIS315_TEX_CTL			0x00
#define SIS315_TEX_FILTER		0x04
#define SIS315_TEX_SIZE			0x08
#define SIS315_TEX_BORDER		0x14
#define SIS315_TEX_LEVEL(l)		(0x18 + 4 * (l))
#define SIS315_TEX_PITCH(l)		(0x48 + 4 * ((l) / 2))
#define SIS315_TEX_MAX_LEVELS		12

/* 0x8b00 */
#define SIS315_EN0_DITHER		(1u << 0)
#define SIS315_EN0_BLEND		(1u << 1)
#define SIS315_EN0_FOG			(1u << 3)
#define SIS315_EN0_TEX_A		(1u << 9)
#define SIS315_EN0_TEX_B		(1u << 10)
#define SIS315_EN0_CULL			(1u << 11)
#define SIS315_EN0_STAGES(n)		((uint32_t)(n) << 12)
#define SIS315_EN0_ALPHA_TEST		(1u << 17)
#define SIS315_EN0_Z_TEST		(1u << 19)
#define SIS315_EN0_Z_WRITE		(1u << 20)
#define SIS315_EN0_STENCIL		(1u << 22)

/* 0x8b04 */
#define SIS315_EN1_ZMASK		(1u << 11)	/* partial Z/stencil mask */
#define SIS315_EN1_CMASK		(1u << 14)	/* partial colour mask */
#define SIS315_EN1_TEXTURE		(1u << 17)
#define SIS315_EN1_SPECULAR		(1u << 18)
#define SIS315_EN1_VERTEX_FOG		(1u << 25)

/* 0x8b20 / 0x8b08 fields */
#define SIS315_DST_RGB565		0x11u
#define SIS315_DST_ARGB8888		0x33u
#define SIS315_ROP_COPY			0xcu
#define SIS315_FUNC_ALWAYS		7u

/* 0x8b3c fog mode of the per vertex fog path */
#define SIS315_FOG_VERTEX		0x04u

/* Texture formats, stage +0x00 [31:24] */
#define SIS315_TEXFMT_X1R5G5B5		0x60u
#define SIS315_TEXFMT_A1R5G5B5		0x62u	/* D3D HAL A1R5G5B5, bitmap mask */
#define SIS315_TEXFMT_A4R4G4B4		0x63u
#define SIS315_TEXFMT_A8R8G8B8		0x73u
#define SIS315_TEXFMT_X8R8G8B8		0x74u
#define SIS315_TEXFMT_DXT1		0x19u
#define SIS315_TEXFMT_DXT3		0x1au
#define SIS315_TEXFMT_DXT5		0x1bu

/* Wrap bits, stage +0x00 [23:16] */
#define SIS315_WRAP_S_REPEAT		(0x01u << 16)
#define SIS315_WRAP_T_REPEAT		(0x02u << 16)
#define SIS315_WRAP_S_MIRROR		(0x04u << 16)
#define SIS315_WRAP_T_MIRROR		(0x08u << 16)
#define SIS315_WRAP_S_CLAMP		(0x10u << 16)
#define SIS315_WRAP_T_CLAMP		(0x20u << 16)
#define SIS315_WRAP_S_BORDER		(0x44u << 16)
#define SIS315_WRAP_T_BORDER		(0x88u << 16)

/* Filters, stage +0x04 */
#define SIS315_FILTER_MIN_LINEAR	(1u << 15)
#define SIS315_FILTER_MIP_NEAREST	(1u << 16)
#define SIS315_FILTER_MIP_LINEAR	(1u << 17)
#define SIS315_FILTER_MAG_LINEAR	(1u << 18)

/* Combiner sources (TRACE-NOTES "Texture combiners") */
#define SIS315_CSRC_HALF		0u	/* B of ADD_SIGNED */
#define SIS315_CSRC_ONE			1u
#define SIS315_CSRC_CONST		2u
#define SIS315_CSRC_PRIMARY		3u
#define SIS315_CSRC_PREVIOUS		5u
#define SIS315_CSRC_TEXTURE(s)		(6u + (s))

/* Colour operands */
#define SIS315_COP_COLOR		0u
#define SIS315_COP_INV_COLOR		1u
#define SIS315_COP_ALPHA		2u
#define SIS315_COP_INV_ALPHA		3u

#define SIS315_CARG(src, op)		(((src) << 2) | (op))
#define SIS315_AARG(src, inv)		(((src) << 1) | (inv))
#define SIS315_CARG_ZERO		SIS315_CARG(SIS315_CSRC_ONE, SIS315_COP_INV_COLOR)
#define SIS315_CARG_ONE			SIS315_CARG(SIS315_CSRC_ONE, SIS315_COP_COLOR)
#define SIS315_AARG_ZERO		SIS315_AARG(SIS315_CSRC_ONE, 1)
#define SIS315_AARG_ONE			SIS315_AARG(SIS315_CSRC_ONE, 0)

/* (A + B) * C + D, or (A - B) * C + D with sub; scale 0 1x, 1 2x, 2 4x */
static inline uint32_t
sis315_comb_color(unsigned a, unsigned b, unsigned c, unsigned d, bool sub,
                  unsigned scale, bool dot3)
{
   return (a << 26) | (b << 20) | (c << 14) | (d << 8) | (scale << 3) |
          (dot3 ? 3u : (sub ? 1u : 0u));
}

static inline uint32_t
sis315_comb_alpha(unsigned a, unsigned b, unsigned c, unsigned d, bool sub,
                  unsigned scale)
{
   return (a << 27) | (b << 22) | (c << 17) | (d << 12) | (scale << 3) |
          (sub ? 1u : 0u);
}

/* Vertex component ids of 0x8ab0 / 0x8ab4 */
#define SIS315_VC_X			0x0u
#define SIS315_VC_Y			0x1u
#define SIS315_VC_Z			0x2u
#define SIS315_VC_RHW			0x3u
#define SIS315_VC_DIFFUSE		0x6u
#define SIS315_VC_SPECULAR		0x7u
#define SIS315_VC_S0			0x8u
#define SIS315_VC_T0			0x9u
#define SIS315_VC_S1			0xau
#define SIS315_VC_T1			0xbu
#define SIS315_VC_660_S0		0xcu
#define SIS315_VC_660_T0		0xdu

/*
 * Indexed buffer mode (3D-NOTES "Vertex buffer and indexed buffer mode"):
 * the engine fetches vertices at 0x8ac0, the burst carries 16 bit indices
 * (first in bits 15:0), 0x8ae0 [19:0] their count.  The D3D HAL takes
 * vertices above 12 bytes only.
 */
#define SIS315_VB_CTL_INDEXED		0x40000000u
#define SIS315_VB_COUNT_MASK		0x000fffffu
#define SIS315_IDX_MAX			4096u	/* indices per burst */
#define SIS315_VB_MIN_DWORDS		4u

/* 0x8ae8 of the indexed mode: no inline vertices (bit 7), the ICD's 0x50,
 * bit 15 the vertex cache of the D3D HAL (INFERRED)
 */
static inline uint32_t
sis315_prim_indexed(uint32_t prim, bool vcache)
{
   return (prim & ~0x80u) | 0x50u | (vcache ? 0x8000u : 0);
}

/* Primitive classes of 0x8ae8 */
enum sis315_prim {
   SIS315_PRIM_POINTS,
   SIS315_PRIM_LINES,
   SIS315_PRIM_TRIANGLES,
};

/* Topology of 0x8ae8 [1:0], or-ed into the class word (3D-NOTES "Native strips and fans") */
enum sis315_topo {
   SIS315_TOPO_LIST = 0,
   SIS315_TOPO_STRIP = 1,
   SIS315_TOPO_FAN = 2,
};

/* GetChipVer family codes and sub ids (3D-NOTES "Chip family codes") */
#define SIS315_FAMILY_325		0x400
#define SIS315_FAMILY_330		0x800

struct sis315_chip {
   const char *name;
   uint16_t family;
   uint16_t id;
   bool tested;		/* validated on the board */
   bool no_icd_3d;	/* the vendor ICD has no render path */
};

/* Chip word as the vendor display driver reports it, variant = bits 15:8 */
const struct sis315_chip *sis315_chip_lookup(uint16_t chip, uint8_t variant);
/* Family and sub id as the kernel reports them, NULL if unknown */
const struct sis315_chip *sis315_chip_from_ids(uint16_t family, uint16_t id);

static inline bool
sis315_is_330(const struct sis315_chip *chip)
{
   return chip->family == SIS315_FAMILY_330;
}

/* Coarse Z, ICD mode 1 of family 0x400 (3D-NOTES "Coarse Z") */
#define SIS315_REG_CZ_ADDR		0x8a90
#define SIS315_REG_CZ_STEREO		0x8a94
#define SIS315_REG_CZ_PITCH		0x8a98
#define SIS315_REG_CZ_GRID		0x8a9c	/* clear << 16 | w / 4 << 8 | h / 4 */
#define SIS315_REG_CZ_CLEAR		0x8d5c
#define SIS315_8A84_CZ_MODE1		0x10000000u
#define SIS315_8A84_CZ_ZWRITE		0x08000000u
#define SIS315_CZ_CLEAR_TRIGGER		0x40u

/*
 * Memory layouts (TILING-NOTES): 315 class texture swizzle for all stages
 * (D3D HAL), Z swizzle with Z in whole 8x4 blocks (ICD ZSwizzle /
 * ZSwizzleMode, in-block order OPEN)
 */
#define SIS315_8A84_TEX_SWIZZLE		0x00200000u
#define SIS315_8A84_Z_SWIZZLE		0x00001000u
#define SIS315_ZSET_Z_SWIZZLE_MODE	0x08000000u	/* 8b08 bit 27 */
#define SIS315_ZSWZ_BLOCK_W		8
#define SIS315_ZSWZ_BLOCK_H		4

/* The ICD maps the 661 to family 0x800 */
static inline bool
sis315_has_coarse_z(const struct sis315_chip *chip)
{
   return chip->family == SIS315_FAMILY_325 && chip->id != 0x802;
}

/* SiSCheckCoarseZSize mode 1: 8x4 blocks rounded to 4 each way, 8 bytes */
struct sis315_cz_layout {
   unsigned pitch;	/* bytes */
   uint32_t grid;	/* 0x8a9c [15:0] */
   uint32_t size;
};

static inline bool
sis315_cz_layout(unsigned w, unsigned h, struct sis315_cz_layout *l)
{
   const unsigned bw = ((w + 7) / 8 + 3) & ~3u, bh = ((h + 3) / 4 + 3) & ~3u;

   if (!w || !h || bw / 4 > 0xff || bh / 4 > 0xff)
      return false;
   l->pitch = bw * 8;
   l->grid = (bw / 4) << 8 | bh / 4;
   l->size = l->pitch * bh;
   return true;
}

/* Indexed buffer mode accepted by the kernel: family 0x400 without the 661 */
static inline bool
sis315_has_vbuf(const struct sis315_chip *chip)
{
   return chip->family == SIS315_FAMILY_325 && chip->id != 0x802;
}

/* 760 and 660: Z buffer 8 pixels wider than the window */
static inline unsigned
sis315_z_extra_width(const struct sis315_chip *chip)
{
   return (chip->id == 0x801 || chip->id == 0x803) ? 8 : 0;
}

/* 660: texture coordinate ids 0xc / 0xd, slot list always with them */
static inline bool
sis315_is_660(const struct sis315_chip *chip)
{
   return chip->id == 0x801;
}

static inline uint32_t
sis315_fui(float f)
{
   uint32_t u;

   memcpy(&u, &f, 4);
   return u;
}

/* Vertex format registers of one layout */
struct sis315_vtxfmt {
   unsigned dwords;
   uint32_t stride;	/* 0x8ae0 */
   uint32_t mask;	/* 0x8aac */
   uint32_t slot[4];	/* 0x8ab0 .. 0x8abc */
   unsigned nslots;	/* slot registers written */
};

void sis315_vtxfmt_init(const struct sis315_chip *chip, unsigned ntex, bool spec,
                        struct sis315_vtxfmt *fmt);

/* 0x8ae8: flat takes the colour of the last vertex, cull_cw = bit 31 */
uint32_t sis315_prim_word(const struct sis315_chip *chip, enum sis315_prim prim,
                          bool flat, bool cull_bit);
uint32_t sis315_clear_prim_word(const struct sis315_chip *chip);

/* Inclusive clip range of 0x8b64 / 0x8b68 */
static inline uint32_t
sis315_clip_range(unsigned lo, unsigned hi)
{
   return ((lo & 0x1fffu) << 13) | (hi & 0x1fffu);
}

/*
 * Z formats of 0x8b08 [26:20] (3D-NOTES "Depth formats"): Z16 unorm, Z24S8
 * as the ICD's mode 3, Z in [23:0] as unsigned float E7 M17 (1.0 =
 * 0x800000), stencil in [31:24]
 */
enum sis315_zfmt {
   SIS315_Z_NONE,
   SIS315_Z16,
   SIS315_Z24S8,
};

uint32_t sis315_zset_format(const struct sis315_chip *chip, enum sis315_zfmt z);

/* FloatToFloat for E7 M17, depth in [0, 1]; tiny values flush to 0 */
static inline uint32_t
sis315_z24_from_float(float d)
{
   uint32_t u, e;

   if (!(d > 0.0f))
      return 0;
   if (d >= 1.0f)
      return 0x00800000;
   memcpy(&u, &d, 4);
   e = u >> 23;
   if (e < 127 - 63)
      return 0;
   return ((e - 127 + 64) << 17) | ((u & 0x7fffff) >> 6);
}

static inline float
sis315_z24_to_float(uint32_t z)
{
   uint32_t u;
   float d;

   z &= 0x00ffffff;
   if (!z)
      return 0.0f;
   u = (((z >> 17) + 63) << 23) | ((z & 0x1ffff) << 6);
   memcpy(&d, &u, 4);
   return d;
}

/* 0x8b00 / 0x8b04 frame values without the optional enables */
uint32_t sis315_en0_base(const struct sis315_chip *chip, unsigned cpp,
                         bool dither);
uint32_t sis315_en1_base(const struct sis315_chip *chip);

/* TransferTexturePitch: e << 9 | pitch >> e, e = trailing zeros (max 15) */
static inline uint32_t
sis315_tex_pitch_field(uint32_t pitch)
{
   unsigned e = pitch ? __builtin_ctz(pitch) : 0;

   if (e > 15)
      e = 15;
   return (e << 9) | ((pitch >> e) & 0x1ff);
}

/* Stage +0x04 [14:5] LOD bias, s4.5 fixed point (D3D-NOTES, STATIC) */
static inline uint32_t
sis315_tex_lod_bias(float bias)
{
   int b = (int) (bias * 32.0f);

   b = b < -512 ? -512 : b > 511 ? 511 : b;
   return ((uint32_t) b & 0x3ff) << 5;
}

#endif
