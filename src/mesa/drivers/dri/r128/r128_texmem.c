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

#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/formats.h"
#include "main/macros.h"
#include "main/mtypes.h"
#include "main/samplerobj.h"
#include "swrast/s_context.h"
#include "swrast/swrast.h"
#include "util/u_atomic.h"
#include "util/u_math.h"
#include "util/u_memory.h"

#include "r128_blit.h"
#include "r128_context.h"
#include "r128_ioctl.h"
#include "r128_span.h"
#include "r128_tex.h"
#include "r128_swap.h"


/* Destroy hardware state associated with texture `t'.
 */
void r128DestroyTexObj( r128ContextPtr rmesa, r128TexObjPtr t )
{
   unsigned i;

   if ( rmesa != NULL ) {
      for ( i = 0 ; i < R128_MAX_TEXTURE_UNITS ; i++ ) {
	 if ( t == rmesa->CurrentTexObj[i] )
	    rmesa->CurrentTexObj[i] = NULL;
      }
   }

   /* Pending submissions hold their own reference */
   r128_bo_reference( &t->bo, NULL );
   r128_mt_reference( &t->mt, NULL );
}


/* ================================================================
 * Mipmap trees
 */

void r128_mt_reference( struct r128_mipmap_tree **dst,
			struct r128_mipmap_tree *src )
{
   if ( src )
      p_atomic_inc( &src->refcount );
   if ( *dst && p_atomic_dec_zero( &(*dst)->refcount ) ) {
      r128_bo_unref( (*dst)->bo );
      free( *dst );
   }
   *dst = src;
}

static struct r128_mipmap_tree *
r128_mt_create( r128ContextPtr rmesa, mesa_format format,
		GLuint firstLevel, GLuint lastLevel,
		GLuint width0, GLuint height0 )
{
   struct r128_mipmap_tree *mt = CALLOC_STRUCT( r128_mipmap_tree );
   GLuint level, size = 0;

   if ( !mt )
      return NULL;

   mt->refcount = 1;
   mt->format = format;
   mt->cpp = _mesa_get_format_bytes( format );
   mt->firstLevel = firstLevel;
   mt->lastLevel = lastLevel;
   mt->width0 = width0;
   mt->height0 = height0;

   /* Levels take at least the 32 bytes the engine copies, see
    * r128_mt_copy_level()
    */
   for ( level = firstLevel ; level <= lastLevel ; level++ ) {
      mt->offsets[level] = size;
      size += ALIGN( r128_mt_pitch( mt, level ) *
		     r128_mt_height( mt, level ), 32 );
   }

   mt->bo = r128_bo_create( &rmesa->r128Screen->bom, ALIGN( size, 4096 ),
			    R128_GEM_DOMAIN_VRAM );
   if ( !mt->bo ) {
      free( mt );
      return NULL;
   }
   return mt;
}

/* Last level of the size chain down to 1x1 */
static GLuint r128_mt_chain_last( GLuint firstLevel, GLuint width,
				  GLuint height )
{
   return MIN2( firstLevel + util_logbase2( MAX2( width, height ) ),
		MAX_TEXTURE_LEVELS - 1 );
}

static GLboolean r128_mt_fits( const struct r128_mipmap_tree *mt,
			       const struct gl_texture_image *image )
{
   return mt->format == image->TexFormat &&
	  image->Level >= mt->firstLevel && image->Level <= mt->lastLevel &&
	  image->Width == r128_mt_width( mt, image->Level ) &&
	  image->Height == r128_mt_height( mt, image->Level );
}

/* Whether image continues the size chain of mt outside of its levels,
 * returns the first level and its size of the chain covering both.
 */
static GLboolean r128_mt_extends( const struct r128_mipmap_tree *mt,
				  const struct gl_texture_image *image,
				  GLuint *first, GLuint *width0,
				  GLuint *height0 )
{
   const GLuint level = image->Level;

   if ( mt->format != image->TexFormat ||
	(level >= mt->firstLevel && level <= mt->lastLevel) )
      return GL_FALSE;

   if ( level > mt->lastLevel ) {
      *first = mt->firstLevel;
      *width0 = mt->width0;
      *height0 = mt->height0;
      return level <= r128_mt_chain_last( mt->firstLevel, mt->width0,
					  mt->height0 ) &&
	     image->Width == r128_mt_width( mt, level ) &&
	     image->Height == r128_mt_height( mt, level );
   }

   *first = level;
   *width0 = image->Width;
   *height0 = image->Height;
   return MAX2( image->Width >> (mt->firstLevel - level), 1 ) == mt->width0 &&
	  MAX2( image->Height >> (mt->firstLevel - level), 1 ) == mt->height0;
}

