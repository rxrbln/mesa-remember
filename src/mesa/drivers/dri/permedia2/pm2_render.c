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
 * \file pm2_render.c
 * Command submission, buffer clears, flush and finish.
 */

#include <stdio.h>
#include <string.h>

#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/state.h"
#include "swrast/swrast.h"

#include "drm-uapi/glint_drm.h"
#include "pm2_context.h"
#include "pm2_regs.h"


/* ================================================================
 * Command submission
 */

void
pm2FlushCmdBuf(pm2ContextPtr pm2)
{
   if (pm2->cmdbuf.used == 0)
      return;

   /* Every submission references the sync buffer, see pm2Finish */
   if (pm2->sync_bo)
      pm2_cmdbuf_add_bo(&pm2->cmdbuf, pm2->sync_bo, GLINT_SUBMIT_BO_READ);

   if (PM2_DEBUG & DEBUG_IOCTL)
      fprintf(stderr, "%s: %u dwords, %u bos\n", __func__,
              pm2->cmdbuf.used, pm2->cmdbuf.nr_bos);

   pm2_cmdbuf_submit(&pm2->cmdbuf, pm2->screen->driScreen->fd);

   /* The kernel starts each submission from a reset engine state */
   pm2->dirty = PM2_UPLOAD_ALL;
   pm2->tex_level = -1;
   pm2->slot_gen++;

   if (PM2_DEBUG & DEBUG_SYNC)
      pm2_bo_wait(pm2->sync_bo, 0);
}

/**
 * Submit at the end of a frame and wait for the previous frame, so the
 * application can not queue up an unbounded number of frames.
 */
void
pm2FlushFrame(pm2ContextPtr pm2)
{
   struct pm2_bo **bo = &pm2->throttle_bo[pm2->frame & 1];
   struct pm2_bo *prev = pm2->throttle_bo[(pm2->frame + 1) & 1];

   if (pm2->cmdbuf.used) {
      if (!*bo)
         *bo = pm2_bo_create(&pm2->screen->bom, 4096, GLINT_GEM_DOMAIN_VRAM);
      if (*bo)
         pm2_cmdbuf_add_bo(&pm2->cmdbuf, *bo, GLINT_SUBMIT_BO_READ);
      pm2FlushCmdBuf(pm2);
      pm2->frame++;
   }

   if (prev)
      pm2_bo_wait(prev, 0);
}

/* Room for ndw dwords of GLINT commands, state emitted before */
uint32_t *
pm2AllocRegs(pm2ContextPtr pm2, unsigned ndw)
{
   uint32_t *p;

   if (pm2->cmdbuf.used + ndw > PM2_CMDBUF_FLUSH_DWORDS)
      pm2FlushCmdBuf(pm2);
   if (pm2->dirty)
      pm2EmitState(pm2);

   p = pm2_cmdbuf_regs_begin(&pm2->cmdbuf, ndw);
   if (!p) {
      pm2FlushCmdBuf(pm2);
      pm2EmitState(pm2);
      p = pm2_cmdbuf_regs_begin(&pm2->cmdbuf, ndw);
   }
   return p;
}

void
pm2CommitRegs(pm2ContextPtr pm2, const uint32_t *end)
{
   pm2_cmdbuf_regs_end(&pm2->cmdbuf, end);
}

/*
 * Reference a buffer object in the current submission.  A submission may
 * not reference more than the video memory left beside the display, the
 * stream is submitted early then; returns the bo list index or -1.
 */
int
pm2AddBo(pm2ContextPtr pm2, struct pm2_bo *bo, uint32_t flags)
{
   if (!pm2_cmdbuf_references(&pm2->cmdbuf, bo) &&
       pm2->cmdbuf.fb_size + bo->size > pm2->screen->vram_size / 2 &&
       pm2->cmdbuf.used) {
      pm2FlushCmdBuf(pm2);
      pm2EmitState(pm2);
   }
   return pm2_cmdbuf_add_bo(&pm2->cmdbuf, bo, flags);
}

/**
 * Prepare a renderbuffer for CPU access.
 */
