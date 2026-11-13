/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file lynx3d_ioctl.c
 * Submission, fences, clears and buffer copies.
 *
 * Every submission starts with the full register state (other clients
 * may change it); primitives follow as vertex packets.  Colour clears
 * and 0820 Z clears are kernel FILL packets, 0720 Z clears of the whole
 * buffer the zero cycle clear of CMD2 bit 29 (D3D-NOTES "Z clear").
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <xf86drm.h>

#include "main/mtypes.h"
#include "main/macros.h"
#include "main/dd.h"
#include "main/framebuffer.h"
#include "main/image.h"
#include "main/state.h"
#include "main/fbobject.h"
#include "main/stencil.h"
#include "swrast/swrast.h"

#include "lynx3d_context.h"
#include "lynx3d_ioctl.h"
#include "lynx3d_state.h"

static int
lynx3dWaitSeqno(struct lynx3d_context *lmesa, uint64_t seqno)
{
   struct drm_lynx3d_wait req;

   memset(&req, 0, sizeof(req));
   req.seqno = seqno;
   if (drmIoctl(lmesa->screen->driScreen->fd, DRM_IOCTL_LYNX3D_WAIT, &req))
      return -errno;
   return 0;
}

static void
lynx3dSubmit(struct lynx3d_context *lmesa)
{
   struct lynx3d_cmdbuf *cb = &lmesa->cmdbuf;
   uint64_t seqno = 0;

   if (cb->used == 0)
      return;

   if (LYNX3D_DEBUG & DEBUG_IOCTL)
      fprintf(stderr, "%s: %u dwords, %u bos, %u relocs\n", __func__,
              cb->used, cb->nr_bos, cb->nr_relocs);
   if (LYNX3D_DEBUG & DEBUG_DUMP)
      lynx3d_cmdbuf_dump(cb);

   if (lynx3d_cmdbuf_submit(cb, lmesa->screen->driScreen->fd, &seqno) == 0)
      lmesa->last_seqno = seqno;
   /* the staging data of this submission is free once it completed */
   for (unsigned i = 0; i < lmesa->nr_staging; i++) {
      if (lmesa->staging[i].in_batch) {
         lmesa->staging[i].seqno = lmesa->last_seqno;
         lmesa->staging[i].in_batch = false;
      }
   }

   lmesa->dirty |= LYNX3D_UPLOAD_ALL;
   lmesa->gen++;
}

void
lynx3dFlushCmdBuf(struct lynx3d_context *lmesa)
{
   lynx3dSubmit(lmesa);
}

uint32_t *
lynx3dReserveSlow(struct lynx3d_context *lmesa, unsigned ndw)
{
   struct lynx3d_cmdbuf *cb = &lmesa->cmdbuf;

   if (!lmesa->draw_rb || !lmesa->draw_rb->bo || lmesa->clip_empty)
      return NULL;
   if (cb->used + ndw + 64 + LYNX3D_PALETTE_DWORDS > lmesa->stream_limit)
      lynx3dSubmit(lmesa);
   if (lmesa->dirty && !lynx3dEmitState(lmesa))
      return NULL;
   if (!lynx3d_cmdbuf_reserve(cb, ndw))
      return NULL;
   if (lmesa->glCtx.DrawBuffer &&
       lmesa->glCtx.DrawBuffer->_ColorDrawBufferIndexes[0] == BUFFER_FRONT_LEFT)
      lmesa->front_buffer_dirty = true;
   return cb->buf + cb->used;
}

/*
 * Submit at the end of a frame and wait for the frame before, so at most
 * one frame is queued.
 */
void
lynx3dFlushFrame(struct lynx3d_context *lmesa)
{
   const uint64_t prev = lmesa->frame_seqno[(lmesa->frame_count + 1) & 1];

   lynx3dFlushCmdBuf(lmesa);
   lmesa->frame_seqno[lmesa->frame_count & 1] = lmesa->last_seqno;
   lmesa->frame_count++;

   if (prev)
      lynx3dWaitSeqno(lmesa, prev);
}

/* Room for a 2D packet of ndw dwords on the given buffers */
static bool
lynx3dBegin2D(struct lynx3d_context *lmesa, unsigned ndw)
{
   if (lmesa->cmdbuf.used + ndw + 64 > lmesa->stream_limit)
      lynx3dSubmit(lmesa);
   return lynx3d_cmdbuf_reserve(&lmesa->cmdbuf, ndw);
}