static GLboolean r128_mt_busy( r128ContextPtr rmesa,
			       const struct r128_mipmap_tree *mt )
{
   return r128_cmdbuf_references( &rmesa->cmdbuf, mt->bo ) ||
	  r128_bo_busy( mt->bo );
}

/* Copy a level between trees of the same chain, by the engine behind the
 * queued rendering
 */
static GLboolean r128_mt_copy_level( r128ContextPtr rmesa,
				     struct r128_mipmap_tree *src,
				     struct r128_mipmap_tree *dst,
				     GLuint level )
{
   const GLuint size = ALIGN( r128_mt_pitch( dst, level ) *
			      r128_mt_height( dst, level ), 32 );
   GLubyte *s, *d;

   if ( r128CopyLinear( rmesa, src->bo, src->offsets[level],
			dst->bo, dst->offsets[level], size ) )
      return GL_TRUE;

   /* The CPU views of both buffers have the same byte order */
   r128FlushCmdBuf( rmesa );
   s = r128_bo_map( src->bo );
   d = r128_bo_map( dst->bo );
   if ( !s || !d || r128_bo_wait( src->bo, R128_GEM_WAIT_READ ) ||
	r128_bo_wait( dst->bo, 0 ) )
      return GL_FALSE;
   memcpy( d + dst->offsets[level], s + src->offsets[level], size );
   return GL_TRUE;
}

/* Move the images of t fitting dst into it */
static void r128_mt_gather( r128ContextPtr rmesa, r128TexObjPtr t,
			    struct r128_mipmap_tree *dst )
{
   GLuint level;

   for ( level = dst->firstLevel ; level <= dst->lastLevel ; level++ ) {
      struct gl_texture_image *image = t->base.Image[0][level];
      struct r128_tex_image *img;

      if ( !image )
	 continue;
      img = r128_tex_image( image );
      if ( !img->mt || img->mt == dst || img->map_count ||
	   !r128_mt_fits( dst, image ) )
	 continue;
      if ( r128_mt_copy_level( rmesa, img->mt, dst, level ) )
	 r128_mt_reference( &img->mt, dst );
   }
}


/* ================================================================
 * Texture images
 */

/* Images the hardware can texture from */
GLboolean r128TexImageHwStorage( const struct gl_texture_image *image )
{
   const GLenum target = image->TexObject->Target;

   return (target == GL_TEXTURE_1D || target == GL_TEXTURE_2D) &&
	  image->Depth == 1 && image->Border == 0 &&
	  r128TexFormat( image->TexFormat ) &&
	  util_is_power_of_two_nonzero( image->Width ) &&
	  util_is_power_of_two_nonzero( image->Height ) &&
	  image->Width <= 1024 && image->Height <= 1024;
}

/**
 * Place an image in the tree of its texture if it fits, a busy tree no
 * other image uses is replaced instead of waited for.  A tree outgrown by
 * the chain is replaced by one holding all levels, an image of another
 * size gets its own tree.
 */
