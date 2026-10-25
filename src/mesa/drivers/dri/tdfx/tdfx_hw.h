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
 * Glide3 state and drawing semantics on top of the kernel command stream.
 *
 * The DRI1 driver programmed the hardware through libglide3.  The entry
 * points used by the driver are provided here with an explicit context;
 * they build the same register values Glide did and emit them as command
 * FIFO packets into the submission buffer instead of touching hardware.
 */

#ifndef TDFX_HW_H
#define TDFX_HW_H

#include <stdbool.h>
#include <stdint.h>
#include "tdfx_glide.h"
#include "tdfx_bo.h"

struct tdfx_context;

/* Vertex parameters of grVertexLayout */
enum tdfx_param {
   TDFX_P_XY,
   TDFX_P_Z,
   TDFX_P_Q,
   TDFX_P_FOG,
   TDFX_P_A,
   TDFX_P_RGB,
   TDFX_P_PARGB,
   TDFX_P_ST0,
   TDFX_P_ST1,
   TDFX_P_Q0,
   TDFX_P_Q1,
   TDFX_P_COUNT
};

struct tdfx_vertex_layout {
   uint16_t offset[TDFX_P_COUNT];	/* bytes */
   uint16_t enable;			/* bit per tdfx_param */
};

/* Data dwords of a packet 3 vertex: XY, packed color, Z, Wfbi, W0, ST0, W1, ST1 */
#define TDFX_HW_MAX_VERTEX_DW	11

struct tdfx_hw_tmu {
   /* register shadows, updated by the gr*Tex* calls like Glide does */
   uint32_t textureMode;
   uint32_t tLOD;
   uint32_t tDetail;
   uint32_t combineMode;
   uint32_t color;			/* grConstantColorValueExt */

   /* texture source */
   struct tdfx_bo *bo;
   int32_t base;			/* offset of the 256 level in bo */
   int smallLod, largeLod;		/* hardware LOD index */
   int evenOdd;
   GrMipMapMode_t mmMode;

   bool tcc_requires_prev_texture, tac_requires_prev_texture;
   bool tcc_requires_texture, tac_requires_texture;
   bool tcc_requires_constant_color, tac_requires_constant_color;
   bool tcc_requires_it_rgb, tcc_requires_it_alpha, tac_requires_it_alpha;
};

struct tdfx_combine_args {
   GrCombineFunction_t function;
   GrCombineFactor_t factor;
   GrCombineLocal_t local;
   GrCombineOther_t other;
   FxBool invert;
};

struct tdfx_combine_ext_args {
   FxU32 a, a_mode, b, b_mode, c;
   FxBool c_invert;
   FxU32 d;
   FxBool d_invert;
   FxU32 shift;
   FxBool invert;
};

struct tdfx_hw_buffer {
   struct tdfx_bo *bo;
   uint32_t pitch;			/* bytes */
   uint32_t cpp;
};

/* Registers tracked for redundant write elimination */
enum tdfx_hw_reg {
   TDFX_HW_FBZCOLORPATH,
   TDFX_HW_FOGMODE,
   TDFX_HW_ALPHAMODE,
   TDFX_HW_FBZMODE,
   TDFX_HW_CLIPLEFTRIGHT,
   TDFX_HW_CLIPBOTTOMTOP,
   TDFX_HW_FOGCOLOR,
   TDFX_HW_ZACOLOR,
   TDFX_HW_STIPPLE,
   TDFX_HW_COLOR0,
   TDFX_HW_COLOR1,
   TDFX_HW_RENDERMODE,
   TDFX_HW_STENCILMODE,
   TDFX_HW_STENCILOP,
   TDFX_HW_COLBUFFERSTRIDE,
   TDFX_HW_AUXBUFFERSTRIDE,
   TDFX_HW_COMBINEMODE,
   TDFX_HW_SSETUPMODE,
   TDFX_HW_TEXTUREMODE0,
   TDFX_HW_TLOD0,
   TDFX_HW_TDETAIL0,
   TDFX_HW_TCOMBINEMODE0,
   TDFX_HW_TCHROMAKEY0,
   TDFX_HW_TCHROMARANGE0,
   TDFX_HW_TEXTUREMODE1,
   TDFX_HW_TLOD1,
   TDFX_HW_TDETAIL1,
   TDFX_HW_TCOMBINEMODE1,
   TDFX_HW_TCHROMAKEY1,
   TDFX_HW_TCHROMARANGE1,
   TDFX_HW_NREGS
};

