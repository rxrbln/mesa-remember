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
#define TDFX_TMU_MASK(tmu)	(1u << (tmu))
#define TDFX_BATCH_VRAM_PERCENT	70	/* share of video memory one batch uses */
#define TDFX_PKT3_NV_MASK	(0xfu << SSTCP_PKT3_NUMVERTEX_SHIFT)
#define TDFX_PKT4_MAX_REGS	14

static const uint32_t evenOdd_xlate[4] = {
   0, SST_LOD_TSPLIT, SST_LOD_TSPLIT | SST_LOD_ODD, 0,
};

static const uint32_t aspect_xlate[7] = {
   (3 << SST_LOD_ASPECT_SHIFT) | SST_LOD_S_IS_WIDER,
   (2 << SST_LOD_ASPECT_SHIFT) | SST_LOD_S_IS_WIDER,
   (1 << SST_LOD_ASPECT_SHIFT) | SST_LOD_S_IS_WIDER,
   0 << SST_LOD_ASPECT_SHIFT,
   1 << SST_LOD_ASPECT_SHIFT,
   2 << SST_LOD_ASPECT_SHIFT,
   3 << SST_LOD_ASPECT_SHIFT,
};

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
 * FBI registers are broadcast to all chips like Glide writes them;
 * fogMode, renderMode and the FBI combineMode only go to the FBI.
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

/* Colors are given in GR_COLORFORMAT_ABGR like the DRI driver opened Glide */
uint32_t
tdfx_swizzle_color(GrColor_t color)
{
   const uint32_t red = color & 0xff;
   const uint32_t blue = (color >> 16) & 0xff;

   return (color & 0xff00ff00) | (red << 16) | blue;
}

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
                              reg_desc[r].chip & (SST_CHIP_TMU0 | SST_CHIP_TMU1) ?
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
      hw->dirty |= TDFX_R_BIT(r);
      hw->bos_checked = false;
   }
   tdfx_hw_set(hw, r, offset);
}

/*
 * fogTable (spec 8.38): 64 fog alpha values with the difference to the next
 * entry in 6.2 format, two entries per register.
 */
void
tdfx_hw_set_fog_table(struct tdfx_hw_state *hw, const uint8_t *alpha)
{
   unsigned i;

   for (i = 0; i < 32; i++) {
      const uint32_t e0 = alpha[2 * i], e1 = alpha[2 * i + 1];
      const uint32_t n = (i == 31) ? e1 : alpha[2 * i + 2];
      const uint32_t d0 = ((e1 - e0) << 2) & 0xff;
      const uint32_t d1 = ((n - e1) << 2) & 0xff;

      hw->fog_table[i] = (e1 << 24) | (d1 << 16) | (e0 << 8) | d0;
   }
   hw->fog_table_dirty = true;
}

/* ================================================================
 * Color and alpha combine (gglide.c, distate.c)
 */

static void
hw_alpha_combine(struct tdfx_hw_state *hw, const struct tdfx_combine_args *a)
{
   uint32_t fbzColorPath = hw->fbzColorPath;
   GrCombineFactor_t factor = a->factor;
   const GrCombineLocal_t local = a->local;
   const GrCombineOther_t other = a->other;
   unsigned t;

   fbzColorPath &= ~(SST_ENTEXTUREMAP | SST_ASELECT | SST_ALOCALSELECT |
                     SST_CCA_ZERO_OTHER | SST_CCA_SUB_CLOCAL |
                     SST_CCA_MSELECT | SST_CCA_REVERSE_BLEND |
                     SST_CCA_ADD_CLOCAL | SST_CCA_ADD_ALOCAL |
                     SST_CCA_INVERT_OUTPUT);

   if ((factor & 0x8) == 0)
      fbzColorPath |= SST_CCA_REVERSE_BLEND;
   factor &= 0x7;

   hw->ac_requires_texture = factor == GR_COMBINE_FACTOR_TEXTURE_ALPHA ||
                             other == GR_COMBINE_OTHER_TEXTURE;
   hw->ac_requires_it_alpha = local == GR_COMBINE_LOCAL_ITERATED ||
                              other == GR_COMBINE_OTHER_ITERATED;
   for (t = 0; t < 2; t++) {
      hw->tmu[t].tcc_requires_it_alpha = false;
      hw->tmu[t].tac_requires_it_alpha = false;
   }

   fbzColorPath |= factor << SST_CCA_MSELECT_SHIFT;
   fbzColorPath |= local << SST_ALOCALSELECT_SHIFT;
   fbzColorPath |= other << SST_ASELECT_SHIFT;
   if (a->invert)
      fbzColorPath |= SST_CCA_INVERT_OUTPUT;

   switch (a->function) {
   case GR_COMBINE_FUNCTION_ZERO:
      fbzColorPath |= SST_CCA_ZERO_OTHER;
      break;
   case GR_COMBINE_FUNCTION_LOCAL:
   case GR_COMBINE_FUNCTION_LOCAL_ALPHA:
      fbzColorPath |= SST_CCA_ZERO_OTHER | SST_CCA_ADD_ALOCAL;
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER:
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER_ADD_LOCAL:
   case GR_COMBINE_FUNCTION_SCALE_OTHER_ADD_LOCAL_ALPHA:
      fbzColorPath |= SST_CCA_ADD_ALOCAL;
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER_MINUS_LOCAL:
      fbzColorPath |= SST_CCA_SUB_CLOCAL;
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER_MINUS_LOCAL_ADD_LOCAL:
   case GR_COMBINE_FUNCTION_SCALE_OTHER_MINUS_LOCAL_ADD_LOCAL_ALPHA:
      fbzColorPath |= SST_CCA_SUB_CLOCAL | SST_CCA_ADD_ALOCAL;
      break;
   case GR_COMBINE_FUNCTION_SCALE_MINUS_LOCAL_ADD_LOCAL:
   case GR_COMBINE_FUNCTION_SCALE_MINUS_LOCAL_ADD_LOCAL_ALPHA:
      fbzColorPath |= SST_CCA_ZERO_OTHER | SST_CCA_SUB_CLOCAL |
                      SST_CCA_ADD_ALOCAL;
      break;
   }

   if (hw->cc_requires_texture || hw->ac_requires_texture)
      fbzColorPath |= SST_ENTEXTUREMAP;
   hw->fbzColorPath = fbzColorPath;
}

static void
hw_color_combine(struct tdfx_hw_state *hw, const struct tdfx_combine_args *a)
{
   uint32_t fbzColorPath = hw->fbzColorPath;
   GrCombineFactor_t factor = a->factor;
   const GrCombineLocal_t local = a->local;
   const GrCombineOther_t other = a->other;

   fbzColorPath &= ~(SST_ENTEXTUREMAP | SST_RGBSELECT | SST_LOCALSELECT |
                     SST_CC_ZERO_OTHER | SST_CC_SUB_CLOCAL |
                     SST_CC_MSELECT | SST_CC_REVERSE_BLEND |
                     SST_CC_ADD_CLOCAL | SST_CC_ADD_ALOCAL |
                     SST_CC_INVERT_OUTPUT);
   fbzColorPath |= SST_PARMADJUST;

   if ((factor & 0x8) == 0)
      fbzColorPath |= SST_CC_REVERSE_BLEND;
   factor &= 0x7;

   hw->cc_requires_texture = factor == GR_COMBINE_FACTOR_TEXTURE_ALPHA ||
                             factor == GR_COMBINE_FACTOR_TEXTURE_RGB ||
                             other == GR_COMBINE_OTHER_TEXTURE;
   hw->cc_requires_it_rgb = local == GR_COMBINE_LOCAL_ITERATED ||
                            other == GR_COMBINE_OTHER_ITERATED;
   hw->tmu[0].tcc_requires_it_rgb = false;
   hw->tmu[1].tcc_requires_it_rgb = false;

   fbzColorPath |= factor << SST_CC_MSELECT_SHIFT;
   fbzColorPath |= local << SST_LOCALSELECT_SHIFT;
   fbzColorPath |= other << SST_RGBSELECT_SHIFT;
   if (a->invert)
      fbzColorPath |= SST_CC_INVERT_OUTPUT;

   switch (a->function) {
   case GR_COMBINE_FUNCTION_ZERO:
      fbzColorPath |= SST_CC_ZERO_OTHER;
      break;
   case GR_COMBINE_FUNCTION_LOCAL:
      fbzColorPath |= SST_CC_ZERO_OTHER | SST_CC_ADD_CLOCAL;
      break;
   case GR_COMBINE_FUNCTION_LOCAL_ALPHA:
      fbzColorPath |= SST_CC_ZERO_OTHER | SST_CC_ADD_ALOCAL;
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER:
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER_ADD_LOCAL:
      fbzColorPath |= SST_CC_ADD_CLOCAL;
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER_ADD_LOCAL_ALPHA:
      fbzColorPath |= SST_CC_ADD_ALOCAL;
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER_MINUS_LOCAL:
      fbzColorPath |= SST_CC_SUB_CLOCAL;
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER_MINUS_LOCAL_ADD_LOCAL:
      fbzColorPath |= SST_CC_SUB_CLOCAL | SST_CC_ADD_CLOCAL;
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER_MINUS_LOCAL_ADD_LOCAL_ALPHA:
      fbzColorPath |= SST_CC_SUB_CLOCAL | SST_CC_ADD_ALOCAL;
      break;
   case GR_COMBINE_FUNCTION_SCALE_MINUS_LOCAL_ADD_LOCAL:
      fbzColorPath |= SST_CC_ZERO_OTHER | SST_CC_SUB_CLOCAL |
                      SST_CC_ADD_CLOCAL;
      break;
   case GR_COMBINE_FUNCTION_SCALE_MINUS_LOCAL_ADD_LOCAL_ALPHA:
      fbzColorPath |= SST_CC_ZERO_OTHER | SST_CC_SUB_CLOCAL |
                      SST_CC_ADD_ALOCAL;
      break;
   }

   if (hw->cc_requires_texture || hw->ac_requires_texture)
      fbzColorPath |= SST_ENTEXTUREMAP;
   hw->fbzColorPath = fbzColorPath;
}