GLboolean r128AllocTexImage( r128ContextPtr rmesa, struct r128_tex_image *img )
{
   struct gl_texture_image *image = &img->base.Base;
   r128TexObjPtr t = r128_tex_obj( image->TexObject );
   struct r128_mipmap_tree *mt = t->mt, *new_mt;
   GLuint first, width0, height0;

   r128FreeTexImage( img );
   if ( !_swrast_init_texture_image( image ) )
      return GL_FALSE;

   if ( mt && r128_mt_fits( mt, image ) ) {
      if ( mt->refcount > 1 || !r128_mt_busy( rmesa, mt ) ) {
	 r128_mt_reference( &img->mt, mt );
	 return GL_TRUE;
      }
      new_mt = r128_mt_create( rmesa, mt->format, mt->firstLevel,
			       mt->lastLevel, mt->width0, mt->height0 );
   } else if ( mt && r128_mt_extends( mt, image, &first, &width0, &height0 ) ) {
      new_mt = r128_mt_create( rmesa, image->TexFormat, first,
			       r128_mt_chain_last( first, width0, height0 ),
			       width0, height0 );
      if ( new_mt )
	 r128_mt_gather( rmesa, t, new_mt );
   } else {
      /* A base level with a mipmap filter gets its whole chain at once,
       * growing the tree later copies the levels by the engine into VRAM
       */
      const GLuint last = (image->Level == t->base.Attrib.BaseLevel &&
			   _mesa_is_mipmap_filter( &t->base.Sampler )) ?
	 r128_mt_chain_last( image->Level, image->Width, image->Height ) :
	 image->Level;

      new_mt = r128_mt_create( rmesa, image->TexFormat, image->Level,
			       last, image->Width, image->Height );
      if ( !new_mt )
	 return GL_FALSE;
      r128_mt_reference( &img->mt, new_mt );
      /* The base level decides the chain of the following images */
      if ( mt && image->Level != t->base.Attrib.BaseLevel ) {
	 r128_mt_reference( &new_mt, NULL );
	 return GL_TRUE;
      }
   }

   if ( !new_mt )
      return GL_FALSE;
   r128_mt_reference( &img->mt, new_mt );
   r128_mt_reference( &t->mt, NULL );
   t->mt = new_mt;
   return GL_TRUE;
}

void r128FreeTexImage( struct r128_tex_image *img )
{
   struct swrast_texture_image *swImage = &img->base;

   r128_mt_reference( &img->mt, NULL );
   free( swImage->ImageSlices );
   swImage->ImageSlices = NULL;
}

/**
 * Bring the levels the hardware reads into one tree and point the texture
 * at them.
 */
GLboolean r128ValidateTexStorage( r128ContextPtr rmesa, r128TexObjPtr t,
				  GLint firstLevel, GLint numLevels )
{
   struct gl_texture_image *base = t->base.Image[0][firstLevel];
   struct r128_mipmap_tree *mt = r128_tex_image( base )->mt;
   GLint i;

   if ( !mt )
      return GL_FALSE;

   for ( i = 1 ; i < numLevels ; i++ )
      if ( r128_tex_image( t->base.Image[0][firstLevel + i] )->mt != mt )
	 break;

   if ( i < numLevels ) {
      mt = r128_mt_create( rmesa, base->TexFormat, firstLevel,
			   r128_mt_chain_last( firstLevel, base->Width,
					       base->Height ),
			   base->Width, base->Height );
      if ( !mt )
	 return GL_FALSE;
      r128_mt_gather( rmesa, t, mt );
      r128_mt_reference( &t->mt, NULL );
      t->mt = mt;

      for ( i = 0 ; i < numLevels ; i++ )
	 if ( r128_tex_image( t->base.Image[0][firstLevel + i] )->mt != mt )
	    return GL_FALSE;
   }

   for ( i = 0 ; i < numLevels ; i++ )
      t->offsets[i] = mt->offsets[firstLevel + i];
   r128_bo_reference( &t->bo, mt->bo );
   return GL_TRUE;
}


/* ================================================================
 * Texture image mapping
 */

/* Column of the region start in a staging row, keeping the byte offsets
 * of the texels within the swap units of the level
 */
static GLuint r128StagingColumn( const struct r128_mipmap_tree *mt, GLuint x )
{
   return (x * mt->cpp % 4) / mt->cpp;
}

/**
 * Stage a write only mapping of a busy level, the engine copies it into
 * the level behind the queued commands at unmap.  Levels narrower than
 * the 8 pixel pitch alignment are only staged whole.
 */
