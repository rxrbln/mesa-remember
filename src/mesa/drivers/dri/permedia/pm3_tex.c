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
 * \file pm3_tex.c
 * Permedia 3 texture state.
 *
 * Unit 0 samples the levels from slot 0 on with the hardware's level of
 * detail; mipmapped textures are read by both read units (unit 1 shares
 * unit 0's levels as the Windows driver sets them up, tools/pm3-drm-test
 * 15).  Texture coordinates are s/w, t/w in map units (1.0 the map width).
 * The
 * texture environment runs on the composite unit as the 3Dlabs OpenGL
 * driver programs it, TextureApplicationMode passes its result through.
 * 3D textures take both read units, unit 1 indexes the depth by r
 * (tools/pm3-drm-test 24): one level, nearest or linear.
 */

#include <math.h>
#include <string.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/macros.h"
#include "main/samplerobj.h"

#include "drm-uapi/glint_drm.h"
#include "pm2_context.h"
#include "pm2_regs.h"

GLboolean
pm3_tex_format(pm2TexObj *t, mesa_format format)
{
   t->no_alpha = GL_FALSE;
   t->hw_type = 0;
   switch (format) {
   case MESA_FORMAT_A_UNORM8:
      t->hw_format = PM3_TEXFMT_A8;
      t->cpp = 1;
      break;
   case MESA_FORMAT_L_UNORM8:
      t->hw_format = PM3_TEXFMT_L8;
      t->cpp = 1;
      break;
   case MESA_FORMAT_I_UNORM8:
      t->hw_format = PM3_TEXFMT_I8;
      t->cpp = 1;
      break;
   case MESA_FORMAT_LA_UNORM8:
      t->hw_format = PM3_TEXFMT_L8A8;
      t->cpp = 2;
      break;
   case MESA_FORMAT_L4A4_UNORM:
      t->hw_format = PM3_TEXFMT_L4A4;
      t->cpp = 1;
      break;
   case MESA_FORMAT_B2G3R3_UNORM:
      t->hw_format = PM3_TEXFMT_B2G3R3;
      t->no_alpha = GL_TRUE;
      t->cpp = 1;
      break;
   case MESA_FORMAT_B5G5R5A1_UNORM:
      t->hw_format = PM3_TEXFMT_5551;
      t->cpp = 2;
      break;
   case MESA_FORMAT_B4G4R4A4_UNORM:
      t->hw_format = PM3_TEXFMT_4444;
      t->cpp = 2;
      break;
   case MESA_FORMAT_B5G6R5_UNORM:
      t->hw_format = PM3_TEXFMT_565;
      t->no_alpha = GL_TRUE;
      t->cpp = 2;
      break;
   case MESA_FORMAT_B8G8R8X8_UNORM:
      t->hw_format = PM3_TEXFMT_X888;
      t->no_alpha = GL_TRUE;
      t->cpp = 4;
      break;
   case MESA_FORMAT_B8G8R8A8_UNORM:
      t->hw_format = PM3_TEXFMT_8888;
      t->cpp = 4;
      break;
   /* 4:2:2 pairs unpacked as 8888, YUVMode converts them (test 17) */
   case MESA_FORMAT_YCBCR:
   case MESA_FORMAT_YCBCR_REV:
      t->hw_format = PM3_TEXFMT_8888;
      t->hw_type = format == MESA_FORMAT_YCBCR ? 2 : 3;
      t->no_alpha = GL_TRUE;
      t->cpp = 2;
      break;
   default:
      return GL_FALSE;
   }
   t->texel_size = t->cpp == 1 ? 0 : t->cpp == 2 ? 1 : 2;
   return GL_TRUE;
}

static GLuint
pm3_tc(GLuint arg1, GLuint arg2, GLuint i, GLuint op, GLboolean arg2_only)
{
   return PM3_TC_DEFAULT | (arg1 << PM3_TC_ARG1_SHIFT) |
          (arg2 << PM3_TC_ARG2_SHIFT) | (i << PM3_TC_I_SHIFT) |
          (op << PM3_TC_OP_SHIFT) | (arg2_only ? PM3_TC_SELECT_ARG2 : 0);
}

/*
 * GL_COMBINE source and operand of stage unit as composite argument code
 * and inversion, GL_FALSE where the unit has no such input (code 10 reads
 * 0 on stage 0 but 1 on stage 1: no GL_ZERO, GL_ONE)
 */
static GLboolean
pm3_combine_arg(const struct gl_context *ctx, GLuint unit, GLenum src,
                GLenum operand, GLuint *arg, GLboolean *inv)
{
   const GLboolean alpha = operand == GL_SRC_ALPHA || operand == GL_ONE_MINUS_SRC_ALPHA;
   const struct gl_texture_object *tobj;
   GLuint tu;

   *inv = operand == GL_ONE_MINUS_SRC_COLOR || operand == GL_ONE_MINUS_SRC_ALPHA;
   switch (src) {
   case GL_PRIMARY_COLOR:
      *arg = PM3_TC_FRAG_COLOR;
      break;
   case GL_PREVIOUS:
      *arg = unit ? PM3_TC_PREV_COLOR : PM3_TC_FRAG_COLOR;
      break;
   case GL_CONSTANT:
      *arg = PM3_TC_CONST_COLOR;
      break;
   default:
      if (src == GL_TEXTURE)
         tu = unit;
      else if (src == GL_TEXTURE0 || src == GL_TEXTURE1)
         tu = src - GL_TEXTURE0;
      else
         return GL_FALSE;
      tobj = ctx->Texture.Unit[tu]._Current;
      if (!tobj || !tobj->Image[0][tobj->Attrib.BaseLevel])
         return GL_FALSE;
      /* the hardware reads alpha textures with color 1, GL has 0 */
      if (!alpha && tobj->Image[0][tobj->Attrib.BaseLevel]->_BaseFormat == GL_ALPHA)
         *inv = !*inv;
      *arg = tu ? PM3_TC_TEX1_COLOR : PM3_TC_TEX0_COLOR;
      break;
   }
   if (alpha)
      *arg += 1;
   return GL_TRUE;
}

