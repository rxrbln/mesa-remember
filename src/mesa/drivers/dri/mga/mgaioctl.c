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
 */

/**
 * \file mgaioctl.c
 * MGA command submission and buffer synchronization.
 *
 * \author Keith Whitwell <keith@tungstengraphics.com>
 * \author Gareth Hughes <gareth@valinux.com>
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "util/u_endian.h"

#include "main/mtypes.h"
#include "main/macros.h"
#include "main/dd.h"
#include "main/framebuffer.h"
#include "main/image.h"
#include "main/state.h"
#include "main/stencil.h"
#include "main/fbobject.h"
#include "swrast/swrast.h"

#include "mgacontext.h"
#include "mgadd.h"
#include "mgastate.h"
#include "mgaioctl.h"
#include "mgatris.h"
#include "mgaregs.h"

#include "drm-uapi/mga_drm.h"

/* Share of video memory referenced by one submission */
#define MGA_BATCH_VRAM_PERCENT	70

static void
mgaSubmit( mgaContextPtr mmesa )
{
   if (mmesa->cmdbuf.used == 0)
      return;

   /* Every submission references the sync buffer, see mgaFinish */
   if (mmesa->sync_bo)
      mga_cmdbuf_add_bo(&mmesa->cmdbuf, mmesa->sync_bo, MGA_SUBMIT_BO_READ,
                        false);

   if (MGA_DEBUG & DEBUG_VERBOSE_IOCTL)
      fprintf(stderr, "%s: %u dwords, %u bos\n", __func__,
              mmesa->cmdbuf.used, mmesa->cmdbuf.nr_bos);

   mga_cmdbuf_submit(&mmesa->cmdbuf, mmesa->mgaScreen->sPriv->fd);

   /* The kernel does not preserve hardware state across submissions. */
   mmesa->dirty |= MGA_UPLOAD_ALL;
}

/**
 * Make room for ndw dwords referencing the given buffers in the current
 * batch, submitting it first if it would exceed the limits.  Buffers only
 * used as textures may be placed in AGP memory, render targets need video
 * memory.  Returns GL_FALSE if the buffers can never fit together.
 */
GLboolean
mgaReserveBatch( mgaContextPtr mmesa, struct mga_bo *const *bos,
                 const bool *texture, unsigned nr_bos, unsigned ndw )
{
   const mgaScreenPrivate *screen = mmesa->mgaScreen;
   const uint64_t rt_limit = screen->vram_avail * MGA_BATCH_VRAM_PERCENT / 100;
   const uint64_t limit = (screen->vram_avail + screen->agp_size) *
                          MGA_BATCH_VRAM_PERCENT / 100;
   struct mga_cmdbuf *cb = &mmesa->cmdbuf;
   uint64_t rt, tex;

   mga_cmdbuf_extra_size(cb, bos, texture, nr_bos, &rt, &tex);
   if (cb->rt_size + rt > rt_limit ||
       cb->rt_size + cb->tex_size + rt + tex > limit ||
       cb->used + ndw > MGA_CMDBUF_FLUSH_DWORDS)
      mgaSubmit(mmesa);

   mga_cmdbuf_extra_size(cb, bos, texture, nr_bos, &rt, &tex);
   return rt <= rt_limit && rt + tex <= limit;
}

/* Vertex buffer objects in flight at most, beyond that the CPU waits */
#define MGA_VTX_BOS_MAX	16

static struct mga_bo *
mgaVtxCreate( mgaContextPtr mmesa )
{
   mgaScreenPrivate *screen = mmesa->mgaScreen;
   struct mga_bo *bo = NULL;

   /* contiguous memory: halved down to one packet while it fails, kept then */
   while (!bo && screen->vertex_bo_size > screen->vertex_max) {
      bo = mga_bo_create_quiet(&screen->bom, screen->vertex_bo_size,
                               MGA_GEM_DOMAIN_VERTEX);
      if (!bo)
         screen->vertex_bo_size /= 2;
   }
   if (!bo) {
      screen->vertex_bo_size = screen->vertex_max;
      bo = mga_bo_create(&screen->bom, screen->vertex_max, MGA_GEM_DOMAIN_VERTEX);
   }
   if (bo && !mga_bo_map(bo)) {
      mga_bo_unref(bo);
      bo = NULL;
   }
   return bo;
}

