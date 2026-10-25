/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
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
 * GARETH HUGHES BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *	Leif Delgass <ldelgass@retinalburn.net>
 *	José Fonseca <j_r_fonseca@yahoo.co.uk>
 */

#include <errno.h>
#include <string.h>

#include "main/macros.h"
#include "main/framebuffer.h"
#include "main/image.h"
#include "main/state.h"
#include "main/stencil.h"
#include "main/fbobject.h"
#include "swrast/swrast.h"

#include "mach64_context.h"
#include "mach64_state.h"
#include "mach64_ioctl.h"
#include "mach64_tex.h"

/* Share of video memory referenced by one submission */
#define MACH64_BATCH_VRAM_PERCENT	70

static void
mach64Submit( mach64ContextPtr mmesa )
{
   if (mmesa->cmdbuf.used == 0)
      return;

   /* Every submission references the sync buffer, see mach64Finish */
   if (mmesa->sync_bo)
      mach64_cmdbuf_add_bo(&mmesa->cmdbuf, mmesa->sync_bo,
                           MACH64_SUBMIT_BO_READ, false);

   if (MACH64_DEBUG & DEBUG_VERBOSE_IOCTL)
      fprintf(stderr, "%s: %u dwords, %u bos\n", __func__,
              mmesa->cmdbuf.used, mmesa->cmdbuf.nr_bos);

   mach64_cmdbuf_submit(&mmesa->cmdbuf, mmesa->mach64Screen->driScreen->fd);

   /* The kernel does not preserve hardware state across submissions. */
   mmesa->dirty |= MACH64_UPLOAD_ALL;
}

/**
 * Make room for ndw dwords referencing the given buffers in the current
 * batch, submitting it first if it would exceed the limits.  Buffers only
 * used as textures may be placed in AGP memory, render targets need video
 * memory.  Returns GL_FALSE if the buffers can never fit together.
 */
GLboolean
mach64ReserveBatch( mach64ContextPtr mmesa, struct mach64_bo *const *bos,
                    const bool *texture, unsigned nr_bos, unsigned ndw )
{
   const mach64ScreenRec *screen = mmesa->mach64Screen;
   const uint64_t rt_limit = screen->vram_avail * MACH64_BATCH_VRAM_PERCENT / 100;
   const uint64_t limit = (screen->vram_avail + screen->agp_size) *
                          MACH64_BATCH_VRAM_PERCENT / 100;
   struct mach64_cmdbuf *cb = &mmesa->cmdbuf;
   uint64_t rt, tex;

   mach64_cmdbuf_extra_size(cb, bos, texture, nr_bos, &rt, &tex);
   if (cb->rt_size + rt > rt_limit ||
       cb->rt_size + cb->tex_size + rt + tex > limit ||
       cb->used + ndw > MACH64_CMDBUF_FLUSH_DWORDS)
      mach64Submit(mmesa);

   mach64_cmdbuf_extra_size(cb, bos, texture, nr_bos, &rt, &tex);
   return rt <= rt_limit && rt + tex <= limit;
}

/**
 * Turn the pending vertices into a vertex packet, preceded by any
 * state changes.
 */
void
mach64FlushVertices( mach64ContextPtr mmesa )
{
   uint32_t *pkt;
   GLuint ndw = mmesa->vert_used / 4;

   mmesa->num_verts = 0;
   if (!ndw)
      return;

   mmesa->vert_used = 0;

   if (!mmesa->draw_rb || !mmesa->draw_rb->bo)
      return;

   if (!mach64EmitHwState(mmesa, ndw + 1))
      return;

   /* The payload stays in the little-endian bus master format */
   pkt = mach64_cmdbuf_packet(&mmesa->cmdbuf, MACH64_PKT_VERTEX, ndw);
   if (pkt)
      memcpy(pkt, mmesa->vert_buf, ndw * 4);

   if (MACH64_DEBUG & DEBUG_ALWAYS_SYNC)
      mach64FlushCmdBuf(mmesa);
}

/**
 * Flush everything queued so far to the kernel.
 */
void
mach64FlushCmdBuf( mach64ContextPtr mmesa )
{
   FLUSH_BATCH(mmesa);
   mach64Submit(mmesa);
}

/**
 * Submit at the end of a frame and wait for the previous frame, so the
 * application can not queue up an unbounded number of frames.
 */
void
mach64FlushFrame( mach64ContextPtr mmesa )
{
   struct mach64_bo **bo = &mmesa->throttle_bo[mmesa->frame & 1];
   struct mach64_bo *prev = mmesa->throttle_bo[(mmesa->frame + 1) & 1];

   FLUSH_BATCH(mmesa);

   if (mmesa->cmdbuf.used) {
      if (!*bo)
         *bo = mach64_bo_create(&mmesa->mach64Screen->bom, 4096,
                                MACH64_GEM_DOMAIN_VRAM);
      if (*bo)
         mach64_cmdbuf_add_bo(&mmesa->cmdbuf, *bo, MACH64_SUBMIT_BO_READ,
                              false);
      mach64Submit(mmesa);
      mmesa->frame++;
   }

   if (prev && !(MACH64_DEBUG & DEBUG_NOWAIT))
      mach64_bo_wait(prev, 0);
}