static GLboolean r128MapTexImageStaging( r128ContextPtr rmesa,
					 struct r128_tex_image *img,
					 GLuint x, GLuint y, GLuint w, GLuint h,
					 GLbitfield mode, GLubyte **map,
					 GLint *stride )
{
   struct r128_mipmap_tree *mt = img->mt;
   const GLuint level = img->base.Base.Level;
   const GLuint width = r128_mt_width( mt, level );
   const GLuint height = r128_mt_height( mt, level );
   GLuint column, pitch, bytes;
   GLubyte *base;

   if ( width % 8 == 0 ) {
      column = r128StagingColumn( mt, x );
      pitch = ALIGN( column + w, 8 ) * mt->cpp;
      bytes = pitch * h;
   } else if ( x == 0 && y == 0 && w == width && h == height ) {
      column = 0;
      pitch = width * mt->cpp;
      bytes = ALIGN( pitch * height, 32 );
   } else {
      return GL_FALSE;
   }

   base = r128AllocStaging( rmesa, bytes, &img->map_bo, &img->map_bo_offset );
   if ( !base )
      return GL_FALSE;

   /* Whole rows are converted, the pitch is a multiple of the swap units */
   if ( r128_swap_needed( r128_format_elem_size( mt->format ),
			  rmesa->r128Screen->aperture_swap ) ) {
      img->map_buffer = malloc( bytes );
      if ( !img->map_buffer ) {
	 r128_bo_reference( &img->map_bo, NULL );
	 return GL_FALSE;
      }
      base = img->map_buffer;
   }

   rmesa->staging_maps++;
   img->map_count = 1;
   img->map_mode = mode;
   img->map_size = bytes;
   img->map_bo_pitch = pitch;
   img->map_x = x;
   img->map_y = y;
   img->map_w = w;
   img->map_h = h;
   *map = base + column * mt->cpp;
   *stride = pitch;
   return GL_TRUE;
}

static void r128UnmapTexImageStaging( r128ContextPtr rmesa,
				      struct r128_tex_image *img )
{
   struct r128_mipmap_tree *mt = img->mt;
   const GLuint level = img->base.Base.Level;
   const GLuint width = r128_mt_width( mt, level );
   const GLuint column = r128StagingColumn( mt, img->map_x );
   const GLuint lpitch = r128_mt_pitch( mt, level );
   const unsigned elem = r128_format_elem_size( mt->format );
   const unsigned swap = rmesa->r128Screen->aperture_swap;
   GLubyte *s = r128_bo_map( img->map_bo ), *d, *tmp;
   GLboolean done;
   GLuint row;

   rmesa->staging_maps--;
   if ( img->map_buffer && s )
      r128_copy_swapped( s + img->map_bo_offset, img->map_buffer,
			 img->map_size, elem, swap );

   if ( width % 8 == 0 )
      done = r128EmitBlit( rmesa, mt->cpp, img->map_bo, img->map_bo_offset,
			   img->map_bo_pitch / mt->cpp, column, 0,
			   mt->bo, mt->offsets[level], width,
			   img->map_x, img->map_y, img->map_w, img->map_h, ~0 );
   else
      done = r128CopyLinear( rmesa, img->map_bo, img->map_bo_offset,
			     mt->bo, mt->offsets[level], img->map_size );

   /* Without the engine the CPU writes the region once the level is idle,
    * through whole converted rows of the level if the byte order differs
    */
   if ( !done ) {
      r128FlushCmdBuf( rmesa );
      d = r128_bo_map( mt->bo );
      if ( d && !r128_bo_wait( mt->bo, 0 ) ) {
	 d += mt->offsets[level];
	 if ( !img->map_buffer ) {
	    for ( row = 0 ; s && row < img->map_h ; row++ )
	       memcpy( d + (img->map_y + row) * lpitch + img->map_x * mt->cpp,
		       s + img->map_bo_offset + row * img->map_bo_pitch +
		       column * mt->cpp, img->map_w * mt->cpp );
	 } else if ( width % 8 ) {
	    r128_copy_swapped( d, img->map_buffer, img->map_size, elem, swap );
	 } else if ( (tmp = malloc( lpitch )) ) {
	    for ( row = 0 ; row < img->map_h ; row++ ) {
	       GLubyte *line = d + (img->map_y + row) * lpitch;

	       r128_copy_swapped( tmp, line, lpitch, elem, swap );
	       memcpy( tmp + img->map_x * mt->cpp,
		       img->map_buffer + row * img->map_bo_pitch +
		       column * mt->cpp, img->map_w * mt->cpp );
	       r128_copy_swapped( line, tmp, lpitch, elem, swap );
	    }
	    free( tmp );
	 }
      }
   }

   free( img->map_buffer );
   img->map_buffer = NULL;
   r128_bo_reference( &img->map_bo, NULL );
}