static bool
lynx3d_seqno_busy(struct lynx3d_context *lmesa, uint64_t seqno)
{
   struct drm_lynx3d_wait req;

   memset(&req, 0, sizeof(req));
   req.seqno = seqno;
   req.flags = LYNX3D_WAIT_NOWAIT;
   return seqno && drmIoctl(lmesa->screen->driScreen->fd, DRM_IOCTL_LYNX3D_WAIT, &req) &&
          errno == EBUSY;
}

/* A new staging chunk at index i of the ring */
static bool
lynx3d_staging_add(struct lynx3d_context *lmesa)
{
   struct lynx3d_staging *st = realloc(lmesa->staging,
                                       (lmesa->nr_staging + 1) * sizeof(*st));
   struct lynx3d_bo *bo;

   if (!st)
      return false;
   lmesa->staging = st;
   bo = lynx3d_bo_create(&lmesa->screen->bom, LYNX3D_STAGING_SIZE,
                         LYNX3D_GEM_DOMAIN_SYSTEM);
   if (!bo)
      return false;
   st = &lmesa->staging[lmesa->nr_staging];
   memset(st, 0, sizeof(*st));
   st->bo = bo;
   st->map = lynx3d_bo_map(bo);
   if (!st->map) {
      lynx3d_bo_unref(bo);
      return false;
   }
   lmesa->nr_staging++;
   return true;
}

/*
 * size bytes of upload staging: the current chunk, else the next one of
 * the ring when the GPU is done with it, else a new chunk up to
 * LYNX3D_STAGING_MAX, else the batch is submitted and the next waited for
 */
uint8_t *
lynx3dStagingAlloc(struct lynx3d_context *lmesa, uint32_t size,
                   unsigned *staging, uint32_t *offset)
{
   struct lynx3d_staging *st;
   unsigned next;

   size = ALIGN(size, LYNX3D_UPLOAD_ALIGN);
   if (size > LYNX3D_STAGING_SIZE)
      return NULL;
   if (!lmesa->nr_staging && !lynx3d_staging_add(lmesa))
      return NULL;

   st = &lmesa->staging[lmesa->cur_staging];
   if (st->used + size > LYNX3D_STAGING_SIZE) {
      next = (lmesa->cur_staging + 1) % lmesa->nr_staging;
      st = &lmesa->staging[next];
      if (st->in_batch || lynx3d_seqno_busy(lmesa, st->seqno)) {
         if (lmesa->nr_staging < LYNX3D_STAGING_MAX && lynx3d_staging_add(lmesa)) {
            /* the new chunk goes after the current one in the ring */
            const struct lynx3d_staging n = lmesa->staging[lmesa->nr_staging - 1];

            next = lmesa->cur_staging + 1;
            memmove(&lmesa->staging[next + 1], &lmesa->staging[next],
                    (lmesa->nr_staging - 1 - next) * sizeof(*st));
            lmesa->staging[next] = n;
         } else {
            if (st->in_batch)
               lynx3dFlushCmdBuf(lmesa);
            lynx3dWaitSeqno(lmesa, st->seqno);
         }
         st = &lmesa->staging[next];
      }
      st->used = 0;
      lmesa->cur_staging = next;
   }

   *staging = lmesa->cur_staging;
   *offset = st->used;
   st->used += size;
   st->in_batch = true;
   return st->map + *offset;
}

/* UPLOAD packet: size bytes from staging to dst + dst_offset, before the draws using it */
bool
lynx3dUpload(struct lynx3d_context *lmesa, unsigned staging, uint32_t src_offset,
             struct lynx3d_bo *dst, uint32_t dst_offset, uint32_t size)
{
   struct drm_lynx3d_kpkt_upload *up;
   int sbo, dbo;

   if (!lynx3dBegin2D(lmesa, 1 + sizeof(*up) / 4))
      return false;
   /* a submission before the packet would have released the staging chunk */
   lmesa->staging[staging].in_batch = true;
   sbo = lynx3d_cmdbuf_add_bo(&lmesa->cmdbuf, lmesa->staging[staging].bo,
                              LYNX3D_SUBMIT_BO_READ);
   dbo = lynx3d_cmdbuf_add_bo(&lmesa->cmdbuf, dst, LYNX3D_SUBMIT_BO_WRITE);
   if (sbo < 0 || dbo < 0)
      return false;
   up = lynx3d_cmdbuf_kpkt(&lmesa->cmdbuf, LYNX3D_KPKT_UPLOAD, sizeof(*up) / 4);
   if (!up)
      return false;
   up->src_bo = sbo;
   up->src_offset = src_offset;
   up->dst_bo = dbo;
   up->dst_offset = dst_offset;
   up->size = ALIGN(size, LYNX3D_UPLOAD_ALIGN);
   lmesa->dirty |= LYNX3D_UPLOAD_REGS;
   return true;
}

