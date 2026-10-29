/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * Texture memory of the CL-GD5465 DRI2 driver: the levels are tiled
 * rectangles at the global pitch, packed on shelves in a buffer object.
 * After the s3v driver by Max Lingua <sunmax@libero.it>.
 */

#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/formats.h"
#include "main/macros.h"
#include "main/mtypes.h"
#include "util/u_math.h"

#include "lg_context.h"
#include "lg_ioctl.h"
#include "lg_swap.h"
#include "lg_tex.h"

/* Engine texture base: 16 line, 32 byte granularity */
#define LG_TEX_X_ALIGN		32
#define LG_TEX_Y_ALIGN		16

/* Stored size of an image dimension: a power of two of 16 to 512 */
static GLuint
lgStoredCode( GLuint size )
{
   return MAX2( util_logbase2_ceil( size ), LG_MIN_TEXTURE_LEVEL ) -
	  LG_MIN_TEXTURE_LEVEL;
}

/* Colour bits of a format with alpha, for GL_ALPHA textures */
static GLuint
lgRGBMask( mesa_format format )
{
   switch (format) {
   case MESA_FORMAT_B8G8R8A8_UNORM:
      return 0x00ffffff;
   case MESA_FORMAT_B4G4R4A4_UNORM:
      return 0x0fff;
   case MESA_FORMAT_B5G5R5A1_UNORM:
      return 0x7fff;
   default:
      return 0;
   }
}

/**
 * Copy a level image into its stored rectangle.  Power of two images
 * smaller than 16 texels are replicated per texel, other images are padded
 * with the repeated image or the edge texels.
 */
static GLboolean
lgUploadLevel( lgContextPtr lmesa, struct gl_texture_image *texImage,
	       GLubyte *dst, GLuint pitch, const struct lg_tex_level *l,
	       GLboolean repeat_s, GLboolean repeat_t )
{
   struct gl_context *ctx = &lmesa->glCtx;
   const GLuint w = texImage->Width, h = texImage->Height;
   const GLuint sw = 16u << l->wcode, sh = 16u << l->hcode;
   const GLboolean scale_s = util_is_power_of_two_nonzero( w ) && w < sw;
   const GLboolean scale_t = util_is_power_of_two_nonzero( h ) && h < sh;
   /* GL_ALPHA is stored white: MODULATE then keeps the fragment colour */
   const GLuint white = texImage->_BaseFormat == GL_ALPHA ?
			lgRGBMask( texImage->TexFormat ) : 0;
   GLuint bytes, elem, x, y, sy, staged = ~0u;
   GLubyte *src, *row, *buf;
   GLint srcStride;

   bytes = _mesa_get_format_bytes( texImage->TexFormat );
   elem = lg_format_elem_size( texImage->TexFormat );

   buf = malloc( sw * bytes );
   if (!buf)
      return GL_FALSE;

   ctx->Driver.MapTextureImage( ctx, texImage, 0, 0, 0, w, h,
				GL_MAP_READ_BIT, &src, &srcStride );
   if (!src) {
      free( buf );
      return GL_FALSE;
   }

   for ( y = 0 ; y < sh ; y++ ) {
      if (scale_t)
	 sy = y * h / sh;
      else
	 sy = repeat_t ? y % h : MIN2( y, h - 1 );
      if (sy != staged) {
	 row = src + sy * srcStride;
	 for ( x = 0 ; x < sw ; x++ ) {
	    GLuint sx;

	    if (scale_s)
	       sx = x * w / sw;
	    else
	       sx = repeat_s ? x % w : MIN2( x, w - 1 );
	    memcpy( buf + x * bytes, row + sx * bytes, bytes );
	    if (white && bytes == 4)
	       ((GLuint *) buf)[x] |= white;
	    else if (white)
	       ((GLushort *) buf)[x] |= white;
	 }
	 staged = sy;
      }
      lg_copy_swapped( dst + y * pitch, buf, sw * bytes, elem, 0 );
   }

   ctx->Driver.UnmapTextureImage( ctx, texImage, 0 );
   free( buf );
   return GL_TRUE;
}

GLuint
lgTexFormatBits( mesa_format format )
{
   switch (format) {
   case MESA_FORMAT_B8G8R8A8_UNORM:
      return LAGUNA_TEX_FORMAT_ARGB8888;
   case MESA_FORMAT_B4G4R4A4_UNORM:
      return LAGUNA_TEX_FORMAT_ARGB4444;
   case MESA_FORMAT_B5G5R5A1_UNORM:
      return LAGUNA_TEX_FORMAT_ARGB1555;
   case MESA_FORMAT_B5G6R5_UNORM:
      return LAGUNA_TEX_FORMAT_RGB565;
   case MESA_FORMAT_B2G3R3_UNORM:
      return LAGUNA_TEX_FORMAT_RGB332;
   default:
      return ~0u;
   }
}

