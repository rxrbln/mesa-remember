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

#include "i128_context.h"
#include "i128_state.h"
#include "i128_ioctl.h"
#include "i128_tex.h"

/* Share of video memory referenced by one submission */
#define I128_BATCH_VRAM_PERCENT	70

/* Prints the packets of the batch, triangle packets as vertex rows */
static void
i128DumpCmds( const struct i128_cmdbuf *cb )
{
   unsigned i = 0, j;

   while (i < cb->used) {
      const unsigned type = I128_PKT_TYPE(cb->buf[i]);
      const unsigned ndw = I128_PKT_NDW(cb->buf[i]);
      const uint32_t *p = cb->buf + i + 1;

      fprintf(stderr, "pkt %u ndw %u:", type, ndw);
      if (type == I128_PKT_TRIANGLES && ndw) {
         const unsigned fmt = p[0];
         const unsigned vdw = 4 + !!(fmt & I128_TRI_W) +
                              !!(fmt & I128_TRI_S) + 2 * !!(fmt & I128_TRI_UV);

         fprintf(stderr, " fmt 0x%x\n", fmt);
         for (j = 1; j + vdw <= ndw; j += vdw) {
            const float *f = (const float *) p + j;

            fprintf(stderr, "  %g %g %g |", f[0], f[1], f[2]);
            for (unsigned k = 0; k < vdw; k++)
               fprintf(stderr, " %08x", p[j + k]);
            fprintf(stderr, "\n");
         }
      } else {
         for (j = 0; j < ndw; j++)
            fprintf(stderr, " %08x", p[j]);
         fprintf(stderr, "\n");
      }
      i += 1 + ndw;
   }
}

static void
i128Submit( i128ContextPtr mmesa )
{
   if (mmesa->cmdbuf.used == 0)
      return;

   /* Every submission references the sync buffer, see i128Finish */
   if (mmesa->sync_bo)
      i128_cmdbuf_add_bo(&mmesa->cmdbuf, mmesa->sync_bo,
                           I128_SUBMIT_BO_READ, false);

   if (I128_DEBUG & DEBUG_VERBOSE_IOCTL)
      fprintf(stderr, "%s: %u dwords, %u bos\n", __func__,
              mmesa->cmdbuf.used, mmesa->cmdbuf.nr_bos);
   if (I128_DEBUG & DEBUG_DUMP_CMDS)
      i128DumpCmds(&mmesa->cmdbuf);

   i128_cmdbuf_submit(&mmesa->cmdbuf, mmesa->i128Screen->driScreen->fd);

   /* The kernel does not preserve hardware state across submissions. */
   mmesa->dirty |= I128_UPLOAD_ALL;
}

/**
 * Make room for ndw dwords referencing the given buffers in the current
 * batch, submitting it first if it would exceed the limits.  Returns
 * GL_FALSE if the buffers can never fit together.
 */
GLboolean
i128ReserveBatch( i128ContextPtr mmesa, struct i128_bo *const *bos,
                  unsigned nr_bos, unsigned ndw )
{
   const i128ScreenRec *screen = mmesa->i128Screen;
   const uint64_t limit = screen->vram_avail * I128_BATCH_VRAM_PERCENT / 100;
   const unsigned max_dw = MIN2( I128_CMDBUF_FLUSH_DWORDS,
                                 screen->max_submit / 4 );
   static const bool tex[8];
   struct i128_cmdbuf *cb = &mmesa->cmdbuf;
   uint64_t rt, t;

   assert( nr_bos <= ARRAY_SIZE(tex) );
   i128_cmdbuf_extra_size(cb, bos, tex, nr_bos, &rt, &t);
   if (cb->rt_size + rt > limit || cb->used + ndw > max_dw) {
      FLUSH_BATCH(mmesa);
      i128Submit(mmesa);
   }

   i128_cmdbuf_extra_size(cb, bos, tex, nr_bos, &rt, &t);
   return rt <= limit;
}

/**
 * Flush everything queued so far to the kernel.
 */
void
i128FlushCmdBuf( i128ContextPtr mmesa )
{
   FLUSH_BATCH(mmesa);
   i128Submit(mmesa);
}

/**
 * Submit at the end of a frame and wait for the previous frame, so the
 * application can not queue up an unbounded number of frames.
 */
