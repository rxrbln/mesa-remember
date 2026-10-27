/* -*- mode: c; c-basic-offset: 3 -*-
 *
 * Copyright 2000 VA Linux Systems Inc., Fremont, California.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * VA LINUX SYSTEMS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF
 * OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/*
 * Original rewrite:
 *	Gareth Hughes <gareth@valinux.com>, 29 Sep - 1 Oct 2000
 *
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *	Brian Paul <brianp@valinux.com>
 *
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "main/macros.h"
#include "main/formats.h"
#include "main/teximage.h"

#include "tdfx_context.h"
#include "tdfx_regs.h"
#include "tdfx_render.h"
#include "tdfx_swap.h"
#include "tdfx_tex.h"
#include "tdfx_texman.h"

/*
 * Texture images live in buffer objects in the layout the texture units
 * address: the largest level first, each level directly after the larger
 * one.  The texture unit computes level addresses from texBaseAddr, the
 * address the 256 level would have, which is 16 byte aligned; the levels
 * start at the sub alignment remainder.
 */

/* Texels of a mip level, log2 size of its wider side l */
uint64_t
tdfx_tex_level_texels(int l, int aspect)
{
   return (1ull << l) << (l > aspect ? l - aspect : 0);
}

/*
 * Offset in texels of a mip level from the start of the 256 level
 * texBaseAddr points at; larger levels (VSA-100 tBig) precede it.
 */
int64_t
tdfx_tex_level_offset(int l, int aspect)
{
   int64_t off = 0;
   int i;

   if (l <= 8) {
      for (i = l + 1; i <= 8; i++)
         off += tdfx_tex_level_texels(i, aspect);
   } else {
      for (i = 9; i <= l; i++)
         off -= tdfx_tex_level_texels(i, aspect);
   }
   return off;
}

/* Copy one level into the staging buffer, stretching the narrow side
 * where the image aspect exceeds the 8:1 the hardware supports.
 */
static void
tdfxTMStageLevel( struct gl_context *ctx, struct gl_texture_image *texImage,
                  GLubyte *dst, GLuint hw_w, GLuint hw_h, GLuint bpp )
{
   GLubyte *src;
   GLint srcStride;
   GLuint x, y;

   ctx->Driver.MapTextureImage( ctx, texImage, 0, 0, 0,
                                texImage->Width, texImage->Height,
                                GL_MAP_READ_BIT, &src, &srcStride );
   if (!src)
      return;

   for (y = 0; y < hw_h; y++) {
      const GLubyte *row = src + (size_t) (y * texImage->Height / hw_h) *
                                 srcStride;

      if (hw_w == texImage->Width) {
         memcpy(dst, row, (size_t) hw_w * bpp);
      } else {
         for (x = 0; x < hw_w; x++)
            memcpy(dst + (size_t) x * bpp,
                   row + (size_t) (x * texImage->Width / hw_w) * bpp, bpp);
      }
      dst += (size_t) hw_w * bpp;
   }

   ctx->Driver.UnmapTextureImage( ctx, texImage, 0 );
}


/* Voodoo2: marks the copy in a TMU as most recently used */
static void
tdfxTMTouchCVG( tdfxScreenPrivate *fxScreen, tdfxTexInfo *ti, GLuint tmu )
{
   simple_mtx_lock( &fxScreen->tex_lock );
   list_del( &ti->tmu_link[tmu] );
   list_addtail( &ti->tmu_link[tmu], &fxScreen->tex_lru[tmu] );
   simple_mtx_unlock( &fxScreen->tex_lock );
}

static void
tdfxTMReleaseCVG( tdfxScreenPrivate *fxScreen, tdfxTexInfo *ti, GLuint tmu )
{
   simple_mtx_lock( &fxScreen->tex_lock );
   list_delinit( &ti->tmu_link[tmu] );
   simple_mtx_unlock( &fxScreen->tex_lock );
   tdfx_bo_reference( &ti->tmu_bo[tmu], NULL );
   ti->tmu_stale[tmu] = GL_FALSE;
}

/*
 * Voodoo2: a buffer object in the texture memory of a TMU.  While it is
 * full, the least recently used textures of that TMU are evicted; with
 * the engine idle their memory is released right away.
 */
