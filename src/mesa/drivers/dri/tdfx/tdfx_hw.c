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
 * \file tdfx_hw.c
 * Register shadows, command stream emission and primitives.
 *
 * Register fields are described in the Voodoo3 specification (Avenger
 * High Performance Graphics Engine, revision 1.0, 1999); VSA-100 additions
 * follow the Glide3 h5 sources the DRI1 driver was built against.
 */

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "main/macros.h"
#include "util/u_math.h"
#include "drm-uapi/tdfx_drm.h"
#include "tdfx_context.h"
#include "tdfx_hw.h"
#include "tdfx_regs.h"
#include "tdfx_render.h"

#define TDFX_STATE_DW		128	/* upper bound of one state emission */
#define TDFX_LIST_CHUNK		240	/* even, strip vertices per reservation */
#define TDFX_BATCH_VRAM_PERCENT	70	/* share of video memory one batch uses */
#define TDFX_PKT3_NV_MASK	(0xfu << SSTCP_PKT3_NUMVERTEX_SHIFT)
#define TDFX_PKT4_MAX_REGS	14

#define R_NAPALM	0x1	/* VSA-100 only */
#define R_RELOC		0x2	/* buffer offset, relocated by the kernel */
#define R_TEXTURE	0x4	/* only needed while texture mapping */

#define TMU_REGS(chip) \
   { TDFX_REG_CHROMAKEY, chip, R_NAPALM | R_TEXTURE }, \
   { TDFX_REG_CHROMARANGE, chip, R_NAPALM | R_TEXTURE }, \
   { TDFX_REG_COMBINEMODE, chip, R_NAPALM | R_TEXTURE }, \
   { TDFX_REG_TEXTUREMODE, chip, R_TEXTURE }, \
   { TDFX_REG_TLOD, chip, R_TEXTURE }, \
   { TDFX_REG_TDETAIL, chip, R_TEXTURE }, \
   { TDFX_REG_TEXBASEADDR, chip, R_RELOC | R_TEXTURE }

/*
 * Address and chip field of the shadowed registers (spec 12.1.4).  Most
 * FBI registers are broadcast to all chips, as the Glide3 sources write
 * them; fogMode, renderMode and the FBI combineMode only go to the FBI.
 */
static const struct {
   uint8_t addr, chip, flags;
} reg_desc[TDFX_R_COUNT] = {
   [TDFX_R_FBZCOLORPATH] = { TDFX_REG_FBZCOLORPATH, 0, 0 },
   [TDFX_R_ALPHAMODE] = { TDFX_REG_ALPHAMODE, 0, 0 },
   [TDFX_R_FBZMODE] = { TDFX_REG_FBZMODE, 0, 0 },
   [TDFX_R_CLIPLEFTRIGHT] = { TDFX_REG_CLIPLEFTRIGHT, 0, 0 },
   [TDFX_R_CLIPBOTTOMTOP] = { TDFX_REG_CLIPBOTTOMTOP, 0, 0 },
   [TDFX_R_FOGCOLOR] = { TDFX_REG_FOGCOLOR, 0, 0 },
   [TDFX_R_ZACOLOR] = { TDFX_REG_ZACOLOR, 0, 0 },
   [TDFX_R_STIPPLE] = { TDFX_REG_STIPPLE, 0, 0 },
   [TDFX_R_COLOR0] = { TDFX_REG_COLOR0, 0, 0 },
   [TDFX_R_COLOR1] = { TDFX_REG_COLOR1, 0, 0 },
   [TDFX_R_STENCILMODE] = { TDFX_REG_STENCILMODE, 0, R_NAPALM },
   [TDFX_R_STENCILOP] = { TDFX_REG_STENCILOP, 0, R_NAPALM },
   [TDFX_R_COLBUFFERADDR] = { TDFX_REG_COLBUFFERADDR, 0, R_RELOC },
   [TDFX_R_COLBUFFERSTRIDE] = { TDFX_REG_COLBUFFERSTRIDE, 0, 0 },
   [TDFX_R_AUXBUFFERADDR] = { TDFX_REG_AUXBUFFERADDR, 0, R_RELOC },
   [TDFX_R_AUXBUFFERSTRIDE] = { TDFX_REG_AUXBUFFERSTRIDE, 0, 0 },
   [TDFX_R_FOGMODE] = { TDFX_REG_FOGMODE, SST_CHIP_FBI, 0 },
   [TDFX_R_RENDERMODE] = { TDFX_REG_RENDERMODE, SST_CHIP_FBI, R_NAPALM },
   [TDFX_R_COMBINEMODE] = { TDFX_REG_COMBINEMODE, SST_CHIP_FBI, R_NAPALM },
   TMU_REGS(SST_CHIP_TMU0),
   TMU_REGS(SST_CHIP_TMU1),
};

