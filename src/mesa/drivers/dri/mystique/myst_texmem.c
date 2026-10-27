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
 * \file myst_texmem.c
 * Texture layout and upload into buffer objects of the Mystique driver.
 */

#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/formats.h"
#include "main/format_unpack.h"
#include "main/macros.h"
#include "main/mtypes.h"
#include "util/u_math.h"

#include "myst_context.h"
#include "myst_ioctl.h"
#include "myst_swap.h"
#include "myst_tex.h"

/* Share of the video memory the texture buffer cache keeps */
#define MYST_BO_CACHE_DIV	4

/* An idle cached buffer object of the page aligned size, or a new one */
struct myst_bo *
mystTexBoGet( mystContextPtr mmesa, uint64_t size )
{
   GLuint i;

   size = ALIGN( size, 4096 );
   for (i = 0; i < mmesa->bo_cache_n; i++) {
      struct myst_bo *bo = mmesa->bo_cache[i];

      if (bo->size != size || myst_cmdbuf_references( &mmesa->cmdbuf, bo ) ||
	  myst_bo_busy( bo ))
	 continue;
      mmesa->bo_cache[i] = mmesa->bo_cache[--mmesa->bo_cache_n];
      mmesa->bo_cache_bytes -= size;
      return bo;
   }
   return myst_bo_create( &mmesa->mystScreen->bom, size, MGA_GEM_DOMAIN_VRAM );
}

/* Hand a texture buffer object to the cache, the oldest ones leave it */
void
mystTexBoPut( mystContextPtr mmesa, struct myst_bo **pbo )
{
   const uint64_t limit = mmesa->mystScreen->vram_avail / MYST_BO_CACHE_DIV;
   struct myst_bo *bo = *pbo;

   *pbo = NULL;
   if (!bo)
      return;
   if (!mmesa || bo->size > limit) {
      myst_bo_unref( bo );
      return;
   }
   while (mmesa->bo_cache_n &&
	  mmesa->bo_cache_bytes + bo->size > limit) {
      mmesa->bo_cache_bytes -= mmesa->bo_cache[0]->size;
      myst_bo_unref( mmesa->bo_cache[0] );
      memmove( mmesa->bo_cache, mmesa->bo_cache + 1,
	       --mmesa->bo_cache_n * sizeof(*mmesa->bo_cache) );
   }
   if (mmesa->bo_cache_n == mmesa->bo_cache_max) {
      GLuint max = MAX2( 2 * mmesa->bo_cache_max, 16 );
      struct myst_bo **c = realloc( mmesa->bo_cache, max * sizeof(*c) );

      if (!c) {
	 myst_bo_unref( bo );
	 return;
      }
      mmesa->bo_cache = c;
      mmesa->bo_cache_max = max;
   }
   mmesa->bo_cache[mmesa->bo_cache_n++] = bo;
   mmesa->bo_cache_bytes += bo->size;
}

void
mystTexBoCacheFini( mystContextPtr mmesa )
{
   while (mmesa->bo_cache_n)
      myst_bo_unref( mmesa->bo_cache[--mmesa->bo_cache_n] );
   free( mmesa->bo_cache );
   mmesa->bo_cache = NULL;
   mmesa->bo_cache_max = 0;
   mmesa->bo_cache_bytes = 0;
}

/* TEXORG takes 32 byte aligned addresses */
#define MYST_TEX_ALIGN	64

static GLboolean mystRowAlphaBinary( mesa_format format, const GLubyte *row,
				     GLuint w );
static GLboolean mystTexDirect( mesa_format format );
static GLboolean mystBytesRGBA( mesa_format format, GLuint o[4] );

/**
 * Copy a level image into its 2^log2w x 2^log2h texels with a pitch of
 * 2^pitch_log2 texels.  The padding of images not a power of two repeats
 * the image when wrapping and the edge texels otherwise.
 */
