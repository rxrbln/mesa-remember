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
 * \file gamma_texstate.c
 * Texture unit state of the GLINT driver, one 2D texture map.
 */

#include "main/mtypes.h"
#include "main/macros.h"
#include "main/samplerobj.h"

#include "gamma_context.h"
#include "gamma_tris.h"

static GLboolean gammaIsMipmapFilter( GLenum minf )
{
   return minf != GL_NEAREST && minf != GL_LINEAR;
}

static void gammaSetTexSampler( gammaTextureObjectPtr t,
				const struct gl_sampler_object *samp,
				GLboolean mipmap )
{
   uint32_t tam = t->TextureAddressMode;
   uint32_t trm = t->TextureReadMode;
   GLubyte c[4];

   tam &= ~(TAM_SWrap_Mask | TAM_TWrap_Mask | TAM_LODEnable);
   trm &= ~(TRM_UWrap_Mask | TRM_VWrap_Mask | TRM_Mag_Mask | TRM_Min_Mask |
	    TRM_MipMapEnable);

   switch (samp->Attrib.WrapS) {
   case GL_REPEAT:
      tam |= TAM_SWrap_Repeat;
      trm |= TRM_UWrap_Repeat;
      break;
   case GL_MIRRORED_REPEAT:
      tam |= TAM_SWrap_Mirror;
      trm |= TRM_UWrap_Mirror;
      break;
   default:
      break;
   }

   switch (samp->Attrib.WrapT) {
   case GL_REPEAT:
      tam |= TAM_TWrap_Repeat;
      trm |= TRM_VWrap_Repeat;
      break;
   case GL_MIRRORED_REPEAT:
      tam |= TAM_TWrap_Mirror;
      trm |= TRM_VWrap_Mirror;
      break;
   default:
      break;
   }

   switch (mipmap ? samp->Attrib.MinFilter : GL_LINEAR) {
   case GL_NEAREST_MIPMAP_NEAREST:
      trm |= TRM_Min_NearestMMNearest;
      break;
   case GL_LINEAR_MIPMAP_NEAREST:
      trm |= TRM_Min_LinearMMNearest;
      break;
   case GL_NEAREST_MIPMAP_LINEAR:
      trm |= TRM_Min_NearestMMLinear;
      break;
   case GL_LINEAR_MIPMAP_LINEAR:
      trm |= TRM_Min_LinearMMLinear;
      break;
   default:
      trm |= samp->Attrib.MinFilter == GL_NEAREST ? TRM_Min_Nearest
						  : TRM_Min_Linear;
      break;
   }
   if (mipmap) {
      tam |= TAM_LODEnable;
      trm |= TRM_MipMapEnable;
   }

   trm |= samp->Attrib.MagFilter == GL_LINEAR ? TRM_Mag_Linear
					      : TRM_Mag_Nearest;

   t->TextureAddressMode = tam;
   t->TextureReadMode = trm;

   CLAMPED_FLOAT_TO_UBYTE(c[0], samp->Attrib.state.border_color.f[0]);
   CLAMPED_FLOAT_TO_UBYTE(c[1], samp->Attrib.state.border_color.f[1]);
   CLAMPED_FLOAT_TO_UBYTE(c[2], samp->Attrib.state.border_color.f[2]);
   CLAMPED_FLOAT_TO_UBYTE(c[3], samp->Attrib.state.border_color.f[3]);
   t->TextureBorderColor = PACK_COLOR_8888(c[0], c[1], c[2], c[3]);
}

static GLboolean gammaSetTexEnv( struct gl_context *ctx,
				 gammaTextureObjectPtr t, GLenum baseFormat )
{
   uint32_t tc = TextureColorModeEnable;

   switch (baseFormat) {
   case GL_RGB:             tc |= TCM_BaseFormat_RGB; break;
   case GL_RGBA:            tc |= TCM_BaseFormat_RGBA; break;
   case GL_LUMINANCE:       tc |= TCM_BaseFormat_Lum; break;
   case GL_ALPHA:           tc |= TCM_BaseFormat_Alpha; break;
   case GL_LUMINANCE_ALPHA: tc |= TCM_BaseFormat_LumAlpha; break;
   case GL_INTENSITY:       tc |= TCM_BaseFormat_Intensity; break;
   default:
      return GL_FALSE;
   }

   switch (ctx->Texture.FixedFuncUnit[0].EnvMode) {
   case GL_REPLACE:  tc |= TCM_Replace; break;
   case GL_MODULATE: tc |= TCM_Modulate; break;
   case GL_DECAL:    tc |= TCM_Decal; break;
   case GL_BLEND:    tc |= TCM_Blend; break;
   default:
      return GL_FALSE;
   }

   t->TextureColorMode = tc;
   return GL_TRUE;
}

