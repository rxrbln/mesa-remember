/*
 * Author: Max Lingua <sunmax@libero.it>
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * Texture layout and upload into buffer objects for the DRI2 port.
 */

#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/formats.h"
#include "main/macros.h"
#include "main/mtypes.h"
#include "util/u_math.h"

#include "s3v_context.h"
#include "s3v_ioctl.h"
#include "s3v_swap.h"
#include "s3v_tex.h"

/**
 * Copy a level image into its 2^level square of pitch bytes per row.  The
 * padding repeats the image when wrapping and the edge texels otherwise.
 */
static GLboolean
s3vUploadLevel( s3vContextPtr vmesa, struct gl_texture_image *texImage,
		GLubyte *dst, GLuint level, GLuint pitch, GLboolean repeat )
{
   struct gl_context *ctx = &vmesa->glCtx;
   const unsigned swap = vmesa->s3vScreen->aperture_swap;
   const GLuint w = texImage->Width, h = texImage->Height;
   const GLuint size = 1u << level;
   GLuint bytes, elem, x, y, sy, staged = ~0u;
   GLubyte *src, *row = NULL, *buf = NULL;
   GLint srcStride;

   bytes = _mesa_get_format_bytes( texImage->TexFormat );
   elem = s3v_format_elem_size( texImage->TexFormat );

   if (w < size) {
      buf = malloc( pitch );
      if (!buf)
	 return GL_FALSE;
   }

   ctx->Driver.MapTextureImage( ctx, texImage, 0, 0, 0, w, h,
				GL_MAP_READ_BIT, &src, &srcStride );
   if (!src) {
      free( buf );
      return GL_FALSE;
   }

   /* Whole rows of multiples of 8 bytes, the swap units stay inside */
   for ( y = 0 ; y < size ; y++ ) {
      sy = repeat ? y % h : MIN2( y, h - 1 );
      if (sy != staged) {
	 row = src + sy * srcStride;
	 if (buf) {
	    memcpy( buf, row, w * bytes );
	    for ( x = w ; x < size ; x++ )
	       memcpy( buf + x * bytes, buf + (repeat ? x % w : w - 1) * bytes,
		       bytes );
	    row = buf;
	 }
	 staged = sy;
      }
      s3v_copy_swapped( dst + y * pitch, row, pitch, elem, swap );
   }

   ctx->Driver.UnmapTextureImage( ctx, texImage, 0 );
   free( buf );
   return GL_TRUE;
}

static GLuint
s3vTexColorBits( mesa_format format )
{
   switch (format) {
   case MESA_FORMAT_B8G8R8A8_UNORM:
      return S3VIRGE_CMD_TEX_ARGB8888;
   case MESA_FORMAT_B4G4R4A4_UNORM:
      return S3VIRGE_CMD_TEX_ARGB4444;
   case MESA_FORMAT_B5G5R5A1_UNORM:
      return S3VIRGE_CMD_TEX_ARGB1555;
   default:
      return ~0u;
   }
}

/* Border color in the texel format, as the experimental driver did for 1555 */
static GLuint
s3vTexBorderColor( mesa_format format, const GLfloat color[4] )
{
   GLubyte c[4];
   int i;

   for (i = 0; i < 4; i++)
      CLAMPED_FLOAT_TO_UBYTE(c[i], color[i]);

   switch (format) {
   case MESA_FORMAT_B8G8R8A8_UNORM:
      /* bits 31-24 are reserved (databook 19-27) */
      return PACK_COLOR_8888( 0, c[0], c[1], c[2] );
   case MESA_FORMAT_B4G4R4A4_UNORM:
      return ((c[3] & 0xf0) << 8) | ((c[0] & 0xf0) << 4) | (c[1] & 0xf0) |
	     (c[2] >> 4);
   default:
      return s3vPack1555( c[0], c[1], c[2] ) | ((c[3] & 0x80) << 8);
   }
}