static const uint8_t reloc_regs[] = {
   TDFX_R_COLBUFFERADDR, TDFX_R_AUXBUFFERADDR,
   TDFX_R_TMU(0, TDFX_T_TEXBASEADDR), TDFX_R_TMU(1, TDFX_T_TEXBASEADDR),
};

/* ================================================================
 * Command emission
 */

static inline uint32_t
pkt1_hdr(unsigned chip, unsigned reg, unsigned n)
{
   return SSTCP_PKT1 | (reg << SSTCP_REG_SHIFT) | (chip << SSTCP_CHIP_SHIFT) |
          SSTCP_PKT1_INC | (n << SSTCP_PKT1_NWORDS_SHIFT);
}

static uint32_t *
hw_space(tdfxContextPtr fx, unsigned ndw)
{
   fx->hw.tri_pkt = -1;
   return tdfx_cmdbuf_hw(&fx->cmdbuf, ndw);
}

static void
emit_reg(tdfxContextPtr fx, unsigned chip, unsigned reg, uint32_t value)
{
   uint32_t *dw = hw_space(fx, 2);

   if (dw) {
      dw[0] = pkt1_hdr(chip, reg, 1);
      dw[1] = value;
   }
}

/*
 * Writes the registers in mask, consecutive ones of a chip share a packet 4
 * (spec 12.1.7) with a register mask relative to the first one.
 */
static void
emit_regs(tdfxContextPtr fx, uint64_t mask)
{
   struct tdfx_hw_state *hw = &fx->hw;

   while (mask) {
      const unsigned first = ffsll(mask) - 1;
      const unsigned base = reg_desc[first].addr;
      const unsigned chip = reg_desc[first].chip;
      uint32_t regmask = 0, *dw;
      unsigned r, n = 0, last = first;

      for (r = first; r < TDFX_R_COUNT && reg_desc[r].chip == chip &&
                      reg_desc[r].addr < base + TDFX_PKT4_MAX_REGS; r++) {
         if (mask & TDFX_R_BIT(r)) {
            regmask |= 1u << (reg_desc[r].addr - base);
            last = r;
            n++;
         }
      }

      dw = hw_space(fx, 1 + n);
      if (!dw)
         return;
      *dw++ = SSTCP_PKT4 | (base << SSTCP_REG_SHIFT) |
              (chip << SSTCP_CHIP_SHIFT) | (regmask << SSTCP_PKT4_MASK_SHIFT);
      for (r = first; r <= last; r++) {
         if (!(mask & TDFX_R_BIT(r)))
            continue;
         *dw = hw->reg[r];
         if (reg_desc[r].flags & R_RELOC)
            tdfx_cmdbuf_reloc(&fx->cmdbuf, dw, hw->bo[r],
                              (reg_desc[r].flags & R_TEXTURE) ?
                              TDFX_SUBMIT_BO_READ : TDFX_SUBMIT_BO_WRITE);
         dw++;
         mask &= ~TDFX_R_BIT(r);
      }
   }
}

void
tdfx_hw_set_bo(struct tdfx_hw_state *hw, unsigned r, struct tdfx_bo *bo,
               uint32_t offset)
{
   if (hw->bo[r] != bo) {
      tdfx_bo_reference(&hw->bo[r], bo);
      hw->dirty |= TDFX_R_BIT(r) & hw->present;
      hw->bos_checked = false;
   }
   tdfx_hw_set(hw, r, offset);

   /* buffers unbound while rendering falls back to software stay unwritten */
   if (!bo)
      hw->dirty &= ~TDFX_R_BIT(r);
}

/* Difference to the next fog entry, 6.2 format, signed with fog zones */
static inline uint32_t
fog_delta(int cur, int next)
{
   return ((uint32_t) CLAMP(next - cur, -32, 31) << 2) & 0xff;
}

/*
 * fogTable (spec 8.38): 64 fog alpha values with the difference to the next
 * entry, two entries per register.
 */
