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

#include "i128_context.h"
#include "i128_ioctl.h"
#include "i128_tex.h"
#include "i128_swap.h"


/* Destroy hardware state associated with texture `t'.
 */
void i128DestroyTexObj( i128ContextPtr mmesa, i128TexObjPtr t )
{
   if ( mmesa != NULL && t == mmesa->CurrentTexObj )
      mmesa->CurrentTexObj = NULL;

   /* Pending submissions hold their own reference */
   i128_bo_reference( &t->bo, NULL );
}


/* Copy a level from the system memory image, rows are stored with the
 * pitch the engine derives for the level.
 */
static void i128UploadImage( i128ContextPtr mmesa,
			     struct gl_texture_image *texImage,
			     GLubyte *map, GLuint pitch )
{
   struct gl_context *ctx = &mmesa->glCtx;
   GLubyte *src, *dst, *tmp = NULL;
   GLint srcStride, row, rowBytes;
   unsigned elem, swap;

   if ( texImage == NULL )
      return;

   rowBytes = _mesa_format_row_stride( texImage->TexFormat, texImage->Width );
   elem = i128_format_elem_size( texImage->TexFormat );
   swap = mmesa->i128Screen->aperture_swap;

   ctx->Driver.MapTextureImage( ctx, texImage, 0, 0, 0,
				texImage->Width, texImage->Height,
				GL_MAP_READ_BIT, &src, &srcStride );
   if ( !src )
      return;

   dst = map;

   /* Swap units may span rows, stage the image first */
   if ( i128_swap_needed( elem, swap ) ) {
      tmp = calloc( 1, ALIGN( pitch * texImage->Height, 4 ) );
      if ( !tmp ) {
	 ctx->Driver.UnmapTextureImage( ctx, texImage, 0 );
	 return;
      }
      dst = tmp;
   }

   for ( row = 0 ; row < (GLint) texImage->Height ; row++ ) {
      memcpy( dst, src, rowBytes );
      dst += pitch;
      src += srcStride;
   }

   ctx->Driver.UnmapTextureImage( ctx, texImage, 0 );

   if ( tmp ) {
      i128_copy_swapped( map, tmp, ALIGN( pitch * texImage->Height, 4 ),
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
int i128UploadTexImages( i128ContextPtr mmesa, i128TexObjPtr t )
{
   GLubyte *map;
   GLuint i;

   if ( (t == NULL) || (t->totalSize == 0) )
      return -1;

   if ( t->bo && !t->dirty && t->bo->size >= t->totalSize )
      return 0;

   if ( !t->bo || t->bo->size < t->totalSize ||
	i128_cmdbuf_references( &mmesa->cmdbuf, t->bo ) ||
	i128_bo_busy( t->bo ) ) {
      struct i128_bo *bo = i128_bo_create( &mmesa->i128Screen->bom,
					       ALIGN( t->totalSize, 4096 ),
					       I128_GEM_DOMAIN_VRAM );
      if ( !bo )
	 return -1;

      i128_bo_reference( &t->bo, NULL );
      t->bo = bo;
   }

   map = i128_bo_map( t->bo );
   if ( !map )
      return -1;

   if ( I128_DEBUG & DEBUG_VERBOSE_API )
      fprintf( stderr, "%s: %u bytes\n", __func__, t->totalSize );

   for ( i = 0 ; i < t->levels ; i++ )
      i128UploadImage( mmesa, t->base.Image[0][t->base.Attrib.BaseLevel + i],
		       map + t->levelOffset[i], t->pitch >> i );

   t->dirty = GL_FALSE;
   return 0;
}
