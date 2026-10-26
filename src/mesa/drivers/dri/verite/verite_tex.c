/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright 2026 René Rebe <rene@exactco.de>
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

#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/enums.h"
#include "main/formats.h"
#include "main/format_unpack.h"
#include "main/macros.h"
#include "main/mipmap.h"
#include "main/samplerobj.h"
#include "main/texformat.h"
#include "main/texobj.h"
#include "main/teximage.h"
#include "main/texstore.h"
#include "drivers/common/meta.h"
#include "swrast/swrast.h"
#include "util/u_memory.h"

#include "verite_context.h"
#include "verite_ioctl.h"
#include "verite_tex.h"
#include "verite_tris.h"
#include "verite_swap.h"


/* ================================================================
 * Texel formats
 */

/*
 * Hardware format of a texture image: the packed formats of the engine
 * are stored as they are, everything else is converted to 565, 4444 or
 * 8888 (alpha as white with alpha, luminance and intensity replicated).
 * Returns 0 for images the engine can not texture from.
 */
static GLuint veriteHwTexFormat( const veriteContextPtr vmesa,
				 const struct gl_texture_image *image,
				 GLboolean *direct )
{
   const GLboolean wide = vmesa->cpp == 4;

   *direct = GL_TRUE;
   switch ( image->TexFormat ) {
   case MESA_FORMAT_B5G6R5_UNORM:	return VERITE_FMT_RGB565;
   case MESA_FORMAT_B4G4R4A4_UNORM:	return VERITE_FMT_ARGB4444;
   case MESA_FORMAT_B5G5R5A1_UNORM:	return VERITE_FMT_ARGB1555;
   case MESA_FORMAT_B8G8R8A8_UNORM:	return VERITE_FMT_ARGB8888;
   case MESA_FORMAT_B2G3R3_UNORM:	return VERITE_FMT_RGB332;
   default:
      break;
   }

   *direct = GL_FALSE;
   if ( _mesa_is_format_compressed( image->TexFormat ) ||
	_mesa_is_format_integer( image->TexFormat ) )
      return 0;

   switch ( image->_BaseFormat ) {
   case GL_ALPHA:
   case GL_LUMINANCE_ALPHA:
   case GL_INTENSITY:
   case GL_RGBA:
      return wide ? VERITE_FMT_ARGB8888 : VERITE_FMT_ARGB4444;
   case GL_LUMINANCE:
   case GL_RED:
   case GL_RG:
   case GL_RGB:
      return wide ? VERITE_FMT_ARGB8888 : VERITE_FMT_RGB565;
   default:
      return 0;
   }
}

static GLuint veriteHwTexCpp( GLuint format )
{
   switch ( format ) {
   case VERITE_FMT_RGB332:	return 1;
   case VERITE_FMT_ARGB8888:	return 4;
   default:			return 2;
   }
}

/* One row of RGBA bytes as host native hardware texels */
static void veritePackTexRow( GLuint format, GLenum base, GLuint n,
			      GLubyte (*rgba)[4], GLubyte *dst )
{
   GLuint i;

   for ( i = 0 ; i < n ; i++ ) {
      GLubyte *c = rgba[i];

      if ( base == GL_ALPHA )
	 c[0] = c[1] = c[2] = 0xff;
      else if ( base != GL_LUMINANCE_ALPHA && base != GL_INTENSITY &&
		base != GL_RGBA )
	 c[3] = 0xff;

      switch ( format ) {
      case VERITE_FMT_ARGB8888: {
	 const GLuint v = ((GLuint) c[3] << 24) | (c[0] << 16) | (c[1] << 8) | c[2];
	 memcpy( dst + 4 * i, &v, 4 );
	 break;
      }
      case VERITE_FMT_ARGB4444: {
	 const GLushort v = ((c[3] & 0xf0) << 8) | ((c[0] & 0xf0) << 4) |
			    (c[1] & 0xf0) | (c[2] >> 4);
	 memcpy( dst + 2 * i, &v, 2 );
	 break;
      }
      default: {
	 const GLushort v = ((c[0] & 0xf8) << 8) | ((c[1] & 0xfc) << 3) |
			    (c[2] >> 3);
	 memcpy( dst + 2 * i, &v, 2 );
	 break;
      }
      }
   }
}

/* ================================================================
 * Video memory copy of the selected level
 */

