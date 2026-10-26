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
 * Unit 0 samples one level, chosen per primitive from its level of detail
 * on the CPU as on the Permedia 2 (the hardware's level selection did not
 * pick the expected levels, tools/pm3-drm-test 15); texture coordinates
 * are s/w, t/w in map units (1.0 the map width).  The
 * texture environment runs on the composite unit as the 3Dlabs OpenGL
 * driver programs it, TextureApplicationMode passes its result through.
 * Unit 1 stays disabled: the caches of the two units are not combined.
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
 * Composite color and alpha modes of the texture environment (GL 1.2
 * table 3.22 with ADD), GL_FALSE where software has to do it
 */
static GLboolean
pm3_tex_env(const struct gl_context *ctx, const pm2TexObj *t, GLuint *color,
            GLuint *alpha)
{
   const GLenum base = t->base_format;
   const GLboolean no_tex_alpha = base == GL_RGB || base == GL_LUMINANCE;
   const GLuint cf = pm3_tc(PM3_TC_FRAG_COLOR, PM3_TC_TEX0_COLOR, 0, PM3_TC_OP_ARG, GL_FALSE);
   const GLuint af = pm3_tc(PM3_TC_FRAG_ALPHA, PM3_TC_TEX0_ALPHA, 0, PM3_TC_OP_ARG, GL_FALSE);
   const GLuint ct = pm3_tc(PM3_TC_FRAG_COLOR, PM3_TC_TEX0_COLOR, 0, PM3_TC_OP_ARG, GL_TRUE);
   const GLuint at = pm3_tc(PM3_TC_FRAG_ALPHA, PM3_TC_TEX0_ALPHA, 0, PM3_TC_OP_ARG, GL_TRUE);
   const GLuint cmul = pm3_tc(PM3_TC_FRAG_COLOR, PM3_TC_TEX0_COLOR, 0, PM3_TC_OP_MODULATE, GL_FALSE);
   const GLuint amul = pm3_tc(PM3_TC_FRAG_ALPHA, PM3_TC_TEX0_ALPHA, 0, PM3_TC_OP_MODULATE, GL_FALSE);

   switch (ctx->Texture.FixedFuncUnit[0].EnvMode) {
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
      *color = no_tex_alpha ? ct :
               pm3_tc(PM3_TC_FRAG_COLOR, PM3_TC_TEX0_COLOR, PM3_TC_I_TEX0_ALPHA,
                      PM3_TC_OP_LERP, GL_FALSE);
      *alpha = af;
      return GL_TRUE;
   case GL_ADD:
      *color = base == GL_ALPHA ? cf :
               pm3_tc(PM3_TC_FRAG_COLOR, PM3_TC_TEX0_COLOR, 0, PM3_TC_OP_ADD, GL_FALSE);
      if (base == GL_INTENSITY)
         *alpha = pm3_tc(PM3_TC_FRAG_ALPHA, PM3_TC_TEX0_ALPHA, 0, PM3_TC_OP_ADD, GL_FALSE);
      else
         *alpha = no_tex_alpha ? af : amul;
      return GL_TRUE;
   default:
      return GL_FALSE;
   }
}

/* TextureIndexMode wrap codes; TextureCoordMode takes clamp to edge as clamp */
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
 * Derive the unit 0 state of the bound texture, uploaded before.  Returns
 * GL_FALSE where texturing needs software rasterization.
 */
