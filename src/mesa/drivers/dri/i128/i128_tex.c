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

#include "i128_context.h"
#include "i128_ioctl.h"
#include "i128_tex.h"

#include "main/enums.h"
#include "main/mipmap.h"
#include "main/samplerobj.h"
#include "main/texstore.h"
#include "main/teximage.h"
#include "main/texobj.h"
#include "main/texformat.h"
#include "swrast/swrast.h"
#include "util/u_memory.h"


/* Clamping per axis, one CCS bit selects edge or border colour for both */
static void i128SetTexWrap( i128TexObjPtr t, const struct gl_sampler_object *samp )
{
   const GLenum wrap[2] = { samp->Attrib.WrapS, samp->Attrib.WrapT };
   const GLuint bit[2] = { I128_TX_TCU, I128_TX_TCV };
   GLboolean edge = GL_FALSE, border = GL_FALSE;
   GLubyte c[4];
   unsigned i;

   t->clamp = 0;
   for (i = 0; i < 2; i++) {
      switch ( wrap[i] ) {
      case GL_CLAMP:
      case GL_CLAMP_TO_EDGE:
	 t->clamp |= bit[i];
	 edge = GL_TRUE;
	 break;
      case GL_CLAMP_TO_BORDER:
	 t->clamp |= bit[i];
	 border = GL_TRUE;
	 break;
      default:
	 break;
      }
   }
   if (border)
      t->clamp |= I128_TX_CCS;
   t->mixedClamp = edge && border;

   for (i = 0; i < 4; i++)
      UNCLAMPED_FLOAT_TO_UBYTE( c[i], samp->Attrib.state.border_color.f[i] );
   t->border = ((GLuint) c[3] << 24) | (c[0] << 16) | (c[1] << 8) | c[2];
}

static void i128SetTexFilter( i128TexObjPtr t, GLenum minf, GLenum magf )
{
   t->filter = 0;
   if (minf == GL_NEAREST || minf == GL_NEAREST_MIPMAP_NEAREST ||
       minf == GL_NEAREST_MIPMAP_LINEAR)
      t->filter |= I128_TX_NMN;
   if (magf == GL_NEAREST)
      t->filter |= I128_TX_NMG;
   t->MipMin = minf != GL_NEAREST && minf != GL_LINEAR;
   t->MipLinear = minf == GL_NEAREST_MIPMAP_LINEAR ||
		  minf == GL_LINEAR_MIPMAP_LINEAR;
}

/**
 * Update the wrap and filter state from the sampler in effect for the
 * texture unit.
 */
void i128SetTexSampler( i128TexObjPtr t,
			const struct gl_sampler_object *samp )
{
   i128SetTexWrap( t, samp );
   i128SetTexFilter( t, samp->Attrib.MinFilter, samp->Attrib.MagFilter );
}


/* Called by the _mesa_store_teximage[123]d() functions.  The engine reads
 * 8888, 4444, 1555, 565, 332 and the 8 bit alpha, luminance, intensity
 * and luminance alpha formats directly.
 */
