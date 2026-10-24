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