void
tdfx_hw_set_fog_table(struct tdfx_hw_state *hw, const uint8_t *alpha)
{
   unsigned i;

   for (i = 0; i < 32; i++) {
      const uint32_t e0 = alpha[2 * i], e1 = alpha[2 * i + 1];
      const uint32_t n = (i == 31) ? e1 : alpha[2 * i + 2];
      const uint32_t d0 = fog_delta(e0, e1);
      const uint32_t d1 = fog_delta(e1, n);

      hw->fog_table[i] = (e1 << 24) | (d1 << 16) | (e0 << 8) | d0;
   }
   hw->fog_table_dirty = true;
   hw->dirty |= TDFX_R_BIT(TDFX_R_FOGMODE);
}

/* ================================================================
 * Validation and emission
 */

/* Writes the changed registers in mask before the next primitive */
static void
hw_emit(tdfxContextPtr fx, uint64_t mask)
{
   struct tdfx_hw_state *hw = &fx->hw;
   const uint32_t fbzcp = hw->reg[TDFX_R_FBZCOLORPATH];

   /* a nop flushes the pipeline on transitions of texture mapping */
   if ((mask & TDFX_R_BIT(TDFX_R_FBZCOLORPATH)) && hw->fbzcp_emitted &&
       ((hw->fbzcp_last ^ fbzcp) & SST_ENTEXTUREMAP))
      emit_reg(fx, 0, TDFX_REG_NOPCMD, 0);
   if (mask & TDFX_R_BIT(TDFX_R_FBZCOLORPATH)) {
      hw->fbzcp_last = fbzcp;
      hw->fbzcp_emitted = true;
   }

   emit_regs(fx, mask);
   hw->dirty &= ~mask;

   if ((hw->reg[TDFX_R_FOGMODE] & SST_ENFOGGING) && hw->fog_table_dirty) {
      uint32_t *dw = hw_space(fx, 1 + 32);

      if (dw) {
         dw[0] = pkt1_hdr(0, TDFX_REG_FOGTABLE, 32);
         memcpy(dw + 1, hw->fog_table, sizeof(hw->fog_table));
         hw->fog_table_dirty = false;
      }
   }
}

/* A batch references at most a share of the video memory */
static void
hw_check_budget(tdfxContextPtr fx, struct tdfx_bo *extra)
{
   struct tdfx_hw_state *hw = &fx->hw;
   struct tdfx_bo *bos[ARRAY_SIZE(reloc_regs) + 1];
   const uint64_t limit = fx->fxScreen->vram_avail *
                          TDFX_BATCH_VRAM_PERCENT / 100;
   unsigned i;

   /* Voodoo2 buffers never move */
   if (TDFX_IS_CVG(fx))
      return;
   for (i = 0; i < ARRAY_SIZE(reloc_regs); i++)
      bos[i] = hw->bo[reloc_regs[i]];
   bos[i] = extra;
   if (fx->cmdbuf.bo_size +
       tdfx_cmdbuf_extra_size(&fx->cmdbuf, bos, ARRAY_SIZE(bos)) > limit)
      tdfxFlushCmdBuf(fx);
}

/* Room for ndw dwords of drawing after the state, flushing if needed. */
static void
hw_prepare(tdfxContextPtr fx, unsigned ndw)
{
   struct tdfx_hw_state *hw = &fx->hw;
   uint64_t mask;

   if (!hw->bos_checked) {
      hw_check_budget(fx, NULL);
      hw->bos_checked = true;
   }

   if (!tdfx_cmdbuf_reserve(&fx->cmdbuf, ndw + TDFX_STATE_DW))
      tdfxFlushCmdBuf(fx);

   /* texture units are idle without texture mapping */
   mask = hw->dirty;
   if (!(hw->reg[TDFX_R_FBZCOLORPATH] & SST_ENTEXTUREMAP))
      mask &= ~hw->texture_regs;
   if (mask)
      hw_emit(fx, mask);
}

void
tdfx_hw_lost_context(tdfxContextPtr fx)
{
   struct tdfx_hw_state *hw = &fx->hw;
   unsigned i;

   hw->dirty = hw->present;
   for (i = 0; i < ARRAY_SIZE(reloc_regs); i++)
      if (!hw->bo[reloc_regs[i]])
         hw->dirty &= ~TDFX_R_BIT(reloc_regs[i]);
   hw->bos_checked = false;
   hw->fog_table_dirty = true;
   hw->fbzcp_emitted = false;
   hw->tri_pkt = -1;
}