/**
 * Compute the mipmap layout and the image dependent register state, and
 * bring the LB copy up to date.
 */
static GLboolean gammaSetTexImages( gammaContextPtr gmesa,
				    gammaTextureObjectPtr t,
				    const struct gl_sampler_object *samp )
{
   struct gl_texture_object *tObj = &t->base;
   const struct gl_texture_image *baseImage =
      tObj->Image[0][tObj->Attrib.BaseLevel];
   const GLboolean mipmap = gammaIsMipmapFilter( samp->Attrib.MinFilter );
   GLint firstLevel, lastLevel, numLevels, i;
   GLuint totalSize = 0;

   firstLevel = tObj->Attrib.BaseLevel;
   if (mipmap)
      lastLevel = MIN2( firstLevel + baseImage->MaxNumLevels - 1,
			tObj->Attrib.MaxLevel );
   else
      lastLevel = firstLevel;
   numLevels = MIN2( lastLevel - firstLevel + 1, GAMMA_TEX_MAXLEVELS );

   for (i = 0; i < numLevels; i++) {
      const struct gl_texture_image *texImage =
	 tObj->Image[0][firstLevel + i];

      if (!texImage || texImage->TexFormat != baseImage->TexFormat)
	 break;

      t->offsets[i] = totalSize;
      totalSize += texImage->Width * texImage->Height * GLINT_LB_PIXEL_BYTES;
   }
   numLevels = i;

   if (t->firstLevel != firstLevel ||
       t->lastLevel != firstLevel + numLevels - 1 ||
       t->totalSize != totalSize)
      t->dirty = GL_TRUE;
   t->firstLevel = firstLevel;
   t->lastLevel = firstLevel + numLevels - 1;
   t->totalSize = totalSize;
   t->log2Width = baseImage->WidthLog2;
   t->log2Height = baseImage->HeightLog2;

   t->TextureAddressMode = (TextureAddressModeEnable | TAM_Operation_3D |
			    TAM_DY_Enable | TAM_TexMapType_2D |
			    (t->log2Width << 9) | (t->log2Height << 13));
   t->TextureReadMode = (TextureReadModeEnable | TRM_PrimaryCacheEnable |
			 TRM_Depth32 | TRM_TexMapType_2D | TRM_BorderClamp |
			 (t->log2Width << 1) | (t->log2Height << 5));
   gammaSetTexSampler( t, samp, mipmap && numLevels > 1 );

   return gammaUploadTexImages( gmesa, t ) == 0;
}

static GLboolean gammaUpdateTexUnit( struct gl_context *ctx )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);
   struct gl_texture_object *tObj = ctx->Texture.Unit[0]._Current;
   const struct gl_texture_image *baseImage;
   gammaTextureObjectPtr t;

   if (!(ctx->Texture._EnabledCoordUnits & 1) || !tObj) {
      if (gmesa->CurrentTexObj)
	 gmesa->dirty |= GAMMA_UPLOAD_TEX0;
      gmesa->CurrentTexObj = NULL;
      return GL_TRUE;
   }

   if (tObj->Target != GL_TEXTURE_2D)
      return GL_FALSE;

   baseImage = tObj->Image[0][tObj->Attrib.BaseLevel];
   if (!baseImage || baseImage->Border ||
       baseImage->Width != (1u << baseImage->WidthLog2) ||
       baseImage->Height != (1u << baseImage->HeightLog2) ||
       baseImage->Width > GAMMA_MAX_TEXTURE_SIZE ||
       baseImage->Height > GAMMA_MAX_TEXTURE_SIZE)
      return GL_FALSE;

   t = gamma_tex_obj( tObj );
   if (!gammaSetTexEnv( ctx, t, baseImage->_BaseFormat ) ||
       !gammaSetTexImages( gmesa, t, _mesa_get_samplerobj( ctx, 0 ) ))
      return GL_FALSE;

   gmesa->CurrentTexObj = t;
   gmesa->dirty |= GAMMA_UPLOAD_TEX0;
   return GL_TRUE;
}

void gammaUpdateTextureState( struct gl_context *ctx )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);
   GLboolean ok;

   FLUSH_BATCH( gmesa );

   /* One texture unit */
   ok = !(ctx->Texture._EnabledCoordUnits & ~1) && gammaUpdateTexUnit( ctx );
   if (!ok)
      gmesa->CurrentTexObj = NULL;

   FALLBACK( gmesa, GAMMA_FALLBACK_TEXTURE, !ok );
}