void
i128FlushFrame( i128ContextPtr mmesa )
{
   struct i128_bo **bo = &mmesa->throttle_bo[mmesa->frame & 1];
   struct i128_bo *prev = mmesa->throttle_bo[(mmesa->frame + 1) & 1];

   FLUSH_BATCH(mmesa);

   if (mmesa->cmdbuf.used) {
      if (!*bo)
         *bo = i128_bo_create(&mmesa->i128Screen->bom, 4096,
                                I128_GEM_DOMAIN_VRAM);
      if (*bo)
         i128_cmdbuf_add_bo(&mmesa->cmdbuf, *bo, I128_SUBMIT_BO_READ,
                              false);
      i128Submit(mmesa);
      mmesa->frame++;
   }

   if (prev && !(I128_DEBUG & DEBUG_NOWAIT))
      i128_bo_wait(prev, 0);
}

/**
 * Prepare a renderbuffer for CPU access.
 */
void
i128WaitRenderbuffer( i128ContextPtr mmesa, struct i128_renderbuffer *rb,
                        GLbitfield mode )
{
   if (!rb->bo)
      return;

   if (i128_cmdbuf_references(&mmesa->cmdbuf, rb->bo))
      i128FlushCmdBuf(mmesa);

   i128_bo_wait(rb->bo, (mode & GL_MAP_WRITE_BIT) ? 0 : I128_GEM_WAIT_READ);
}

GLuint
i128RenderFormat( GLuint cpp )
{
   return cpp == 2 ? I128_FORMAT_RGB565 : I128_FORMAT_ARGB8888;
}

/* Surfaces the engine can address, see the kernel limits */
static GLboolean
i128SurfaceOk( const struct i128_renderbuffer *rb )
{
   return rb->bo && (rb->cpp == 2 || rb->cpp == 4) &&
	  rb->pitch && rb->pitch % 16 == 0 && rb->pitch <= 4096 * rb->cpp &&
	  rb->base.Base.Width <= 2048 && rb->base.Base.Height <= 2048;
}

/**
 * Screen to screen copy between two renderbuffers of the same format.
 * Coordinates are buffer relative.
 */
GLboolean
i128Blit( i128ContextPtr mmesa,
            struct i128_renderbuffer *src, GLint srcx, GLint srcy,
            struct i128_renderbuffer *dst, GLint dstx, GLint dsty,
            GLsizei width, GLsizei height )
{
   struct drm_i128_pkt_blit *blit;
   struct i128_bo *bos[2] = { src->bo, dst->bo };

   if (!i128SurfaceOk(src) || !i128SurfaceOk(dst) || src->cpp != dst->cpp)
      return GL_FALSE;

   FLUSH_BATCH(mmesa);

   if (!i128ReserveBatch(mmesa, bos, 2, 1 + sizeof(*blit) / 4))
      return GL_FALSE;

   blit = (struct drm_i128_pkt_blit *)
      i128_cmdbuf_packet(&mmesa->cmdbuf, I128_PKT_BLIT, sizeof(*blit) / 4);
   if (!blit)
      return GL_FALSE;

   blit->src_bo = i128_cmdbuf_add_bo(&mmesa->cmdbuf, src->bo,
                                       I128_SUBMIT_BO_READ, false);
   blit->src_offset = src->offset;
   blit->src_pitch = src->pitch;
   blit->dst_bo = i128_cmdbuf_add_bo(&mmesa->cmdbuf, dst->bo,
                                       I128_SUBMIT_BO_WRITE, false);
   blit->dst_offset = dst->offset;
   blit->dst_pitch = dst->pitch;
   blit->format = i128RenderFormat(dst->cpp);
   blit->src_x = srcx;
   blit->src_y = srcy;
   blit->dst_x = dstx;
   blit->dst_y = dsty;
   blit->width = width;
   blit->height = height;

   /* Restore the 3D state before the next primitive */
   mmesa->dirty |= I128_UPLOAD_ALL;
   return GL_TRUE;
}

static GLboolean
i128ClearBuffer( i128ContextPtr mmesa, struct i128_renderbuffer *rb,
                 GLint x, GLint y, GLint w, GLint h, GLuint value )
{
   struct drm_i128_pkt_clear *clear;

   if (!i128SurfaceOk(rb))
      return GL_FALSE;

   FLUSH_BATCH(mmesa);

   if (!i128ReserveBatch(mmesa, &rb->bo, 1, 1 + sizeof(*clear) / 4))
      return GL_FALSE;

   clear = (struct drm_i128_pkt_clear *)
      i128_cmdbuf_packet(&mmesa->cmdbuf, I128_PKT_CLEAR, sizeof(*clear) / 4);
   if (!clear)
      return GL_FALSE;

   clear->bo = i128_cmdbuf_add_bo(&mmesa->cmdbuf, rb->bo,
                                    I128_SUBMIT_BO_WRITE, false);
   clear->offset = rb->offset;
   clear->pitch = rb->pitch;
   clear->format = i128RenderFormat(rb->cpp);
   clear->x = x;
   clear->y = y;
   clear->width = w;
   clear->height = h;
   clear->value = value;

   mmesa->dirty |= I128_UPLOAD_ALL;
   return GL_TRUE;
}