/**
 * Map a region of an image in a tree.  The buffer is mapped directly when
 * its CPU view has the host byte order, other formats are converted
 * through a copy of whole rows (or the whole level if swap units span
 * rows).  Writes to a busy tree are staged.  A second mapping of an image
 * shares the first one, which has to cover the whole level if it is a
 * copy.
 */
void r128MapTexImage( r128ContextPtr rmesa, struct r128_tex_image *img,
		      GLuint x, GLuint y, GLuint w, GLuint h,
		      GLbitfield mode, GLubyte **map, GLint *stride )
{
   struct r128_mipmap_tree *mt = img->mt;
   const GLuint level = img->base.Base.Level;
   const GLuint pitch = r128_mt_pitch( mt, level );
   const GLuint size = pitch * r128_mt_height( mt, level );
   const unsigned elem = r128_format_elem_size( mt->format );
   const unsigned swap = rmesa->r128Screen->aperture_swap;
   uint32_t flags;
   GLuint start, bytes;
   GLubyte *base;

   *map = NULL;
   *stride = 0;

   if ( img->map_count && (img->map_buffer || img->map_bo) ) {
      if ( img->map_bo || img->map_start || img->map_size < size )
	 return;
      img->map_count++;
      img->map_mode |= mode;
      *map = img->map_buffer + y * pitch + x * mt->cpp;
      *stride = pitch;
      return;
   }

   /* Queued vertices may still sample the old contents */
   FLUSH_BATCH( rmesa );
   flags = r128_cmdbuf_bo_flags( &rmesa->cmdbuf, mt->bo );

   if ( !img->map_count &&
	(mode & (GL_MAP_READ_BIT | GL_MAP_WRITE_BIT)) == GL_MAP_WRITE_BIT &&
	(flags || r128_bo_busy( mt->bo )) &&
	r128MapTexImageStaging( rmesa, img, x, y, w, h, mode, map, stride ) )
      return;

   if ( (flags & R128_SUBMIT_BO_WRITE) ||
	(flags && (mode & GL_MAP_WRITE_BIT)) )
      r128FlushCmdBuf( rmesa );
   if ( r128_bo_wait( mt->bo, (mode & GL_MAP_WRITE_BIT) ? 0 :
		      R128_GEM_WAIT_READ ) == -EIO )
      fprintf( stderr, "r128: texture contents lost to an engine reset\n" );

   base = r128_bo_map( mt->bo );
   if ( !base )
      return;
   base += mt->offsets[level];

   if ( !r128_swap_needed( elem, swap ) ) {
      img->map_count++;
      *map = base + y * pitch + x * mt->cpp;
      *stride = pitch;
      return;
   }

   if ( pitch % 4 ) {
      start = 0;
      bytes = ALIGN( size, 4 );
   } else {
      start = y * pitch;
      bytes = h * pitch;
   }

   img->map_buffer = malloc( bytes );
   if ( !img->map_buffer )
      return;

   /* Texels outside of the region are written back as well */
   if ( (mode & GL_MAP_READ_BIT) || x || w != r128_mt_width( mt, level ) ||
	start != y * pitch || bytes != h * pitch )
      r128_copy_swapped( img->map_buffer, base + start, bytes, elem, swap );

   img->map_count = 1;
   img->map_mode = mode;
   img->map_start = start;
   img->map_size = bytes;
   *map = img->map_buffer + (y * pitch - start) + x * mt->cpp;
   *stride = pitch;
}

void r128UnmapTexImage( r128ContextPtr rmesa, struct r128_tex_image *img )
{
   struct r128_mipmap_tree *mt = img->mt;
   GLubyte *base;

   if ( !img->map_count || --img->map_count )
      return;

   if ( img->map_bo ) {
      r128UnmapTexImageStaging( rmesa, img );
   } else if ( img->map_buffer ) {
      if ( img->map_mode & GL_MAP_WRITE_BIT ) {
	 base = r128_bo_map( mt->bo );
	 if ( base )
	    r128_copy_swapped( base + mt->offsets[img->base.Base.Level] +
			       img->map_start, img->map_buffer,
			       img->map_size, r128_format_elem_size( mt->format ),
			       rmesa->r128Screen->aperture_swap );
      }
      free( img->map_buffer );
      img->map_buffer = NULL;
   }
   img->map_mode = 0;
}

