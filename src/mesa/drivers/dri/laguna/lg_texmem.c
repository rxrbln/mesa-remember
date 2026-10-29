/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * Texture memory of the CL-GD5465 DRI2 driver: in video memory the levels
 * are tiled rectangles at the global pitch, packed into one box per texture
 * in the shared pages of the texture heap (lg_texheap.c); in AGP or PCI pool
 * memory they follow each other linear with packed rows.
 * After the s3v driver by Max Lingua <sunmax@libero.it>.
 */

#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/formats.h"
#include "main/format_unpack.h"
#include "main/glformats.h"
#include "main/macros.h"
#include "main/mtypes.h"
#include "util/u_atomic.h"
#include "util/u_math.h"

#include "lg_context.h"
#include "lg_ioctl.h"
#include "lg_swap.h"
#include "lg_tex.h"

/* Engine texture base: 16 line, 32 byte granularity; linear levels at
 * 64 bytes like the vendor pool (one tile)
 */
#define LG_TEX_X_ALIGN		32
#define LG_TEX_Y_ALIGN		16
#define LG_TEX_LINEAR_ALIGN	64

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

/* Stored format of a texture variant (LG_TEX_*) */
static mesa_format
lgStoredFormat( const lgContextPtr lmesa, mesa_format format, GLuint variant,
		GLboolean partial_alpha )
{
   switch (variant) {
   case LG_TEX_INVLUM:
   case LG_TEX_LUM:
      /* 16 alpha levels unless 32 bit textures are preferred */
      return lmesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_32 ?
	     MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;
   case LG_TEX_COLORKEY:
      /* The 4444 key is not expanded like the others by the vendor;
       * partial alpha stays for blending in 8888
       */
      return format == MESA_FORMAT_B8G8R8A8_UNORM || partial_alpha ?
	     MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G5R5A1_UNORM;
   default:
      break;
   }
   /* 8 bit luminance / alpha / intensity system copies */
   if (lgTexFormatBits( format ) != ~0u)
      return format;
   if (lmesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_32)
      return MESA_FORMAT_B8G8R8A8_UNORM;
   return format == MESA_FORMAT_L_UNORM8 ? MESA_FORMAT_B5G6R5_UNORM :
	  MESA_FORMAT_B4G4R4A4_UNORM;
}

/* One RGBA texel in an engine format */
static GLuint
lgPackTexel( mesa_format format, const GLubyte c[4] )
{
   switch (format) {
   case MESA_FORMAT_B8G8R8A8_UNORM:
      return ((GLuint) c[3] << 24) | (c[0] << 16) | (c[1] << 8) | c[2];
   case MESA_FORMAT_B5G6R5_UNORM:
      return ((c[0] >> 3) << 11) | ((c[1] >> 2) << 5) | (c[2] >> 3);
   case MESA_FORMAT_B5G5R5A1_UNORM:
      return (c[3] >= 0x80 ? 0x8000 : 0) | ((c[0] >> 3) << 10) |
	     ((c[1] >> 3) << 5) | (c[2] >> 3);
   case MESA_FORMAT_B2G3R3_UNORM:
      return ((c[0] >> 5) << 5) | ((c[1] >> 5) << 2) | (c[2] >> 6);
   default:
      return ((c[3] >> 4) << 12) | ((c[0] >> 4) << 8) | ((c[1] >> 4) << 4) |
	     (c[2] >> 4);
   }
}

/*
 * One texel of a converted variant: black with alpha 1 - luminance, or the
 * colour key for texels failing the alpha test (others moved off the key)
 */
static GLuint
lgVariantTexel( GLuint variant, mesa_format format, const GLubyte c[4],
		GLuint key )
{
   const GLboolean argb32 = format == MESA_FORMAT_B8G8R8A8_UNORM;
   GLuint r = c[0], g = c[1], b = c[2];

   if (variant == LG_TEX_INVLUM || variant == LG_TEX_LUM) {
      const GLuint l = (r * 77 + g * 151 + b * 28) >> 8;
      const GLuint a = variant == LG_TEX_LUM ? l : 255 - l;

      return argb32 ? a << 24 : (a >> 4) << 12;
   }

   if (!lgAlphaTexelPass( key, c[3] )) {
      r = 0xff;
      g = 0;
      b = 0xff;
   } else if (r >> 3 == 31 && g >> 3 == 0 && b >> 3 == 31 &&
	      (!argb32 || (r == 0xff && g == 0 && b == 0xff))) {
      g = 8;
   }
   if (argb32)
      return ((GLuint) c[3] << 24) | (r << 16) | (g << 8) | b;
   return (lgAlphaTexelPass( key, c[3] ) ? 0x8000 : 0) |
	  ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3);
}

