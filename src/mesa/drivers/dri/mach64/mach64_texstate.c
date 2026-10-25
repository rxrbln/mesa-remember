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

#include "mach64_context.h"
#include "mach64_ioctl.h"
#include "mach64_tris.h"
#include "mach64_tex.h"

/* Datatype of a texture format, 0 if the hardware can not texture from it */
static GLint mach64TexFormat( mesa_format format )
{
   switch ( format ) {
   case MESA_FORMAT_B8G8R8A8_UNORM:	return MACH64_DATATYPE_ARGB8888;
   case MESA_FORMAT_B4G4R4A4_UNORM:	return MACH64_DATATYPE_ARGB4444;
   case MESA_FORMAT_B5G6R5_UNORM:	return MACH64_DATATYPE_RGB565;
   case MESA_FORMAT_B5G5R5A1_UNORM:	return MACH64_DATATYPE_ARGB1555;
   case MESA_FORMAT_YCBCR:		return MACH64_DATATYPE_YVYU422;
   case MESA_FORMAT_YCBCR_REV:		return MACH64_DATATYPE_VYUY422;
   default:				return 0;
   }
}

/* The base level and `levels - 1' mipmap levels, each with a pitch of its
 * width
 */
static GLboolean mach64SetTexImages( mach64ContextPtr mmesa,
				     struct gl_texture_object *tObj,
				     GLuint levels )
{
   mach64TexObjPtr t = mach64_tex_obj( tObj );
   struct gl_texture_image *baseImage = tObj->Image[0][tObj->Attrib.BaseLevel];
   GLuint totalSize, l;

   if ( MACH64_DEBUG & DEBUG_VERBOSE_API )
      fprintf( stderr, "%s( %p )\n", __func__, (void *) tObj );

   t->textureFormat = mach64TexFormat( baseImage->TexFormat );
   if ( !t->textureFormat || baseImage->WidthLog2 > 10 ||
	baseImage->HeightLog2 > 10 ||
	baseImage->Width != 1u << baseImage->WidthLog2 ||
	baseImage->Height != 1u << baseImage->HeightLog2 )
      return GL_FALSE;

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
      totalSize += ALIGN( image->Height * image->Width *
			  _mesa_get_format_bytes( image->TexFormat ), 32 );
   }

   if ( t->totalSize != totalSize || t->levels != levels )
      t->dirty = GL_TRUE;
   t->totalSize = totalSize;
   t->levels = levels;

   /* Set the texture format */
   if ( ( baseImage->_BaseFormat == GL_RGBA ) ||
	( baseImage->_BaseFormat == GL_ALPHA ) ||
	( baseImage->_BaseFormat == GL_LUMINANCE_ALPHA ) ) {
      t->hasAlpha = 1;
   } else {
      t->hasAlpha = 0;
   }

   t->widthLog2 = baseImage->WidthLog2;
   t->heightLog2 = baseImage->HeightLog2;
   t->maxLog2 = baseImage->MaxNumLevels - 1;

   return mach64UploadTexImages( mmesa, t ) == 0;
}

static void mach64UpdateTextureEnv( struct gl_context *ctx, int unit )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);
   GLint source = mmesa->tmu_source[unit];
   const struct gl_fixedfunc_texture_unit *texUnit =
      &ctx->Texture.FixedFuncUnit[source];
   const struct gl_texture_object *tObj = ctx->Texture.Unit[source]._Current;
   const GLenum format = tObj->Image[0][tObj->Attrib.BaseLevel]->_BaseFormat;
   GLuint s = mmesa->setup.scale_3d_cntl;

   if ( MACH64_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "%s( %p, %d )\n",
	       __func__, ctx, unit );
   }