/**
 * Prepare a renderbuffer for CPU access.
 */
void
mach64WaitRenderbuffer( mach64ContextPtr mmesa, struct mach64_renderbuffer *rb,
                        GLbitfield mode )
{
   if (!rb->bo)
      return;

   if (mach64_cmdbuf_references(&mmesa->cmdbuf, rb->bo) ||
       (mmesa->vert_used && (rb == mmesa->draw_rb || rb == mmesa->depth_rb)))
      mach64FlushCmdBuf(mmesa);

   mach64_bo_wait(rb->bo, (mode & GL_MAP_WRITE_BIT) ? 0 : MACH64_GEM_WAIT_READ);
}

static GLuint
mach64RenderFormat( GLuint cpp )
{
   return cpp == 2 ? MACH64_DATATYPE_RGB565 : MACH64_DATATYPE_ARGB8888;
}

/* Surfaces the engine can address, see the kernel limits */
static GLboolean
mach64SurfaceOk( const struct mach64_renderbuffer *rb )
{
   const GLuint pitch = rb->cpp ? rb->pitch / rb->cpp : 0;

   return rb->bo && (rb->cpp == 2 || rb->cpp == 4) &&
	  pitch && pitch % 8 == 0 && pitch <= 4088;
}

/**
 * Screen to screen copy between two renderbuffers of the same format.
 * Coordinates are buffer relative.
 */
GLboolean
mach64Blit( mach64ContextPtr mmesa,
            struct mach64_renderbuffer *src, GLint srcx, GLint srcy,
            struct mach64_renderbuffer *dst, GLint dstx, GLint dsty,
            GLsizei width, GLsizei height )
{
   struct drm_mach64_pkt_blit *blit;
   struct mach64_bo *bos[2] = { src->bo, dst->bo };
   static const bool tex[2] = { false, false };

   if (!mach64SurfaceOk(src) || !mach64SurfaceOk(dst) || src->cpp != dst->cpp)
      return GL_FALSE;

   FLUSH_BATCH(mmesa);

   if (!mach64ReserveBatch(mmesa, bos, tex, 2, 1 + sizeof(*blit) / 4))
      return GL_FALSE;

   blit = (struct drm_mach64_pkt_blit *)
      mach64_cmdbuf_packet(&mmesa->cmdbuf, MACH64_PKT_BLIT, sizeof(*blit) / 4);
   if (!blit)
      return GL_FALSE;

   blit->src_bo = mach64_cmdbuf_add_bo(&mmesa->cmdbuf, src->bo,
                                       MACH64_SUBMIT_BO_READ, false);
   blit->src_offset = 0;
   blit->src_pitch = src->pitch / src->cpp;
   blit->dst_bo = mach64_cmdbuf_add_bo(&mmesa->cmdbuf, dst->bo,
                                       MACH64_SUBMIT_BO_WRITE, false);
   blit->dst_offset = 0;
   blit->dst_pitch = dst->pitch / dst->cpp;
   blit->format = mach64RenderFormat(dst->cpp);
   blit->src_x = srcx;
   blit->src_y = srcy;
   blit->dst_x = dstx;
   blit->dst_y = dsty;
   blit->width = width;
   blit->height = height;
   blit->write_mask = ~0;

   /* Restore the 3D state before the next primitive */
   mmesa->dirty |= MACH64_UPLOAD_ALL;
   return GL_TRUE;
}

static GLboolean
mach64ClearBuffer( mach64ContextPtr mmesa, struct mach64_renderbuffer *rb,
                   GLint x, GLint y, GLint w, GLint h,
                   GLuint value, GLuint mask )
{
   struct drm_mach64_pkt_clear *clear;
   static const bool tex = false;

   if (!mach64SurfaceOk(rb))
      return GL_FALSE;

   if (!mach64ReserveBatch(mmesa, &rb->bo, &tex, 1, 1 + sizeof(*clear) / 4))
      return GL_FALSE;

   clear = (struct drm_mach64_pkt_clear *)
      mach64_cmdbuf_packet(&mmesa->cmdbuf, MACH64_PKT_CLEAR, sizeof(*clear) / 4);
   if (!clear)
      return GL_FALSE;

   clear->bo = mach64_cmdbuf_add_bo(&mmesa->cmdbuf, rb->bo,
                                    MACH64_SUBMIT_BO_WRITE, false);
   clear->offset = 0;
   clear->pitch = rb->pitch / rb->cpp;
   clear->format = mach64RenderFormat(rb->cpp);
   clear->x = x;
   clear->y = y;
   clear->width = w;
   clear->height = h;
   clear->value = value;
   clear->write_mask = mask;

   mmesa->dirty |= MACH64_UPLOAD_ALL;
   return GL_TRUE;
}