/**
 * Copy a level image into its stored rectangle.  Power of two images
 * smaller than 16 texels are replicated per texel, other images are padded
 * with the repeated image or the edge texels.  Variants other than the
 * image are converted from RGBA into the stored format.
 *
 * Linear (AGP / pool) levels are stored in 64 byte tiles of TH rows of TW
 * bytes, TW = bits per texel (8 at most 8 bits), as the vendor's
 * DirectDraw HAL swizzles them on Unlock (CLGDD32 0xb00bc9e0): bands of
 * TH rows, tiles left to right in a band.
 */
static GLboolean
lgUploadLevel( lgContextPtr lmesa, struct gl_texture_image *texImage,
	       GLubyte *dst, GLuint pitch, const struct lg_tex_level *l,
	       GLboolean repeat_s, GLboolean repeat_t, GLuint variant,
	       mesa_format stored, GLboolean linear )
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
   const GLuint sbytes = _mesa_get_format_bytes( texImage->TexFormat );
   GLuint bytes, elem, x, y, sy, staged = ~0u;
   GLubyte *src, *row, *buf, (*rgba)[4] = NULL;
   GLint srcStride;

   /* Variants and the 8 bit system formats are packed from RGBA */
   const GLboolean convert = variant != LG_TEX_IMAGE ||
			     stored != texImage->TexFormat;

   bytes = _mesa_get_format_bytes( stored );
   elem = convert ? bytes : lg_format_elem_size( stored );

   buf = malloc( sw * bytes );
   if (convert)
      rgba = malloc( w * sizeof(*rgba) );
   if (!buf || (convert && !rgba)) {
      free( buf );
      free( rgba );
      return GL_FALSE;
   }

   ctx->Driver.MapTextureImage( ctx, texImage, 0, 0, 0, w, h,
				GL_MAP_READ_BIT, &src, &srcStride );
   if (!src) {
      free( buf );
      free( rgba );
      return GL_FALSE;
   }

   for ( y = 0 ; y < sh ; y++ ) {
      if (scale_t)
	 sy = y * h / sh;
      else
	 sy = repeat_t ? y % h : MIN2( y, h - 1 );
      if (sy != staged) {
	 row = src + sy * srcStride;
	 if (rgba)
	    _mesa_unpack_ubyte_rgba_row( texImage->TexFormat, w, row, rgba );
	 for ( x = 0 ; x < sw ; x++ ) {
	    GLuint sx;

	    if (scale_s)
	       sx = x * w / sw;
	    else
	       sx = repeat_s ? x % w : MIN2( x, w - 1 );
	    if (rgba) {
	       GLubyte c[4] = { rgba[sx][0], rgba[sx][1], rgba[sx][2],
				rgba[sx][3] };
	       GLuint v;

	       /* GL_ALPHA is stored white: MODULATE keeps the colour */
	       if (texImage->_BaseFormat == GL_ALPHA)
		  c[0] = c[1] = c[2] = 0xff;
	       v = variant == LG_TEX_IMAGE ? lgPackTexel( stored, c ) :
		   lgVariantTexel( variant, stored, c, lmesa->alpha_key );

	       if (bytes == 4)
		  ((GLuint *) buf)[x] = v;
	       else
		  ((GLushort *) buf)[x] = v;
	       continue;
	    }
	    memcpy( buf + x * bytes, row + sx * sbytes, bytes );
	    if (white && bytes == 4)
	       ((GLuint *) buf)[x] |= white;
	    else if (white)
	       ((GLushort *) buf)[x] |= white;
	 }
	 staged = sy;
      }
      if (linear) {
	 const GLuint tw = MAX2( 8 * bytes, 8 ), th = 64 / tw;
	 GLubyte *band = dst + (y / th) * th * pitch + (y % th) * tw;
	 GLuint c;

	 for (c = 0; c < sw * bytes / tw; c++)
	    lg_copy_swapped( band + c * 64, buf + c * tw, tw, elem, 0 );
      } else {
	 lg_copy_swapped( dst + y * pitch, buf, sw * bytes, elem, 0 );
      }
   }

   ctx->Driver.UnmapTextureImage( ctx, texImage, 0 );
   free( buf );
   free( rgba );
   return GL_TRUE;
}