struct tdfx_hw_state {
   /* Glide state arguments, validated before drawing */
   GrAlphaBlendFnc_t rgb_sf, rgb_df, alpha_sf, alpha_df;
   GrAlphaBlendOp_t rgb_op, alpha_op;
   GrCmpFnc_t alpha_fnc;
   GrAlpha_t alpha_ref;
   struct tdfx_combine_args cc, ac;
   struct tdfx_combine_ext_args ccx, acx;
   bool combine_ext;
   GrCmpFnc_t depth_fnc;
   GrDepthBufferMode_t depth_mode;
   FxBool depth_mask;
   FxI32 depth_bias;
   FxBool color_mask_rgb, color_mask_a;
   FxBool color_mask_ext[4];
   GrDitherMode_t dither;
   GrStippleMode_t stipple_mode;
   GrStipplePattern_t stipple;
   GrFogMode_t fog_mode;
   GrColor_t fog_color;
   uint32_t fog_table[32];
   uint32_t clip_minx, clip_miny, clip_maxx, clip_maxy;
   GrColor_t constant_color;
   GrCullMode_t cull_mode;
   bool stencil_enable;
   GrCmpFnc_t stencil_fnc;
   GrStencil_t stencil_ref, stencil_mask, stencil_wmask;
   GrStencilOp_t stencil_fail, stencil_zfail, stencil_zpass;
   struct tdfx_vertex_layout layout;
   struct tdfx_hw_buffer col, aux;
   bool invalid;

   /* register shadows */
   uint32_t fbzColorPath, fogMode, alphaMode, fbzMode;
   uint32_t clipLeftRight, clipBottomTop;
   uint32_t fogColor, zaColor, color0, color1;
   uint32_t renderMode, stencilMode, stencilOp, combineMode;
   struct tdfx_hw_tmu tmu[2];
   unsigned num_tmus;
   bool napalm;
   unsigned pixel_size;			/* bytes of the color buffer */

   /* combine bookkeeping as in Glide */
   bool cc_requires_texture, ac_requires_texture;
   bool cc_requires_it_rgb, ac_requires_it_alpha;
   uint32_t tmuMask, tmuMaskShadow, tcctmuMask, tactmuMask;

   /* triangle setup */
   uint32_t paramIndex;
   uint32_t pkt3_hdr;			/* mask, packed color and cull mode */
   uint16_t data_list[TDFX_HW_MAX_VERTEX_DW];
   unsigned data_count;
   bool data_packed;

   /* emitted register values, invalid after each submission */
   uint32_t emitted[TDFX_HW_NREGS];
   uint64_t emitted_valid;
   bool fogtable_valid;
   struct tdfx_bo *emitted_col, *emitted_aux, *emitted_tex[2];
   int32_t emitted_tex_base[2];
   int tri_pkt;				/* dword of an open BDDBDD packet */
   unsigned tri_end;			/* stream end after that packet */
   bool dirty;				/* state needs to be emitted */

   struct tdfx_bo *null_tex;		/* sampled by idle texture units */
};

void tdfx_hw_init(struct tdfx_context *fx, unsigned num_tmus, bool napalm);
void tdfx_hw_fini(struct tdfx_context *fx);
void tdfx_hw_lost_context(struct tdfx_context *fx);
void tdfx_hw_set_buffers(struct tdfx_context *fx,
                         struct tdfx_bo *col, uint32_t col_pitch,
                         uint32_t col_cpp,
                         struct tdfx_bo *aux, uint32_t aux_pitch,
                         uint32_t aux_cpp);
uint32_t tdfx_swizzle_color(GrColor_t color);

