/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_ioctl.c
 * Submission, primitives in the stream, clears and buffer copies.
 *
 * A submission starts with the init list and the frame state like every
 * vendor ICD command buffer; each primitive group is the vertex format,
 * the cache clear sequence, one vertex burst, end of list and cache clear
 * (TRACE-NOTES "Command stream structure").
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
#include "main/stencil.h"
#include "main/fbobject.h"
#include "swrast/swrast.h"

#include "sis315_context.h"
#include "sis315_coarsez.h"
#include "sis315_ioctl.h"
#include "sis315_pixel.h"
#include "sis315_span.h"
#include "sis315_state.h"
#include "sis315_tnl.h"
#include "sis315_tris.h"
#include "sis315_xtex.h"

/* Share of the video memory one submission may reference */
#define SIS315_BATCH_VRAM_PERCENT	70

static int
sis315WaitSeqno(struct sis315_context *smesa, uint64_t seqno)
{
   struct drm_sis315_wait req;

   memset(&req, 0, sizeof(req));
   req.seqno = seqno;
   if (drmIoctl(smesa->screen->driScreen->fd, DRM_IOCTL_SIS315_WAIT, &req))
      return -errno;
   return 0;
}

static void
sis315Submit(struct sis315_context *smesa)
{
   struct sis315_cmdbuf *cb = &smesa->cmdbuf;
   uint64_t seqno = 0;

   if (cb->s.used == 0)
      return;

   if (SIS315_DEBUG & DEBUG_IOCTL)
      fprintf(stderr, "%s: %u dwords, %u bos, %u relocs\n", __func__,
              cb->s.used, cb->nr_bos, cb->s.nr_relocs);
   if (SIS315_DEBUG & DEBUG_DUMP)
      sis315_cmdbuf_dump(cb);

   if (sis315_cmdbuf_submit(cb, smesa->screen->driScreen->fd, &seqno) == 0)
      smesa->last_seqno = seqno;

   /* Other clients may change the engine state between submissions */
   smesa->dirty |= SIS315_UPLOAD_ALL;
}

/*
 * Make room for ndw dwords referencing bos, submitting first when the
 * stream or the video memory share would overflow; a new submission
 * starts with the init list.  Returns false if the buffers never fit.
 */
bool
sis315BeginBatch(struct sis315_context *smesa, struct sis315_bo *const *bos,
                 unsigned nr_bos, unsigned ndw)
{
   struct sis315_cmdbuf *cb = &smesa->cmdbuf;
   const uint64_t limit = smesa->screen->vram_avail *
                          SIS315_BATCH_VRAM_PERCENT / 100;
   uint64_t extra = sis315_cmdbuf_extra_size(cb, bos, nr_bos);

   if (cb->bo_size + extra > limit || cb->s.used + ndw > smesa->stream_limit)
      sis315Submit(smesa);

   if (cb->s.used == 0) {
      sis315_emit_init(&cb->s, smesa->chip);
      smesa->dirty |= SIS315_UPLOAD_ALL;
      if (smesa->tnl)
         sis315TnlStreamInit(smesa);
      extra = sis315_cmdbuf_extra_size(cb, bos, nr_bos);
   }

   return cb->bo_size + extra <= limit;
}

/* Close the open burst: end of list and cache clear of the family */
void
sis315FlushVertices(struct sis315_context *smesa)
{
   struct sis315_stream *s = &smesa->cmdbuf.s;

   if (smesa->burst == SIS315_BURST_CLOSED)
      return;

   if (smesa->vbuf.open) {
      struct sis315_vbuf *vb = &smesa->vbuf;

      /* Every triangle culled: no draw, the kernel refuses empty ones */
      if (vb->n) {
         sis315_idx_end(s, smesa->burst, vb->count_dw, vb->n);
         sis315_emit_end_list(s, smesa->chip);
      } else {
         s->used = smesa->burst;
      }
      sis315_emit_packet_mode(s, vb->stride);
      vb->open = false;
   } else {
      sis315_burst_end(s, smesa->burst);
      sis315_emit_end_list(s, smesa->chip);
   }
   sis315_emit_clear_cache(s, smesa->chip, smesa->frame.en0, smesa->frame.en1);
   smesa->burst = SIS315_BURST_CLOSED;

   if (smesa->glCtx.DrawBuffer &&
       smesa->glCtx.DrawBuffer->_ColorDrawBufferIndexes[0] == BUFFER_FRONT_LEFT)
      smesa->front_buffer_dirty = true;
}