/*                 REPLACE  MODULATE   DECAL              GL_BLEND
 *
 * ALPHA           C = Cf   C = Cf     undef              C = Cf
 *                 A = At   A = AfAt                      A = AfAt
 *
 * LUMINANCE       C = Ct   C = CfCt   undef              C = Cf(1-Ct)+CcCt 
 *                 A = Af   A = Af                        A = Af
 *
 * LUMINANCE_ALPHA C = Ct   C = CfCt   undef              C = Cf(1-Ct)+CcCt
 *                 A = At   A = AfAt                      A = AfAt
 *
 * INTENSITY       C = Ct   C = CfCt   undef              C = Cf(1-Ct)+CcCt
 *                 A = At   A = AfAt                      A = Af(1-At)+AcAt
 *
 * RGB             C = Ct   C = CfCt   C = Ct             C = Cf(1-Ct)+CcCt
 *                 A = Af   A = Af     A = Af             A = Af
 *
 * RGBA            C = Ct   C = CfCt   C = Cf(1-At)+CtAt  C = Cf(1-Ct)+CcCt
 *                 A = At   A = AfAt   A = Af             A = AfAt 
 */


   if ( unit == 0 ) {
      s &= ~MACH64_TEX_LIGHT_FCN_MASK;

      /* Set the texture environment state 
       * Need to verify these are working correctly, but the
       * texenv Mesa demo seems to work.
       */
      switch ( texUnit->EnvMode ) {
      case GL_REPLACE:
	 switch ( format ) {
	 case GL_ALPHA:
	 case GL_LUMINANCE_ALPHA:
	 case GL_INTENSITY:
	    /* Not compliant - can't get At */
	    FALLBACK( mmesa, MACH64_FALLBACK_TEXTURE, GL_TRUE );
	    s |= MACH64_TEX_LIGHT_FCN_MODULATE;
	    break;
	 default:
	    s |= MACH64_TEX_LIGHT_FCN_REPLACE;
	 }
	 break;
      case GL_MODULATE:
	 switch ( format ) {
	 case GL_ALPHA:
	    FALLBACK( mmesa, MACH64_FALLBACK_TEXTURE, GL_TRUE );
	    s |= MACH64_TEX_LIGHT_FCN_MODULATE;
	    break;
	 case GL_RGB:
	 case GL_LUMINANCE:
	    /* These should be compliant */
	    s |= MACH64_TEX_LIGHT_FCN_MODULATE;
	    break;
	 case GL_LUMINANCE_ALPHA:
	 case GL_INTENSITY:
	    FALLBACK( mmesa, MACH64_FALLBACK_TEXTURE, GL_TRUE );
	    s |= MACH64_TEX_LIGHT_FCN_MODULATE;
	    break;
	 case GL_RGBA:
	    /* Should fallback when blending enabled for complete compliance */
	    s |= MACH64_TEX_LIGHT_FCN_MODULATE;
	    break;
	 default:
	    s |= MACH64_TEX_LIGHT_FCN_MODULATE;
	 }
	 break;
      case GL_DECAL:
	 switch ( format ) {
	 case GL_RGBA: 
	    s |= MACH64_TEX_LIGHT_FCN_ALPHA_DECAL;
	    break;
	 case GL_RGB:
	    s |= MACH64_TEX_LIGHT_FCN_REPLACE;
	    break;
	 case GL_ALPHA:
	 case GL_LUMINANCE_ALPHA:
	    /* undefined - disable texturing, pass fragment unmodified  */
	    /* Also, pass fragment alpha instead of texture alpha */
	    s &= ~MACH64_TEX_MAP_AEN;
	    s |= MACH64_TEXTURE_DISABLE;
	    s |= MACH64_TEX_LIGHT_FCN_MODULATE;
	    break;
	 case GL_LUMINANCE:
	 case GL_INTENSITY:
	    /* undefined - disable texturing, pass fragment unmodified  */
	    s |= MACH64_TEXTURE_DISABLE;
	    s |= MACH64_TEX_LIGHT_FCN_MODULATE;
	    break;
	 default:
	    s |= MACH64_TEX_LIGHT_FCN_MODULATE;
	 }
	 break;
      case GL_BLEND:
	 /* GL_BLEND not supported by RagePRO, use software */
	 FALLBACK( mmesa, MACH64_FALLBACK_TEXTURE, GL_TRUE );
	 s |= MACH64_TEX_LIGHT_FCN_MODULATE;
	 break;
      case GL_ADD:
      case GL_COMBINE:
	 FALLBACK( mmesa, MACH64_FALLBACK_TEXTURE, GL_TRUE );
	 s |= MACH64_TEX_LIGHT_FCN_MODULATE;
	 break;
      default:
	 s |= MACH64_TEX_LIGHT_FCN_MODULATE;
      }

      if ( mmesa->setup.scale_3d_cntl != s ) {
	 mmesa->setup.scale_3d_cntl = s;
	 mmesa->dirty |= MACH64_UPLOAD_CONTEXT;
      }

   } else {
      /* blend = 0, modulate = 1 - initialize to blend */
      mmesa->setup.tex_cntl &= ~MACH64_COMP_COMBINE_MODULATE;
      /* Set the texture composite function for multitexturing*/
      switch ( texUnit->EnvMode ) {
      case GL_BLEND:
	 /* GL_BLEND not supported by RagePRO, use software */
	 FALLBACK( mmesa, MACH64_FALLBACK_TEXTURE, GL_TRUE );
	 mmesa->setup.tex_cntl |= MACH64_COMP_COMBINE_MODULATE;
	 break;
      case GL_MODULATE:
	 /* Should fallback when blending enabled for complete compliance */
	 mmesa->setup.tex_cntl |= MACH64_COMP_COMBINE_MODULATE;
	 break;
      case GL_REPLACE:
	 switch ( format ) {
	 case GL_ALPHA:
	    mmesa->setup.tex_cntl |= MACH64_COMP_COMBINE_MODULATE;
	    break;
	 default: /* not supported by RagePRO */
	    FALLBACK( mmesa, MACH64_FALLBACK_TEXTURE, GL_TRUE );
	    mmesa->setup.tex_cntl |= MACH64_COMP_COMBINE_MODULATE;
	 }
	 break;
      case GL_DECAL:
	 switch ( format ) {
	 case GL_ALPHA:
	 case GL_LUMINANCE:
	 case GL_LUMINANCE_ALPHA:
	 case GL_INTENSITY:
	    /* undefined, disable compositing and pass fragment unmodified */
	    mmesa->setup.tex_cntl &= ~MACH64_TEXTURE_COMPOSITE;
	    break;
	 default: /* not supported by RagePRO */
	    FALLBACK( mmesa, MACH64_FALLBACK_TEXTURE, GL_TRUE );
	    mmesa->setup.tex_cntl |= MACH64_COMP_COMBINE_MODULATE;
	 }
	 break;
      case GL_ADD:
      case GL_COMBINE:
	 FALLBACK( mmesa, MACH64_FALLBACK_TEXTURE, GL_TRUE );
	 mmesa->setup.tex_cntl |= MACH64_COMP_COMBINE_MODULATE;
	 break;
      default:
	 mmesa->setup.tex_cntl |= MACH64_COMP_COMBINE_MODULATE;
      }
   }
}