static void
hw_cc_ext_fbzcolorpath(struct tdfx_hw_state *hw,
                       const struct tdfx_combine_ext_args *x)
{
   uint32_t fbzColorPath = hw->fbzColorPath;

   fbzColorPath &= ~(SST_CC_MSELECT | SST_CC_ADD_CLOCAL | SST_CC_ADD_ALOCAL |
                     SST_CC_INVERT_OUTPUT | SST_ENTEXTUREMAP |
                     SST_CC_REVERSE_BLEND | SST_CC_ZERO_OTHER |
                     SST_CC_SUB_CLOCAL);

   hw->cc_requires_texture =
      x->a == GR_CMBX_TEXTURE_RGB || x->a == GR_CMBX_TEXTURE_ALPHA ||
      x->b == GR_CMBX_TEXTURE_RGB || x->b == GR_CMBX_TEXTURE_ALPHA ||
      x->c == GR_CMBX_TEXTURE_RGB || x->c == GR_CMBX_TEXTURE_ALPHA ||
      x->d == GR_CMBX_TEXTURE_RGB;

   if (x->a_mode == GR_FUNC_MODE_ZERO)
      fbzColorPath |= SST_CC_ZERO_OTHER;
   if (x->b_mode != GR_FUNC_MODE_ZERO)
      fbzColorPath |= SST_CC_SUB_CLOCAL;
   if (hw->cc_requires_texture || hw->ac_requires_texture)
      fbzColorPath |= SST_ENTEXTUREMAP;
   if (!x->c_invert)
      fbzColorPath |= SST_CC_REVERSE_BLEND;

   switch (x->c) {
   case GR_CMBX_ZERO:
      fbzColorPath |= SST_CC_MONE;
      break;
   case GR_CMBX_B:
      fbzColorPath |= SST_CC_MCLOCAL;
      break;
   case GR_CMBX_AOTHER:
      fbzColorPath |= SST_CC_MAOTHER;
      break;
   case GR_CMBX_ALOCAL:
      fbzColorPath |= SST_CC_MALOCAL;
      break;
   case GR_CMBX_TEXTURE_ALPHA:
      fbzColorPath |= SST_CC_MATMU;
      break;
   case GR_CMBX_TEXTURE_RGB:
      fbzColorPath |= SST_CC_MRGBTMU;
      break;
   case GR_CMBX_ITRGB:
   case GR_CMBX_ITALPHA:
   case GR_CMBX_CONSTANT_COLOR:
   case GR_CMBX_CONSTANT_ALPHA:
      fbzColorPath |= SST_CC_MCMSELECT7;
      break;
   }

   switch (x->d) {
   case GR_CMBX_ALOCAL:
      fbzColorPath |= SST_CC_ADD_ALOCAL;
      break;
   case GR_CMBX_B:
      fbzColorPath |= SST_CC_ADD_CLOCAL;
      break;
   case GR_CMBX_TEXTURE_RGB:
      fbzColorPath |= SST_CC_ADD_CLOCAL | SST_CC_ADD_ALOCAL;
      break;
   }

   if (x->invert)
      fbzColorPath |= SST_CC_INVERT_OUTPUT;
   hw->fbzColorPath = fbzColorPath;
}

static void
hw_ac_ext_fbzcolorpath(struct tdfx_hw_state *hw,
                       const struct tdfx_combine_ext_args *x)
{
   uint32_t fbzColorPath = hw->fbzColorPath;

   fbzColorPath &= ~(SST_CCA_MSELECT | SST_CCA_ADD_CLOCAL |
                     SST_CCA_ADD_ALOCAL | SST_CCA_INVERT_OUTPUT |
                     SST_CCA_ZERO_OTHER | SST_ENTEXTUREMAP |
                     SST_CCA_REVERSE_BLEND);

   hw->ac_requires_texture =
      x->a == GR_CMBX_TEXTURE_ALPHA || x->b == GR_CMBX_TEXTURE_ALPHA ||
      x->c == GR_CMBX_TEXTURE_ALPHA || x->d == GR_CMBX_TEXTURE_ALPHA;

   if (hw->cc_requires_texture || hw->ac_requires_texture)
      fbzColorPath |= SST_ENTEXTUREMAP;

   switch (x->a) {
   case GR_CMBX_ITALPHA:
   case GR_CMBX_TEXTURE_ALPHA:
   case GR_CMBX_CONSTANT_ALPHA:
      break;
   default:
      fbzColorPath |= SST_CCA_ZERO_OTHER;
   }

   if (x->a_mode == GR_FUNC_MODE_ZERO)
      fbzColorPath |= SST_CCA_ZERO_OTHER;
   if (x->b_mode != GR_FUNC_MODE_ZERO)
      fbzColorPath |= SST_CCA_SUB_CLOCAL;
   if (!x->c_invert)
      fbzColorPath |= SST_CCA_REVERSE_BLEND;

   switch (x->c) {
   case GR_CMBX_ZERO:
      fbzColorPath |= SST_CCA_MONE;
      break;
   case GR_CMBX_B:
      fbzColorPath |= SST_CCA_MCLOCAL;
      break;
   case GR_CMBX_AOTHER:
      fbzColorPath |= SST_CCA_MAOTHER;
      break;
   case GR_CMBX_ALOCAL:
      fbzColorPath |= SST_CCA_MALOCAL;
      break;
   case GR_CMBX_TEXTURE_ALPHA:
      fbzColorPath |= SST_CCA_MATMU;
      break;
   case GR_CMBX_ITALPHA:
      fbzColorPath |= SST_CCA_MAITER;
      break;
   case GR_CMBX_CONSTANT_ALPHA:
      fbzColorPath |= SST_CCA_MAC1;
      break;
   }

   switch (x->d) {
   case GR_CMBX_ALOCAL:
      fbzColorPath |= SST_CCA_ADD_ALOCAL;
      break;
   case GR_CMBX_B:
      fbzColorPath |= SST_CCA_ADD_CLOCAL;
      break;
   case GR_CMBX_TEXTURE_ALPHA:
      fbzColorPath |= SST_CCA_ADD_CLOCAL | SST_CCA_ADD_ALOCAL;
      break;
   }

   if (x->invert)
      fbzColorPath |= SST_CCA_INVERT_OUTPUT;
   hw->fbzColorPath = fbzColorPath;
}

static uint32_t
cm_invert_other(FxU32 mode)
{
   switch (mode) {
   case GR_FUNC_MODE_NEGATIVE_X:
      return SST_CM_INVERT_OTHER_ZERO_MINUS_X;
   case GR_FUNC_MODE_ONE_MINUS_X:
      return SST_CM_INVERT_OTHER_ONE_MINUS_X;
   case GR_FUNC_MODE_X_MINUS_HALF:
      return SST_CM_INVERT_OTHER_X_MINUS_HALF;
   default:
      return SST_CM_INVERT_OTHER_X;
   }
}

