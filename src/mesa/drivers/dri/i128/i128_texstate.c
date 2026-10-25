/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * GARETH HUGHES BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *	Leif Delgass <ldelgass@retinalburn.net>
 *	José Fonseca <j_r_fonseca@yahoo.co.uk>
 */

#include "main/glheader.h"
#include "main/context.h"
#include "main/macros.h"
#include "main/samplerobj.h"

#include "i128_context.h"
#include "i128_ioctl.h"
#include "i128_tris.h"
#include "i128_tex.h"

/* TSIZE of a texture format, 0 if the hardware can not texture from it */
static GLuint i128TexFormat( mesa_format format )
{
   switch ( format ) {
   case MESA_FORMAT_B8G8R8A8_UNORM:	return I128_TEXFMT_ARGB8888;
   case MESA_FORMAT_B4G4R4A4_UNORM:	return I128_TEXFMT_ARGB4444;
   case MESA_FORMAT_B5G6R5_UNORM:	return I128_TEXFMT_RGB565;
   case MESA_FORMAT_B5G5R5A1_UNORM:	return I128_TEXFMT_ARGB1555;
   case MESA_FORMAT_B2G3R3_UNORM:	return I128_TEXFMT_RGB332;
   case MESA_FORMAT_A_UNORM8:		return I128_TEXFMT_A8;
   case MESA_FORMAT_L_UNORM8:		return I128_TEXFMT_L8;
   case MESA_FORMAT_LA_UNORM8:		return I128_TEXFMT_A8L8;
   case MESA_FORMAT_I_UNORM8:		return I128_TEXFMT_I8;
   default:				return 0;
   }
}

/*
 * The base level and `levels - 1' mipmap levels.  The engine derives the
 * pitch of level n from level 0 in 16 byte units shifted right by n, level 0
 * is padded so that every level of more than one row keeps its rows apart;
 * each level is 16 byte aligned and followed by the cache line fetch guard
 * the kernel checks.
 */
static GLboolean i128SetTexImages( i128ContextPtr mmesa,
				   struct gl_texture_object *tObj,
				   GLuint levels )
{
   i128TexObjPtr t = i128_tex_obj( tObj );
   struct gl_texture_image *baseImage = tObj->Image[0][tObj->Attrib.BaseLevel];
   const GLuint bpp = _mesa_get_format_bytes( baseImage->TexFormat );
   GLuint totalSize, pitch, l;

   if ( I128_DEBUG & DEBUG_VERBOSE_API )
      fprintf( stderr, "%s( %p )\n", __func__, (void *) tObj );

   t->textureFormat = i128TexFormat( baseImage->TexFormat );
   if ( !t->textureFormat || baseImage->WidthLog2 > 9 ||
	baseImage->HeightLog2 > 9 ||
	baseImage->Width != 1u << baseImage->WidthLog2 ||
	baseImage->Height != 1u << baseImage->HeightLog2 )
      return GL_FALSE;

   pitch = 16;
   for ( l = 0 ; l < levels ; l++ )
      if ( l == 0 || baseImage->Height >> l > 1 )
	 pitch = MAX2( pitch, ALIGN( MAX2( baseImage->Width >> l, 1 ) * bpp, 16 ) << l );

   totalSize = 0;
   for ( l = 0 ; l < levels ; l++ ) {
      const struct gl_texture_image *image =
	 tObj->Image[0][tObj->Attrib.BaseLevel + l];

      if ( !image || image->TexFormat != baseImage->TexFormat ||
	   image->Width != MAX2( baseImage->Width >> l, 1 ) ||
	   image->Height != MAX2( baseImage->Height >> l, 1 ) )
	 return GL_FALSE;

      if ( t->levelOffset[l] != totalSize )
	 t->dirty = GL_TRUE;
      t->levelOffset[l] = totalSize;
      totalSize += ALIGN( (pitch >> l) * image->Height + I128_TEX_GUARD, 16 );
   }

   if ( t->totalSize != totalSize || t->levels != levels || t->pitch != pitch )
      t->dirty = GL_TRUE;
   t->totalSize = totalSize;
   t->levels = levels;
   t->pitch = pitch;

   t->hasAlpha = baseImage->_BaseFormat != GL_RGB &&
		 baseImage->_BaseFormat != GL_LUMINANCE;
   t->widthLog2 = baseImage->WidthLog2;
   t->heightLog2 = baseImage->HeightLog2;

   return i128UploadTexImages( mmesa, t ) == 0;
}

/*
 * Texture environment, RGB from RSL (vertex) or the texel, modulated with
 * RM or mixed by the texel alpha with DAB; alpha from ASL (vertex) or the
 * texel, modulated with AMD.
 *
 *                  REPLACE        MODULATE          DECAL
 * ALPHA            Cf, At         Cf, AfAt          (undefined)
 * LUMINANCE, RGB   Ct, Af         CfCt, Af          Ct, Af
 * LUM_ALPHA, INT.  Ct, At         CfCt, AfAt        (undefined)
 * RGBA             Ct, At         CfCt, AfAt        Cf(1-At)+CtAt, Af
 */
