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

#include "mach64_context.h"
#include "mach64_ioctl.h"
#include "mach64_tex.h"

#include "main/enums.h"
#include "main/mipmap.h"
#include "main/samplerobj.h"
#include "main/texstore.h"
#include "main/teximage.h"
#include "main/texobj.h"
#include "main/texformat.h"
#include "swrast/swrast.h"
#include "util/u_memory.h"


static void mach64SetTexWrap( mach64TexObjPtr t,
			      GLenum swrap, GLenum twrap )
{
   switch ( swrap ) {
   case GL_CLAMP:
   case GL_CLAMP_TO_EDGE:
   case GL_CLAMP_TO_BORDER:
      t->ClampS = GL_TRUE;
      break;
   case GL_REPEAT:
      t->ClampS = GL_FALSE;
      break;
   }

   switch ( twrap ) {
   case GL_CLAMP:
   case GL_CLAMP_TO_EDGE:
   case GL_CLAMP_TO_BORDER:
      t->ClampT = GL_TRUE;
      break;
   case GL_REPEAT:
      t->ClampT = GL_FALSE;
      break;
   }
}

static void mach64SetTexFilter( mach64TexObjPtr t,
				GLenum minf, GLenum magf )
{
   switch ( minf ) {
   case GL_NEAREST:
   case GL_NEAREST_MIPMAP_NEAREST:
   case GL_NEAREST_MIPMAP_LINEAR:
      t->BilinearMin = GL_FALSE;
      break;
   case GL_LINEAR:
   case GL_LINEAR_MIPMAP_NEAREST:
   case GL_LINEAR_MIPMAP_LINEAR:
      t->BilinearMin = GL_TRUE;
      break;
   }
   t->MipMin = minf != GL_NEAREST && minf != GL_LINEAR;
   t->MipLinear = minf == GL_NEAREST_MIPMAP_LINEAR ||
		  minf == GL_LINEAR_MIPMAP_LINEAR;

   switch ( magf ) {
   case GL_NEAREST:
      t->BilinearMag = GL_FALSE;
      break;
   case GL_LINEAR:
      t->BilinearMag = GL_TRUE;
      break;
   }
}

/**
 * Update the wrap and filter state from the sampler in effect for the
 * texture unit.
 */
void mach64SetTexSampler( mach64TexObjPtr t,
			  const struct gl_sampler_object *samp )
{
   mach64SetTexWrap( t, samp->Attrib.WrapS, samp->Attrib.WrapT );
   mach64SetTexFilter( t, samp->Attrib.MinFilter, samp->Attrib.MagFilter );
}


/* Called by the _mesa_store_teximage[123]d() functions. */
static mesa_format
mach64ChooseTextureFormat( struct gl_context *ctx, GLenum target,
			   GLint internalFormat, GLenum format, GLenum type )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);
   const GLboolean do32bpt = mmesa->cpp == 4;
   (void) format;

   switch ( internalFormat ) {
   case GL_ALPHA:
   case GL_ALPHA4:
   case GL_ALPHA8:
   case GL_ALPHA12:
   case GL_ALPHA16:
   case GL_COMPRESSED_ALPHA:
   case 2:
   case GL_LUMINANCE_ALPHA:
   case GL_LUMINANCE4_ALPHA4:
   case GL_LUMINANCE6_ALPHA2:
   case GL_LUMINANCE8_ALPHA8:
   case GL_LUMINANCE12_ALPHA4:
   case GL_LUMINANCE12_ALPHA12:
   case GL_LUMINANCE16_ALPHA16:
   case GL_COMPRESSED_LUMINANCE_ALPHA:
   case 4:
   case GL_RGBA:
   case GL_RGBA2:
   case GL_COMPRESSED_RGBA:
      return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;

   case GL_RGB5_A1:
      return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G5R5A1_UNORM;

   case GL_RGBA8:
   case GL_RGB10_A2:
   case GL_RGBA12:
   case GL_RGBA16:
   case GL_RGBA4:
      return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;

   case 3:
   case GL_RGB:
   case GL_R3_G3_B2:
   case GL_RGB4:
   case GL_RGB5:
   case GL_RGB8:
   case GL_RGB10:
   case GL_RGB12:
   case GL_RGB16:
   case GL_COMPRESSED_RGB:
      return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G6R5_UNORM;

   case 1:
   case GL_LUMINANCE:
   case GL_LUMINANCE4:
   case GL_LUMINANCE8:
   case GL_LUMINANCE12:
   case GL_LUMINANCE16:
   case GL_COMPRESSED_LUMINANCE:
      /* inefficient but accurate */
      return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G5R5A1_UNORM;

   case GL_INTENSITY4:
   case GL_INTENSITY:
   case GL_INTENSITY8:
   case GL_INTENSITY12:
   case GL_INTENSITY16:
   case GL_COMPRESSED_INTENSITY:
      /* inefficient but accurate */
      return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;

   case GL_YCBCR_MESA:
      if (type == GL_UNSIGNED_SHORT_8_8_APPLE ||
          type == GL_UNSIGNED_BYTE)
         return MESA_FORMAT_YCBCR;
      else
         return MESA_FORMAT_YCBCR_REV;

   default:
      return _mesa_choose_tex_format( ctx, target, internalFormat,
				      format, type );
   }
}


