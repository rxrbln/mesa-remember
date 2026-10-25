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
 * Glide3 state and drawing semantics on top of the kernel command stream.
 *
 * Register values are computed the way the Glide3 h5 sources (gglide.c,
 * distate.c, gtex.c) compute them for the window coordinate, packet 3
 * triangle setup path the DRI driver used.  Only registers whose value
 * changed are written; the kernel keeps no state between submissions, so
 * everything is written again after each one.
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

#define TDFX_GLIDE_STATE_DW	640	/* upper bound of one state validation */
#define TDFX_STRIP_CHUNK	60	/* even, vertices per strip piece */
#define TDFX_TMU_MASK(tmu)	(1u << (tmu))
#define TDFX_BATCH_VRAM_PERCENT	70	/* share of video memory one batch uses */
#define TDFX_PKT3_NV_MASK	(0xfu << SSTCP_PKT3_NUMVERTEX_SHIFT)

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

static const struct {
   uint8_t reg, chip;
} tracked_reg[TDFX_HW_NREGS] = {
   [TDFX_HW_FBZCOLORPATH] = { TDFX_REG_FBZCOLORPATH, 0 },
   [TDFX_HW_FOGMODE] = { TDFX_REG_FOGMODE, SST_CHIP_FBI },
   [TDFX_HW_ALPHAMODE] = { TDFX_REG_ALPHAMODE, 0 },
   [TDFX_HW_FBZMODE] = { TDFX_REG_FBZMODE, 0 },
   [TDFX_HW_CLIPLEFTRIGHT] = { TDFX_REG_CLIPLEFTRIGHT, 0 },
   [TDFX_HW_CLIPBOTTOMTOP] = { TDFX_REG_CLIPBOTTOMTOP, 0 },
   [TDFX_HW_FOGCOLOR] = { TDFX_REG_FOGCOLOR, 0 },
   [TDFX_HW_ZACOLOR] = { TDFX_REG_ZACOLOR, 0 },
   [TDFX_HW_STIPPLE] = { TDFX_REG_STIPPLE, 0 },
   [TDFX_HW_COLOR0] = { TDFX_REG_COLOR0, 0 },
   [TDFX_HW_COLOR1] = { TDFX_REG_COLOR1, 0 },
   [TDFX_HW_RENDERMODE] = { TDFX_REG_RENDERMODE, SST_CHIP_FBI },
   [TDFX_HW_STENCILMODE] = { TDFX_REG_STENCILMODE, 0 },
   [TDFX_HW_STENCILOP] = { TDFX_REG_STENCILOP, 0 },
   [TDFX_HW_COLBUFFERSTRIDE] = { TDFX_REG_COLBUFFERSTRIDE, 0 },
   [TDFX_HW_AUXBUFFERSTRIDE] = { TDFX_REG_AUXBUFFERSTRIDE, 0 },
   [TDFX_HW_COMBINEMODE] = { TDFX_REG_COMBINEMODE, SST_CHIP_FBI },
   [TDFX_HW_SSETUPMODE] = { TDFX_REG_SSETUPMODE, 0 },
   [TDFX_HW_TEXTUREMODE0] = { TDFX_REG_TEXTUREMODE, SST_CHIP_TMU0 },
   [TDFX_HW_TLOD0] = { TDFX_REG_TLOD, SST_CHIP_TMU0 },
   [TDFX_HW_TDETAIL0] = { TDFX_REG_TDETAIL, SST_CHIP_TMU0 },
   [TDFX_HW_TCOMBINEMODE0] = { TDFX_REG_COMBINEMODE, SST_CHIP_TMU0 },
   [TDFX_HW_TCHROMAKEY0] = { TDFX_REG_CHROMAKEY, SST_CHIP_TMU0 },
   [TDFX_HW_TCHROMARANGE0] = { TDFX_REG_CHROMARANGE, SST_CHIP_TMU0 },
   [TDFX_HW_TEXTUREMODE1] = { TDFX_REG_TEXTUREMODE, SST_CHIP_TMU1 },
   [TDFX_HW_TLOD1] = { TDFX_REG_TLOD, SST_CHIP_TMU1 },
   [TDFX_HW_TDETAIL1] = { TDFX_REG_TDETAIL, SST_CHIP_TMU1 },
   [TDFX_HW_TCOMBINEMODE1] = { TDFX_REG_COMBINEMODE, SST_CHIP_TMU1 },
   [TDFX_HW_TCHROMAKEY1] = { TDFX_REG_CHROMAKEY, SST_CHIP_TMU1 },
   [TDFX_HW_TCHROMARANGE1] = { TDFX_REG_CHROMARANGE, SST_CHIP_TMU1 },
};

#define TMU_REG(base, tmu) \
   ((base) + (tmu) * (TDFX_HW_TEXTUREMODE1 - TDFX_HW_TEXTUREMODE0))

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

static void
emit_reg_reloc(tdfxContextPtr fx, unsigned chip, unsigned reg,
               struct tdfx_bo *bo, uint32_t offset, uint32_t flags)
{
   uint32_t *dw = hw_space(fx, 2);

   if (dw) {
      dw[0] = pkt1_hdr(chip, reg, 1);
      dw[1] = offset;
      tdfx_cmdbuf_reloc(&fx->cmdbuf, &dw[1], bo, flags);
   }
}