GLboolean
mgaVtxInit( mgaContextPtr mmesa )
{
   mmesa->vtx_bo = calloc(MGA_VTX_BOS_MAX, sizeof(*mmesa->vtx_bo));
   if (!mmesa->vtx_bo)
      return GL_FALSE;
   mmesa->vtx_bo[0] = mgaVtxCreate(mmesa);
   if (!mmesa->vtx_bo[0]) {
      free(mmesa->vtx_bo);
      mmesa->vtx_bo = NULL;
      return GL_FALSE;
   }
   mmesa->vtx_nr = 1;
   mmesa->vtx_cur = 0;
   mmesa->vtx_offset = 0;
   mmesa->vb = mmesa->vtx_bo[0]->map;
   return GL_TRUE;
}

void
mgaVtxFini( mgaContextPtr mmesa )
{
   unsigned i;

   if (!mmesa->vtx_bo) {
      free(mmesa->vb);
      return;
   }
   for (i = 0; i < mmesa->vtx_nr; i++)
      mga_bo_unref(mmesa->vtx_bo[i]);
   free(mmesa->vtx_bo);
   mmesa->vtx_bo = NULL;
   mmesa->vb = NULL;
}

/* Room for need bytes at vtx_offset: the next buffer once this one is
 * full, a new one while that is still read by the engine
 */
static void
mgaVtxReserve( mgaContextPtr mmesa, GLuint need )
{
   struct mga_bo *bo = mmesa->vtx_bo[mmesa->vtx_cur];
   unsigned next;

   if (mmesa->vtx_offset + need <= bo->size)
      goto out;

   next = (mmesa->vtx_cur + 1) % mmesa->vtx_nr;
   bo = mmesa->vtx_bo[next];
   if (mmesa->vtx_nr < MGA_VTX_BOS_MAX &&
       (mga_cmdbuf_references(&mmesa->cmdbuf, bo) || mga_bo_busy(bo))) {
      struct mga_bo *nbo = mgaVtxCreate(mmesa);

      if (nbo) {
         next = mmesa->vtx_cur + 1;
         memmove(&mmesa->vtx_bo[next + 1], &mmesa->vtx_bo[next],
                 (mmesa->vtx_nr - next) * sizeof(*mmesa->vtx_bo));
         mmesa->vtx_bo[next] = bo = nbo;
         mmesa->vtx_nr++;
      }
   }
   if (mga_cmdbuf_references(&mmesa->cmdbuf, bo))
      mgaSubmit(mmesa);
   mga_bo_wait(bo, 0);
   mmesa->vtx_cur = next;
   mmesa->vtx_offset = 0;
   /* indices and their vertex block are in one buffer */
   mmesa->ivtx_valid = GL_FALSE;
out:
   mmesa->vb = (GLuint *)((char *)bo->map + mmesa->vtx_offset);
}

/* Past the flushed bytes, room for the next packet of the current mode */
static void
mgaVtxAdvance( mgaContextPtr mmesa, GLuint bytes )
{
   mmesa->vtx_offset = ALIGN(mmesa->vtx_offset + bytes, MGA_VTX_ALIGN);
   mgaVtxReserve(mmesa, mmesa->vb_indexed ? MGA_VTX_ALIGN : mmesa->vb_size);
   if (mmesa->vb_indexed)
      mmesa->vb_size = MIN2(mmesa->vtx_bo[mmesa->vtx_cur]->size - mmesa->vtx_offset,
                            MGA_VTX_IDX_MAX * 2);
}

/* The pending indices into the VB's vertex block */
static void
mgaFlushIndexed( mgaContextPtr mmesa, GLuint bytes )
{
   struct mga_bo *bo = mmesa->vtx_bo[mmesa->vtx_cur];
   struct drm_mga_pkt_vertex_indexed *pkt;
   const unsigned pkt_ndw = sizeof(*pkt) / 4;
   int index;

   if (!mgaEmitHwState(mmesa, 1 + pkt_ndw))
      return;
   index = mga_cmdbuf_add_vertex_bo(&mmesa->cmdbuf, bo);
   pkt = (struct drm_mga_pkt_vertex_indexed *)
      mga_cmdbuf_packet(&mmesa->cmdbuf, MGA_PKT_VERTEX_INDEXED, pkt_ndw);
   if (index < 0 || !pkt)
      return;
   pkt->bo = index;
   pkt->vtx_offset = mmesa->ivtx_offset;
   pkt->vtx_count = mmesa->ivtx_count;
   pkt->idx_offset = mmesa->vtx_offset;
   pkt->idx_count = bytes / 2;
   mgaVtxAdvance(mmesa, bytes);
}