void
lynx3dStagingFini(struct lynx3d_context *lmesa)
{
   unsigned i;

   for (i = 0; i < lmesa->nr_staging; i++)
      lynx3d_bo_unref(lmesa->staging[i].bo);
   free(lmesa->staging);
   lmesa->staging = NULL;
   lmesa->nr_staging = 0;
}

/* Limits of the kernel's 2D packets */
static bool
lynx3d_2d_ok(const struct lynx3d_renderbuffer *rb)
{
   return rb->bo && (rb->cpp == 2 || rb->cpp == 4) && rb->pitch % 16 == 0;
}

bool
lynx3dFill(struct lynx3d_context *lmesa, struct lynx3d_renderbuffer *rb,
           unsigned x, unsigned y, unsigned w, unsigned h, uint32_t value)
{
   struct drm_lynx3d_kpkt_fill *fill;
   int bo;

   if (!lynx3d_2d_ok(rb) || !lynx3dBegin2D(lmesa, 1 + sizeof(*fill) / 4))
      return false;

   bo = lynx3d_cmdbuf_add_bo(&lmesa->cmdbuf, rb->bo, LYNX3D_SUBMIT_BO_WRITE);
   if (bo < 0)
      return false;
   fill = lynx3d_cmdbuf_kpkt(&lmesa->cmdbuf, LYNX3D_KPKT_FILL, sizeof(*fill) / 4);
   if (!fill)
      return false;
   fill->bo = bo;
   fill->offset = 0;
   fill->pitch = rb->pitch;
   fill->cpp = rb->cpp;
   fill->x = x;
   fill->y = y;
   fill->width = w;
   fill->height = h;
   fill->value = value;
   /* The 3D state follows the 2D engine's work again */
   lmesa->dirty |= LYNX3D_UPLOAD_REGS;
   return true;
}

/* Screen to screen copy between renderbuffers of one format, top-down */
static bool
lynx3dBlit(struct lynx3d_context *lmesa,
           struct lynx3d_renderbuffer *src, unsigned srcx, unsigned srcy,
           struct lynx3d_renderbuffer *dst, unsigned dstx, unsigned dsty,
           unsigned w, unsigned h)
{
   struct drm_lynx3d_kpkt_blit *blit;
   int sbo, dbo;

   if (!lynx3d_2d_ok(src) || !lynx3d_2d_ok(dst) || src->cpp != dst->cpp ||
       !lynx3dBegin2D(lmesa, 1 + sizeof(*blit) / 4))
      return false;

   sbo = lynx3d_cmdbuf_add_bo(&lmesa->cmdbuf, src->bo, LYNX3D_SUBMIT_BO_READ);
   dbo = lynx3d_cmdbuf_add_bo(&lmesa->cmdbuf, dst->bo, LYNX3D_SUBMIT_BO_WRITE);
   if (sbo < 0 || dbo < 0)
      return false;
   blit = lynx3d_cmdbuf_kpkt(&lmesa->cmdbuf, LYNX3D_KPKT_BLIT, sizeof(*blit) / 4);
   if (!blit)
      return false;
   blit->src_bo = sbo;
   blit->src_pitch = src->pitch;
   blit->dst_bo = dbo;
   blit->dst_pitch = dst->pitch;
   blit->cpp = dst->cpp;
   blit->src_x = srcx;
   blit->src_y = srcy;
   blit->dst_x = dstx;
   blit->dst_y = dsty;
   blit->width = w;
   blit->height = h;
   lmesa->dirty |= LYNX3D_UPLOAD_REGS;
   return true;
}

/*
 * 0720 zero cycle Z clear (D3D-NOTES "Z clear"): CMD0 = 0 before rev
 * 0xb0 (not with Caps3D bit 24), DPR94 = value, CMD2 = 0x20000000, the
 * state emission restores CMD0.  No memory is written; the NT driver
 * follows it with the 2D fill.
 */
static bool
lynx3dZeroCycleZClear(struct lynx3d_context *lmesa, uint16_t value)
{
   struct lynx3d_cmdbuf *cb = &lmesa->cmdbuf;

   lmesa->z_init = value;
   if (!lynx3dReserve(lmesa, 8))
      return false;
   if (!lmesa->screen->q.zclear_keep_ze)
      lynx3d_reg(cb, LYNX3D_REG_CMD0, 0);
   lynx3d_reg(cb, LYNX3D_REG_Z_INIT, value);
   lynx3d_reg(cb, LYNX3D_REG_CMD2, LYNX3D_CMD2_INIT_Z);
   lmesa->dirty |= LYNX3D_UPLOAD_REGS;
   lmesa->depth_rb->iz_pending = true;
   lmesa->depth_rb->iz_value = value;
   return true;
}