static void mach64UpdateTextureUnit( struct gl_context *ctx, int unit )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);
   int source = mmesa->tmu_source[unit];
   const struct gl_texture_unit *texUnit = &ctx->Texture.Unit[source];
   struct gl_texture_object *tObj = texUnit->_Current;
   const struct gl_sampler_object *samp;
   mach64TexObjPtr t;
   GLuint s = mmesa->setup.scale_3d_cntl;
   GLuint levels = 1;

   assert(unit == 0 || unit == 1);  /* only two tex units */

   if ( MACH64_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "%s( %p, %d ) enabled=0x%x\n",
	       __func__, (void *) ctx, unit, ctx->Texture._EnabledCoordUnits );
   }

   if ( !tObj || (tObj->Target != GL_TEXTURE_1D &&
		  tObj->Target != GL_TEXTURE_2D) ) {
      /* 3D or cube map texture enabled - fallback */
      if ( tObj )
	 FALLBACK( mmesa, MACH64_FALLBACK_TEXTURE, GL_TRUE );
      return;
   }

   t = mach64_tex_obj( tObj );

   /* Fallback if there's a texture border */
   if ( tObj->Image[0][tObj->Attrib.BaseLevel]->Border > 0 ) {
      FALLBACK( mmesa, MACH64_FALLBACK_TEXTURE, GL_TRUE );
      return;
   }

   samp = _mesa_get_samplerobj( ctx, source );
   mach64SetTexSampler( t, samp );

   /* Only the primary texture has a register per mipmap level */
   if ( t->MipMin && unit == 0 && mmesa->mach64Screen->tex_levels ) {
      const struct gl_texture_image *baseImage =
	 tObj->Image[0][tObj->Attrib.BaseLevel];

      levels = MAX2( baseImage->WidthLog2, baseImage->HeightLog2 ) + 1;

      /* The engine selects from the whole chain: level and LOD clamps are
       * rendered in software
       */
      if ( levels > mmesa->mach64Screen->tex_levels ||
	   tObj->_MaxLevel - tObj->Attrib.BaseLevel + 1 < (GLint) levels ||
	   samp->Attrib.MinLod > 0.0F ||
	   samp->Attrib.MaxLod < (GLfloat) (levels - 1) ) {
	 FALLBACK( mmesa, MACH64_FALLBACK_TEXTURE, GL_TRUE );
	 return;
      }
   }

   /* Upload teximages */
   FLUSH_BATCH( mmesa );
   if ( !mach64SetTexImages( mmesa, tObj, levels ) ) {
      FALLBACK( mmesa, MACH64_FALLBACK_TEXTURE, GL_TRUE );
      return;
   }

   /* Bind to the given texture unit */
   mmesa->CurrentTexObj[unit] = t;
   mmesa->setup.tex_cntl |= MACH64_TEX_CACHE_FLUSH;

   /* register setup */
   if ( unit == 0 ) {
      s &= ~(MACH64_TEXTURE_DISABLE |
	     MACH64_TEX_CACHE_SPLIT |
	     MACH64_TEX_BLEND_FCN_MASK |
	     MACH64_TEX_MAP_AEN);
      s |= MACH64_MIP_MAP_DISABLE;
      if ( t->levels > 1 )
	 s &= ~MACH64_MIP_MAP_DISABLE;

      if ( mmesa->multitex ) {
	 s |= MACH64_TEX_BLEND_FCN_TRILINEAR | MACH64_TEX_CACHE_SPLIT;
      } else if ( t->levels > 1 && t->MipLinear ) {
	 s |= MACH64_TEX_BLEND_FCN_TRILINEAR;
      } else if ( t->BilinearMin ) {
	 s |= MACH64_TEX_BLEND_FCN_LINEAR;
      } else {
	 s |= MACH64_TEX_BLEND_FCN_NEAREST;
      }
      if ( t->BilinearMag ) {
	 s |=  MACH64_BILINEAR_TEX_EN;
      } else {
	 s &= ~MACH64_BILINEAR_TEX_EN;
      }

      if ( t->hasAlpha ) {
	 s |= MACH64_TEX_MAP_AEN;
      }

      mmesa->setup.tex_cntl &= ~(MACH64_TEXTURE_CLAMP_S |
				 MACH64_TEXTURE_CLAMP_T |
				 MACH64_SECONDARY_STW);

      if ( t->ClampS ) {
	 mmesa->setup.tex_cntl |= MACH64_TEXTURE_CLAMP_S;
      }
      if ( t->ClampT ) {
	 mmesa->setup.tex_cntl |= MACH64_TEXTURE_CLAMP_T;
      }
   } else {

      /* Enable texture mapping mode */
      s &= ~MACH64_TEXTURE_DISABLE;

      mmesa->setup.tex_cntl &= ~(MACH64_COMP_ALPHA |
				 MACH64_SEC_TEX_CLAMP_S |
				 MACH64_SEC_TEX_CLAMP_T);
      mmesa->setup.tex_cntl |= (MACH64_TEXTURE_COMPOSITE |
				MACH64_SECONDARY_STW);

      if ( t->BilinearMin ) {
	 mmesa->setup.tex_cntl |= MACH64_COMP_BLEND_BILINEAR;
      } else {
	 mmesa->setup.tex_cntl &= ~MACH64_COMP_BLEND_BILINEAR;
      }
      if ( t->BilinearMag ) {
	 mmesa->setup.tex_cntl |=  MACH64_COMP_FILTER_BILINEAR;
      } else {
	 mmesa->setup.tex_cntl &= ~MACH64_COMP_FILTER_BILINEAR;
      }

      if ( t->hasAlpha ) {
	 mmesa->setup.tex_cntl |= MACH64_COMP_ALPHA;
      }
      if ( t->ClampS ) {
	 mmesa->setup.tex_cntl |= MACH64_SEC_TEX_CLAMP_S;
      }
      if ( t->ClampT ) {
	 mmesa->setup.tex_cntl |= MACH64_SEC_TEX_CLAMP_T;
      }
   }

   if ( mmesa->setup.scale_3d_cntl != s ) {
      mmesa->setup.scale_3d_cntl = s;
      mmesa->dirty |= MACH64_UPLOAD_CONTEXT;
   }
}