/* Destroy hardware state associated with texture `t'. */
void veriteDestroyTexObj( veriteContextPtr vmesa, veriteTexObjPtr t )
{
   if ( vmesa != NULL && t == vmesa->CurrentTexObj )
      vmesa->CurrentTexObj = NULL;

   /* Pending submissions hold their own reference */
   verite_bo_reference( &t->bo, NULL );
   t->level = -1;
   t->stale = GL_FALSE;
}

/*
 * Bring the system memory image up to date with a level the engine wrote
 * (glCopyTexSubImage blits).  Only direct formats are blit targets.
 */
static void veriteTexDownload( veriteContextPtr vmesa, veriteTexObjPtr t )
{
   struct gl_context *ctx = &vmesa->glCtx;
   const struct verite_perm *perm = verite_perm_down( vmesa->veriteScreen, t->cpp );
   struct gl_texture_image *image;
   GLubyte *map, *dst, *row;
   GLint stride;
   GLuint rowBytes, y;

   GLuint pitch;

   if ( !t->stale || !t->bo || t->level < 0 )
      return;
   t->stale = GL_FALSE;

   image = t->base.Image[0][t->level];
   if ( !image )
      return;
   pitch = t->levelPitch[t->level];

   veriteWaitBo( vmesa, t->bo, GL_FALSE );
   map = verite_bo_map( t->bo );
   row = malloc( pitch );
   if ( !map || !row ) {
      free( row );
      return;
   }
   map += t->levelOffset[t->level];

   _swrast_map_teximage( ctx, image, 0, 0, 0, image->Width, image->Height,
			 GL_MAP_WRITE_BIT, &dst, &stride );
   if ( dst ) {
      rowBytes = image->Width * t->cpp;
      for ( y = 0 ; y < image->Height ; y++ ) {
	 verite_copy_perm( row, map + y * pitch, ALIGN( rowBytes, 4 ), perm );
	 memcpy( dst + (GLint) y * stride, row, rowBytes );
      }
      _swrast_unmap_teximage( ctx, image, 0 );
   }
   free( row );
}

/*
 * Copy the level into its buffer object in the hardware format and the
 * byte order of the CPU view of video memory.  A buffer object still in
 * use by the engine is replaced instead of waiting for it.
 */
static GLboolean veriteTexUpload( veriteContextPtr vmesa, veriteTexObjPtr t )
{
   struct gl_context *ctx = &vmesa->glCtx;
   const struct verite_perm *perm = verite_perm_up( vmesa->veriteScreen, t->cpp );
   const struct gl_texture_image *base = t->base.Image[0][t->firstLevel];
   GLubyte *map, *staging = NULL, *dst;
   GLubyte (*rgba)[4] = NULL;
   GLint level;

   if ( !t->bo || t->bo->size < t->size ||
	verite_cmdbuf_references( &vmesa->cmdbuf, t->bo ) ||
	verite_bo_busy( t->bo ) ) {
      struct verite_bo *bo = verite_bo_create( &vmesa->veriteScreen->bom,
					       ALIGN( t->size, 4096 ),
					       VERITE_GEM_DOMAIN_VRAM );
      if ( !bo )
	 return GL_FALSE;
      verite_bo_reference( &t->bo, NULL );
      t->bo = bo;
   }

   map = verite_bo_map( t->bo );
   if ( !map )
      return GL_FALSE;

   if ( VERITE_DEBUG & DEBUG_VERBOSE_API )
      fprintf( stderr, "%s: levels %d..%d, %u bytes\n", __func__,
	       t->firstLevel, t->lastLevel, t->size );

   /* Rows are built host native, then swapped as whole words */
   if ( perm->kind != VERITE_PERM_IDENTITY ) {
      staging = calloc( 1, t->size );
      if ( !staging )
	 return GL_FALSE;
   }
   if ( !t->direct ) {
      rgba = malloc( base->Width * sizeof(*rgba) );
      if ( !rgba ) {
	 free( staging );
	 return GL_FALSE;
      }
   }

   dst = staging ? staging : map;
   for ( level = t->firstLevel ; level <= t->lastLevel ; level++ ) {
      struct gl_texture_image *image = t->base.Image[0][level];
      const GLuint rowBytes = image->Width * t->cpp;
      const GLuint pitch = t->levelPitch[level];
      GLubyte *lvl = dst + t->levelOffset[level];
      GLubyte *src;
      GLint srcStride;
      GLuint y;

      _swrast_map_teximage( ctx, image, 0, 0, 0, image->Width, image->Height,
			    GL_MAP_READ_BIT, &src, &srcStride );
      if ( !src ) {
	 free( rgba );
	 free( staging );
	 return GL_FALSE;
      }
      for ( y = 0 ; y < image->Height ; y++ ) {
	 const GLubyte *s = src + (GLint) y * srcStride;
	 GLubyte *d = lvl + y * pitch;

	 if ( t->direct ) {
	    memcpy( d, s, rowBytes );
	 } else {
	    _mesa_unpack_ubyte_rgba_row( image->TexFormat, image->Width, s, rgba );
	    veritePackTexRow( t->hwFormat, image->_BaseFormat, image->Width, rgba, d );
	 }
      }
      _swrast_unmap_teximage( ctx, image, 0 );
   }

   if ( staging )
      verite_copy_perm( map, staging, t->size, perm );

   free( rgba );
   free( staging );
   t->dirty = GL_FALSE;
   return GL_TRUE;
}