/* Glide state entry points */
void tdfx_grAlphaBlendFunction(struct tdfx_context *fx,
                               GrAlphaBlendFnc_t rgb_sf,
                               GrAlphaBlendFnc_t rgb_df,
                               GrAlphaBlendFnc_t alpha_sf,
                               GrAlphaBlendFnc_t alpha_df);
void tdfx_grAlphaBlendFunctionExt(struct tdfx_context *fx,
                                  GrAlphaBlendFnc_t rgb_sf,
                                  GrAlphaBlendFnc_t rgb_df,
                                  GrAlphaBlendOp_t rgb_op,
                                  GrAlphaBlendFnc_t alpha_sf,
                                  GrAlphaBlendFnc_t alpha_df,
                                  GrAlphaBlendOp_t alpha_op);
void tdfx_grAlphaTestFunction(struct tdfx_context *fx, GrCmpFnc_t fnc);
void tdfx_grAlphaTestReferenceValue(struct tdfx_context *fx, GrAlpha_t value);
void tdfx_grAlphaCombine(struct tdfx_context *fx, GrCombineFunction_t function,
                         GrCombineFactor_t factor, GrCombineLocal_t local,
                         GrCombineOther_t other, FxBool invert);
void tdfx_grColorCombine(struct tdfx_context *fx, GrCombineFunction_t function,
                         GrCombineFactor_t factor, GrCombineLocal_t local,
                         GrCombineOther_t other, FxBool invert);
void tdfx_grColorCombineExt(struct tdfx_context *fx, GrCCUColor_t a,
                            GrCombineMode_t a_mode, GrCCUColor_t b,
                            GrCombineMode_t b_mode, GrCCUColor_t c,
                            FxBool c_invert, GrCCUColor_t d, FxBool d_invert,
                            FxU32 shift, FxBool invert);
void tdfx_grAlphaCombineExt(struct tdfx_context *fx, GrACUColor_t a,
                            GrCombineMode_t a_mode, GrACUColor_t b,
                            GrCombineMode_t b_mode, GrACUColor_t c,
                            FxBool c_invert, GrACUColor_t d, FxBool d_invert,
                            FxU32 shift, FxBool invert);
void tdfx_grConstantColorValue(struct tdfx_context *fx, GrColor_t color);
void tdfx_grDepthBufferMode(struct tdfx_context *fx, GrDepthBufferMode_t mode);
void tdfx_grDepthBufferFunction(struct tdfx_context *fx, GrCmpFnc_t fnc);
void tdfx_grDepthMask(struct tdfx_context *fx, FxBool mask);
void tdfx_grDepthBiasLevel(struct tdfx_context *fx, FxI32 level);
void tdfx_grColorMask(struct tdfx_context *fx, FxBool rgb, FxBool a);
void tdfx_grColorMaskExt(struct tdfx_context *fx, FxBool r, FxBool g,
                         FxBool b, FxBool a);
void tdfx_grDitherMode(struct tdfx_context *fx, GrDitherMode_t mode);
void tdfx_grStippleMode(struct tdfx_context *fx, GrStippleMode_t mode);
void tdfx_grStipplePattern(struct tdfx_context *fx, GrStipplePattern_t stipple);
void tdfx_grFogMode(struct tdfx_context *fx, GrFogMode_t mode);
void tdfx_grFogColorValue(struct tdfx_context *fx, GrColor_t color);
void tdfx_grFogTable(struct tdfx_context *fx, const GrFog_t *table);
void tdfx_grClipWindow(struct tdfx_context *fx, FxU32 minx, FxU32 miny,
                       FxU32 maxx, FxU32 maxy);
void tdfx_grCullMode(struct tdfx_context *fx, GrCullMode_t mode);
void tdfx_grStencilFunc(struct tdfx_context *fx, GrCmpFnc_t fnc,
                        GrStencil_t ref, GrStencil_t mask);
void tdfx_grStencilMask(struct tdfx_context *fx, GrStencil_t mask);
void tdfx_grStencilOp(struct tdfx_context *fx, GrStencilOp_t fail,
                      GrStencilOp_t zfail, GrStencilOp_t zpass);
void tdfx_grEnable(struct tdfx_context *fx, GrEnableMode_t mode);
void tdfx_grDisable(struct tdfx_context *fx, GrEnableMode_t mode);
void tdfx_grVertexLayout(struct tdfx_context *fx, FxU32 param, FxI32 offset,
                         FxU32 mode);