void
pm2WaitRenderbuffer(pm2ContextPtr pm2, struct pm2_renderbuffer *rb,
                    GLbitfield mode)
{
   if (!rb->bo)
      return;

   pm2SwFinish(pm2);
   if (pm2_cmdbuf_references(&pm2->cmdbuf, rb->bo) ||
       ((rb == pm2->draw_rb || rb == pm2->depth_rb) && pm2->cmdbuf.used))
      pm2FlushCmdBuf(pm2);

   pm2_bo_wait(rb->bo, (mode & GL_MAP_WRITE_BIT) ? 0 : GLINT_GEM_WAIT_READ);
}


/* ================================================================
 * Buffer clears
 */

static uint32_t
pm2_pack_clear_color(const struct gl_context *ctx, GLuint cpp)
{
   GLubyte c[4];

   CLAMPED_FLOAT_TO_UBYTE(c[0], ctx->Color.ClearColor.f[0]);
   CLAMPED_FLOAT_TO_UBYTE(c[1], ctx->Color.ClearColor.f[1]);
   CLAMPED_FLOAT_TO_UBYTE(c[2], ctx->Color.ClearColor.f[2]);
   CLAMPED_FLOAT_TO_UBYTE(c[3], ctx->Color.ClearColor.f[3]);

   if (cpp == 2) {
      const uint32_t p = ((c[0] >> 3) << 11) | ((c[1] >> 2) << 5) | (c[2] >> 3);

      /* 16 bit block colors are given twice (X driver REPLICATE) */
      return p | (p << 16);
   }
   return ((uint32_t) c[3] << 24) | ((uint32_t) c[0] << 16) |
          ((uint32_t) c[1] << 8) | c[2];
}

/*
 * Fill the local buffer like a 16 bit color buffer with a block fill, much
 * faster than writes through the depth unit.  The scissor applies, the
 * next primitive binds the render target again.
 */
static GLboolean
pm2_clear_lb_block(pm2ContextPtr pm2, struct pm2_renderbuffer *drb, GLuint v)
{
   struct drm_glint_pkt_target *t;
   uint32_t *p;
   int di;

   if (pm2->cmdbuf.used + 64 > PM2_CMDBUF_FLUSH_DWORDS)
      pm2FlushCmdBuf(pm2);
   if (pm2->dirty)
      pm2EmitState(pm2);

   di = pm2_cmdbuf_add_bo(&pm2->cmdbuf, drb->bo,
                          GLINT_SUBMIT_BO_READ | GLINT_SUBMIT_BO_WRITE);
   if (di < 0)
      return GL_FALSE;
   t = (struct drm_glint_pkt_target *)
       pm2_cmdbuf_packet(&pm2->cmdbuf, GLINT_PKT_TARGET, sizeof(*t) / 4);
   if (!t)
      return GL_FALSE;
   memset(t, 0, sizeof(*t));
   t->color_bo = di;
   t->depth_bo = GLINT_NO_BO;
   t->pitch = drb->hw_pitch;
   t->width = pm2->width;
   t->height = pm2->height;
   t->cpp = 2;

   p = pm2_cmdbuf_regs_begin(&pm2->cmdbuf, 2 * 10);
   if (!p)
      return GL_FALSE;
   p = pm2_out(p, PM2_SCISSORMODE, pm2->hw.scissor_mode);
   p = pm2_out(p, PM2_SCISSORMINXY, pm2->hw.scissor_min);
   p = pm2_out(p, PM2_SCISSORMAXXY, pm2->hw.scissor_max);
   p = pm2_out(p, PM2_FBWRITEMODE, 1);
   p = pm2_out(p, PM2_FBREADMODE, 0);
   p = pm2_out(p, PM2_FBHARDWAREWRITEMASK, 0xffffffff);
   p = pm2_out(p, PM2_FBBLOCKCOLOR, v << 16 | v);
   p = pm2_out(p, PM2_RECTANGLEORIGIN, 0);
   p = pm2_out(p, PM2_RECTANGLESIZE, (pm2->height << 16) | pm2->width);
   p = pm2_out(p, PM2_RENDER, PM2_RENDER_RECTANGLE | PM2_RENDER_FASTFILL |
               PM2_RENDER_INCREASEX | PM2_RENDER_INCREASEY);
   pm2CommitRegs(pm2, p);
   pm2->dirty |= PM2_UPLOAD_TARGET | PM2_UPLOAD_FB | PM2_UPLOAD_LB |
                 PM2_UPLOAD_SCISSOR;
   return GL_TRUE;
}