/**
 * Lay out and upload the levels first..last of the texture and select
 * `first' for the engine.  Returns GL_FALSE if the engine can not texture
 * from it.
 */
GLboolean veriteSetTexImages( veriteContextPtr vmesa, veriteTexObjPtr t,
			      GLint first, GLint last )
{
   GLuint offs[MAX_TEXTURE_LEVELS], pits[MAX_TEXTURE_LEVELS];
   GLuint format = 0, cpp = 0, size = 0;
   GLboolean direct = GL_FALSE;
   GLboolean changed;
   GLint level;

   if ( first < 0 || last < first || last >= MAX_TEXTURE_LEVELS )
      return GL_FALSE;

   changed = t->firstLevel != first || t->lastLevel != last;
   for ( level = first ; level <= last ; level++ ) {
      struct gl_texture_image *image = t->base.Image[0][level];
      GLboolean ldirect;
      GLuint lformat, pitch;

      if ( !image || image->Border ||
	   image->WidthLog2 > VERITE_TEX_MAX_LOG2 ||
	   image->HeightLog2 > VERITE_TEX_MAX_LOG2 ||
	   image->Width != 1u << image->WidthLog2 ||
	   image->Height != 1u << image->HeightLog2 )
	 return GL_FALSE;

      lformat = veriteHwTexFormat( vmesa, image, &ldirect );
      if ( !lformat || (level > first && lformat != format) )
	 return GL_FALSE;
      if ( level == first ) {
	 format = lformat;
	 direct = ldirect;
	 cpp = veriteHwTexCpp( format );
      }
      pitch = verite_encodable_pitch( image->Width * cpp );
      if ( !pitch )
	 return GL_FALSE;

      size = ALIGN( size, 32 );
      changed |= t->levelOffset[level] != size || t->levelPitch[level] != pitch;
      offs[level] = size;
      pits[level] = pitch;
      size += pitch * image->Height;
   }

   if ( changed || t->hwFormat != format ) {
      /* The engine wrote into the previous layout, keep its contents */
      veriteTexDownload( vmesa, t );
      t->dirty = GL_TRUE;
   }

   for ( level = first ; level <= last ; level++ ) {
      t->levelOffset[level] = offs[level];
      t->levelPitch[level] = pits[level];
   }
   t->firstLevel = first;
   t->lastLevel = last;
   if ( t->level < first || t->level > last )
      t->level = first;
   t->hwFormat = format;
   t->cpp = cpp;
   t->size = size;
   t->direct = direct;

   if ( t->dirty || !t->bo ) {
      FLUSH_BATCH( vmesa );
      return veriteTexUpload( vmesa, t );
   }
   return GL_TRUE;
}

/* ================================================================
 * Texture state
 */

/* SrcMode clamp bit of a wrap mode, ~0 without hardware */
static GLuint veriteWrapBits( GLenum wrap, GLuint clamp_bit )
{
   switch ( wrap ) {
   case GL_REPEAT:
      return 0;
   case GL_CLAMP:
   case GL_CLAMP_TO_EDGE:
      return clamp_bit;
   default:
      return ~0u;
   }
}

