/*
 * Copyright 2000-2001 VA Linux Systems, Inc.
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
 * VA LINUX SYSTEMS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors:
 *    Keith Whitwell <keith@tungstengraphics.com>
 */

#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/formats.h"
#include "main/macros.h"
#include "main/mtypes.h"
#include "swrast/swrast.h"
#include "util/u_math.h"

#include "mgacontext.h"
#include "mgatex.h"
#include "mgaregs.h"
#include "mgaioctl.h"
#include "mga_xmesa.h"
#include "mga_swap.h"

/**
 * Destroy any device-dependent state associated with the texture.  This may
 * include NULLing out hardware state that points to the texture.
 */
void
mgaDestroyTexObj( mgaContextPtr mmesa, mgaTextureObjectPtr t )
{
   unsigned   i;

   if ( mmesa != NULL ) {
      for ( i = 0 ; i < 2 ; i++ ) {
	 if ( t == mmesa->CurrentTexObj[ i ] )
	    mmesa->CurrentTexObj[ i ] = NULL;
      }
   }

   /* Pending submissions hold their own reference */
   mga_bo_reference( &t->bo, NULL );
}


/**
 * Copy one mipmap level from the system memory image into the buffer
 * object.  Levels are stored with a pitch of their width.
 */
static void mgaUploadLevel( mgaContextPtr mmesa, mgaTextureObjectPtr t,
			    GLubyte *map, GLint hwlevel )
{
   struct gl_context *ctx = &mmesa->glCtx;
   const int level = hwlevel + t->firstLevel;
   struct gl_texture_image *texImage = t->base.Image[0][level];
   GLubyte *src, *dst, *tmp = NULL;
   GLint srcStride, row, rowBytes;
   unsigned elem, swap;

   if ( texImage == NULL )
      return;

   rowBytes = _mesa_format_row_stride( texImage->TexFormat, texImage->Width );
   elem = mga_format_elem_size( texImage->TexFormat );
   swap = mmesa->mgaScreen->aperture_swap;

   ctx->Driver.MapTextureImage( ctx, texImage, 0, 0, 0,
				texImage->Width, texImage->Height,
				GL_MAP_READ_BIT, &src, &srcStride );
   if (!src)
      return;

   dst = map + t->offsets[hwlevel];

   /* Swap units may span rows, stage the level packed first */
   if ( mga_swap_needed( elem, swap ) ) {
      tmp = calloc( 1, ALIGN( rowBytes * texImage->Height, 4 ) );
      if ( !tmp ) {
	 ctx->Driver.UnmapTextureImage( ctx, texImage, 0 );
	 return;
      }
      dst = tmp;
   }

   for ( row = 0 ; row < (GLint) texImage->Height ; row++ ) {
      memcpy( dst, src, rowBytes );
      dst += rowBytes;
      src += srcStride;
   }

   ctx->Driver.UnmapTextureImage( ctx, texImage, 0 );

   if ( tmp ) {
      mga_copy_swapped( map + t->offsets[hwlevel], tmp,
			ALIGN( rowBytes * texImage->Height, 4 ), elem, swap );
      free( tmp );
   }
}


/**
 * Make sure the texture images are current in their buffer object.
 *
 * A buffer object still in use by the GPU is replaced instead of waiting
 * for it to become idle.  All levels are uploaded at once.
 */
int mgaUploadTexImages( mgaContextPtr mmesa, mgaTextureObjectPtr t )
{
   const int numLevels = t->lastLevel - t->firstLevel + 1;
   GLubyte *map;
   int i;

   if ( (t == NULL) || (t->totalSize == 0) )
      return -1;

   if ( t->bo && !t->dirty && t->bo->size >= t->totalSize )
      return 0;

   if ( !t->bo || t->bo->size < t->totalSize ||
	mga_cmdbuf_references( &mmesa->cmdbuf, t->bo ) ||
	mga_bo_busy( t->bo ) ) {
      struct mga_bo *bo = mga_bo_create( &mmesa->mgaScreen->bom,
					 ALIGN( t->totalSize, 4096 ),
					 MGA_GEM_DOMAIN_VRAM );
      if ( !bo )
	 return -1;

      mga_bo_reference( &t->bo, NULL );
      t->bo = bo;
   }

   map = mga_bo_map( t->bo );
   if ( !map )
      return -1;

   if (MGA_DEBUG&DEBUG_VERBOSE_TEXTURE)
      fprintf(stderr, "[%s:%d] upload %d levels, %u bytes\n",
	      __FILE__, __LINE__, numLevels, t->totalSize);

   for ( i = 0 ; i < numLevels ; i++ )
      mgaUploadLevel( mmesa, t, map, i );

   t->dirty = GL_FALSE;
   return 0;
}


