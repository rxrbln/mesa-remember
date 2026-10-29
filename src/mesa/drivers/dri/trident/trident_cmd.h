/* SPDX-License-Identifier: MIT */
/*
 * Trident 3DImage 9750/9850 graphics-engine command emission.
 *
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * Builds the {reg, value} record stream the trident DRM driver's SUBMIT ioctl
 * replays to the MMIO command FIFO (BAR1 + 0x2100..0x237x).  Dependency-free so
 * it is shared by the Mesa DRI driver, the DDX, and tools/trident-test.c.
 * Register semantics are from docs/trident-3d/ (2D-NOTES, 3D-NOTES).
 */
#ifndef TRIDENT_CMD_H
#define TRIDENT_CMD_H

#include <stdint.h>

/* graphics-engine registers (BAR1 offsets) */
#define TGE_SRC1	0x2100
#define TGE_SRC2	0x2104
#define TGE_DST1	0x2108
#define TGE_DST2	0x210C
#define TGE_TEXFILTER	0x2110
#define TGE_CMD		0x2120
#define TGE_MODE	0x2124
#define TGE_TEXCTRL	0x2128
#define TGE_COLOR_FG	0x2144
#define TGE_COLOR_BG	0x2148
#define TGE_P2		0x2150
#define TGE_P3		0x2154
#define TGE_SRC_BASE	0x216C
#define TGE_DST_BASE	0x217C
/* per-vertex attribute registers, verified [V] in docs/trident-3d/3D-NOTES §1.2
 * (gates in parentheses): */
#define TGE_V_MODE	0x21C0	/* setup/slope mode word, once per triangle	*/
#define TGE_V_Z		0x21C4	/* Z/depth interpolant		(ZENABLE)	*/
#define TGE_V_CSPEC	0x21C8	/* colour: specular when textured, diffuse on	*/
				/* the no-texture short path			*/
#define TGE_V_UV	0x21CC	/* texture coord 16.16 (int<<16|frac)(textured)	*/
#define TGE_V_W		0x21D0	/* W/RHW			(PERSPECTIVE)	*/
#define TGE_V_XY	0x21D4	/* (Y<<16)|X screen pos 16.16	(always)	*/
/* texture-activate registers, RE'd from vendor fn 0xB00C6F00 (bind path);
 * sources are the §2.1-2.3 [V] texture-object fields: */
#define TGE_TEX_BASE	0x217C	/* texel surface base (= [tex+0x3c-staged])	*/
#define TGE_TEX_FMT	0x2120	/* format/dim descriptor [tex+0x3c] (state-load)	*/
#define TGE_TEX_CTRL	0x2128	/* control word [tex+0x48] (palette|bpp|0x1000)	*/
#define TGE_TEX_DIM	0x2130	/* dims ((dim-1)&0xffff)<<16 [tex+0x44]		*/
#define TGE_TEX_MIP	0x2180	/* mip base [tex+0x14]	(trace: mip chain)	*/
/* legacy unverified aliases from the first RE summary (0x2340 block) - the
 * bind path above is the verified one; kept only as a reference marker: */
#define TGE_TEX_SETUP	0x2340

/* 0x2120 opcodes / 0x2124 fire bits */
#define TGE_OP_DSTBPP(b)	(0x40000000u | (b))	/* 0=8 1=16 2=24/32 */
#define TGE_OP_FILL		0x60000000u
#define TGE_OP_END		0x70000000u
#define TGE_OP_STATE		0x80000000u
#define TGE_OP_ROP(r)		(0x90000000u | (r))
#define TGE_OP_BLIT		0xB0000000u
#define TGE_OP_MONO		0x84000000u	/* mono/pattern state latch	*/
#define TGE_FIRE		0x80400000u
#define TGE_FIRE_SOLID		0x00000200u
#define TGE_FIRE_BLIT		0x00000400u
#define TGE_FIRE_REVERSE	0x00000004u
#define TGE_FIRE_PHASE(p)	(((p) & 7u) << 18)	/* mono src bit phase */
#define TGE_FIRE_PRIM		0x80400400u	/* RenderPrimitive base	*/
#define TGE_ROP_SRCCOPY		0xCC
#define TGE_ROP_PATCOPY		0xF0

/* record buffer the SUBMIT ioctl consumes: array of (reg,val) u32 pairs */
struct tr_cmd {
	uint32_t *recs;		/* caller buffer: 2*max u32		*/
	unsigned n;		/* records emitted			*/
	unsigned max;
};

struct tr_vertex {
	int32_t x, y;		/* 16.16 screen coords			*/
	uint32_t argb;		/* packed diffuse colour		*/
	int32_t u, v;		/* 16.16 texcoords (if textured)	*/
	int32_t w;		/* 16.16 1/w (if perspective)		*/
	int32_t z;		/* depth interpolant (if zenable)	*/
};

static inline void tr_begin(struct tr_cmd *c, uint32_t *buf, unsigned max)
{
	c->recs = buf; c->n = 0; c->max = max;
}

static inline void tr_emit(struct tr_cmd *c, uint32_t reg, uint32_t val)
{
	if (c->n < c->max) { c->recs[c->n*2] = reg; c->recs[c->n*2+1] = val; c->n++; }
}

/* 2D (docs/trident-3d/2D-NOTES.md) */
void tr_2d_setup(struct tr_cmd *c, uint32_t dst_base, uint32_t pitch, int bpp_sel);
void tr_2d_fill(struct tr_cmd *c, uint32_t color, int x, int y, int w, int h,
		uint8_t rop);
void tr_2d_copy(struct tr_cmd *c, uint32_t src_base, uint32_t dst_base,
		int sx, int sy, int dx, int dy, int w, int h, uint8_t rop);
void tr_2d_colorexpand(struct tr_cmd *c, uint32_t fg, uint32_t bg,
		       uint32_t src_base, int src_phase,
		       int dx, int dy, int w, int h, uint8_t rop);

/* texture binding: fields built from the §2 [V] object layout by the caller */
struct tr_texture {
	uint32_t base;		/* texel surface base (linear VRAM offset)	*/
	uint32_t format_desc;	/* [tex+0x3c] 0xD..|(w-1)<<8|fmt (§2.2)		*/
	uint32_t control;	/* [tex+0x48] palette|bpp|0x1000 (§2.3)		*/
	uint32_t dims;		/* [tex+0x44] ((dim-1)&0xffff)<<16		*/
};

/* 3D (docs/trident-3d/3D-NOTES.md) - rasterizer only; caller does T&L */
void tr_3d_target(struct tr_cmd *c, uint32_t rt_base, int bpp_sel);
void tr_3d_tex(struct tr_cmd *c, const struct tr_texture *t);
void tr_3d_triangle(struct tr_cmd *c, const struct tr_vertex v[3],
		    int textured, int perspective, int zenable);

#endif /* TRIDENT_CMD_H */
