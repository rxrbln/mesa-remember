/*
 * Copyright 2026 René Rebe <rene@exactco.de>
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
 * \file impact_cmd.h
 * The 32-bit FIFO word stream of one submission and its object list, plus
 * the token builders of the GE grammar (3D command reference §4, §6c).
 * Header: [23:16] unit, [15:8] opcode, [7:0] payload bytes.
 */

#ifndef IMPACT_CMD_H
#define IMPACT_CMD_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "util/u_math.h"
#include "drm-uapi/impact_drm.h"
#include "impact_bo.h"

/* Cached GE memory/state blocks: pixel-path chain and stage parameters,
 * evaluator maps
 */
enum { IMPACT_PP_CHAIN, IMPACT_PP_STAGES, IMPACT_PP_EVAL, IMPACT_PP_NUM };

struct impact_cmdbuf {
   int fd;
   uint32_t hw_ctx;
   uint32_t flags;		/* IMPACT_SUBMIT_* of the next submission */
   uint32_t *words;
   unsigned used, size;
   struct drm_impact_submit_bo *bos;
   struct impact_bo **bo_refs;
   unsigned nr_bos, max_bos;
   unsigned next_sel, max_sel;
   uint64_t last_seq;
   unsigned num_ge;		/* GE memory writes carry one list per GE */

   /* last pixel-path blocks sent, skipped when unchanged as the vendor
    * client does (sweeps t-mip-16-nmn, pt-all-128) [T]
    */
   struct impact_pp_cache {
      uint32_t *words;
      unsigned len, max;
   } pp[IMPACT_PP_NUM];
   bool pp_off;

   /* current colour and normal words the GE holds in this submission */
   uint32_t cur_color[4], cur_normal[3];
   bool cur_color_ok, cur_normal_ok;
   bool no_submit;		/* IMPACT_DEBUG nosubmit */
   /* the GE query answers of the next submission (IMPACT_SUBMIT answers) */
   uint32_t *answers;
   unsigned nr_answers, nanswers;
};

bool impact_cmd_init(struct impact_cmdbuf *cb, int fd, unsigned max_sel,
                     unsigned num_ge);
void impact_cmd_fini(struct impact_cmdbuf *cb);
uint32_t *impact_cmd_grow(struct impact_cmdbuf *cb, unsigned n);
int impact_cmd_add_bo(struct impact_cmdbuf *cb, struct impact_bo *bo,
                      uint32_t flags);
bool impact_cmd_selectors_left(const struct impact_cmdbuf *cb, unsigned n);
int impact_cmd_submit(struct impact_cmdbuf *cb);
int impact_cmd_wait_seq(struct impact_cmdbuf *cb, uint64_t seq, bool nowait);
void impact_pp_end(struct impact_cmdbuf *cb, unsigned slot, unsigned start);
void impact_pp_invalidate(struct impact_cmdbuf *cb);

/* libGLcore sends the stage blocks with every texture load, also three equal
 * loads in a row (irixemu reload captures [T]); a reload without them after
 * a draw hung the GE (teapot's glBitmap text): the chain stays cached
 */
static inline void
impact_pp_stages_reset(struct impact_cmdbuf *cb)
{
   cb->pp[IMPACT_PP_STAGES].len = 0;
}

static inline uint32_t *
impact_cmd_space(struct impact_cmdbuf *cb, unsigned n)
{
   uint32_t *p;

   if (cb->used + n > cb->size)
      return impact_cmd_grow(cb, n);
   p = cb->words + cb->used;
   cb->used += n;
   return p;
}

