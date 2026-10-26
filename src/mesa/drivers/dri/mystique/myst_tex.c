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
 * \file myst_tex.c
 * Texture objects of the Mystique driver.
 */

#include <stdlib.h>

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "main/texobj.h"
#include "main/teximage.h"
#include "main/texformat.h"
#include "main/mipmap.h"
#include "swrast/swrast.h"
#include "util/u_memory.h"

#include "myst_context.h"
#include "myst_ioctl.h"
#include "myst_tex.h"

/* Nearest sampling clamps GL_CLAMP and GL_CLAMP_TO_EDGE alike */
static GLboolean
mystClampWrap( GLenum wrap )
{
   return wrap == GL_CLAMP || wrap == GL_CLAMP_TO_EDGE;
}

static void
mystSetTexWrapping( mystTextureObjectPtr t, GLenum swrap, GLenum twrap )
{
   t->texctl &= ~(MYST_TC_CLAMPU | MYST_TC_CLAMPV);
   if (mystClampWrap( swrap ))
      t->texctl |= MYST_TC_CLAMPU;
   if (mystClampWrap( twrap ))
      t->texctl |= MYST_TC_CLAMPV;
   t->fallback = !(swrap == GL_REPEAT || mystClampWrap( swrap )) ||
		 !(twrap == GL_REPEAT || mystClampWrap( twrap ));
}

/* The engine samples the nearest texel only, linear filters included
 * (no TEXFILTER on the 1064SG/2164W); mipmap filters select the level
 * per primitive
 */
void
mystSetTexSampler( mystTextureObjectPtr t, const struct gl_sampler_object *samp )
{
   mystSetTexWrapping( t, samp->Attrib.WrapS, samp->Attrib.WrapT );
}

/* RGBA bytes are stored as given, the upload converts them to RGB565 */
static mesa_format
mystRGBA8( GLenum format, GLenum type )
{
   return format == GL_RGBA && type == GL_UNSIGNED_BYTE ?
      MESA_FORMAT_RGBA_UNORM8 : MESA_FORMAT_B8G8R8A8_UNORM;
}

static mesa_format
mystChooseTextureFormat( struct gl_context *ctx, GLenum target,
                         GLint internalFormat, GLenum format, GLenum type )
{
   mystContextPtr mmesa = MYST_CONTEXT(ctx);
   const GLboolean do32bpt =
       ( mmesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_32 );
   const GLboolean force16bpt =
       ( mmesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_FORCE_16 );

   /* The engine samples RGB565 and ARGB1555, the upload converts others */
   switch ( internalFormat ) {
   case 4:
   case GL_RGBA:
   case GL_COMPRESSED_RGBA:
      switch ( type ) {
      case GL_UNSIGNED_SHORT_5_5_5_1:
      case GL_UNSIGNED_SHORT_1_5_5_5_REV:
	 return MESA_FORMAT_B5G5R5A1_UNORM;
      case GL_UNSIGNED_SHORT_4_4_4_4:
      case GL_UNSIGNED_SHORT_4_4_4_4_REV:
	 return MESA_FORMAT_B4G4R4A4_UNORM;
      default:
	 /* the engine samples RGB565 + key anyway, no 4444 to pack */
	 return mystRGBA8( format, type );
      }

   case 3:
   case GL_RGB:
   case GL_COMPRESSED_RGB:
      switch ( type ) {
      case GL_UNSIGNED_SHORT_4_4_4_4:
      case GL_UNSIGNED_SHORT_4_4_4_4_REV:
	 return MESA_FORMAT_B4G4R4A4_UNORM;
      case GL_UNSIGNED_SHORT_5_5_5_1:
      case GL_UNSIGNED_SHORT_1_5_5_5_REV:
	 return MESA_FORMAT_B5G5R5A1_UNORM;
      case GL_UNSIGNED_SHORT_5_6_5:
      case GL_UNSIGNED_SHORT_5_6_5_REV:
	 return MESA_FORMAT_B5G6R5_UNORM;
      default:
	 return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G6R5_UNORM;
      }

   case GL_RGBA8:
   case GL_RGB10_A2:
   case GL_RGBA12:
   case GL_RGBA16:
      return !force16bpt ?
	  mystRGBA8( format, type ) : MESA_FORMAT_B4G4R4A4_UNORM;

   case GL_RGBA4:
   case GL_RGBA2:
      return MESA_FORMAT_B4G4R4A4_UNORM;

   case GL_RGB5_A1:
      return MESA_FORMAT_B5G5R5A1_UNORM;

   case GL_RGB8:
   case GL_RGB10:
   case GL_RGB12:
   case GL_RGB16:
      return !force16bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G6R5_UNORM;

   case GL_RGB5:
   case GL_RGB4:
   case GL_R3_G3_B2:
      return MESA_FORMAT_B5G6R5_UNORM;

   /* Luminance and intensity expand to gray, the alpha only matters
    * for software rasterization
    */
   case 1:
   case GL_LUMINANCE:
   case GL_LUMINANCE4:
   case GL_LUMINANCE8:
   case GL_LUMINANCE12:
   case GL_LUMINANCE16:
   case GL_COMPRESSED_LUMINANCE:
      return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G6R5_UNORM;

   default:
      return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;
   }
}

