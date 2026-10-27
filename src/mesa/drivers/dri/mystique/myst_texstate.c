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
 * \file myst_texstate.c
 * Texture unit state of the Mystique driver.
 */

#include <math.h>

#include "main/glheader.h"
#include "main/macros.h"
#include "main/mtypes.h"
#include "main/samplerobj.h"

#include "myst_context.h"
#include "myst_ioctl.h"
#include "myst_tex.h"

/* Texture function of the environment: tmodulate multiplies the texel by
 * the Gouraud color, otherwise the texel replaces it.  *textured is
 * cleared when the result color does not depend on the texture.
 */
static GLboolean
mystTexEnv( GLenum mode, GLenum base, GLboolean *modulate, GLboolean *textured )
{
   *textured = base != GL_ALPHA;

   switch (mode) {
   case GL_REPLACE:
      *modulate = GL_FALSE;
      return GL_TRUE;
   case GL_MODULATE:
      *modulate = GL_TRUE;
      return GL_TRUE;
   case GL_DECAL:
      /* RGBA blends with the texel alpha, other formats are undefined */
      *modulate = GL_FALSE;
      *textured = GL_TRUE;
      return base != GL_RGBA;
   default:
      return GL_FALSE;
   }
}

/* Point the texture state at a stored level */
static void
mystBindTexLevel( mystContextPtr mmesa, GLuint i )
{
   const mystTextureObjectPtr t = mmesa->CurrentTexObj;
   const struct myst_tex_level *l = &t->levels[i];
   const GLuint wmask = ((1u << l->log2w) - 1) << MYST_TW_MASK_SHIFT;
   const GLuint hmask = ((1u << l->log2h) - 1) << MYST_TW_MASK_SHIFT;
   const GLuint wrfw = ((10 - l->log2w - 8) & 63) << MYST_TW_RFW_SHIFT;
   const GLuint hrfw = ((10 - l->log2h - 8) & 63) << MYST_TW_RFW_SHIFT;

   mmesa->tex_cur = i;
   mmesa->texctl = (mmesa->texctl & MYST_TC_TMODULATE) |
		   ((l->pitch_log2 - 3) << MYST_TC_TPITCH_SHIFT);
   if (mmesa->tex_key) {
      /* ARGB1555 copy sampled with the alpha key, as the HAL blends */
      mmesa->tex_offset = l->key_offset;
      if (mmesa->alpha_mode == MYST_ALPHA_LIGHTMAP && mmesa->lm_plane > 0)
	 mmesa->tex_offset += mmesa->lm_plane * t->key_plane_size;
      mmesa->texctl |= (t->texctl & (MYST_TC_CLAMPU | MYST_TC_CLAMPV)) |
		       MYST_TC_TW15 | MYST_TC_STRANS | MYST_TC_TAMASK;
   } else {
      mmesa->tex_offset = l->offset;
      mmesa->texctl |= t->texctl;
   }
   /* traced from the Win9x HAL: one low byte at setup, another one
    * rewritten before every trapezoid
    */
   mmesa->texwidth = wmask | wrfw | MYST_TW_LOG2_SETUP | l->log2w;
   mmesa->texheight = hmask | hrfw | MYST_TW_LOG2_SETUP | l->log2h;
   mmesa->texwidth_trap = wmask | wrfw | MYST_TW_LOG2_TRAP | (l->log2w + 4);
   mmesa->texheight_trap = hmask | hrfw | MYST_TW_LOG2_TRAP | (l->log2h + 4);

   /* Normalized to the stored power of two size, rectangle textures are
    * addressed in texels
    */
   if (t->base.Target == GL_TEXTURE_RECTANGLE) {
      mmesa->tex_scale_s = 1.0f / (1u << l->log2w);
      mmesa->tex_scale_t = 1.0f / (1u << l->log2h);
   } else {
      mmesa->tex_scale_s = (GLfloat) l->width / (1u << l->log2w);
      mmesa->tex_scale_t = (GLfloat) l->height / (1u << l->log2h);
   }
}

/* Bind the key plane of a lightmap pass, flushing the previous plane */
void
mystSetLightmapPlane( mystContextPtr mmesa, GLint plane )
{
   if (plane == mmesa->lm_plane)
      return;
   FLUSH_BATCH( mmesa );
   mmesa->lm_plane = plane;
   if (mmesa->tex_key && plane >= 0) {
      mystBindTexLevel( mmesa, mmesa->tex_cur );
      mmesa->dirty |= MYST_UPLOAD_TEX;
   }
}