/* Interpolant code of an alpha argument, -1 for none */
static int
pm3_combine_i(GLuint arg)
{
   switch (arg) {
   case PM3_TC_PREV_ALPHA:	return PM3_TC_I_PREV_ALPHA;
   case PM3_TC_FRAG_ALPHA:	return PM3_TC_I_FRAG_ALPHA;
   case PM3_TC_CONST_ALPHA:	return PM3_TC_I_CONST_ALPHA;
   case PM3_TC_TEX0_ALPHA:	return PM3_TC_I_TEX0_ALPHA;
   case PM3_TC_TEX1_ALPHA:	return PM3_TC_I_TEX1_ALPHA;
   default:			return -1;
   }
}

/*
 * One GL_COMBINE function (RGB or alpha) as composite stage mode: the
 * ARB modes but DOT3, MODULATE_ADD_ATI with an alpha term; interpolants
 * are alphas only
 */
static GLboolean
pm3_combine_mode(const struct gl_context *ctx, GLuint unit, GLenum mode,
                 const GLenum16 *src, const GLenum16 *operand, GLuint shift,
                 GLuint *out)
{
   GLuint a[3] = { 0 }, op, i = 0, word;
   GLboolean inv[3] = { GL_FALSE };
   GLuint n, k;
   int ic;

   switch (mode) {
   case GL_REPLACE:		n = 1; break;
   case GL_INTERPOLATE:
   case GL_MODULATE_ADD_ATI:	n = 3; break;
   default:			n = 2; break;
   }
   for (k = 0; k < n; k++)
      if (!pm3_combine_arg(ctx, unit, src[k], operand[k], &a[k], &inv[k]))
         return GL_FALSE;

   switch (mode) {
   case GL_REPLACE:
      op = PM3_TC_OP_ARG;
      a[1] = a[0];
      break;
   case GL_MODULATE:
      op = PM3_TC_OP_MODULATE;
      break;
   case GL_ADD:
      op = PM3_TC_OP_ADD;
      break;
   case GL_ADD_SIGNED:
      op = PM3_TC_OP_ADD_SIGNED;
      break;
   case GL_SUBTRACT:
      op = PM3_TC_OP_SUBTRACT;
      break;
   case GL_INTERPOLATE:
      /* s0 * s2 + s1 * (1 - s2) = Arg1 * (1 - I) + Arg2 * I */
      ic = pm3_combine_i(a[2]);
      if (ic < 0)
         return GL_FALSE;
      op = PM3_TC_OP_LERP;
      i = ic | (inv[2] ? PM3_TC_INV_I >> PM3_TC_I_SHIFT : 0);
      k = a[0]; a[0] = a[1]; a[1] = k;
      k = inv[0]; inv[0] = inv[1]; inv[1] = k;
      break;
   case GL_MODULATE_ADD_ATI:
      /* s0 * s2 + s1 */
      if ((ic = pm3_combine_i(a[2])) >= 0) {
         op = PM3_TC_OP_MODULATE_I_ADD;
         i = ic | (inv[2] ? PM3_TC_INV_I >> PM3_TC_I_SHIFT : 0);
      } else if ((ic = pm3_combine_i(a[1])) >= 0) {
         op = PM3_TC_OP_MODULATE_ADD_I;
         i = ic | (inv[1] ? PM3_TC_INV_I >> PM3_TC_I_SHIFT : 0);
         a[1] = a[2];
         inv[1] = inv[2];
      } else {
         return GL_FALSE;
      }
      break;
   default:
      return GL_FALSE;
   }

   word = (PM3_TC_DEFAULT & ~(3 << PM3_TC_SCALE_SHIFT)) |
          ((shift + 1) << PM3_TC_SCALE_SHIFT) |
          (a[0] << PM3_TC_ARG1_SHIFT) | (inv[0] ? PM3_TC_INV_ARG1 : 0) |
          (a[1] << PM3_TC_ARG2_SHIFT) | (inv[1] ? PM3_TC_INV_ARG2 : 0) |
          (i << PM3_TC_I_SHIFT) | (op << PM3_TC_OP_SHIFT);
   *out = word;
   return GL_TRUE;
}

/*
 * Composite color and alpha modes of the texture environment (GL 1.2
 * table 3.22 with ADD), GL_FALSE where software has to do it
 */