GLboolean
pm3UpdateTexture(pm2ContextPtr pm2, pm2TexObj *t)
{
   struct gl_context *ctx = &pm2->glCtx;
   const struct gl_sampler_object *samp = _mesa_get_samplerobj(ctx, 0);
   const GLboolean is2d = t->base.Target != GL_TEXTURE_1D;
   GLuint color, alpha, sw, tw;

   if (!pm3_tex_env(ctx, t, &color, &alpha)) {
      FALLBACK(pm2, PM2_FALLBACK_TEXENV, GL_TRUE);
      return GL_TRUE;
   }

   sw = pm3_tex_wrap(samp->Attrib.WrapS);
   tw = pm3_tex_wrap(samp->Attrib.WrapT);

   pm2->tex_min_linear = samp->Attrib.MinFilter == GL_LINEAR ||
                         samp->Attrib.MinFilter == GL_LINEAR_MIPMAP_NEAREST ||
                         samp->Attrib.MinFilter == GL_LINEAR_MIPMAP_LINEAR;
   pm2->tex_mag_linear = samp->Attrib.MagFilter == GL_LINEAR;
   pm2->tex_mipmap = pm3_tex_min_filter(samp->Attrib.MinFilter) >= 2 &&
                     t->num_levels > 1;
   pm2->tex_min_lod = samp->Attrib.MinLod;
   pm2->tex_max_lod = samp->Attrib.MaxLod;
   pm2->tex_lod_bias = samp->Attrib.LodBias + ctx->Texture.Unit[0].LodBias;
   pm2->tex_lod = pm2->tex_mipmap || pm2->tex_min_linear != pm2->tex_mag_linear;
   /* one level per primitive approximates the blend of two (GL 1.2 3.8.8) */
   if (pm2->tex_mipmap &&
       (samp->Attrib.MinFilter == GL_LINEAR_MIPMAP_LINEAR ||
        samp->Attrib.MinFilter == GL_NEAREST_MIPMAP_LINEAR) &&
       (samp->Attrib.MinLod != floorf(samp->Attrib.MinLod) ||
        samp->Attrib.MaxLod != floorf(samp->Attrib.MaxLod)))
      FALLBACK(pm2, PM2_FALLBACK_TEXLOD, GL_TRUE);
   pm2->tex_level0_w = 1u << t->level[0].width_log2;
   pm2->tex_level0_h = 1u << t->level[0].height_log2;
   if (!pm2->tex_lod) {
      pm2->tex_want_level = 0;
      pm2->tex_want_bilinear = pm2->tex_mag_linear;
   } else if (pm2->tex_want_level >= (GLint) t->num_levels) {
      pm2->tex_want_level = 0;
   }

   pm2->tex_enabled = GL_TRUE;
   pm2->tex_repeat_s = samp->Attrib.WrapS == GL_REPEAT;
   pm2->tex_repeat_t = samp->Attrib.WrapT == GL_REPEAT;
   pm2->tex_scale_s = pm2->tex_scale_t = 1.0f;

   /* the level sizes and filter follow at emission */
   pm2->hw.texture_address_mode = PM3_TCM_ENABLE |
      ((sw == 3 ? 0 : sw) << PM3_TCM_SWRAP_SHIFT) |
      ((tw == 3 ? 0 : tw) << PM3_TCM_TWRAP_SHIFT) | PM3_TCM_DEFAULT5 |
      (is2d ? PM3_TCM_2D : 0) | PM3_TCM_UNIT1_REPEAT;
   pm2->hw.texture_index_mode = PM3_TIM_ENABLE |
      (sw << PM3_TIM_SWRAP_SHIFT) | (tw << PM3_TIM_TWRAP_SHIFT) |
      (is2d ? PM3_TIM_2D : 0) | PM3_TIM_DEFAULT21;
   pm2->hw.texture_data_format = PM3_TFM_ENABLE |
      (t->hw_format << PM3_TFM_FORMAT0_SHIFT) | PM3_TFM_ORDER0 |
      (t->hw_format << PM3_TFM_FORMAT1_SHIFT) | PM3_TFM_ORDER1;
   pm2->hw.texture_color_mode = color;
   pm2->hw.texture_alpha_mode = alpha;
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
   const struct pm2_tex_level *l = on ? &t->level[pm2->tex_want_level] : NULL;
   const GLuint size = on ? (l->height_log2 << 4) | l->width_log2 : 0;
   const GLuint filter = on && pm2->tex_want_bilinear ?
                         PM3_TIM_MAG_LINEAR | (1 << PM3_TIM_MIN_SHIFT) : 0;
   uint32_t *p;
   int bi = -1;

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
                       (l->width_log2 << PM3_TRM_WIDTH_SHIFT) |
                       (l->height_log2 << PM3_TRM_HEIGHT_SHIFT) |
                       (t->texel_size << PM3_TRM_TEXELSIZE_SHIFT);
      pkt->offset[0] = l->offset;
      pkt->map_width[0] = l->pitch;
   }
   pm2->tex_level = on ? pm2->tex_want_level : -1;
   pm2->tex_bilinear = pm2->tex_want_bilinear;

   p = pm2_cmdbuf_regs_begin(&pm2->cmdbuf, 2 * 10);
   if (!p)
      return;
   p = pm2_out(p, PM3_TEXTURECOORDMODE, on ? hw->texture_address_mode |
                                            size << PM3_TCM_WIDTH_SHIFT : 0);
   p = pm2_out(p, PM3_TEXTUREINDEXMODE0, on ? hw->texture_index_mode | filter |
                                            size << PM3_TIM_WIDTH_SHIFT : 0);
   p = pm2_out(p, PM3_TEXTUREINDEXMODE1, 0);
   p = pm2_out(p, PM3_TEXTUREFILTERMODE, on ? hw->texture_data_format : 0);
   p = pm2_out(p, PM3_TEXTURECOMPOSITEMODE, on ? 1 : 0);
   p = pm2_out(p, PM3_TEXTURECOMPOSITECOLORMODE0, hw->texture_color_mode);
   p = pm2_out(p, PM3_TEXTURECOMPOSITEALPHAMODE0, hw->texture_alpha_mode);
   p = pm2_out(p, PM3_TEXTURECOMPOSITECOLORMODE1,
               pm3_tc(PM3_TC_PREV_COLOR, 0, 0, PM3_TC_OP_ARG, GL_FALSE));
   p = pm2_out(p, PM3_TEXTURECOMPOSITEALPHAMODE1,
               pm3_tc(PM3_TC_PREV_ALPHA, 0, 0, PM3_TC_OP_ARG, GL_FALSE));
   p = pm2_out(p, PM3_TEXTUREAPPLICATIONMODE, on ? PM3_TAM_COMPOSITE : 0);
   pm2_cmdbuf_regs_end(&pm2->cmdbuf, p);
   pm2->slot_gen++;
}