/**
 * Bind the level of a primitive's level of detail lambda (GL 1.2 3.8.5 to
 * 3.8.8), flushing the trapezoids of the previous binding.  The engine
 * samples the nearest texel of one level, LINEAR_MIPMAP_* take the
 * nearest level.
 */
void
mystSelectTexLevel( mystContextPtr mmesa, GLfloat lambda )
{
   const mystTextureObjectPtr t = mmesa->CurrentTexObj;
   GLuint i = 0;

   lambda = CLAMP( lambda + mmesa->tex_lod_bias, mmesa->tex_min_lod,
		   mmesa->tex_max_lod );
   if (lambda > mmesa->tex_lod_thresh && lambda > 0.5f)
      i = lambda < t->numLevels - 0.5f ?
	  (GLuint) ceilf( lambda + 0.5f ) - 1 : t->numLevels - 1;

   if (i == mmesa->tex_cur)
      return;

   FLUSH_BATCH( mmesa );
   mystBindTexLevel( mmesa, i );
   mmesa->dirty |= MYST_UPLOAD_TEX;
}

/* Base formats whose texels carry alpha */
static GLboolean
mystBaseHasAlpha( GLenum base )
{
   return base == GL_ALPHA || base == GL_LUMINANCE_ALPHA ||
	  base == GL_INTENSITY || base == GL_RGBA;
}

/**
 * Validate texture unit 0, the only one of the hardware, called after the
 * pending trapezoids were flushed and the alpha mode was chosen.  With an
 * alpha mode and texel alpha the alpha keyed copy is bound, its predicate
 * the alpha test or for blending alpha > 0 of a texture with only 0 and 1
 * alpha (the key drops the texel, blending would keep its depth: callers
 * blend this way only without depth writes).
 */