static GLboolean
pm3_tex_env(const struct gl_context *ctx, GLuint unit, const pm2TexObj *t,
            GLuint *color, GLuint *alpha)
{
   const GLenum base = t->base_format;
   const GLboolean no_tex_alpha = base == GL_RGB || base == GL_LUMINANCE;
   /* stage 0: fragment and texture 0, stage 1: previous stage and texture 1 */
   const GLuint pc = unit ? PM3_TC_PREV_COLOR : PM3_TC_FRAG_COLOR;
   const GLuint pa = unit ? PM3_TC_PREV_ALPHA : PM3_TC_FRAG_ALPHA;
   const GLuint tc = unit ? PM3_TC_TEX1_COLOR : PM3_TC_TEX0_COLOR;
   const GLuint ta = unit ? PM3_TC_TEX1_ALPHA : PM3_TC_TEX0_ALPHA;
   const GLuint ti = unit ? PM3_TC_I_TEX1_ALPHA : PM3_TC_I_TEX0_ALPHA;
   const GLuint cf = pm3_tc(pc, tc, 0, PM3_TC_OP_ARG, GL_FALSE);
   const GLuint af = pm3_tc(pa, ta, 0, PM3_TC_OP_ARG, GL_FALSE);
   const GLuint ct = pm3_tc(pc, tc, 0, PM3_TC_OP_ARG, GL_TRUE);
   const GLuint at = pm3_tc(pa, ta, 0, PM3_TC_OP_ARG, GL_TRUE);
   const GLuint cmul = pm3_tc(pc, tc, 0, PM3_TC_OP_MODULATE, GL_FALSE);
   const GLuint amul = pm3_tc(pa, ta, 0, PM3_TC_OP_MODULATE, GL_FALSE);

   switch (ctx->Texture.FixedFuncUnit[unit].EnvMode) {
   case GL_MODULATE:
      *color = base == GL_ALPHA ? cf : cmul;
      *alpha = no_tex_alpha ? af : amul;
      return GL_TRUE;
   case GL_REPLACE:
      *color = base == GL_ALPHA ? cf : ct;
      *alpha = no_tex_alpha ? af : at;
      return GL_TRUE;
   case GL_DECAL:
      /* undefined for the other base formats, those blend like RGBA */
      *color = no_tex_alpha ? ct : pm3_tc(pc, tc, ti, PM3_TC_OP_LERP, GL_FALSE);
      *alpha = af;
      return GL_TRUE;
   case GL_ADD:
      *color = base == GL_ALPHA ? cf : pm3_tc(pc, tc, 0, PM3_TC_OP_ADD, GL_FALSE);
      if (base == GL_INTENSITY)
         *alpha = pm3_tc(pa, ta, 0, PM3_TC_OP_ADD, GL_FALSE);
      else
         *alpha = no_tex_alpha ? af : amul;
      return GL_TRUE;
   case GL_COMBINE: {
      const struct gl_tex_env_combine_state *c = &ctx->Texture.FixedFuncUnit[unit].Combine;

      return pm3_combine_mode(ctx, unit, c->ModeRGB, c->SourceRGB, c->OperandRGB,
                              c->ScaleShiftRGB, color) &&
             pm3_combine_mode(ctx, unit, c->ModeA, c->SourceA, c->OperandA,
                              c->ScaleShiftA, alpha);
   }
   default:
      return GL_FALSE;
   }
}

/*
 * GL_BLEND on TextureApplicationMode with the composite unit off, as the
 * Windows driver does: C = Cf * (1 - Ct) + Cc * Ct
 */
static GLuint
pm3_tex_env_blend(const pm2TexObj *t)
{
   const GLenum base = t->base_format;
   GLuint tam = PM3_TAM_ENABLE;

   if (base == GL_ALPHA)
      tam |= PM3_TAM_OP_A << PM3_TAM_COP_SHIFT;
   else
      tam |= (PM3_TAM_SEL_CC << PM3_TAM_CB_SHIFT) |
             (PM3_TAM_I_CT << PM3_TAM_CI_SHIFT) |
             (PM3_TAM_OP_LERP << PM3_TAM_COP_SHIFT);

   if (base == GL_RGB || base == GL_LUMINANCE)
      tam |= PM3_TAM_OP_A << PM3_TAM_AOP_SHIFT;
   else if (base == GL_INTENSITY)
      tam |= (PM3_TAM_SEL_AC << PM3_TAM_AB_SHIFT) |
             (PM3_TAM_I_AT << PM3_TAM_AI_SHIFT) |
             (PM3_TAM_OP_LERP << PM3_TAM_AOP_SHIFT);
   else
      tam |= PM3_TAM_OP_MODULATE << PM3_TAM_AOP_SHIFT;
   return tam;
}

/* TextureFilterMode of a texture on both units, YCbCr in the B = Y order */
static GLuint
pm3_tfm(const pm2TexObj *t)
{
   return PM3_TFM_ENABLE | (t->hw_format << PM3_TFM_FORMAT0_SHIFT) |
          (t->hw_format << PM3_TFM_FORMAT1_SHIFT) |
          (t->hw_type ? 0 : PM3_TFM_ORDER0 | PM3_TFM_ORDER1);
}

/*
 * TextureIndexMode wrap codes; TextureCoordMode takes clamp to edge as
 * clamp.  For mirrored repeat TextureCoordMode mirrors the coordinate and
 * TextureIndexMode must repeat: a mirror there too shifts linear filtering
 * by a texel (measured with tools/gl-wrap-probe).
 */
static GLuint
pm3_tim_wrap(GLuint wrap)
{
   return wrap == 2 ? 1 : wrap;
}

static GLuint
pm3_tex_wrap(GLenum wrap)
{
   switch (wrap) {
   case GL_REPEAT:		return 1;
   case GL_MIRRORED_REPEAT:	return 2;
   case GL_CLAMP_TO_EDGE:	return 3;
   default:			return 0;
   }
}