static struct gl_texture_object *
mystNewTextureObject( struct gl_context *ctx, GLuint name, GLenum target )
{
   mystTextureObjectPtr t = CALLOC_STRUCT( myst_texture_object );

   if ( t == NULL )
      return NULL;

   _mesa_initialize_texture_object( ctx, &t->base, name, target );
   t->dirty = GL_TRUE;
   mystSetTexSampler( t, &t->base.Sampler );
   return &t->base;
}

void
mystDestroyTexObj( mystContextPtr mmesa, mystTextureObjectPtr t )
{
   if ( mmesa && mmesa->CurrentTexObj == t ) {
      mmesa->CurrentTexObj = NULL;
      mmesa->tex_bo = NULL;
      mmesa->tex_lod = GL_FALSE;
      mmesa->tex_enabled = GL_FALSE;
   }

   /* Pending submissions hold their own reference */
   mystTexBoPut( mmesa, &t->bo );
   mystTexBoPut( mmesa, &t->key_bo );
   t->key_valid = GL_FALSE;
   free( t->levels );
   t->levels = NULL;
   t->allocLevels = 0;
   t->validLevels = 0;
}

static void mystDeleteTexture( struct gl_context *ctx,
                               struct gl_texture_object *tObj )
{
   mystContextPtr mmesa = MYST_CONTEXT( ctx );

   FLUSH_BATCH( mmesa );
   mystDestroyTexObj( mmesa, myst_tex_obj( tObj ) );
   _mesa_delete_texture_object( ctx, tObj );
}

/* Every write to a texture image goes through here, the video memory
 * copy is refreshed before the texture is used next.
 */
static void
mystMapTextureImage( struct gl_context *ctx, struct gl_texture_image *texImage,
                     GLuint slice, GLuint x, GLuint y, GLuint w, GLuint h,
                     GLbitfield mode, GLubyte **map, GLint *stride )
{
   if (mode & GL_MAP_WRITE_BIT) {
      myst_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
      MYST_CONTEXT(ctx)->NewGLState |= _NEW_TEXTURE;
   }

   _swrast_map_teximage( ctx, texImage, slice, x, y, w, h, mode, map, stride );
}

static GLboolean
mystAllocTextureImageBuffer( struct gl_context *ctx,
                             struct gl_texture_image *texImage )
{
   myst_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
   MYST_CONTEXT(ctx)->NewGLState |= _NEW_TEXTURE;

   return _swrast_alloc_texture_image_buffer( ctx, texImage );
}

void
mystInitTextureFuncs( struct dd_function_table *functions )
{
   functions->ChooseTextureFormat	= mystChooseTextureFormat;
   functions->NewTextureObject		= mystNewTextureObject;
   functions->DeleteTexture		= mystDeleteTexture;
   functions->MapTextureImage		= mystMapTextureImage;
   functions->AllocTextureImageBuffer	= mystAllocTextureImageBuffer;
   functions->GenerateMipmap		= _mesa_generate_mipmap;
}
