/**************************************************************************

Copyright 1999, 2000 ATI Technologies Inc. and Precision Insight, Inc.,
                                               Cedar Park, Texas.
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
ATI, PRECISION INSIGHT AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Gareth Hughes <gareth@valinux.com>
 *   Kevin E. Martin <martin@valinux.com>
 *   Brian Paul <brianp@valinux.com>
 */

#include "r128_context.h"
#include "r128_ioctl.h"
#include "r128_tex.h"

#include "main/enums.h"
#include "main/mipmap.h"
#include "main/samplerobj.h"
#include "main/texstore.h"
#include "main/teximage.h"
#include "main/texobj.h"
#include "main/texformat.h"
#include "main/macros.h"
#include "swrast/swrast.h"
#include "drivers/common/meta.h"
#include "util/u_memory.h"


/**
 * Set the texture wrap modes.  The border color mode implements GL_CLAMP,
 * which samples the border color with linear filtering only; with nearest
 * filtering GL_CLAMP equals GL_CLAMP_TO_EDGE.  GL_CLAMP_TO_BORDER needs
 * the software rasterizer.
 *
 * \param t Texture object whose wrap modes are to be set
 * \param swrap Wrap mode for the \a s texture coordinate
 * \param twrap Wrap mode for the \a t texture coordinate
 * \param nearest Minification and magnification sample the nearest texel
 */
static void r128SetTexWrap( r128TexObjPtr t, GLenum swrap, GLenum twrap,
			    GLboolean nearest )
{
   t->setup.tex_cntl &= ~(R128_TEX_CLAMP_S_MASK | R128_TEX_CLAMP_T_MASK);

   switch ( swrap ) {
   case GL_CLAMP:
      t->setup.tex_cntl |= nearest ? R128_TEX_CLAMP_S_CLAMP :
				     R128_TEX_CLAMP_S_BORDER_COLOR;
      break;
   case GL_CLAMP_TO_EDGE:
      t->setup.tex_cntl |= R128_TEX_CLAMP_S_CLAMP;
      break;
   case GL_REPEAT:
      t->setup.tex_cntl |= R128_TEX_CLAMP_S_WRAP;
      break;
   case GL_MIRRORED_REPEAT:
      t->setup.tex_cntl |= R128_TEX_CLAMP_S_MIRROR;
      break;
   }

   switch ( twrap ) {
   case GL_CLAMP:
      t->setup.tex_cntl |= nearest ? R128_TEX_CLAMP_T_CLAMP :
				     R128_TEX_CLAMP_T_BORDER_COLOR;
      break;
   case GL_CLAMP_TO_EDGE:
      t->setup.tex_cntl |= R128_TEX_CLAMP_T_CLAMP;
      break;
   case GL_REPEAT:
      t->setup.tex_cntl |= R128_TEX_CLAMP_T_WRAP;
      break;
   case GL_MIRRORED_REPEAT:
      t->setup.tex_cntl |= R128_TEX_CLAMP_T_MIRROR;
      break;
   }
}

static void r128SetTexFilter( r128TexObjPtr t, GLenum minf, GLenum magf )
{
   t->setup.tex_cntl &= ~(R128_MIN_BLEND_MASK | R128_MAG_BLEND_MASK);

   switch ( minf ) {
   case GL_NEAREST:
      t->setup.tex_cntl |= R128_MIN_BLEND_NEAREST;
      break;
   case GL_LINEAR:
      t->setup.tex_cntl |= R128_MIN_BLEND_LINEAR;
      break;
   case GL_NEAREST_MIPMAP_NEAREST:
      t->setup.tex_cntl |= R128_MIN_BLEND_MIPNEAREST;
      break;
   case GL_LINEAR_MIPMAP_NEAREST:
      t->setup.tex_cntl |= R128_MIN_BLEND_MIPLINEAR;
      break;
   case GL_NEAREST_MIPMAP_LINEAR:
      t->setup.tex_cntl |= R128_MIN_BLEND_LINEARMIPNEAREST;
      break;
   case GL_LINEAR_MIPMAP_LINEAR:
      t->setup.tex_cntl |= R128_MIN_BLEND_LINEARMIPLINEAR;
      break;
   }

   switch ( magf ) {
   case GL_NEAREST:
      t->setup.tex_cntl |= R128_MAG_BLEND_NEAREST;
      break;
   case GL_LINEAR:
      t->setup.tex_cntl |= R128_MAG_BLEND_LINEAR;
      break;
   }
}

static void r128SetTexBorderColor( r128TexObjPtr t, const GLfloat color[4] )
{
   GLubyte c[4];
   CLAMPED_FLOAT_TO_UBYTE(c[0], color[0]);
   CLAMPED_FLOAT_TO_UBYTE(c[1], color[1]);
   CLAMPED_FLOAT_TO_UBYTE(c[2], color[2]);
   CLAMPED_FLOAT_TO_UBYTE(c[3], color[3]);
   t->setup.tex_border_color = r128PackColor( 4, c[0], c[1], c[2], c[3] );
}