/* Group of the current primitive class: state, vertex format, cache clear */
static bool
sis315StartGroup(struct sis315_context *smesa, enum sis315_topo topo,
                 unsigned ndw)
{
   struct sis315_stream *s = &smesa->cmdbuf.s;
   struct sis315_vtxfmt fmt;

   if (!smesa->draw_rb || !smesa->draw_rb->bo)
      return false;
   if (!sis315EmitState(smesa, ndw + (smesa->tnl_emit ? SIS315_TNL_STATE_DWORDS : 0)))
      return false;

   if (smesa->tnl_emit) {
      smesa->burst_prim = sis315TnlStartPrimitive(smesa, topo);
      smesa->vbuf.stride = smesa->tnl->fmt.stride;
   } else {
      if (smesa->tnl)
         sis315TnlLeave(smesa);
      smesa->burst_prim = sis315_prim_word(smesa->chip, smesa->hw_prim,
                                           smesa->flat_shade, smesa->cull_bit);
      sis315_vtxfmt_init(smesa->chip, smesa->ntex + sis315XtexSets(smesa),
                         smesa->spec, &fmt);
      sis315_emit_vtxfmt(s, smesa->chip, smesa->burst_prim | topo, &fmt);
      smesa->vbuf.stride = fmt.stride;
   }
   smesa->tnl_burst = smesa->tnl_emit;
   smesa->burst_topo = topo;
   sis315_emit_clear_cache(s, smesa->chip, smesa->frame.en0, smesa->frame.en1);
   return !s->oom;
}

/* Opens a burst for the current primitive class, state first */
static bool
sis315StartPrimitive(struct sis315_context *smesa, enum sis315_topo topo,
                     unsigned ndw)
{
   struct sis315_stream *s = &smesa->cmdbuf.s;

   if (!sis315StartGroup(smesa, topo, ndw))
      return false;
   smesa->burst = sis315_burst_begin(s);
   return !s->oom;
}

/* Index burst on the vertices of smesa->vbuf, triangle lists */
static bool
sis315StartIndexed(struct sis315_context *smesa, unsigned ndw)
{
   struct sis315_vbuf *vb = &smesa->vbuf;
   struct sis315_stream *s = &smesa->cmdbuf.s;
   int bo;

   if (!sis315StartGroup(smesa, SIS315_TOPO_LIST, ndw))
      return false;
   bo = sis315_cmdbuf_add_bo(&smesa->cmdbuf, vb->bo, SIS315_SUBMIT_BO_READ);
   if (bo < 0)
      return false;
   smesa->burst = sis315_idx_begin(s, vb->stride,
                                   sis315_prim_indexed(smesa->burst_prim,
                                                       vb->mode == SIS315_VBUF_VCACHE),
                                   bo, vb->offset, &vb->count_dw);
   vb->open = true;
   vb->n = 0;
   return !s->oom;
}

bool
sis315AllocIdxSlow(struct sis315_context *smesa, unsigned n)
{
   struct sis315_stream *s = &smesa->cmdbuf.s;
   const unsigned ndw = n / 2 + 1;

   if (smesa->burst != SIS315_BURST_CLOSED)
      sis315FlushVertices(smesa);
   if (s->used + ndw + 128 > smesa->stream_limit)
      sis315Submit(smesa);
   if (!sis315StartIndexed(smesa, ndw))
      return false;
   return sis315_stream_reserve(s, ndw);
}

/*
 * Burst space for ndw dwords of topology topo: lists append to an open
 * list burst, strips and fans (fresh) always get a burst of their own.
 */
