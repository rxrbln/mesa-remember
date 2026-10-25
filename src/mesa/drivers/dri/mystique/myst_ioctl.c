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
 * \file myst_ioctl.c
 * Command submission and buffer synchronization of the Mystique driver.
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

#include "myst_context.h"
#include "myst_ioctl.h"
#include "myst_state.h"

/* Share of video memory referenced by one submission */
#define MYST_BATCH_VRAM_PERCENT	70

/* Buffers drawn together fit into the share of one submission */
GLboolean
mystBuffersFit( const mystContextPtr mmesa, uint64_t bytes )
{
   return bytes <= mmesa->mystScreen->vram_avail * MYST_BATCH_VRAM_PERCENT / 100;
}

/* The engine linearizes y addresses for these pitches only (2164W 3-74) */
GLboolean
mystPitchOk( GLuint pitch )
{
   static const GLushort pitches[] = {
      512, 640, 768, 800, 832, 960, 1024, 1152, 1280, 1600, 1664, 1920, 2048
   };
   unsigned i;

   for (i = 0; i < ARRAY_SIZE(pitches); i++)
      if (pitch == pitches[i])
         return GL_TRUE;
   return GL_FALSE;
}

static void
mystSubmit( mystContextPtr mmesa )
{
   if (mmesa->cmdbuf.used == 0)
      return;

   /* Every submission references the sync buffer, see mystFinish */
   if (mmesa->sync_bo)
      myst_cmdbuf_add_bo(&mmesa->cmdbuf, mmesa->sync_bo, MGA_SUBMIT_BO_READ,
                         false);

   if (MYST_DEBUG & DEBUG_VERBOSE_IOCTL)
      fprintf(stderr, "%s: %u dwords, %u bos\n", __func__,
              mmesa->cmdbuf.used, mmesa->cmdbuf.nr_bos);

   myst_cmdbuf_submit(&mmesa->cmdbuf, mmesa->mystScreen->sPriv->fd);

   /* The kernel does not preserve hardware state across submissions. */
   mmesa->dirty |= MYST_UPLOAD_ALL;
}

/**
 * Make room for ndw dwords referencing the given buffers in the current
 * batch, submitting it first if it would exceed the limits.  Returns
 * GL_FALSE if the buffers can never fit together.
 */
static GLboolean
mystReserveBatch( mystContextPtr mmesa, struct myst_bo *const *bos,
                  unsigned nr_bos, unsigned ndw )
{
   static const bool tex[4] = { false, false, false, false };
   const uint64_t limit = mmesa->mystScreen->vram_avail *
                          MYST_BATCH_VRAM_PERCENT / 100;
   struct myst_cmdbuf *cb = &mmesa->cmdbuf;
   uint64_t rt, t;

   assert(nr_bos <= ARRAY_SIZE(tex));
   myst_cmdbuf_extra_size(cb, bos, tex, nr_bos, &rt, &t);
   if (cb->rt_size + cb->tex_size + rt > limit ||
       cb->used + ndw > MYST_CMDBUF_FLUSH_DWORDS)
      mystSubmit(mmesa);

   myst_cmdbuf_extra_size(cb, bos, tex, nr_bos, &rt, &t);
   return rt <= limit;
}