void tdfx_grGlideGetVertexLayout(struct tdfx_context *fx,
                                 struct tdfx_vertex_layout *layout);
void tdfx_grGlideSetVertexLayout(struct tdfx_context *fx,
                                 const struct tdfx_vertex_layout *layout);

/* texture units */
void tdfx_grTexCombine(struct tdfx_context *fx, GrChipID_t tmu,
                       GrCombineFunction_t rgb_function,
                       GrCombineFactor_t rgb_factor,
                       GrCombineFunction_t alpha_function,
                       GrCombineFactor_t alpha_factor,
                       FxBool rgb_invert, FxBool alpha_invert);
void tdfx_grTexColorCombineExt(struct tdfx_context *fx, GrChipID_t tmu,
                               GrTCCUColor_t a, GrCombineMode_t a_mode,
                               GrTCCUColor_t b, GrCombineMode_t b_mode,
                               GrTCCUColor_t c, FxBool c_invert,
                               GrTCCUColor_t d, FxBool d_invert,
                               FxU32 shift, FxBool invert);
void tdfx_grTexAlphaCombineExt(struct tdfx_context *fx, GrChipID_t tmu,
                               GrTACUColor_t a, GrCombineMode_t a_mode,
                               GrTACUColor_t b, GrCombineMode_t b_mode,
                               GrTACUColor_t c, FxBool c_invert,
                               GrTACUColor_t d, FxBool d_invert,
                               FxU32 shift, FxBool invert);
void tdfx_grConstantColorValueExt(struct tdfx_context *fx, GrChipID_t tmu,
                                  GrColor_t value);
void tdfx_grTexClampMode(struct tdfx_context *fx, GrChipID_t tmu,
                         GrTextureClampMode_t s_clamp,
                         GrTextureClampMode_t t_clamp);
void tdfx_grTexFilterMode(struct tdfx_context *fx, GrChipID_t tmu,
                          GrTextureFilterMode_t minfilter,
                          GrTextureFilterMode_t magfilter);
void tdfx_grTexMipMapMode(struct tdfx_context *fx, GrChipID_t tmu,
                          GrMipMapMode_t mode, FxBool lodBlend);
void tdfx_grTexLodBiasValue(struct tdfx_context *fx, GrChipID_t tmu,
                            float bias);
void tdfx_grTexSource(struct tdfx_context *fx, GrChipID_t tmu,
                      struct tdfx_bo *bo, int32_t base, FxU32 evenOdd,
                      const GrTexInfo *info);

/* drawing */
void tdfx_grDrawTriangle(struct tdfx_context *fx, const void *a,
                         const void *b, const void *c);
void tdfx_grDrawLine(struct tdfx_context *fx, const void *a, const void *b);
void tdfx_grDrawPoint(struct tdfx_context *fx, const void *a);
void tdfx_grDrawVertexArray(struct tdfx_context *fx, FxU32 mode, FxU32 count,
                            void *pointers);
void tdfx_grDrawVertexArrayContiguous(struct tdfx_context *fx, FxU32 mode,
                                      FxU32 count, void *vertices,
                                      FxU32 stride);
bool tdfx_grBufferClearExt(struct tdfx_context *fx, GrColor_t color,
                           GrAlpha_t alpha, FxU32 depth, GrStencil_t stencil);

/* fog tables */
#define TDFX_FOG_TABLE_ENTRIES	64
void tdfx_guFogGenerateExp(GrFog_t *fogtable, float density);
void tdfx_guFogGenerateExp2(GrFog_t *fogtable, float density);
void tdfx_guFogGenerateLinear(GrFog_t *fogtable, float nearZ, float farZ);

/* texture memory layout */
int tdfx_tex_bytes_per_texel(GrTextureFormat_t format);
uint32_t tdfx_tex_hw_format(GrTextureFormat_t format);
int64_t tdfx_tex_level_offset(int log2size, int aspect);
uint64_t tdfx_tex_level_texels(int log2size, int aspect);

#endif