/*
 * Texture environment through the SrcFunc replace, decal and modulate
 * with the vertex colour adjusted:
 *
 *                  REPLACE                    MODULATE     DECAL
 * ALPHA            modulate, vertex A = 1     Cf, AfAt     (undefined)
 * LUMINANCE, RGB   modulate, vertex RGB = 1   CfCt, Af     Ct, Af
 * LUM_ALPHA, INT.  Ct, At                     CfCt, AfAt   (undefined)
 * RGBA             Ct, At                     CfCt, AfAt   Cf(1-At)+CtAt, Af
 *
 * Alpha textures are stored white, colour textures opaque.
 */
static GLboolean veriteUpdateTextureEnv( struct gl_context *ctx, GLenum base,
					 GLuint *func, GLuint *emit )
{
   *emit = 0;
   switch ( ctx->Texture.FixedFuncUnit[0].EnvMode ) {
   case GL_REPLACE:
      if ( base == GL_ALPHA ) {
	 *func = VERITE_SRC_FUNC_MODULATE;
	 *emit = VERITE_EMIT_OPAQUE;
      } else if ( base == GL_LUMINANCE || base == GL_RGB ||
		  base == GL_RED || base == GL_RG ) {
	 *func = VERITE_SRC_FUNC_MODULATE;
	 *emit = VERITE_EMIT_WHITE;
      } else {
	 *func = VERITE_SRC_FUNC_REPLACE;
      }
      return GL_TRUE;
   case GL_MODULATE:
      *func = VERITE_SRC_FUNC_MODULATE;
      return GL_TRUE;
   case GL_DECAL:
      *func = VERITE_SRC_FUNC_DECAL;
      return GL_TRUE;
   default:
      return GL_FALSE;
   }
}

static void veriteUpdateTextureUnit( struct gl_context *ctx )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   struct gl_texture_object *tObj = ctx->Texture.Unit[0]._Current;
   const struct gl_sampler_object *samp;
   const struct gl_texture_image *image;
   veriteTexObjPtr t;
   GLuint func, emit, wrap_s, wrap_t, mode;

   if ( !tObj || (tObj->Target != GL_TEXTURE_1D &&
		  tObj->Target != GL_TEXTURE_2D) ) {
      FALLBACK( vmesa, VERITE_FALLBACK_TEXTURE, GL_TRUE );
      return;
   }

   t = verite_tex_obj( tObj );
   image = tObj->Image[0][tObj->Attrib.BaseLevel];
   samp = _mesa_get_samplerobj( ctx, 0 );

   wrap_s = veriteWrapBits( samp->Attrib.WrapS, VERITE_SRC_UCLAMP );
   wrap_t = tObj->Target == GL_TEXTURE_1D ? 0 :
	    veriteWrapBits( samp->Attrib.WrapT, VERITE_SRC_VCLAMP );

   if ( !image || wrap_s == ~0u || wrap_t == ~0u ||
	!veriteUpdateTextureEnv( ctx, image->_BaseFormat, &func, &emit ) ) {
      FALLBACK( vmesa, VERITE_FALLBACK_TEXTURE, GL_TRUE );
      return;
   }

   /* No LOD unit: mipmap minification keeps the whole chain resident and
    * selects a level per primitive; other filters use the base level only
    */
   vmesa->tex_mip = samp->Attrib.MinFilter != GL_NEAREST &&
		    samp->Attrib.MinFilter != GL_LINEAR;

   FLUSH_BATCH( vmesa );
   if ( !veriteSetTexImages( vmesa, t, tObj->Attrib.BaseLevel,
			     vmesa->tex_mip ? tObj->_MaxLevel :
					      tObj->Attrib.BaseLevel ) ) {
      FALLBACK( vmesa, VERITE_FALLBACK_TEXTURE, GL_TRUE );
      return;
   }

   mode = func << VERITE_SRC_FUNC_SHIFT | wrap_s | wrap_t;
   if ( samp->Attrib.MagFilter == GL_LINEAR )
      mode |= VERITE_SRC_FILTER;

   /* Within level filtering per selected level (trilinear becomes
    * bilinear in the nearest level)
    */
   vmesa->tex_mag_linear = samp->Attrib.MagFilter == GL_LINEAR ?
			   VERITE_SRC_FILTER : 0;
   vmesa->tex_min_linear = samp->Attrib.MinFilter == GL_LINEAR ||
			   samp->Attrib.MinFilter == GL_LINEAR_MIPMAP_NEAREST ||
			   samp->Attrib.MinFilter == GL_LINEAR_MIPMAP_LINEAR ?
			   VERITE_SRC_FILTER : 0;
   vmesa->tex_base_w = (GLfloat) image->Width;
   vmesa->tex_base_h = (GLfloat) image->Height;
   vmesa->tex_min_lod = samp->Attrib.MinLod;
   vmesa->tex_max_lod = MIN2( samp->Attrib.MaxLod,
			      (GLfloat) (t->lastLevel - t->firstLevel) );

   vmesa->CurrentTexObj = t;
   vmesa->src_mode = mode;
   vmesa->emit_tex = emit;
   vmesa->dirty |= VERITE_UPLOAD_TEXTURE;
}


