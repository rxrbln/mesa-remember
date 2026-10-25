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

#include "r128_context.h"
#include "r128_ioctl.h"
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
}


/* Copy one mip level from the system memory image, rows are stored with a
 * pitch of their width.
 */
static void r128UploadLevel( r128ContextPtr rmesa, r128TexObjPtr t,
			     GLubyte *map, GLint hwlevel )
{
   struct gl_context *ctx = &rmesa->glCtx;
   const int level = hwlevel + t->firstLevel;
   struct gl_texture_image *texImage = t->base.Image[0][level];
   GLubyte *src, *dst, *tmp = NULL;
   GLint srcStride, row, rowBytes;
   unsigned elem, swap;

   if ( texImage == NULL )
      return;

   rowBytes = _mesa_format_row_stride( texImage->TexFormat, texImage->Width );
   elem = r128_format_elem_size( texImage->TexFormat );
   swap = rmesa->r128Screen->aperture_swap;

   ctx->Driver.MapTextureImage( ctx, texImage, 0, 0, 0,
				texImage->Width, texImage->Height,
				GL_MAP_READ_BIT, &src, &srcStride );
   if ( !src )
      return;

   dst = map + t->offsets[hwlevel];

   /* Swap units may span rows, stage the level packed first */
   if ( r128_swap_needed( elem, swap ) ) {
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
      r128_copy_swapped( map + t->offsets[hwlevel], tmp,
			 ALIGN( rowBytes * texImage->Height, 4 ), elem, swap );
      free( tmp );
   }
}


/**
 * Make sure the texture images are current in their buffer object.
 *
 * A buffer object still in use by the GPU is replaced instead of waiting
 * for it to become idle.
 */
int r128UploadTexImages( r128ContextPtr rmesa, r128TexObjPtr t )
{
   GLubyte *map;
   int i, numLevels;

   if ( (t == NULL) || (t->totalSize == 0) )
      return -1;

   if ( t->bo && !t->dirty && t->bo->size >= t->totalSize )
      return 0;

   if ( !t->bo || t->bo->size < t->totalSize ||
	r128_cmdbuf_references( &rmesa->cmdbuf, t->bo ) ||
	r128_bo_busy( t->bo ) ) {
      struct r128_bo *bo = r128_bo_create( &rmesa->r128Screen->bom,
					   ALIGN( t->totalSize, 4096 ),
					   R128_GEM_DOMAIN_VRAM );
      if ( !bo )
	 return -1;

      r128_bo_reference( &t->bo, NULL );
      t->bo = bo;
   }

   map = r128_bo_map( t->bo );
   if ( !map )
      return -1;

   numLevels = t->lastLevel - t->firstLevel + 1;
   if ( R128_DEBUG & DEBUG_VERBOSE_API )
      fprintf( stderr, "%s: %d levels, %u bytes\n", __func__,
	       numLevels, t->totalSize );

   for ( i = 0 ; i < numLevels ; i++ )
      r128UploadLevel( rmesa, t, map, i );

   rmesa->setup.tex_cntl_c |= R128_TEX_CACHE_FLUSH;
   rmesa->dirty |= R128_UPLOAD_CONTEXT;
   t->dirty = GL_FALSE;
   return 0;
}