/* Emit the dirty state ahead of ndw dwords of register blocks. */
static GLboolean
mystEmitHwState( mystContextPtr mmesa, unsigned ndw )
{
   struct myst_renderbuffer *rb = mmesa->draw_rb;
   struct myst_renderbuffer *drb = mmesa->depth_rb;
   struct myst_bo *bos[3];
   unsigned nr_bos = 0, extra;

   bos[nr_bos++] = rb->bo;
   if (drb)
      bos[nr_bos++] = drb->bo;
   if (mmesa->tex_bo)
      bos[nr_bos++] = mmesa->tex_bo;

   extra = (1 + sizeof(struct drm_mga_pkt_context) / 4) +
	   (1 + sizeof(struct drm_mga_pkt_texture) / 4) +
	   (1 + sizeof(struct drm_mga_pkt_clip) / 4);

   if (!mystReserveBatch( mmesa, bos, nr_bos, extra + ndw )) {
      fprintf(stderr, "mystique: render target and texture exceed video memory\n");
      return GL_FALSE;
   }

   if (mmesa->dirty & MYST_UPLOAD_CONTEXT) {
      struct drm_mga_pkt_context *c;

      c = (struct drm_mga_pkt_context *)
	 myst_cmdbuf_packet( &mmesa->cmdbuf, MGA_PKT_CONTEXT, sizeof(*c) / 4 );
      if (!c)
	 return GL_FALSE;

      memset( c, 0, sizeof(*c) );
      c->color_bo = myst_cmdbuf_add_bo( &mmesa->cmdbuf, rb->bo,
					MGA_SUBMIT_BO_WRITE, false );
      if (drb)
	 c->depth_bo = myst_cmdbuf_add_bo( &mmesa->cmdbuf, drb->bo,
					   MGA_SUBMIT_BO_READ |
					   MGA_SUBMIT_BO_WRITE, false );
      else
	 c->depth_bo = MGA_NO_BO;
      c->pitch = rb->pitch / rb->cpp;
      c->width = rb->base.Base.Width;
      c->height = rb->base.Base.Height;
      c->maccess = mmesa->maccess;
      c->plnwt = mmesa->plnwt;
      c->dwgctl = mmesa->dwgctl;

      mmesa->dirty |= MYST_UPLOAD_CLIP;
   }

   if ((mmesa->dirty & MYST_UPLOAD_TEX) && mmesa->tex_bo) {
      struct drm_mga_pkt_texture *t;

      t = (struct drm_mga_pkt_texture *)
	 myst_cmdbuf_packet( &mmesa->cmdbuf, MGA_PKT_TEXTURE, sizeof(*t) / 4 );
      if (!t)
	 return GL_FALSE;

      memset( t, 0, sizeof(*t) );
      t->bo = myst_cmdbuf_add_bo( &mmesa->cmdbuf, mmesa->tex_bo,
				  MGA_SUBMIT_BO_READ, true );
      t->texorg[0] = mmesa->tex_offset;
      t->reloc_mask = 1;
      t->texctl = mmesa->texctl;
      t->texwidth = mmesa->texwidth;
      t->texheight = mmesa->texheight;
   }

   if (mmesa->dirty & MYST_UPLOAD_CLIP) {
      const GLuint x1 = MIN2(mmesa->clip.x1, rb->base.Base.Width);
      const GLuint y1 = MIN2(mmesa->clip.y1, rb->base.Base.Height);
      const GLuint x2 = MIN2(mmesa->clip.x2, rb->base.Base.Width);
      const GLuint y2 = MIN2(mmesa->clip.y2, rb->base.Base.Height);
      struct drm_mga_pkt_clip *clip;

      /* An empty scissor draws nothing, the trapezoids are dropped */
      if (x1 >= x2 || y1 >= y2) {
	 mmesa->dirty = MYST_UPLOAD_CLIP;
	 return GL_FALSE;
      }

      clip = (struct drm_mga_pkt_clip *)
	 myst_cmdbuf_packet( &mmesa->cmdbuf, MGA_PKT_CLIP, sizeof(*clip) / 4 );
      if (!clip)
	 return GL_FALSE;
      clip->x1 = x1;
      clip->y1 = y1;
      clip->x2 = x2;
      clip->y2 = y2;
   }

   mmesa->dirty = 0;

   if (rb->base.Base.Name == 0 &&
       mmesa->glCtx.DrawBuffer->_ColorDrawBufferIndexes[0] == BUFFER_FRONT_LEFT)
      mmesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

/**
 * Turn the pending register blocks into a draw packet, preceded by any
 * state changes.
 */
void
mystFlushVertices( mystContextPtr mmesa )
{
   GLuint ndw = mmesa->vb_used;
   uint32_t *pkt;

   if (!ndw)
      return;

   mmesa->vb_used = 0;
   mmesa->blk_n = 0;
   mmesa->cur_dwgctl = ~0u;
   mmesa->slope_valid = 0;

   if (!mmesa->draw_rb || !mmesa->draw_rb->bo)
      return;

   if (!mystEmitHwState(mmesa, ndw + 1))
      return;

   pkt = myst_cmdbuf_packet(&mmesa->cmdbuf, MGA_PKT_DRAW, ndw);
   if (pkt)
      memcpy(pkt, mmesa->vb, ndw * 4);
}

/**
 * Flush everything queued so far to the kernel.
 */
void
mystFlushCmdBuf( mystContextPtr mmesa )
{
   FLUSH_BATCH(mmesa);
   mystSubmit(mmesa);
}

/**
 * Submit at the end of a frame and wait for the previous frame, so the
 * application can not queue up an unbounded number of frames.
 */
void
mystFlushFrame( mystContextPtr mmesa )
{
   struct myst_bo **bo = &mmesa->throttle_bo[mmesa->frame & 1];
   struct myst_bo *prev = mmesa->throttle_bo[(mmesa->frame + 1) & 1];

   FLUSH_BATCH(mmesa);

   if (mmesa->cmdbuf.used) {
      if (!*bo)
         *bo = myst_bo_create(&mmesa->mystScreen->bom, 4096,
                              MGA_GEM_DOMAIN_VRAM);
      if (*bo)
         myst_cmdbuf_add_bo(&mmesa->cmdbuf, *bo, MGA_SUBMIT_BO_READ, false);
      mystSubmit(mmesa);
      mmesa->frame++;
   }

   if (prev)
      myst_bo_wait(prev, 0);
}

/**
 * Prepare a renderbuffer for CPU access.
 */
void
mystWaitRenderbuffer( mystContextPtr mmesa, struct myst_renderbuffer *rb,
                      GLbitfield mode )
{
   if (!rb->bo)
      return;

   if (myst_cmdbuf_references(&mmesa->cmdbuf, rb->bo) ||
       (mmesa->vb_used && (rb == mmesa->draw_rb || rb == mmesa->depth_rb)))
      mystFlushCmdBuf(mmesa);

   myst_bo_wait(rb->bo, (mode & GL_MAP_WRITE_BIT) ? 0 : MGA_GEM_WAIT_READ);
}

/* Destination limits of the kernel interface, buffers start at offset 0 */
static GLboolean
mystBlitTarget( const struct myst_renderbuffer *rb )
{
   return rb->bo && (rb->cpp == 2 || rb->cpp == 4) &&
	  mystPitchOk( rb->pitch / rb->cpp );
}

/**
 * Screen to screen copy between two renderbuffers of the same format.
 * Coordinates are buffer relative.
 */
static GLboolean
mystBlit( mystContextPtr mmesa,
          struct myst_renderbuffer *src, GLint srcx, GLint srcy,
          struct myst_renderbuffer *dst, GLint dstx, GLint dsty,
          GLsizei width, GLsizei height )
{
   struct drm_mga_pkt_blit *blit;
   struct myst_bo *bos[2] = { src->bo, dst->bo };

   if (!src->bo || !mystBlitTarget(dst) || src->cpp != dst->cpp ||
       (src->pitch / src->cpp) % 8 || src->pitch / src->cpp >= 4096)
      return GL_FALSE;

   FLUSH_BATCH(mmesa);

   if (!mystReserveBatch(mmesa, bos, 2, 1 + sizeof(*blit) / 4))
      return GL_FALSE;

   blit = (struct drm_mga_pkt_blit *)
      myst_cmdbuf_packet(&mmesa->cmdbuf, MGA_PKT_BLIT, sizeof(*blit) / 4);
   if (!blit)
      return GL_FALSE;

   blit->src_bo = myst_cmdbuf_add_bo(&mmesa->cmdbuf, src->bo,
                                     MGA_SUBMIT_BO_READ, false);
   blit->src_offset = 0;
   blit->src_pitch = src->pitch / src->cpp;
   blit->dst_bo = myst_cmdbuf_add_bo(&mmesa->cmdbuf, dst->bo,
                                     MGA_SUBMIT_BO_WRITE, false);
   blit->dst_offset = 0;
   blit->dst_pitch = dst->pitch / dst->cpp;
   blit->cpp = dst->cpp;
   blit->src_x = srcx;
   blit->src_y = srcy;
   blit->dst_x = dstx;
   blit->dst_y = dsty;
   blit->width = width;
   blit->height = height;
   blit->planemask = ~0;

   /* Restore the 3D state before the next primitive */
   mmesa->dirty |= MYST_UPLOAD_ALL;
   return GL_TRUE;
}

static GLboolean
mystClearBuffer( mystContextPtr mmesa, struct myst_renderbuffer *rb,
                 GLint x, GLint y, GLint w, GLint h,
                 GLuint value, GLuint mask )
{
   struct drm_mga_pkt_clear *clear;

   if (!mystBlitTarget(rb))
      return GL_FALSE;

   if (!mystReserveBatch(mmesa, &rb->bo, 1, 1 + sizeof(*clear) / 4))
      return GL_FALSE;

   clear = (struct drm_mga_pkt_clear *)
      myst_cmdbuf_packet(&mmesa->cmdbuf, MGA_PKT_CLEAR, sizeof(*clear) / 4);
   if (!clear)
      return GL_FALSE;

   /* Replicate 16 bit values over the 32 bit color register */
   if (rb->cpp == 2) {
      value = (value & 0xffff) | (value << 16);
      mask = (mask & 0xffff) | (mask << 16);
   }

   clear->bo = myst_cmdbuf_add_bo(&mmesa->cmdbuf, rb->bo,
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

   mmesa->dirty |= MYST_UPLOAD_ALL;
   return GL_TRUE;
}

static void
mystClear( struct gl_context *ctx, GLbitfield mask )
{
   mystContextPtr mmesa = MYST_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   GLint cx, cy, cw, ch;
   GLuint i;

   mystPrepareRender( mmesa );
   FLUSH_BATCH( mmesa );

   if (!_mesa_is_winsys_fbo(fb) || (mmesa->Fallback & MYST_FALLBACK_DISABLE)) {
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
      struct myst_renderbuffer *mrb;
      const GLfloat *c = ctx->Color.ClearColor.f;
      GLubyte ub[4], m[4];
      int j;

      if (idx == BUFFER_NONE || !rb || !(mask & BITFIELD_BIT(idx)))
         continue;

      mrb = myst_renderbuffer(rb);
      for (j = 0; j < 4; j++) {
         UNCLAMPED_FLOAT_TO_UBYTE(ub[j], c[j]);
         m[j] = GET_COLORMASK_BIT(ctx->Color.ColorMask, i, j) ? 0xff : 0;
      }

      if (mystClearBuffer(mmesa, mrb, cx, cy, cw, ch,
                          mystPackColor(mrb->cpp, ub[0], ub[1], ub[2], ub[3]),
                          mystPackColor(mrb->cpp, m[0], m[1], m[2], m[3]))) {
         mask &= ~BITFIELD_BIT(idx);
         if (idx == BUFFER_FRONT_LEFT)
            mmesa->front_buffer_dirty = GL_TRUE;
      }
   }

   if ((mask & BUFFER_BIT_DEPTH) && mmesa->depth_rb) {
      if (!ctx->Depth.Mask ||
	  mystClearBuffer(mmesa, mmesa->depth_rb, cx, cy, cw, ch,
			  (GLuint) (ctx->Depth.Clear * 0xffff), 0xffff))
	 mask &= ~BUFFER_BIT_DEPTH;
   }

   if (mask)
      _swrast_Clear( ctx, mask );
}

static void
mystFinish( struct gl_context *ctx )
{
   mystContextPtr mmesa = MYST_CONTEXT(ctx);

   ctx->Driver.Flush(ctx, 0);

   if (mmesa->sync_bo)
      myst_bo_wait(mmesa->sync_bo, 0);
}

static void
mystFlush( struct gl_context *ctx, unsigned gallium_flush_flags )
{
   mystContextPtr mmesa = MYST_CONTEXT(ctx);
   __DRIcontext *driContext = mmesa->driContext;

   mystFlushCmdBuf( mmesa );

   /* Teardown binds the context without a drawable */
   if (mmesa->front_buffer_dirty && ctx->DrawBuffer &&
       _mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      __DRIscreen *const screen = mmesa->mystScreen->sPriv;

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
mystTryCopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
		   GLsizei width, GLsizei height,
		   GLint dstx, GLint dsty, GLenum type )
{
   mystContextPtr mmesa = MYST_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct gl_framebuffer *read_fb = ctx->ReadBuffer;
   struct myst_renderbuffer *src, *dst;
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

   dst = myst_renderbuffer(fb->_ColorDrawBuffers[0]);
   src = myst_renderbuffer(read_fb->_ColorReadBuffer);
   if (!src->bo || !dst->bo)
      return GL_FALSE;

   mystPrepareRender( mmesa );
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
   if (!mystBlit( mmesa, src, srcx, read_fb->Height - srcy - height,
		  dst, dstx, fb->Height - dsty - height, width, height ))
      return GL_FALSE;

   if (_mesa_is_front_buffer_drawing(fb))
      mmesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

static void
mystCopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
		GLsizei width, GLsizei height,
		GLint dstx, GLint dsty, GLenum type )
{
   if (!mystTryCopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type ))
      _swrast_CopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type );
}

void mystInitIoctlFuncs( struct dd_function_table *functions )
{
   functions->Clear = mystClear;
   functions->Flush = mystFlush;
   functions->Finish = mystFinish;
   functions->CopyPixels = mystCopyPixels;
}