/* GE opcodes (bits 15:8 of a unit 0 header), named after the GL call [T] */
enum impact_op {
   IMP_OP_INIT06 = 0x06,		/* MakeCurrent stream only */
   IMP_OP_TEX_ENABLE = 0x0b,
   IMP_OP_TEX_DISABLE = 0x0c,
   IMP_OP_LIGHTING_ON = 0x0d,
   IMP_OP_LIGHTING_OFF = 0x0e,
   IMP_OP_MATERIAL = 0x11,
   IMP_OP_LIGHT_AMBIENT = 0x12,
   IMP_OP_LIGHT_DIFFUSE = 0x13,
   IMP_OP_LIGHT_SPECULAR = 0x14,
   IMP_OP_CLEAR_COLOR_BUF = 0x15,
   IMP_OP_BEGIN = 0x16,		/* + primitive 0..9 */
   IMP_OP_END = 0x20,		/* + primitive 0..9, see impact_prim_end */
   IMP_OP_MATRIX_MODE = 0x2a,
   IMP_OP_LOAD_MATRIX = 0x2b,
   IMP_OP_LOAD_IDENTITY = 0x2c,
   IMP_OP_VIEWPORT = 0x33,
   IMP_OP_ORTHO = 0x35,
   IMP_OP_FLUSH = 0x36,
   IMP_OP_SCISSOR = 0x39,
   IMP_OP_STENCIL_MASK = 0x3a,
   IMP_OP_COLOR_MASK = 0x3b,
   IMP_OP_DEPTH_MASK = 0x3c,
   IMP_OP_ALPHA_FUNC = 0x3e,
   IMP_OP_BLEND_FUNC = 0x3f,
   IMP_OP_LOGIC_OP = 0x40,
   IMP_OP_STENCIL_FUNC = 0x41,
   IMP_OP_STENCIL_OP = 0x42,
   IMP_OP_DEPTH_FUNC = 0x43,
   IMP_OP_LINE_WIDTH = 0x45,
   IMP_OP_LINE_STIPPLE = 0x46,
   IMP_OP_SHADE_MODEL = 0x47,
   IMP_OP_DEPTH_RANGE = 0x48,
   IMP_OP_DRAW_BUFFER = 0x49,
   IMP_OP_READ_BUFFER = 0x44,
   IMP_OP_CLEAR_DEPTH_BUF = 0x4a,
   IMP_OP_CLEAR_STENCIL_BUF = 0x4c,
   IMP_OP_POINT_SIZE = 0x4d,
   IMP_OP_POLY_STIPPLE = 0x4e,
   IMP_OP_LIGHT_POSITION = 0x4f,
   IMP_OP_LIGHT_SPOT_DIR = 0x50,
   IMP_OP_LIGHT_SPOT_EXP = 0x51,	/* ..0x55: exponent, cutoff, attenuations */
   IMP_OP_LIGHT_MODEL_AMBIENT = 0x57,
   IMP_OP_LIGHT_MODEL_LOCAL = 0x58,
   IMP_OP_LIGHT_MODEL_TWO_SIDE = 0x59,
   IMP_OP_FRONT_FACE = 0x56,
   IMP_OP_TEXGEN_MODE = 0x5a,
   IMP_OP_TEXGEN_PLANE_SEL = 0x5b,
   IMP_OP_TEXGEN_PLANE = 0x5c,
   IMP_OP_TEX_DRAW_5F = 0x5f,		/* mgrTM_DrawSetup, meaning open */
   IMP_OP_BLEND_EQUATION = 0x60,
   IMP_OP_ALPHA_ENABLE = 0x64,
   IMP_OP_BLEND_ENABLE = 0x65,
   IMP_OP_DEPTH_ENABLE = 0x66,
   IMP_OP_DITHER_ENABLE = 0x67,
   IMP_OP_FOG_ENABLE = 0x68,
   IMP_OP_LINE_SMOOTH = 0x69,
   IMP_OP_LINE_STIPPLE_ENABLE = 0x6a,
   IMP_OP_LOGIC_OP_ENABLE = 0x6b,
   IMP_OP_POINT_SMOOTH = 0x6c,
   IMP_OP_POLY_STIPPLE_ENABLE = 0x6d,
   IMP_OP_SCISSOR_ENABLE = 0x6e,
   IMP_OP_STENCIL_ENABLE = 0x6f,
   IMP_OP_LIGHT_ENABLE = 0x71,
   IMP_OP_CULL_ON = 0x72,
   IMP_OP_CULL_OFF = 0x73,
   IMP_OP_CULL_FACE = 0x74,
   IMP_OP_TEXGEN_ON = 0x75,
   IMP_OP_TEXGEN_OFF = 0x76,
   IMP_OP_REGLIST = 0x7c,
   IMP_OP_REGLIST_B = 0x7f,
   IMP_OP_CRAM = 0x80,
   IMP_OP_PIXEL_XFER = 0x8d,
   IMP_OP_BITMAP = 0x94,		/* __glMgrim_Bitmap, packed rows */
   IMP_OP_TEXLOAD_BEGIN = 0x9b,
   IMP_OP_TEXLOAD_END = 0x9c,
   IMP_OP_READ_BEGIN = 0x96,
   IMP_OP_READ_END = 0x97,
   IMP_OP_LIGHT_DISABLE = 0xa0,
   IMP_OP_GE_FENCE = 0xa2,
   /* selection on the GE (3D §4.9 [T]): begin {ERAM resource}, name stack, end, done */
   IMP_OP_SEL_BEGIN = 0xcb,
   IMP_OP_INIT_NAMES = 0xc4,
   IMP_OP_LOAD_NAME = 0xc5,
   IMP_OP_POP_NAME = 0xc6,
   IMP_OP_PUSH_NAME = 0xc7,
   IMP_OP_SEL_END = 0xc9,
   IMP_OP_SEL_DONE = 0x62,
   IMP_OP_NORMALIZE = 0xa3,
   IMP_OP_CLIP_PLANE = 0xa5,
   IMP_OP_CLIP_ENABLE = 0xa6,
   IMP_OP_CLIP_DISABLE = 0xa7,
   IMP_OP_POLYGON_MODE = 0xa8,
   IMP_OP_FOG_COLOR = 0xb4,
   IMP_OP_FOG_START = 0xb5,
   IMP_OP_FOG_END = 0xb6,
   IMP_OP_FOG_DENSITY = 0xb7,
   IMP_OP_FOG_MODE = 0xb9,
   IMP_OP_CLEAR_COLOR = 0xba,
   IMP_OP_CLEAR_DEPTH = 0xbc,
   IMP_OP_CLEAR_INDEX = 0xbd,
   IMP_OP_CLEAR_STENCIL = 0xbe,
   IMP_OP_COLOR_MATERIAL_FRONT = 0xbf,
   IMP_OP_COLOR_MATERIAL_BACK = 0xc0,
   IMP_OP_COLOR_MATERIAL_BOTH = 0xc1,
   IMP_OP_COLOR_MATERIAL_ON = 0xc2,
   IMP_OP_COLOR_MATERIAL_OFF = 0xc3,
   IMP_OP_ERAM = 0xcd,
   IMP_OP_RSS_RESTORE = 0xd3,		/* __glMgrRestoreRSS */
   IMP_OP_RSS_SAVE = 0xd2,		/* __glMgrSaveRSS */
   IMP_OP_DRAW_PIX_D7 = 0xd7,		/* DrawPixels, meaning open */
   IMP_OP_BLEND_COLOR = 0xd9,
   IMP_OP_READ_DA = 0xda,		/* GetPixelsDMA end, meaning open */
   IMP_OP_READ_DB = 0xdb,		/* GetPixelsDMA, meaning open */
   IMP_OP_POLY_OFFSET = 0xe7,
   IMP_OP_POLY_OFFSET_ENABLE = 0xe8,	/* mask: FILL, LINE, POINT */
   IMP_OP_TEXMODE_SAVE = 0xe9,	/* __glMgrSaveTexmode */
   IMP_OP_DRAW_PIX_END = 0xea,
   IMP_OP_TEX_SLOT = 0xec,
   IMP_OP_BUFFER_SEL = 0xed,
   IMP_OP_READ_WAIT = 0xf2,		/* __glMgr_ReadDMAHQSetup */
};