static mesa_format
i128ChooseTextureFormat( struct gl_context *ctx, GLenum target,
			 GLint internalFormat, GLenum format, GLenum type )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);
   const GLboolean do32bpt = mmesa->cpp == 4;

   switch ( internalFormat ) {
   case GL_ALPHA:
   case GL_ALPHA4:
   case GL_ALPHA8:
   case GL_ALPHA12:
   case GL_ALPHA16:
   case GL_COMPRESSED_ALPHA:
      return MESA_FORMAT_A_UNORM8;

   case 1:
   case GL_LUMINANCE:
   case GL_LUMINANCE4:
   case GL_LUMINANCE8:
   case GL_LUMINANCE12:
   case GL_LUMINANCE16:
   case GL_COMPRESSED_LUMINANCE:
      return MESA_FORMAT_L_UNORM8;

   case 2:
   case GL_LUMINANCE_ALPHA:
   case GL_LUMINANCE4_ALPHA4:
   case GL_LUMINANCE6_ALPHA2:
   case GL_LUMINANCE8_ALPHA8:
   case GL_LUMINANCE12_ALPHA4:
   case GL_LUMINANCE12_ALPHA12:
   case GL_LUMINANCE16_ALPHA16:
   case GL_COMPRESSED_LUMINANCE_ALPHA:
      return MESA_FORMAT_LA_UNORM8;

   case GL_INTENSITY:
   case GL_INTENSITY4:
   case GL_INTENSITY8:
   case GL_INTENSITY12:
   case GL_INTENSITY16:
   case GL_COMPRESSED_INTENSITY:
      return MESA_FORMAT_I_UNORM8;

   case 4:
   case GL_RGBA:
   case GL_COMPRESSED_RGBA:
   case GL_RGBA8:
   case GL_RGB10_A2:
   case GL_RGBA12:
   case GL_RGBA16:
      return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;

   case GL_RGBA2:
   case GL_RGBA4:
      return MESA_FORMAT_B4G4R4A4_UNORM;

   case GL_RGB5_A1:
      return MESA_FORMAT_B5G5R5A1_UNORM;

   case 3:
   case GL_RGB:
   case GL_COMPRESSED_RGB:
   case GL_RGB8:
   case GL_RGB10:
   case GL_RGB12:
   case GL_RGB16:
      return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G6R5_UNORM;

   case GL_RGB4:
   case GL_RGB5:
      return MESA_FORMAT_B5G6R5_UNORM;

   case GL_R3_G3_B2:
      return MESA_FORMAT_B2G3R3_UNORM;

   default:
      return _mesa_choose_tex_format( ctx, target, internalFormat,
				      format, type );
   }
}


/* ================================================================
 * Device Driver API texture functions
 */

static void i128DDTexEnv( struct gl_context *ctx, GLenum target,
			    GLenum pname, const GLfloat *param )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);

   if ( I128_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "%s( %s )\n",
	       __func__, _mesa_enum_to_string( pname ) );
   }

   switch ( pname ) {
   case GL_TEXTURE_ENV_MODE:
      FLUSH_BATCH( mmesa );
      mmesa->new_state |= I128_NEW_TEXTURE | I128_NEW_ALPHA;
      break;

   default:
      return;
   }
}

static void i128DDDeleteTexture( struct gl_context *ctx,
				   struct gl_texture_object *tObj )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );
   i128DestroyTexObj( mmesa, i128_tex_obj( tObj ) );
   mmesa->new_state |= I128_NEW_TEXTURE;

   /* Free mipmap images and the texture object itself */
   _mesa_delete_texture_object(ctx, tObj);
}

/**
 * Allocate a new texture object.
 * Called via ctx->Driver.NewTextureObject.
 */
static struct gl_texture_object *
i128NewTextureObject( struct gl_context *ctx, GLuint name, GLenum target )
{
   i128TexObjPtr t = CALLOC_STRUCT( i128_texture_object );

   if ( t == NULL )
      return NULL;

   _mesa_initialize_texture_object( ctx, &t->base, name, target );
   t->dirty = GL_TRUE;
   i128SetTexSampler( t, &t->base.Sampler );

   return &t->base;
}

/* Every write to a texture image goes through here, the video memory
 * copy is refreshed before the texture is used next.
 */
static void
i128MapTextureImage( struct gl_context *ctx, struct gl_texture_image *texImage,
		       GLuint slice, GLuint x, GLuint y, GLuint w, GLuint h,
		       GLbitfield mode, GLubyte **map, GLint *stride )
{
   if (mode & GL_MAP_WRITE_BIT) {
      i128_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
      I128_CONTEXT(ctx)->new_state |= I128_NEW_TEXTURE;
   }

   _swrast_map_teximage( ctx, texImage, slice, x, y, w, h, mode, map, stride );
}

static GLboolean
i128AllocTextureImageBuffer( struct gl_context *ctx,
			       struct gl_texture_image *texImage )
{
   i128_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
   I128_CONTEXT(ctx)->new_state |= I128_NEW_TEXTURE;

   return _swrast_alloc_texture_image_buffer( ctx, texImage );
}

void i128InitTextureFuncs( struct dd_function_table *functions )
{
   functions->TexEnv			= i128DDTexEnv;
   functions->ChooseTextureFormat	= i128ChooseTextureFormat;
   functions->NewTextureObject		= i128NewTextureObject;
   functions->DeleteTexture		= i128DDDeleteTexture;
   functions->MapTextureImage		= i128MapTextureImage;
   functions->AllocTextureImageBuffer	= i128AllocTextureImageBuffer;
   functions->GenerateMipmap		= _mesa_generate_mipmap;
}