static uint32_t
cm_invert_local(FxU32 mode)
{
   switch (mode) {
   case GR_FUNC_MODE_NEGATIVE_X:
      return SST_CM_INVERT_LOCAL_ZERO_MINUS_X;
   case GR_FUNC_MODE_ONE_MINUS_X:
      return SST_CM_INVERT_LOCAL_ONE_MINUS_X;
   case GR_FUNC_MODE_X_MINUS_HALF:
      return SST_CM_INVERT_LOCAL_X_MINUS_HALF;
   default:
      return SST_CM_INVERT_LOCAL_X;
   }
}

static uint32_t
cm_outshift(FxU32 shift)
{
   return shift == 1 ? 1 : shift == 2 ? 2 : 0;
}

static void
hw_cc_ext_combinemode(struct tdfx_hw_state *hw,
                      const struct tdfx_combine_ext_args *x)
{
   uint32_t cm = hw->combineMode & ~(SST_CM_CC_MASK | SST_CM_USE_COMBINE_MODE);

   switch (x->a) {
   case GR_CMBX_ITRGB:
      cm |= SST_CM_CC_OTHERSELECT_IRGB;
      break;
   case GR_CMBX_TEXTURE_RGB:
      cm |= SST_CM_CC_OTHERSELECT_TRGB;
      break;
   case GR_CMBX_CONSTANT_COLOR:
      cm |= SST_CM_CC_OTHERSELECT_C1_RGB;
      break;
   case GR_CMBX_ITALPHA:
      cm |= SST_CM_CC_OTHERSELECT_IA;
      break;
   case GR_CMBX_TEXTURE_ALPHA:
      cm |= SST_CM_CC_OTHERSELECT_TA;
      break;
   case GR_CMBX_CONSTANT_ALPHA:
      cm |= SST_CM_CC_OTHERSELECT_C1_A;
      break;
   default:
      cm |= SST_CM_CC_OTHERSELECT_ZERO;
      break;
   }

   switch (x->b) {
   case GR_CMBX_ITRGB:
      cm |= SST_CM_CC_LOCALSELECT_IRGB;
      break;
   case GR_CMBX_CONSTANT_COLOR:
      cm |= SST_CM_CC_LOCALSELECT_C0_RGB;
      break;
   case GR_CMBX_TEXTURE_RGB:
      cm |= SST_CM_CC_LOCALSELECT_TRGB;
      break;
   case GR_CMBX_ITALPHA:
      cm |= SST_CM_CC_LOCALSELECT_IA;
      break;
   case GR_CMBX_CONSTANT_ALPHA:
      cm |= SST_CM_CC_LOCALSELECT_C0_A;
      break;
   case GR_CMBX_TEXTURE_ALPHA:
      cm |= SST_CM_CC_LOCALSELECT_TA;
      break;
   default:
      cm |= SST_CM_CC_LOCALSELECT_ZERO;
      break;
   }

   cm |= cm_invert_other(x->a_mode) << SST_CM_C_INVERT_OTHER_SHIFT;
   cm |= cm_invert_local(x->b_mode) << SST_CM_C_INVERT_LOCAL_SHIFT;

   switch (x->c) {
   case GR_CMBX_ITRGB:
      cm |= SST_CM_CC_MSELECT_7_IRGB;
      break;
   case GR_CMBX_CONSTANT_COLOR:
      cm |= SST_CM_CC_MSELECT_7_C1_RGB;
      break;
   case GR_CMBX_ITALPHA:
      cm |= SST_CM_CC_MSELECT_7_IA;
      break;
   case GR_CMBX_CONSTANT_ALPHA:
      cm |= SST_CM_CC_MSELECT_7_C1_A;
      break;
   }

   if (x->d_invert)
      cm |= SST_CM_C_INVERT_ADD_LOCAL;
   cm |= cm_outshift(x->shift) << SST_CM_C_OUTSHIFT_SHIFT;
   hw->combineMode = cm | SST_CM_USE_COMBINE_MODE;
}

static void
hw_ac_ext_combinemode(struct tdfx_hw_state *hw,
                      const struct tdfx_combine_ext_args *x)
{
   uint32_t cm = hw->combineMode & ~(SST_CM_CCA_MASK | SST_CM_USE_COMBINE_MODE);

   switch (x->a) {
   case GR_CMBX_ITALPHA:
      cm |= SST_CM_CCA_OTHERSELECT_IA;
      break;
   case GR_CMBX_TEXTURE_ALPHA:
      cm |= SST_CM_CCA_OTHERSELECT_TA;
      break;
   case GR_CMBX_CONSTANT_ALPHA:
      cm |= SST_CM_CCA_OTHERSELECT_C1_A;
      break;
   }

   switch (x->b) {
   case GR_CMBX_ITALPHA:
      cm |= SST_CM_CCA_LOCALSELECT_IA;
      break;
   case GR_CMBX_CONSTANT_ALPHA:
      cm |= SST_CM_CCA_LOCALSELECT_C0_A;
      break;
   case GR_CMBX_TEXTURE_ALPHA:
      cm |= SST_CM_CCA_LOCALSELECT_TA;
      break;
   default:
      cm |= SST_CM_CCA_LOCALSELECT_ZERO;
      break;
   }

   /* Glide leaves the field zero (X) for GR_FUNC_MODE_ZERO */
   if (x->a_mode != GR_FUNC_MODE_ZERO)
      cm |= cm_invert_other(x->a_mode) << SST_CM_A_INVERT_OTHER_SHIFT;
   if (x->b_mode != GR_FUNC_MODE_ZERO)
      cm |= cm_invert_local(x->b_mode) << SST_CM_A_INVERT_LOCAL_SHIFT;

   if (x->d_invert)
      cm |= SST_CM_A_INVERT_ADD_LOCAL;
   cm |= cm_outshift(x->shift) << SST_CM_A_OUTSHIFT_SHIFT;
   hw->combineMode = cm | SST_CM_USE_COMBINE_MODE;
}

/* ================================================================
 * Texture units (gtex.c, distate.c)
 */

static void
hw_tmu_trilinear_hacks(struct tdfx_hw_state *hw, unsigned t, uint32_t *tLod)
{
   const struct tdfx_hw_tmu *tmu = &hw->tmu[t];
   const uint32_t texturemode = tmu->textureMode;

   /* two pass trilinear */
   if ((texturemode & SST_TRILINEAR) && (texturemode & SST_TC_ZERO_OTHER) &&
       (texturemode & SST_TC_BLEND_LODFRAC) == SST_TC_BLEND_LODFRAC &&
       !(texturemode & SST_TC_REVERSE_BLEND))
      *tLod |= SST_LOD_ODD;

   /* single pass trilinear with unified texture memory */
   if ((texturemode & SST_TRILINEAR) &&
       tmu->evenOdd == GR_MIPMAPLEVELMASK_BOTH && t == GR_TMU1)
      *tLod |= SST_LOD_ODD;

   *tLod |= evenOdd_xlate[tmu->evenOdd & 3];
}

/*
 * Offset in texels of a mip level, log2 of its wider side, from the start
 * of the 256 level texBaseAddr points at; larger levels precede it.
 */
uint64_t
tdfx_tex_level_texels(int l, int aspect)
{
   return (1ull << l) << (l > aspect ? l - aspect : 0);
}

int64_t
tdfx_tex_level_offset(int l, int aspect)
{
   int64_t off = 0;
   int i;

   if (l <= 8) {
      for (i = l + 1; i <= 8; i++)
         off += tdfx_tex_level_texels(i, aspect);
   } else {
      for (i = 9; i <= l; i++)
         off -= tdfx_tex_level_texels(i, aspect);
   }
   return off;
}

int
tdfx_tex_bytes_per_texel(GrTextureFormat_t format)
{
   if (format == GR_TEXFMT_ARGB_8888)
      return 4;
   return format < GR_TEXFMT_16BIT ? 1 : 2;
}

uint32_t
tdfx_tex_hw_format(GrTextureFormat_t format)
{
   return format == GR_TEXFMT_ARGB_8888 ? SST_TEXFMT_ARGB8888 : format;
}

/* Points an idle texture unit at a 1x1 level inside the null texture. */
static void
hw_tmu_null_source(uint32_t *mode, uint32_t *lod, int32_t *base)
{
   const uint32_t fmt = (*mode & SST_TFORMAT) >> SST_TFORMAT_SHIFT;
   const int bpp = fmt == SST_TEXFMT_ARGB8888 ? 4 : fmt < 8 ? 1 : 2;
   const int64_t off = tdfx_tex_level_offset(0, 0) * bpp;

   *mode &= ~SST_TRILINEAR;
   *lod = SST_TLOD_MINMAX_INT(8, 8);
   *base = -(int32_t) (off & ~15);
}