static struct tdfx_bo *
tdfxTMAllocCVG( tdfxContextPtr fxMesa, GLuint tmu, GLuint size )
{
   tdfxScreenPrivate *fxScreen = fxMesa->fxScreen;
   const uint32_t domain = tmu ? TDFX_GEM_DOMAIN_TMU1 : TDFX_GEM_DOMAIN_TMU0;
   struct tdfx_bo *bo;

   while (!(bo = tdfx_bo_try_create( &fxScreen->bom, size, domain ))) {
      uint64_t freed = 0;

      tdfxFlushCmdBuf( fxMesa );
      tdfx_bo_wait( fxMesa->sync_bo, 0 );

      simple_mtx_lock( &fxScreen->tex_lock );
      while (freed < size && !list_is_empty( &fxScreen->tex_lru[tmu] )) {
	 tdfxTexInfo *ti = list_first_entry( &fxScreen->tex_lru[tmu],
					     tdfxTexInfo, tmu_link[tmu] );

	 freed += ti->tmu_bo[tmu]->size;
	 list_delinit( &ti->tmu_link[tmu] );
	 tdfx_bo_reference( &ti->tmu_bo[tmu], NULL );
	 ti->tmu_stale[tmu] = GL_FALSE;
	 fxMesa->stats.texSwaps++;
      }
      simple_mtx_unlock( &fxScreen->tex_lock );
      if (!freed)
	 return NULL;
   }
   return bo;
}

/* Texels of a staged row as TDFX_PKT_TEXLOAD dwords, first texel lowest */
static uint32_t *
tdfxTMPackRow( uint32_t *dw, const GLubyte *row, GLuint w, GLuint bpp,
	       GLuint words )
{
   const GLuint per = 4 / bpp;
   GLuint i, j;

   for (i = 0; i < words; i++) {
      uint32_t v = 0;

      for (j = 0; j < per && i * per + j < w; j++) {
	 const GLuint t = i * per + j;

	 v |= (bpp == 2 ? ((const uint16_t *) row)[t] : row[t]) << (j * 8 * bpp);
      }
      *dw++ = v;
   }
   return dw;
}

/*
 * Voodoo2: the levels into the copy in the memory of a TMU, downloaded by
 * the engine in stream order with TDFX_PKT_TEXLOAD.  The other TMU's copy
 * becomes stale when the images changed.
 */