/* Levels the minification filter samples */
GLuint
lgTexLevels( const lgTextureObjectPtr t, const struct gl_sampler_object *samp )
{
   return lgMipmapFilter( samp->Attrib.MinFilter ) ?
	  MAX2( t->base._MaxLevel - t->base.Attrib.BaseLevel, 0 ) + 1 : 1;
}

/* Every sampled texel has alpha 0 or 1 (cached until an image changes) */
GLboolean
lgTexAlphaBinary( lgContextPtr lmesa, lgTextureObjectPtr t, GLuint nr )
{
   struct gl_context *ctx = &lmesa->glCtx;
   const GLint first = t->base.Attrib.BaseLevel;
   GLubyte (*rgba)[4] = NULL;
   GLuint i, x, y, state = 1;

   if (t->alpha_state)
      return t->alpha_state == 1;

   for (i = 0; i < nr && state == 1; i++) {
      struct gl_texture_image *img = t->base.Image[0][first + i];
      GLubyte *src;
      GLint stride;

      if (!img || !img->Width || !img->Height)
	 return GL_FALSE;
      if (!_mesa_base_format_has_channel( img->_BaseFormat,
					  GL_TEXTURE_ALPHA_TYPE ))
	 continue;
      rgba = realloc( rgba, img->Width * sizeof(*rgba) );
      if (!rgba)
	 return GL_FALSE;
      ctx->Driver.MapTextureImage( ctx, img, 0, 0, 0, img->Width,
				   img->Height, GL_MAP_READ_BIT, &src,
				   &stride );
      if (!src)
	 break;
      for (y = 0; y < img->Height && state == 1; y++) {
	 _mesa_unpack_ubyte_rgba_row( img->TexFormat, img->Width,
				      src + y * stride, rgba );
	 for (x = 0; x < img->Width; x++)
	    if (rgba[x][3] && rgba[x][3] != 0xff)
	       state = 2;
      }
      ctx->Driver.UnmapTextureImage( ctx, img, 0 );
   }
   free( rgba );
   t->alpha_state = state;
   return state == 1;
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
lgTexRelease( lgContextPtr lmesa, lgTextureObjectPtr t )
{
   lgTexHeapFree( lmesa, &t->rect );
   lg_bo_reference( &t->bo, NULL );
   t->origin = 0;
}

/* Video memory for texture pages beside the buffers being drawn, of what a
 * batch may reference; unlimited with video memory only
 */
static uint64_t
lgTexVramBudget( lgContextPtr lmesa )
{
   lgScreenPrivate *screen = lmesa->lgScreen;
   uint64_t budget = screen->vram_avail * LG_TEX_VRAM_PERCENT / 100;
   uint64_t used = 0;

   if (!screen->gtt_size || lmesa->texture_heaps == DRI_CONF_TEXTURE_HEAPS_CARD)
      return UINT64_MAX;
   if (lmesa->draw_rb && lmesa->draw_rb->bo)
      used += lmesa->draw_rb->bo->size;
   if (lmesa->depth_rb && lmesa->depth_rb->bo)
      used += lmesa->depth_rb->bo->size;
   return budget > used ? budget - used : 0;
}

/* AGP / pool memory for a new texture: forced, or the heap is used up */
static GLboolean
lgTexUseGTT( lgContextPtr lmesa, GLuint size )
{
   lgScreenPrivate *screen = lmesa->lgScreen;

   if (!screen->gtt_size || lmesa->texture_heaps == DRI_CONF_TEXTURE_HEAPS_CARD)
      return GL_FALSE;
   if (lmesa->texture_heaps == DRI_CONF_TEXTURE_HEAPS_GART)
      return GL_TRUE;
   return (uint64_t) p_atomic_read( &screen->vram_tex ) + size >
	  lgTexVramBudget( lmesa );
}

/*
 * Level layout in one heap: a box at the global pitch in video memory
 * (offsets relative to the box), level 0 with the smaller levels in columns
 * beside it or, too wide for that, rows of levels; linear in AGP / pool
 * memory.  Returns GL_FALSE if a level does not fit.
 */
static GLboolean
lgLayoutBox( lgTextureObjectPtr t, GLuint nr, GLuint bytes, GLuint pitch,
	     GLboolean gtt, GLboolean rows )
{
   struct gl_texture_object *tObj = &t->base;
   const GLint first = tObj->Attrib.BaseLevel;
   GLuint i, x = 0, y = 0, shelf = 0, linear = 0, box_w = 0, col = 0;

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
	 /* The vendor stores 512 wide 32 bit linear textures as 565 */
	 if (bytes == 4 && wcode == LG_MAX_TEXTURE_LEVEL - LG_MIN_TEXTURE_LEVEL)
	    return GL_FALSE;
	 row = (16u << wcode) * bytes;
	 offset = ALIGN( linear, LG_TEX_LINEAR_ALIGN );
	 linear = offset + row * (16u << hcode);
      } else {
	 /* Level 0, then the smaller levels in columns beside it */
	 const GLuint h = ALIGN( 16u << hcode, LG_TEX_Y_ALIGN );

	 row = ALIGN( (16u << wcode) * bytes, LG_TEX_X_ALIGN );
	 if (rows) {
	    if (row > pitch)
	       return GL_FALSE;
	    if (x + row > pitch) {
	       y += shelf;
	       x = 0;
	       shelf = 0;
	    }
	    offset = y * pitch + x;
	    shelf = MAX2( shelf, h );
	    x += row;
	    box_w = MAX2( box_w, x );
	 } else if (i == 0) {
	    shelf = h;
	    x = row;
	    y = 0;
	    offset = 0;
	    col = 0;
	 } else {
	    if (y + h > shelf) {
	       x += col;
	       y = 0;
	       col = 0;
	    }
	    offset = y * pitch + x;
	    y += h;
	    col = MAX2( col, row );
	 }
	 if (!rows)
	    box_w = MAX2( box_w, x + (i ? col : 0) );
	 if (box_w > pitch)
	    return GL_FALSE;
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

   t->box_w = box_w;
   t->box_h = rows ? y + shelf : shelf;
   t->totalSize = gtt ? linear : t->box_h * pitch;
   return GL_TRUE;
}

static GLboolean
lgLayoutLevels( lgTextureObjectPtr t, GLuint nr, GLuint bytes, GLuint pitch,
		GLboolean gtt )
{
   return lgLayoutBox( t, nr, bytes, pitch, gtt, GL_FALSE ) ||
	  (!gtt && lgLayoutBox( t, nr, bytes, pitch, gtt, GL_TRUE ));
}

/* Queued or running rendering may still sample the texture */
static GLboolean
lgTexInUse( lgContextPtr lmesa, lgTextureObjectPtr t )
{
   return t->used_frame && t->used_frame + 1 > lmesa->frame &&
	  (lg_cmdbuf_references( &lmesa->cmdbuf, t->bo ) || lg_bo_busy( t->bo ));
}

/* The texture's storage of the heap and size, renewed if it does not fit */
static GLboolean
lgTexStorage( lgContextPtr lmesa, lgTextureObjectPtr t, GLboolean gtt,
	      GLuint pitch, GLboolean *renewed )
{
   lgScreenPrivate *screen = lmesa->lgScreen;
   const GLboolean fits = t->bo && t->gtt == gtt &&
      (gtt ? t->bo->size >= t->totalSize :
       t->rect.page && t->rect.page->pitch == pitch &&
       t->box_w <= t->rect.w &&
       t->box_h <= t->rect.page->shelves[t->rect.shelf].h);
   struct lg_tex_rect rect;
   struct lg_bo *bo;

   *renewed = GL_FALSE;
   if (fits && (!t->dirty || !lgTexInUse( lmesa, t )))
      return GL_TRUE;

   if (gtt) {
      bo = lg_bo_create( &screen->bom, ALIGN( t->totalSize, 4096 ),
			 LAGUNA_GEM_DOMAIN_GTT );
      if (!bo)
	 return GL_FALSE;
      lgTexRelease( lmesa, t );
      t->bo = bo;
   } else {
      if (!lgTexHeapAlloc( lmesa, pitch, t->box_w, t->box_h,
			   lgTexVramBudget( lmesa ), &rect ))
	 return GL_FALSE;
      lgTexRelease( lmesa, t );
      t->rect = rect;
      lg_bo_reference( &t->bo, rect.page->bo );
      t->origin = lgTexRectOffset( &rect );
   }
   t->gtt = gtt;
   t->dirty = GL_TRUE;
   *renewed = GL_TRUE;
   return GL_TRUE;
}

/**
 * Lay out the levels the filter samples and make sure the storage holds
 * them.  Storage still in use by the GPU is replaced instead of waiting for
 * it; AGP / pool memory takes levels wider than the pitch and textures the
 * video memory heap has no room for.  Returns GL_FALSE if the texture needs
 * software.
 */
GLboolean
lgSetupTexture( lgContextPtr lmesa, lgTextureObjectPtr t,
		const struct gl_sampler_object *samp, GLuint variant )
{
   struct gl_texture_object *tObj = &t->base;
   lgScreenPrivate *screen = lmesa->lgScreen;
   const GLint first = tObj->Attrib.BaseLevel;
   struct gl_texture_image *img = tObj->Image[0][first];
   const GLuint pitch = lgGlobalPitch( lmesa );
   const GLboolean gtt_ok = screen->gtt_size &&
      lmesa->texture_heaps != DRI_CONF_TEXTURE_HEAPS_CARD;
   GLuint bytes, fmt, nr, i, linear = 0, row_pitch;
   mesa_format stored;
   GLboolean gtt, renew;
   GLubyte *map;

   if (!img || !pitch)
      return GL_FALSE;

   stored = lgStoredFormat( lmesa, img->TexFormat, variant,
			    variant == LG_TEX_COLORKEY &&
			    !lgTexAlphaBinary( lmesa, t, lgTexLevels( t, samp ) ) );
   fmt = lgTexFormatBits( stored );
   if (fmt == ~0u)
      return GL_FALSE;
   if (t->variant != variant ||
       (variant == LG_TEX_COLORKEY && t->variant_key != lmesa->alpha_key)) {
      t->variant = variant;
      t->variant_key = lmesa->alpha_key;
      t->dirty = GL_TRUE;
   }

   lgSetTexSampler( t, samp );
   if (t->fallback)
      return GL_FALSE;

   /* Mesa only binds textures complete for the filter */
   nr = lgTexLevels( t, samp );
   if (!lgAllocLevels( t, nr ))
      return GL_FALSE;

   bytes = _mesa_get_format_bytes( stored );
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

   /* Keep the heap of the current storage; video memory layouts wider
    * than the pitch or a full heap go to AGP / pool memory
    */
   gtt = t->bo ? t->gtt : lgTexUseGTT( lmesa, linear );
   if (!lgLayoutLevels( t, nr, bytes, pitch, gtt )) {
      if (gtt || !gtt_ok)
	 return GL_FALSE;
      gtt = GL_TRUE;
      if (!lgLayoutLevels( t, nr, bytes, pitch, gtt ))
	 return GL_FALSE;
   }
   if (!lgTexStorage( lmesa, t, gtt, pitch, &renew )) {
      if (gtt || !gtt_ok || !lgLayoutLevels( t, nr, bytes, pitch, GL_TRUE ) ||
	  !lgTexStorage( lmesa, t, GL_TRUE, pitch, &renew ))
	 return GL_FALSE;
      gtt = GL_TRUE;
   }

   t->firstLevel = first;
   t->numLevels = nr;
   t->pitch = pitch;
   t->control = (t->control & (LAGUNA_TEX_CLAMP_U | LAGUNA_TEX_CLAMP_V |
			       LAGUNA_TEX_BILINEAR)) | fmt;

   if (!t->dirty)
      return GL_TRUE;

   if (!gtt)
      lgWaitIdle( lmesa );
   map = lg_bo_map( t->bo );
   if ( !map )
      return GL_FALSE;

   lg_trace("T bo %u +%u %ux%u %u levels %s fmt %x\n", t->bo->handle,
	    t->origin, img->Width, img->Height, nr, gtt ? "gtt" : "vram", fmt);

   if (LG_DEBUG & DEBUG_VERBOSE_TEXTURE)
      fprintf(stderr, "%s: %ux%u, %u levels, %ux%u %s%s\n",
	      __func__, img->Width, img->Height, nr,
	      gtt ? t->totalSize : t->box_w, gtt ? 1 : t->box_h,
	      gtt ? "bytes linear" : "box in a video memory page",
	      renew ? ", new storage" : "");

   t->validLevels = 0;
   for (i = 0; i < nr; i++) {
      const struct lg_tex_level *l = &t->levels[i];

      row_pitch = gtt ? (16u << l->wcode) * bytes : pitch;
      if (!lgUploadLevel( lmesa, tObj->Image[0][first + i],
			  map + t->origin + l->offset, row_pitch, l,
			  t->repeat_s, t->repeat_t, variant, stored, gtt ))
	 return GL_FALSE;
   }
   t->validLevels = nr;
   t->dirty = GL_FALSE;
   return GL_TRUE;
}