/* ================================================================
 * Validation and emission
 */

static void
hw_compute_tmu(tdfxContextPtr fx, unsigned t, bool required)
{
   struct tdfx_hw_state *hw = &fx->hw;
   struct tdfx_hw_tmu *tmu = &hw->tmu[t];
   uint32_t mode = tmu->textureMode, lod = tmu->tLOD;
   struct tdfx_bo *bo = tmu->bo;
   int32_t base = tmu->base;

   if (required)
      hw_tmu_trilinear_hacks(hw, t, &lod);

   /* idle units sample a 1x1 level, like Glide forces their LOD range */
   if (!required || !(hw->tmuMask & TDFX_TMU_MASK(t)) || !bo) {
      hw_tmu_null_source(&mode, &lod, &base);
      bo = hw->null_tex;
   }

   tdfx_hw_set(hw, TDFX_R_TMU(t, TDFX_T_TEXTUREMODE), mode);
   tdfx_hw_set(hw, TDFX_R_TMU(t, TDFX_T_TLOD), lod);
   tdfx_hw_set(hw, TDFX_R_TMU(t, TDFX_T_TDETAIL), tmu->tDetail);
   tdfx_hw_set_bo(hw, TDFX_R_TMU(t, TDFX_T_TEXBASEADDR), bo, (uint32_t) base);

   if (hw->napalm) {
      uint32_t key = 0;

      tdfx_hw_set(hw, TDFX_R_TMU(t, TDFX_T_COMBINEMODE), tmu->combineMode);
      if (tmu->combineMode & SST_CM_DISABLE_CHROMA_SUBSTITUTION)
         key = tmu->color;
      tdfx_hw_set(hw, TDFX_R_TMU(t, TDFX_T_CHROMAKEY), key);
      tdfx_hw_set(hw, TDFX_R_TMU(t, TDFX_T_CHROMARANGE), key);
   }
}

static void
hw_compute(tdfxContextPtr fx)
{
   struct tdfx_hw_state *hw = &fx->hw;
   const uint32_t color = tdfx_swizzle_color(hw->constant_color);
   bool required;
   unsigned t;

   if (hw->combine_ext) {
      hw_ac_ext_fbzcolorpath(hw, &hw->acx);
      hw->fbzColorPath &= ~SST_LOCALSELECT_OVERRIDE_WITH_ATEX;
      hw_cc_ext_fbzcolorpath(hw, &hw->ccx);
      hw_cc_ext_combinemode(hw, &hw->ccx);
      hw_ac_ext_combinemode(hw, &hw->acx);
   } else {
      hw->combineMode &= ~(SST_CM_CC_MASK | SST_CM_CCA_MASK |
                           SST_CM_USE_COMBINE_MODE);
      hw_alpha_combine(hw, &hw->ac);
      hw->fbzColorPath &= ~SST_LOCALSELECT_OVERRIDE_WITH_ATEX;
      hw_color_combine(hw, &hw->cc);
   }
   tdfx_hw_set(hw, TDFX_R_FBZCOLORPATH, hw->fbzColorPath | SST_PARMADJUST);
   if (hw->napalm)
      tdfx_hw_set(hw, TDFX_R_COMBINEMODE, hw->combineMode);
   tdfx_hw_set(hw, TDFX_R_COLOR0, color);
   tdfx_hw_set(hw, TDFX_R_COLOR1, color);

   hw->tmuMask = hw->tmuMaskShadow;
   for (t = hw->num_tmus; t < 2; t++)
      hw->tmuMask &= ~TDFX_TMU_MASK(t);

   /* downstream units decide whether the upstream one is in use */
   required = hw->cc_requires_texture || hw->ac_requires_texture;
   for (t = 0; t < hw->num_tmus; t++) {
      if (t > 0)
         required = required && (hw->tmu[t - 1].tcc_requires_prev_texture ||
                                 hw->tmu[t - 1].tac_requires_prev_texture);
      hw_compute_tmu(fx, t, required);
   }
}