void
mystUpdateTextureState( struct gl_context *ctx )
{
   mystContextPtr mmesa = MYST_CONTEXT(ctx);
   struct gl_texture_object *tObj = ctx->Texture.Unit[0]._Current;
   const struct gl_sampler_object *samp = _mesa_get_samplerobj( ctx, 0 );
   mystTextureObjectPtr t;
   GLboolean ok, modulate = GL_FALSE, textured = GL_FALSE;
   GLenum minf, magf, env, base = GL_RGBA;

   mmesa->CurrentTexObj = NULL;
   mmesa->tex_bo = NULL;
   mmesa->tex_lod = GL_FALSE;
   mmesa->tex_enabled = GL_FALSE;
   mmesa->tex_key = GL_FALSE;
   mmesa->alpha_tex = GL_FALSE;
   mmesa->alpha_modulate = GL_FALSE;
   mmesa->dirty |= MYST_UPLOAD_TEX;

   if (!ctx->Texture._EnabledCoordUnits) {
      FALLBACK( ctx, MYST_FALLBACK_TEXTURE, GL_FALSE );
      return;
   }

   t = myst_tex_obj( tObj );
   env = ctx->Texture.FixedFuncUnit[0].EnvMode;
   if (tObj && tObj->Image[0][tObj->Attrib.BaseLevel])
      base = tObj->Image[0][tObj->Attrib.BaseLevel]->_BaseFormat;
   ok = ctx->Texture._EnabledCoordUnits == 0x1 && tObj &&
	(tObj->Target == GL_TEXTURE_1D || tObj->Target == GL_TEXTURE_2D ||
	 tObj->Target == GL_TEXTURE_RECTANGLE) &&
	tObj->Image[0][tObj->Attrib.BaseLevel] &&
	mystTexEnv( env, base, &modulate, &textured );

   /* Fragment alpha from the texel for REPLACE and MODULATE, additive
    * blending keys the dark texels out
    */
   if (ok && (env == GL_REPLACE || env == GL_MODULATE) &&
       ((mmesa->alpha_mode != MYST_ALPHA_OFF && mystBaseHasAlpha( base )) ||
	mmesa->alpha_mode == MYST_ALPHA_ADDITIVE ||
	mmesa->alpha_mode == MYST_ALPHA_MOD2X ||
	mmesa->alpha_mode == MYST_ALPHA_LIGHTMAP)) {
      mmesa->alpha_tex = GL_TRUE;
      mmesa->alpha_modulate = env == GL_MODULATE;
      textured = GL_TRUE;
      /* The keyed copy of an alpha texture is white */
      if (base == GL_ALPHA)
	 modulate = GL_TRUE;
   }
   /* A fractional LOD clamp blends two levels (*_MIPMAP_LINEAR), the
    * engine samples one
    */
   if (ok && (samp->Attrib.MinFilter == GL_NEAREST_MIPMAP_LINEAR ||
	      samp->Attrib.MinFilter == GL_LINEAR_MIPMAP_LINEAR) &&
       (samp->Attrib.MinLod != floorf( samp->Attrib.MinLod ) ||
	samp->Attrib.MaxLod != floorf( samp->Attrib.MaxLod )))
      ok = GL_FALSE;
   if (ok && textured)
      ok = mystSetupTexture( mmesa, t, samp );
   if (ok && mmesa->alpha_tex) {
      if (mmesa->alpha_mode == MYST_ALPHA_TEST)
	 ok = mystSetupKeyTexture( mmesa, t, ctx->Color.AlphaFunc,
				   ctx->Color.AlphaRef );
      else if (mmesa->alpha_mode == MYST_ALPHA_MOD2X)
	 ok = mystSetupKeyTexture( mmesa, t, MYST_KEY_CONTRAST, MYST_MOD2X_KEY );
      else if (mmesa->alpha_mode == MYST_ALPHA_ADDITIVE)
	 ok = mystSetupKeyTexture( mmesa, t,
				   base == GL_ALPHA || (mmesa->additive_alpha &&
							mystBaseHasAlpha( base )) ?
				   GL_GEQUAL : MYST_KEY_COLOR, MYST_ADDITIVE_KEY );
      else if (mmesa->alpha_mode == MYST_ALPHA_STIPPLE) {
	 GLenum func = t->alpha_binary ? GL_GREATER : GL_GEQUAL;
	 GLfloat ref = t->alpha_binary ? 0.0f : 0.5f;

	 /* The stricter of the alpha test and the coverage threshold */
	 if (mmesa->alpha_test_key && ctx->Color.AlphaRef >= ref) {
	    func = ctx->Color.AlphaFunc;
	    ref = ctx->Color.AlphaRef;
	 }
	 ok = mystSetupKeyTexture( mmesa, t, func, ref );
      }
      /* The planes take the darkness from the texel color */
      else if (mmesa->alpha_mode == MYST_ALPHA_LIGHTMAP)
	 ok = base != GL_ALPHA &&
	      mystSetupKeyTexture( mmesa, t, mmesa->lightmap_inv ?
				   MYST_KEY_LIGHTMAP_INV : MYST_KEY_LIGHTMAP, 0.0f );
      else
	 ok = t->alpha_binary && mystSetupKeyTexture( mmesa, t, GL_GREATER, 0.0f );
   }

   /* Software for a texture that can never share video memory with the
    * render targets
    */
   if (ok && textured) {
      const struct myst_bo *tb = mmesa->alpha_tex ? t->key_bo : t->bo;
      uint64_t bytes = tb ? tb->size : 0;

      if (mmesa->draw_rb && mmesa->draw_rb->bo)
	 bytes += mmesa->draw_rb->bo->size;
      if (mmesa->depth_rb && mmesa->depth_rb->bo)
	 bytes += mmesa->depth_rb->bo->size;
      ok = mystBuffersFit( mmesa, bytes );
   }

   FALLBACK( ctx, MYST_FALLBACK_TEXTURE, !ok );
   if (!ok || !textured)
      return;

   mmesa->CurrentTexObj = t;
   mmesa->tex_key = mmesa->alpha_tex;
   mmesa->tex_bo = mmesa->tex_key ? t->key_bo : t->bo;
   mmesa->tex_enabled = GL_TRUE;
   mmesa->texctl = modulate ? MYST_TC_TMODULATE : 0;
   mystBindTexLevel( mmesa, 0 );

   minf = samp->Attrib.MinFilter;
   magf = samp->Attrib.MagFilter;
   if (!mystMipmapFilter( minf ))
      return;

   mmesa->tex_lod = GL_TRUE;
   mmesa->tex_lod_bias = CLAMP( ctx->Texture.Unit[0].LodBias +
				samp->Attrib.LodBias,
				-ctx->Const.MaxTextureLodBias,
				ctx->Const.MaxTextureLodBias );
   mmesa->tex_min_lod = samp->Attrib.MinLod;
   mmesa->tex_max_lod = samp->Attrib.MaxLod;
   /* GL 1.2 3.8.8 */
   mmesa->tex_lod_thresh = magf == GL_LINEAR &&
      (minf == GL_NEAREST_MIPMAP_NEAREST ||
       minf == GL_NEAREST_MIPMAP_LINEAR) ? 0.5f : 0.0f;
}