/* Room for bytes of indices: flushed, in a new buffer with the vertex
 * block copied again when this one is full.  GL_FALSE: no room at all.
 */
GLboolean
mgaVtxIndexedRoom( mgaContextPtr mmesa, GLuint bytes )
{
   mgaFlushVertices(mmesa);
   /* the flush may have moved to the next buffer: the block again there */
   if (mmesa->ivtx_valid && mmesa->ivtx_cur == mmesa->vtx_cur &&
       bytes <= mmesa->vb_size)
      return GL_TRUE;
   if (bytes > mmesa->vb_size)
      mgaVtxReserve(mmesa, mmesa->vtx_bo[mmesa->vtx_cur]->size);
   mmesa->ivtx_valid = GL_FALSE;
   return mgaVtxIndexedBegin(mmesa, mmesa->ivtx_count) && bytes <= mmesa->vb_size;
}

/* Back to vertex lists after indexed triangles */
void
mgaVtxListMode( mgaContextPtr mmesa )
{
   mgaFlushVertices(mmesa);
   mmesa->vb_indexed = GL_FALSE;
   mmesa->vb_size = mmesa->mgaScreen->vertex_max;
   mgaVtxReserve(mmesa, mmesa->vb_size);
}

/* The first count vertices of mmesa->verts as the vertex block of indexed
 * triangles, copied once per VB.  GL_FALSE: they do not fit, use lists.
 */
GLboolean
mgaVtxIndexedBegin( mgaContextPtr mmesa, GLuint count )
{
   const GLuint stride = mmesa->mgaScreen->vertex_indexed;
   const GLuint bytes = count * stride;
   const GLuint *src = (const GLuint *)mmesa->verts;
   GLuint *dst, i;

   if (mmesa->ivtx_valid && mmesa->ivtx_cur == mmesa->vtx_cur) {
      if (!mmesa->vb_indexed) {
         mgaFlushVertices(mmesa);
         mmesa->vb_indexed = GL_TRUE;
         mgaVtxAdvance(mmesa, 0);
      }
      /* the advance may have moved to the next buffer */
      if (mmesa->ivtx_valid && mmesa->ivtx_cur == mmesa->vtx_cur)
         return GL_TRUE;
   }

   if (!mmesa->vtx_bo || !stride || stride != mmesa->vertex_size * 4 ||
       !count || count > 0x10000 ||
       bytes + MGA_VTX_ALIGN * 2 > mmesa->vtx_bo[mmesa->vtx_cur]->size)
      return GL_FALSE;

   mgaFlushVertices(mmesa);
   mmesa->vb_indexed = GL_TRUE;
   mmesa->ivtx_valid = GL_FALSE;
   mgaVtxReserve(mmesa, bytes + MGA_VTX_ALIGN * 2);
   if (bytes + MGA_VTX_ALIGN * 2 > mmesa->vtx_bo[mmesa->vtx_cur]->size - mmesa->vtx_offset) {
      mmesa->vb_indexed = GL_FALSE;
      return GL_FALSE;
   }

   /* the engine reads little-endian words */
   dst = mmesa->vb;
#if UTIL_ARCH_BIG_ENDIAN
   for (i = 0; i < bytes / 4; i++)
      dst[i] = util_cpu_to_le32(src[i]);
#else
   (void) i;
   memcpy(dst, src, bytes);
#endif
   mmesa->ivtx_cur = mmesa->vtx_cur;
   mmesa->ivtx_offset = mmesa->vtx_offset;
   mmesa->ivtx_count = count;
   mmesa->ivtx_valid = GL_TRUE;
   mgaVtxAdvance(mmesa, bytes);
   return GL_TRUE;
}