/* Room for nr level entries */
static GLboolean
lgAllocLevels( lgTextureObjectPtr t, GLuint nr )
{
   struct lg_tex_level *levels;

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

static GLuint
lgGlobalPitch( lgContextPtr lmesa )
{
   struct lg_renderbuffer *rb = lmesa->draw_rb;

   return rb && rb->pitch ? rb->pitch : lmesa->lgScreen->pitch;
}

/**
 * Lay out the levels the filter samples on shelves at the global pitch and
 * make sure the buffer object holds them.  A buffer object still in use by
 * the GPU is replaced instead of waiting for it.  Returns GL_FALSE if the
 * texture needs software.
 */
GLboolean
lgSetupTexture( lgContextPtr lmesa, lgTextureObjectPtr t,
		const struct gl_sampler_object *samp )
{
   struct gl_texture_object *tObj = &t->base;
   const GLint first = tObj->Attrib.BaseLevel;
   struct gl_texture_image *img = tObj->Image[0][first];
   const GLuint pitch = lgGlobalPitch( lmesa );
   GLuint bytes, fmt, nr, i, x = 0, y = 0, shelf = 0;
   GLubyte *map;

   if (!img || !pitch)
      return GL_FALSE;

   fmt = lgTexFormatBits( img->TexFormat );
   if (fmt == ~0u)
      return GL_FALSE;

   lgSetTexSampler( t, samp );
   if (t->fallback)
      return GL_FALSE;

   /* Mesa only binds textures complete for the filter */
   nr = lgMipmapFilter( samp->Attrib.MinFilter ) ?
	MAX2( tObj->_MaxLevel - first, 0 ) + 1 : 1;
   if (!lgAllocLevels( t, nr ))
      return GL_FALSE;

   if (t->firstLevel != first || nr > t->validLevels || t->pitch != pitch)
      t->dirty = GL_TRUE;

   bytes = _mesa_get_format_bytes( img->TexFormat );
   for (i = 0; i < nr; i++) {
      const struct gl_texture_image *li = tObj->Image[0][first + i];
      struct lg_tex_level *l = &t->levels[i];
      GLuint wcode, hcode, row, offset;

      if (!li || !li->Width || !li->Height || li->Border ||
	  li->TexFormat != img->TexFormat)
	 return GL_FALSE;

      wcode = lgStoredCode( li->Width );
      hcode = lgStoredCode( li->Height );
      if (wcode + LG_MIN_TEXTURE_LEVEL > LG_MAX_TEXTURE_LEVEL ||
	  hcode + LG_MIN_TEXTURE_LEVEL > LG_MAX_TEXTURE_LEVEL)
	 return GL_FALSE;

      /* The hardware wraps at the stored size */
      if ((t->repeat_s && !util_is_power_of_two_nonzero( li->Width )) ||
	  (t->repeat_t && !util_is_power_of_two_nonzero( li->Height )))
	 return GL_FALSE;

      row = ALIGN( (16u << wcode) * bytes, LG_TEX_X_ALIGN );
      if (row > pitch)
	 return GL_FALSE;
      if (x + row > pitch) {
	 y += shelf;
	 x = 0;
	 shelf = 0;
      }
      offset = y * pitch + x;
      shelf = MAX2( shelf, ALIGN( 16u << hcode, LG_TEX_Y_ALIGN ) );
      x += row;

      if (l->offset != offset || l->wcode != wcode || l->hcode != hcode ||
	  l->width != li->Width || l->height != li->Height)
	 t->dirty = GL_TRUE;

      l->offset = offset;
      l->wcode = wcode;
      l->hcode = hcode;
      l->width = li->Width;
      l->height = li->Height;
   }

   t->firstLevel = first;
   t->numLevels = nr;
   t->pitch = pitch;
   t->totalSize = (y + shelf) * pitch;
   t->control = (t->control & (LAGUNA_TEX_CLAMP_U | LAGUNA_TEX_CLAMP_V |
			       LAGUNA_TEX_BILINEAR)) | fmt;

   if ( t->bo && !t->dirty && t->bo->size >= t->totalSize )
      return GL_TRUE;

   if ( !t->bo || t->bo->size < t->totalSize ||
	lg_cmdbuf_references( &lmesa->cmdbuf, t->bo ) ||
	lg_bo_busy( t->bo ) ) {
      struct lg_bo *bo = lg_bo_create( &lmesa->lgScreen->bom,
				       ALIGN( t->totalSize, 4096 ),
				       LAGUNA_GEM_DOMAIN_VRAM |
				       LAGUNA_GEM_CREATE_ALIGN32 );
      if ( !bo )
	 return GL_FALSE;

      lg_bo_reference( &t->bo, NULL );
      t->bo = bo;
   }

   map = lg_bo_map( t->bo );
   if ( !map )
      return GL_FALSE;

   if (LG_DEBUG & DEBUG_VERBOSE_TEXTURE)
      fprintf(stderr, "%s: %ux%u, %u levels, %u bytes at pitch %u\n",
	      __func__, img->Width, img->Height, nr, t->totalSize, pitch);

   t->validLevels = 0;
   for (i = 0; i < nr; i++) {
      const struct lg_tex_level *l = &t->levels[i];

      if (!lgUploadLevel( lmesa, tObj->Image[0][first + i], map + l->offset,
			  pitch, l, t->repeat_s, t->repeat_t ))
	 return GL_FALSE;
   }
   t->validLevels = nr;
   t->dirty = GL_FALSE;
   return GL_TRUE;
}
