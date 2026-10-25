/*
 * Copyright 1998-2003 VIA Technologies, Inc. All Rights Reserved.
 * Copyright 2001-2003 S3 Graphics, Inc. All Rights Reserved.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sub license,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
 * VIA, S3 GRAPHICS, AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

/**
 * \file via_ioctl.c
 * Command submission and buffer synchronization.
 *
 * Raw 3D commands collect in the DMA run, which is flushed into the packet
 * stream as a VIA_PKT_HC packet; surface, clip and texture packets go to
 * the packet stream directly.  The packet stream is submitted at the end of
 * a frame, when it grows too large or before CPU access.
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "main/mtypes.h"
#include "main/macros.h"
#include "main/dd.h"
#include "main/framebuffer.h"
#include "main/image.h"
#include "main/state.h"
#include "main/stencil.h"
#include "main/fbobject.h"
#include "swrast/swrast.h"

#include "via_context.h"
#include "via_ioctl.h"
#include "via_state.h"
#include "via_tris.h"
#include "via_3d_reg.h"

/* Share of video memory referenced by one submission */
#define VIA_BATCH_VRAM_PERCENT	70

static void
viaSubmit(struct via_context *vmesa)
{
   if (vmesa->cmdbuf.used == 0)
      return;

   /* Every submission references the sync buffer, see viaWaitIdle */
   if (vmesa->sync_bo)
      via_cmdbuf_add_bo(&vmesa->cmdbuf, vmesa->sync_bo, VIA_SUBMIT_BO_READ,
                        false);

   if (VIA_DEBUG & DEBUG_IOCTL)
      fprintf(stderr, "%s: %u dwords, %u bos\n", __func__,
              vmesa->cmdbuf.used, vmesa->cmdbuf.nr_bos);

   via_cmdbuf_submit(&vmesa->cmdbuf, vmesa->viaScreen->driScrnPriv->fd);

   /* The kernel does not preserve hardware state across submissions. */
   vmesa->emitDirty |= VIA_EMIT_SURFACE | VIA_EMIT_STATE;
}

/**
 * Make room for ndw dwords referencing the given buffers in the current
 * batch, submitting it first if it would exceed the limits.  Buffers only
 * used as textures may be placed in AGP memory, render targets need video
 * memory.  Returns GL_FALSE if the buffers can never fit together.
 */
GLboolean
viaReserveBatch(struct via_context *vmesa, struct via_bo *const *bos,
                const bool *texture, unsigned nr_bos, unsigned ndw)
{
   const viaScreenPrivate *screen = vmesa->viaScreen;
   const uint64_t rt_limit = screen->vram_avail * VIA_BATCH_VRAM_PERCENT / 100;
   const uint64_t limit = (screen->vram_avail + screen->agp_size) *
                          VIA_BATCH_VRAM_PERCENT / 100;
   struct via_cmdbuf *cb = &vmesa->cmdbuf;
   uint64_t rt, tex;

   via_cmdbuf_extra_size(cb, bos, texture, nr_bos, &rt, &tex);
   if (cb->rt_size + rt > rt_limit ||
       cb->rt_size + cb->tex_size + rt + tex > limit ||
       cb->used + ndw > VIA_CMDBUF_FLUSH_DWORDS)
      viaSubmit(vmesa);

   via_cmdbuf_extra_size(cb, bos, texture, nr_bos, &rt, &tex);
   return rt <= rt_limit && rt + tex <= limit;
}

/**
 * Close the raw command run into a VIA_PKT_HC packet.
 */
void
viaFlushDma(struct via_context *vmesa)
{
   GLuint ndw;
   uint32_t *pkt;

   if (VIA_DEBUG & (DEBUG_IOCTL|DEBUG_DMA))
      fprintf(stderr, "%s %u bytes\n", __func__, vmesa->dmaLow);

   if (vmesa->dmaLow == 0)
      return;

   assert(vmesa->dmaLastPrim == 0);

   /* Sections end qword aligned, register sections are padded */
   if (vmesa->dmaLow & 0x4) {
      *(GLuint *)(vmesa->dma + vmesa->dmaLow) = HC_DUMMY;
      vmesa->dmaLow += 4;
   }

   ndw = vmesa->dmaLow / 4;
   vmesa->dmaLow = 0;

   pkt = via_cmdbuf_packet(&vmesa->cmdbuf, VIA_PKT_HC, ndw);
   if (pkt)
      memcpy(pkt, vmesa->dma, ndw * 4);

   if (vmesa->cmdbuf.used > VIA_CMDBUF_FLUSH_DWORDS)
      viaSubmit(vmesa);
}