/* Update the hardware texture state */
void veriteUpdateTextureState( struct gl_context *ctx )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   const GLbitfield enabled = ctx->Texture._EnabledCoordUnits;

   if ( VERITE_DEBUG & DEBUG_VERBOSE_API )
      fprintf( stderr, "%s( %p ) en=0x%x\n", __func__, (void *) ctx, enabled );

   FALLBACK( vmesa, VERITE_FALLBACK_TEXTURE, GL_FALSE );

   if ( vmesa->CurrentTexObj || !(enabled & 1) ) {
      vmesa->CurrentTexObj = NULL;
      vmesa->src_mode = 0;
      vmesa->emit_tex = 0;
      vmesa->dirty |= VERITE_UPLOAD_TEXTURE;
   }

   /* One texture unit */
   if ( enabled & ~1 ) {
      FALLBACK( vmesa, VERITE_FALLBACK_TEXTURE, GL_TRUE );
      return;
   }

   if ( enabled & 1 )
      veriteUpdateTextureUnit( ctx );
}


/* ================================================================
 * Device Driver API texture functions
 */

/* Called by the _mesa_store_teximage[123]d() functions; formats without
 * an engine counterpart are converted at upload
 */
static mesa_format
veriteChooseTextureFormat( struct gl_context *ctx, GLenum target,
			   GLint internalFormat, GLenum format, GLenum type )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   const GLboolean do32bpt = vmesa->cpp == 4;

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

static void veriteDDTexEnv( struct gl_context *ctx, GLenum target,
			    GLenum pname, const GLfloat *param )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);

   if ( VERITE_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "%s( %s )\n",
	       __func__, _mesa_enum_to_string( pname ) );
   }

   switch ( pname ) {
   case GL_TEXTURE_ENV_MODE:
      FLUSH_BATCH( vmesa );
      vmesa->new_state |= VERITE_NEW_TEXTURE | VERITE_NEW_ALPHA;
      break;

   default:
      return;
   }
}

static void veriteDDDeleteTexture( struct gl_context *ctx,
				   struct gl_texture_object *tObj )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);

   FLUSH_BATCH( vmesa );
   veriteDestroyTexObj( vmesa, verite_tex_obj( tObj ) );
   vmesa->new_state |= VERITE_NEW_TEXTURE;

   /* Free mipmap images and the texture object itself */
   _mesa_delete_texture_object(ctx, tObj);
}

/**
 * Allocate a new texture object.
 * Called via ctx->Driver.NewTextureObject.
 */
static struct gl_texture_object *
veriteNewTextureObject( struct gl_context *ctx, GLuint name, GLenum target )
{
   veriteTexObjPtr t = CALLOC_STRUCT( verite_texture_object );

   if ( t == NULL )
      return NULL;

   _mesa_initialize_texture_object( ctx, &t->base, name, target );
   t->level = -1;
   t->dirty = GL_TRUE;

   return &t->base;
}

/* Every access to a texture image goes through here: a level the engine
 * wrote is read back first, written images are uploaded again before the
 * texture is used next
 */
static void
veriteMapTextureImage( struct gl_context *ctx, struct gl_texture_image *texImage,
		       GLuint slice, GLuint x, GLuint y, GLuint w, GLuint h,
		       GLbitfield mode, GLubyte **map, GLint *stride )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   veriteTexObjPtr t = verite_tex_obj(texImage->TexObject);

   if ( t->stale && texImage->Face == 0 && (GLint) texImage->Level == t->level )
      veriteTexDownload( vmesa, t );

   if ( mode & GL_MAP_WRITE_BIT ) {
      t->dirty = GL_TRUE;
      vmesa->new_state |= VERITE_NEW_TEXTURE;
   }

   _swrast_map_teximage( ctx, texImage, slice, x, y, w, h, mode, map, stride );
}