/* ================================================================
 * Buffer clear
 */

static void i128DDClear( struct gl_context *ctx, GLbitfield mask )
{
   i128ContextPtr mmesa = I128_CONTEXT( ctx );
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   GLint cx, cy, cw, ch;
   GLuint i;

   if ( I128_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "i128DDClear\n");
   }

   i128PrepareRender( mmesa );
   FLUSH_BATCH( mmesa );

   if (!_mesa_is_winsys_fbo(fb) || (mmesa->Fallback & I128_FALLBACK_DISABLE)) {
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
      struct i128_renderbuffer *mrb;
      const GLfloat *c = ctx->Color.ClearColor.f;
      GLubyte ub[4];
      int j;

      if (idx == BUFFER_NONE || !rb || !(mask & BITFIELD_BIT(idx)))
         continue;

      /* The plane mask has no effect on this chip */
      if (GET_COLORMASK(ctx->Color.ColorMask, i) != 0xf)
         continue;

      mrb = i128_renderbuffer(rb);
      for (j = 0; j < 4; j++)
         UNCLAMPED_FLOAT_TO_UBYTE(ub[j], c[j]);

      if (i128ClearBuffer(mmesa, mrb, cx, cy, cw, ch,
                          i128PackColor(mrb->cpp, ub[0], ub[1], ub[2], ub[3]))) {
         mask &= ~BITFIELD_BIT(idx);
         if (idx == BUFFER_FRONT_LEFT)
            mmesa->front_buffer_dirty = GL_TRUE;
      }
   }

   /* 16 bit depth or 24 bit in 32 bit words, as the colour */
   if ((mask & BUFFER_BIT_DEPTH) && mmesa->depth_rb) {
      const GLuint max = mmesa->depth_rb->cpp == 2 ? 0xffff : 0xffffff;

      if (!ctx->Depth.Mask ||
          i128ClearBuffer(mmesa, mmesa->depth_rb, cx, cy, cw, ch,
                          (GLuint) (ctx->Depth.Clear * max)))
         mask &= ~BUFFER_BIT_DEPTH;
   }

   if (mask)
      _swrast_Clear( ctx, mask );
}

static void
i128Finish( struct gl_context *ctx )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);

   ctx->Driver.Flush(ctx, 0);

   if (mmesa->sync_bo)
      i128_bo_wait(mmesa->sync_bo, 0);
}

static void
i128Flush( struct gl_context *ctx, unsigned gallium_flush_flags )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);
   __DRIcontext *driContext = mmesa->driContext;

   i128FlushCmdBuf( mmesa );

   /* Teardown binds the context without a drawable */
   if (mmesa->front_buffer_dirty && ctx->DrawBuffer &&
       _mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      __DRIscreen *const screen = mmesa->i128Screen->driScreen;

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
i128TryCopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
                     GLsizei width, GLsizei height,
                     GLint dstx, GLint dsty, GLenum type )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct gl_framebuffer *read_fb = ctx->ReadBuffer;
   struct i128_renderbuffer *src, *dst;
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

   dst = i128_renderbuffer(fb->_ColorDrawBuffers[0]);
   src = i128_renderbuffer(read_fb->_ColorReadBuffer);
   if (!src->bo || !dst->bo)
      return GL_FALSE;

   i128PrepareRender( mmesa );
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
   if (!i128Blit( mmesa, src, srcx, read_fb->Height - srcy - height,
                    dst, dstx, fb->Height - dsty - height, width, height ))
      return GL_FALSE;

   if (_mesa_is_front_buffer_drawing(fb))
      mmesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

static void
i128CopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
                  GLsizei width, GLsizei height,
                  GLint dstx, GLint dsty, GLenum type )
{
   if (!i128TryCopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type ))
      _swrast_CopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type );
}

void i128InitIoctlFuncs( struct dd_function_table *functions )
{
   functions->Clear = i128DDClear;
   functions->Flush = i128Flush;
   functions->Finish = i128Finish;
   functions->CopyPixels = i128CopyPixels;
}
