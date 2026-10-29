/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * Texture memory of the CL-GD5465 DRI2 driver: in video memory the levels
 * are tiled rectangles at the global pitch, packed on shelves in a buffer
 * object; in AGP memory they follow each other linear with packed rows.
 * After the s3v driver by Max Lingua <sunmax@libero.it>.
 */

#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/formats.h"
#include "main/macros.h"
#include "main/mtypes.h"
#include "util/u_atomic.h"
#include "util/u_math.h"

#include "lg_context.h"
#include "lg_ioctl.h"
#include "lg_swap.h"
#include "lg_tex.h"

/* Engine texture base: 16 line, 32 byte granularity; linear levels at
 * 32 bytes (4 needed)
 */
#define LG_TEX_X_ALIGN		32
#define LG_TEX_Y_ALIGN		16
#define LG_TEX_LINEAR_ALIGN	32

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
   /* Rectangle coordinates are texels: padded, never replicated */
   const GLboolean rect = texImage->TexObject->Target == GL_TEXTURE_RECTANGLE;
   const GLboolean scale_s = !rect && util_is_power_of_two_nonzero( w ) && w < sw;
   const GLboolean scale_t = !rect && util_is_power_of_two_nonzero( h ) && h < sh;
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

void
lgTexReleaseBo( lgScreenPrivate *screen, lgTextureObjectPtr t )
{
   p_atomic_add( &screen->vram_tex, -(int64_t) t->vram_bytes );
   t->vram_bytes = 0;
   lg_bo_reference( &t->bo, NULL );
}

/*
 * AGP memory for a texture of about size bytes: with both heaps when video
 * memory textures would not fit beside the buffers being drawn in what a
 * batch may reference.
 */
static GLboolean
lgTexUseGTT( lgContextPtr lmesa, GLuint size )
{
   lgScreenPrivate *screen = lmesa->lgScreen;
   uint64_t budget = screen->vram_avail * LG_TEX_VRAM_PERCENT / 100;
   uint64_t used = p_atomic_read( &screen->vram_tex ) + size;

   if (!screen->gtt_size || lmesa->texture_heaps == DRI_CONF_TEXTURE_HEAPS_CARD)
      return GL_FALSE;
   if (lmesa->texture_heaps == DRI_CONF_TEXTURE_HEAPS_GART)
      return GL_TRUE;

   if (lmesa->draw_rb && lmesa->draw_rb->bo)
      used += lmesa->draw_rb->bo->size;
   if (lmesa->depth_rb && lmesa->depth_rb->bo)
      used += lmesa->depth_rb->bo->size;
   return used > budget;
}

/*
 * Level layout in one heap: tiled shelves at the global pitch in video
 * memory, linear in AGP memory.  Returns GL_FALSE if a level does not fit.
 */
static GLboolean
lgLayoutLevels( lgTextureObjectPtr t, GLuint nr, GLuint bytes, GLuint pitch,
		GLboolean gtt )
{
   struct gl_texture_object *tObj = &t->base;
   const GLint first = tObj->Attrib.BaseLevel;
   GLuint i, x = 0, y = 0, shelf = 0, linear = 0;

   for (i = 0; i < nr; i++) {
      const struct gl_texture_image *li = tObj->Image[0][first + i];
      struct lg_tex_level *l = &t->levels[i];
      GLuint wcode, hcode, row, offset;

      wcode = lgStoredCode( li->Width );
      hcode = lgStoredCode( li->Height );
      if (wcode + LG_MIN_TEXTURE_LEVEL > LG_MAX_TEXTURE_LEVEL ||
	  hcode + LG_MIN_TEXTURE_LEVEL > LG_MAX_TEXTURE_LEVEL)
	 return GL_FALSE;

      if (gtt) {
	 row = (16u << wcode) * bytes;
	 offset = ALIGN( linear, LG_TEX_LINEAR_ALIGN );
	 linear = offset + row * (16u << hcode);
      } else {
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
      }

      if (l->offset != offset || l->wcode != wcode || l->hcode != hcode ||
	  l->width != li->Width || l->height != li->Height)
	 t->dirty = GL_TRUE;

      l->offset = offset;
      l->wcode = wcode;
      l->hcode = hcode;
      l->width = li->Width;
      l->height = li->Height;
   }

   t->totalSize = gtt ? linear : (y + shelf) * pitch;
   return GL_TRUE;
}

/* Bytes of video memory a texture buffer takes: placed on 32 lines */
static uint64_t
lgTexVramSize( GLuint size, GLuint pitch )
{
   return ALIGN( (uint64_t) size, 32 * (uint64_t) pitch );
}

/**
 * Lay out the levels the filter samples and make sure the buffer object
 * holds them.  A buffer object still in use by the GPU is replaced instead
 * of waiting for it; the heap is chosen whenever a new buffer is needed,
 * AGP memory also takes levels wider than the pitch.  Returns GL_FALSE if
 * the texture needs software.
 */
