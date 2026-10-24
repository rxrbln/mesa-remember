/*
 * GLX Hardware Device Driver for Intel i810
 * Copyright (C) 1999 Keith Whitwell
 * Texmem interface changes (C) 2003 Dave Airlie
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * KEITH WHITWELL, OR ANY OTHER CONTRIBUTORS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE
 * OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 */

#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/macros.h"
#include "main/mtypes.h"
#include "main/formats.h"

#include "i810context.h"
#include "i810tex.h"
#include "i810ioctl.h"
#include "i810_swap.h"


void i810DestroyTexObj( i810ContextPtr imesa, i810TextureObjectPtr t )
{
   unsigned i;

   if (imesa != NULL) {
      for (i = 0; i < 2; i++) {
	 if (imesa->CurrentTexObj[i] == t)
	    imesa->CurrentTexObj[i] = NULL;
      }
   }

   /* Pending submissions hold their own reference */
   i810_bo_reference( &t->bo, NULL );
}


/* Copy one mipmap level from the system memory image, all levels share
 * the pitch of the base level.
 */
static void i810UploadTexLevel( i810ContextPtr imesa, i810TextureObjectPtr t,
				GLubyte *map, GLint hwlevel )
{
   struct gl_context *ctx = &imesa->glCtx;
   struct gl_texture_image *texImage =
      t->base.Image[0][t->firstLevel + hwlevel];
   GLubyte *src, *dst;
   GLint srcStride, row, rowBytes;
   unsigned elem;

   if (texImage == NULL)
      return;

   rowBytes = _mesa_format_row_stride( texImage->TexFormat, texImage->Width );
   elem = i810_format_elem_size( texImage->TexFormat );

   ctx->Driver.MapTextureImage( ctx, texImage, 0, 0, 0,
				texImage->Width, texImage->Height,
				GL_MAP_READ_BIT, &src, &srcStride );
   if (!src)
      return;

   dst = map + t->offsets[hwlevel];
   for (row = 0; row < (GLint) texImage->Height; row++) {
      i810_copy_swapped( dst, src, rowBytes, elem );
      dst += t->Pitch;
      src += srcStride;
   }

   ctx->Driver.UnmapTextureImage( ctx, texImage, 0 );
}


/**
 * Make sure the texture images are current in their buffer object.
 *
 * A buffer object still in use by the GPU is replaced instead of waiting
 * for it to become idle.  All levels are uploaded at once.
 */
int i810UploadTexImages( i810ContextPtr imesa, i810TextureObjectPtr t )
{
   const int numLevels = t->lastLevel - t->firstLevel + 1;
   GLubyte *map;
   int i;

   if (t->totalSize == 0)
      return -1;

   if (t->bo && !t->dirty && t->bo->size >= t->totalSize)
      return 0;

   if (!t->bo || t->bo->size < t->totalSize ||
       i810_cmdbuf_references( &imesa->cmdbuf, t->bo ) ||
       i810_bo_busy( t->bo )) {
      struct i810_bo *bo = i810_bo_create( &imesa->i810Screen->bom,
					   ALIGN( t->totalSize, 4096 ) );
      if (!bo)
	 return -1;

      i810_bo_reference( &t->bo, NULL );
      t->bo = bo;
   }

   map = i810_bo_map( t->bo );
   if (!map)
      return -1;

   if (I810_DEBUG & DEBUG_TEXTURE)
      fprintf( stderr, "%s: %d levels, %u bytes\n", __func__,
	       numLevels, t->totalSize );

   for (i = 0; i < numLevels; i++)
      i810UploadTexLevel( imesa, t, map, i );

   t->dirty = GL_FALSE;
   return 0;
}