/* Map the hardware textures for software rendering read only, swrast
 * would map them for writing as well
 */
void r128MapBoundTextures( struct gl_context *ctx )
{
   GLint unit;
   GLuint level;

   for ( unit = 0 ; unit <= ctx->Texture._MaxEnabledTexImageUnit ; unit++ ) {
      struct gl_texture_object *texObj = ctx->Texture.Unit[unit]._Current;

      if ( !texObj )
	 continue;

      for ( level = texObj->Attrib.BaseLevel ;
	    level < MAX_TEXTURE_LEVELS ; level++ ) {
	 struct gl_texture_image *image = texObj->Image[0][level];
	 struct swrast_texture_image *swImage;
	 GLubyte *map;
	 GLint stride;

	 if ( !image || !r128_tex_image( image )->mt )
	    continue;
	 swImage = swrast_texture_image( image );
	 if ( !swImage->ImageSlices || swImage->ImageSlices[0] )
	    continue;

	 ctx->Driver.MapTextureImage( ctx, image, 0, 0, 0, image->Width,
				      image->Height, GL_MAP_READ_BIT,
				      &map, &stride );
	 swImage->ImageSlices[0] = map;
	 swImage->RowStride = stride;
      }
   }
}


/* ================================================================
 * Engine copies into texture images
 */

/**
 * glCopyTexSubImage from a renderbuffer of the same format by the engine,
 * after a failure the generic path copies all rows again.
 * Rows of window system buffers are copied one by one in reverse order,
 * rows of levels narrower than the 8 pixel pitch alignment are addressed
 * as rows of 8 texels.  Textures with alpha get 1.0 from sources without
 * alpha and for GL_RGB images.
 */
GLboolean r128CopyTexImageBlit( r128ContextPtr rmesa, struct r128_tex_image *img,
				GLint dstx, GLint dsty, struct gl_renderbuffer *rb,
				GLint x, GLint y, GLsizei width, GLsizei height )
{
   struct gl_context *ctx = &rmesa->glCtx;
   struct gl_texture_image *image = &img->base.Base;
   struct r128_mipmap_tree *mt = img->mt;
   struct r128_renderbuffer *src;
   GLuint level, levelw, mask = ~0u;
   GLboolean reverse, narrow, alpha;
   GLint srcy, i, n;

   if ( !mt || img->map_count || ctx->_ImageTransferState ||
	rb->ClassID != R128_RB_CLASS || rb->Format != image->TexFormat ||
	(image->_BaseFormat != GL_RGB && image->_BaseFormat != GL_RGBA) )
      return GL_FALSE;

   src = r128_renderbuffer(rb);
   r128UpdateTextureRenderbuffer( src );
   if ( !src->bo || src->cpp != mt->cpp || src->pitch % src->cpp )
      return GL_FALSE;

   level = image->Level;
   levelw = r128_mt_width( mt, level );
   narrow = levelw % 8 != 0;
   reverse = rb->Name == 0;
   srcy = reverse ? (GLint) rb->Height - y - height : y;

   alpha = _mesa_get_format_bits( mt->format, GL_ALPHA_BITS ) &&
	   (image->_BaseFormat == GL_RGB || rb->_BaseFormat == GL_RGB);
   if ( alpha )
      mask = 0x00ffffff;

   for ( i = 0 ; i < height ; i += n ) {
      const GLint row = reverse ? dsty + height - 1 - i : dsty + i;
      GLint dx = dstx, dy = row, pitch = levelw;

      n = (reverse || narrow) ? 1 : height;
      if ( narrow ) {
	 dx = (row * levelw + dstx) % 8;
	 dy = (row * levelw + dstx) / 8;
	 pitch = 8;
      }

      if ( !r128EmitBlit( rmesa, mt->cpp, src->bo, src->offset,
			  src->pitch / src->cpp, x, srcy + i,
			  mt->bo, mt->offsets[level], pitch, dx, dy,
			  width, n, mask ) ||
	   (alpha && !r128EmitClear( rmesa, mt->cpp, mt->bo,
				     mt->offsets[level], pitch, dx, dy,
				     width, n, 0xff000000, 0xff000000 )) )
	 return GL_FALSE;
   }
   return GL_TRUE;
}