/* The pending vertices in place, handed to the engine by reference */
static void
mgaFlushVertexBo( mgaContextPtr mmesa, GLuint ndw )
{
   struct mga_bo *bo = mmesa->vtx_bo[mmesa->vtx_cur];
   struct drm_mga_pkt_vertex_bo *pkt;
   const unsigned pkt_ndw = sizeof(*pkt) / 4;
   int index;

   if (!mgaEmitHwState(mmesa, 1 + pkt_ndw))
      return;
   index = mga_cmdbuf_add_vertex_bo(&mmesa->cmdbuf, bo);
   pkt = (struct drm_mga_pkt_vertex_bo *)
      mga_cmdbuf_packet(&mmesa->cmdbuf, MGA_PKT_VERTEX_BO, pkt_ndw);
   if (index < 0 || !pkt)
      return;
   pkt->bo = index;
   pkt->offset = mmesa->vtx_offset;
   pkt->size = ndw * 4;
   mgaVtxAdvance(mmesa, ndw * 4);
}

/**
 * Turn the pending vertices into a vertex packet, preceded by any
 * state changes.
 */
void
mgaFlushVertices( mgaContextPtr mmesa )
{
   uint32_t *pkt;
   GLuint bytes = mmesa->vb_used, ndw = bytes / 4;

   if (!bytes)
      return;

   mmesa->vb_used = 0;

   if (!mmesa->draw_rb || !mmesa->draw_rb->bo)
      return;

   if (mmesa->vb_indexed) {
      mgaFlushIndexed(mmesa, bytes);
      return;
   }
   if (mmesa->vtx_bo) {
      mgaFlushVertexBo(mmesa, ndw);
      return;
   }

   if (!mgaEmitHwState(mmesa, ndw + 1))
      return;

   /* the inline packet carries host-endian words */
   pkt = mga_cmdbuf_packet(&mmesa->cmdbuf, MGA_PKT_VERTEX, ndw);
#if UTIL_ARCH_BIG_ENDIAN
   if (pkt) {
      GLuint i;

      for (i = 0; i < ndw; i++)
         pkt[i] = util_le32_to_cpu(mmesa->vb[i]);
   }
#else
   if (pkt)
      memcpy(pkt, mmesa->vb, ndw * 4);
#endif
}

/**
 * Flush everything queued so far to the kernel.
 */
void
mgaFlushCmdBuf( mgaContextPtr mmesa )
{
   FLUSH_BATCH(mmesa);
   mgaSubmit(mmesa);
}

/**
 * Submit at the end of a frame and wait for the previous frame, so the
 * application can not queue up an unbounded number of frames.
 */
void
mgaFlushFrame( mgaContextPtr mmesa )
{
   struct mga_bo **bo = &mmesa->throttle_bo[mmesa->frame & 1];
   struct mga_bo *prev = mmesa->throttle_bo[(mmesa->frame + 1) & 1];

   FLUSH_BATCH(mmesa);

   if (mmesa->cmdbuf.used) {
      if (!*bo)
         *bo = mga_bo_create(&mmesa->mgaScreen->bom, 4096,
                             MGA_GEM_DOMAIN_VRAM);
      if (*bo)
         mga_cmdbuf_add_bo(&mmesa->cmdbuf, *bo, MGA_SUBMIT_BO_READ, false);
      mgaSubmit(mmesa);
      mmesa->frame++;
   }

   if (prev)
      mga_bo_wait(prev, 0);
}

/**
 * Prepare a renderbuffer for CPU access.
 */
void
mgaWaitRenderbuffer( mgaContextPtr mmesa, struct mga_renderbuffer *rb,
                     GLbitfield mode )
{
   if (!rb->bo)
      return;

   if (mga_cmdbuf_references(&mmesa->cmdbuf, rb->bo) ||
       (mmesa->vb_used && (rb == mmesa->draw_rb || rb == mmesa->depth_rb)))
      mgaFlushCmdBuf(mmesa);

   mga_bo_wait(rb->bo, (mode & GL_MAP_WRITE_BIT) ? 0 : MGA_GEM_WAIT_READ);
}

/**
 * Video memory copy between two buffer objects, pitches in pixels.
 */