void
tdfx_hw_init(tdfxContextPtr fx, unsigned num_tmus, bool napalm)
{
   struct tdfx_hw_state *hw = &fx->hw;
   unsigned r;

   memset(hw, 0, sizeof(*hw));
   hw->num_tmus = MIN2(num_tmus, 2);
   hw->napalm = napalm;
   hw->cull = TDFX_CULL_NONE;

   for (r = 0; r < TDFX_R_COUNT; r++) {
      if ((reg_desc[r].flags & R_NAPALM) && !napalm)
         continue;
      if (r >= TDFX_R_TMU(hw->num_tmus, 0))
         continue;
      hw->present |= TDFX_R_BIT(r);
      if (reg_desc[r].flags & R_TEXTURE)
         hw->texture_regs |= TDFX_R_BIT(r);
   }

   hw->reg[TDFX_R_FBZMODE] = SST_ENRECTCLIP;

   /* the Voodoo2 draws into the fixed buffers, textures are per TMU */
   if (TDFX_IS_CVG(fx)) {
      hw->present &= ~(TDFX_R_BIT(TDFX_R_COLBUFFERADDR) |
                       TDFX_R_BIT(TDFX_R_COLBUFFERSTRIDE) |
                       TDFX_R_BIT(TDFX_R_AUXBUFFERADDR) |
                       TDFX_R_BIT(TDFX_R_AUXBUFFERSTRIDE));
      hw->null_tex[0] = tdfx_bo_create(&fx->fxScreen->bom, 4096,
                                       TDFX_GEM_DOMAIN_TMU0);
      hw->null_tex[1] = hw->num_tmus > 1 ?
                        tdfx_bo_create(&fx->fxScreen->bom, 4096,
                                       TDFX_GEM_DOMAIN_TMU1) : NULL;
      if (hw->num_tmus < 2 && hw->null_tex[0])
         tdfx_bo_reference(&hw->null_tex[1], hw->null_tex[0]);
   } else {
      hw->null_tex[0] = tdfx_bo_create(&fx->fxScreen->bom, 4096,
                                       TDFX_GEM_DOMAIN_VRAM);
      if (hw->null_tex[0])
         tdfx_bo_reference(&hw->null_tex[1], hw->null_tex[0]);
   }
   tdfx_hw_lost_context(fx);
}

void
tdfx_hw_fini(tdfxContextPtr fx)
{
   struct tdfx_hw_state *hw = &fx->hw;
   unsigned r;

   for (r = 0; r < TDFX_R_COUNT; r++)
      tdfx_bo_reference(&hw->bo[r], NULL);
   tdfx_bo_reference(&hw->null_tex[0], NULL);
   tdfx_bo_reference(&hw->null_tex[1], NULL);
}

/* ================================================================
 * Drawing, packet 3 (spec 12.1.6) with vertices in the hardware layout
 */

static inline uint32_t
pkt3_hdr(tdfxContextPtr fx, uint32_t cmd, unsigned n, uint32_t smode)
{
   return SSTCP_PKT3 | (fx->vtx.pmask << SSTCP_PKT3_PMASK_SHIFT) |
          SSTCP_PKT3_PACKEDCOLOR | (smode << SSTCP_PKT3_SMODE_SHIFT) | cmd |
          (n << SSTCP_PKT3_NUMVERTEX_SHIFT);
}

/* Culling of strips and fans by the setup unit (spec 8.50) */
static inline uint32_t
cull_smode(const struct tdfx_hw_state *hw)
{
   switch (hw->cull) {
   case TDFX_CULL_POSITIVE:
      return SST_SMODE_CULL_ENABLE;
   case TDFX_CULL_NEGATIVE:
      return SST_SMODE_CULL_ENABLE | SST_SMODE_CULL_NEGATIVE;
   default:
      return SST_SMODE_PINGPONG_DISABLE;
   }
}

static inline uint32_t *
put_vertex(tdfxContextPtr fx, uint32_t *dw, const tdfxVertex *v)
{
   memcpy(dw, v, fx->vtx.size * sizeof(uint32_t));
   return dw + fx->vtx.size;
}

/* Copies vertices i ... i + n - 1 of a list, elts NULL for consecutive ones */
static uint32_t *
put_run(tdfxContextPtr fx, uint32_t *dw, const uint32_t *elts, unsigned i,
        unsigned n)
{
   const unsigned size = fx->vtx.size;

   if (elts) {
      while (n--)
         dw = put_vertex(fx, dw, TDFX_VERTEX(fx, elts[i++]));
   } else if (fx->vtx.stride == size) {
      memcpy(dw, TDFX_VERTEX(fx, i), (size_t) n * size * sizeof(uint32_t));
      dw += n * size;
   } else {
      while (n--)
         dw = put_vertex(fx, dw, TDFX_VERTEX(fx, i++));
   }
   return dw;
}