static uint32_t *
sis315AllocBurst(struct sis315_context *smesa, enum sis315_topo topo,
                 unsigned ndw, bool fresh)
{
   struct sis315_stream *s = &smesa->cmdbuf.s;
   const unsigned next = sis315_burst_next_dwords(smesa->chip);

   /* Hardware T&L and pre-transformed vertices never share a burst */
   if (smesa->burst != SIS315_BURST_CLOSED &&
       (smesa->tnl_burst != smesa->tnl_emit || smesa->vbuf.open))
      sis315FlushVertices(smesa);

   if (smesa->burst != SIS315_BURST_CLOSED &&
       s->used + ndw + next + 64 > smesa->stream_limit) {
      sis315FlushVertices(smesa);
      sis315Submit(smesa);
   }

   if (smesa->burst == SIS315_BURST_CLOSED) {
      if (!sis315StartPrimitive(smesa, topo, ndw))
         goto drop;
   } else if (fresh || smesa->burst_topo != topo) {
      smesa->burst = sis315_burst_next(s, smesa->chip, smesa->burst,
                                       smesa->burst_prim | topo);
      smesa->burst_topo = topo;
   }

   if (!sis315_stream_reserve(s, ndw))
      goto drop;
   s->used += ndw;
   return s->buf + s->used - ndw;

drop:
   /* Vertices without a render target go to a scratch area */
   if (!smesa->scratch || smesa->scratch_size < ndw) {
      free(smesa->scratch);
      smesa->scratch = malloc(ndw * sizeof(uint32_t));
      smesa->scratch_size = smesa->scratch ? ndw : 0;
   }
   return smesa->scratch;
}

/* Vertices that do not fit the open burst start a new one */
uint32_t *
sis315AllocVertsSlow(struct sis315_context *smesa, unsigned ndw)
{
   return sis315AllocBurst(smesa, SIS315_TOPO_LIST, ndw, false);
}

uint32_t *
sis315AllocNative(struct sis315_context *smesa, enum sis315_topo topo,
                  unsigned ndw)
{
   return sis315AllocBurst(smesa, topo, ndw, true);
}

void
sis315FlushCmdBuf(struct sis315_context *smesa)
{
   sis315FlushVertices(smesa);
   sis315Submit(smesa);
}

/*
 * Submit at the end of a frame and wait for the frame before, so at most
 * one frame is queued.
 */
void
sis315FlushFrame(struct sis315_context *smesa)
{
   const uint64_t prev = smesa->frame_seqno[(smesa->frame_count + 1) & 1];

   sis315FlushCmdBuf(smesa);
   smesa->frame_seqno[smesa->frame_count & 1] = smesa->last_seqno;
   smesa->frame_count++;

   if (prev)
      sis315WaitSeqno(smesa, prev);
}

/* Prepare a renderbuffer for CPU access */
void
sis315WaitRenderbuffer(struct sis315_context *smesa,
                       struct sis315_renderbuffer *rb, GLbitfield mode)
{
   if (!rb->bo)
      return;

   if (sis315_cmdbuf_references(&smesa->cmdbuf, rb->bo) ||
       (smesa->burst != SIS315_BURST_CLOSED &&
        (rb == smesa->draw_rb || rb == smesa->depth_rb)))
      sis315FlushCmdBuf(smesa);

   sis315_bo_wait(rb->bo, (mode & GL_MAP_WRITE_BIT) ? 0 : SIS315_GEM_WAIT_READ);
}

/* Limits of the kernel's 2D packets */
static bool
sis315_2d_ok(const struct sis315_renderbuffer *rb)
{
   return rb->bo && (rb->cpp == 2 || rb->cpp == 4) && rb->pitch % 4 == 0 &&
          rb->pitch <= 0xfffc && rb->base.Base.Width <= 4096 &&
          rb->base.Base.Height <= 2048;
}

bool
sis315Fill(struct sis315_context *smesa, struct sis315_renderbuffer *rb,
           unsigned x, unsigned y, unsigned w, unsigned h, uint32_t value)
{
   struct drm_sis315_kpkt_fill *fill;
   int bo;

   if (!sis315_2d_ok(rb))
      return false;
   if (!sis315BeginBatch(smesa, &rb->bo, 1, 2 + sizeof(*fill) / 4))
      return false;

   bo = sis315_cmdbuf_add_bo(&smesa->cmdbuf, rb->bo, SIS315_SUBMIT_BO_WRITE);
   if (bo < 0)
      return false;
   fill = (struct drm_sis315_kpkt_fill *)
      sis315_cmdbuf_kpkt(&smesa->cmdbuf, SIS315_KPKT_FILL, sizeof(*fill) / 4);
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
   return true;
}