GLboolean
mgaBlitBo( mgaContextPtr mmesa, GLuint cpp,
           struct mga_bo *src_bo, GLuint src_offset, GLuint src_pitch,
           GLint srcx, GLint srcy,
           struct mga_bo *dst_bo, GLuint dst_offset, GLuint dst_pitch,
           GLint dstx, GLint dsty, GLsizei width, GLsizei height )
{
   struct drm_mga_pkt_blit *blit;
   struct mga_bo *bos[2] = { src_bo, dst_bo };
   static const bool tex[2] = { false, false };

   /* The destination Y addressing (PITCH) takes multiples of 32 pixels,
    * measured: a 16 pixel pitch blit lands every row on the first one
    */
   if (!src_bo || !dst_bo || src_pitch % 8 || dst_pitch % 32 ||
       src_pitch >= 4096 || dst_pitch >= 4096 ||
       src_offset % 8 || dst_offset % 8)
      return GL_FALSE;

   FLUSH_BATCH(mmesa);

   if (!mgaReserveBatch(mmesa, bos, tex, 2, 1 + sizeof(*blit) / 4))
      return GL_FALSE;

   blit = (struct drm_mga_pkt_blit *)
      mga_cmdbuf_packet(&mmesa->cmdbuf, MGA_PKT_BLIT, sizeof(*blit) / 4);
   if (!blit)
      return GL_FALSE;

   blit->src_bo = mga_cmdbuf_add_bo(&mmesa->cmdbuf, src_bo,
                                    MGA_SUBMIT_BO_READ, false);
   blit->src_offset = src_offset;
   blit->src_pitch = src_pitch;
   blit->dst_bo = mga_cmdbuf_add_bo(&mmesa->cmdbuf, dst_bo,
                                    MGA_SUBMIT_BO_WRITE, false);
   blit->dst_offset = dst_offset;
   blit->dst_pitch = dst_pitch;
   blit->cpp = cpp;
   blit->src_x = srcx;
   blit->src_y = srcy;
   blit->dst_x = dstx;
   blit->dst_y = dsty;
   blit->width = width;
   blit->height = height;
   blit->planemask = ~0;

   /* Restore the 3D state before the next primitive */
   mmesa->dirty |= MGA_UPLOAD_ALL;
   return GL_TRUE;
}

/**
 * Screen to screen copy between two renderbuffers of the same format.
 * Coordinates are buffer relative.
 */
GLboolean
mgaBlit( mgaContextPtr mmesa,
         struct mga_renderbuffer *src, GLint srcx, GLint srcy,
         struct mga_renderbuffer *dst, GLint dstx, GLint dsty,
         GLsizei width, GLsizei height )
{
   if (!src->bo || !dst->bo || src->cpp != dst->cpp)
      return GL_FALSE;
   return mgaBlitBo(mmesa, dst->cpp, src->bo, 0, src->pitch / src->cpp,
                    srcx, srcy, dst->bo, 0, dst->pitch / dst->cpp,
                    dstx, dsty, width, height);
}

static GLboolean
mgaClearBuffer( mgaContextPtr mmesa, struct mga_renderbuffer *rb,
                GLint x, GLint y, GLint w, GLint h,
                GLuint value, GLuint mask )
{
   struct drm_mga_pkt_clear *clear;
   static const bool tex = false;

   if (!rb->bo || (rb->pitch / rb->cpp) % 8 || rb->pitch / rb->cpp >= 4096)
      return GL_FALSE;

   if (!mgaReserveBatch(mmesa, &rb->bo, &tex, 1, 1 + sizeof(*clear) / 4))
      return GL_FALSE;

   clear = (struct drm_mga_pkt_clear *)
      mga_cmdbuf_packet(&mmesa->cmdbuf, MGA_PKT_CLEAR, sizeof(*clear) / 4);
   if (!clear)
      return GL_FALSE;

   /* Replicate 16 bit values over the 32 bit color register */
   if (rb->cpp == 2) {
      value = (value & 0xffff) | (value << 16);
      mask = (mask & 0xffff) | (mask << 16);
   }

   clear->bo = mga_cmdbuf_add_bo(&mmesa->cmdbuf, rb->bo,
                                 MGA_SUBMIT_BO_WRITE, false);
   clear->offset = 0;
   clear->pitch = rb->pitch / rb->cpp;
   clear->cpp = rb->cpp;
   clear->x = x;
   clear->y = y;
   clear->width = w;
   clear->height = h;
   clear->value = value;
   clear->mask = mask;

   mmesa->dirty |= MGA_UPLOAD_ALL;
   return GL_TRUE;
}