/*
 * Border color as a texel of the base format, packed R in the low byte;
 * alpha textures read color 1 like their texels
 */
static GLuint
pm3_border_color(const struct gl_sampler_object *samp, GLenum base)
{
   const GLfloat *b = samp->Attrib.state.border_color.f;
   GLfloat c[4] = { b[0], b[1], b[2], b[3] };
   GLubyte u[4];
   GLuint i;

   switch (base) {
   case GL_ALPHA:
      c[0] = c[1] = c[2] = 1.0f;
      break;
   case GL_LUMINANCE:
      c[1] = c[2] = c[0];
      c[3] = 1.0f;
      break;
   case GL_LUMINANCE_ALPHA:
      c[1] = c[2] = c[0];
      break;
   case GL_INTENSITY:
      c[1] = c[2] = c[3] = c[0];
      break;
   case GL_RGB:
      c[3] = 1.0f;
      break;
   }
   for (i = 0; i < 4; i++)
      UNCLAMPED_FLOAT_TO_UBYTE(u[i], c[i]);
   return ((GLuint) u[3] << 24) | ((GLuint) u[2] << 16) | ((GLuint) u[1] << 8) | u[0];
}

/* Whole period of a wrap mode in map units, 0 for the clamps */
static GLfloat
pm3_wrap_period(GLenum wrap)
{
   return wrap == GL_REPEAT ? 1.0f : wrap == GL_MIRRORED_REPEAT ? 2.0f : 0.0f;
}

/* TextureIndexMode minification filter: the GL filters in enum order */
static GLuint
pm3_tex_min_filter(GLenum f)
{
   switch (f) {
   case GL_LINEAR:			return 1;
   case GL_NEAREST_MIPMAP_NEAREST:	return 2;
   case GL_NEAREST_MIPMAP_LINEAR:	return 3;
   case GL_LINEAR_MIPMAP_NEAREST:	return 4;
   case GL_LINEAR_MIPMAP_LINEAR:	return 5;
   default:				return 0;
   }
}

/*
 * 3D texture: the slices interpolate as the levels of a mipmap filter,
 * min filter 2 nearest, 5 linear, without level of detail (Windows
 * driver).  Unit 1 indexes the depth by r with its S wrap.
 */
static GLboolean
pm3_update_tex3d(pm2ContextPtr pm2, pm2TexObj *t,
                 const struct gl_sampler_object *samp, GLuint sw, GLuint tw,
                 GLuint min, GLboolean mag_linear, GLuint color, GLuint alpha)
{
   const struct pm2_tex_level *l = &t->level[0];
   GLuint rw = pm3_tex_wrap(samp->Attrib.WrapR), tim;

   /* the extra slice behind clamp (0) would not match the GL border */
   if (rw == 0)
      rw = 3;
   if (sw == 0)
      sw = 3;
   if (tw == 0)
      tw = 3;
   /* mipmaps and a filter changing with the level of detail */
   if (min > 1 || min != mag_linear)
      return GL_FALSE;
   /* the border color, which the clamps here do not sample */
   for (GLuint i = 0; i < 3; i++) {
      const GLenum w = i == 0 ? samp->Attrib.WrapS : i == 1 ? samp->Attrib.WrapT :
                       samp->Attrib.WrapR;

      if (w == GL_CLAMP_TO_BORDER || (w == GL_CLAMP && mag_linear))
         return GL_FALSE;
   }

   pm2->tex_3d = GL_TRUE;
   pm2->tex_mipmap = GL_FALSE;
   pm2->tex_lod = GL_FALSE;
   pm2->tex_want_level = 0;
   pm2->tex_want_bilinear = mag_linear;
   pm2->hw.texture_lod_bias = 0;
   pm2->hw.texture_lod_range = 0;
   pm2->tex_enabled = GL_TRUE;
   pm2->tex_period_s = pm3_wrap_period(samp->Attrib.WrapS);
   pm2->tex_period_t = pm3_wrap_period(samp->Attrib.WrapT);
   pm2->tex_period_r = pm3_wrap_period(samp->Attrib.WrapR);
   pm2->tex_scale_s = pm2->tex_scale_t = 1.0f;

   pm2->hw.texture_address_mode = PM3_TCM_ENABLE |
      ((sw == 3 ? 0 : sw) << PM3_TCM_SWRAP_SHIFT) |
      ((tw == 3 ? 0 : tw) << PM3_TCM_TWRAP_SHIFT) | PM3_TCM_DEFAULT5 |
      (l->width_log2 << PM3_TCM_WIDTH_SHIFT) |
      (l->height_log2 << PM3_TCM_HEIGHT_SHIFT) | PM3_TCM_2D |
      ((rw == 3 ? 0 : rw) << PM3_TCM_UNIT1_SWRAP_SHIFT) |
      ((tw == 3 ? 0 : tw) << PM3_TCM_UNIT1_TWRAP_SHIFT);
   tim = PM3_TIM_ENABLE | (pm3_tim_wrap(tw) << PM3_TIM_TWRAP_SHIFT) | PM3_TIM_2D |
         (mag_linear ? PM3_TIM_MAG_LINEAR | (5 << PM3_TIM_MIN_SHIFT) :
                       2 << PM3_TIM_MIN_SHIFT) | PM3_TIM_3D | PM3_TIM_DEFAULT21;
   pm2->hw.texture_index_mode = tim | (pm3_tim_wrap(sw) << PM3_TIM_SWRAP_SHIFT) |
      (l->width_log2 << PM3_TIM_WIDTH_SHIFT) |
      (l->height_log2 << PM3_TIM_HEIGHT_SHIFT);
   pm2->hw.texture_index_mode1 = tim | (rw << PM3_TIM_SWRAP_SHIFT) |
      (t->depth_log2 << PM3_TIM_WIDTH_SHIFT) |
      (l->height_log2 << PM3_TIM_HEIGHT_SHIFT);
   pm2->hw.texture_data_format = pm3_tfm(t);
   pm2->hw.texture_color_mode = color;
   pm2->hw.texture_alpha_mode = alpha;
   return GL_TRUE;
}