/* Screen to screen copy between renderbuffers of one format, top-down */
static bool
sis315Blit(struct sis315_context *smesa,
           struct sis315_renderbuffer *src, unsigned srcx, unsigned srcy,
           struct sis315_renderbuffer *dst, unsigned dstx, unsigned dsty,
           unsigned w, unsigned h)
{
   struct drm_sis315_kpkt_blit *blit;
   struct sis315_bo *bos[2] = { src->bo, dst->bo };
   int sbo, dbo;

   if (!sis315_2d_ok(src) || !sis315_2d_ok(dst) || src->cpp != dst->cpp)
      return false;

   sis315FlushVertices(smesa);
   if (!sis315BeginBatch(smesa, bos, 2, 2 + sizeof(*blit) / 4))
      return false;

   sbo = sis315_cmdbuf_add_bo(&smesa->cmdbuf, src->bo, SIS315_SUBMIT_BO_READ);
   dbo = sis315_cmdbuf_add_bo(&smesa->cmdbuf, dst->bo, SIS315_SUBMIT_BO_WRITE);
   if (sbo < 0 || dbo < 0)
      return false;
   blit = (struct drm_sis315_kpkt_blit *)
      sis315_cmdbuf_kpkt(&smesa->cmdbuf, SIS315_KPKT_BLIT, sizeof(*blit) / 4);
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
   return true;
}

/* SiSClearRegion3D: masked colour or Z24S8 depth / stencil */
bool
sis315Clear3D(struct sis315_context *smesa, bool color, uint32_t zmask,
              unsigned x, unsigned y, unsigned w, unsigned h)
{
   struct gl_context *ctx = &smesa->glCtx;
   struct sis315_clear3d c;
   struct sis315_bo *bos[3] = { smesa->draw_rb->bo,
                                smesa->depth_rb ? smesa->depth_rb->bo : NULL,
                                smesa->depth_rb ? smesa->depth_rb->cz_bo : NULL };
   GLubyte cc[4];
   unsigned i;

   if (zmask && !bos[1])
      return false;
   if (!sis315BeginBatch(smesa, bos, bos[2] ? 3 : 2, 160))
      return false;
   if (!sis315SetupTargets(smesa, &smesa->frame))
      return false;

   memset(&c, 0, sizeof(c));
   c.color = color;
   c.cmask = smesa->frame.cmask;
   for (i = 0; i < 4; i++)
      UNCLAMPED_FLOAT_TO_UBYTE(cc[i], ctx->Color.ClearColor.f[i]);
   c.argb = SIS315_PACK8888(cc[3], cc[0], cc[1], cc[2]);
   c.zmask = zmask;
   c.depth = ctx->Depth.Clear;
   c.stencil = ctx->Stencil.Clear & 0xff;
   c.x = x;
   c.y = y;
   c.w = w;
   c.h = h;
   sis315_emit_clear3d(&smesa->cmdbuf.s, smesa->chip, &smesa->frame, &c);

   smesa->dirty |= SIS315_UPLOAD_FRAME;
   return true;
}

static void
sis315Clear(struct gl_context *ctx, GLbitfield mask)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct sis315_renderbuffer *drb = smesa->depth_rb;
   GLint cx, cy, cw, ch;
   bool front = false;

   sis315PrepareRender(smesa);
   if (smesa->NewGLState)
      sis315ValidateState(ctx);
   sis315FlushVertices(smesa);

   if (!_mesa_is_winsys_fbo(fb) || (smesa->Fallback & SIS315_FALLBACK_DISABLE) ||
       !smesa->draw_rb || !smesa->draw_rb->bo) {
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
   if (ctx->Visual.stencilBits == 0 || !(ctx->Stencil.WriteMask[0] & 0xff))
      mask &= ~BUFFER_BIT_STENCIL;

   if (fb->_NumColorDrawBuffers == 1 && fb->_ColorDrawBuffers[0] &&
       sis315_renderbuffer(fb->_ColorDrawBuffers[0]) == smesa->draw_rb) {
      const gl_buffer_index idx = fb->_ColorDrawBufferIndexes[0];
      struct sis315_renderbuffer *rb = smesa->draw_rb;

      if (idx != BUFFER_NONE && (mask & BITFIELD_BIT(idx))) {
         const uint32_t all = rb->cpp == 2 ? 0xffff : 0xffffffff;
         bool done;

         if ((smesa->frame.cmask & all) == 0) {
            done = true;
         } else if ((smesa->frame.cmask & all) != all) {
            done = sis315Clear3D(smesa, true, 0, cx, cy, cw, ch);
         } else {
            const GLfloat *c = ctx->Color.ClearColor.f;
            GLubyte ub[4];
            int j;

            for (j = 0; j < 4; j++)
               UNCLAMPED_FLOAT_TO_UBYTE(ub[j], c[j]);
            done = sis315Fill(smesa, rb, cx, cy, cw, ch,
                              rb->cpp == 2 ?
                              SIS315_PACK565(ub[0], ub[1], ub[2]) :
                              SIS315_PACK8888(ub[3], ub[0], ub[1], ub[2]));
         }
         if (done) {
            mask &= ~BITFIELD_BIT(idx);
            front = idx == BUFFER_FRONT_LEFT;
         }
      }
   }

   if ((mask & (BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL)) && drb && drb->bo &&
       sis315ClearDepth(smesa, mask, cx, cy, cw, ch))
      mask &= ~(BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL);

   if (front)
      smesa->front_buffer_dirty = true;

   if (mask)
      _swrast_Clear(ctx, mask);
}