static inline uint32_t *
put_vertex_xy(tdfxContextPtr fx, uint32_t *dw, const tdfxVertex *v, float x,
              float y)
{
   dw[0] = fui(x);
   dw[1] = fui(y);
   memcpy(dw + 2, &v->argb, (fx->vtx.size - 2) * sizeof(uint32_t));
   return dw + fx->vtx.size;
}

/* Culled and zero area independent triangles are rejected on the host */
static bool
tri_culled(const struct tdfx_hw_state *hw, const tdfxVertex *a,
           const tdfxVertex *b, const tdfxVertex *c)
{
   const float dxAB = a->x - b->x, dxBC = b->x - c->x;
   const float dyAB = a->y - b->y, dyBC = b->y - c->y;
   const float area = dxAB * dyBC - dxBC * dyAB;

   if (area == 0.0f || area != area || hw->cull == TDFX_CULL_ALL)
      return true;
   if (hw->cull == TDFX_CULL_NEGATIVE)
      return area < 0.0f;
   if (hw->cull == TDFX_CULL_POSITIVE)
      return area > 0.0f;
   return false;
}

void
tdfx_hw_tri(tdfxContextPtr fx, const tdfxVertex *a, const tdfxVertex *b,
            const tdfxVertex *c)
{
   struct tdfx_hw_state *hw = &fx->hw;
   struct tdfx_cmdbuf *cb = &fx->cmdbuf;
   const unsigned vdw = fx->vtx.size;
   uint32_t *dw, hdr;

   hw_prepare(fx, 1 + 3 * vdw);
   if (tri_culled(hw, a, b, c))
      return;

   hdr = pkt3_hdr(fx, SSTCP_PKT3_BDDBDD, 0, SST_SMODE_PINGPONG_DISABLE);

   /* append to the previous independent triangle packet when possible */
   if (hw->tri_pkt >= 0 && cb->hw_pkt >= 0 && hw->tri_pkt > cb->hw_pkt &&
       hw->tri_end == cb->used &&
       (cb->buf[hw->tri_pkt] & ~TDFX_PKT3_NV_MASK) == hdr &&
       ((cb->buf[hw->tri_pkt] & TDFX_PKT3_NV_MASK) >>
        SSTCP_PKT3_NUMVERTEX_SHIFT) + 3 <= SSTCP_PKT3_MAXVERTEX) {
      const int pkt = hw->tri_pkt;

      dw = tdfx_cmdbuf_hw(cb, 3 * vdw);
      if (!dw)
         return;
      cb->buf[pkt] += 3 << SSTCP_PKT3_NUMVERTEX_SHIFT;
   } else {
      dw = hw_space(fx, 1 + 3 * vdw);
      if (!dw)
         return;
      hw->tri_pkt = dw - cb->buf;
      *dw++ = hdr | (3 << SSTCP_PKT3_NUMVERTEX_SHIFT);
   }
   dw = put_vertex(fx, dw, a);
   dw = put_vertex(fx, dw, b);
   put_vertex(fx, dw, c);
   hw->tri_end = cb->used;
}

/* Strip or fan packets of n vertices, the first one starts the primitive */
static void
emit_list(tdfxContextPtr fx, uint32_t smode, const tdfxVertex *center,
          const uint32_t *elts, unsigned first, unsigned n)
{
   const unsigned vdw = fx->vtx.size;
   bool begin = true;

   while (n) {
      const unsigned m = MIN2(n + (center ? 1 : 0), SSTCP_PKT3_MAXVERTEX);
      const unsigned run = m - (center ? 1 : 0);
      uint32_t *dw = hw_space(fx, 1 + m * vdw);

      if (!dw)
         return;
      *dw++ = pkt3_hdr(fx, begin ? SSTCP_PKT3_BDDDDD : SSTCP_PKT3_DDDDDD, m,
                       smode);
      if (center)
         dw = put_vertex(fx, dw, center);
      put_run(fx, dw, elts, first, run);
      first += run;
      n -= run;
      center = NULL;
      begin = false;
   }
}

static inline unsigned
list_dw(tdfxContextPtr fx, unsigned n)
{
   return n * fx->vtx.size + DIV_ROUND_UP(n, SSTCP_PKT3_MAXVERTEX);
}

/*
 * Vertices first ... first + count - 1, or their elts, as a triangle strip.
 * A strip is restarted at an even vertex when the command stream is full.
 */