static GLboolean i128UpdateTextureEnv( struct gl_context *ctx,
				       const struct gl_texture_object *tObj )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);
   const struct gl_fixedfunc_texture_unit *texUnit =
      &ctx->Texture.FixedFuncUnit[0];
   const GLenum format = tObj->Image[0][tObj->Attrib.BaseLevel]->_BaseFormat;
   const GLboolean texAlpha = format != GL_RGB && format != GL_LUMINANCE;
   GLuint c = mmesa->setup.ctrl_3d & ~I128_TC_RSL;
   GLuint a = mmesa->setup.acntrl & ~(I128_AC_ASL | I128_AC_AMD | I128_AC_DAB);
   GLuint t = 0;

   switch ( texUnit->EnvMode ) {
   case GL_REPLACE:
      if ( format == GL_ALPHA )
	 c |= I128_TC_RSL;
      if ( !texAlpha )
	 a |= I128_AC_ASL;
      break;
   case GL_MODULATE:
      if ( format == GL_ALPHA )
	 c |= I128_TC_RSL;
      else
	 t |= I128_TX_RM;
      if ( texAlpha )
	 a |= I128_AC_AMD;
      else
	 a |= I128_AC_ASL;
      break;
   case GL_DECAL:
      if ( format == GL_RGBA )
	 a |= I128_AC_DAB;
      a |= I128_AC_ASL;
      break;
   default:
      return GL_FALSE;
   }

   if ( mmesa->setup.ctrl_3d != c || mmesa->setup.acntrl != a ) {
      mmesa->setup.ctrl_3d = c;
      mmesa->setup.acntrl = a;
      mmesa->dirty |= I128_UPLOAD_CONTEXT;
   }
   mmesa->tex_cntl = t;
   return GL_TRUE;
}

static void i128UpdateTextureUnit( struct gl_context *ctx )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);
   struct gl_texture_object *tObj = ctx->Texture.Unit[0]._Current;
   const struct gl_sampler_object *samp;
   const struct gl_texture_image *baseImage;
   i128TexObjPtr t;
   GLuint levels = 1;

   if ( !tObj || (tObj->Target != GL_TEXTURE_1D &&
		  tObj->Target != GL_TEXTURE_2D) ) {
      FALLBACK( mmesa, I128_FALLBACK_TEXTURE, GL_TRUE );
      return;
   }

   t = i128_tex_obj( tObj );
   baseImage = tObj->Image[0][tObj->Attrib.BaseLevel];
   samp = _mesa_get_samplerobj( ctx, 0 );
   i128SetTexSampler( t, samp );

   if ( baseImage->Border > 0 || t->mixedClamp ||
	!i128UpdateTextureEnv( ctx, tObj ) ) {
      FALLBACK( mmesa, I128_FALLBACK_TEXTURE, GL_TRUE );
      return;
   }

   /* The engine selects from the whole chain: level and LOD clamps are
    * rendered in software
    */
   if ( t->MipMin ) {
      levels = MAX2( baseImage->WidthLog2, baseImage->HeightLog2 ) + 1;
      if ( levels > I128_TEX_MAX_LEVELS ||
	   tObj->_MaxLevel - tObj->Attrib.BaseLevel + 1 < (GLint) levels ||
	   samp->Attrib.MinLod > 0.0F ||
	   samp->Attrib.MaxLod < (GLfloat) (levels - 1) ) {
	 FALLBACK( mmesa, I128_FALLBACK_TEXTURE, GL_TRUE );
	 return;
      }
   }

   FLUSH_BATCH( mmesa );
   if ( !i128SetTexImages( mmesa, tObj, levels ) ) {
      FALLBACK( mmesa, I128_FALLBACK_TEXTURE, GL_TRUE );
      return;
   }

   mmesa->CurrentTexObj = t;
   mmesa->tex_cntl |= t->filter | t->clamp | I128_TX_PM | I128_TX_UVS;
   /* Texel centers are at integer coordinates of the selected level, GL's
    * half a texel further: shift back, per triangle for minified levels
    */
   mmesa->uv_bias[0] = 0.5f / (1 << t->widthLog2);
   mmesa->uv_bias[1] = 0.5f / (1 << t->heightLog2);
   mmesa->uv_log2[0] = t->widthLog2;
   mmesa->uv_log2[1] = t->heightLog2;
   mmesa->uv_max_level = levels - 1;
   mmesa->uv_mip_linear = t->MipLinear;
   mmesa->dirty |= I128_UPLOAD_TEXTURE;
}


/* Update the hardware texture state */
void i128UpdateTextureState( struct gl_context *ctx )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);
   const GLbitfield enabled = ctx->Texture._EnabledCoordUnits;

   if ( I128_DEBUG & DEBUG_VERBOSE_API )
      fprintf( stderr, "%s( %p ) en=0x%x\n", __func__, (void *) ctx, enabled );

   FALLBACK( mmesa, I128_FALLBACK_TEXTURE, GL_FALSE );

   if ( mmesa->CurrentTexObj || !(enabled & 1) ) {
      mmesa->CurrentTexObj = NULL;
      mmesa->dirty |= I128_UPLOAD_TEXTURE;
   }

   /* One texture unit */
   if ( enabled & ~1 ) {
      FALLBACK( mmesa, I128_FALLBACK_TEXTURE, GL_TRUE );
      return;
   }

   if ( enabled & 1 ) {
      i128UpdateTextureUnit( ctx );
   } else if ( (mmesa->setup.ctrl_3d & I128_TC_RSL) == 0 ||
	       (mmesa->setup.acntrl & (I128_AC_ASL | I128_AC_AMD | I128_AC_DAB)) !=
	       I128_AC_ASL ) {
      /* Without texture the fragment takes the vertex colour, not texel 0 */
      mmesa->setup.ctrl_3d |= I128_TC_RSL;
      mmesa->setup.acntrl = (mmesa->setup.acntrl &
			     ~(I128_AC_AMD | I128_AC_DAB)) | I128_AC_ASL;
      mmesa->dirty |= I128_UPLOAD_CONTEXT;
   }
}