static GLboolean
veriteAllocTextureImageBuffer( struct gl_context *ctx,
			       struct gl_texture_image *texImage )
{
   veriteTexObjPtr t = verite_tex_obj(texImage->TexObject);

   /* New contents replace what the engine wrote */
   if ( texImage->Face == 0 && (GLint) texImage->Level == t->level )
      t->stale = GL_FALSE;
   t->dirty = GL_TRUE;
   VERITE_CONTEXT(ctx)->new_state |= VERITE_NEW_TEXTURE;

   return _swrast_alloc_texture_image_buffer( ctx, texImage );
}

/*
 * glCopyTexSubImage from a window system colour buffer of the same format
 * into the level in video memory, one blit per row for the vertical flip
 * (window buffers are stored top to bottom, textures bottom to top).
 */
static GLboolean
veriteTryCopyTexSubImage( struct gl_context *ctx, GLuint dims,
			  struct gl_texture_image *texImage,
			  GLint xoffset, GLint yoffset, GLint slice,
			  struct gl_renderbuffer *rb, GLint x, GLint y,
			  GLsizei width, GLsizei height )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   veriteTexObjPtr t = verite_tex_obj(texImage->TexObject);
   struct verite_renderbuffer *vrb = verite_renderbuffer(rb);
   GLint r, top;

   if ( dims > 2 || slice != 0 || texImage->Face != 0 ||
	(t->base.Target != GL_TEXTURE_1D && t->base.Target != GL_TEXTURE_2D) ||
	rb->ClassID != VERITE_RB_CLASS || !veriteSurfaceOk( vrb ) ||
	rb->Format != texImage->TexFormat || ctx->_ImageTransferState ||
	x < 0 || y < 0 || xoffset < 0 || yoffset < 0 ||
	x + width > (GLint) rb->Width || y + height > (GLint) rb->Height )
      return GL_FALSE;

   if ( width <= 0 || height <= 0 )
      return GL_TRUE;

   veritePrepareRender( vmesa );
   if ( !veriteSetTexImages( vmesa, t, texImage->Level, texImage->Level ) ||
	!t->direct || t->cpp != vrb->cpp ||
	(GLuint) (xoffset + width) * t->cpp > t->levelPitch[texImage->Level] ||
	(GLuint) (yoffset + height) > texImage->Height )
      return GL_FALSE;
   t->level = texImage->Level;

   top = rb->Height - y - 1;
   for ( r = 0 ; r < height ; r++ )
      if ( !veriteBlitBo( vmesa, t->cpp, vrb->bo, vrb->offset, vrb->pitch,
			  x, top - r, t->bo, t->levelOffset[t->level],
			  t->levelPitch[t->level],
			  xoffset, yoffset + r, width, 1 ) ) {
	 /* Rows already copied are kept, the rest in software */
	 if ( r == 0 )
	    return GL_FALSE;
	 t->stale = GL_TRUE;
	 veriteTexDownload( vmesa, t );
	 _mesa_meta_CopyTexSubImage( ctx, dims, texImage, xoffset, yoffset + r,
				     slice, rb, x, y + r, width, height - r );
	 return GL_TRUE;
      }

   t->stale = GL_TRUE;
   return GL_TRUE;
}

static void
veriteCopyTexSubImage( struct gl_context *ctx, GLuint dims,
		       struct gl_texture_image *texImage,
		       GLint xoffset, GLint yoffset, GLint slice,
		       struct gl_renderbuffer *rb, GLint x, GLint y,
		       GLsizei width, GLsizei height )
{
   if ( !veriteTryCopyTexSubImage( ctx, dims, texImage, xoffset, yoffset,
				   slice, rb, x, y, width, height ) )
      _mesa_meta_CopyTexSubImage( ctx, dims, texImage, xoffset, yoffset,
				  slice, rb, x, y, width, height );
}

void veriteInitTextureFuncs( struct dd_function_table *functions )
{
   functions->TexEnv			= veriteDDTexEnv;
   functions->ChooseTextureFormat	= veriteChooseTextureFormat;
   functions->NewTextureObject		= veriteNewTextureObject;
   functions->DeleteTexture		= veriteDDDeleteTexture;
   functions->MapTextureImage		= veriteMapTextureImage;
   functions->AllocTextureImageBuffer	= veriteAllocTextureImageBuffer;
   functions->CopyTexSubImage		= veriteCopyTexSubImage;
   functions->GenerateMipmap		= _mesa_generate_mipmap;
}