static void
mgaClear( struct gl_context *ctx, GLbitfield mask )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   GLint cx, cy, cw, ch;
   GLuint i;

   mgaPrepareRender( mmesa );
   FLUSH_BATCH( mmesa );

   if (!_mesa_is_winsys_fbo(fb) || (mmesa->Fallback & MGA_FALLBACK_DISABLE)) {
      _swrast_Clear( ctx, mask );
      return;
   }

   cx = fb->_Xmin;
   cy = fb->_Ymin;
   cw = fb->_Xmax - cx;
   ch = fb->_Ymax - cy;
   if (cw <= 0 || ch <= 0)
      return;

   /* flip top to bottom */
   cy = fb->Height - cy - ch;

   for (i = 0; i < fb->_NumColorDrawBuffers; i++) {
      gl_buffer_index idx = fb->_ColorDrawBufferIndexes[i];
      struct gl_renderbuffer *rb = fb->_ColorDrawBuffers[i];
      struct mga_renderbuffer *mrb;
      const GLfloat *c = ctx->Color.ClearColor.f;
      GLubyte ub[4], m[4];
      int j;

      if (idx == BUFFER_NONE || !rb || !(mask & BITFIELD_BIT(idx)))
         continue;

      mrb = mga_renderbuffer(rb);
      for (j = 0; j < 4; j++) {
         UNCLAMPED_FLOAT_TO_UBYTE(ub[j], c[j]);
         m[j] = GET_COLORMASK_BIT(ctx->Color.ColorMask, i, j) ? 0xff : 0;
      }

      if (mgaClearBuffer(mmesa, mrb, cx, cy, cw, ch,
                         mgaPackColor(mrb->cpp, ub[0], ub[1], ub[2], ub[3]),
                         mgaPackColor(mrb->cpp, m[0], m[1], m[2], m[3]))) {
         mask &= ~BITFIELD_BIT(idx);
         if (idx == BUFFER_FRONT_LEFT)
            mmesa->front_buffer_dirty = GL_TRUE;
      }
   }

   if (mask & (BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL) && mmesa->depth_rb) {
      struct mga_renderbuffer *drb = mmesa->depth_rb;
      GLuint value = 0, wmask = 0;
      GLbitfield done = 0;

      if ((mask & BUFFER_BIT_DEPTH) && ctx->Depth.Mask && drb->cpp == 4 &&
          MGA_IS_G200(mmesa)) {
         /* 32 bit depth: the window z float the engine gets times 2^32 */
         const GLfloat zf = ctx->Depth.Clear * ctx->DrawBuffer->_DepthMaxF /
                            (ctx->DrawBuffer->_DepthMaxF + 1.0f);
         const double z = (double) zf * 4294967296.0;

         value = z >= 4294967295.0 ? 0xffffffff : (GLuint) z;
         wmask |= mmesa->depth_clear_mask;
         done |= BUFFER_BIT_DEPTH;
      } else if ((mask & BUFFER_BIT_DEPTH) && ctx->Depth.Mask) {
         GLuint maxval = (drb->cpp == 2) ? 0xffff : 0xffffff;
         /* rounded like the fragments' depth */
         GLuint z = (GLuint) (ctx->Depth.Clear * maxval + 0.5);

         value |= (drb->cpp == 2) ? z : (z << 8);
         wmask |= mmesa->depth_clear_mask;
         done |= BUFFER_BIT_DEPTH;
      } else if (mask & BUFFER_BIT_DEPTH) {
         done |= BUFFER_BIT_DEPTH;
      }

      if ((mask & BUFFER_BIT_STENCIL) && mmesa->hw_stencil) {
         value |= ctx->Stencil.Clear & mmesa->stencil_clear_mask;
         wmask |= ctx->Stencil.WriteMask[0] & mmesa->stencil_clear_mask;
         done |= BUFFER_BIT_STENCIL;
      }

      if (!wmask || mgaClearBuffer(mmesa, drb, cx, cy, cw, ch, value, wmask))
         mask &= ~done;
   }

   if (mask)
      _swrast_Clear( ctx, mask );
}

static void
mgaFinish( struct gl_context *ctx )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);

   ctx->Driver.Flush(ctx, 0);

   if (mmesa->sync_bo)
      mga_bo_wait(mmesa->sync_bo, 0);
}

