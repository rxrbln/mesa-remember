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
 * \file gamma_tex.c
 * Texture objects of the GLINT driver.
 */

#include "main/mtypes.h"
#include "main/colormac.h"
#include "main/macros.h"
#include "main/mipmap.h"
#include "main/texformat.h"
#include "main/texobj.h"
#include "main/teximage.h"
#include "util/u_endian.h"
#include "util/u_memory.h"
#include "swrast/swrast.h"

#include "gamma_context.h"
#include "gamma_tris.h"

/* Texels are sent as alpha | blue << 8 | green << 16 | red << 24 */
static mesa_format
gammaChooseTextureFormat( struct gl_context *ctx, GLenum target,
			  GLint internalFormat, GLenum format, GLenum type )
{
   switch (internalFormat) {
   case GL_DEPTH_COMPONENT:
   case GL_DEPTH_COMPONENT16:
   case GL_DEPTH_COMPONENT24:
   case GL_DEPTH_COMPONENT32:
      return _mesa_choose_tex_format( ctx, target, internalFormat,
				      format, type );
   default:
      return UTIL_ARCH_LITTLE_ENDIAN ? MESA_FORMAT_A8B8G8R8_UNORM
				     : MESA_FORMAT_R8G8B8A8_UNORM;
   }
}

static struct gl_texture_object *
gammaNewTextureObject( struct gl_context *ctx, GLuint name, GLenum target )
{
   gammaTextureObjectPtr t = CALLOC_STRUCT( gamma_texture_object );

   if (!t)
      return NULL;

   _mesa_initialize_texture_object( ctx, &t->base, name, target );
   list_inithead( &t->lru );

   t->TextureFormat = (TF_LittleEndian | TF_ColorOrder_RGB |
		       TF_Compnents_4 | TF_OutputFmt_Texel);
   t->TextureFilterMode = TextureFilterModeEnable;
   t->dirty = GL_TRUE;

   return &t->base;
}

void gammaDestroyTexObj( gammaContextPtr gmesa, gammaTextureObjectPtr t )
{
   gammaScreenPtr screen = gmesa->gammaScreen;

   if (t == gmesa->CurrentTexObj)
      gmesa->CurrentTexObj = NULL;

   simple_mtx_lock( &screen->tex_lock );
   list_delinit( &t->lru );
   simple_mtx_unlock( &screen->tex_lock );

   /* Pending submissions hold their own reference */
   gamma_bo_reference( &t->bo, NULL );
}

static void gammaDeleteTexture( struct gl_context *ctx,
				struct gl_texture_object *tObj )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);

   FLUSH_BATCH( gmesa );
   gammaDestroyTexObj( gmesa, gamma_tex_obj( tObj ) );
   _mesa_delete_texture_object( ctx, tObj );
}

static void gammaTexEnv( struct gl_context *ctx, GLenum target,
			 GLenum pname, const GLfloat *param )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);
   const struct gl_fixedfunc_texture_unit *texUnit =
      &ctx->Texture.FixedFuncUnit[ctx->Texture.CurrentUnit];

   if (pname == GL_TEXTURE_ENV_COLOR) {
      GLubyte c[4];

      CLAMPED_FLOAT_TO_UBYTE(c[0], texUnit->EnvColor[0]);
      CLAMPED_FLOAT_TO_UBYTE(c[1], texUnit->EnvColor[1]);
      CLAMPED_FLOAT_TO_UBYTE(c[2], texUnit->EnvColor[2]);
      CLAMPED_FLOAT_TO_UBYTE(c[3], texUnit->EnvColor[3]);

      /* Packing as computed by the DRI1 driver */
      FLUSH_BATCH( gmesa );
      gmesa->TextureEnvColor = PACK_COLOR_8888( c[3], c[0], c[1], c[2] );
      gmesa->dirty |= GAMMA_UPLOAD_TEX0;
   }
}

/* Every write to a texture image goes through here, the LB copy is
 * refreshed before the texture is used next.
 */
static void
gammaMapTextureImage( struct gl_context *ctx, struct gl_texture_image *texImage,
		      GLuint slice, GLuint x, GLuint y, GLuint w, GLuint h,
		      GLbitfield mode, GLubyte **map, GLint *stride )
{
   if (mode & GL_MAP_WRITE_BIT) {
      gamma_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
      GAMMA_CONTEXT(ctx)->NewGLState |= _NEW_TEXTURE_OBJECT;
   }

   _swrast_map_teximage( ctx, texImage, slice, x, y, w, h, mode, map, stride );
}

static GLboolean
gammaAllocTextureImageBuffer( struct gl_context *ctx,
			      struct gl_texture_image *texImage )
{
   gamma_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
   GAMMA_CONTEXT(ctx)->NewGLState |= _NEW_TEXTURE_OBJECT;

   return _swrast_alloc_texture_image_buffer( ctx, texImage );
}

void gammaInitTextureFuncs( struct dd_function_table *functions )
{
   functions->ChooseTextureFormat	= gammaChooseTextureFormat;
   functions->NewTextureObject		= gammaNewTextureObject;
   functions->DeleteTexture		= gammaDeleteTexture;
   functions->TexEnv			= gammaTexEnv;
   functions->MapTextureImage		= gammaMapTextureImage;
   functions->AllocTextureImageBuffer	= gammaAllocTextureImageBuffer;
   functions->GenerateMipmap		= _mesa_generate_mipmap;
}