static GLboolean
mystUploadLevel( mystContextPtr mmesa, struct gl_texture_image *texImage,
		 GLubyte *dst, const struct myst_tex_level *l, GLboolean repeat )
{
   struct gl_context *ctx = &mmesa->glCtx;
   const unsigned swap = mmesa->mystScreen->aperture_swap;
   const GLuint w = texImage->Width, h = texImage->Height;
   const GLuint pw = 1u << l->log2w, ph = 1u << l->log2h;
   const GLboolean direct = mystTexDirect( texImage->TexFormat );
   const GLuint pitch = 2u << l->pitch_log2;
   GLuint x, y, sy, staged = ~0u;
   GLubyte *src, *row = NULL, *buf = NULL;
   GLubyte (*rgba)[4] = NULL;
   GLint srcStride;
   GLuint o[4];
   const GLboolean bytes = mystBytesRGBA( texImage->TexFormat, o );

   /* Other formats are converted to RGB565 row by row */
   if (w < pw || !direct) {
      buf = calloc( 1, pitch );
      if (!buf)
	 return GL_FALSE;
   }
   if (!direct && !bytes) {
      rgba = malloc( w * 4 );
      if (!rgba) {
	 free( buf );
	 return GL_FALSE;
      }
   }

   ctx->Driver.MapTextureImage( ctx, texImage, 0, 0, 0, w, h,
				GL_MAP_READ_BIT, &src, &srcStride );
   if (!src) {
      free( buf );
      free( rgba );
      return GL_FALSE;
   }

   /* Rows of at least 8 texels, the swap units stay inside */
   for ( y = 0 ; y < ph ; y++ ) {
      sy = repeat ? y % h : MIN2( y, h - 1 );
      if (sy != staged) {
	 row = src + sy * srcStride;
	 if (y < h && !mystRowAlphaBinary( texImage->TexFormat, row, w ))
	    mmesa->tex_alpha_binary = GL_FALSE;
	 if (buf) {
	    GLushort *d = (GLushort *) buf;

	    if (direct) {
	       memcpy( buf, row, w * 2 );
	    } else if (bytes) {
	       for ( x = 0 ; x < w ; x++ )
		  d[x] = ((row[4 * x + o[0]] >> 3) << 11) |
			 ((row[4 * x + o[1]] >> 2) << 5) | (row[4 * x + o[2]] >> 3);
	    } else {
	       _mesa_unpack_ubyte_rgba_row( texImage->TexFormat, w, row, rgba );
	       for ( x = 0 ; x < w ; x++ )
		  d[x] = ((rgba[x][0] >> 3) << 11) | ((rgba[x][1] >> 2) << 5) |
			 (rgba[x][2] >> 3);
	    }
	    for ( x = w ; x < pw ; x++ )
	       d[x] = d[repeat ? x % w : w - 1];
	    row = buf;
	 }
	 staged = sy;
      }
      myst_copy_swapped( dst + y * pitch, row, MIN2( pitch, pw * 2 ), 2, swap );
   }

   ctx->Driver.UnmapTextureImage( ctx, texImage, 0 );
   free( buf );
   free( rgba );
   return GL_TRUE;
}

/* Alpha of every texel of a row 0 or 1 */
static GLboolean
mystRowAlphaBinary( mesa_format format, const GLubyte *row, GLuint w )
{
   GLuint x, o[4];

   if (mystBytesRGBA( format, o )) {
      for (x = 0; x < w; x++)
	 if (row[4 * x + o[3]] && row[4 * x + o[3]] != 0xff)
	    return GL_FALSE;
      return GL_TRUE;
   }

   switch (format) {
   case MESA_FORMAT_B4G4R4A4_UNORM:
      for (x = 0; x < w; x++) {
	 const GLuint a = row[2 * x + 1] >> 4;

	 if (a && a != 0xf)
	    return GL_FALSE;
      }
      return GL_TRUE;
   default:
      return GL_TRUE;
   }
}

/* Byte offsets of R, G, B and A of the 32 bit formats converted inline */
static GLboolean
mystBytesRGBA( mesa_format format, GLuint o[4] )
{
   static const GLuint rgba[4] = { 0, 1, 2, 3 };
#if UTIL_ARCH_LITTLE_ENDIAN
   static const GLuint bgra[4] = { 2, 1, 0, 3 };
#else
   static const GLuint bgra[4] = { 1, 2, 3, 0 };
#endif

   if (format == MESA_FORMAT_RGBA_UNORM8)
      memcpy( o, rgba, sizeof(rgba) );
   else if (format == MESA_FORMAT_B8G8R8A8_UNORM)
      memcpy( o, bgra, sizeof(bgra) );
   else
      return GL_FALSE;
   return GL_TRUE;
}

