/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 1999, 2000 ATI Technologies Inc. and Precision Insight, Inc.,
 *                                                Cedar Park, Texas.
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
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
 * ATI, PRECISION INSIGHT AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
 * USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * Authors:
 *   Gareth Hughes <gareth@valinux.com>
 *   Leif Delgass <ldelgass@retinalburn.net>
 *   Jose Fonseca <j_r_fonseca@yahoo.co.uk>
 */

#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/formats.h"
#include "main/macros.h"
#include "main/mtypes.h"

#include "mach64_context.h"
#include "mach64_ioctl.h"
#include "mach64_tex.h"
#include "mach64_swap.h"


/* Destroy hardware state associated with texture `t'.
 */
void mach64DestroyTexObj( mach64ContextPtr mmesa, mach64TexObjPtr t )
{
   unsigned i;

   if ( mmesa != NULL ) {
      for ( i = 0 ; i < 2 ; i++ ) {
	 if ( t == mmesa->CurrentTexObj[i] )
	    mmesa->CurrentTexObj[i] = NULL;
      }
   }

   /* Pending submissions hold their own reference */
   mach64_bo_reference( &t->bo, NULL );
}


/* Copy a level from the system memory image, rows are stored with a pitch
 * of their width.
 */
static void mach64UploadImage( mach64ContextPtr mmesa,
			       struct gl_texture_image *texImage,
			       GLubyte *map )
{
   struct gl_context *ctx = &mmesa->glCtx;
   GLubyte *src, *dst, *tmp = NULL;
   GLint srcStride, row, rowBytes;
   unsigned elem, swap;

   if ( texImage == NULL )
      return;

   rowBytes = _mesa_format_row_stride( texImage->TexFormat, texImage->Width );
   elem = mach64_format_elem_size( texImage->TexFormat );
   swap = mmesa->mach64Screen->aperture_swap;

   ctx->Driver.MapTextureImage( ctx, texImage, 0, 0, 0,
				texImage->Width, texImage->Height,
				GL_MAP_READ_BIT, &src, &srcStride );
   if ( !src )
      return;

   dst = map;

   /* Swap units may span rows, stage the image packed first */
   if ( mach64_swap_needed( elem, swap ) ) {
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
      mach64_copy_swapped( map, tmp, ALIGN( rowBytes * texImage->Height, 4 ),
			   elem, swap );
      free( tmp );
   }
}


/**
 * Make sure the texture image is current in its buffer object.
 *
 * A buffer object still in use by the GPU is replaced instead of waiting
 * for it to become idle.
 */
int mach64UploadTexImages( mach64ContextPtr mmesa, mach64TexObjPtr t )
{
   GLubyte *map;
   GLuint i;

   if ( (t == NULL) || (t->totalSize == 0) )
      return -1;

   if ( t->bo && !t->dirty && t->bo->size >= t->totalSize )
      return 0;

   if ( !t->bo || t->bo->size < t->totalSize ||
	mach64_cmdbuf_references( &mmesa->cmdbuf, t->bo ) ||
	mach64_bo_busy( t->bo ) ) {
      struct mach64_bo *bo = mach64_bo_create( &mmesa->mach64Screen->bom,
					       ALIGN( t->totalSize, 4096 ),
					       MACH64_GEM_DOMAIN_VRAM );
      if ( !bo )
	 return -1;

      mach64_bo_reference( &t->bo, NULL );
      t->bo = bo;
   }

   map = mach64_bo_map( t->bo );
   if ( !map )
      return -1;

   if ( MACH64_DEBUG & DEBUG_VERBOSE_API )
      fprintf( stderr, "%s: %u bytes\n", __func__, t->totalSize );

   for ( i = 0 ; i < t->levels ; i++ )
      mach64UploadImage( mmesa, t->base.Image[0][t->base.Attrib.BaseLevel + i],
			 map + t->levelOffset[i] );

   t->dirty = GL_FALSE;
   return 0;
}