void
tdfx_hw_strip(tdfxContextPtr fx, const uint32_t *elts, unsigned first,
              unsigned count)
{
   const uint32_t smode = cull_smode(&fx->hw);
   unsigned i = 0;

   if (fx->hw.cull == TDFX_CULL_ALL)
      return;

   while (i + 2 < count) {
      const unsigned n = MIN2(count - i, TDFX_LIST_CHUNK);

      hw_prepare(fx, list_dw(fx, n));
      emit_list(fx, smode, NULL, elts, first + i, n);
      if (i + n >= count)
         break;
      i += n - 2;
   }
}

/* Later pieces of a fan repeat the center and the last rim vertex */
void
tdfx_hw_fan(tdfxContextPtr fx, const uint32_t *elts, unsigned first,
            unsigned count)
{
   const uint32_t smode = SST_SMODE_FAN | cull_smode(&fx->hw);
   unsigned rim = 1;

   if (fx->hw.cull == TDFX_CULL_ALL)
      return;

   while (rim + 1 < count) {
      const unsigned n = MIN2(count - rim, TDFX_LIST_CHUNK - 1);

      hw_prepare(fx, list_dw(fx, n + 1));
      emit_list(fx, smode, TDFX_VERTEX(fx, elts ? elts[first] : first),
                elts, first + rim, n);
      if (rim + n >= count)
         break;
      rim += n - 1;
   }
}

void
tdfx_hw_quad(tdfxContextPtr fx, const tdfxVertex *a, const tdfxVertex *b,
             const tdfxVertex *c, const tdfxVertex *d)
{
   const unsigned vdw = fx->vtx.size;
   uint32_t *dw;

   if (fx->hw.cull == TDFX_CULL_ALL)
      return;

   hw_prepare(fx, 1 + 4 * vdw);
   dw = hw_space(fx, 1 + 4 * vdw);
   if (!dw)
      return;
   *dw++ = pkt3_hdr(fx, SSTCP_PKT3_BDDDDD, 4,
                    SST_SMODE_FAN | cull_smode(&fx->hw));
   dw = put_vertex(fx, dw, d);
   dw = put_vertex(fx, dw, a);
   dw = put_vertex(fx, dw, b);
   put_vertex(fx, dw, c);
}

/* A line is a strip of two triangles one pixel wide, from low to high y */
void
tdfx_hw_line(tdfxContextPtr fx, const tdfxVertex *a, const tdfxVertex *b)
{
   const unsigned vdw = fx->vtx.size;
   float ax, ay, bx, by, dx, ady;
   uint32_t *dw;

   hw_prepare(fx, 1 + 4 * vdw);

   if (b->y < a->y) {
      const tdfxVertex *t = a;
      a = b;
      b = t;
   }
   ax = a->x + (LINE_X_OFFSET - TRI_X_OFFSET);
   ay = a->y + (LINE_Y_OFFSET - TRI_Y_OFFSET);
   bx = b->x + (LINE_X_OFFSET - TRI_X_OFFSET);
   by = b->y + (LINE_Y_OFFSET - TRI_Y_OFFSET);
   ady = by - ay;
   dx = fabsf(bx - ax);
   if (dx >= ady && dx == 0.0f)
      return;

   dw = hw_space(fx, 1 + 4 * vdw);
   if (!dw)
      return;
   *dw++ = pkt3_hdr(fx, SSTCP_PKT3_BDDDDD, 4, 0);
   if (dx >= ady) {
      dw = put_vertex_xy(fx, dw, b, bx, by - 0.5f);
      dw = put_vertex_xy(fx, dw, a, ax, ay - 0.5f);
      dw = put_vertex_xy(fx, dw, b, bx, by + 0.5f);
      put_vertex_xy(fx, dw, a, ax, ay + 0.5f);
   } else {
      dw = put_vertex_xy(fx, dw, b, bx - 0.5f, by);
      dw = put_vertex_xy(fx, dw, a, ax - 0.5f, ay);
      dw = put_vertex_xy(fx, dw, b, bx + 0.5f, by);
      put_vertex_xy(fx, dw, a, ax + 0.5f, ay);
   }
}

/*
 * A point is a small triangle covering the pixel center.  The first two
 * vertices carry no parameters, the setup unit evaluates them at the
 * third one, which lies on the pixel center.
 */