/* The engine samples RGB565, ARGB1555 (and palettes): the HAL's texture
 * formats for 051a/051b, tformat 4 and 6 do not decode as ARGB4444 and
 * ARGB8888 (measured).  Other formats are stored converted to RGB565, the
 * alpha only matters to the engine through the keyed copy.
 */
static GLboolean
mystTexDirect( mesa_format format )
{
   return format == MESA_FORMAT_B5G6R5_UNORM ||
	  format == MESA_FORMAT_B5G5R5A1_UNORM;
}

static GLuint
mystTexFormat( mesa_format format )
{
   return format == MESA_FORMAT_B5G5R5A1_UNORM ? MYST_TC_TW15 : MYST_TC_TW16;
}

/* Room for nr level entries */
static GLboolean
mystAllocLevels( mystTextureObjectPtr t, GLuint nr )
{
   struct myst_tex_level *levels;

   if (nr <= t->allocLevels)
      return GL_TRUE;

   levels = realloc( t->levels, nr * sizeof(*levels) );
   if (!levels)
      return GL_FALSE;
   memset( levels + t->allocLevels, 0,
	   (nr - t->allocLevels) * sizeof(*levels) );
   t->levels = levels;
   t->allocLevels = nr;
   return GL_TRUE;
}

/**
 * Lay out the levels the filter samples one after the other and make sure
 * the buffer object holds them.  A buffer object still in use by the GPU
 * is replaced instead of waiting for it.  Returns GL_FALSE if the texture
 * needs software.
 */
GLboolean
mystSetupTexture( mystContextPtr mmesa, mystTextureObjectPtr t,
		  const struct gl_sampler_object *samp )
{
   struct gl_texture_object *tObj = &t->base;
   const GLint first = tObj->Attrib.BaseLevel;
   struct gl_texture_image *img = tObj->Image[0][first];
   GLuint bytes, fmt, nr, i, offset = 0;
   GLboolean repeat;
   GLubyte *map;

   if (!img)
      return GL_FALSE;

   fmt = mystTexFormat( img->TexFormat );

   mystSetTexSampler( t, samp );
   if (t->fallback)
      return GL_FALSE;
   repeat = (t->texctl & (MYST_TC_CLAMPU | MYST_TC_CLAMPV)) !=
	    (MYST_TC_CLAMPU | MYST_TC_CLAMPV);

   /* Mesa only binds textures complete for the filter */
   nr = mystMipmapFilter( samp->Attrib.MinFilter ) ?
	MAX2( tObj->_MaxLevel - first, 0 ) + 1 : 1;
   if (!mystAllocLevels( t, nr ))
      return GL_FALSE;

   if (t->firstLevel != first || nr > t->validLevels)
      t->dirty = GL_TRUE;

   bytes = 2;
   for (i = 0; i < nr; i++) {
      const struct gl_texture_image *li = tObj->Image[0][first + i];
      struct myst_tex_level *l = &t->levels[i];
      GLuint log2w, log2h, pitch_log2;

      if (!li || !li->Width || !li->Height || li->Border ||
	  li->TexFormat != img->TexFormat)
	 return GL_FALSE;

      log2w = util_logbase2_ceil( li->Width );
      log2h = util_logbase2_ceil( li->Height );
      pitch_log2 = MAX2( log2w, 3 );
      if (pitch_log2 > MYST_MAX_TEXTURE_LEVEL || log2h > 11)
	 return GL_FALSE;

      /* The engine wraps at the power of two size */
      if (repeat && (!util_is_power_of_two_nonzero( li->Width ) ||
		     !util_is_power_of_two_nonzero( li->Height )))
	 return GL_FALSE;

      if (l->offset != offset || l->log2w != log2w || l->log2h != log2h ||
	  l->width != li->Width || l->height != li->Height)
	 t->dirty = GL_TRUE;

      l->offset = offset;
      l->log2w = log2w;
      l->log2h = log2h;
      l->pitch_log2 = pitch_log2;
      l->width = li->Width;
      l->height = li->Height;
      offset += ALIGN( (bytes << pitch_log2) << log2h, MYST_TEX_ALIGN );
   }

   t->firstLevel = first;
   t->numLevels = nr;
   t->totalSize = offset;
   t->texctl = (t->texctl & (MYST_TC_CLAMPU | MYST_TC_CLAMPV)) | fmt |
	       MYST_TC_TAKEY;

   if ( t->bo && !t->dirty && t->bo->size >= t->totalSize )
      return GL_TRUE;

   if ( !t->bo || t->bo->size < t->totalSize ||
	myst_cmdbuf_references( &mmesa->cmdbuf, t->bo ) ||
	myst_bo_busy( t->bo ) ) {
      struct myst_bo *bo = mystTexBoGet( mmesa, t->totalSize );

      if ( !bo )
	 return GL_FALSE;

      mystTexBoPut( mmesa, &t->bo );
      t->bo = bo;
   }

   map = myst_bo_map( t->bo );
   if ( !map )
      return GL_FALSE;

   if (MYST_DEBUG & DEBUG_VERBOSE_TEXTURE)
      fprintf(stderr, "%s: %ux%u, %u levels, %u bytes\n", __func__,
	      img->Width, img->Height, nr, t->totalSize);

   t->validLevels = 0;
   t->key_valid = GL_FALSE;
   mmesa->tex_alpha_binary = GL_TRUE;
   for (i = 0; i < nr; i++) {
      if (!mystUploadLevel( mmesa, tObj->Image[0][first + i],
			    map + t->levels[i].offset, &t->levels[i], repeat ))
	 return GL_FALSE;
   }
   t->alpha_binary = mmesa->tex_alpha_binary;
   t->validLevels = nr;
   t->dirty = GL_FALSE;
   return GL_TRUE;
}