static void
sis315Finish(struct gl_context *ctx)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);

   ctx->Driver.Flush(ctx, 0);
   if (smesa->last_seqno)
      sis315WaitSeqno(smesa, smesa->last_seqno);
}

static void
sis315Flush(struct gl_context *ctx, unsigned gallium_flush_flags)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   __DRIcontext *driContext = smesa->driContext;

   sis315FlushCmdBuf(smesa);

   if (smesa->front_buffer_dirty && ctx->DrawBuffer &&
       _mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      __DRIscreen *const screen = smesa->screen->driScreen;

      if (screen->dri2.loader && screen->dri2.loader->base.version >= 2 &&
          screen->dri2.loader->flushFrontBuffer &&
          driContext->driDrawablePriv &&
          driContext->driDrawablePriv->loaderPrivate) {
         smesa->front_buffer_dirty = false;
         (*screen->dri2.loader->flushFrontBuffer)(driContext->driDrawablePriv,
                       driContext->driDrawablePriv->loaderPrivate);
      }
   }
}

/* CopyPixels by the 2D engine without zoom, transfer or fragment ops */
static bool
sis315TryCopyPixels(struct gl_context *ctx, GLint srcx, GLint srcy,
                    GLsizei width, GLsizei height,
                    GLint dstx, GLint dsty, GLenum type)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct gl_framebuffer *read_fb = ctx->ReadBuffer;
   struct sis315_renderbuffer *src, *dst;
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
      return false;

   dst = sis315_renderbuffer(fb->_ColorDrawBuffers[0]);
   src = sis315_renderbuffer(read_fb->_ColorReadBuffer);
   if (!src->bo || !dst->bo)
      return false;

   sis315PrepareRender(smesa);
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

   if (!sis315Blit(smesa, src, srcx, read_fb->Height - srcy - height,
                   dst, dstx, fb->Height - dsty - height, width, height))
      return false;

   if (_mesa_is_front_buffer_drawing(fb))
      smesa->front_buffer_dirty = true;
   return true;
}

static void
sis315CopyPixels(struct gl_context *ctx, GLint srcx, GLint srcy,
                 GLsizei width, GLsizei height,
                 GLint dstx, GLint dsty, GLenum type)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);

   if (sis315TryCopyPixels(ctx, srcx, srcy, width, height, dstx, dsty, type))
      return;

   /* Source and destination rectangles bound the software copy */
   sis315SpanAddBounds(smesa, srcx, srcy, width, height, type != GL_COLOR);
   sis315PixelBounds(smesa, dstx, dsty, width, height, type != GL_COLOR);
   _swrast_CopyPixels(ctx, srcx, srcy, width, height, dstx, dsty, type);
   sis315SpanClearBounds(smesa);
}

void
sis315InitIoctlFuncs(struct dd_function_table *functions)
{
   functions->Clear = sis315Clear;
   functions->Flush = sis315Flush;
   functions->Finish = sis315Finish;
   functions->CopyPixels = sis315CopyPixels;
}