/**
 * Update the wrap, filter and border state from the sampler in effect for
 * the texture unit.
 */
void r128SetTexSampler( r128TexObjPtr t,
			const struct gl_sampler_object *samp )
{
   const GLenum minf = samp->Attrib.MinFilter;

   /* 1D textures are one row high, GL ignores their t wrap mode */
   r128SetTexWrap( t, samp->Attrib.WrapS,
		   t->base.Target == GL_TEXTURE_1D ? GL_REPEAT :
		   samp->Attrib.WrapT,
		   samp->Attrib.MagFilter == GL_NEAREST &&
		   (minf == GL_NEAREST || minf == GL_NEAREST_MIPMAP_NEAREST ||
		    minf == GL_NEAREST_MIPMAP_LINEAR) );
   r128SetTexFilter( t, samp->Attrib.MinFilter, samp->Attrib.MagFilter );
   r128SetTexBorderColor( t, samp->Attrib.state.border_color.f );
}


/* Called by the _mesa_store_teximage[123]d() functions. */
static mesa_format
r128ChooseTextureFormat( struct gl_context *ctx, GLenum target,
			 GLint internalFormat, GLenum format, GLenum type )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   const GLboolean do32bpt =
       ( rmesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_32 );
   const GLboolean force16bpt =
       ( rmesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_FORCE_16 );
   (void) format;

   switch ( internalFormat ) {
   /* non-sized formats with alpha */
   case GL_INTENSITY:
   case GL_COMPRESSED_INTENSITY:
   case GL_ALPHA:
   case GL_COMPRESSED_ALPHA:
   case 2:
   case GL_LUMINANCE_ALPHA:
   case GL_COMPRESSED_LUMINANCE_ALPHA:
   case 4:
   case GL_RGBA:
   case GL_COMPRESSED_RGBA:
      if (do32bpt)
         return MESA_FORMAT_B8G8R8A8_UNORM;
      else
         return MESA_FORMAT_B4G4R4A4_UNORM;

   /* 16-bit formats with alpha */
   case GL_INTENSITY4:
   case GL_ALPHA4:
   case GL_LUMINANCE4_ALPHA4:
   case GL_RGBA2:
   case GL_RGBA4:
      return MESA_FORMAT_B4G4R4A4_UNORM;

   /* 32-bit formats with alpha */
   case GL_INTENSITY8:
   case GL_INTENSITY12:
   case GL_INTENSITY16:
   case GL_ALPHA8:
   case GL_ALPHA12:
   case GL_ALPHA16:
   case GL_LUMINANCE6_ALPHA2:
   case GL_LUMINANCE8_ALPHA8:
   case GL_LUMINANCE12_ALPHA4:
   case GL_LUMINANCE12_ALPHA12:
   case GL_LUMINANCE16_ALPHA16:
   case GL_RGB5_A1:
   case GL_RGBA8:
   case GL_RGB10_A2:
   case GL_RGBA12:
   case GL_RGBA16:
      if (!force16bpt)
         return MESA_FORMAT_B8G8R8A8_UNORM;
      else
         return MESA_FORMAT_B4G4R4A4_UNORM;

   /* non-sized formats without alpha */
   case 1:
   case GL_LUMINANCE:
   case GL_COMPRESSED_LUMINANCE:
   case 3:
   case GL_RGB:
   case GL_COMPRESSED_RGB:
      if (do32bpt)
         return MESA_FORMAT_B8G8R8A8_UNORM;
      else
         return MESA_FORMAT_B5G6R5_UNORM;

   /* 8-bit format */
   case GL_R3_G3_B2:
      return MESA_FORMAT_B2G3R3_UNORM;

   /* 16-bit formats without alpha */
   case GL_LUMINANCE4:
   case GL_RGB4:
   case GL_RGB5:
      return MESA_FORMAT_B5G6R5_UNORM;

   /* 32-bit formats without alpha */
   case GL_LUMINANCE8:
   case GL_LUMINANCE12:
   case GL_LUMINANCE16:
   case GL_RGB8:
   case GL_RGB10:
   case GL_RGB12:
   case GL_RGB16:
      if (!force16bpt)
         return MESA_FORMAT_B8G8R8A8_UNORM;
      else
         return MESA_FORMAT_B5G6R5_UNORM;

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

static void r128TexEnv( struct gl_context *ctx, GLenum target,
			GLenum pname, const GLfloat *param )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   if ( R128_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "%s( %s )\n",
	       __func__, _mesa_enum_to_string( pname ) );
   }

   switch ( pname ) {
   case GL_TEXTURE_ENV_MODE:
      FLUSH_BATCH( rmesa );
      rmesa->new_state |= R128_NEW_ALPHA | R128_NEW_TEXTURE;
      break;

   default:
      return;
   }
}