static GLboolean
mystAlphaPasses( GLenum func, GLfloat a, GLfloat ref )
{
   switch (func) {
   case GL_NEVER:
      return GL_FALSE;
   case GL_LESS:
      return a < ref;
   case GL_EQUAL:
      return a == ref;
   case GL_LEQUAL:
      return a <= ref;
   case GL_GREATER:
      return a > ref;
   case GL_NOTEQUAL:
      return a != ref;
   case GL_GEQUAL:
      return a >= ref;
   default:
      return GL_TRUE;
   }
}

/* Lightmap key planes of a texel: darkness in eighths, plane n drawn for
 * bit 2 - n (patterns of 1/2, 1/4, 1/8 coverage), all four at full darkness
 */
static GLuint
mystLightmapPlanes( const GLubyte *c, GLboolean inv )
{
   const GLuint lum = (c[0] * 77 + c[1] * 150 + c[2] * 29) >> 8;
   const GLuint k = ((inv ? lum : 255 - lum) * 8 + 127) / 255;

   return k >= 8 ? 0xf : ((k & 4) >> 2) | (k & 2) | ((k & 1) << 2);
}

/* One level as ARGB1555, the alpha bit the predicate of the texel alpha,
 * RGB white for alpha textures (their color is the fragment's); lightmap
 * keys write black texels into planes plane_size bytes apart
 */