/* Room for nr level entries */
static GLboolean
s3vAllocLevels( s3vTextureObjectPtr t, GLuint nr )
{
   struct s3v_tex_level *levels;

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
 * Lay out the levels the filter samples, each as a 2^n square after the
 * previous one, and make sure the buffer object holds them.  A buffer
 * object still in use by the GPU is replaced instead of waiting for it.
 * Returns GL_FALSE if the texture needs software.
 */
GLboolean
s3vSetupTexture( s3vContextPtr vmesa, s3vTextureObjectPtr t,
		 const struct gl_sampler_object *samp )
{
   struct gl_texture_object *tObj = &t->base;
   const GLint first = tObj->Attrib.BaseLevel;
   struct gl_texture_image *img = tObj->Image[0][first];
   GLuint bytes, colbits, nr, i, offset = 0;
   GLboolean repeat;
   GLubyte *map;

   if (!img)
      return GL_FALSE;

   colbits = s3vTexColorBits( img->TexFormat );
   if (colbits == ~0u)
      return GL_FALSE;

   s3vSetTexSampler( t, samp );
   if (t->fallback)
      return GL_FALSE;
   repeat = !!(t->cmd & S3VIRGE_CMD_TEX_WRAP);

   /* Mesa only binds textures complete for the filter */
   nr = s3vMipmapFilter( samp->Attrib.MinFilter ) ?
	MAX2( tObj->_MaxLevel - first, 0 ) + 1 : 1;
   if (!s3vAllocLevels( t, nr ))
      return GL_FALSE;

   if (t->firstLevel != first || nr > t->validLevels)
      t->dirty = GL_TRUE;

   bytes = _mesa_get_format_bytes( img->TexFormat );
   for (i = 0; i < nr; i++) {
      const struct gl_texture_image *li = tObj->Image[0][first + i];
      struct s3v_tex_level *l = &t->levels[i];
      GLuint level, pitch;
      GLboolean padded;

      if (!li || !li->Width || !li->Height || li->Border ||
	  li->TexFormat != img->TexFormat)
	 return GL_FALSE;

      /* Kernel interface rows are multiples of 8 bytes */
      level = util_logbase2_ceil( MAX2( li->Width, li->Height ) );
      while ((bytes << level) < 8)
	 level++;
      pitch = bytes << level;
      if (level > S3V_MAX_TEXTURE_LEVEL || pitch >= 4096)
	 return GL_FALSE;

      /* The hardware wraps at the square, the padding repeats the image */
      if (repeat && (!util_is_power_of_two_nonzero( li->Width ) ||
		     !util_is_power_of_two_nonzero( li->Height )))
	 return GL_FALSE;

      padded = li->Width != 1u << level || li->Height != 1u << level;
      if (l->offset != offset || l->level != level || l->pitch != pitch ||
	  l->width != li->Width || l->height != li->Height ||
	  (padded && t->repeat != repeat))
	 t->dirty = GL_TRUE;

      l->offset = offset;
      l->level = level;
      l->pitch = pitch;
      l->width = li->Width;
      l->height = li->Height;
      offset += pitch << level;
   }

   t->firstLevel = first;
   t->numLevels = nr;
   t->repeat = repeat;
   t->totalSize = offset;
   t->cmd = (t->cmd & (S3VIRGE_CMD_FILTER_MASK | S3VIRGE_CMD_TEX_WRAP)) |
	    colbits | (t->levels[0].level << S3VIRGE_CMD_MIP_LEVEL_SHIFT);
   t->border_color = s3vTexBorderColor( img->TexFormat,
					samp->Attrib.state.border_color.f );

   if ( t->bo && !t->dirty && t->bo->size >= t->totalSize )
      return GL_TRUE;

   if ( !t->bo || t->bo->size < t->totalSize ||
	s3v_cmdbuf_references( &vmesa->cmdbuf, t->bo ) ||
	s3v_bo_busy( t->bo ) ) {
      struct s3v_bo *bo = s3v_bo_create( &vmesa->s3vScreen->bom,
					 ALIGN( t->totalSize, 4096 ),
					 S3VIRGE_GEM_DOMAIN_VRAM );
      if ( !bo )
	 return GL_FALSE;

      s3v_bo_reference( &t->bo, NULL );
      t->bo = bo;
   }

   map = s3v_bo_map( t->bo );
   if ( !map )
      return GL_FALSE;

   if (S3V_DEBUG & DEBUG_VERBOSE_TEXTURE)
      fprintf(stderr, "%s: %ux%u in 2^%u square, %u levels, %u bytes\n",
	      __func__, img->Width, img->Height, t->levels[0].level, nr,
	      t->totalSize);

   t->validLevels = 0;
   for (i = 0; i < nr; i++) {
      const struct s3v_tex_level *l = &t->levels[i];

      if (!s3vUploadLevel( vmesa, tObj->Image[0][first + i], map + l->offset,
			   l->level, l->pitch, repeat ))
	 return GL_FALSE;
   }
   t->validLevels = nr;
   t->dirty = GL_FALSE;
   return GL_TRUE;
}