/*
 * Writes a zero cycle clear no draw used yet into the Z memory for CPU
 * access; after draws the memory of untouched pixels is OPEN
 */
static void
lynx3dResolveZ(struct lynx3d_context *lmesa, struct lynx3d_renderbuffer *drb)
{
   if (!drb->iz_pending)
      return;
   drb->iz_pending = false;
   lynx3dFill(lmesa, drb, 0, 0, drb->base.Base.Width, drb->base.Base.Height,
              drb->iz_value);
}

/* Prepare a renderbuffer for CPU access */
void
lynx3dWaitRenderbuffer(struct lynx3d_context *lmesa,
                       struct lynx3d_renderbuffer *rb, GLbitfield mode)
{
   if (!rb->bo)
      return;

   lynx3dResolveZ(lmesa, rb);
   if (lynx3d_cmdbuf_references(&lmesa->cmdbuf, rb->bo))
      lynx3dFlushCmdBuf(lmesa);

   lynx3d_bo_wait(rb->bo, (mode & GL_MAP_WRITE_BIT) ? 0 : LYNX3D_GEM_WAIT_READ);
}

static void
lynx3dClear(struct gl_context *ctx, GLbitfield mask)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct lynx3d_renderbuffer *drb = lmesa->depth_rb;
   GLint cx, cy, cw, ch;
   bool front = false;

   lynx3dPrepareRender(lmesa);
   if (lmesa->NewGLState)
      lynx3dValidateState(ctx);

   if (!_mesa_is_winsys_fbo(fb) || (lmesa->Fallback & LYNX3D_FALLBACK_DISABLE) ||
       !lmesa->draw_rb || !lmesa->draw_rb->bo) {
      _swrast_Clear(ctx, mask);
      return;
   }

   cx = fb->_Xmin;
   cy = fb->_Ymin;
   cw = fb->_Xmax - cx;
   ch = fb->_Ymax - cy;
   if (cw <= 0 || ch <= 0)
      return;
   cy = fb->Height - cy - ch;

   if (ctx->Visual.depthBits == 0 || !ctx->Depth.Mask)
      mask &= ~BUFFER_BIT_DEPTH;

   if (fb->_NumColorDrawBuffers == 1 && fb->_ColorDrawBuffers[0] &&
       lynx3d_renderbuffer(fb->_ColorDrawBuffers[0]) == lmesa->draw_rb) {
      const gl_buffer_index idx = fb->_ColorDrawBufferIndexes[0];
      const unsigned cmask = GET_COLORMASK(ctx->Color.ColorMask, 0) & 0x7;

      if (idx != BUFFER_NONE && (mask & BITFIELD_BIT(idx))) {
         const GLfloat *c = ctx->Color.ClearColor.f;
         GLubyte ub[4];
         bool done = cmask == 0;
         int j;

         for (j = 0; j < 4; j++)
            UNCLAMPED_FLOAT_TO_UBYTE(ub[j], c[j]);
         if (cmask == 0x7)
            done = lynx3dFill(lmesa, lmesa->draw_rb, cx, cy, cw, ch,
                              lmesa->draw_rb->cpp == 4 ?
                              LYNX3D_PACK8888(ub[3], ub[0], ub[1], ub[2]) :
                              LYNX3D_PACK565(ub[0], ub[1], ub[2]));
         if (done) {
            mask &= ~BITFIELD_BIT(idx);
            front = idx == BUFFER_FRONT_LEFT;
         }
      }
   }

   if ((mask & BUFFER_BIT_DEPTH) && drb && drb->bo) {
      const uint16_t z = (uint16_t) (CLAMP(ctx->Depth.Clear, 0.0, 1.0) * 65535.0 + 0.5);
      const bool whole = cx == 0 && cy == 0 && (unsigned) cw == drb->base.Base.Width &&
                         (unsigned) ch == drb->base.Base.Height;
      const struct lynx3d_quirks *q = &lmesa->screen->q;
      bool done = false;

      if (q->zero_cycle_zclear && whole)
         done = lynx3dZeroCycleZClear(lmesa, z);
      if (!done || q->zclear_fill) {
         if (!done)
            lynx3dResolveZ(lmesa, drb);
         done = lynx3dFill(lmesa, drb, cx, cy, cw, ch, z);
         if (whole)
            drb->iz_pending = false;
      }
      if (done)
         mask &= ~BUFFER_BIT_DEPTH;
   }

   if (front)
      lmesa->front_buffer_dirty = true;

   if (mask)
      _swrast_Clear(ctx, mask);
}

