/*
 * After the s3v driver by Max Lingua <sunmax@libero.it>.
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

#include "lg_context.h"
#include "lg_ioctl.h"
#include "lg_tex.h"

/* Clamp or repeat per coordinate; GL_CLAMP and the border modes are
 * approximated by clamping to the edge
 */
static void
lgSetTexWrapping( lgTextureObjectPtr t, GLenum swrap, GLenum twrap )
{
   t->repeat_s = swrap == GL_REPEAT;
   t->repeat_t = twrap == GL_REPEAT;
   t->control &= ~(LAGUNA_TEX_CLAMP_U | LAGUNA_TEX_CLAMP_V);
   if (!t->repeat_s)
      t->control |= LAGUNA_TEX_CLAMP_U;
   if (!t->repeat_t)
      t->control |= LAGUNA_TEX_CLAMP_V;
   t->fallback = swrap == GL_MIRRORED_REPEAT || twrap == GL_MIRRORED_REPEAT;
}

/* One filter for the base level, mipmap filters select it per primitive */
static void
lgSetTexFilter( lgTextureObjectPtr t, GLenum minf, GLenum magf )
{
   const GLboolean nearest = magf == GL_NEAREST &&
      (minf == GL_NEAREST || minf == GL_NEAREST_MIPMAP_NEAREST ||
       minf == GL_NEAREST_MIPMAP_LINEAR);

   t->control &= ~LAGUNA_TEX_BILINEAR;
   if (!nearest)
      t->control |= LAGUNA_TEX_BILINEAR;
}

void
lgSetTexSampler( lgTextureObjectPtr t, const struct gl_sampler_object *samp )
{
   lgSetTexWrapping( t, samp->Attrib.WrapS, samp->Attrib.WrapT );
   lgSetTexFilter( t, samp->Attrib.MinFilter, samp->Attrib.MagFilter );
}

static mesa_format
lgChooseTextureFormat( struct gl_context *ctx, GLenum target,
                       GLint internalFormat, GLenum format, GLenum type )
{
   lgContextPtr lmesa = LG_CONTEXT(ctx);
   const GLboolean do32bpt =
       ( lmesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_32 );
   const GLboolean force16bpt =
       ( lmesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_FORCE_16 );
   (void) format;

   /* The engine samples 332, 565, 1555, 4444 and 8888 */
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
      switch ( type ) {
      case GL_UNSIGNED_SHORT_5_6_5:
      case GL_UNSIGNED_SHORT_5_6_5_REV:
	 return MESA_FORMAT_B5G6R5_UNORM;
      default:
	 return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G6R5_UNORM;
      }

   case GL_RGB5:
   case GL_RGB4:
      return MESA_FORMAT_B5G6R5_UNORM;

   case GL_R3_G3_B2:
      return MESA_FORMAT_B2G3R3_UNORM;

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
	  MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G6R5_UNORM;

   case GL_RGB5_A1:
      return MESA_FORMAT_B5G5R5A1_UNORM;

   /* Exact system copies, converted to an engine format on upload */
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

   case GL_ALPHA:
   case GL_ALPHA4:
   case GL_ALPHA8:
   case GL_ALPHA12:
   case GL_ALPHA16:
   case GL_COMPRESSED_ALPHA:
      return MESA_FORMAT_A_UNORM8;

   case GL_INTENSITY:
   case GL_INTENSITY4:
   case GL_INTENSITY8:
   case GL_INTENSITY12:
   case GL_INTENSITY16:
   case GL_COMPRESSED_INTENSITY:
      return MESA_FORMAT_I_UNORM8;

   case GL_RGBA4:
   case GL_RGBA2:
   default:
      return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;
   }
}

static struct gl_texture_object *
lgNewTextureObject( struct gl_context *ctx, GLuint name, GLenum target )
{
   lgTextureObjectPtr t = CALLOC_STRUCT( lg_texture_object );

   if ( t == NULL )
      return NULL;

   _mesa_initialize_texture_object( ctx, &t->base, name, target );
   t->dirty = GL_TRUE;
   lgSetTexSampler( t, &t->base.Sampler );
   return &t->base;
}

void
lgDestroyTexObj( lgContextPtr lmesa, lgTextureObjectPtr t )
{
   if ( lmesa && lmesa->CurrentTexObj == t ) {
      lmesa->CurrentTexObj = NULL;
      lmesa->tex_bo = NULL;
      lmesa->tex_lod = GL_FALSE;
      lmesa->dirty |= LG_UPLOAD_TEXTURE;
   }

   /* Pending submissions hold their own reference */
   if (lmesa)
      lgTexRelease( lmesa, t );
   else
      lg_bo_reference( &t->bo, NULL );
   free( t->levels );
   t->levels = NULL;
   t->allocLevels = 0;
   t->validLevels = 0;
}

static void lgDeleteTexture( struct gl_context *ctx,
                              struct gl_texture_object *tObj )
{
   lgContextPtr lmesa = LG_CONTEXT( ctx );

   FLUSH_BATCH( lmesa );
   lgDestroyTexObj( lmesa, lg_tex_obj( tObj ) );
   _mesa_delete_texture_object( ctx, tObj );
}

/* Every write to a texture image goes through here, the video memory
 * copy is refreshed before the texture is used next.
 */
static void
lgMapTextureImage( struct gl_context *ctx, struct gl_texture_image *texImage,
                    GLuint slice, GLuint x, GLuint y, GLuint w, GLuint h,
                    GLbitfield mode, GLubyte **map, GLint *stride )
{
   if (mode & GL_MAP_WRITE_BIT) {
      lg_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
      lg_tex_obj(texImage->TexObject)->alpha_state = 0;
      LG_CONTEXT(ctx)->NewGLState |= _NEW_TEXTURE;
   }

   _swrast_map_teximage( ctx, texImage, slice, x, y, w, h, mode, map, stride );
}

static GLboolean
lgAllocTextureImageBuffer( struct gl_context *ctx,
                            struct gl_texture_image *texImage )
{
   lg_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
   lg_tex_obj(texImage->TexObject)->alpha_state = 0;
   LG_CONTEXT(ctx)->NewGLState |= _NEW_TEXTURE;

   return _swrast_alloc_texture_image_buffer( ctx, texImage );
}

void
lgInitTextureFuncs( struct dd_function_table *functions )
{
   functions->ChooseTextureFormat	= lgChooseTextureFormat;
   functions->NewTextureObject		= lgNewTextureObject;
   functions->DeleteTexture		= lgDeleteTexture;
   functions->MapTextureImage		= lgMapTextureImage;
   functions->AllocTextureImageBuffer	= lgAllocTextureImageBuffer;
   functions->GenerateMipmap		= _mesa_generate_mipmap;
}