/* Writes the changed registers before the next primitive */
static void
hw_emit(tdfxContextPtr fx)
{
   struct tdfx_hw_state *hw = &fx->hw;
   const uint32_t fbzcp = hw->reg[TDFX_R_FBZCOLORPATH];
   uint64_t mask = hw->dirty & hw->present;
   unsigned i;

   /* texture units are idle without texture mapping */
   if (!(fbzcp & SST_ENTEXTUREMAP))
      mask &= ~hw->texture_regs;

   /* buffers unbound while rendering falls back to software */
   for (i = 0; i < ARRAY_SIZE(reloc_regs); i++)
      if (!hw->bo[reloc_regs[i]])
         mask &= ~TDFX_R_BIT(reloc_regs[i]);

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

/* Room for ndw dwords of drawing after the state, flushing if needed. */
static void
hw_prepare(tdfxContextPtr fx, unsigned ndw)
{
   struct tdfx_hw_state *hw = &fx->hw;

   if (hw->invalid) {
      hw_compute(fx);
      hw->invalid = false;
   }

   /* a batch references at most a share of the video memory */
   if (!hw->bos_checked) {
      struct tdfx_bo *bos[ARRAY_SIZE(reloc_regs)];
      const uint64_t limit = fx->fxScreen->vram_size *
                             TDFX_BATCH_VRAM_PERCENT / 100;
      unsigned i;

      for (i = 0; i < ARRAY_SIZE(reloc_regs); i++)
         bos[i] = hw->bo[reloc_regs[i]];
      if (fx->cmdbuf.bo_size +
          tdfx_cmdbuf_extra_size(&fx->cmdbuf, bos, ARRAY_SIZE(bos)) > limit)
         tdfxFlushCmdBuf(fx);
      hw->bos_checked = true;
   }

   if (!tdfx_cmdbuf_reserve(&fx->cmdbuf, ndw + TDFX_STATE_DW))
      tdfxFlushCmdBuf(fx);

   if (hw->dirty)
      hw_emit(fx);
}

void
tdfx_hw_lost_context(tdfxContextPtr fx)
{
   struct tdfx_hw_state *hw = &fx->hw;

   hw->dirty = hw->present;
   hw->bos_checked = false;
   hw->fog_table_dirty = true;
   hw->fbzcp_emitted = false;
   hw->tri_pkt = -1;
}

void
tdfx_hw_init(tdfxContextPtr fx, unsigned num_tmus, bool napalm)
{
   struct tdfx_hw_state *hw = &fx->hw;
   unsigned t, r;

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
   hw->reg[TDFX_R_FOGMODE] = SST_FOG_DITHER | SST_FOG_ZONES;

   /* Glide initial combine state */
   hw->cc.function = GR_COMBINE_FUNCTION_SCALE_OTHER;
   hw->cc.factor = GR_COMBINE_FACTOR_ONE;
   hw->cc.local = GR_COMBINE_LOCAL_ITERATED;
   hw->cc.other = GR_COMBINE_OTHER_ITERATED;
   hw->ac = hw->cc;

   for (t = 0; t < 2; t++) {
      struct tdfx_hw_tmu *tmu = &hw->tmu[t];

      tmu->textureMode = SST_TPERSP_ST | SST_TCLAMPW;
      tmu->tLOD = SST_TLOD_MINMAX_INT(8, 8);
      tmu->evenOdd = GR_MIPMAPLEVELMASK_BOTH;
      tmu->largeLod = tmu->smallLod = 8;
   }

   hw->null_tex = tdfx_bo_create(&fx->fxScreen->bom, 4096,
                                 TDFX_GEM_DOMAIN_VRAM);
   hw->invalid = true;
   tdfx_hw_lost_context(fx);
}

void
tdfx_hw_fini(tdfxContextPtr fx)
{
   struct tdfx_hw_state *hw = &fx->hw;
   unsigned r;

   for (r = 0; r < TDFX_R_COUNT; r++)
      tdfx_bo_reference(&hw->bo[r], NULL);
   tdfx_bo_reference(&hw->tmu[0].bo, NULL);
   tdfx_bo_reference(&hw->tmu[1].bo, NULL);
   tdfx_bo_reference(&hw->null_tex, NULL);
}

/* ================================================================
 * Combine entry points
 */

void
tdfx_grAlphaCombine(tdfxContextPtr fx, GrCombineFunction_t function,
                    GrCombineFactor_t factor, GrCombineLocal_t local,
                    GrCombineOther_t other, FxBool invert)
{
   struct tdfx_combine_args *a = &fx->hw.ac;

   a->function = function;
   a->factor = factor;
   a->local = local;
   a->other = other;
   a->invert = invert;
   fx->hw.combine_ext = false;
   fx->hw.invalid = true;
}

void
tdfx_grColorCombine(tdfxContextPtr fx, GrCombineFunction_t function,
                    GrCombineFactor_t factor, GrCombineLocal_t local,
                    GrCombineOther_t other, FxBool invert)
{
   struct tdfx_combine_args *a = &fx->hw.cc;

   a->function = function;
   a->factor = factor;
   a->local = local;
   a->other = other;
   a->invert = invert;
   fx->hw.combine_ext = false;
   fx->hw.invalid = true;
}

static void
set_combine_ext(struct tdfx_combine_ext_args *x, FxU32 a, FxU32 a_mode,
                FxU32 b, FxU32 b_mode, FxU32 c, FxBool c_invert, FxU32 d,
                FxBool d_invert, FxU32 shift, FxBool invert)
{
   x->a = a;
   x->a_mode = a_mode;
   x->b = b;
   x->b_mode = b_mode;
   x->c = c;
   x->c_invert = c_invert;
   x->d = d;
   x->d_invert = d_invert;
   x->shift = shift;
   x->invert = invert;
}

void
tdfx_grColorCombineExt(tdfxContextPtr fx, GrCCUColor_t a,
                       GrCombineMode_t a_mode, GrCCUColor_t b,
                       GrCombineMode_t b_mode, GrCCUColor_t c,
                       FxBool c_invert, GrCCUColor_t d, FxBool d_invert,
                       FxU32 shift, FxBool invert)
{
   set_combine_ext(&fx->hw.ccx, a, a_mode, b, b_mode, c, c_invert, d,
                   d_invert, shift, invert);
   fx->hw.combine_ext = true;
   fx->hw.invalid = true;
}

void
tdfx_grAlphaCombineExt(tdfxContextPtr fx, GrACUColor_t a,
                       GrCombineMode_t a_mode, GrACUColor_t b,
                       GrCombineMode_t b_mode, GrACUColor_t c,
                       FxBool c_invert, GrACUColor_t d, FxBool d_invert,
                       FxU32 shift, FxBool invert)
{
   set_combine_ext(&fx->hw.acx, a, a_mode, b, b_mode, c, c_invert, d,
                   d_invert, shift, invert);
   fx->hw.combine_ext = true;
   fx->hw.invalid = true;
}

void
tdfx_grConstantColorValue(tdfxContextPtr fx, GrColor_t color)
{
   fx->hw.constant_color = color;
   fx->hw.invalid = true;
}

/* ================================================================
 * Texture unit entry points, read-modify-write of the unit shadows
 */

void
tdfx_grTexCombine(tdfxContextPtr fx, GrChipID_t t,
                  GrCombineFunction_t rgb_function,
                  GrCombineFactor_t rgb_factor,
                  GrCombineFunction_t alpha_function,
                  GrCombineFactor_t alpha_factor,
                  FxBool rgb_invert, FxBool alpha_invert)
{
   struct tdfx_hw_state *hw = &fx->hw;
   struct tdfx_hw_tmu *tmu = &hw->tmu[t];
   const uint32_t tmuMask = TDFX_TMU_MASK(t);
   bool localColorP = false, localAlphaP = false;
   uint32_t texturemode;

   /* clear all extension combine bits for the legacy interpretation */
   if (tmu->combineMode & SST_CM_USE_COMBINE_MODE)
      tmu->combineMode = 0;

   texturemode = tmu->textureMode & ~(SST_TCOMBINE | SST_TACOMBINE);
   tmu->tLOD &= ~SST_LOD_ODD;
   tmu->tcc_requires_constant_color = false;
   tmu->tac_requires_constant_color = false;
   hw->tmuMaskShadow &= ~tmuMask;

   texturemode |= (rgb_factor & 0x7) << SST_TC_MSELECT_SHIFT;
   if (!(rgb_factor & 0x8))
      texturemode |= SST_TC_REVERSE_BLEND;
   if ((rgb_factor & 0x7) == GR_COMBINE_FACTOR_LOCAL ||
       (rgb_factor & 0x7) == GR_COMBINE_FACTOR_LOCAL_ALPHA)
      hw->tmuMaskShadow |= tmuMask;

   texturemode |= (alpha_factor & 0x7) << SST_TCA_MSELECT_SHIFT;
   if (!(alpha_factor & 0x8))
      texturemode |= SST_TCA_REVERSE_BLEND;
   if ((alpha_factor & 0x7) == GR_COMBINE_FACTOR_LOCAL ||
       (alpha_factor & 0x7) == GR_COMBINE_FACTOR_LOCAL_ALPHA)
      hw->tmuMaskShadow |= tmuMask;

   if (rgb_invert)
      texturemode |= SST_TC_INVERT_OUTPUT;
   if (alpha_invert)
      texturemode |= SST_TCA_INVERT_OUTPUT;

   switch (rgb_function) {
   case GR_COMBINE_FUNCTION_ZERO:
      texturemode |= SST_TC_ZERO_OTHER;
      localColorP = true;
      break;
   case GR_COMBINE_FUNCTION_LOCAL:
      texturemode |= SST_TC_ZERO_OTHER | SST_TC_ADD_CLOCAL;
      hw->tmuMaskShadow |= tmuMask;
      localColorP = true;
      break;
   case GR_COMBINE_FUNCTION_LOCAL_ALPHA:
      texturemode |= SST_TC_ZERO_OTHER | SST_TC_ADD_ALOCAL;
      hw->tmuMaskShadow |= tmuMask;
      localColorP = true;
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER:
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER_ADD_LOCAL:
      texturemode |= SST_TC_ADD_CLOCAL;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER_ADD_LOCAL_ALPHA:
      texturemode |= SST_TC_ADD_ALOCAL;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER_MINUS_LOCAL:
      texturemode |= SST_TC_SUB_CLOCAL;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER_MINUS_LOCAL_ADD_LOCAL:
      texturemode |= SST_TC_SUB_CLOCAL | SST_TC_ADD_CLOCAL;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER_MINUS_LOCAL_ADD_LOCAL_ALPHA:
      texturemode |= SST_TC_SUB_CLOCAL | SST_TC_ADD_ALOCAL;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_COMBINE_FUNCTION_SCALE_MINUS_LOCAL_ADD_LOCAL:
      texturemode |= SST_TC_ZERO_OTHER | SST_TC_SUB_CLOCAL | SST_TC_ADD_CLOCAL;
      hw->tmuMaskShadow |= tmuMask;
      localColorP = (rgb_factor & 0x7) != GR_COMBINE_FACTOR_OTHER_ALPHA;
      break;
   case GR_COMBINE_FUNCTION_SCALE_MINUS_LOCAL_ADD_LOCAL_ALPHA:
      texturemode |= SST_TC_ZERO_OTHER | SST_TC_SUB_CLOCAL | SST_TC_ADD_ALOCAL;
      hw->tmuMaskShadow |= tmuMask;
      localColorP = (rgb_factor & 0x7) != GR_COMBINE_FACTOR_OTHER_ALPHA;
      break;
   }

   switch (alpha_function) {
   case GR_COMBINE_FUNCTION_ZERO:
      texturemode |= SST_TCA_ZERO_OTHER;
      localAlphaP = true;
      break;
   case GR_COMBINE_FUNCTION_LOCAL:
      texturemode |= SST_TCA_ZERO_OTHER | SST_TCA_ADD_CLOCAL;
      hw->tmuMaskShadow |= tmuMask;
      localAlphaP = true;
      break;
   case GR_COMBINE_FUNCTION_LOCAL_ALPHA:
      texturemode |= SST_TCA_ZERO_OTHER | SST_TCA_ADD_ALOCAL;
      hw->tmuMaskShadow |= tmuMask;
      localAlphaP = true;
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER:
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER_ADD_LOCAL:
      texturemode |= SST_TCA_ADD_CLOCAL;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER_ADD_LOCAL_ALPHA:
      texturemode |= SST_TCA_ADD_ALOCAL;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER_MINUS_LOCAL:
      texturemode |= SST_TCA_SUB_CLOCAL;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER_MINUS_LOCAL_ADD_LOCAL:
      texturemode |= SST_TCA_SUB_CLOCAL | SST_TCA_ADD_CLOCAL;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_COMBINE_FUNCTION_SCALE_OTHER_MINUS_LOCAL_ADD_LOCAL_ALPHA:
      texturemode |= SST_TCA_SUB_CLOCAL | SST_TCA_ADD_ALOCAL;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_COMBINE_FUNCTION_SCALE_MINUS_LOCAL_ADD_LOCAL:
      texturemode |= SST_TCA_ZERO_OTHER | SST_TCA_SUB_CLOCAL |
                     SST_TCA_ADD_CLOCAL;
      hw->tmuMaskShadow |= tmuMask;
      localAlphaP = (alpha_factor & 0x7) != GR_COMBINE_FACTOR_OTHER_ALPHA;
      break;
   case GR_COMBINE_FUNCTION_SCALE_MINUS_LOCAL_ADD_LOCAL_ALPHA:
      texturemode |= SST_TCA_ZERO_OTHER | SST_TCA_SUB_CLOCAL |
                     SST_TCA_ADD_ALOCAL;
      hw->tmuMaskShadow |= tmuMask;
      localAlphaP = (alpha_factor & 0x7) != GR_COMBINE_FACTOR_OTHER_ALPHA;
      break;
   }

   tmu->tcc_requires_prev_texture = !localColorP;
   tmu->tac_requires_prev_texture = !localAlphaP;
   tmu->textureMode = texturemode;
   hw->invalid = true;
}

void
tdfx_grTexColorCombineExt(tdfxContextPtr fx, GrChipID_t t,
                          GrTCCUColor_t a, GrCombineMode_t a_mode,
                          GrTCCUColor_t b, GrCombineMode_t b_mode,
                          GrTCCUColor_t c, FxBool c_invert,
                          GrTCCUColor_t d, FxBool d_invert,
                          FxU32 shift, FxBool invert)
{
   struct tdfx_hw_state *hw = &fx->hw;
   struct tdfx_hw_tmu *tmu = &hw->tmu[t];
   const uint32_t tmuMask = TDFX_TMU_MASK(t);
   uint32_t btmuMask = 0;
   uint32_t combineMode, texturemode;

   combineMode = tmu->combineMode & ~(SST_CM_CC_MASK |
                                      SST_CM_DISABLE_CHROMA_SUBSTITUTION);
   texturemode = tmu->textureMode & ~SST_TCOMBINE;
   tmu->tLOD &= ~SST_LOD_ODD;
   hw->tmuMaskShadow &= ~tmuMask;
   hw->tcctmuMask &= ~tmuMask;

   tmu->tcc_requires_it_alpha = a == GR_CMBX_ITALPHA || b == GR_CMBX_ITALPHA ||
                                c == GR_CMBX_ITALPHA;
   tmu->tcc_requires_it_rgb = a == GR_CMBX_ITRGB || b == GR_CMBX_ITRGB ||
                              c == GR_CMBX_ITRGB || d == GR_CMBX_ITRGB;
   tmu->tcc_requires_prev_texture =
      a == GR_CMBX_OTHER_TEXTURE_RGB || a == GR_CMBX_OTHER_TEXTURE_ALPHA ||
      b == GR_CMBX_OTHER_TEXTURE_RGB || b == GR_CMBX_OTHER_TEXTURE_ALPHA ||
      c == GR_CMBX_OTHER_TEXTURE_RGB || c == GR_CMBX_OTHER_TEXTURE_ALPHA;
   tmu->tcc_requires_texture =
      tmu->tcc_requires_prev_texture ||
      a == GR_CMBX_LOCAL_TEXTURE_RGB || a == GR_CMBX_LOCAL_TEXTURE_ALPHA ||
      b == GR_CMBX_LOCAL_TEXTURE_RGB || b == GR_CMBX_LOCAL_TEXTURE_ALPHA ||
      c == GR_CMBX_LOCAL_TEXTURE_RGB || c == GR_CMBX_LOCAL_TEXTURE_ALPHA ||
      d == GR_CMBX_LOCAL_TEXTURE_ALPHA;
   tmu->tcc_requires_constant_color = false;

   switch (a) {
   case GR_CMBX_OTHER_TEXTURE_RGB:
      combineMode |= SST_CM_TC_OTHERSELECT_OTHER_TRGB;
      break;
   case GR_CMBX_OTHER_TEXTURE_ALPHA:
      combineMode |= SST_CM_TC_OTHERSELECT_OTHER_TA;
      break;
   case GR_CMBX_LOCAL_TEXTURE_RGB:
      combineMode |= SST_CM_TC_OTHERSELECT_LOCAL_TRGB;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_CMBX_LOCAL_TEXTURE_ALPHA:
      combineMode |= SST_CM_TC_OTHERSELECT_LOCAL_TA;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_CMBX_ITRGB:
      combineMode |= SST_CM_TC_OTHERSELECT_IRGB;
      break;
   case GR_CMBX_ITALPHA:
      combineMode |= SST_CM_TC_OTHERSELECT_IA;
      break;
   case GR_CMBX_TMU_CCOLOR:
      combineMode |= SST_CM_TC_OTHERSELECT_CR_RGB;
      tmu->tcc_requires_constant_color = true;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_CMBX_TMU_CALPHA:
      combineMode |= SST_CM_TC_OTHERSELECT_CR_A;
      tmu->tcc_requires_constant_color = true;
      hw->tmuMaskShadow |= tmuMask;
      break;
   default:
      a_mode = GR_FUNC_MODE_ZERO;
      break;
   }

   switch (b) {
   case GR_CMBX_LOCAL_TEXTURE_RGB:
      combineMode |= SST_CM_TC_LOCALSELECT_LOCAL_TRGB;
      if (b_mode != GR_FUNC_MODE_ZERO)
         hw->tmuMaskShadow |= tmuMask;
      btmuMask = tmuMask;
      break;
   case GR_CMBX_LOCAL_TEXTURE_ALPHA:
      combineMode |= SST_CM_TC_LOCALSELECT_LOCAL_TA;
      if (b_mode != GR_FUNC_MODE_ZERO)
         hw->tmuMaskShadow |= tmuMask;
      btmuMask = tmuMask;
      break;
   case GR_CMBX_OTHER_TEXTURE_RGB:
      combineMode |= SST_CM_TC_LOCALSELECT_OTHER_TRGB;
      break;
   case GR_CMBX_OTHER_TEXTURE_ALPHA:
      combineMode |= SST_CM_TC_LOCALSELECT_OTHER_TA;
      break;
   case GR_CMBX_ITRGB:
      combineMode |= SST_CM_TC_LOCALSELECT_IRGB;
      break;
   case GR_CMBX_ITALPHA:
      combineMode |= SST_CM_TC_LOCALSELECT_IA;
      break;
   case GR_CMBX_TMU_CCOLOR:
      combineMode |= SST_CM_TC_LOCALSELECT_CK_RGB;
      tmu->tcc_requires_constant_color = true;
      if (b_mode != GR_FUNC_MODE_ZERO)
         hw->tmuMaskShadow |= tmuMask;
      btmuMask = tmuMask;
      break;
   case GR_CMBX_TMU_CALPHA:
      combineMode |= SST_CM_TC_LOCALSELECT_CK_A;
      tmu->tcc_requires_constant_color = true;
      if (b_mode != GR_FUNC_MODE_ZERO)
         hw->tmuMaskShadow |= tmuMask;
      btmuMask = tmuMask;
      break;
   default:
      b_mode = GR_FUNC_MODE_ZERO;
      break;
   }

   combineMode |= cm_invert_other(a_mode) << SST_CM_C_INVERT_OTHER_SHIFT;
   if (a_mode == GR_FUNC_MODE_ZERO)
      texturemode |= SST_TC_ZERO_OTHER;
   combineMode |= cm_invert_local(b_mode) << SST_CM_C_INVERT_LOCAL_SHIFT;
   if (b_mode != GR_FUNC_MODE_ZERO)
      texturemode |= SST_TC_SUB_CLOCAL;

   switch (c) {
   case GR_CMBX_ZERO:
      texturemode |= SST_TC_MONE;
      break;
   case GR_CMBX_B:
      texturemode |= SST_TC_MCLOCAL;
      hw->tmuMaskShadow |= btmuMask;
      break;
   case GR_CMBX_OTHER_TEXTURE_ALPHA:
      texturemode |= SST_TC_MAOTHER;
      break;
   case GR_CMBX_LOCAL_TEXTURE_ALPHA:
      texturemode |= SST_TC_MALOCAL;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_CMBX_DETAIL_FACTOR:
      texturemode |= SST_TC_MLOD;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_CMBX_LOD_FRAC:
      texturemode |= SST_TC_MLODFRAC;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_CMBX_LOCAL_TEXTURE_RGB:
      texturemode |= SST_TC_MCMSELECT7;
      combineMode |= SST_CM_TC_MSELECT_7_LOCAL_TRGB;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_CMBX_OTHER_TEXTURE_RGB:
      texturemode |= SST_TC_MCMSELECT7;
      combineMode |= SST_CM_TC_MSELECT_7_OTHER_TRGB;
      break;
   case GR_CMBX_ITRGB:
      texturemode |= SST_TC_MCMSELECT7;
      combineMode |= SST_CM_TC_MSELECT_7_IRGB;
      break;
   case GR_CMBX_ITALPHA:
      texturemode |= SST_TC_MCMSELECT7;
      combineMode |= SST_CM_TC_MSELECT_7_IA;
      break;
   case GR_CMBX_TMU_CCOLOR:
      texturemode |= SST_TC_MCMSELECT7;
      combineMode |= SST_CM_TC_MSELECT_7_CR_RGB;
      tmu->tcc_requires_constant_color = true;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_CMBX_TMU_CALPHA:
      texturemode |= SST_TC_MCMSELECT7;
      combineMode |= SST_CM_TC_MSELECT_7_CR_A;
      tmu->tcc_requires_constant_color = true;
      hw->tmuMaskShadow |= tmuMask;
      break;
   }
   if (!c_invert)
      texturemode |= SST_TC_REVERSE_BLEND;

   switch (d) {
   case GR_CMBX_LOCAL_TEXTURE_ALPHA:
      texturemode |= SST_TC_ADD_ALOCAL;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_CMBX_ITRGB:
      texturemode |= SST_TC_ADD_CLOCAL | SST_TC_ADD_ALOCAL;
      break;
   case GR_CMBX_B:
      texturemode |= SST_TC_ADD_CLOCAL;
      hw->tmuMaskShadow |= btmuMask;
      break;
   }
   if (d_invert)
      combineMode |= SST_CM_C_INVERT_ADD_LOCAL;
   combineMode |= cm_outshift(shift) << SST_CM_C_OUTSHIFT_SHIFT;
   if (invert)
      texturemode |= SST_TC_INVERT_OUTPUT;
   combineMode |= SST_CM_USE_COMBINE_MODE;

   if (hw->tmuMaskShadow & tmuMask)
      hw->tcctmuMask |= tmuMask;
   if (tmu->tcc_requires_texture || tmu->tac_requires_texture)
      hw->tmuMaskShadow |= hw->tactmuMask | hw->tcctmuMask;
   if (tmu->tac_requires_constant_color || tmu->tcc_requires_constant_color)
      combineMode |= SST_CM_DISABLE_CHROMA_SUBSTITUTION;

   tmu->combineMode = combineMode;
   tmu->textureMode = texturemode;
   hw->invalid = true;
}

void
tdfx_grTexAlphaCombineExt(tdfxContextPtr fx, GrChipID_t t,
                          GrTACUColor_t a, GrCombineMode_t a_mode,
                          GrTACUColor_t b, GrCombineMode_t b_mode,
                          GrTACUColor_t c, FxBool c_invert,
                          GrTACUColor_t d, FxBool d_invert,
                          FxU32 shift, FxBool invert)
{
   struct tdfx_hw_state *hw = &fx->hw;
   struct tdfx_hw_tmu *tmu = &hw->tmu[t];
   const uint32_t tmuMask = TDFX_TMU_MASK(t);
   uint32_t btmuMask = 0;
   uint32_t combineMode, texturemode;

   combineMode = tmu->combineMode & ~(SST_CM_CCA_MASK |
                                      SST_CM_DISABLE_CHROMA_SUBSTITUTION);
   texturemode = tmu->textureMode & ~SST_TACOMBINE;
   tmu->tLOD &= ~SST_LOD_ODD;
   hw->tmuMaskShadow &= ~tmuMask;
   hw->tactmuMask &= ~tmuMask;

   tmu->tac_requires_it_alpha = a == GR_CMBX_ITALPHA || b == GR_CMBX_ITALPHA ||
                                c == GR_CMBX_ITALPHA || d == GR_CMBX_ITALPHA;
   tmu->tac_requires_prev_texture = a == GR_CMBX_OTHER_TEXTURE_ALPHA ||
                                    b == GR_CMBX_OTHER_TEXTURE_ALPHA ||
                                    c == GR_CMBX_OTHER_TEXTURE_ALPHA;
   tmu->tac_requires_texture = tmu->tac_requires_prev_texture ||
                               a == GR_CMBX_LOCAL_TEXTURE_ALPHA ||
                               b == GR_CMBX_LOCAL_TEXTURE_ALPHA ||
                               c == GR_CMBX_LOCAL_TEXTURE_ALPHA ||
                               d == GR_CMBX_LOCAL_TEXTURE_ALPHA;
   tmu->tac_requires_constant_color = false;

   switch (a) {
   case GR_CMBX_OTHER_TEXTURE_ALPHA:
      combineMode |= SST_CM_TCA_OTHERSELECT_OTHER_TA;
      break;
   case GR_CMBX_LOCAL_TEXTURE_ALPHA:
      combineMode |= SST_CM_TCA_OTHERSELECT_LOCAL_TA;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_CMBX_ITALPHA:
      combineMode |= SST_CM_TCA_OTHERSELECT_IA;
      break;
   case GR_CMBX_TMU_CALPHA:
      combineMode |= SST_CM_TCA_OTHERSELECT_CR_A;
      tmu->tac_requires_constant_color = true;
      break;
   default:
      a_mode = GR_FUNC_MODE_ZERO;
      break;
   }

   switch (b) {
   case GR_CMBX_LOCAL_TEXTURE_ALPHA:
      combineMode |= SST_CM_TCA_LOCALSELECT_LOCAL_TA;
      if (b_mode != GR_FUNC_MODE_ZERO)
         hw->tmuMaskShadow |= tmuMask;
      btmuMask = tmuMask;
      break;
   case GR_CMBX_OTHER_TEXTURE_ALPHA:
      combineMode |= SST_CM_TCA_LOCALSELECT_OTHER_TA;
      break;
   case GR_CMBX_ITALPHA:
      combineMode |= SST_CM_TCA_LOCALSELECT_IA;
      break;
   case GR_CMBX_TMU_CALPHA:
      combineMode |= SST_CM_TCA_LOCALSELECT_CK_A;
      tmu->tac_requires_constant_color = true;
      break;
   default:
      b_mode = GR_FUNC_MODE_ZERO;
      break;
   }

   combineMode |= cm_invert_other(a_mode) << SST_CM_A_INVERT_OTHER_SHIFT;
   if (a_mode == GR_FUNC_MODE_ZERO)
      texturemode |= SST_TCA_ZERO_OTHER;
   combineMode |= cm_invert_local(b_mode) << SST_CM_A_INVERT_LOCAL_SHIFT;
   if (b_mode != GR_FUNC_MODE_ZERO)
      texturemode |= SST_TCA_SUB_CLOCAL;

   switch (c) {
   case GR_CMBX_ZERO:
      texturemode |= SST_TCA_MONE;
      break;
   case GR_CMBX_B:
      texturemode |= SST_TCA_MCLOCAL;
      hw->tmuMaskShadow |= btmuMask;
      break;
   case GR_CMBX_OTHER_TEXTURE_ALPHA:
      texturemode |= SST_TCA_MAOTHER;
      break;
   case GR_CMBX_LOCAL_TEXTURE_ALPHA:
      texturemode |= SST_TCA_MALOCAL;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_CMBX_DETAIL_FACTOR:
      texturemode |= SST_TCA_MLOD;
      break;
   case GR_CMBX_LOD_FRAC:
      texturemode |= SST_TCA_MLODFRAC;
      break;
   case GR_CMBX_ITALPHA:
      texturemode |= SST_TCA_MAITER;
      break;
   case GR_CMBX_TMU_CALPHA:
      texturemode |= SST_TCA_MCR;
      tmu->tac_requires_constant_color = true;
      break;
   }
   if (!c_invert)
      texturemode |= SST_TCA_REVERSE_BLEND;

   switch (d) {
   case GR_CMBX_LOCAL_TEXTURE_ALPHA:
      texturemode |= SST_TCA_ADD_ALOCAL;
      hw->tmuMaskShadow |= tmuMask;
      break;
   case GR_CMBX_ITALPHA:
      texturemode |= SST_TCA_ADD_CLOCAL | SST_TCA_ADD_ALOCAL;
      break;
   case GR_CMBX_B:
      texturemode |= SST_TCA_ADD_CLOCAL;
      hw->tmuMaskShadow |= btmuMask;
      break;
   }
   if (d_invert)
      combineMode |= SST_CM_A_INVERT_ADD_LOCAL;
   combineMode |= cm_outshift(shift) << SST_CM_A_OUTSHIFT_SHIFT;
   if (invert)
      texturemode |= SST_TCA_INVERT_OUTPUT;
   combineMode |= SST_CM_USE_COMBINE_MODE;

   if (hw->tmuMaskShadow & tmuMask)
      hw->tactmuMask |= tmuMask;
   if (tmu->tcc_requires_texture || tmu->tac_requires_texture)
      hw->tmuMaskShadow |= hw->tactmuMask | hw->tcctmuMask;
   if (tmu->tac_requires_constant_color || tmu->tcc_requires_constant_color)
      combineMode |= SST_CM_DISABLE_CHROMA_SUBSTITUTION;

   tmu->combineMode = combineMode;
   tmu->textureMode = texturemode;
   hw->invalid = true;
}

void
tdfx_grConstantColorValueExt(tdfxContextPtr fx, GrChipID_t t, GrColor_t value)
{
   fx->hw.tmu[t].color = tdfx_swizzle_color(value);
   fx->hw.invalid = true;
}

void
tdfx_grTexClampMode(tdfxContextPtr fx, GrChipID_t t,
                    GrTextureClampMode_t s_clamp, GrTextureClampMode_t t_clamp)
{
   struct tdfx_hw_tmu *tmu = &fx->hw.tmu[t];

   tmu->textureMode &= ~(SST_TCLAMPS | SST_TCLAMPT);
   if (s_clamp == GR_TEXTURECLAMP_CLAMP)
      tmu->textureMode |= SST_TCLAMPS;
   if (t_clamp == GR_TEXTURECLAMP_CLAMP)
      tmu->textureMode |= SST_TCLAMPT;

   tmu->tLOD &= ~(SST_TMIRRORS | SST_TMIRRORT);
   if (s_clamp == GR_TEXTURECLAMP_MIRROR_EXT)
      tmu->tLOD |= SST_TMIRRORS;
   if (t_clamp == GR_TEXTURECLAMP_MIRROR_EXT)
      tmu->tLOD |= SST_TMIRRORT;
   fx->hw.invalid = true;
}

void
tdfx_grTexFilterMode(tdfxContextPtr fx, GrChipID_t t,
                     GrTextureFilterMode_t minfilter,
                     GrTextureFilterMode_t magfilter)
{
   struct tdfx_hw_tmu *tmu = &fx->hw.tmu[t];

   tmu->textureMode &= ~(SST_TMINFILTER | SST_TMAGFILTER);
   if (minfilter == GR_TEXTUREFILTER_BILINEAR)
      tmu->textureMode |= SST_TMINFILTER;
   if (magfilter == GR_TEXTUREFILTER_BILINEAR)
      tmu->textureMode |= SST_TMAGFILTER;
   fx->hw.invalid = true;
}

void
tdfx_grTexMipMapMode(tdfxContextPtr fx, GrChipID_t t, GrMipMapMode_t mode,
                     FxBool lodBlend)
{
   struct tdfx_hw_tmu *tmu = &fx->hw.tmu[t];
   uint32_t tLod = tmu->tLOD, texMode = tmu->textureMode;

   tLod &= ~(SST_LODMIN | SST_LODMAX | SST_LOD_ODD);
   texMode &= ~(SST_TLODDITHER | SST_TRILINEAR);

   /* GR_ALLOW_MIPMAP_DITHER is never enabled, dithering stays off */
   if (mode == GR_MIPMAP_DISABLE)
      tLod |= SST_TLOD_MINMAX_INT(tmu->largeLod, tmu->largeLod);
   else
      tLod |= SST_TLOD_MINMAX_INT(tmu->largeLod, tmu->smallLod);
   tmu->mmMode = mode;

   if (lodBlend) {
      texMode = (texMode & ~SST_TLODDITHER) | SST_TRILINEAR;
      if ((texMode & SST_TC_ZERO_OTHER) &&
          (texMode & SST_TC_BLEND_LODFRAC) == SST_TC_BLEND_LODFRAC &&
          !(texMode & SST_TC_REVERSE_BLEND))
         tLod |= SST_LOD_ODD;
   }
   tLod |= evenOdd_xlate[tmu->evenOdd & 3];

   tmu->tLOD = tLod;
   tmu->textureMode = texMode;
   fx->hw.invalid = true;
}

void
tdfx_grTexLodBiasValue(tdfxContextPtr fx, GrChipID_t t, float bias)
{
   struct tdfx_hw_tmu *tmu = &fx->hw.tmu[t];
   int lodBias;

   /* _grTexFloatLODToFixedLOD, sign extended from 6 bits */
   lodBias = (int) ((bias + 0.125f) / 0.25f) & 0x3f;
   lodBias = lodBias >= 0x20 ? lodBias - 0x40 : lodBias;
   lodBias = CLAMP(lodBias, -0x20, 0x1f);
   tmu->tLOD = (tmu->tLOD & ~SST_LODBIAS) |
               (((uint32_t) lodBias & 0x3f) << SST_LODBIAS_SHIFT);
   fx->hw.invalid = true;
}

void
tdfx_grTexSource(tdfxContextPtr fx, GrChipID_t t, struct tdfx_bo *bo,
                 int32_t base, FxU32 evenOdd, const GrTexInfo *info)
{
   struct tdfx_hw_state *hw = &fx->hw;
   struct tdfx_hw_tmu *tmu = &hw->tmu[t];
   const bool tBig = hw->napalm && info->largeLodLog2 > GR_LOD_LOG2_256;
   const int top = tBig ? GR_LOD_LOG2_2048 : GR_LOD_LOG2_256;
   uint32_t texMode, tLod;

   tdfx_bo_reference(&tmu->bo, bo);
   tmu->base = base;
   tmu->smallLod = top - info->smallLodLog2;
   tmu->largeLod = top - info->largeLodLog2;
   tmu->evenOdd = evenOdd;

   texMode = tmu->textureMode & ~SST_TFORMAT;
   texMode |= SST_TPERSP_ST | SST_TCLAMPW |
              (tdfx_tex_hw_format(info->format) << SST_TFORMAT_SHIFT);

   tLod = tmu->tLOD & ~(SST_LODMIN | SST_LODMAX | SST_LOD_ASPECT |
                        SST_LOD_TSPLIT | SST_LOD_ODD | SST_LOD_S_IS_WIDER |
                        SST_TBIG);
   if (tBig)
      tLod |= SST_TBIG;
   if (tmu->mmMode == GR_MIPMAP_DISABLE)
      tLod |= SST_TLOD_MINMAX_INT(tmu->largeLod, tmu->largeLod);
   else
      tLod |= SST_TLOD_MINMAX_INT(tmu->largeLod, tmu->smallLod);
   tLod |= evenOdd_xlate[evenOdd & 3];
   tLod |= aspect_xlate[3 - info->aspectRatioLog2];

   tmu->textureMode = texMode;
   tmu->tLOD = tLod;
   hw->invalid = true;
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

/* Rejects culled and zero area triangles on the host like Glide did */
static bool
tri_culled(const struct tdfx_hw_state *hw, const tdfxVertex *a,
           const tdfxVertex *b, const tdfxVertex *c)
{
   const float dxAB = a->x - b->x, dxBC = b->x - c->x;
   const float dyAB = a->y - b->y, dyBC = b->y - c->y;
   const float area = dxAB * dyBC - dxBC * dyAB;

   if (area == 0.0f || area != area)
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
tdfx_hw_fan(tdfxContextPtr fx, const uint32_t *elts, unsigned first, unsigned count)
{
   const uint32_t smode = SST_SMODE_FAN | cull_smode(&fx->hw);
   unsigned rim = 1;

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
   hw->dirty |= (TDFX_R_BIT(TDFX_R_COLBUFFERADDR) |
                 TDFX_R_BIT(TDFX_R_COLBUFFERSTRIDE) |
                 TDFX_R_BIT(TDFX_R_FBZMODE) | TDFX_R_BIT(TDFX_R_COLOR1) |
                 TDFX_R_BIT(TDFX_R_RENDERMODE) |
                 TDFX_R_BIT(TDFX_R_STENCILMODE)) & hw->present;
}