static GLboolean
mystUploadKeyLevel( mystContextPtr mmesa, struct gl_texture_image *texImage,
		    GLubyte *dst, const struct myst_tex_level *l,
		    GLboolean repeat, GLenum func, GLfloat ref,
		    GLuint plane_size, GLuint *plane_mask )
{
   struct gl_context *ctx = &mmesa->glCtx;
   const unsigned swap = mmesa->mystScreen->aperture_swap;
   const GLuint w = texImage->Width, h = texImage->Height;
   const GLuint pw = 1u << l->log2w, ph = 1u << l->log2h;
   const GLuint pitch = 2u << l->pitch_log2;
   const GLboolean white = texImage->_BaseFormat == GL_ALPHA;
   const GLboolean lightmap = func == MYST_KEY_LIGHTMAP ||
			      func == MYST_KEY_LIGHTMAP_INV;
   const GLuint planes = lightmap ? MYST_LIGHTMAP_PLANES : 1;
   GLubyte (*rgba)[4];
   GLushort *row;
   GLuint p;
   GLubyte *src;
   GLint srcStride;
   GLuint x, y, sy, staged = ~0u;

   rgba = malloc( w * 4 );
   row = calloc( planes, pitch );
   if (!rgba || !row) {
      free( rgba );
      free( row );
      return GL_FALSE;
   }

   ctx->Driver.MapTextureImage( ctx, texImage, 0, 0, 0, w, h,
				GL_MAP_READ_BIT, &src, &srcStride );
   if (!src) {
      free( rgba );
      free( row );
      return GL_FALSE;
   }

   for ( y = 0 ; y < ph ; y++ ) {
      sy = repeat ? y % h : MIN2( y, h - 1 );
      if (sy != staged) {
	 _mesa_unpack_ubyte_rgba_row( texImage->TexFormat, w,
				      src + sy * srcStride, rgba );
	 for ( x = 0 ; x < pw && lightmap ; x++ ) {
	    const GLuint m = mystLightmapPlanes( rgba[repeat ? x % w : MIN2( x, w - 1 )],
						 func == MYST_KEY_LIGHTMAP_INV );

	    *plane_mask |= m;
	    for (p = 0; p < planes; p++)
	       row[p * pitch / 2 + x] = ((m >> p) & 1) << 15;
	 }
	 for ( x = 0 ; x < pw && !lightmap ; x++ ) {
	    const GLubyte *c = rgba[repeat ? x % w : MIN2( x, w - 1 )];
	    const GLuint key = func == MYST_KEY_COLOR ?
			       MAX3( c[0], c[1], c[2] ) >= ref * 255.0f :
			       func == MYST_KEY_CONTRAST ?
			       fabsf( MAX3( c[0], c[1], c[2] ) - 127.5f ) >=
			       ref * 255.0f :
			       mystAlphaPasses( func, c[3] / 255.0f, ref );

	    row[x] = white ? (key << 15) | 0x7fff :
		     (key << 15) | ((c[0] >> 3) << 10) | ((c[1] >> 3) << 5) |
		     (c[2] >> 3);
	 }
	 staged = sy;
      }
      for (p = 0; p < planes; p++)
	 myst_copy_swapped( dst + p * plane_size + y * pitch, row + p * pitch / 2,
			    MIN2( pitch, pw * 2 ), 2, swap );
   }

   ctx->Driver.UnmapTextureImage( ctx, texImage, 0 );
   free( rgba );
   free( row );
   return GL_TRUE;
}

/**
 * Make sure the keyed copy of a laid out texture holds the alpha
 * predicate (func, ref), uploading all its levels when it changed.
 */
GLboolean
mystSetupKeyTexture( mystContextPtr mmesa, mystTextureObjectPtr t,
		     GLenum func, GLfloat ref )
{
   struct gl_texture_object *tObj = &t->base;
   const GLboolean repeat = (t->texctl & (MYST_TC_CLAMPU | MYST_TC_CLAMPV)) !=
			    (MYST_TC_CLAMPU | MYST_TC_CLAMPV);
   const GLuint planes = func == MYST_KEY_LIGHTMAP || func == MYST_KEY_LIGHTMAP_INV ?
			 MYST_LIGHTMAP_PLANES : 1;
   GLuint i, size = 0, mask = 0;
   GLubyte *map;

   for (i = 0; i < t->numLevels; i++) {
      t->levels[i].key_offset = size;
      size += ALIGN( (2u << t->levels[i].pitch_log2) << t->levels[i].log2h,
		     MYST_TEX_ALIGN );
   }

   if (t->key_valid && t->key_bo && t->key_size == size &&
       t->key_func == func && t->key_ref == ref)
      return GL_TRUE;

   t->key_plane_size = size;
   if ( !t->key_bo || t->key_bo->size < size * planes ||
	myst_cmdbuf_references( &mmesa->cmdbuf, t->key_bo ) ||
	myst_bo_busy( t->key_bo ) ) {
      struct myst_bo *bo = mystTexBoGet( mmesa, size * planes );

      if ( !bo )
	 return GL_FALSE;

      mystTexBoPut( mmesa, &t->key_bo );
      t->key_bo = bo;
   }

   map = myst_bo_map( t->key_bo );
   if ( !map )
      return GL_FALSE;

   t->key_valid = GL_FALSE;
   for (i = 0; i < t->numLevels; i++) {
      if (!mystUploadKeyLevel( mmesa, tObj->Image[0][t->firstLevel + i],
			       map + t->levels[i].key_offset, &t->levels[i],
			       repeat, func, ref, size, &mask ))
	 return GL_FALSE;
   }
   t->key_plane_mask = mask;
   t->key_size = size;
   t->key_func = func;
   t->key_ref = ref;
   t->key_valid = GL_TRUE;
   return GL_TRUE;
}
