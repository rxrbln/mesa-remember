/*
 * Author: Max Lingua <sunmax@libero.it>
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * Texture objects of the DRI2 port.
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

#include "s3v_context.h"
#include "s3v_ioctl.h"
#include "s3v_tex.h"

static void
s3vSetTexWrapping( s3vTextureObjectPtr t, GLenum swrap, GLenum twrap )
{
   const GLboolean srep = swrap == GL_REPEAT, trep = twrap == GL_REPEAT;
   const GLboolean sclamp = swrap == GL_CLAMP || swrap == GL_CLAMP_TO_EDGE ||
			    swrap == GL_CLAMP_TO_BORDER;
   const GLboolean tclamp = twrap == GL_CLAMP || twrap == GL_CLAMP_TO_EDGE ||
			    twrap == GL_CLAMP_TO_BORDER;

   /* One wrap bit covers both coordinates */
   t->cmd &= ~S3VIRGE_CMD_TEX_WRAP;
   if (srep && trep)
      t->cmd |= S3VIRGE_CMD_TEX_WRAP;
   t->fallback = !((srep && trep) || (sclamp && tclamp));
}

/* One filter for the base level, mipmap filters select it per primitive */
static void
s3vSetTexFilter( s3vTextureObjectPtr t, GLenum minf, GLenum magf )
{
   const GLboolean nearest = magf == GL_NEAREST &&
      (minf == GL_NEAREST || minf == GL_NEAREST_MIPMAP_NEAREST ||
       minf == GL_NEAREST_MIPMAP_LINEAR);

   t->cmd &= ~S3VIRGE_CMD_FILTER_MASK;
   t->cmd |= nearest ? S3VIRGE_CMD_FILTER_NEAREST : S3VIRGE_CMD_FILTER_LINEAR;
}

void
s3vSetTexSampler( s3vTextureObjectPtr t, const struct gl_sampler_object *samp )
{
   s3vSetTexWrapping( t, samp->Attrib.WrapS, samp->Attrib.WrapT );
   s3vSetTexFilter( t, samp->Attrib.MinFilter, samp->Attrib.MagFilter );
}

static mesa_format
s3vChooseTextureFormat( struct gl_context *ctx, GLenum target,
                        GLint internalFormat, GLenum format, GLenum type )
{
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);
   const GLboolean do32bpt =
       ( vmesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_32 );
   const GLboolean force16bpt =
       ( vmesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_FORCE_16 );
   (void) format;

   /* The engine samples ARGB8888, ARGB4444 and ARGB1555 */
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
	 return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;
      }

   case 3:
   case GL_RGB:
   case GL_COMPRESSED_RGB:
   case GL_RGB5:
   case GL_RGB4:
   case GL_R3_G3_B2:
      return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G5R5A1_UNORM;

   case GL_RGBA8:
   case GL_RGB10_A2:
   case GL_RGBA12:
   case GL_RGBA16:
      return !force16bpt ?
	  MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;

   case GL_RGB8:
   case GL_RGB10:
   case GL_RGB12:
   case GL_RGB16:
      return !force16bpt ?
	  MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G5R5A1_UNORM;

   case GL_RGB5_A1:
      return MESA_FORMAT_B5G5R5A1_UNORM;

   case GL_RGBA4:
   case GL_RGBA2:
   default:
      return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;
   }
}

static struct gl_texture_object *
s3vNewTextureObject( struct gl_context *ctx, GLuint name, GLenum target )
{
   s3vTextureObjectPtr t = CALLOC_STRUCT( s3v_texture_object );

   if ( t == NULL )
      return NULL;

   _mesa_initialize_texture_object( ctx, &t->base, name, target );
   t->dirty = GL_TRUE;
   s3vSetTexSampler( t, &t->base.Sampler );
   return &t->base;
}

void
s3vDestroyTexObj( s3vContextPtr vmesa, s3vTextureObjectPtr t )
{
   if ( vmesa && vmesa->CurrentTexObj == t ) {
      vmesa->CurrentTexObj = NULL;
      vmesa->tex_bo = NULL;
      vmesa->tex_lod = GL_FALSE;
   }

   /* Pending submissions hold their own reference */
   s3v_bo_reference( &t->bo, NULL );
   free( t->levels );
   t->levels = NULL;
   t->allocLevels = 0;
   t->validLevels = 0;
}

static void s3vDeleteTexture( struct gl_context *ctx,
                              struct gl_texture_object *tObj )
{
   s3vContextPtr vmesa = S3V_CONTEXT( ctx );

   FLUSH_BATCH( vmesa );
   s3vDestroyTexObj( vmesa, s3v_tex_obj( tObj ) );
   _mesa_delete_texture_object( ctx, tObj );
}

/* Every write to a texture image goes through here, the video memory
 * copy is refreshed before the texture is used next.
 */
static void
s3vMapTextureImage( struct gl_context *ctx, struct gl_texture_image *texImage,
                    GLuint slice, GLuint x, GLuint y, GLuint w, GLuint h,
                    GLbitfield mode, GLubyte **map, GLint *stride )
{
   if (mode & GL_MAP_WRITE_BIT) {
      s3v_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
      S3V_CONTEXT(ctx)->NewGLState |= _NEW_TEXTURE;
   }

   _swrast_map_teximage( ctx, texImage, slice, x, y, w, h, mode, map, stride );
}

static GLboolean
s3vAllocTextureImageBuffer( struct gl_context *ctx,
                            struct gl_texture_image *texImage )
{
   s3v_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
   S3V_CONTEXT(ctx)->NewGLState |= _NEW_TEXTURE;

   return _swrast_alloc_texture_image_buffer( ctx, texImage );
}

void
s3vInitTextureFuncs( struct dd_function_table *functions )
{
   functions->ChooseTextureFormat	= s3vChooseTextureFormat;
   functions->NewTextureObject		= s3vNewTextureObject;
   functions->DeleteTexture		= s3vDeleteTexture;
   functions->MapTextureImage		= s3vMapTextureImage;
   functions->AllocTextureImageBuffer	= s3vAllocTextureImageBuffer;
   functions->GenerateMipmap		= _mesa_generate_mipmap;
}