/* Vertex attribute headers: prefix (4-n)<<29, opcode 0 vertex, 2 colour,
 * 7 normal, 8 texcoord, 0x38 raster position [T]
 */
#define IMP_VERTEX2F		0x40000008u
#define IMP_VERTEX3F		0x2000000cu
#define IMP_VERTEX4F		0x00000010u
#define IMP_COLOR4F		0x00000210u
#define IMP_COLOR4UB		0x14800204u	/* {r << 24 | g << 16 | b << 8 | a} [T] */
#define IMP_HQ_DL_EXEC		0x00080c08u	/* {handle, 0}: a kernel command list */
#define IMP_NORMAL3F		0x0000070cu
#define IMP_TEXCOORD2F		0x40000808u
#define IMP_TEXCOORD3F		0x2000080cu	/* [S] by the prefix rule */
#define IMP_TEXCOORD4F		0x00000810u	/* [S] by the prefix rule */
#define IMP_RASTERPOS3F		0x2000380cu

#define IMP_HDR(op, bytes)	(((uint32_t)(op) << 8) | (bytes))
#define IMP_UNIT(unit, op, bytes) \
   (((uint32_t)(unit) << 16) | ((uint32_t)(op) << 8) | (bytes))
#define IMP_RAW(bytes)		(0x80000000u | (uint32_t)(bytes))

/* DMA units [T] (3D §5.3, §6b, §6d) */
#define IMP_DMA_MODE		IMP_UNIT(0x08, 0x00, 4)
#define IMP_DMA_PITCH		IMP_UNIT(0x08, 0x04, 4)
#define IMP_DMA_05		IMP_UNIT(0x08, 0x05, 4)
#define IMP_DMA_OFFSET		IMP_UNIT(0x08, 0x06, 4)
#define IMP_DMA_ROWS		IMP_UNIT(0x08, 0x07, 4)
#define IMP_DMA_BYTES		IMP_UNIT(0x08, 0x08, 4)
#define IMP_DMA_CTRL		IMP_UNIT(0x08, 0x0b, 4)
#define IMP_DMA_START		IMP_UNIT(0x0e, 0x04, 0)
#define IMP_DMA_READY		IMP_UNIT(0x0e, 0x01, 0)
#define IMP_HQ_0C		IMP_UNIT(0x0c, 0x00, 4)
#define IMP_RD_BYTES		IMP_UNIT(0x0a, 0x02, 4)
#define IMP_RD_SIZE		IMP_UNIT(0x0a, 0x03, 4)
#define IMP_RD_DESC		IMP_UNIT(0x0a, 0x04, 4)
#define IMP_RD_05		IMP_UNIT(0x0a, 0x05, 4)
#define IMP_RD_06		IMP_UNIT(0x0a, 0x06, 4)
#define IMP_RD_07		IMP_UNIT(0x0a, 0x07, 4)