void viaCheckDma(struct via_context *vmesa, GLuint bytes)
{
    VIA_FINISH_PRIM( vmesa );
    if (vmesa->dmaLow + bytes > VIA_DMA_HIGHWATER) {
	viaFlushDma(vmesa);
    }
}

/**
 * Flush everything queued so far to the kernel.
 */
void
viaFlushCmdBuf(struct via_context *vmesa)
{
   VIA_FLUSH_DMA(vmesa);
   viaSubmit(vmesa);
}

/**
 * Submit at the end of a frame and wait for the previous frame, so the
 * application can not queue up an unbounded number of frames.
 */
void
viaFlushFrame(struct via_context *vmesa)
{
   struct via_bo **bo = &vmesa->throttle_bo[vmesa->frame & 1];
   struct via_bo *prev = vmesa->throttle_bo[(vmesa->frame + 1) & 1];

   VIA_FLUSH_DMA(vmesa);

   if (vmesa->cmdbuf.used) {
      if (!*bo)
         *bo = via_bo_create(&vmesa->viaScreen->bom, 4096,
                             VIA_GEM_DOMAIN_VRAM);
      if (*bo)
         via_cmdbuf_add_bo(&vmesa->cmdbuf, *bo, VIA_SUBMIT_BO_READ, false);
      viaSubmit(vmesa);
      vmesa->frame++;
   }

   if (prev)
      via_bo_wait(prev, 0);
}

/**
 * Prepare a renderbuffer for CPU access.
 */
void
viaWaitRenderbuffer(struct via_context *vmesa, struct via_renderbuffer *rb,
                    GLbitfield mode)
{
   if (!rb->bo)
      return;

   if (via_cmdbuf_references(&vmesa->cmdbuf, rb->bo) ||
       (vmesa->dmaLow && (rb == vmesa->drawRb || rb == vmesa->depthRb)))
      viaFlushCmdBuf(vmesa);

   via_bo_wait(rb->bo, (mode & GL_MAP_WRITE_BIT) ? 0 : VIA_GEM_WAIT_READ);
}

void
viaWaitIdle(struct via_context *vmesa)
{
   viaFlushCmdBuf(vmesa);

   if (vmesa->sync_bo)
      via_bo_wait(vmesa->sync_bo, 0);
}

void viaWrapPrimitive( struct via_context *vmesa )
{
   GLenum renderPrimitive = vmesa->renderPrimitive;
   GLenum hwPrimitive = vmesa->hwPrimitive;

   if (VIA_DEBUG & DEBUG_PRIMS) fprintf(stderr, "%s\n", __func__);

   if (vmesa->dmaLastPrim)
      viaFinishPrimitive( vmesa );

   viaFlushDma(vmesa);

   if (renderPrimitive != GL_POLYGON + 1)
      viaRasterPrimitive( &vmesa->glCtx,
			  renderPrimitive,
			  hwPrimitive );

}

/* ================================================================
 * 2D engine clears and copies
 */

/**
 * Screen to screen copy between two renderbuffers of the same format.
 * Coordinates are buffer relative.
 */
static GLboolean
viaBlit(struct via_context *vmesa,
        struct via_renderbuffer *src, GLint srcx, GLint srcy,
        struct via_renderbuffer *dst, GLint dstx, GLint dsty,
        GLsizei width, GLsizei height)
{
   struct drm_via_pkt_blit *blit;
   struct via_bo *bos[2] = { src->bo, dst->bo };
   static const bool tex[2] = { false, false };

   if (!src->bo || !dst->bo || src->cpp != dst->cpp ||
       src->pitch % 16 || dst->pitch % 16 || width > 2048 || height > 4096)
      return GL_FALSE;

   VIA_FLUSH_DMA(vmesa);

   if (!viaReserveBatch(vmesa, bos, tex, 2, 1 + sizeof(*blit) / 4))
      return GL_FALSE;

   blit = (struct drm_via_pkt_blit *)
      via_cmdbuf_packet(&vmesa->cmdbuf, VIA_PKT_BLIT, sizeof(*blit) / 4);
   if (!blit)
      return GL_FALSE;

   blit->src_bo = via_cmdbuf_add_bo(&vmesa->cmdbuf, src->bo,
                                    VIA_SUBMIT_BO_READ, false);
   blit->src_offset = 0;
   blit->src_pitch = src->pitch;
   blit->dst_bo = via_cmdbuf_add_bo(&vmesa->cmdbuf, dst->bo,
                                    VIA_SUBMIT_BO_WRITE, false);
   blit->dst_offset = 0;
   blit->dst_pitch = dst->pitch;
   blit->cpp = dst->cpp;
   blit->src_x = srcx;
   blit->src_y = srcy;
   blit->dst_x = dstx;
   blit->dst_y = dsty;
   blit->width = width;
   blit->height = height;
   return GL_TRUE;
}

