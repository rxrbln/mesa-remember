/*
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
 * THE AUTHORS AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

/**
 * \file gamma_texmem.c
 * Texture storage in the local buffer.
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "main/mtypes.h"
#include "main/macros.h"

#include "gamma_context.h"
#include "gamma_ioctl.h"

/* Texels of one TEXUPLOAD packet */
#define GAMMA_UPLOAD_CHUNK	16384

/**
 * Create an LB buffer, releasing the storage of the least recently used
 * other textures while the local buffer is exhausted.
 */
static struct gamma_bo *gammaCreateTexBo( gammaContextPtr gmesa,
					  gammaTextureObjectPtr t,
					  uint64_t size )
{
   gammaScreenPtr screen = gmesa->gammaScreen;
   GLboolean idle = GL_FALSE;

   for (;;) {
      struct gamma_bo *bo = gamma_bo_create( &screen->bom, size,
					     GLINT_GEM_DOMAIN_LB );
      gammaTextureObjectPtr victim = NULL, it;

      if (bo || errno != ENOSPC)
	 return bo;

      /* Released buffers are freed once the engine is done with them */
      if (!idle) {
	 gammaFinishRendering( gmesa );
	 idle = GL_TRUE;
      }

      simple_mtx_lock( &screen->tex_lock );
      LIST_FOR_EACH_ENTRY(it, &screen->tex_lru, lru) {
	 if (it != t && it != gmesa->CurrentTexObj) {
	    victim = it;
	    break;
	 }
      }
      if (victim) {
	 list_delinit( &victim->lru );
	 gamma_bo_reference( &victim->bo, NULL );
	 victim->dirty = GL_TRUE;
      }
      simple_mtx_unlock( &screen->tex_lock );

      if (!victim)
	 return NULL;
   }
}

static GLboolean gammaUploadLevel( gammaContextPtr gmesa,
				   gammaTextureObjectPtr t, GLint hwlevel )
{
   struct gl_context *ctx = &gmesa->glCtx;
   struct gl_texture_image *texImage =
      t->base.Image[0][hwlevel + t->firstLevel];
   struct gamma_cmdbuf *cb = &gmesa->cmdbuf;
   const GLuint total = texImage->Width * texImage->Height;
   GLubyte *src;
   GLint srcStride;
   GLuint done = 0;

   ctx->Driver.MapTextureImage( ctx, texImage, 0, 0, 0,
				texImage->Width, texImage->Height,
				GL_MAP_READ_BIT, &src, &srcStride );
   if (!src)
      return GL_FALSE;

   while (done < total) {
      const GLuint n = MIN2(total - done, GAMMA_UPLOAD_CHUNK);
      struct drm_glint_pkt_texupload *up;
      uint32_t *texels;
      GLuint i;

      if (cb->used + 1 + sizeof(*up) / 4 + n > GAMMA_CMDBUF_FLUSH_DWORDS)
	 gammaSubmit( gmesa );

      up = (struct drm_glint_pkt_texupload *)
	 gamma_cmdbuf_packet( cb, GLINT_PKT_TEXUPLOAD, sizeof(*up) / 4 + n );
      if (!up)
	 break;

      up->bo = gamma_cmdbuf_add_bo( cb, t->bo, GLINT_SUBMIT_BO_WRITE );
      up->offset = t->offsets[hwlevel] + done * GLINT_LB_PIXEL_BYTES;
      up->pad[0] = 0;
      up->pad[1] = 0;
      texels = (uint32_t *) (up + 1);

      for (i = 0; i < n; i++) {
	 const GLuint x = (done + i) % texImage->Width;
	 const GLuint y = (done + i) / texImage->Width;

	 memcpy( &texels[i], src + y * srcStride + x * 4, 4 );
      }
      done += n;
   }

   ctx->Driver.UnmapTextureImage( ctx, texImage, 0 );
   return done == total;
}

/**
 * Make sure the texture images are current in their LB buffer.  The
 * downloads are queued in the command stream, ahead of their use.
 */
int gammaUploadTexImages( gammaContextPtr gmesa, gammaTextureObjectPtr t )
{
   gammaScreenPtr screen = gmesa->gammaScreen;
   const int numLevels = t->lastLevel - t->firstLevel + 1;
   int i;

   if (!t->totalSize || !screen->lb_size)
      return -1;

   if (!t->bo || t->bo->size < t->totalSize) {
      struct gamma_bo *bo = gammaCreateTexBo( gmesa, t,
					      ALIGN(t->totalSize, 4096) );

      if (!bo)
	 return -1;
      gamma_bo_reference( &t->bo, NULL );
      t->bo = bo;
      t->dirty = GL_TRUE;
   }

   if (t->dirty) {
      if (GAMMA_DEBUG & DEBUG_VERBOSE_TEXTURE)
	 fprintf(stderr, "%s: %d levels, %u bytes\n", __func__,
		 numLevels, t->totalSize);

      for (i = 0; i < numLevels; i++)
	 if (!gammaUploadLevel( gmesa, t, i ))
	    return -1;
      t->dirty = GL_FALSE;
   }

   simple_mtx_lock( &screen->tex_lock );
   list_del( &t->lru );
   list_addtail( &t->lru, &screen->tex_lru );
   simple_mtx_unlock( &screen->tex_lock );
   return 0;
}

/**
 * Release the LB storage of all textures but the current one, for render
 * buffers that do not fit otherwise.
 */
void gammaReleaseTextures( gammaContextPtr gmesa )
{
   gammaScreenPtr screen = gmesa->gammaScreen;
   gammaTextureObjectPtr it, tmp;

   gammaFinishRendering( gmesa );

   simple_mtx_lock( &screen->tex_lock );
   LIST_FOR_EACH_ENTRY_SAFE(it, tmp, &screen->tex_lru, lru) {
      if (it == gmesa->CurrentTexObj)
	 continue;
      list_delinit( &it->lru );
      gamma_bo_reference( &it->bo, NULL );
      it->dirty = GL_TRUE;
   }
   simple_mtx_unlock( &screen->tex_lock );
}