/* DMA control word: selector in bits 2:1 */
#define IMP_DMA_CTRL_TEX(s)	(((s) << 1) | 0xa1)	/* GL host->board */
#define IMP_DMA_CTRL_READ(s)	(((s) << 1) | 0xb9)	/* board->host */

static inline void
impact_out(struct impact_cmdbuf *cb, uint32_t w)
{
   *impact_cmd_space(cb, 1) = w;
}

static inline void
impact_op0(struct impact_cmdbuf *cb, unsigned op)
{
   impact_out(cb, IMP_HDR(op, 0));
}

static inline void
impact_op1(struct impact_cmdbuf *cb, unsigned op, uint32_t a)
{
   uint32_t *p = impact_cmd_space(cb, 2);

   p[0] = IMP_HDR(op, 4);
   p[1] = a;
}

static inline void
impact_opv(struct impact_cmdbuf *cb, unsigned op, unsigned n,
           const uint32_t *v)
{
   uint32_t *p = impact_cmd_space(cb, n + 1);

   p[0] = IMP_HDR(op, 4 * n);
   memcpy(p + 1, v, 4 * n);
}

static inline void
impact_opf(struct impact_cmdbuf *cb, unsigned op, unsigned n,
           const float *v)
{
   impact_opv(cb, op, n, (const uint32_t *) v);
}

/* libGLcore's GE fence at each glTexImage2D start, token 0xa20c {3, 0, 0}:
 * the kernel clears flag bit 17 before it and waits for the GE after it [T]
 */
static inline void
impact_ge_fence(struct impact_cmdbuf *cb)
{
   static const uint32_t v[3] = { 3, 0, 0 };

   impact_opv(cb, IMP_OP_GE_FENCE, 3, v);
}

/* libGLcore's state query 0xa20c {selector, 1, 1} (__Mgr_ReturnMode): the
 * kernel waits for the GE's answer as for the fence [T]
 */
static inline void
impact_ge_query(struct impact_cmdbuf *cb, uint32_t sel)
{
   const uint32_t v[3] = { sel, 1, 1 };

   impact_opv(cb, IMP_OP_GE_FENCE, 3, v);
}

/* unit-addressed single word command (DMA units) */
static inline void
impact_unit1(struct impact_cmdbuf *cb, uint32_t hdr, uint32_t a)
{
   uint32_t *p = impact_cmd_space(cb, 2);

   p[0] = hdr;
   p[1] = a;
}

/* A raw block, zero padded when its word count is odd [T] */
static inline uint32_t *
impact_raw(struct impact_cmdbuf *cb, unsigned nwords)
{
   uint32_t *p = impact_cmd_space(cb, 1 + nwords + (nwords & 1));

   p[0] = IMP_RAW(4 * nwords);
   if (nwords & 1)
      p[1 + nwords] = 0;
   return p + 1;
}

void impact_reglist(struct impact_cmdbuf *cb, const uint32_t (*trip)[3],
                    unsigned n);
void impact_reglist_b(struct impact_cmdbuf *cb, const uint32_t (*pair)[2],
                      unsigned n);
uint32_t *impact_gemem(struct impact_cmdbuf *cb, bool cram, uint32_t addr,
                       const uint32_t *a, unsigned na,
                       const uint32_t *b, unsigned nb);
void impact_gemem_pp(struct impact_cmdbuf *cb, bool cram, uint32_t addr,
                     const uint32_t *a, unsigned n, uint32_t zmask,
                     bool idle);

/* Words of a pixel-path stage block that describe the GE's line (counts and
 * the stage word); zero in the list of a GE that gets no data [T: 2 GE]
 */
#define IMP_PPZ_I2F	0x1du	/* I2F, LUT, clamp, expand, shift-add */
#define IMP_PPZ_SB	0x19u	/* scale/bias */
#define IMP_PPZ_CMAT	0x1bu
#define IMP_PPZ_CLEANUP	0x05u
#define IMP_PPZ_COMPRESS 0x1eu
#define IMP_PPZ_XZOOM	0x1eu
#define IMP_PPZ_YZOOM	0x07u

static inline void
impact_reg1(struct impact_cmdbuf *cb, uint32_t idx, uint32_t val,
            uint32_t tag)
{
   const uint32_t t[1][3] = { { idx, val, tag } };

   impact_reglist(cb, t, 1);
}

#endif