void
tdfx_hw_point(tdfxContextPtr fx, const tdfxVertex *v)
{
   const float x = floorf(v->x + (PNT_X_OFFSET - TRI_X_OFFSET));
   const float y = floorf(v->y + (PNT_Y_OFFSET - TRI_Y_OFFSET));
   uint32_t *dw;

   hw_prepare(fx, 6 + fx->vtx.size);
   dw = hw_space(fx, 6 + fx->vtx.size);
   if (!dw)
      return;

   dw[0] = SSTCP_PKT3 | SSTCP_PKT3_BDDDDD | (2 << SSTCP_PKT3_NUMVERTEX_SHIFT);
   dw[1] = fui(x + 1.0f);
   dw[2] = fui(y + 1.0f);
   dw[3] = fui(x + 1.0f);
   dw[4] = fui(y + 0.5f);
   dw[5] = pkt3_hdr(fx, SSTCP_PKT3_DDDDDD, 1, 0);
   put_vertex_xy(fx, dw + 6, v, x + 0.5f, y + 0.5f);
}

/* ================================================================
 * Buffer clears
 */

/*
 * Fills the clip rectangle of a buffer with color1 by the FASTFILL command
 * (spec 8.18, 8.74.3), dithering off.  The aux buffer is filled as color
 * buffer since the aux plane part of FASTFILL does not work with SDRAM.
 * wmask holds the renderMode channel write enables of VSA-100.
 */
void
tdfx_hw_fill(tdfxContextPtr fx, struct tdfx_bo *bo, uint32_t pitch,
             uint32_t cpp, uint32_t color, uint32_t wmask)
{
   struct tdfx_hw_state *hw = &fx->hw;
   const unsigned ndw = hw->napalm ? 13 : 9;
   uint32_t *dw;
   unsigned n = 0;

   hw_check_budget(fx, bo);
   hw_prepare(fx, ndw);
   dw = hw_space(fx, ndw);
   if (!dw)
      return;

   dw[n++] = SSTCP_PKT4 | (TDFX_REG_COLBUFFERADDR << SSTCP_REG_SHIFT) |
             (0x3 << SSTCP_PKT4_MASK_SHIFT);
   dw[n] = 0;
   tdfx_cmdbuf_reloc(&fx->cmdbuf, &dw[n++], bo, TDFX_SUBMIT_BO_WRITE);
   dw[n++] = pitch;
   dw[n++] = pkt1_hdr(0, TDFX_REG_FBZMODE, 1);
   dw[n++] = SST_ENRECTCLIP | SST_RGBWRMASK;
   dw[n++] = pkt1_hdr(0, TDFX_REG_COLOR1, 1);
   dw[n++] = color;
   if (hw->napalm) {
      dw[n++] = pkt1_hdr(SST_CHIP_FBI, TDFX_REG_RENDERMODE, 1);
      dw[n++] = (hw->reg[TDFX_R_RENDERMODE] &
                 ~(SST_RM_RGBA_WMASK | SST_RM_BPP)) |
                (cpp == 4 ? SST_RM_32BPP : SST_RM_16BPP) | wmask;
      dw[n++] = pkt1_hdr(0, TDFX_REG_STENCILMODE, 1);
      dw[n++] = 0;
   }
   dw[n++] = pkt1_hdr(0, TDFX_REG_FASTFILLCMD, 1);
   dw[n] = SST_FASTFILL_NODITHER;

   /* the regular state is written again before the next primitive */
   hw->dirty |= (TDFX_R_BIT(TDFX_R_COLBUFFERSTRIDE) |
                 TDFX_R_BIT(TDFX_R_FBZMODE) | TDFX_R_BIT(TDFX_R_COLOR1) |
                 TDFX_R_BIT(TDFX_R_RENDERMODE) |
                 TDFX_R_BIT(TDFX_R_STENCILMODE)) & hw->present;
   if (hw->bo[TDFX_R_COLBUFFERADDR])
      hw->dirty |= TDFX_R_BIT(TDFX_R_COLBUFFERADDR);
}

/*
 * Fills the clip rectangle of the alpha planes with a constant alpha quad,
 * the aux part of fastfillCMD does not work with SDRAM (spec 8.18).
 */
