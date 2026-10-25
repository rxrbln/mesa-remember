/**************************************************************************

Copyright 2003 Eric Anholt
Copyright 2026 René Rebe <rene@exactco.de>
All Rights Reserved.

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
on the rights to use, copy, modify, merge, publish, distribute, sub
license, and/or sell copies of the Software, and to permit persons to whom
the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice (including the next
paragraph) shall be included in all copies or substantial portions of the
Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
ERIC ANHOLT BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN
AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *    Eric Anholt <anholt@FreeBSD.org>
 */

#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/formats.h"
#include "main/macros.h"
#include "main/mipmap.h"
#include "main/texformat.h"
#include "main/teximage.h"
#include "main/texobj.h"
#include "swrast/swrast.h"
#include "util/u_memory.h"

#include "sis_context.h"
#include "sis_ioctl.h"
#include "sis_swap.h"
#include "sis_tex.h"

/**
 * Release the buffer object of a texture and drop it from the units.
 */
void
sisDestroyTexObj( sisContextPtr smesa, sisTexObjPtr t )
{
   unsigned i;

   if (smesa != NULL) {
      for (i = 0; i < SIS_MAX_TEXTURES; i++) {
	 if (t == smesa->tex[i].obj)
	    smesa->tex[i].obj = NULL;
      }
   }

   /* Pending submissions hold their own reference */
   sis_bo_reference( &t->bo, NULL );
}

/**
 * Copy one mipmap level from the system memory image into the buffer
 * object, rows at the pitch of the hardware layout.
 */
static void
sisUploadLevel( sisContextPtr smesa, sisTexObjPtr t, GLubyte *map,
		GLint hwlevel )
{
   struct gl_context *ctx = &smesa->glCtx;
   const int level = hwlevel + t->firstLevel;
   struct gl_texture_image *texImage = t->base.Image[0][level];
   GLubyte *src, *dst;
   GLint srcStride, row, rowBytes;
   unsigned elem;

   if (texImage == NULL)
      return;

   rowBytes = _mesa_format_row_stride( texImage->TexFormat, texImage->Width );
   elem = sis_format_elem_size( texImage->TexFormat );

   ctx->Driver.MapTextureImage( ctx, texImage, 0, 0, 0,
				texImage->Width, texImage->Height,
				GL_MAP_READ_BIT, &src, &srcStride );
   if (!src)
      return;

   dst = map + t->offsets[hwlevel];
   for (row = 0; row < (GLint) texImage->Height; row++) {
      sis_copy_swapped( dst, src, rowBytes, elem );
      dst += t->pitches[hwlevel];
      src += srcStride;
   }

   ctx->Driver.UnmapTextureImage( ctx, texImage, 0 );
}

/**
 * Make sure the texture images are current in their buffer object.
 *
 * A buffer object still in use by the GPU is replaced instead of waiting
 * for it to become idle.  All levels are uploaded at once.
 */
int
sisUploadTexImages( sisContextPtr smesa, sisTexObjPtr t )
{
   const int numLevels = t->lastLevel - t->firstLevel + 1;
   GLubyte *map;
   int i;

   if (t == NULL || t->totalSize == 0)
      return -1;

   if (t->bo && !t->dirty && t->bo->size >= t->totalSize)
      return 0;

   if (!t->bo || t->bo->size < t->totalSize ||
       sis_cmdbuf_references( &smesa->cmdbuf, t->bo ) ||
       sis_bo_busy( t->bo )) {
      struct sis_bo *bo = sis_bo_create( &smesa->sisScreen->bom,
					 ALIGN( t->totalSize, 4096 ),
					 SIS_GEM_DOMAIN_VRAM );
      if (!bo)
	 return -1;

      sis_bo_reference( &t->bo, NULL );
      t->bo = bo;
   }

   map = sis_bo_map( t->bo );
   if (!map)
      return -1;

   for (i = 0; i < numLevels; i++)
      sisUploadLevel( smesa, t, map, i );

   t->dirty = GL_FALSE;
   return 0;
}