static int
tdfxTMUploadCVG( tdfxContextPtr fxMesa, struct gl_texture_object *tObj,
		 GLuint tmu, int64_t base, GLuint size )
{
   struct gl_context *ctx = &fxMesa->glCtx;
   tdfxScreenPrivate *fxScreen = fxMesa->fxScreen;
   struct tdfx_cmdbuf *cb = &fxMesa->cmdbuf;
   tdfxTexInfo *ti = TDFX_TEXTURE_DATA(tObj);
   const int aspect = abs(ti->aspect);
   const GLuint bpp = SST_TEXFMT_BPP(ti->format);
   const uint32_t tlod = ((uint32_t) aspect << SST_LOD_ASPECT_SHIFT) |
			 (ti->aspect > 0 ? SST_LOD_S_IS_WIDER : 0);
   GLubyte *stage;
   GLboolean partial;
   GLuint t;
   GLint l;

   if (ti->tmu_bo[tmu] && !ti->dirty && !ti->subDirty && !ti->tmu_stale[tmu]) {
      tdfxTMTouchCVG( fxScreen, ti, tmu );
      return 0;
   }
   /* only the written rows when this copy is current otherwise */
   partial = ti->tmu_bo[tmu] && !ti->dirty && !ti->tmu_stale[tmu] &&
	     ti->tmu_bo[tmu]->size >= size;

   fxMesa->stats.reqTexUpload++;

   if (!ti->tmu_bo[tmu] || ti->tmu_bo[tmu]->size < size) {
      tdfxTMReleaseCVG( fxScreen, ti, tmu );
      ti->tmu_bo[tmu] = tdfxTMAllocCVG( fxMesa, tmu, ALIGN(size, 4096) );
      if (!ti->tmu_bo[tmu]) {
	 if (TDFX_DEBUG & DEBUG_VERBOSE_FALL)
	    fprintf( stderr, "tdfx: no room for %u bytes in TMU%u\n", size, tmu );
	 return -1;
      }
   }

   if ((TDFX_DEBUG & DEBUG_VERBOSE_TEX) && !partial)
      fprintf( stderr, "tdfx: texture %u to TMU%u: format %d log2 %d-%d aspect %d "
	       "levels %d-%d base %lld size %u\n", tObj->Name, tmu, ti->format,
	       ti->largeLog2, ti->smallLog2, ti->aspect, ti->minLevel,
	       ti->maxLevel, (long long) base, size );
   stage = malloc( tdfx_tex_level_texels( ti->largeLog2, aspect ) * bpp );
   if (!stage)
      return -1;

   for (l = ti->minLevel; l <= ti->maxLevel; l++) {
      struct gl_texture_image *texImage = tObj->Image[0][l];
      const int lod = ti->largeLog2 - (l - ti->minLevel);
      const int narrow = lod > aspect ? lod - aspect : 0;
      const GLuint hw_w = 1u << (ti->aspect >= 0 ? lod : narrow);
      const GLuint hw_h = 1u << (ti->aspect >= 0 ? narrow : lod);
      const GLuint words = MAX2(1, hw_w * bpp / 4);
      GLuint y0 = 0, y1 = hw_h;
      unsigned ndw;
      struct drm_tdfx_pkt_texload *pkt;
      uint32_t *dw;
      GLuint y;
      int idx;

      if (!texImage || lod < ti->smallLog2)
	 break;
      if (partial) {
	 if (ti->dirtyY0[l] >= ti->dirtyY1[l])
	    continue;
	 /* stretched levels have no row correspondence */
	 if (hw_w == texImage->Width && hw_h == texImage->Height) {
	    y0 = MIN2((GLuint) ti->dirtyY0[l], hw_h - 1);
	    y1 = CLAMP((GLuint) ti->dirtyY1[l], y0 + 1, hw_h);
	 }
	 if (TDFX_DEBUG & DEBUG_VERBOSE_TEX)
	    fprintf( stderr, "tdfx: texture %u level %d rows %u-%u to TMU%u\n",
		     tObj->Name, l, y0, y1, tmu );
      }
      ndw = 6 + (y1 - y0) * words;
      tdfxTMStageLevel( ctx, texImage, stage, hw_w, hw_h, bpp );

      if (ndw + 1 > cb->limit) {
	 if (TDFX_DEBUG & DEBUG_VERBOSE_FALL)
	    fprintf( stderr, "tdfx: level %d of %u dwords over the stream limit\n",
		     lod, ndw );
	 goto fail;
      }
      if (!tdfx_cmdbuf_reserve( cb, ndw ))
	 tdfxFlushCmdBuf( fxMesa );
      idx = tdfx_cmdbuf_add_bo( cb, ti->tmu_bo[tmu], TDFX_SUBMIT_BO_WRITE );
      dw = idx < 0 ? NULL : tdfx_cmdbuf_packet( cb, TDFX_PKT_TEXLOAD, ndw );
      if (!dw)
	 goto fail;

      pkt = (struct drm_tdfx_pkt_texload *) dw;
      pkt->bo = idx;
      pkt->base = (int32_t) base;
      pkt->tlod = tlod;
      pkt->format = ti->format;
      pkt->level = lod;
      pkt->row = y0;
      dw += 6;
      for (y = y0; y < y1; y++)
	 dw = tdfxTMPackRow( dw, stage + (size_t) y * hw_w * bpp, hw_w, bpp,
			     words );
   }
   free( stage );

   /* the download replaced textureMode, tLOD and texBaseAddr of the TMU */
   tdfx_hw_tmu_lost( fxMesa, tmu );

   if (ti->dirty || ti->subDirty) {
      for (t = 0; t < TDFX_NUM_TMU; t++)
	 if (t != tmu && ti->tmu_bo[t])
	    ti->tmu_stale[t] = GL_TRUE;
   }
   ti->tmu_stale[tmu] = GL_FALSE;
   ti->subDirty = GL_FALSE;
   ti->tex_base = (int32_t) base;
   ti->size = size;
   ti->dirty = GL_FALSE;
   tdfxTMTouchCVG( fxScreen, ti, tmu );
   fxMesa->stats.texUpload++;
   fxMesa->stats.memTexUpload += size;
   return 0;

fail:
   free( stage );
   tdfx_hw_tmu_lost( fxMesa, tmu );
   tdfxTMReleaseCVG( fxScreen, ti, tmu );
   return -1;
}