/*
 * Derive the unit 0 state of the bound texture, uploaded before.  Returns
 * GL_FALSE where texturing needs software rasterization.
 */
GLboolean
pm3UpdateTexture(pm2ContextPtr pm2, pm2TexObj *t)
{
   struct gl_context *ctx = &pm2->glCtx;
   const struct gl_sampler_object *samp = _mesa_get_samplerobj(ctx, 0);
   const GLboolean is2d = t->base.Target != GL_TEXTURE_1D;
   GLuint color, alpha, sw, tw, min;
   GLboolean mag_linear, lod;
   GLint bias;

   pm2->hw.texture_app_mode = 0;
   color = alpha = 0;
   if (ctx->Texture.FixedFuncUnit[0].EnvMode == GL_BLEND) {
      const GLfloat *c = ctx->Texture.FixedFuncUnit[0].EnvColor;
      GLubyte b[4];

      pm2->hw.texture_app_mode = pm3_tex_env_blend(t);
      CLAMPED_FLOAT_TO_UBYTE(b[0], c[0]);
      CLAMPED_FLOAT_TO_UBYTE(b[1], c[1]);
      CLAMPED_FLOAT_TO_UBYTE(b[2], c[2]);
      CLAMPED_FLOAT_TO_UBYTE(b[3], c[3]);
      pm2->hw.texture_env_color = ((GLuint) b[3] << 24) | ((GLuint) b[2] << 16) |
                                  ((GLuint) b[1] << 8) | b[0];
   } else if (!pm3_tex_env(ctx, 0, t, &color, &alpha)) {
      FALLBACK(pm2, PM2_FALLBACK_TEXENV, GL_TRUE);
      return GL_TRUE;
   }

   sw = pm3_tex_wrap(samp->Attrib.WrapS);
   tw = pm3_tex_wrap(samp->Attrib.WrapT);
   /* unit 1 reading the same map has the same border */
   pm2->hw.texture_border[0] = pm2->hw.texture_border[1] =
      pm3_border_color(samp, t->base_format);

   min = pm3_tex_min_filter(samp->Attrib.MinFilter);
   if (min >= 2 && (t->is3d ? t->chain_levels : t->num_levels) == 1)
      min = (min - 2) >> 1;	/* the level's nearest or linear filter */
   mag_linear = samp->Attrib.MagFilter == GL_LINEAR;
   if (t->is3d)
      return pm3_update_tex3d(pm2, t, samp, sw, tw, min, mag_linear, color, alpha);
   lod = min >= 2 || (min & 1) != mag_linear;
   /* the hardware truncates the LOD, the nearest level rounds (GL 1.2 3.8.8) */
   bias = (GLint) roundf(CLAMP(samp->Attrib.LodBias + ctx->Texture.Unit[0].LodBias +
                               (min == 2 || min == 4 ? 0.5f : 0.0f),
                               -16.0f, 15.0f) * 256.0f);
   pm2->tex_mipmap = min >= 2;
   pm2->tex_lod = GL_FALSE;
   pm2->tex_want_level = 0;
   pm2->tex_want_bilinear = mag_linear;
   pm2->hw.texture_lod_bias = (GLuint) bias;
   pm2->hw.texture_lod_range =
      ((GLuint) (CLAMP(samp->Attrib.MinLod, 0.0f, 15.0f) * 256.0f) & 0xfff) |
      (((GLuint) (CLAMP(samp->Attrib.MaxLod, 0.0f, 15.0f) * 256.0f) & 0xfff) << 12);

   pm2->tex_enabled = GL_TRUE;
   pm2->tex_period_s = pm3_wrap_period(samp->Attrib.WrapS);
   pm2->tex_period_t = pm3_wrap_period(samp->Attrib.WrapT);
   pm2->tex_scale_s = pm2->tex_scale_t = 1.0f;

   /* unit 1 reads the same map: its wraps follow (Windows driver) */
   pm2->hw.texture_address_mode = PM3_TCM_ENABLE |
      ((sw == 3 ? 0 : sw) << PM3_TCM_SWRAP_SHIFT) |
      ((tw == 3 ? 0 : tw) << PM3_TCM_TWRAP_SHIFT) | PM3_TCM_DEFAULT5 |
      (lod ? PM3_TCM_LOD : 0) |
      (t->level[0].width_log2 << PM3_TCM_WIDTH_SHIFT) |
      (t->level[0].height_log2 << PM3_TCM_HEIGHT_SHIFT) |
      (is2d ? PM3_TCM_2D : 0) |
      ((sw == 3 ? 0 : sw) << PM3_TCM_UNIT1_SWRAP_SHIFT) |
      ((tw == 3 ? 0 : tw) << PM3_TCM_UNIT1_TWRAP_SHIFT);
   pm2->hw.texture_index_mode = PM3_TIM_ENABLE |
      (t->level[0].width_log2 << PM3_TIM_WIDTH_SHIFT) |
      (t->level[0].height_log2 << PM3_TIM_HEIGHT_SHIFT) |
      (pm3_tim_wrap(sw) << PM3_TIM_SWRAP_SHIFT) |
      (pm3_tim_wrap(tw) << PM3_TIM_TWRAP_SHIFT) |
      (is2d ? PM3_TIM_2D : 0) | (mag_linear ? PM3_TIM_MAG_LINEAR : 0) |
      (min << PM3_TIM_MIN_SHIFT) | (lod ? PM3_TIM_LOD : 0) | PM3_TIM_DEFAULT21;
   pm2->hw.texture_data_format = pm3_tfm(t);
   pm2->hw.texture_color_mode = color;
   pm2->hw.texture_alpha_mode = alpha;
   return GL_TRUE;
}