static void
lynx3dFinish(struct gl_context *ctx)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);

   ctx->Driver.Flush(ctx, 0);
   if (lmesa->last_seqno)
      lynx3dWaitSeqno(lmesa, lmesa->last_seqno);
}

static void
lynx3dFlush(struct gl_context *ctx, unsigned gallium_flush_flags)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);
   __DRIcontext *driContext = lmesa->driContext;

   lynx3dFlushCmdBuf(lmesa);

   if (lmesa->front_buffer_dirty && ctx->DrawBuffer &&
       _mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      __DRIscreen *const screen = lmesa->screen->driScreen;

      if (screen->dri2.loader && screen->dri2.loader->base.version >= 2 &&
          screen->dri2.loader->flushFrontBuffer &&
          driContext->driDrawablePriv &&
          driContext->driDrawablePriv->loaderPrivate) {
         lmesa->front_buffer_dirty = false;
         (*screen->dri2.loader->flushFrontBuffer)(driContext->driDrawablePriv,
                       driContext->driDrawablePriv->loaderPrivate);
      }
   }
}

/* CopyPixels by the 2D engine without zoom, transfer or fragment ops */
static bool
lynx3dTryCopyPixels(struct gl_context *ctx, GLint srcx, GLint srcy,
                    GLsizei width, GLsizei height,
                    GLint dstx, GLint dsty, GLenum type)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct gl_framebuffer *read_fb = ctx->ReadBuffer;
   struct lynx3d_renderbuffer *src, *dst;
   GLint orig_dstx, orig_dsty, orig_srcx, orig_srcy;

   if (type != GL_COLOR ||
       !_mesa_is_winsys_fbo(fb) || !_mesa_is_winsys_fbo(read_fb) ||
       fb->_NumColorDrawBuffers != 1 || !fb->_ColorDrawBuffers[0] ||
       !read_fb->_ColorReadBuffer ||
       ctx->_ImageTransferState ||
       ctx->Depth.Test || ctx->Fog.Enabled ||
       ctx->Texture._MaxEnabledTexImageUnit != -1 ||
       ctx->Color.AlphaEnabled || ctx->Color.BlendEnabled ||
       ctx->Color.ColorLogicOpEnabled ||
       GET_COLORMASK(ctx->Color.ColorMask, 0) != 0xf ||
       ctx->Pixel.ZoomX != 1.0F || ctx->Pixel.ZoomY != 1.0F)
      return false;

   dst = lynx3d_renderbuffer(fb->_ColorDrawBuffers[0]);
   src = lynx3d_renderbuffer(read_fb->_ColorReadBuffer);
   if (!src->bo || !dst->bo)
      return false;

   lynx3dPrepareRender(lmesa);
   _mesa_update_state(ctx);

   orig_dstx = dstx;
   orig_dsty = dsty;
   if (!_mesa_clip_to_region(fb->_Xmin, fb->_Ymin, fb->_Xmax, fb->_Ymax,
                             &dstx, &dsty, &width, &height))
      return true;
   srcx += dstx - orig_dstx;
   srcy += dsty - orig_dsty;

   orig_srcx = srcx;
   orig_srcy = srcy;
   if (!_mesa_clip_to_region(0, 0, read_fb->Width, read_fb->Height,
                             &srcx, &srcy, &width, &height))
      return true;
   dstx += srcx - orig_srcx;
   dsty += srcy - orig_srcy;

   if (!lynx3dBlit(lmesa, src, srcx, read_fb->Height - srcy - height,
                   dst, dstx, fb->Height - dsty - height, width, height))
      return false;

   if (_mesa_is_front_buffer_drawing(fb))
      lmesa->front_buffer_dirty = true;
   return true;
}

static void
lynx3dCopyPixels(struct gl_context *ctx, GLint srcx, GLint srcy,
                 GLsizei width, GLsizei height,
                 GLint dstx, GLint dsty, GLenum type)
{
   if (lynx3dTryCopyPixels(ctx, srcx, srcy, width, height, dstx, dsty, type))
      return;
   _swrast_CopyPixels(ctx, srcx, srcy, width, height, dstx, dsty, type);
}

void
lynx3dInitIoctlFuncs(struct dd_function_table *functions)
{
   functions->Clear = lynx3dClear;
   functions->Flush = lynx3dFlush;
   functions->Finish = lynx3dFinish;
   functions->CopyPixels = lynx3dCopyPixels;
}