/*
 * Make sure the texture images are current in their buffer object, on the
 * Voodoo2 in the memory of the given TMU.  A buffer still referenced by
 * pending or queued rendering is replaced instead of waiting for it.
 * Returns 0 on success.
 */
int
tdfxTMUploadTexture( tdfxContextPtr fxMesa, struct gl_texture_object *tObj,
		     GLuint tmu )
{
   struct gl_context *ctx = &fxMesa->glCtx;
   tdfxTexInfo *ti = TDFX_TEXTURE_DATA(tObj);
   const int aspect = abs(ti->aspect);
   const int bpp = SST_TEXFMT_BPP(ti->format);
   const int64_t first = tdfx_tex_level_offset(ti->largeLog2, aspect) * bpp;
   const int64_t base = -(first & ~(int64_t) 15);
   const int64_t end = base + (tdfx_tex_level_offset(ti->smallLog2, aspect) +
                               (int64_t) tdfx_tex_level_texels(ti->smallLog2,
                                                               aspect)) * bpp;
   const GLuint size = ALIGN((GLuint) end, 16);
   GLubyte *map, *stage;
   GLint l;

   if (ti->minLevel < 0)
      return -1;
   if (TDFX_IS_CVG(fxMesa))
      return tdfxTMUploadCVG( fxMesa, tObj, tmu, base, size );
   if (ti->bo && !ti->dirty)
      return 0;

   fxMesa->stats.reqTexUpload++;

   if (!ti->bo || ti->bo->size < size ||
       tdfx_cmdbuf_references(&fxMesa->cmdbuf, ti->bo) ||
       tdfx_bo_busy(ti->bo)) {
      struct tdfx_bo *bo = tdfx_bo_create(&fxMesa->fxScreen->bom,
                                          ALIGN(size, 4096),
                                          TDFX_GEM_DOMAIN_VRAM);
      if (!bo)
         return -1;
      tdfx_bo_reference(&ti->bo, NULL);
      ti->bo = bo;
      fxMesa->stats.texSwaps++;
   }

   map = tdfx_bo_map(ti->bo);
   stage = calloc(1, size);
   if (!map || !stage) {
      free(stage);
      return -1;
   }

   for (l = ti->minLevel; l <= ti->maxLevel; l++) {
      struct gl_texture_image *texImage = tObj->Image[0][l];
      const int lod = ti->largeLog2 - (l - ti->minLevel);
      const int narrow = lod > aspect ? lod - aspect : 0;
      const GLuint hw_w = 1u << (ti->aspect >= 0 ? lod : narrow);
      const GLuint hw_h = 1u << (ti->aspect >= 0 ? narrow : lod);
      const int64_t off = base + tdfx_tex_level_offset(lod, aspect) * bpp;

      if (!texImage || lod < ti->smallLog2)
         break;
      tdfxTMStageLevel(ctx, texImage, stage + off, hw_w, hw_h, bpp);
   }

   tdfx_copy_swapped(map, stage, size,
                     tdfx_format_elem_size(tObj->Image[0][ti->minLevel]->TexFormat),
                     fxMesa->fxScreen->swizzle);
   free(stage);

   ti->tex_base = (int32_t) base;
   ti->size = size;
   ti->dirty = GL_FALSE;
   fxMesa->stats.texUpload++;
   fxMesa->stats.memTexUpload += size;
   return 0;
}


/*
 * Called via glDeleteTexture to delete a texture object.
 */
void
tdfxTMFreeTexture( tdfxContextPtr fxMesa, struct gl_texture_object *tObj )
{
   tdfxTexInfo *ti = TDFX_TEXTURE_DATA(tObj);
   GLuint t;

   /* pending submissions and the register shadows hold their own reference */
   tdfx_bo_reference(&ti->bo, NULL);
   for (t = 0; t < TDFX_NUM_TMU; t++)
      tdfxTMReleaseCVG(fxMesa->fxScreen, ti, t);
}