static void r128DeleteTexture( struct gl_context *ctx,
			       struct gl_texture_object *tObj )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   FLUSH_BATCH( rmesa );
   r128DestroyTexObj( rmesa, r128_tex_obj( tObj ) );
   rmesa->new_state |= R128_NEW_TEXTURE;

   /* Free mipmap images and the texture object itself */
   _mesa_delete_texture_object(ctx, tObj);
}

/**
 * Allocate a new texture object.
 * Called via ctx->Driver.NewTextureObject.
 */
static struct gl_texture_object *
r128NewTextureObject( struct gl_context *ctx, GLuint name, GLenum target )
{
   r128TexObjPtr t = CALLOC_STRUCT( r128_tex_obj );

   if ( t == NULL )
      return NULL;

   _mesa_initialize_texture_object( ctx, &t->base, name, target );
   r128SetTexSampler( t, &t->base.Sampler );

   return &t->base;
}

static struct gl_texture_image *
r128NewTextureImage( struct gl_context *ctx )
{
   struct r128_tex_image *img = CALLOC_STRUCT( r128_tex_image );

   return img ? &img->base.Base : NULL;
}

static GLboolean
r128AllocTextureImageBuffer( struct gl_context *ctx,
			     struct gl_texture_image *texImage )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   rmesa->new_state |= R128_NEW_TEXTURE;

   if ( !r128TexImageHwStorage( texImage ) )
      return _swrast_alloc_texture_image_buffer( ctx, texImage );
   return r128AllocTexImage( rmesa, r128_tex_image( texImage ) );
}

static void
r128FreeTextureImageBuffer( struct gl_context *ctx,
			    struct gl_texture_image *texImage )
{
   struct r128_tex_image *img = r128_tex_image( texImage );

   if ( img->mt )
      r128FreeTexImage( img );
   else
      _swrast_free_texture_image_buffer( ctx, texImage );
}

static void
r128MapTextureImage( struct gl_context *ctx, struct gl_texture_image *texImage,
		     GLuint slice, GLuint x, GLuint y, GLuint w, GLuint h,
		     GLbitfield mode, GLubyte **map, GLint *stride )
{
   struct r128_tex_image *img = r128_tex_image( texImage );

   if ( img->mt )
      r128MapTexImage( R128_CONTEXT(ctx), img, x, y, w, h, mode, map,
		       stride );
   else
      _swrast_map_teximage( ctx, texImage, slice, x, y, w, h, mode, map,
			    stride );
}

static void
r128UnmapTextureImage( struct gl_context *ctx,
		       struct gl_texture_image *texImage, GLuint slice )
{
   struct r128_tex_image *img = r128_tex_image( texImage );

   if ( img->mt )
      r128UnmapTexImage( R128_CONTEXT(ctx), img );
}

static void
r128CopyTexSubImage( struct gl_context *ctx, GLuint dims,
		     struct gl_texture_image *texImage,
		     GLint xoffset, GLint yoffset, GLint slice,
		     struct gl_renderbuffer *rb, GLint x, GLint y,
		     GLsizei width, GLsizei height )
{
   if ( !r128CopyTexImageBlit( R128_CONTEXT(ctx), r128_tex_image( texImage ),
			       xoffset, yoffset, rb, x, y, width, height ) )
      _mesa_meta_CopyTexSubImage( ctx, dims, texImage, xoffset, yoffset,
				  slice, rb, x, y, width, height );
}

/* The engine draws every level from the one above it, bilinear filtered at
 * half the size like a 2x2 box filter; other formats are filtered on the CPU
 */
static void
r128GenerateMipmap( struct gl_context *ctx, GLenum target,
		    struct gl_texture_object *texObj )
{
   const struct gl_texture_image *base =
      _mesa_select_tex_image( texObj, target, texObj->Attrib.BaseLevel );

   if ( base && r128TexImageHwStorage( base ) &&
	(base->TexFormat == MESA_FORMAT_B5G6R5_UNORM ||
	 base->TexFormat == MESA_FORMAT_B8G8R8A8_UNORM ||
	 base->TexFormat == MESA_FORMAT_B8G8R8X8_UNORM) )
      _mesa_meta_GenerateMipmap( ctx, target, texObj );
   else
      _mesa_generate_mipmap( ctx, target, texObj );
}

void r128InitTextureFuncs( struct dd_function_table *functions )
{
   functions->TexEnv			= r128TexEnv;
   functions->ChooseTextureFormat	= r128ChooseTextureFormat;
   functions->NewTextureObject		= r128NewTextureObject;
   functions->DeleteTexture		= r128DeleteTexture;
   functions->NewTextureImage		= r128NewTextureImage;
   functions->AllocTextureImageBuffer	= r128AllocTextureImageBuffer;
   functions->FreeTextureImageBuffer	= r128FreeTextureImageBuffer;
   functions->MapTextureImage		= r128MapTextureImage;
   functions->UnmapTextureImage		= r128UnmapTextureImage;
   functions->CopyTexSubImage		= r128CopyTexSubImage;
   functions->GenerateMipmap		= r128GenerateMipmap;
}