static void
mgaFlush( struct gl_context *ctx, unsigned gallium_flush_flags )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   __DRIcontext *driContext = mmesa->driContext;

   mgaFlushCmdBuf( mmesa );

   /* Teardown binds the context without a drawable */
   if (mmesa->front_buffer_dirty && ctx->DrawBuffer &&
       _mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      __DRIscreen *const screen = mmesa->mgaScreen->sPriv;

      if (screen->dri2.loader && screen->dri2.loader->base.version >= 2 &&
          screen->dri2.loader->flushFrontBuffer &&
          driContext->driDrawablePriv &&
          driContext->driDrawablePriv->loaderPrivate) {
         /* The loader flushes this context again while copying, rendering
          * to the front buffer sets the flag again
          */
         mmesa->front_buffer_dirty = GL_FALSE;
         (*screen->dri2.loader->flushFrontBuffer)(driContext->driDrawablePriv,
                       driContext->driDrawablePriv->loaderPrivate);
      }
   }
}

/**
 * CopyPixels with the blitter, without zoom, pixel transfer or per
 * fragment operations.
 */
static GLboolean
mgaTryCopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
		  GLsizei width, GLsizei height,
		  GLint dstx, GLint dsty, GLenum type )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct gl_framebuffer *read_fb = ctx->ReadBuffer;
   struct mga_renderbuffer *src, *dst;
   GLint orig_dstx, orig_dsty, orig_srcx, orig_srcy;

   if (type != GL_COLOR ||
       !_mesa_is_winsys_fbo(fb) || !_mesa_is_winsys_fbo(read_fb) ||
       fb->_NumColorDrawBuffers != 1 || !fb->_ColorDrawBuffers[0] ||
       !read_fb->_ColorReadBuffer ||
       ctx->_ImageTransferState ||
       ctx->Depth.Test || _mesa_stencil_is_enabled(ctx) ||
       ctx->Fog.Enabled || ctx->Texture._MaxEnabledTexImageUnit != -1 ||
       ctx->Color.AlphaEnabled || ctx->Color.BlendEnabled ||
       ctx->Color.ColorLogicOpEnabled ||
       GET_COLORMASK(ctx->Color.ColorMask, 0) != 0xf ||
       ctx->Pixel.ZoomX != 1.0F || ctx->Pixel.ZoomY != 1.0F)
      return GL_FALSE;

   dst = mga_renderbuffer(fb->_ColorDrawBuffers[0]);
   src = mga_renderbuffer(read_fb->_ColorReadBuffer);
   if (!src->bo || !dst->bo)
      return GL_FALSE;

   mgaPrepareRender( mmesa );
   _mesa_update_state( ctx );

   /* Clip to destination buffer. */
   orig_dstx = dstx;
   orig_dsty = dsty;
   if (!_mesa_clip_to_region(fb->_Xmin, fb->_Ymin, fb->_Xmax, fb->_Ymax,
			     &dstx, &dsty, &width, &height))
      return GL_TRUE;
   srcx += dstx - orig_dstx;
   srcy += dsty - orig_dsty;

   /* Clip to source buffer. */
   orig_srcx = srcx;
   orig_srcy = srcy;
   if (!_mesa_clip_to_region(0, 0, read_fb->Width, read_fb->Height,
			     &srcx, &srcy, &width, &height))
      return GL_TRUE;
   dstx += srcx - orig_srcx;
   dsty += srcy - orig_srcy;

   /* Window system buffers are stored top to bottom */
   if (!mgaBlit( mmesa, src, srcx, read_fb->Height - srcy - height,
		 dst, dstx, fb->Height - dsty - height, width, height ))
      return GL_FALSE;

   if (_mesa_is_front_buffer_drawing(fb))
      mmesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

static void
mgaCopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
	       GLsizei width, GLsizei height,
	       GLint dstx, GLint dsty, GLenum type )
{
   if (!mgaTryCopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type ))
      _swrast_CopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type );
}

void mgaInitIoctlFuncs( struct dd_function_table *functions )
{
   functions->Clear = mgaClear;
   functions->Flush = mgaFlush;
   functions->Finish = mgaFinish;
   functions->CopyPixels = mgaCopyPixels;
}