static mesa_format
sisChooseTextureFormat( struct gl_context *ctx, GLenum target,
			GLint internalFormat, GLenum format, GLenum type )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);

   const GLboolean do32bpt =
       (smesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_32);
   const GLboolean force16bpt =
       (smesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_FORCE_16);

   switch ( internalFormat ) {
   case 4:
   case GL_RGBA:
   case GL_COMPRESSED_RGBA:
      switch ( type ) {
      case GL_UNSIGNED_INT_10_10_10_2:
      case GL_UNSIGNED_INT_2_10_10_10_REV:
	 return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G5R5A1_UNORM;
      case GL_UNSIGNED_SHORT_4_4_4_4:
      case GL_UNSIGNED_SHORT_4_4_4_4_REV:
	 return MESA_FORMAT_B4G4R4A4_UNORM;
      case GL_UNSIGNED_SHORT_5_5_5_1:
      case GL_UNSIGNED_SHORT_1_5_5_5_REV:
	 return MESA_FORMAT_B5G5R5A1_UNORM;
      default:
         return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;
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
   case GL_RGBA12:
   case GL_RGBA16:
      return !force16bpt ?
	  MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;

   case GL_RGB10_A2:
      return !force16bpt ?
	  MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G5R5A1_UNORM;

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
      return MESA_FORMAT_B5G6R5_UNORM;

   case GL_R3_G3_B2:
      return MESA_FORMAT_B2G3R3_UNORM;

   case GL_ALPHA:
   case GL_ALPHA4:
   case GL_ALPHA8:
   case GL_ALPHA12:
   case GL_ALPHA16:
   case GL_COMPRESSED_ALPHA:
      /* The 6326 has no alpha and intensity formats, AL88 holds them */
      return smesa->is6326 ? MESA_FORMAT_LA_UNORM8 : MESA_FORMAT_A_UNORM8;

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
      return smesa->is6326 ? MESA_FORMAT_LA_UNORM8 : MESA_FORMAT_I_UNORM8;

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

static struct gl_texture_object *
sisNewTextureObject( struct gl_context *ctx, GLuint name, GLenum target )
{
   sisTexObjPtr t = CALLOC_STRUCT( sis_tex_obj );

   if (t == NULL)
      return NULL;

   _mesa_initialize_texture_object( ctx, &t->base, name, target );
   t->dirty = GL_TRUE;
   return &t->base;
}

static void
sisDeleteTexture( struct gl_context *ctx, struct gl_texture_object *texObj )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);

   FLUSH_BATCH( smesa );
   sisDestroyTexObj( smesa, sis_tex_obj( texObj ) );

   /* Free mipmap images and the texture object itself */
   _mesa_delete_texture_object( ctx, texObj );
}

/* Every write to a texture image goes through here, the video memory
 * copy is refreshed before the texture is used next.
 */
static void
sisMapTextureImage( struct gl_context *ctx, struct gl_texture_image *texImage,
                    GLuint slice, GLuint x, GLuint y, GLuint w, GLuint h,
                    GLbitfield mode, GLubyte **map, GLint *stride )
{
   if (mode & GL_MAP_WRITE_BIT) {
      sis_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
      SIS_CONTEXT(ctx)->NewGLState |= _NEW_TEXTURE;
   }

   _swrast_map_teximage( ctx, texImage, slice, x, y, w, h, mode, map, stride );
}

static GLboolean
sisAllocTextureImageBuffer( struct gl_context *ctx,
                            struct gl_texture_image *texImage )
{
   sis_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
   SIS_CONTEXT(ctx)->NewGLState |= _NEW_TEXTURE;

   return _swrast_alloc_texture_image_buffer( ctx, texImage );
}

void
sisInitTextureFuncs( struct dd_function_table *functions )
{
   functions->ChooseTextureFormat	= sisChooseTextureFormat;
   functions->NewTextureObject		= sisNewTextureObject;
   functions->DeleteTexture		= sisDeleteTexture;
   functions->MapTextureImage		= sisMapTextureImage;
   functions->AllocTextureImageBuffer	= sisAllocTextureImageBuffer;
   functions->GenerateMipmap		= _mesa_generate_mipmap;
}