static GLboolean
viaClearBuffer(struct via_context *vmesa, struct via_renderbuffer *rb,
               GLint x, GLint y, GLint w, GLint h,
               GLuint value, GLuint write_mask)
{
   struct drm_via_pkt_clear *clear;
   static const bool tex = false;

   if (!rb->bo || rb->pitch % 16 || w > 2048 || h > 4096)
      return GL_FALSE;

   if (!viaReserveBatch(vmesa, &rb->bo, &tex, 1, 1 + sizeof(*clear) / 4))
      return GL_FALSE;

   clear = (struct drm_via_pkt_clear *)
      via_cmdbuf_packet(&vmesa->cmdbuf, VIA_PKT_CLEAR, sizeof(*clear) / 4);
   if (!clear)
      return GL_FALSE;

   clear->bo = via_cmdbuf_add_bo(&vmesa->cmdbuf, rb->bo,
                                 VIA_SUBMIT_BO_WRITE, false);
   clear->offset = 0;
   clear->pitch = rb->pitch;
   clear->cpp = rb->cpp;
   clear->x = x;
   clear->y = y;
   clear->width = w;
   clear->height = h;
   clear->value = value;
   clear->write_mask = write_mask;
   return GL_TRUE;
}

static GLuint
viaPackColor(GLuint cpp, const GLubyte c[4])
{
   if (cpp == 2)
      return ((c[0] & 0xf8) << 8) | ((c[1] & 0xfc) << 3) | (c[2] >> 3);
   return ((GLuint)c[3] << 24) | (c[0] << 16) | (c[1] << 8) | c[2];
}

static void
viaClear(struct gl_context *ctx, GLbitfield mask)
{
   struct via_context *vmesa = VIA_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   GLint cx, cy, cw, ch;
   GLuint i;

   viaPrepareRender(vmesa);
   VIA_FLUSH_DMA(vmesa);

   if (!_mesa_is_winsys_fbo(fb) || (vmesa->Fallback & VIA_FALLBACK_USER_DISABLE)) {
      _swrast_Clear(ctx, mask);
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
      struct via_renderbuffer *vrb;
      GLubyte ub[4];
      GLuint write_mask = 0;
      int j;

      if (idx == BUFFER_NONE || !rb || !(mask & BITFIELD_BIT(idx)))
         continue;

      vrb = via_renderbuffer(rb);
      for (j = 0; j < 4; j++)
         UNCLAMPED_FLOAT_TO_UBYTE(ub[j], ctx->Color.ClearColor.f[j]);

      /* Byte n of an ARGB8888 pixel is B, G, R, A */
      if (vrb->cpp == 4) {
         write_mask = (GET_COLORMASK_BIT(ctx->Color.ColorMask, i, 2) << 0) |
                      (GET_COLORMASK_BIT(ctx->Color.ColorMask, i, 1) << 1) |
                      (GET_COLORMASK_BIT(ctx->Color.ColorMask, i, 0) << 2) |
                      (GET_COLORMASK_BIT(ctx->Color.ColorMask, i, 3) << 3);
         if (_mesa_get_format_bits(rb->Format, GL_ALPHA_BITS) == 0)
            write_mask |= 0x8;
      } else if (GET_COLORMASK(ctx->Color.ColorMask, i) == 0xf) {
         write_mask = 0x3;
      }

      if (!write_mask)
         continue;

      if (viaClearBuffer(vmesa, vrb, cx, cy, cw, ch,
                         viaPackColor(vrb->cpp, ub), write_mask)) {
         mask &= ~BITFIELD_BIT(idx);
         if (idx == BUFFER_FRONT_LEFT)
            vmesa->front_buffer_dirty = GL_TRUE;
      }
   }

   if (mask & (BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL) && vmesa->depthRb) {
      struct via_renderbuffer *drb = vmesa->depthRb;
      GLuint value = 0, write_mask = 0;
      GLbitfield done = 0;

      if (mask & BUFFER_BIT_DEPTH) {
         if (ctx->Depth.Mask) {
            switch (vmesa->depthBits) {
            case 16:
               value = (GLuint) (ctx->Depth.Clear * 0xffff);
               break;
            case 24:
               value = (GLuint) (ctx->Depth.Clear * 0xffffff) << 8;
               break;
            default:
               value = (GLuint) (ctx->Depth.Clear * 4294967295.0);
               break;
            }
            write_mask |= vmesa->depth_clear_mask;
         }
         done |= BUFFER_BIT_DEPTH;
      }

      /* Only whole stencil bytes can be masked */
      if ((mask & BUFFER_BIT_STENCIL) && vmesa->have_hw_stencil) {
         GLuint smask = ctx->Stencil.WriteMask[0] & 0xff;

         if (smask == 0xff) {
            value |= ctx->Stencil.Clear & 0xff;
            write_mask |= vmesa->stencil_clear_mask;
            done |= BUFFER_BIT_STENCIL;
         } else if (smask == 0) {
            done |= BUFFER_BIT_STENCIL;
         }
      }

      if (!write_mask ||
          viaClearBuffer(vmesa, drb, cx, cy, cw, ch, value, write_mask))
         mask &= ~done;
   }

   if (mask)
      _swrast_Clear(ctx, mask);
}