/* ================================================================
 * Mipmap tree: the texture images are stored in the buffer object
 */

/* The G400 derives level addresses from 32 byte aligned level sizes */
GLuint mgaTexLevelBytes( mesa_format format, GLuint width, GLuint height )
{
   return ALIGN( _mesa_format_row_stride( format, width ) * height, 32 );
}

static void mga_tree_level_dims( const mgaTextureObjectPtr t, GLuint level,
				 GLuint *width, GLuint *height )
{
   *width = MAX2( t->tree_width >> level, 1 );
   *height = MAX2( t->tree_height >> level, 1 );
}

GLboolean mgaTreeFits( mgaTextureObjectPtr t,
		       const struct gl_texture_image *img )
{
   GLuint w, h;

   if ( !t->tree_levels || img->Level >= t->tree_levels ||
	img->TexFormat != t->tree_format || img->Depth != 1 || img->Face )
      return GL_FALSE;

   mga_tree_level_dims( t, img->Level, &w, &h );
   return img->Width == w && img->Height == h;
}

/* Byte swapping apertures need the staged upload of the system copy */
GLboolean mgaTreeDirectFormat( mgaContextPtr mmesa, mesa_format format )
{
   return !mga_swap_needed( mga_format_elem_size( format ),
			    mmesa->mgaScreen->aperture_swap );
}

/* Levels from level 0 down to 1x1, img gives the size of its level */
static void mga_tree_layout( mgaTextureObjectPtr t,
			     const struct gl_texture_image *img )
{
   GLuint i, size = 0;

   t->tree_format = img->TexFormat;
   t->tree_width = img->Width << img->Level;
   t->tree_height = img->Height << img->Level;
   t->tree_levels = t->base.Target == GL_TEXTURE_RECTANGLE_NV ? 1 :
      MIN2( util_logbase2( MAX2( t->tree_width, t->tree_height ) ) + 1,
	    MAX_TEXTURE_LEVELS );

   for ( i = 0 ; i < t->tree_levels ; i++ ) {
      GLuint w, h;

      mga_tree_level_dims( t, i, &w, &h );
      t->tree_offsets[i] = size;
      size += mgaTexLevelBytes( t->tree_format, w, h );
   }
   t->tree_size = size;
}

GLboolean mgaTreeCreate( mgaContextPtr mmesa, mgaTextureObjectPtr t,
			 const struct gl_texture_image *img )
{
   struct mga_bo *bo;

   mga_tree_layout( t, img );
   bo = mga_bo_create( &mmesa->mgaScreen->bom, ALIGN( t->tree_size, 4096 ),
		       MGA_GEM_DOMAIN_VRAM );
   if ( !bo ) {
      t->tree_levels = 0;
      return GL_FALSE;
   }

   mga_bo_reference( &t->bo, NULL );
   t->bo = bo;
   return GL_TRUE;
}

static void mga_copy_rows( GLubyte *dst, GLint dst_stride,
			   const GLubyte *src, GLint src_stride,
			   GLuint rows, GLuint row_bytes )
{
   GLuint i;

   for ( i = 0 ; i < rows ; i++ )
      memcpy( dst + i * dst_stride, src + i * src_stride, row_bytes );
}

/**
 * Make levels first..last part of one tree.  A level stored elsewhere,
 * e.g. redefined with another size, moves all images into a new tree
 * laid out from the first level; images not fitting it keep a system
 * memory copy.
 */