void
tdfx_hw_fill_alpha(tdfxContextPtr fx, float width, float height,
                   uint8_t alpha)
{
   struct tdfx_hw_state *hw = &fx->hw;
   const uint32_t cu = SST_CU_ZERO_OTHER | SST_CU_REVERSE_BLEND |
                       SST_CU_ADD_CLOCAL;
   const uint32_t fbzcp = SST_PARMADJUST | (cu << SST_CC_SHIFT) |
                          (cu << SST_CCA_SHIFT);
   const float v[4][2] = { { 0, 0 }, { width, 0 }, { 0, height },
                           { width, height } };
   uint32_t *dw;
   unsigned i, n = 0, nop, ndw;

   hw_prepare(fx, 2 + 4 + 2 + 1 + 4 * 3);

   /* a nop flushes the pipeline when texture mapping ends, as in hw_emit */
   nop = hw->fbzcp_emitted && (hw->fbzcp_last & SST_ENTEXTUREMAP);
   ndw = (nop ? 2 : 0) + 4 + 2 + 1 + 4 * 3;
   dw = hw_space(fx, ndw);
   if (!dw)
      return;

   if (nop) {
      dw[n++] = pkt1_hdr(0, TDFX_REG_NOPCMD, 1);
      dw[n++] = 0;
   }
   dw[n++] = SSTCP_PKT4 | (TDFX_REG_FBZCOLORPATH << SSTCP_REG_SHIFT) |
             (0x7 << SSTCP_PKT4_MASK_SHIFT);
   dw[n++] = fbzcp;
   dw[n++] = 0;					/* fogMode */
   dw[n++] = 0;					/* alphaMode */
   dw[n++] = pkt1_hdr(0, TDFX_REG_FBZMODE, 1);
   dw[n++] = SST_ENRECTCLIP | SST_ENALPHABUFFER | SST_ZAWRMASK;
   dw[n++] = SSTCP_PKT3 | ((SST_SETUP_RGB | SST_SETUP_A) <<
                           SSTCP_PKT3_PMASK_SHIFT) |
             SSTCP_PKT3_PACKEDCOLOR |
             (SST_SMODE_PINGPONG_DISABLE << SSTCP_PKT3_SMODE_SHIFT) |
             SSTCP_PKT3_BDDDDD | (4 << SSTCP_PKT3_NUMVERTEX_SHIFT);
   for (i = 0; i < 4; i++) {
      dw[n++] = fui(v[i][0]);
      dw[n++] = fui(v[i][1]);
      dw[n++] = (uint32_t) alpha << 24;
   }

   hw->fbzcp_last = fbzcp;
   hw->fbzcp_emitted = true;
   hw->dirty |= (TDFX_R_BIT(TDFX_R_FBZCOLORPATH) | TDFX_R_BIT(TDFX_R_FOGMODE) |
                 TDFX_R_BIT(TDFX_R_ALPHAMODE) | TDFX_R_BIT(TDFX_R_FBZMODE)) &
                hw->present;
}

/*
 * Voodoo2: fills the clip rectangle of the front (0) or back (1) buffer
 * with color1 and the aux buffer with the zaColor depth, as selected by
 * the RGB and depth write masks in wmask (spec 5.24).
 */
void
tdfx_hw_fill_cvg(tdfxContextPtr fx, unsigned buffer, uint32_t color,
                 uint32_t depth, uint32_t wmask)
{
   struct tdfx_hw_state *hw = &fx->hw;
   uint32_t *dw;

   hw_prepare(fx, 8);
   dw = hw_space(fx, 8);
   if (!dw)
      return;

   dw[0] = pkt1_hdr(0, TDFX_REG_FBZMODE, 1);
   dw[1] = SST_ENRECTCLIP | (buffer << SST_DRAWBUFFER_SHIFT) | wmask;
   dw[2] = pkt1_hdr(0, TDFX_REG_COLOR1, 1);
   dw[3] = color;
   dw[4] = pkt1_hdr(0, TDFX_REG_ZACOLOR, 1);
   dw[5] = depth;
   dw[6] = pkt1_hdr(0, TDFX_REG_FASTFILLCMD, 1);
   dw[7] = 0;

   hw->dirty |= (TDFX_R_BIT(TDFX_R_FBZMODE) | TDFX_R_BIT(TDFX_R_COLOR1) |
                 TDFX_R_BIT(TDFX_R_ZACOLOR)) & hw->present;
}

/* Voodoo2: a texture download replaced the texture state of a TMU */
void
tdfx_hw_tmu_lost(tdfxContextPtr fx, unsigned tmu)
{
   struct tdfx_hw_state *hw = &fx->hw;
   unsigned r;

   for (r = TDFX_R_TMU(tmu, 0); r < TDFX_R_TMU(tmu, TDFX_T_COUNT); r++)
      if (hw->bo[r] || !(reg_desc[r].flags & R_RELOC))
         hw->dirty |= TDFX_R_BIT(r) & hw->present;
}