static void
viaFinish(struct gl_context *ctx)
{
   ctx->Driver.Flush(ctx, 0);
   viaWaitIdle(VIA_CONTEXT(ctx));
}

static void
viaFlush(struct gl_context *ctx, unsigned gallium_flush_flags)
{
   struct via_context *vmesa = VIA_CONTEXT(ctx);
   __DRIcontext *driContext = vmesa->driContext;

   viaFlushCmdBuf(vmesa);

   /* Teardown binds the context without a drawable */
   if (vmesa->front_buffer_dirty && ctx->DrawBuffer &&
       _mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      __DRIscreen *const screen = vmesa->viaScreen->driScrnPriv;

      if (screen->dri2.loader && screen->dri2.loader->base.version >= 2 &&
          screen->dri2.loader->flushFrontBuffer &&
          driContext->driDrawablePriv &&
          driContext->driDrawablePriv->loaderPrivate) {
         /* The loader flushes this context again while copying, rendering
          * to the front buffer sets the flag again
          */
         vmesa->front_buffer_dirty = GL_FALSE;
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
viaTryCopyPixels(struct gl_context *ctx, GLint srcx, GLint srcy,
                 GLsizei width, GLsizei height,
                 GLint dstx, GLint dsty, GLenum type)
{
   struct via_context *vmesa = VIA_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct gl_framebuffer *read_fb = ctx->ReadBuffer;
   struct via_renderbuffer *src, *dst;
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

   dst = via_renderbuffer(fb->_ColorDrawBuffers[0]);
   src = via_renderbuffer(read_fb->_ColorReadBuffer);
   if (!src->bo || !dst->bo)
      return GL_FALSE;

   viaPrepareRender(vmesa);
   _mesa_update_state(ctx);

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
   if (!viaBlit(vmesa, src, srcx, read_fb->Height - srcy - height,
                dst, dstx, fb->Height - dsty - height, width, height))
      return GL_FALSE;

   if (_mesa_is_front_buffer_drawing(fb))
      vmesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

static void
viaCopyPixels(struct gl_context *ctx, GLint srcx, GLint srcy,
              GLsizei width, GLsizei height,
              GLint dstx, GLint dsty, GLenum type)
{
   if (!viaTryCopyPixels(ctx, srcx, srcy, width, height, dstx, dsty, type))
      _swrast_CopyPixels(ctx, srcx, srcy, width, height, dstx, dsty, type);
}

void viaInitIoctlFuncs(struct dd_function_table *functions)
{
   functions->Clear = viaClear;
   functions->Flush = viaFlush;
   functions->Finish = viaFinish;
   functions->CopyPixels = viaCopyPixels;
}