static void
pm2Clear(struct gl_context *ctx, GLbitfield mask)
{
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct pm2_renderbuffer *drb = pm2->depth_rb;
   GLbitfield softwareMask = mask & BUFFER_BIT_ACCUM;
   GLboolean depth, stencil;
   GLuint i, ds = 0;
   uint32_t *p;

   pm2PrepareRender(pm2);
   pm2UpdateHwState(ctx);

   if (!_mesa_is_winsys_fbo(fb) || !pm2->draw_rb ||
       (pm2->Fallback & (PM2_FALLBACK_DRAW_BUFFER | PM2_FALLBACK_DISABLE))) {
      _swrast_Clear(ctx, mask);
      return;
   }
   mask &= ~BUFFER_BIT_ACCUM;

   if (!ctx->Depth.Mask)
      mask &= ~BUFFER_BIT_DEPTH;
   if (!(ctx->Stencil.WriteMask[0] & 1))
      mask &= ~BUFFER_BIT_STENCIL;
   if (!drb || !drb->bo || (!drb->stencil && (mask & BUFFER_BIT_STENCIL))) {
      softwareMask |= mask & (BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL);
      mask &= ~(BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL);
   }
   depth = (mask & BUFFER_BIT_DEPTH) != 0;
   stencil = (mask & BUFFER_BIT_STENCIL) != 0;

   pm2SwFinish(pm2);

   /* Block fill of the bound draw buffer, the scissor and writemask apply */
   for (i = 0; i < fb->_NumColorDrawBuffers; i++) {
      gl_buffer_index idx = fb->_ColorDrawBufferIndexes[i];
      struct gl_renderbuffer *rb = fb->_ColorDrawBuffers[i];

      if (idx == BUFFER_NONE || !rb || !(mask & BITFIELD_BIT(idx)))
         continue;
      if (pm2_renderbuffer(rb) != pm2->draw_rb)
         continue;

      p = pm2AllocRegs(pm2, 2 * 7);
      if (!p)
         break;
      p = pm2_out(p, PM2_FBWRITEMODE, 1);
      p = pm2_out(p, PM2_FBREADMODE, 0);
      p = pm2_out(p, PM2_LBWRITEMODE, 0);
      p = pm2_out(p, PM2_FBBLOCKCOLOR,
                  pm2_pack_clear_color(ctx, pm2->draw_rb->cpp));
      p = pm2_out(p, PM2_RECTANGLEORIGIN, 0);
      p = pm2_out(p, PM2_RECTANGLESIZE, (pm2->height << 16) | pm2->width);
      p = pm2_out(p, PM2_RENDER, PM2_RENDER_RECTANGLE | PM2_RENDER_FASTFILL |
                  PM2_RENDER_INCREASEX | PM2_RENDER_INCREASEY);
      pm2CommitRegs(pm2, p);
      pm2->dirty |= PM2_UPLOAD_FB | PM2_UPLOAD_LB;
      mask &= ~BITFIELD_BIT(idx);
      if (idx == BUFFER_FRONT_LEFT)
         pm2->front_buffer_dirty = GL_TRUE;
   }

   /*
    * Depth and stencil from the Depth register and the stencil reference
    * through the normal test path; the plane not cleared is read and kept.
    */
   if (depth || stencil) {
      /* as the Delta unit converts depth: trunc(z * 2^bits) (measured) */
      const GLuint max = drb->stencil ? 0x7fff : 0xffff;
      const GLuint z = MIN2((GLuint) (ctx->Depth.Clear * (max + 1)), max);

      /* whole pixels replaced: block fill the buffer as a 16 bit target */
      if (depth && (!drb->stencil || stencil) &&
          pm2_clear_lb_block(pm2, drb, drb->stencil ?
                             z | (ctx->Stencil.Clear & 1) << 15 : z)) {
         mask &= ~(BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL);
         depth = stencil = GL_FALSE;
      }
   }

   if (depth || stencil) {
      const GLuint max = drb->stencil ? 0x7fff : 0xffff;
      const GLuint z = MIN2((GLuint) (ctx->Depth.Clear * (max + 1)), max);

      ds = PM2_DM_ENABLE | PM2_DM_SOURCE_REG | (7 << PM2_DM_FUNC_SHIFT);
      if (depth)
         ds |= PM2_DM_WRITE;

      p = pm2AllocRegs(pm2, 2 * 16);
      if (!p)
         return;
      p = pm2_out(p, PM2_FBWRITEMODE, 0);
      p = pm2_out(p, PM2_FBREADMODE, 0);
      p = pm2_out(p, PM2_COLORDDAMODE, 0);
      p = pm2_out(p, PM2_TEXTURECOLORMODE, 0);
      p = pm2_out(p, PM2_FOGMODE, 0);
      p = pm2_out(p, PM2_YUVMODE, 0);
      p = pm2_out(p, PM2_LBREADMODE, depth && (stencil || !drb->stencil) ?
                  0 : PM2_LBRM_READDEST);
      p = pm2_out(p, PM2_LBWRITEMODE, 1);
      p = pm2_out(p, PM2_WINDOW, 0);
      p = pm2_out(p, PM2_DEPTH, z);
      p = pm2_out(p, PM2_DEPTHMODE, ds);
      if (drb->stencil) {
         p = pm2_out(p, PM2_STENCILDATA, (ctx->Stencil.Clear & 1) | (1 << 8) |
                     (stencil ? 1 << 16 : 0));
         p = pm2_out(p, PM2_STENCILMODE, 1 | (7 << PM2_SM_FUNC_SHIFT) |
                     ((stencil ? PM2_SOP_REPLACE : PM2_SOP_KEEP) <<
                      PM2_SM_DPPASS_SHIFT));
      }
      p = pm2_out(p, PM2_RECTANGLEORIGIN, 0);
      p = pm2_out(p, PM2_RECTANGLESIZE, (pm2->height << 16) | pm2->width);
      p = pm2_out(p, PM2_RENDER, PM2_RENDER_RECTANGLE |
                  PM2_RENDER_INCREASEX | PM2_RENDER_INCREASEY);
      pm2CommitRegs(pm2, p);
      pm2->dirty |= PM2_UPLOAD_FB | PM2_UPLOAD_LB | PM2_UPLOAD_SHADE |
                    PM2_UPLOAD_TEX | PM2_UPLOAD_ALPHA;
      mask &= ~(BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL);
   }

   softwareMask |= mask;
   if (softwareMask)
      _swrast_Clear(ctx, softwareMask);
}


