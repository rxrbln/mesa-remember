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
 * \file tdfx_hw.h
 * Register shadows and command stream emission.
 *
 * The GL state is translated into the values of the 3D registers kept in
 * struct tdfx_hw_state.  Only registers whose value changed are written
 * before the next primitive; the kernel keeps no state between
 * submissions, so all of them are written again after each one.
 */

#ifndef TDFX_HW_H
#define TDFX_HW_H

#include <stdbool.h>
#include <stdint.h>
#include "tdfx_bo.h"

struct tdfx_context;
struct tdfx_vertex;

/* Per texture unit registers */
enum tdfx_tmu_reg {
   TDFX_T_CHROMAKEY,			/* VSA-100 constant color */
   TDFX_T_CHROMARANGE,			/* VSA-100 constant color */
   TDFX_T_COMBINEMODE,			/* VSA-100 */
   TDFX_T_TEXTUREMODE,
   TDFX_T_TLOD,
   TDFX_T_TDETAIL,
   TDFX_T_TEXBASEADDR,
   TDFX_T_COUNT
};

/* Shadowed registers, ordered by chip field and address */
enum tdfx_reg {
   TDFX_R_FBZCOLORPATH,
   TDFX_R_ALPHAMODE,
   TDFX_R_FBZMODE,
   TDFX_R_CLIPLEFTRIGHT,
   TDFX_R_CLIPBOTTOMTOP,
   TDFX_R_FOGCOLOR,
   TDFX_R_ZACOLOR,
   TDFX_R_STIPPLE,
   TDFX_R_COLOR0,
   TDFX_R_COLOR1,
   TDFX_R_STENCILMODE,			/* VSA-100 */
   TDFX_R_STENCILOP,			/* VSA-100 */
   TDFX_R_COLBUFFERADDR,
   TDFX_R_COLBUFFERSTRIDE,
   TDFX_R_AUXBUFFERADDR,
   TDFX_R_AUXBUFFERSTRIDE,
   TDFX_R_FOGMODE,
   TDFX_R_RENDERMODE,			/* VSA-100 */
   TDFX_R_COMBINEMODE,			/* VSA-100 */
   TDFX_R_TMU0,
   TDFX_R_TMU1 = TDFX_R_TMU0 + TDFX_T_COUNT,
   TDFX_R_COUNT = TDFX_R_TMU1 + TDFX_T_COUNT
};

#define TDFX_R_TMU(t, r)	(TDFX_R_TMU0 + (t) * TDFX_T_COUNT + (r))
#define TDFX_R_BIT(r)		(1ull << (r))

/* Host culling of independent triangles, the setup unit culls the rest */
enum tdfx_cull {
   TDFX_CULL_NONE,
   TDFX_CULL_POSITIVE,			/* positive area */
   TDFX_CULL_NEGATIVE,
   TDFX_CULL_ALL,			/* GL_FRONT_AND_BACK */
};

struct tdfx_hw_state {
   uint32_t reg[TDFX_R_COUNT];
   struct tdfx_bo *bo[TDFX_R_COUNT];	/* buffers of address registers */
   uint64_t dirty;			/* registers to be written */
   uint64_t present;			/* registers of this chip */
   uint64_t texture_regs;		/* registers of the texture units */
   uint32_t fog_table[32];
   bool fog_table_dirty;
   bool bos_checked;			/* buffers fit into the batch */
   bool fbzcp_emitted;			/* fbzcp_last is in the stream */
   uint32_t fbzcp_last;
   enum tdfx_cull cull;
   int tri_pkt;				/* dword of an open BDDBDD packet */
   unsigned tri_end;			/* stream end after that packet */
   unsigned num_tmus;
   bool napalm;
   struct tdfx_bo *null_tex[2];		/* sampled by idle texture units */
};

/* Registers of other chips are kept in the shadow but never written */
static inline void
tdfx_hw_set(struct tdfx_hw_state *hw, unsigned r, uint32_t value)
{
   if (hw->reg[r] != value) {
      hw->reg[r] = value;
      hw->dirty |= TDFX_R_BIT(r) & hw->present;
   }
}

void tdfx_hw_set_bo(struct tdfx_hw_state *hw, unsigned r, struct tdfx_bo *bo,
                    uint32_t offset);
void tdfx_hw_set_fog_table(struct tdfx_hw_state *hw, const uint8_t *alpha);

void tdfx_hw_init(struct tdfx_context *fx, unsigned num_tmus, bool napalm);
void tdfx_hw_fini(struct tdfx_context *fx);
void tdfx_hw_lost_context(struct tdfx_context *fx);

/* drawing, vertices in the layout of fx->vtx */
void tdfx_hw_tri(struct tdfx_context *fx, const struct tdfx_vertex *a,
                 const struct tdfx_vertex *b, const struct tdfx_vertex *c);
void tdfx_hw_quad(struct tdfx_context *fx, const struct tdfx_vertex *a,
                  const struct tdfx_vertex *b, const struct tdfx_vertex *c,
                  const struct tdfx_vertex *d);
void tdfx_hw_line(struct tdfx_context *fx, const struct tdfx_vertex *a,
                  const struct tdfx_vertex *b);
void tdfx_hw_point(struct tdfx_context *fx, const struct tdfx_vertex *v);
void tdfx_hw_strip(struct tdfx_context *fx, const uint32_t *elts,
                   unsigned first, unsigned count);
void tdfx_hw_fan(struct tdfx_context *fx, const uint32_t *elts,
                 unsigned first, unsigned count);
void tdfx_hw_fill(struct tdfx_context *fx, struct tdfx_bo *bo, uint32_t pitch,
                  uint32_t cpp, uint32_t color, uint32_t wmask);
void tdfx_hw_fill_alpha(struct tdfx_context *fx, float width, float height,
                        uint8_t alpha);
void tdfx_hw_fill_cvg(struct tdfx_context *fx, unsigned buffer, uint32_t color,
                      uint32_t depth, uint32_t wmask);
void tdfx_hw_tmu_lost(struct tdfx_context *fx, unsigned tmu);

#endif