/* Texture unit 1 of a two texture setup (Windows driver dual texture sequence) */
static GLboolean
pm3_update_unit1(pm2ContextPtr pm2, pm2TexObj *t)
{
   struct gl_context *ctx = &pm2->glCtx;
   const struct gl_sampler_object *samp = _mesa_get_samplerobj(ctx, 1);
   GLuint min = pm3_tex_min_filter(samp->Attrib.MinFilter);
   const GLuint sw = pm3_tex_wrap(samp->Attrib.WrapS);
   const GLuint tw = pm3_tex_wrap(samp->Attrib.WrapT);
   GLuint color, alpha;

   if (ctx->Texture.FixedFuncUnit[1].EnvMode == GL_BLEND ||
       !pm3_tex_env(ctx, 1, t, &color, &alpha)) {
      FALLBACK(pm2, PM2_FALLBACK_TEXENV, GL_TRUE);
      return GL_TRUE;
   }

   pm2->tex1 = t;
   pm2->tex1_enabled = GL_TRUE;
   pm2->hw.texture_border[1] = pm3_border_color(samp, t->base_format);
   pm2->tex1_levels = MIN2(t->num_levels, 16 - PM3_TEX1_SLOT);
   if (min >= 2 && pm2->tex1_levels == 1)
      min = (min - 2) >> 1;
   if (min == 3 || min == 5)
      min--;			/* trilinear needs both read units */
   pm2->tex_mipmap1 = min >= 2;
   pm2->tex1_period_s = pm3_wrap_period(samp->Attrib.WrapS);
   pm2->tex1_period_t = pm3_wrap_period(samp->Attrib.WrapT);
   pm2->tex1_level0_w = 1u << t->level[0].width_log2;
   pm2->tex1_level0_h = 1u << t->level[0].height_log2;
   pm2->tex1_lod_bias = samp->Attrib.LodBias + ctx->Texture.Unit[1].LodBias;

   pm2->hw.texture_index_mode1 = PM3_TIM_ENABLE |
      (t->level[0].width_log2 << PM3_TIM_WIDTH_SHIFT) |
      (t->level[0].height_log2 << PM3_TIM_HEIGHT_SHIFT) |
      (pm3_tim_wrap(sw) << PM3_TIM_SWRAP_SHIFT) |
      (pm3_tim_wrap(tw) << PM3_TIM_TWRAP_SHIFT) |
      (t->base.Target != GL_TEXTURE_1D ? PM3_TIM_2D : 0) |
      (samp->Attrib.MagFilter == GL_LINEAR ? PM3_TIM_MAG_LINEAR : 0) |
      (min << PM3_TIM_MIN_SHIFT) | (min >= 2 ? PM3_TIM_LOD : 0) |
      PM3_TIM_DEFAULT21;
   pm2->hw.texture_color_mode1 = color;
   pm2->hw.texture_alpha_mode1 = alpha;
   pm2->hw.texture_data_format = (pm2->hw.texture_data_format &
                                  ~(0xf << PM3_TFM_FORMAT1_SHIFT)) |
                                 (t->hw_format << PM3_TFM_FORMAT1_SHIFT);
   pm2->hw.texture_address_mode = (pm2->hw.texture_address_mode &
                                   ~((3 << PM3_TCM_UNIT1_SWRAP_SHIFT) |
                                     (3 << PM3_TCM_UNIT1_TWRAP_SHIFT))) |
                                  ((sw == 3 ? 0 : sw) << PM3_TCM_UNIT1_SWRAP_SHIFT) |
                                  ((tw == 3 ? 0 : tw) << PM3_TCM_UNIT1_TWRAP_SHIFT);
   return GL_TRUE;
}

/*
 * The textures of GL units 0 and 1 on the two hardware units.  With both
 * the hardware takes one level of detail per triangle and unit (LOD,
 * LOD1, as the Windows driver does), trilinear filters sample the nearest
 * level.  Unit 1 alone is rasterized by swrast.
 */