/* Update the hardware texture state */
void mach64UpdateTextureState( struct gl_context *ctx )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);
   const GLbitfield enabled = ctx->Texture._EnabledCoordUnits;

   if ( MACH64_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "%s( %p ) en=0x%x\n",
	       __func__, (void *) ctx, enabled );
   }

   /* Clear any texturing fallbacks */
   FALLBACK( mmesa, MACH64_FALLBACK_TEXTURE, GL_FALSE );

   /* Unbind any currently bound textures */
   mmesa->CurrentTexObj[0] = NULL;
   mmesa->CurrentTexObj[1] = NULL;

   /* Disable all texturing until it is known to be good */
   mmesa->setup.scale_3d_cntl  |=  MACH64_TEXTURE_DISABLE;
   mmesa->setup.scale_3d_cntl  &= ~MACH64_TEX_MAP_AEN;
   mmesa->setup.tex_cntl       &= ~MACH64_TEXTURE_COMPOSITE;

   mmesa->tmu_source[0] = 0;
   mmesa->tmu_source[1] = 1;
   mmesa->multitex = 0;

   if (enabled & 0x2) {
       /* unit 1 enabled */
       if (enabled & 0x1) {
	  /* units 0 and 1 enabled */
	  mmesa->multitex = 1;
	  mach64UpdateTextureUnit( ctx, 0 );
	  if ( mmesa->CurrentTexObj[0] )
	     mach64UpdateTextureEnv( ctx, 0 );
	  mach64UpdateTextureUnit( ctx, 1 );
	  if ( mmesa->CurrentTexObj[1] )
	     mach64UpdateTextureEnv( ctx, 1 );
       } else {
	  mmesa->tmu_source[0] = 1;
	  mmesa->tmu_source[1] = 0;
	  mach64UpdateTextureUnit( ctx, 0 );
	  if ( mmesa->CurrentTexObj[0] )
	     mach64UpdateTextureEnv( ctx, 0 );
       }
   } else if (enabled & 0x1) {
      /* only unit 0 enabled */
      mach64UpdateTextureUnit( ctx, 0 );
      if ( mmesa->CurrentTexObj[0] )
	 mach64UpdateTextureEnv( ctx, 0 );
   }

   mmesa->dirty |= MACH64_UPLOAD_CONTEXT | MACH64_UPLOAD_TEXTURE;
}