static void
emit_tracked(tdfxContextPtr fx, enum tdfx_hw_reg r, uint32_t value)
{
   struct tdfx_hw_state *hw = &fx->hw;
   const uint64_t bit = 1ull << r;

   if ((hw->emitted_valid & bit) && hw->emitted[r] == value)
      return;
   emit_reg(fx, tracked_reg[r].chip, tracked_reg[r].reg, value);
   hw->emitted[r] = value;
   hw->emitted_valid |= bit;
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
 * Frame buffer state (gglide.c, distate.c)
 */

static void
hw_alpha_blend(struct tdfx_hw_state *hw)
{
   uint32_t alphamode = hw->alphaMode;
   GrAlphaBlendFnc_t alpha_sf = hw->alpha_sf, alpha_df = hw->alpha_df;

   if (hw->pixel_size == 4) {
      switch (alpha_sf) {
      case GR_BLEND_ZERO:
      case GR_BLEND_SRC_ALPHA:
      case GR_BLEND_DST_ALPHA:
      case GR_BLEND_ONE:
      case GR_BLEND_ONE_MINUS_SRC_ALPHA:
      case GR_BLEND_ONE_MINUS_DST_ALPHA:
         break;
      default:
         alpha_sf = GR_BLEND_ONE;
         break;
      }
      switch (alpha_df) {
      case GR_BLEND_ZERO:
      case GR_BLEND_SRC_ALPHA:
      case GR_BLEND_DST_ALPHA:
      case GR_BLEND_ONE:
      case GR_BLEND_ONE_MINUS_SRC_ALPHA:
      case GR_BLEND_ONE_MINUS_DST_ALPHA:
         break;
      default:
         alpha_df = GR_BLEND_ZERO;
         break;
      }
   } else {
      if (alpha_sf != GR_BLEND_ONE && alpha_sf != GR_BLEND_ZERO)
         alpha_sf = GR_BLEND_ONE;
      if (alpha_df != GR_BLEND_ONE && alpha_df != GR_BLEND_ZERO)
         alpha_df = GR_BLEND_ZERO;
   }

   if (hw->rgb_sf == GR_BLEND_ONE && hw->rgb_df == GR_BLEND_ZERO &&
       alpha_sf == GR_BLEND_ONE && alpha_df == GR_BLEND_ZERO)
      alphamode &= ~SST_ENALPHABLEND;
   else
      alphamode |= SST_ENALPHABLEND;

   alphamode &= ~SST_BLENDFACT_MASK;
   alphamode |= ((uint32_t) hw->rgb_sf << SST_RGBSRCFACT_SHIFT) |
                ((uint32_t) hw->rgb_df << SST_RGBDSTFACT_SHIFT) |
                ((uint32_t) alpha_sf << SST_ASRCFACT_SHIFT) |
                ((uint32_t) alpha_df << SST_ADSTFACT_SHIFT);
   hw->alphaMode = alphamode;
}

static void
hw_alpha_test(struct tdfx_hw_state *hw)
{
   uint32_t alphamode = hw->alphaMode;

   alphamode &= ~(SST_ALPHAFUNC | SST_ENALPHAFUNC | SST_ALPHAREF);
   if (hw->alpha_fnc != GR_CMP_ALWAYS)
      alphamode |= (hw->alpha_fnc << SST_ALPHAFUNC_SHIFT) | SST_ENALPHAFUNC;
   alphamode |= (uint32_t) hw->alpha_ref << SST_ALPHAREF_SHIFT;
   hw->alphaMode = alphamode;
}

static void
hw_fbzmode(struct tdfx_hw_state *hw)
{
   uint32_t fbzMode = hw->fbzMode;
   const bool fog_param = hw->layout.enable & (1 << TDFX_P_FOG);

   fbzMode &= ~(SST_ENCHROMAKEY | SST_ZFUNC | SST_ENDEPTHBUFFER | SST_WBUFFER |
                SST_ENZBIAS | SST_ZCOMPARE_TO_ZACOLOR | SST_DEPTH_FLOAT_SEL |
                SST_ENDITHER | SST_DITHER2x2 | SST_ENDITHERSUBTRACT |
                SST_ENSTIPPLE | SST_ENSTIPPLEPATTERN |
                SST_RGBWRMASK | SST_ZAWRMASK | SST_ENALPHABUFFER);
   fbzMode |= SST_ENRECTCLIP;

   fbzMode |= hw->depth_fnc << SST_ZFUNC_SHIFT;

   switch (hw->depth_mode) {
   case GR_DEPTHBUFFER_ZBUFFER:
      fbzMode |= SST_ENDEPTHBUFFER | SST_ENZBIAS;
      break;
   case GR_DEPTHBUFFER_WBUFFER:
      fbzMode |= SST_ENDEPTHBUFFER | SST_WBUFFER | SST_ENZBIAS;
      if (fog_param)
         fbzMode = (fbzMode | SST_DEPTH_FLOAT_SEL) & ~SST_WBUFFER;
      break;
   case GR_DEPTHBUFFER_ZBUFFER_COMPARE_TO_BIAS:
      fbzMode |= SST_ENDEPTHBUFFER | SST_ZCOMPARE_TO_ZACOLOR;
      break;
   case GR_DEPTHBUFFER_WBUFFER_COMPARE_TO_BIAS:
      fbzMode |= SST_ENDEPTHBUFFER | SST_WBUFFER | SST_ZCOMPARE_TO_ZACOLOR;
      if (fog_param)
         fbzMode = (fbzMode | SST_DEPTH_FLOAT_SEL) & ~SST_WBUFFER;
      break;
   }

   if (hw->dither != GR_DITHER_DISABLE && hw->pixel_size != 4)
      fbzMode |= SST_ENDITHER | SST_DITHER2x2 | SST_ENDITHERSUBTRACT;

   if (hw->stipple_mode == GR_STIPPLE_PATTERN)
      fbzMode |= SST_ENSTIPPLE | SST_ENSTIPPLEPATTERN;
   else if (hw->stipple_mode == GR_STIPPLE_ROTATE)
      fbzMode |= SST_ENSTIPPLE;

   /* The alpha mask is ignored while depth writes are enabled */
   if (hw->color_mask_rgb)
      fbzMode |= SST_RGBWRMASK;
   if (hw->depth_mask) {
      if (hw->aux.bo)
         fbzMode |= SST_ZAWRMASK;
   } else if (hw->color_mask_a && hw->aux.bo) {
      fbzMode |= SST_ENALPHABUFFER | SST_ZAWRMASK;
   }

   /* Without an aux buffer nothing may access it */
   if (!hw->aux.bo)
      fbzMode &= ~(SST_ENDEPTHBUFFER | SST_ENALPHABUFFER | SST_ZAWRMASK);

   hw->fbzMode = fbzMode;
}

static void
hw_clip(tdfxContextPtr fx)
{
   struct tdfx_hw_state *hw = &fx->hw;
   uint32_t minx = hw->clip_minx, miny = hw->clip_miny;
   uint32_t maxx = hw->clip_maxx, maxy = hw->clip_maxy;
   uint32_t w = fx->width > 0 ? fx->width : 0;
   uint32_t h = fx->height > 0 ? fx->height : 0;

   if (minx > maxx) {
      uint32_t t = minx;
      minx = maxx;
      maxx = t;
   }
   if (miny > maxy) {
      uint32_t t = miny;
      miny = maxy;
      maxy = t;
   }
   /* windowed rendering clips to the buffer size */
   maxx = MIN2(maxx, w);
   maxy = MIN2(maxy, h);
   minx = MIN2(minx, maxx);
   miny = MIN2(miny, maxy);

   hw->clipLeftRight = (minx << SST_CLIPLEFT_SHIFT) | maxx;
   hw->clipBottomTop = (miny << SST_CLIPBOTTOM_SHIFT) | maxy;
}

static void
hw_fogmode(struct tdfx_hw_state *hw)
{
   uint32_t fogmode = hw->fogMode;

   fogmode &= ~(SST_ENFOGGING | SST_FOGADD | SST_FOGMULT | SST_FOG_Z |
                SST_FOG_CONSTANT);

   switch (hw->fog_mode & 0xff) {
   case GR_FOG_WITH_TABLE_ON_FOGCOORD_EXT:
   case GR_FOG_WITH_TABLE_ON_W:
      fogmode |= SST_ENFOGGING;
      break;
   case GR_FOG_WITH_ITERATED_Z:
      fogmode |= SST_ENFOGGING | SST_FOG_Z;
      break;
   }
   if (hw->fog_mode & GR_FOG_MULT2)
      fogmode |= SST_FOGMULT;
   if (hw->fog_mode & GR_FOG_ADD2)
      fogmode |= SST_FOGADD;
   fogmode |= SST_FOG_DITHER | SST_FOG_ZONES;

   if (hw->napalm) {
      fogmode &= ~(SST_RGB_BLEND_REVERSE | SST_RGB_BLEND_SUB |
                   SST_A_BLEND_REVERSE | SST_A_BLEND_SUB);
      if (hw->rgb_op == GR_BLEND_OP_SUB)
         fogmode |= SST_RGB_BLEND_SUB;
      else if (hw->rgb_op == GR_BLEND_OP_REVSUB)
         fogmode |= SST_RGB_BLEND_REVERSE | SST_RGB_BLEND_SUB;
      if (hw->alpha_op == GR_BLEND_OP_SUB)
         fogmode |= SST_A_BLEND_SUB;
      else if (hw->alpha_op == GR_BLEND_OP_REVSUB)
         fogmode |= SST_A_BLEND_REVERSE | SST_A_BLEND_SUB;
   }
   hw->fogMode = fogmode;
}

/* _grUpdateParamIndex and _grRebuildDataList for window coordinates */
static void
hw_param_index(struct tdfx_hw_state *hw)
{
   static const uint32_t tmu_params[4] = {
      SST_SETUP_Wfbi,
      SST_SETUP_Wfbi | SST_SETUP_W0 | SST_SETUP_ST0,
      SST_SETUP_Wfbi | SST_SETUP_W1 | SST_SETUP_ST1,
      SST_SETUP_Wfbi | SST_SETUP_W0 | SST_SETUP_ST0 | SST_SETUP_W1 |
      SST_SETUP_ST1,
   };
   const struct tdfx_vertex_layout *l = &hw->layout;
   const unsigned en = l->enable;
   const bool fog = en & (1 << TDFX_P_FOG);
   const bool packed = en & (1 << TDFX_P_PARGB);
   uint32_t p = 0, smode;
   unsigned n = 0;

#define EN(x) (en & (1 << TDFX_P_##x))

   if (hw->fbzColorPath & SST_ENTEXTUREMAP)
      p |= tmu_params[hw->tmuMask & 3];
   if (hw->cc_requires_it_rgb || hw->tmu[0].tcc_requires_it_rgb ||
       hw->tmu[1].tcc_requires_it_rgb)
      p |= SST_SETUP_RGB;
   if (hw->ac_requires_it_alpha || hw->tmu[0].tac_requires_it_alpha ||
       hw->tmu[1].tac_requires_it_alpha)
      p |= SST_SETUP_A;
   if ((hw->fbzColorPath & SST_ALOCALSELECT) == SST_ALOCAL_Z)
      p |= SST_SETUP_Z;
   if (hw->fbzMode & SST_ENDEPTHBUFFER) {
      if (hw->fbzMode & SST_WBUFFER) {
         p |= SST_SETUP_Wfbi;
         if ((hw->fogMode & SST_ENFOGGING) && fog)
            p |= SST_SETUP_Z;
      } else {
         p |= SST_SETUP_Z;
      }
   }
   if (hw->fogMode & SST_ENFOGGING)
      p |= (hw->fogMode & SST_FOG_Z) ? SST_SETUP_Z : SST_SETUP_Wfbi;

   /* prune what the vertex layout does not provide */
   if ((p & SST_SETUP_W0) && !EN(Q0) && (!fog || !EN(Q)))
      p &= ~SST_SETUP_W0;
   if ((p & (SST_SETUP_ST0 | SST_SETUP_ST1)) ==
       (SST_SETUP_ST0 | SST_SETUP_ST1) && !EN(ST1))
      p &= ~SST_SETUP_ST1;
   if ((p & SST_SETUP_W1) && !EN(Q1) && (!fog || !EN(Q)))
      p &= ~SST_SETUP_W1;

   if (packed) {
      if (!EN(PARGB))
         p &= ~(SST_SETUP_A | SST_SETUP_RGB);
   } else {
      if (!EN(A))
         p &= ~SST_SETUP_A;
      if (!EN(RGB))
         p &= ~SST_SETUP_RGB;
   }
   if (!fog) {
      if (!EN(Z))
         p &= ~SST_SETUP_Z;
      if (!EN(Q))
         p &= ~SST_SETUP_Wfbi;
   } else if (!EN(Q)) {
      p &= ~SST_SETUP_Z;
   }
   if (!EN(ST0))
      p &= ~SST_SETUP_ST0;
   if (!EN(ST1))
      p &= ~SST_SETUP_ST1;
   if (!fog) {
      if (!EN(Q0))
         p &= ~SST_SETUP_W0;
      if (!EN(Q1))
         p &= ~SST_SETUP_W1;
   }

   /* parameter data following XY */
   hw->data_packed = packed;
   if (packed) {
      if (p & (SST_SETUP_RGB | SST_SETUP_A))
         hw->data_list[n++] = l->offset[TDFX_P_PARGB];
   } else {
      if (p & SST_SETUP_RGB) {
         hw->data_list[n++] = l->offset[TDFX_P_RGB];
         hw->data_list[n++] = l->offset[TDFX_P_RGB] + 4;
         hw->data_list[n++] = l->offset[TDFX_P_RGB] + 8;
      }
      if (p & SST_SETUP_A)
         hw->data_list[n++] = l->offset[TDFX_P_A];
   }
   if (p & SST_SETUP_Z)
      hw->data_list[n++] = (hw->fbzMode & SST_DEPTH_FLOAT_SEL) ?
                           l->offset[TDFX_P_Q] : l->offset[TDFX_P_Z];
   if (p & SST_SETUP_Wfbi)
      hw->data_list[n++] = fog ? l->offset[TDFX_P_FOG] : l->offset[TDFX_P_Q];
   if (p & SST_SETUP_W0)
      hw->data_list[n++] = EN(Q0) ? l->offset[TDFX_P_Q0] : l->offset[TDFX_P_Q];
   if (p & SST_SETUP_ST0) {
      hw->data_list[n++] = l->offset[TDFX_P_ST0];
      hw->data_list[n++] = l->offset[TDFX_P_ST0] + 4;
   }
   if (p & SST_SETUP_W1)
      hw->data_list[n++] = EN(Q1) ? l->offset[TDFX_P_Q1] : l->offset[TDFX_P_Q];
   if (p & SST_SETUP_ST1) {
      hw->data_list[n++] = l->offset[TDFX_P_ST1];
      hw->data_list[n++] = l->offset[TDFX_P_ST1] + 4;
   }
#undef EN

   hw->paramIndex = p;
   hw->data_count = n;

   /* _grUpdateTriPacketHdr */
   if (hw->cull_mode != GR_CULL_DISABLE)
      smode = SST_SMODE_CULL_ENABLE |
              (hw->cull_mode == GR_CULL_NEGATIVE ? SST_SMODE_CULL_NEGATIVE : 0);
   else
      smode = SST_SMODE_PINGPONG_DISABLE;
   hw->pkt3_hdr = SSTCP_PKT3 | (p << SSTCP_PKT3_PMASK_SHIFT) |
                  (smode << SSTCP_PKT3_SMODE_SHIFT) |
                  (packed ? SSTCP_PKT3_PACKEDCOLOR : 0);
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
hw_compute(tdfxContextPtr fx)
{
   struct tdfx_hw_state *hw = &fx->hw;
   bool alpha_test_opt;
   unsigned t;

   /* fbzColorPath */
   if (hw->combine_ext) {
      hw_ac_ext_fbzcolorpath(hw, &hw->acx);
      hw->fbzColorPath &= ~SST_LOCALSELECT_OVERRIDE_WITH_ATEX;
      hw_cc_ext_fbzcolorpath(hw, &hw->ccx);
   } else {
      hw->combineMode &= ~(SST_CM_CC_MASK | SST_CM_CCA_MASK |
                           SST_CM_USE_COMBINE_MODE);
      hw_alpha_combine(hw, &hw->ac);
      hw->fbzColorPath &= ~SST_LOCALSELECT_OVERRIDE_WITH_ATEX;
      hw_color_combine(hw, &hw->cc);
   }

   /* alphaMode, with alpha test rejecting invisible blended fragments */
   alpha_test_opt = hw->rgb_sf == GR_BLEND_SRC_ALPHA &&
                    hw->rgb_df == GR_BLEND_ONE_MINUS_SRC_ALPHA &&
                    hw->rgb_op == GR_BLEND_OP_ADD && !hw->depth_mask &&
                    (hw->stencil_wmask == 0 || !hw->stencil_enable);
   hw_alpha_blend(hw);
   hw_alpha_test(hw);
   if (alpha_test_opt && !(hw->alphaMode & SST_ENALPHAFUNC)) {
      hw->alphaMode &= ~(SST_ALPHAFUNC | SST_ENALPHAFUNC | SST_ALPHAREF);
      hw->alphaMode |= SST_ENALPHAFUNC | SST_ALPHAFUNC_GT;
   }

   hw_fbzmode(hw);
   hw_clip(fx);
   hw->fogColor = tdfx_swizzle_color(hw->fog_color);
   hw->zaColor = (hw->zaColor & ~SST_ZACOLOR_DEPTH) |
                 ((uint32_t) hw->depth_bias & SST_ZACOLOR_DEPTH);

   if (hw->napalm) {
      if (hw->stencil_enable)
         hw->stencilMode = ((uint32_t) hw->stencil_fnc << SST_STENCIL_FUNC_SHIFT) |
                           ((uint32_t) hw->stencil_ref << SST_STENCIL_REF_SHIFT) |
                           ((uint32_t) hw->stencil_mask << SST_STENCIL_MASK_SHIFT) |
                           ((uint32_t) hw->stencil_wmask << SST_STENCIL_WMASK_SHIFT) |
                           SST_STENCIL_ENABLE;
      else
         hw->stencilMode = 0;
      hw->stencilOp = (hw->stencil_fail << SST_STENCIL_SFAIL_OP_SHIFT) |
                      (hw->stencil_zfail << SST_STENCIL_ZFAIL_OP_SHIFT) |
                      (hw->stencil_zpass << SST_STENCIL_ZPASS_OP_SHIFT);

      if (hw->combine_ext) {
         const struct tdfx_combine_ext_args *c = &hw->ccx, *a = &hw->acx;

         hw_cc_ext_combinemode(hw, c);
         hw_ac_ext_combinemode(hw, a);
         hw->cc_requires_it_rgb = c->a == GR_CMBX_ITRGB ||
                                  c->b == GR_CMBX_ITRGB ||
                                  c->c == GR_CMBX_ITRGB ||
                                  c->d == GR_CMBX_ITRGB;
         hw->ac_requires_it_alpha = c->a == GR_CMBX_ITALPHA ||
                                    c->b == GR_CMBX_ITALPHA ||
                                    c->c == GR_CMBX_ITALPHA ||
                                    a->a == GR_CMBX_ITALPHA ||
                                    a->b == GR_CMBX_ITALPHA ||
                                    a->c == GR_CMBX_ITALPHA ||
                                    a->d == GR_CMBX_ITALPHA;
      }

      hw->renderMode &= ~SST_RM_RGBA_WMASK;
      if (hw->color_mask_ext[0])
         hw->renderMode |= SST_RM_RED_WMASK;
      if (hw->color_mask_ext[1])
         hw->renderMode |= SST_RM_GREEN_WMASK;
      if (hw->color_mask_ext[2])
         hw->renderMode |= SST_RM_BLUE_WMASK;
      if (hw->color_mask_ext[3])
         hw->renderMode |= SST_RM_ALPHA_WMASK;
   }

   hw->color0 = hw->color1 = tdfx_swizzle_color(hw->constant_color);
   hw_fogmode(hw);

   hw->tmuMask = hw->tmuMaskShadow;
   for (t = hw->num_tmus; t < 2; t++)
      hw->tmuMask &= ~TDFX_TMU_MASK(t);

   hw_param_index(hw);
}

static void
emit_buffer(tdfxContextPtr fx, unsigned reg, enum tdfx_hw_reg stride_reg,
            const struct tdfx_hw_buffer *buf, struct tdfx_bo **emitted)
{
   if (!buf->bo)
      return;
   if (*emitted != buf->bo) {
      emit_reg_reloc(fx, 0, reg, buf->bo, 0, TDFX_SUBMIT_BO_WRITE);
      *emitted = buf->bo;
   }
   emit_tracked(fx, stride_reg, buf->pitch);
}

static void
emit_tmu(tdfxContextPtr fx, unsigned t, bool required)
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

   emit_tracked(fx, TMU_REG(TDFX_HW_TEXTUREMODE0, t), mode);
   emit_tracked(fx, TMU_REG(TDFX_HW_TLOD0, t), lod);
   emit_tracked(fx, TMU_REG(TDFX_HW_TDETAIL0, t), tmu->tDetail);
   if (bo && (hw->emitted_tex[t] != bo || hw->emitted_tex_base[t] != base)) {
      emit_reg_reloc(fx, TDFX_TMU_MASK(t) << 1, TDFX_REG_TEXBASEADDR, bo,
                     (uint32_t) base, TDFX_SUBMIT_BO_READ);
      hw->emitted_tex[t] = bo;
      hw->emitted_tex_base[t] = base;
   }

   if (hw->napalm) {
      uint32_t key = 0, range = 0;

      emit_tracked(fx, TMU_REG(TDFX_HW_TCOMBINEMODE0, t), tmu->combineMode);
      if (tmu->combineMode & SST_CM_DISABLE_CHROMA_SUBSTITUTION)
         key = range = tmu->color;
      emit_tracked(fx, TMU_REG(TDFX_HW_TCHROMAKEY0, t), key);
      emit_tracked(fx, TMU_REG(TDFX_HW_TCHROMARANGE0, t), range);
   }
}

static void
hw_emit(tdfxContextPtr fx)
{
   struct tdfx_hw_state *hw = &fx->hw;
   bool required;
   unsigned t, i;

   /* nopCMD on transitions into and out of texturing */
   if ((hw->emitted_valid & (1ull << TDFX_HW_FBZCOLORPATH)) &&
       ((hw->emitted[TDFX_HW_FBZCOLORPATH] ^ hw->fbzColorPath) &
        SST_ENTEXTUREMAP))
      emit_reg(fx, 0, TDFX_REG_NOPCMD, 0);

   emit_buffer(fx, TDFX_REG_COLBUFFERADDR, TDFX_HW_COLBUFFERSTRIDE, &hw->col,
               &hw->emitted_col);
   emit_buffer(fx, TDFX_REG_AUXBUFFERADDR, TDFX_HW_AUXBUFFERSTRIDE, &hw->aux,
               &hw->emitted_aux);

   emit_tracked(fx, TDFX_HW_FBZCOLORPATH, hw->fbzColorPath);
   emit_tracked(fx, TDFX_HW_ALPHAMODE, hw->alphaMode);
   emit_tracked(fx, TDFX_HW_FBZMODE, hw->fbzMode);
   emit_tracked(fx, TDFX_HW_CLIPLEFTRIGHT, hw->clipLeftRight);
   emit_tracked(fx, TDFX_HW_CLIPBOTTOMTOP, hw->clipBottomTop);
   emit_tracked(fx, TDFX_HW_FOGCOLOR, hw->fogColor);
   emit_tracked(fx, TDFX_HW_ZACOLOR, hw->zaColor);
   if (hw->napalm) {
      emit_tracked(fx, TDFX_HW_STENCILMODE, hw->stencilMode);
      emit_tracked(fx, TDFX_HW_STENCILOP, hw->stencilOp);
      emit_tracked(fx, TDFX_HW_COMBINEMODE, hw->combineMode);
      emit_tracked(fx, TDFX_HW_RENDERMODE, hw->renderMode);
   }
   emit_tracked(fx, TDFX_HW_STIPPLE, hw->stipple);
   emit_tracked(fx, TDFX_HW_COLOR0, hw->color0);
   emit_tracked(fx, TDFX_HW_COLOR1, hw->color1);
   emit_tracked(fx, TDFX_HW_FOGMODE, hw->fogMode);

   if ((hw->fogMode & SST_ENFOGGING) && !hw->fogtable_valid) {
      uint32_t *dw = hw_space(fx, 1 + 32);

      if (dw) {
         dw[0] = pkt1_hdr(0, TDFX_REG_FOGTABLE, 32);
         for (i = 0; i < 32; i++)
            dw[1 + i] = hw->fog_table[i];
         hw->fogtable_valid = true;
      }
   }

   /* downstream units decide whether the upstream one is in use */
   required = hw->cc_requires_texture || hw->ac_requires_texture;
   for (t = 0; t < hw->num_tmus; t++) {
      if (t > 0)
         required = required && (hw->tmu[t - 1].tcc_requires_prev_texture ||
                                 hw->tmu[t - 1].tac_requires_prev_texture);
      emit_tmu(fx, t, required);
   }
}

/* Room for ndw dwords of drawing after the state, flushing if needed. */
static void
hw_prepare(tdfxContextPtr fx, unsigned ndw)
{
   struct tdfx_hw_state *hw = &fx->hw;
   struct tdfx_bo *bos[5] = {
      hw->col.bo, hw->aux.bo, hw->tmu[0].bo, hw->tmu[1].bo, hw->null_tex
   };
   const uint64_t limit = fx->fxScreen->vram_size * TDFX_BATCH_VRAM_PERCENT / 100;

   if (!tdfx_cmdbuf_reserve(&fx->cmdbuf, ndw + TDFX_GLIDE_STATE_DW) ||
       fx->cmdbuf.bo_size + tdfx_cmdbuf_extra_size(&fx->cmdbuf, bos, 5) > limit)
      tdfxFlushCmdBuf(fx);

   if (hw->invalid) {
      hw_compute(fx);
      hw->invalid = false;
      hw->dirty = true;
   }
   if (hw->dirty) {
      hw_emit(fx);
      hw->dirty = false;
   }
}

void
tdfx_hw_lost_context(tdfxContextPtr fx)
{
   struct tdfx_hw_state *hw = &fx->hw;

   hw->emitted_valid = 0;
   hw->fogtable_valid = false;
   hw->emitted_col = hw->emitted_aux = NULL;
   hw->emitted_tex[0] = hw->emitted_tex[1] = NULL;
   hw->tri_pkt = -1;
   hw->dirty = true;
}

void
tdfx_hw_set_buffers(tdfxContextPtr fx, struct tdfx_bo *col, uint32_t col_pitch,
                    uint32_t col_cpp, struct tdfx_bo *aux, uint32_t aux_pitch,
                    uint32_t aux_cpp)
{
   struct tdfx_hw_state *hw = &fx->hw;

   if (hw->col.bo != col)
      hw->emitted_col = NULL;
   if (hw->aux.bo != aux)
      hw->emitted_aux = NULL;
   tdfx_bo_reference(&hw->col.bo, col);
   tdfx_bo_reference(&hw->aux.bo, aux);
   hw->col.pitch = col_pitch;
   hw->col.cpp = col_cpp;
   hw->aux.pitch = aux_pitch;
   hw->aux.cpp = aux_cpp;
   hw->pixel_size = col_cpp == 4 ? 4 : 2;
   hw->renderMode = (hw->renderMode & ~0x3) |
                    (hw->pixel_size == 4 ? SST_RM_32BPP : SST_RM_16BPP);
   hw->invalid = true;
}

void
tdfx_hw_init(tdfxContextPtr fx, unsigned num_tmus, bool napalm)
{
   struct tdfx_hw_state *hw = &fx->hw;
   unsigned t;

   memset(hw, 0, sizeof(*hw));
   hw->num_tmus = MIN2(num_tmus, 2);
   hw->napalm = napalm;
   hw->pixel_size = 2;

   /* grSstWinOpen and grGlideInit defaults */
   hw->rgb_sf = hw->alpha_sf = GR_BLEND_ONE;
   hw->rgb_df = hw->alpha_df = GR_BLEND_ZERO;
   hw->alpha_fnc = GR_CMP_ALWAYS;
   hw->cc.function = GR_COMBINE_FUNCTION_SCALE_OTHER;
   hw->cc.factor = GR_COMBINE_FACTOR_ONE;
   hw->cc.local = GR_COMBINE_LOCAL_ITERATED;
   hw->cc.other = GR_COMBINE_OTHER_ITERATED;
   hw->ac = hw->cc;
   hw->depth_fnc = GR_CMP_LESS;
   hw->color_mask_rgb = FXTRUE;
   for (t = 0; t < 4; t++)
      hw->color_mask_ext[t] = FXTRUE;
   hw->stencil_fnc = GR_CMP_ALWAYS;
   hw->stencil_mask = hw->stencil_wmask = 0xff;
   hw->fbzMode = SST_ENRECTCLIP;
   hw->fogMode = SST_FOG_DITHER | SST_FOG_ZONES;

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

   tdfx_bo_reference(&hw->col.bo, NULL);
   tdfx_bo_reference(&hw->aux.bo, NULL);
   tdfx_bo_reference(&hw->tmu[0].bo, NULL);
   tdfx_bo_reference(&hw->tmu[1].bo, NULL);
   tdfx_bo_reference(&hw->null_tex, NULL);
}

/* ================================================================
 * State entry points
 */

void
tdfx_grAlphaBlendFunction(tdfxContextPtr fx, GrAlphaBlendFnc_t rgb_sf,
                          GrAlphaBlendFnc_t rgb_df, GrAlphaBlendFnc_t alpha_sf,
                          GrAlphaBlendFnc_t alpha_df)
{
   struct tdfx_hw_state *hw = &fx->hw;

   hw->rgb_sf = rgb_sf;
   hw->rgb_df = rgb_df;
   hw->alpha_sf = alpha_sf;
   hw->alpha_df = alpha_df;
   hw->invalid = true;
}

void
tdfx_grAlphaBlendFunctionExt(tdfxContextPtr fx, GrAlphaBlendFnc_t rgb_sf,
                             GrAlphaBlendFnc_t rgb_df, GrAlphaBlendOp_t rgb_op,
                             GrAlphaBlendFnc_t alpha_sf,
                             GrAlphaBlendFnc_t alpha_df,
                             GrAlphaBlendOp_t alpha_op)
{
   tdfx_grAlphaBlendFunction(fx, rgb_sf, rgb_df, alpha_sf, alpha_df);
   fx->hw.rgb_op = rgb_op;
   fx->hw.alpha_op = alpha_op;
}

void
tdfx_grAlphaTestFunction(tdfxContextPtr fx, GrCmpFnc_t fnc)
{
   fx->hw.alpha_fnc = fnc;
   fx->hw.invalid = true;
}

void
tdfx_grAlphaTestReferenceValue(tdfxContextPtr fx, GrAlpha_t value)
{
   fx->hw.alpha_ref = value;
   fx->hw.invalid = true;
}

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

void
tdfx_grDepthBufferMode(tdfxContextPtr fx, GrDepthBufferMode_t mode)
{
   fx->hw.depth_mode = mode;
   fx->hw.invalid = true;
}

void
tdfx_grDepthBufferFunction(tdfxContextPtr fx, GrCmpFnc_t fnc)
{
   fx->hw.depth_fnc = fnc;
   fx->hw.invalid = true;
}

void
tdfx_grDepthMask(tdfxContextPtr fx, FxBool mask)
{
   fx->hw.depth_mask = mask;
   fx->hw.invalid = true;
}

void
tdfx_grDepthBiasLevel(tdfxContextPtr fx, FxI32 level)
{
   fx->hw.depth_bias = level;
   fx->hw.invalid = true;
}

void
tdfx_grColorMask(tdfxContextPtr fx, FxBool rgb, FxBool a)
{
   fx->hw.color_mask_rgb = rgb;
   fx->hw.color_mask_a = a;
   fx->hw.invalid = true;
}

void
tdfx_grColorMaskExt(tdfxContextPtr fx, FxBool r, FxBool g, FxBool b, FxBool a)
{
   struct tdfx_hw_state *hw = &fx->hw;

   hw->color_mask_ext[0] = r;
   hw->color_mask_ext[1] = g;
   hw->color_mask_ext[2] = b;
   hw->color_mask_ext[3] = a;
   /* grColorMaskExt also sets the legacy masks */
   hw->color_mask_rgb = r || g || b;
   hw->color_mask_a = a;
   hw->invalid = true;
}

void
tdfx_grDitherMode(tdfxContextPtr fx, GrDitherMode_t mode)
{
   fx->hw.dither = mode;
   fx->hw.invalid = true;
}

void
tdfx_grStippleMode(tdfxContextPtr fx, GrStippleMode_t mode)
{
   fx->hw.stipple_mode = mode;
   fx->hw.invalid = true;
}

void
tdfx_grStipplePattern(tdfxContextPtr fx, GrStipplePattern_t stipple)
{
   fx->hw.stipple = stipple;
   fx->hw.invalid = true;
}

void
tdfx_grFogMode(tdfxContextPtr fx, GrFogMode_t mode)
{
   fx->hw.fog_mode = mode;
   fx->hw.invalid = true;
}

void
tdfx_grFogColorValue(tdfxContextPtr fx, GrColor_t color)
{
   fx->hw.fog_color = color;
   fx->hw.invalid = true;
}

/* 64 entries with deltas in .2 format, two per register */
void
tdfx_grFogTable(tdfxContextPtr fx, const GrFog_t *table)
{
   struct tdfx_hw_state *hw = &fx->hw;
   unsigned i;

   for (i = 0; i < 32; i++) {
      const uint32_t e0 = table[2 * i], e1 = table[2 * i + 1];
      const uint32_t n = (i == 31) ? e1 : table[2 * i + 2];
      const uint32_t d0 = ((e1 - e0) << 2) & 0xff;
      const uint32_t d1 = ((n - e1) << 2) & 0xff;

      hw->fog_table[i] = (e1 << 24) | (d1 << 16) | (e0 << 8) | d0;
   }
   hw->fogtable_valid = false;
   hw->invalid = true;
}

void
tdfx_grClipWindow(tdfxContextPtr fx, FxU32 minx, FxU32 miny, FxU32 maxx,
                  FxU32 maxy)
{
   struct tdfx_hw_state *hw = &fx->hw;

   hw->clip_minx = minx;
   hw->clip_miny = miny;
   hw->clip_maxx = maxx;
   hw->clip_maxy = maxy;
   hw->invalid = true;
}

void
tdfx_grCullMode(tdfxContextPtr fx, GrCullMode_t mode)
{
   fx->hw.cull_mode = mode;
   fx->hw.invalid = true;
}

void
tdfx_grStencilFunc(tdfxContextPtr fx, GrCmpFnc_t fnc, GrStencil_t ref,
                   GrStencil_t mask)
{
   fx->hw.stencil_fnc = fnc;
   fx->hw.stencil_ref = ref;
   fx->hw.stencil_mask = mask;
   fx->hw.invalid = true;
}

void
tdfx_grStencilMask(tdfxContextPtr fx, GrStencil_t mask)
{
   fx->hw.stencil_wmask = mask;
   fx->hw.invalid = true;
}

void
tdfx_grStencilOp(tdfxContextPtr fx, GrStencilOp_t fail, GrStencilOp_t zfail,
                 GrStencilOp_t zpass)
{
   fx->hw.stencil_fail = fail;
   fx->hw.stencil_zfail = zfail;
   fx->hw.stencil_zpass = zpass;
   fx->hw.invalid = true;
}

/* Antialiased primitives (GR_AA_ORDERED) are not provided. */
void
tdfx_grEnable(tdfxContextPtr fx, GrEnableMode_t mode)
{
   if (mode == GR_STENCIL_MODE_EXT) {
      fx->hw.stencil_enable = true;
      fx->hw.invalid = true;
   }
}

void
tdfx_grDisable(tdfxContextPtr fx, GrEnableMode_t mode)
{
   if (mode == GR_STENCIL_MODE_EXT) {
      fx->hw.stencil_enable = false;
      fx->hw.invalid = true;
   }
}

void
tdfx_grVertexLayout(tdfxContextPtr fx, FxU32 param, FxI32 offset, FxU32 mode)
{
   struct tdfx_vertex_layout *l = &fx->hw.layout;
   int p;

   switch (param) {
   case GR_PARAM_XY:	p = TDFX_P_XY; break;
   case GR_PARAM_Z:	p = TDFX_P_Z; break;
   case GR_PARAM_Q:	p = TDFX_P_Q; break;
   case GR_PARAM_FOG_EXT: p = TDFX_P_FOG; break;
   case GR_PARAM_A:	p = TDFX_P_A; break;
   case GR_PARAM_RGB:	p = TDFX_P_RGB; break;
   case GR_PARAM_PARGB:	p = TDFX_P_PARGB; break;
   case GR_PARAM_ST0:	p = TDFX_P_ST0; break;
   case GR_PARAM_ST1:	p = TDFX_P_ST1; break;
   case GR_PARAM_Q0:	p = TDFX_P_Q0; break;
   case GR_PARAM_Q1:	p = TDFX_P_Q1; break;
   default:
      return;
   }

   l->offset[p] = offset;
   if (mode == GR_PARAM_ENABLE)
      l->enable |= 1 << p;
   else
      l->enable &= ~(1 << p);
   fx->hw.invalid = true;
}

void
tdfx_grGlideGetVertexLayout(tdfxContextPtr fx,
                            struct tdfx_vertex_layout *layout)
{
   *layout = fx->hw.layout;
}

void
tdfx_grGlideSetVertexLayout(tdfxContextPtr fx,
                            const struct tdfx_vertex_layout *layout)
{
   fx->hw.layout = *layout;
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
 * Drawing
 */

static inline uint32_t
vtx_dword(const uint8_t *v, unsigned off)
{
   uint32_t d;

   memcpy(&d, v + off, 4);
   return d;
}

/* Packed colors are stored as B, G, R, A bytes */
static inline uint32_t
vtx_argb(const uint8_t *v, unsigned off)
{
   return ((uint32_t) v[off + 3] << 24) | ((uint32_t) v[off + 2] << 16) |
          ((uint32_t) v[off + 1] << 8) | v[off];
}

static inline unsigned
vertex_dw(const struct tdfx_hw_state *hw)
{
   return 2 + hw->data_count;
}

static uint32_t *
put_params(const struct tdfx_hw_state *hw, uint32_t *dw, const uint8_t *v)
{
   unsigned i = 0;

   if (hw->data_packed && (hw->paramIndex & (SST_SETUP_RGB | SST_SETUP_A)))
      *dw++ = vtx_argb(v, hw->data_list[i++]);
   for (; i < hw->data_count; i++)
      *dw++ = vtx_dword(v, hw->data_list[i]);
   return dw;
}

static uint32_t *
put_vertex(const struct tdfx_hw_state *hw, uint32_t *dw, const uint8_t *v)
{
   const unsigned xy = hw->layout.offset[TDFX_P_XY];

   *dw++ = vtx_dword(v, xy);
   *dw++ = vtx_dword(v, xy + 4);
   return put_params(hw, dw, v);
}

static uint32_t *
put_vertex_xy(const struct tdfx_hw_state *hw, uint32_t *dw, const uint8_t *v,
              float x, float y)
{
   *dw++ = fui(x);
   *dw++ = fui(y);
   return put_params(hw, dw, v);
}

static inline float
vtx_x(const struct tdfx_hw_state *hw, const uint8_t *v)
{
   float f;

   memcpy(&f, v + hw->layout.offset[TDFX_P_XY], 4);
   return f;
}

static inline float
vtx_y(const struct tdfx_hw_state *hw, const uint8_t *v)
{
   float f;

   memcpy(&f, v + hw->layout.offset[TDFX_P_XY] + 4, 4);
   return f;
}

static inline uint32_t
pkt3_hdr(const struct tdfx_hw_state *hw, uint32_t cmd, unsigned n,
         uint32_t smode_mask, uint32_t smode_set)
{
   uint32_t hdr = hw->pkt3_hdr & ~(smode_mask << SSTCP_PKT3_SMODE_SHIFT);

   return hdr | (smode_set << SSTCP_PKT3_SMODE_SHIFT) | cmd |
          (n << SSTCP_PKT3_NUMVERTEX_SHIFT);
}

/* Glide culls independent triangles on the host, zero area ones always */
static bool
tri_culled(const struct tdfx_hw_state *hw, const uint8_t *a, const uint8_t *b,
           const uint8_t *c)
{
   const float dxAB = vtx_x(hw, a) - vtx_x(hw, b);
   const float dxBC = vtx_x(hw, b) - vtx_x(hw, c);
   const float dyAB = vtx_y(hw, a) - vtx_y(hw, b);
   const float dyBC = vtx_y(hw, b) - vtx_y(hw, c);
   const float area = dxAB * dyBC - dxBC * dyAB;

   if (area == 0.0f || area != area)
      return true;
   if (hw->cull_mode == GR_CULL_NEGATIVE)
      return area < 0.0f;
   if (hw->cull_mode == GR_CULL_POSITIVE)
      return area > 0.0f;
   return false;
}

void
tdfx_grDrawTriangle(tdfxContextPtr fx, const void *a, const void *b,
                    const void *c)
{
   struct tdfx_hw_state *hw = &fx->hw;
   struct tdfx_cmdbuf *cb = &fx->cmdbuf;
   unsigned vdw;
   uint32_t *dw, hdr;

   hw_prepare(fx, 1 + 3 * TDFX_HW_MAX_VERTEX_DW);
   if (tri_culled(hw, a, b, c))
      return;

   vdw = vertex_dw(hw);
   hdr = pkt3_hdr(hw, SSTCP_PKT3_BDDBDD, 0, SST_SMODE_CULL_ENABLE |
                  SST_SMODE_CULL_NEGATIVE | SST_SMODE_PINGPONG_DISABLE,
                  SST_SMODE_PINGPONG_DISABLE);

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
   dw = put_vertex(hw, dw, a);
   dw = put_vertex(hw, dw, b);
   put_vertex(hw, dw, c);
   hw->tri_end = cb->used;
}

/* Vertices of a strip or fan piece, split into packets of 15 vertices. */
static void
emit_list(tdfxContextPtr fx, uint32_t smode, unsigned n,
          const uint8_t *(*get)(void *, unsigned), void *data,
          unsigned first, unsigned fan_center)
{
   struct tdfx_hw_state *hw = &fx->hw;
   const unsigned vdw = vertex_dw(hw);
   unsigned i = 0;

   while (i < n) {
      const unsigned m = MIN2(n - i, SSTCP_PKT3_MAXVERTEX);
      uint32_t *dw = hw_space(fx, 1 + m * vdw);
      unsigned k;

      if (!dw)
         return;
      dw[0] = pkt3_hdr(hw, i ? SSTCP_PKT3_DDDDDD : SSTCP_PKT3_BDDDDD, m,
                       SST_SMODE_FAN, smode);
      dw++;
      for (k = i; k < i + m; k++) {
         /* fan pieces start with the center vertex */
         const unsigned idx = (fan_center && k == 0) ? 0 :
                              first + k - (fan_center ? 1 : 0);

         dw = put_vertex(hw, dw, get(data, idx));
      }
      i += m;
   }
}

static void
draw_strip(tdfxContextPtr fx, unsigned count,
           const uint8_t *(*get)(void *, unsigned), void *data)
{
   unsigned start = 0;

   while (start + 2 < count) {
      const unsigned n = MIN2(count - start, TDFX_STRIP_CHUNK);

      hw_prepare(fx, n * TDFX_HW_MAX_VERTEX_DW + n);
      emit_list(fx, 0, n, get, data, start, 0);
      if (start + n >= count)
         break;
      /* pieces overlap by two vertices and start even to keep the winding */
      start += n - 2;
   }
}

static void
draw_fan(tdfxContextPtr fx, unsigned count,
         const uint8_t *(*get)(void *, unsigned), void *data)
{
   unsigned next = 1;

   while (next + 1 < count) {
      /* later pieces repeat the last rim vertex of the previous one */
      const unsigned rim = next == 1 ? 1 : next - 1;
      const unsigned n = MIN2(count - rim, TDFX_STRIP_CHUNK - 1);

      hw_prepare(fx, (n + 1) * TDFX_HW_MAX_VERTEX_DW + n + 1);
      emit_list(fx, SST_SMODE_FAN, n + 1, get, data, rim, 1);
      next = rim + n;
   }
}

static void
draw_lines(tdfxContextPtr fx, bool strip, unsigned count,
           const uint8_t *(*get)(void *, unsigned), void *data)
{
   struct tdfx_hw_state *hw = &fx->hw;
   const unsigned segs = strip ? (count ? count - 1 : 0) : count / 2;
   unsigned s;

   for (s = 0; s < segs; s++) {
      const uint8_t *a = get(data, strip ? s : 2 * s);
      const uint8_t *b = get(data, strip ? s + 1 : 2 * s + 1);
      float ax, ay, bx, by, dx, ady;
      uint32_t *dw;

      hw_prepare(fx, 1 + 4 * TDFX_HW_MAX_VERTEX_DW);

      /* draw from low to high y as a strip of two triangles */
      ady = vtx_y(hw, b) - vtx_y(hw, a);
      if (ady < 0.0f) {
         const uint8_t *t = a;
         a = b;
         b = t;
         ady = -ady;
      }
      ax = vtx_x(hw, a);
      ay = vtx_y(hw, a);
      bx = vtx_x(hw, b);
      by = vtx_y(hw, b);
      dx = fabsf(bx - ax);
      if (dx >= ady && dx == 0.0f)
         continue;

      dw = hw_space(fx, 1 + 4 * vertex_dw(hw));
      if (!dw)
         return;
      dw[0] = pkt3_hdr(hw, SSTCP_PKT3_BDDDDD, 4, 0xf, 0);
      dw++;
      if (dx >= ady) {
         dw = put_vertex_xy(hw, dw, b, bx, by - 0.5f);
         dw = put_vertex_xy(hw, dw, a, ax, ay - 0.5f);
         dw = put_vertex_xy(hw, dw, b, bx, by + 0.5f);
         put_vertex_xy(hw, dw, a, ax, ay + 0.5f);
      } else {
         dw = put_vertex_xy(hw, dw, b, bx - 0.5f, by);
         dw = put_vertex_xy(hw, dw, a, ax - 0.5f, ay);
         dw = put_vertex_xy(hw, dw, b, bx + 0.5f, by);
         put_vertex_xy(hw, dw, a, ax + 0.5f, ay);
      }
   }
}

/* A point is a small triangle covering the pixel center */
static void
draw_points(tdfxContextPtr fx, unsigned count,
            const uint8_t *(*get)(void *, unsigned), void *data)
{
   struct tdfx_hw_state *hw = &fx->hw;
   unsigned i;

   for (i = 0; i < count; i++) {
      const uint8_t *v = get(data, i);
      const float x = floorf(vtx_x(hw, v)), y = floorf(vtx_y(hw, v));
      uint32_t *dw;

      hw_prepare(fx, 6 + TDFX_HW_MAX_VERTEX_DW);
      dw = hw_space(fx, 5 + 1 + vertex_dw(hw));
      if (!dw)
         return;

      /* coordinates of the lower right and upper right corners only */
      dw[0] = (pkt3_hdr(hw, SSTCP_PKT3_BDDDDD, 2, 0xf, 0) &
               ~(0xfffu << SSTCP_PKT3_PMASK_SHIFT)) & ~SSTCP_PKT3_PACKEDCOLOR;
      dw[1] = fui(x + 1.0f);
      dw[2] = fui(y + 1.0f);
      dw[3] = fui(x + 1.0f);
      dw[4] = fui(y + 0.5f);
      dw[5] = pkt3_hdr(hw, SSTCP_PKT3_DDDDDD, 1, 0xf, 0);
      put_vertex_xy(hw, dw + 6, v, x + 0.5f, y + 0.5f);
   }
}

static const uint8_t *
get_ptr(void *data, unsigned i)
{
   return ((const uint8_t **) data)[i];
}

struct contig {
   const uint8_t *base;
   unsigned stride;
};

static const uint8_t *
get_contig(void *data, unsigned i)
{
   const struct contig *c = data;

   return c->base + (size_t) i * c->stride;
}

static void
draw_array(tdfxContextPtr fx, FxU32 mode, FxU32 count,
           const uint8_t *(*get)(void *, unsigned), void *data)
{
   unsigned i;

   switch (mode) {
   case GR_POINTS:
      draw_points(fx, count, get, data);
      break;
   case GR_LINE_STRIP:
      draw_lines(fx, true, count, get, data);
      break;
   case GR_LINES:
      draw_lines(fx, false, count, get, data);
      break;
   case GR_POLYGON:
   case GR_TRIANGLE_FAN:
      draw_fan(fx, count, get, data);
      break;
   case GR_TRIANGLE_STRIP:
      draw_strip(fx, count, get, data);
      break;
   case GR_TRIANGLES:
      for (i = 0; i + 2 < count; i += 3)
         tdfx_grDrawTriangle(fx, get(data, i), get(data, i + 1),
                             get(data, i + 2));
      break;
   }
}

void
tdfx_grDrawVertexArray(tdfxContextPtr fx, FxU32 mode, FxU32 count,
                       void *pointers)
{
   draw_array(fx, mode, count, get_ptr, pointers);
}

void
tdfx_grDrawVertexArrayContiguous(tdfxContextPtr fx, FxU32 mode, FxU32 count,
                                 void *vertices, FxU32 stride)
{
   struct contig c = { vertices, stride };

   draw_array(fx, mode, count, get_contig, &c);
}

void
tdfx_grDrawLine(tdfxContextPtr fx, const void *a, const void *b)
{
   const void *v[2] = { a, b };

   draw_lines(fx, false, 2, get_ptr, (void *) v);
}

void
tdfx_grDrawPoint(tdfxContextPtr fx, const void *a)
{
   draw_points(fx, 1, get_ptr, (void *) &a);
}

/* ================================================================
 * Buffer clears, the windowed path of grBufferClearExt
 */

bool
tdfx_grBufferClearExt(tdfxContextPtr fx, GrColor_t color, GrAlpha_t alpha,
                      FxU32 depth, GrStencil_t stencil)
{
   struct tdfx_hw_state *hw = &fx->hw;
   uint32_t fbzMode, colorBufMode, renderMode;
   bool doColor, doAux = false, doStencil = false;

   hw_prepare(fx, 64);
   fbzMode = hw->fbzMode;
   renderMode = hw->renderMode;

   if (hw->pixel_size == 4) {
      doColor = hw->renderMode & SST_RM_RGBA_WMASK;
      doStencil = (hw->stencilMode & SST_STENCIL_WMASK) &&
                  (hw->stencilMode & SST_STENCIL_ENABLE);
   } else {
      doColor = fbzMode & SST_RGBWRMASK;
   }

   if (fbzMode & SST_ZAWRMASK) {
      if (fbzMode & SST_ENALPHABUFFER) {
         doAux = true;
         depth = alpha;
      } else if (fbzMode & SST_ENDEPTHBUFFER) {
         doAux = true;
      }
   }

   if (!doColor && !doAux && !doStencil)
      return true;

   /* the fast fill applies whole stencil bytes only */
   if (doStencil && (hw->stencilMode & SST_STENCIL_WMASK) != SST_STENCIL_WMASK)
      return false;

   if (doColor) {
      color = tdfx_swizzle_color(color);
      if (hw->pixel_size == 4)
         color = (color & 0x00ffffff) | ((uint32_t) alpha << 24);
   }

   colorBufMode = (fbzMode & ~(SST_ZAWRMASK | SST_ENDEPTHBUFFER)) |
                  SST_RGBWRMASK | SST_ENRECTCLIP;
   emit_tracked(fx, TDFX_HW_FBZMODE, colorBufMode);

   if (doColor) {
      emit_tracked(fx, TDFX_HW_COLOR1, color);
      emit_reg(fx, 0, TDFX_REG_FASTFILLCMD, 1);
   }

   if ((doAux || doStencil) && hw->aux.bo) {
      uint32_t converted;

      if (hw->pixel_size == 2) {
         /* 16 bit depth expanded so the 565 truncation keeps all bits */
         const uint32_t red = ((depth >> 11) & 0x1f) << 3;
         const uint32_t green = ((depth >> 5) & 0x3f) << 2;
         const uint32_t blue = (depth & 0x1f) << 3;

         converted = (red << 16) | (green << 8) | blue;
      } else {
         uint32_t rm = renderMode & ~SST_RM_RGBA_WMASK;

         converted = depth;
         if (doAux)
            rm |= SST_RM_RED_WMASK | SST_RM_GREEN_WMASK | SST_RM_BLUE_WMASK;
         if (doStencil) {
            rm |= SST_RM_ALPHA_WMASK;
            converted = (depth & 0xffffff) | ((uint32_t) stencil << 24);
         }
         emit_tracked(fx, TDFX_HW_RENDERMODE, rm);
         emit_tracked(fx, TDFX_HW_STENCILMODE,
                      hw->stencilMode & ~(SST_STENCIL_WMASK | SST_STENCIL_ENABLE));
      }

      emit_tracked(fx, TDFX_HW_COLOR1, converted);
      emit_reg_reloc(fx, 0, TDFX_REG_COLBUFFERADDR, hw->aux.bo, 0,
                     TDFX_SUBMIT_BO_WRITE);
      hw->emitted_col = hw->aux.bo;
      emit_tracked(fx, TDFX_HW_COLBUFFERSTRIDE, hw->aux.pitch);
      emit_tracked(fx, TDFX_HW_FBZMODE, colorBufMode &
                   ~(SST_ENCHROMAKEY | SST_ENSTIPPLE | SST_ENDITHER));
      emit_reg(fx, 0, TDFX_REG_FASTFILLCMD, 1);
   }

   /* the regular state is written again before the next primitive */
   hw->dirty = true;
   return true;
}

/* ================================================================
 * Fog tables (gu.c), w of table entry i is 2^(3 + i/4) / (8 - i%4)
 */

static float
fog_index_to_w(int i)
{
   return (float) pow(2.0, 3.0 + (double) (i >> 2)) / (8 - (i & 3));
}

static GrFog_t
fog_value(float f)
{
   return (GrFog_t) (CLAMP(f, 0.0f, 1.0f) * 255.0f);
}

void
tdfx_guFogGenerateExp(GrFog_t *fogtable, float density)
{
   const float scale = 1.0f / (1.0f - expf(-density *
                                         fog_index_to_w(TDFX_FOG_TABLE_ENTRIES - 1)));
   int i;

   for (i = 0; i < TDFX_FOG_TABLE_ENTRIES; i++)
      fogtable[i] = fog_value((1.0f - expf(-density * fog_index_to_w(i))) *
                              scale);
}

void
tdfx_guFogGenerateExp2(GrFog_t *fogtable, float density)
{
   const float dmax = density * fog_index_to_w(TDFX_FOG_TABLE_ENTRIES - 1);
   const float scale = 1.0f / (1.0f - expf(-(dmax * dmax)));
   int i;

   for (i = 0; i < TDFX_FOG_TABLE_ENTRIES; i++) {
      const float dp = density * fog_index_to_w(i);

      fogtable[i] = fog_value((1.0f - expf(-(dp * dp))) * scale);
   }
}

void
tdfx_guFogGenerateLinear(GrFog_t *fogtable, float nearZ, float farZ)
{
   int i;

   for (i = 0; i < TDFX_FOG_TABLE_ENTRIES; i++) {
      const float w = MIN2(fog_index_to_w(i), 65535.0f);

      fogtable[i] = fog_value((w - nearZ) / (farZ - nearZ));
   }
}