GLboolean mgaTreeValidate( mgaContextPtr mmesa, mgaTextureObjectPtr t,
			   GLint first, GLint last )
{
   struct gl_context *ctx = &mmesa->glCtx;
   struct gl_texture_image *base = t->base.Image[0][first];
   GLuint old_offsets[MAX_TEXTURE_LEVELS];
   const mesa_format old_format = t->tree_format;
   const GLuint old_width = t->tree_width, old_height = t->tree_height;
   const GLuint old_levels = t->tree_levels, old_size = t->tree_size;
   struct mga_bo *old_bo = NULL;
   GLubyte *old_map = NULL, *map;
   GLboolean need = GL_FALSE;
   GLint i;

   for ( i = first ; i <= last ; i++ ) {
      struct gl_texture_image *img = t->base.Image[0][i];

      if ( img && !mga_tex_image( img )->in_tree )
	 need = GL_TRUE;
   }
   if ( !need )
      return mga_tex_image( base )->in_tree;

   if ( !mgaTreeDirectFormat( mmesa, base->TexFormat ) )
      return GL_FALSE;

   /* Keep the old layout for copying the images out of it */
   memcpy( old_offsets, t->tree_offsets, sizeof( old_offsets ) );
   if ( t->tree_levels && t->bo ) {
      mga_bo_reference( &old_bo, t->bo );
      mga_bo_wait( old_bo, MGA_GEM_WAIT_READ );
      old_map = mga_bo_map( old_bo );
   }

   if ( !mgaTreeCreate( mmesa, t, base ) || !(map = mga_bo_map( t->bo )) ) {
      t->tree_format = old_format;
      t->tree_width = old_width;
      t->tree_height = old_height;
      t->tree_levels = old_levels;
      t->tree_size = old_size;
      memcpy( t->tree_offsets, old_offsets, sizeof( old_offsets ) );
      if ( old_bo )
	 mga_bo_reference( &t->bo, old_bo );
      mga_bo_unref( old_bo );
      return GL_FALSE;
   }

   for ( i = 0 ; i < MAX_TEXTURE_LEVELS ; i++ ) {
      struct gl_texture_image *img = t->base.Image[0][i];
      mga_texture_image *mimg;
      const GLubyte *src;
      GLint src_stride, row_bytes;
      GLubyte *saved = NULL;

      if ( !img )
	 continue;

      mimg = mga_tex_image( img );
      row_bytes = _mesa_format_row_stride( img->TexFormat, img->Width );

      /* Current storage of the image */
      if ( mimg->in_tree ) {
	 if ( !old_map )
	    continue;
	 src = old_map + old_offsets[i];
	 src_stride = row_bytes;
      } else {
	 GLubyte *m;

	 _swrast_map_teximage( ctx, img, 0, 0, 0, img->Width, img->Height,
			       GL_MAP_READ_BIT, &m, &src_stride );
	 src = m;
      }

      if ( mgaTreeFits( t, img ) ) {
	 if ( src )
	    mga_copy_rows( map + t->tree_offsets[i], row_bytes, src,
			   src_stride, img->Height, row_bytes );
	 if ( !mimg->in_tree ) {
	    _swrast_unmap_teximage( ctx, img, 0 );
	    _swrast_free_texture_image_buffer( ctx, img );
	    _swrast_init_texture_image( img );
	    mimg->in_tree = GL_TRUE;
	 }
      } else if ( mimg->in_tree ) {
	 /* Does not fit the new tree, back to a system memory copy */
	 const GLuint bytes = row_bytes * img->Height;

	 saved = malloc( bytes );
	 if ( saved )
	    mga_copy_rows( saved, row_bytes, src, src_stride, img->Height,
			   row_bytes );
	 _swrast_free_texture_image_buffer( ctx, img );
	 mimg->in_tree = GL_FALSE;
	 if ( _swrast_alloc_texture_image_buffer( ctx, img ) && saved ) {
	    GLubyte *dst;
	    GLint dst_stride;

	    _swrast_map_teximage( ctx, img, 0, 0, 0, img->Width, img->Height,
				  GL_MAP_WRITE_BIT, &dst, &dst_stride );
	    if ( dst )
	       mga_copy_rows( dst, dst_stride, saved, row_bytes, img->Height,
			      row_bytes );
	    _swrast_unmap_teximage( ctx, img, 0 );
	 }
	 free( saved );
      } else {
	 _swrast_unmap_teximage( ctx, img, 0 );
      }
   }

   if ( old_bo )
      mga_bo_unref( old_bo );
   return mga_tex_image( base )->in_tree;
}