GLboolean
pm3UpdateTextures(pm2ContextPtr pm2)
{
   struct gl_context *ctx = &pm2->glCtx;
   const GLbitfield units = ctx->Texture._EnabledCoordUnits;
   const struct pm2_bo *old0 = pm2->tex ? pm2->tex->bo : NULL;
   const struct pm2_bo *old1 = pm2->tex1_enabled && pm2->tex1 ? pm2->tex1->bo : NULL;
   const GLboolean was1 = pm2->tex1_enabled;
   pm2TexObj *t0, *t1;
   GLuint i;

   for (i = 0; i < 2; i++) {
      const GLfloat *c = ctx->Texture.FixedFuncUnit[i].EnvColor;
      GLubyte b[4];

      CLAMPED_FLOAT_TO_UBYTE(b[0], c[0]);
      CLAMPED_FLOAT_TO_UBYTE(b[1], c[1]);
      CLAMPED_FLOAT_TO_UBYTE(b[2], c[2]);
      CLAMPED_FLOAT_TO_UBYTE(b[3], c[3]);
      pm2->hw.texture_factor[i] = ((GLuint) b[3] << 24) | ((GLuint) b[2] << 16) |
                                  ((GLuint) b[1] << 8) | b[0];
   }
   pm2->tex1_enabled = GL_FALSE;
   pm2->tex_3d = GL_FALSE;
   pm2->tex_period_r = 0.0f;
   pm2->tex_lod_tri = GL_FALSE;
   pm2->tex1_period_s = pm2->tex1_period_t = 0.0f;
   pm2->hw.texture_index_mode1 = 0;
   pm2->hw.texture_color_mode1 = 0;
   pm2->hw.texture_alpha_mode1 = 0;

   if (!(units & 1)) {
      pm2->tex = NULL;
      if (was1)
         pm2->dirty |= PM2_UPLOAD_TEX;
      return !(units & 2);
   }

   t0 = pm2_texture(ctx->Texture.Unit[0]._Current);
   pm2->tex = t0;
   if (!pm2_tex_validate(pm2, t0) || !pm3UpdateTexture(pm2, t0))
      return GL_FALSE;

   if (units & 2) {
      t1 = pm2_texture(ctx->Texture.Unit[1]._Current);
      if (pm2->hw.texture_app_mode || pm2->tex_3d || !pm2_tex_validate(pm2, t1))
         return GL_FALSE;
      /* one YUVMode for both units */
      if (t0->hw_type || t1->hw_type)
         return GL_FALSE;
      if (!pm3_update_unit1(pm2, t1))
         return GL_FALSE;
      if (pm2->tex1_enabled) {
         GLuint min0 = (pm2->hw.texture_index_mode >> PM3_TIM_MIN_SHIFT) & 7;

         if (min0 == 3 || min0 == 5)
            min0--;
         pm2->hw.texture_index_mode = (pm2->hw.texture_index_mode &
                                       ~(7 << PM3_TIM_MIN_SHIFT)) |
                                      (min0 << PM3_TIM_MIN_SHIFT);
         pm2->hw.texture_address_mode &= ~PM3_TCM_LOD;
         pm2->tex_lod_tri = pm2->tex_mipmap || pm2->tex_mipmap1;
      }
   }

   if (t0->bo != old0 || was1 != pm2->tex1_enabled ||
       (pm2->tex1_enabled && pm2->tex1->bo != old1) || pm2->tex_level < 0)
      pm2->dirty |= PM2_UPLOAD_TEX;
   return GL_TRUE;
}

/*
 * Unit 1: GL unit 1's texture, or the second read unit serving alternate
 * levels of mipmapped textures
 */
static GLboolean
pm3_emit_unit1(pm2ContextPtr pm2, GLboolean on)
{
   struct drm_glint_pkt_pm3_texture *pkt;
   GLuint i;

   pkt = (struct drm_glint_pkt_pm3_texture *)
         pm2_cmdbuf_packet(&pm2->cmdbuf, GLINT_PKT_PM3_TEXTURE, sizeof(*pkt) / 4);
   if (!pkt)
      return GL_FALSE;
   memset(pkt, 0, sizeof(*pkt));
   pkt->unit = 1;
   pkt->bo = GLINT_NO_BO;
   if (on && pm2->tex1_enabled && pm2->tex1 && pm2->tex1->bo) {
      pm2TexObj *t1 = pm2->tex1;
      const int b1 = pm2_cmdbuf_add_bo(&pm2->cmdbuf, t1->bo, GLINT_SUBMIT_BO_READ);

      if (b1 >= 0) {
         pkt->bo = b1;
         pkt->read_mode = PM3_TRM_ENABLE |
                          (t1->level[0].width_log2 << PM3_TRM_WIDTH_SHIFT) |
                          (t1->level[0].height_log2 << PM3_TRM_HEIGHT_SHIFT) |
                          (t1->texel_size << PM3_TRM_TEXELSIZE_SHIFT) |
                          (PM3_TEX1_SLOT << PM3_TRM_BASELEVEL_SHIFT) |
                          ((PM3_TEX1_SLOT + pm2->tex1_levels - 1) << PM3_TRM_MAXLEVEL_SHIFT);
         for (i = 0; i < pm2->tex1_levels; i++) {
            pkt->offset[PM3_TEX1_SLOT + i] = t1->level[i].offset;
            pkt->map_width[PM3_TEX1_SLOT + i] = t1->level[i].pitch | PM3_TMW_PATCH2;
         }
      }
   } else if (on && pm2->tex_mipmap) {
      pkt->flags = GLINT_PM3_TEXTURE_SHARE;
   }
   return GL_TRUE;
}

/*
 * PM3_TEXTURE packet of the bound texture, then the unit registers that
 * the kernel checks against it
 */