static void
pm2Finish(struct gl_context *ctx)
{
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);

   ctx->Driver.Flush(ctx, 0);
   if (pm2->sync_bo)
      pm2_bo_wait(pm2->sync_bo, 0);
}

static void
pm2Flush(struct gl_context *ctx, unsigned gallium_flush_flags)
{
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);
   __DRIcontext *driContext = pm2->driContext;

   pm2SwFinish(pm2);
   pm2FlushCmdBuf(pm2);

   /* Teardown binds the context without a drawable */
   if (pm2->front_buffer_dirty && ctx->DrawBuffer &&
       _mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      __DRIscreen *const screen = pm2->screen->driScreen;

      if (screen->dri2.loader && screen->dri2.loader->base.version >= 2 &&
          screen->dri2.loader->flushFrontBuffer &&
          driContext->driDrawablePriv &&
          driContext->driDrawablePriv->loaderPrivate) {
         /* The loader flushes this context again while copying */
         pm2->front_buffer_dirty = GL_FALSE;
         (*screen->dri2.loader->flushFrontBuffer)(driContext->driDrawablePriv,
                       driContext->driDrawablePriv->loaderPrivate);
      }
   }
}


void
pm2InitRenderFuncs(struct dd_function_table *functions)
{
   functions->Clear = pm2Clear;
   functions->Finish = pm2Finish;
   functions->Flush = pm2Flush;
}