/* ================================================================
 * Buffer clear
 */

static void mach64DDClear( struct gl_context *ctx, GLbitfield mask )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT( ctx );
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   GLint cx, cy, cw, ch;
   GLuint i;

   if ( MACH64_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "mach64DDClear\n");
   }

   mach64PrepareRender( mmesa );
   FLUSH_BATCH( mmesa );

   if (!_mesa_is_winsys_fbo(fb) || (mmesa->Fallback & MACH64_FALLBACK_DISABLE)) {
      _swrast_Clear( ctx, mask );
      return;
   }

   cx = fb->_Xmin;
   cy = fb->_Ymin;
   cw = fb->_Xmax - cx;
   ch = fb->_Ymax - cy;
   if (cw <= 0 || ch <= 0)
      return;

   /* Flip top to bottom */
   cy = fb->Height - cy - ch;

   for (i = 0; i < fb->_NumColorDrawBuffers; i++) {
      gl_buffer_index idx = fb->_ColorDrawBufferIndexes[i];
      struct gl_renderbuffer *rb = fb->_ColorDrawBuffers[i];
      struct mach64_renderbuffer *mrb;
      const GLfloat *c = ctx->Color.ClearColor.f;
      GLubyte ub[4], m[4];
      int j;

      if (idx == BUFFER_NONE || !rb || !(mask & BITFIELD_BIT(idx)))
         continue;

      mrb = mach64_renderbuffer(rb);
      for (j = 0; j < 4; j++) {
         UNCLAMPED_FLOAT_TO_UBYTE(ub[j], c[j]);
         m[j] = GET_COLORMASK_BIT(ctx->Color.ColorMask, i, j) ? 0xff : 0;
      }

      if (mach64ClearBuffer(mmesa, mrb, cx, cy, cw, ch,
                            mach64PackColor(mrb->cpp, ub[0], ub[1], ub[2], ub[3]),
                            mach64PackColor(mrb->cpp, m[0], m[1], m[2], m[3]))) {
         mask &= ~BITFIELD_BIT(idx);
         if (idx == BUFFER_FRONT_LEFT)
            mmesa->front_buffer_dirty = GL_TRUE;
      }
   }

   /* The depth buffer is always 16 bit */
   if ((mask & BUFFER_BIT_DEPTH) && mmesa->depth_rb) {
      if (!ctx->Depth.Mask ||
          mach64ClearBuffer(mmesa, mmesa->depth_rb, cx, cy, cw, ch,
                            (GLuint) (ctx->Depth.Clear * 0xffff), 0xffff))
         mask &= ~BUFFER_BIT_DEPTH;
   }

   if (mask)
      _swrast_Clear( ctx, mask );
}

static void
mach64Finish( struct gl_context *ctx )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);

   ctx->Driver.Flush(ctx, 0);

   if (mmesa->sync_bo)
      mach64_bo_wait(mmesa->sync_bo, 0);
}

static void
mach64Flush( struct gl_context *ctx, unsigned gallium_flush_flags )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);
   __DRIcontext *driContext = mmesa->driContext;

   mach64FlushCmdBuf( mmesa );

   /* Teardown binds the context without a drawable */
   if (mmesa->front_buffer_dirty && ctx->DrawBuffer &&
       _mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      __DRIscreen *const screen = mmesa->mach64Screen->driScreen;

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
mach64TryCopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
                     GLsizei width, GLsizei height,
                     GLint dstx, GLint dsty, GLenum type )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct gl_framebuffer *read_fb = ctx->ReadBuffer;
   struct mach64_renderbuffer *src, *dst;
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

   dst = mach64_renderbuffer(fb->_ColorDrawBuffers[0]);
   src = mach64_renderbuffer(read_fb->_ColorReadBuffer);
   if (!src->bo || !dst->bo)
      return GL_FALSE;

   mach64PrepareRender( mmesa );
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
   if (!mach64Blit( mmesa, src, srcx, read_fb->Height - srcy - height,
                    dst, dstx, fb->Height - dsty - height, width, height ))
      return GL_FALSE;

   if (_mesa_is_front_buffer_drawing(fb))
      mmesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

static void
mach64CopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
                  GLsizei width, GLsizei height,
                  GLint dstx, GLint dsty, GLenum type )
{
   if (!mach64TryCopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type ))
      _swrast_CopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type );
}

void mach64InitIoctlFuncs( struct dd_function_table *functions )
{
   functions->Clear = mach64DDClear;
   functions->Flush = mach64Flush;
   functions->Finish = mach64Finish;
   functions->CopyPixels = mach64CopyPixels;
}
