/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pcx_texfmt.h
 * Texture maps: square power of two 32 .. 256, twiddled, 555 / 4444 /
 * 332 (+ 1555 / 444 on PCX2_003), MIP chains at MAP_OFFSET with odd levels
 * in the other bank; GL images of other shapes and wrap modes placed in
 * the square map by replication or edge / border padding.
 */

#ifndef PCX_TEXFMT_H
#define PCX_TEXFMT_H

#include <stdbool.h>
#include <stdint.h>
#include "pcx_hw.h"

enum pcx_texfmt {
   PCX_TF_555,
   PCX_TF_4444,
   PCX_TF_332,			/* 8 bit, never MIP-mapped */
   PCX_TF_1555,		/* PCX2_003: 555 layout, bit 15 transparency */
   PCX_TF_444,			/* PCX2_003: 4444 layout without translucency */
};

/* Colour rewrites approximating blend functions the TSP lacks */
enum pcx_texmod {
   PCX_TEXMOD_NONE,
   PCX_TEXMOD_ADD,		/* (ONE, ONE): opacity max(rgb), colour rgb / max */
   PCX_TEXMOD_ADD_ALPHA,	/* (SRC_ALPHA, ONE): opacity a * max(rgb) */
   PCX_TEXMOD_MODULATE,		/* (DST_COLOR, ZERO): black at opacity 1 - luminance */
   PCX_TEXMOD_MODULATE_INV,	/* (ZERO, ONE_MINUS_SRC_COLOR): black at opacity luminance */
   PCX_TEXMOD_UNPREMUL,		/* (ONE, ONE_MINUS_SRC_ALPHA): rgb / a */
   PCX_TEXMOD_ATEST,		/* alpha test: alpha below the reference transparent */
   PCX_TEXMOD_ATEST_OPAQUE,	/* alpha test without blending: 0 or 255 */
};

/* How a GL image fills one direction of the map */
enum pcx_place {
   PCX_PLACE_REPEAT,		/* replicated (GL_REPEAT, hardware mirror) */
   PCX_PLACE_MIRROR,		/* replicated with mirrored copies */
   PCX_PLACE_EDGE,		/* padded with the edge texels (clamp) */
   PCX_PLACE_BORDER,		/* padded with the border colour */
   PCX_PLACE_EDGE_HALF,		/* GL_CLAMP, linear: edge and border colour 50 / 50 */
};

struct pcx_texplace {
   unsigned w, h;		/* GL image */
   unsigned n;			/* map size */
   uint8_t place_s, place_t;
   uint32_t border;		/* RGBA8 bytes r, g, b, a in memory order */
};

/* Chain layout in 16 bit words relative to the allocation */
struct pcx_texlayout {
   unsigned log2;		/* top level */
   bool mipmap;
   uint8_t fmt;
   uint32_t span;		/* u16 words per bank */
   uint32_t level_off[PCX_MAX_TEX_LOG2 + 1];	/* by level size log2 */
   bool level_bank[PCX_MAX_TEX_LOG2 + 1];	/* in the other bank */
};

void pcx_tex_layout(struct pcx_texlayout *l, unsigned log2, bool mipmap,
                    enum pcx_texfmt fmt);

uint32_t pcx_tex_control(const struct pcx_texlayout *l, uint32_t base_u16);

uint32_t pcx_twiddle(unsigned x, unsigned y);

/*
 * One map level (size n) from an RGBA8 image (stride in bytes), twiddled
 * in the hardware's 16 bit word order: out[a] is the texel word at
 * address a (n * n words, n * n / 2 for 332)
 */
void pcx_tex_build_level(const struct pcx_texplace *pl, const uint8_t *rgba,
                         unsigned stride, enum pcx_texfmt fmt,
                         enum pcx_texmod mod, uint8_t ref, uint16_t *out);

/*
 * An aligned b x b block of a 16 bit format map level (b a power of two):
 * the b * b words from the block's twiddled address on, contiguous
 */
void pcx_tex_build_block(const uint8_t *rgba, unsigned stride, unsigned b,
                         enum pcx_texfmt fmt, enum pcx_texmod mod, uint8_t ref,
                         bool white, uint16_t *out);

/* 16 bit words to little-endian DWORDs, the even address in the high half */
void pcx_tex_pack_dwords(const uint16_t *words, unsigned count, uint32_t *dst);

/* RGBA8 image rescaled bilinearly (edges clamped) to dw x dh */
void pcx_tex_resample(const uint8_t *src, unsigned w, unsigned h, unsigned stride,
                      uint8_t *dst, unsigned dw, unsigned dh);

/* 2 x 2 box filtered RGBA8 level */
void pcx_tex_box(const uint8_t *src, unsigned w, unsigned h, unsigned stride,
                 uint8_t *dst);

#endif