GLboolean
lgSetupTexture( lgContextPtr lmesa, lgTextureObjectPtr t,
		const struct gl_sampler_object *samp )
{
   struct gl_texture_object *tObj = &t->base;
   lgScreenPrivate *screen = lmesa->lgScreen;
   const GLint first = tObj->Attrib.BaseLevel;
   struct gl_texture_image *img = tObj->Image[0][first];
   const GLuint pitch = lgGlobalPitch( lmesa );
   const GLboolean gtt_ok = screen->gtt_size &&
      lmesa->texture_heaps != DRI_CONF_TEXTURE_HEAPS_CARD;
   GLuint bytes, fmt, nr, i, linear = 0, row_pitch;
   GLboolean gtt, renew;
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

   bytes = _mesa_get_format_bytes( img->TexFormat );
   for (i = 0; i < nr; i++) {
      const struct gl_texture_image *li = tObj->Image[0][first + i];

      if (!li || !li->Width || !li->Height || li->Border ||
	  li->TexFormat != img->TexFormat)
	 return GL_FALSE;

      /* The hardware wraps at the stored size */
      if ((t->repeat_s && !util_is_power_of_two_nonzero( li->Width )) ||
	  (t->repeat_t && !util_is_power_of_two_nonzero( li->Height )))
	 return GL_FALSE;

      linear += (16u << lgStoredCode( li->Width )) * bytes *
		(16u << lgStoredCode( li->Height ));
   }

   if (t->firstLevel != first || nr > t->validLevels ||
       (t->bo && !t->gtt && t->pitch != pitch))
      t->dirty = GL_TRUE;

   /* Keep the heap of a buffer that holds the layout */
   gtt = t->bo ? t->gtt : lgTexUseGTT( lmesa, linear );
   if (!lgLayoutLevels( t, nr, bytes, pitch, gtt )) {
      if (gtt || !gtt_ok)
	 return GL_FALSE;
      gtt = GL_TRUE;
      if (!lgLayoutLevels( t, nr, bytes, pitch, gtt ))
	 return GL_FALSE;
   }
   if (t->bo && t->bo->size < t->totalSize) {
      const GLboolean want = lgTexUseGTT( lmesa, linear ) && gtt_ok;

      if (want != gtt && lgLayoutLevels( t, nr, bytes, pitch, want ))
	 gtt = want;
      else
	 lgLayoutLevels( t, nr, bytes, pitch, gtt );
   }

   t->firstLevel = first;
   t->numLevels = nr;
   t->pitch = pitch;
   t->control = (t->control & (LAGUNA_TEX_CLAMP_U | LAGUNA_TEX_CLAMP_V |
			       LAGUNA_TEX_BILINEAR)) | fmt;

   renew = !t->bo || t->gtt != gtt || t->bo->size < t->totalSize;
   if (!renew && !t->dirty)
      return GL_TRUE;

   if ( renew || lg_cmdbuf_references( &lmesa->cmdbuf, t->bo ) ||
	lg_bo_busy( t->bo ) ) {
      const uint64_t size = gtt ? ALIGN( t->totalSize, 4096 ) :
	 lgTexVramSize( t->totalSize, pitch );
      struct lg_bo *bo = lg_bo_create( &screen->bom, size, gtt ?
				       LAGUNA_GEM_DOMAIN_GTT :
				       LAGUNA_GEM_DOMAIN_VRAM |
				       LAGUNA_GEM_CREATE_ALIGN32 );
      if ( !bo )
	 return GL_FALSE;

      lgTexReleaseBo( screen, t );
      t->bo = bo;
      t->gtt = gtt;
      t->dirty = GL_TRUE;
      if (!gtt) {
	 t->vram_bytes = size;
	 p_atomic_add( &screen->vram_tex, (int64_t) size );
      }
   }

   map = lg_bo_map( t->bo );
   if ( !map )
      return GL_FALSE;

   if (LG_DEBUG & DEBUG_VERBOSE_TEXTURE)
      fprintf(stderr, "%s: %ux%u, %u levels, %u bytes %s\n",
	      __func__, img->Width, img->Height, nr, t->totalSize,
	      gtt ? "in AGP memory" : "in video memory");

   t->validLevels = 0;
   for (i = 0; i < nr; i++) {
      const struct lg_tex_level *l = &t->levels[i];

      row_pitch = gtt ? (16u << l->wcode) * bytes : pitch;
      if (!lgUploadLevel( lmesa, tObj->Image[0][first + i], map + l->offset,
			  row_pitch, l, t->repeat_s, t->repeat_t ))
	 return GL_FALSE;
   }
   t->validLevels = nr;
   t->dirty = GL_FALSE;
   return GL_TRUE;
}