void
pm3EmitTexture(pm2ContextPtr pm2)
{
   struct drm_glint_pkt_pm3_texture *pkt;
   const struct pm2_hw_state *hw = &pm2->hw;
   pm2TexObj *t = pm2->tex;
   GLboolean on = pm2->tex_enabled && t && t->bo;
   uint32_t *p;
   GLuint i;
   int bi = -1;

   /* a 3D texture takes over unit 1, released before */
   if (on && t->is3d) {
      pkt = (struct drm_glint_pkt_pm3_texture *)
            pm2_cmdbuf_packet(&pm2->cmdbuf, GLINT_PKT_PM3_TEXTURE, sizeof(*pkt) / 4);
      if (!pkt)
         return;
      memset(pkt, 0, sizeof(*pkt));
      pkt->unit = 1;
      pkt->bo = GLINT_NO_BO;
   }

   pkt = (struct drm_glint_pkt_pm3_texture *)
         pm2_cmdbuf_packet(&pm2->cmdbuf, GLINT_PKT_PM3_TEXTURE, sizeof(*pkt) / 4);
   if (!pkt)
      return;
   memset(pkt, 0, sizeof(*pkt));
   if (on)
      bi = pm2_cmdbuf_add_bo(&pm2->cmdbuf, t->bo, GLINT_SUBMIT_BO_READ);
   on = bi >= 0;
   pkt->bo = on ? (uint32_t) bi : GLINT_NO_BO;
   if (on) {
      pkt->read_mode = PM3_TRM_ENABLE |
                       (t->level[0].width_log2 << PM3_TRM_WIDTH_SHIFT) |
                       (t->level[0].height_log2 << PM3_TRM_HEIGHT_SHIFT) |
                       (t->texel_size << PM3_TRM_TEXELSIZE_SHIFT) |
                       ((t->num_levels - 1) << PM3_TRM_MAXLEVEL_SHIFT) |
                       (t->hw_type << PM3_TRM_TYPE_SHIFT);
      for (i = 0; i < t->num_levels; i++) {
         pkt->offset[i] = t->level[i].offset;
         pkt->map_width[i] = t->level[i].pitch |
                             (t->is3d ? 0 : PM3_TMW_PATCH2);
      }
      if (t->is3d)
         pkt->flags = GLINT_PM3_TEXTURE_3D |
                      GLINT_PM3_TEXTURE_DEPTH(t->depth_log2);
   }
   pm2->tex_level = on ? 0 : -1;
   pm2->tex_bilinear = pm2->tex_want_bilinear;

   if (!(on && t->is3d) && !pm3_emit_unit1(pm2, on))
      return;

   p = pm2_cmdbuf_regs_begin(&pm2->cmdbuf, 2 * 20);
   if (!p)
      return;
   p = pm2_out(p, PM3_TEXTURECOORDMODE, on ? hw->texture_address_mode : 0);
   p = pm2_out(p, PM3_TEXTUREINDEXMODE0, on ? hw->texture_index_mode : 0);
   p = pm2_out(p, PM3_TEXTUREINDEXMODE1, on ? hw->texture_index_mode1 : 0);
   p = pm2_out(p, PM3_TEXTUREFILTERMODE, on ? hw->texture_data_format : 0);
   p = pm2_out(p, PM3_YUVMODE, on && t->hw_type ? 1 : 0);
   p = pm2_out(p, PM3_TEXTURELODBIASS, hw->texture_lod_bias);
   p = pm2_out(p, PM3_TEXTURELODBIAST, hw->texture_lod_bias);
   p = pm2_out(p, PM3_LODRANGE0, hw->texture_lod_range);
   p = pm2_out(p, PM3_LODRANGE1, hw->texture_lod_range);
   p = pm2_out(p, PM3_TEXTUREENVCOLOR, hw->texture_env_color);
   p = pm2_out(p, PM3_TEXTURECOMPOSITEFACTOR0, hw->texture_factor[0]);
   p = pm2_out(p, PM3_TEXTURECOMPOSITEFACTOR1, hw->texture_factor[1]);
   p = pm2_out(p, PM3_TEXTUREBORDERCOLOR0, hw->texture_border[0]);
   p = pm2_out(p, PM3_TEXTUREBORDERCOLOR1, hw->texture_border[1]);
   p = pm2_out(p, PM3_TEXTURECOMPOSITEMODE, on && !hw->texture_app_mode ? 1 : 0);
   p = pm2_out(p, PM3_TEXTURECOMPOSITECOLORMODE0, hw->texture_color_mode);
   p = pm2_out(p, PM3_TEXTURECOMPOSITEALPHAMODE0, hw->texture_alpha_mode);
   p = pm2_out(p, PM3_TEXTURECOMPOSITECOLORMODE1, pm2->tex1_enabled ?
               hw->texture_color_mode1 :
               pm3_tc(PM3_TC_PREV_COLOR, 0, 0, PM3_TC_OP_ARG, GL_FALSE));
   p = pm2_out(p, PM3_TEXTURECOMPOSITEALPHAMODE1, pm2->tex1_enabled ?
               hw->texture_alpha_mode1 :
               pm3_tc(PM3_TC_PREV_ALPHA, 0, 0, PM3_TC_OP_ARG, GL_FALSE));
   p = pm2_out(p, PM3_TEXTUREAPPLICATIONMODE, !on ? 0 :
               hw->texture_app_mode ? hw->texture_app_mode : PM3_TAM_COMPOSITE);
   pm2_cmdbuf_regs_end(&pm2->cmdbuf, p);
   pm2->slot_gen++;
}