/* ================================================================
 * Device Driver API texture functions
 */

static void mach64DDTexEnv( struct gl_context *ctx, GLenum target,
			    GLenum pname, const GLfloat *param )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);

   if ( MACH64_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "%s( %s )\n",
	       __func__, _mesa_enum_to_string( pname ) );
   }

   switch ( pname ) {
   case GL_TEXTURE_ENV_MODE:
      FLUSH_BATCH( mmesa );
      mmesa->new_state |= MACH64_NEW_TEXTURE | MACH64_NEW_ALPHA;
      break;

   default:
      return;
   }
}

static void mach64DDDeleteTexture( struct gl_context *ctx,
				   struct gl_texture_object *tObj )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );
   mach64DestroyTexObj( mmesa, mach64_tex_obj( tObj ) );
   mmesa->new_state |= MACH64_NEW_TEXTURE;

   /* Free mipmap images and the texture object itself */
   _mesa_delete_texture_object(ctx, tObj);
}

/**
 * Allocate a new texture object.
 * Called via ctx->Driver.NewTextureObject.
 */
static struct gl_texture_object *
mach64NewTextureObject( struct gl_context *ctx, GLuint name, GLenum target )
{
   mach64TexObjPtr t = CALLOC_STRUCT( mach64_texture_object );

   if ( t == NULL )
      return NULL;

   _mesa_initialize_texture_object( ctx, &t->base, name, target );
   t->dirty = GL_TRUE;
   mach64SetTexSampler( t, &t->base.Sampler );

   return &t->base;
}

/* Every write to a texture image goes through here, the video memory
 * copy is refreshed before the texture is used next.
 */
static void
mach64MapTextureImage( struct gl_context *ctx, struct gl_texture_image *texImage,
		       GLuint slice, GLuint x, GLuint y, GLuint w, GLuint h,
		       GLbitfield mode, GLubyte **map, GLint *stride )
{
   if (mode & GL_MAP_WRITE_BIT) {
      mach64_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
      MACH64_CONTEXT(ctx)->new_state |= MACH64_NEW_TEXTURE;
   }

   _swrast_map_teximage( ctx, texImage, slice, x, y, w, h, mode, map, stride );
}

static GLboolean
mach64AllocTextureImageBuffer( struct gl_context *ctx,
			       struct gl_texture_image *texImage )
{
   mach64_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
   MACH64_CONTEXT(ctx)->new_state |= MACH64_NEW_TEXTURE;

   return _swrast_alloc_texture_image_buffer( ctx, texImage );
}

void mach64InitTextureFuncs( struct dd_function_table *functions )
{
   functions->TexEnv			= mach64DDTexEnv;
   functions->ChooseTextureFormat	= mach64ChooseTextureFormat;
   functions->NewTextureObject		= mach64NewTextureObject;
   functions->DeleteTexture		= mach64DDDeleteTexture;
   functions->MapTextureImage		= mach64MapTextureImage;
   functions->AllocTextureImageBuffer	= mach64AllocTextureImageBuffer;
   functions->GenerateMipmap		= _mesa_generate_mipmap;
}
