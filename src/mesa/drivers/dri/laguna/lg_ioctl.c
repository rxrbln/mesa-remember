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
 * \file lg_ioctl.c
 * CL-GD5465 command submission and buffer synchronization.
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

#include "lg_context.h"
#include "lg_ioctl.h"
#include "lg_state.h"

static void
lgSubmit( lgContextPtr lmesa )
{
   if (lmesa->cmdbuf.used == 0)
      return;

   /* Every submission references the sync buffer, see lgFinish */
   if (lmesa->sync_bo)
      lg_cmdbuf_add_bo(&lmesa->cmdbuf, lmesa->sync_bo, LAGUNA_SUBMIT_BO_READ);

   if (LG_DEBUG & DEBUG_VERBOSE_IOCTL) {
      unsigned i;

      fprintf(stderr, "%s: %u dwords, %u bos, packets", __func__,
              lmesa->cmdbuf.used, lmesa->cmdbuf.nr_bos);
      for (i = 0; i < lmesa->cmdbuf.used;
           i += 1 + LAGUNA_PKT_NDW(lmesa->cmdbuf.buf[i]))
         fprintf(stderr, " %u/%u", LAGUNA_PKT_TYPE(lmesa->cmdbuf.buf[i]),
                 LAGUNA_PKT_NDW(lmesa->cmdbuf.buf[i]));
      fprintf(stderr, "\n");
   }

   lg_cmdbuf_submit(&lmesa->cmdbuf, lmesa->lgScreen->sPriv->fd);

   /* The kernel does not preserve hardware state across submissions. */
   lmesa->dirty |= LG_UPLOAD_ALL;
}

/**
 * Make room for ndw dwords referencing the given buffers in the current
 * batch, submitting it first if it would exceed the limits.  Returns
 * GL_FALSE if the buffers can never fit together.
 */
GLboolean
lgReserveBatch( lgContextPtr lmesa, struct lg_bo *const *bos,
                 unsigned nr_bos, unsigned ndw )
{
   const uint64_t vram = lmesa->lgScreen->vram_avail;
   const uint64_t gtt = lmesa->lgScreen->gtt_size;
   struct lg_cmdbuf *cb = &lmesa->cmdbuf;

   /* Batches keep a margin for placement, one set of buffers may use all */
   if (cb->bo_size + lg_cmdbuf_extra_size(cb, bos, nr_bos, false) >
       vram * LG_BATCH_VRAM_PERCENT / 100 ||
       cb->gtt_size + lg_cmdbuf_extra_size(cb, bos, nr_bos, true) >
       gtt * LG_BATCH_VRAM_PERCENT / 100 ||
       cb->used + ndw > LG_CMDBUF_FLUSH_DWORDS)
      lgSubmit(lmesa);

   return lg_cmdbuf_extra_size(cb, bos, nr_bos, false) <= vram &&
          lg_cmdbuf_extra_size(cb, bos, nr_bos, true) <= gtt;
}

/* The vendor HAL's ordered dither matrix (CLVMD3D state upload) */
static const GLuint lg_dither[8] = {
   0x04150415, 0x62736273, 0x15041504, 0x73627362,
   0x04150415, 0x62736273, 0x15041504, 0x73627362
};

/* Emit the dirty state ahead of ndw dwords of primitive packets. */
static GLboolean
lgEmitHwState( lgContextPtr lmesa, unsigned ndw )
{
   struct lg_renderbuffer *rb = lmesa->draw_rb;
   struct lg_renderbuffer *drb = lmesa->depth_rb;
   const GLboolean zbuf = drb && (lmesa->setup.flags & LAGUNA_PRIM_Z);
   struct lg_bo *bos[3];
   unsigned nr_bos = 0, extra;

   bos[nr_bos++] = rb->bo;
   if (zbuf)
      bos[nr_bos++] = drb->bo;
   if (lmesa->tex_bo)
      bos[nr_bos++] = lmesa->tex_bo;

   extra = (1 + sizeof(struct drm_laguna_pkt_context) / 4) +
	   (1 + 2 * (4 + 8)) +
	   (1 + sizeof(struct drm_laguna_pkt_texture) / 4) + 1;

   if (!lgReserveBatch( lmesa, bos, nr_bos, extra + ndw )) {
      fprintf(stderr, "laguna: render target and texture exceed video memory\n");
      return GL_FALSE;
   }

   /* A context packet resets the depth buffer use and the texture */
   if (zbuf != lmesa->ctx_depth)
      lmesa->dirty |= LG_UPLOAD_CONTEXT;

   if (lmesa->dirty & LG_UPLOAD_CONTEXT) {
      struct drm_laguna_pkt_context *c;

      c = (struct drm_laguna_pkt_context *)
	 lg_cmdbuf_packet( &lmesa->cmdbuf, LAGUNA_PKT_CONTEXT, sizeof(*c) / 4 );
      if (!c)
	 return GL_FALSE;

      c->color_bo = lg_cmdbuf_add_bo( &lmesa->cmdbuf, rb->bo,
				      LAGUNA_SUBMIT_BO_WRITE );
      if ((int) c->color_bo < 0)
	 return GL_FALSE;
      c->color_offset = 0;
      c->width = rb->base.Base.Width;
      c->height = rb->base.Base.Height;
      c->cpp = rb->cpp;
      if (zbuf) {
	 c->depth_bo = lg_cmdbuf_add_bo( &lmesa->cmdbuf, drb->bo,
					 LAGUNA_SUBMIT_BO_READ |
					 LAGUNA_SUBMIT_BO_WRITE );
	 if ((int) c->depth_bo < 0)
	    return GL_FALSE;
      } else {
	 c->depth_bo = LAGUNA_NO_BO;
      }
      c->depth_offset = 0;
      c->pad = 0;
      lmesa->ctx_depth = zbuf;
      lmesa->dirty |= LG_UPLOAD_STATE | LG_UPLOAD_TEXTURE;
   }

   if (lmesa->dirty & LG_UPLOAD_STATE) {
      const GLboolean bconst = (lmesa->render & LAGUNA_RENDER_BLEND_MASK) ==
			       LAGUNA_RENDER_BLEND_CONST;
      GLuint n = 4 + (lmesa->dither ? 8 : 0) + (bconst ? 2 : 0), *p, i;

      p = lg_cmdbuf_packet( &lmesa->cmdbuf, LAGUNA_PKT_STATE, 2 * n );
      if (!p)
	 return GL_FALSE;
      *p++ = LAGUNA_REG_RENDER;
      *p++ = lmesa->render;
      *p++ = LAGUNA_REG_FOG_COLOR;
      *p++ = lmesa->fog_color;
      /* Alpha tests by the colour key: all four compares, low = high */
      *p++ = LAGUNA_REG_COLORKEY_LOW;
      *p++ = lmesa->colorkey ? 0x0f000000 | LG_COLORKEY : 0;
      *p++ = LAGUNA_REG_COLORKEY_HIGH;
      *p++ = lmesa->colorkey ? LG_COLORKEY : 0;
      if (bconst) {
	 *p++ = LAGUNA_REG_BLEND_SRC;
	 *p++ = lmesa->blend_src;
	 *p++ = LAGUNA_REG_BLEND_DST;
	 *p++ = lmesa->blend_dst;
      }
      if (lmesa->dither) {
	 for (i = 0; i < 8; i++) {
	    *p++ = LAGUNA_REG_DITHER + 4 * i;
	    *p++ = lg_dither[i];
	 }
      }
   }

   if ((lmesa->dirty & LG_UPLOAD_TEXTURE) && lmesa->tex_bo) {
      struct drm_laguna_pkt_texture *t;

      t = (struct drm_laguna_pkt_texture *)
	 lg_cmdbuf_packet( &lmesa->cmdbuf, LAGUNA_PKT_TEXTURE, sizeof(*t) / 4 );
      if (!t)
	 return GL_FALSE;
      t->bo = lg_cmdbuf_add_bo( &lmesa->cmdbuf, lmesa->tex_bo,
				LAGUNA_SUBMIT_BO_READ );
      if ((int) t->bo < 0)
	 return GL_FALSE;
      t->offset = lmesa->tex_offset;
      t->control = lmesa->tex_control;
      if ((lmesa->render & LAGUNA_RENDER_BLEND_MASK) ==
	  LAGUNA_RENDER_BLEND_SRCALPHA &&
	  (t->control & LAGUNA_TEX_FORMAT_MASK) == LAGUNA_TEX_FORMAT_ARGB1555)
	 t->control |= LAGUNA_TEX_ALPHA1;
      t->flags = lmesa->CurrentTexObj && lmesa->CurrentTexObj->numLevels > 1 ?
		 LAGUNA_TEXPKT_MIPMAP : 0;
      if (lmesa->CurrentTexObj)
	 lmesa->CurrentTexObj->used_frame = lmesa->frame + 1;
   }

   lmesa->dirty = 0;

   if (rb->base.Base.Name == 0 &&
       lmesa->glCtx.DrawBuffer->_ColorDrawBufferIndexes[0] == BUFFER_FRONT_LEFT)
      lmesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

/**
 * Turn the pending primitives into a packet, preceded by any state
 * changes.
 */
void
lgFlushVertices( lgContextPtr lmesa )
{
   GLuint ndw = lmesa->vb_used;
   uint32_t *pkt;

   if (!ndw)
      return;

   lmesa->vb_used = 0;

   if (LG_DEBUG & DEBUG_VERBOSE_PRIM)
      fprintf(stderr, "%s: %u dwords of primitives%s\n", __func__, ndw,
	      lmesa->draw_rb && lmesa->draw_rb->bo ? "" : ", no render target");
   if (!lmesa->draw_rb || !lmesa->draw_rb->bo)
      return;

   if (!lgEmitHwState(lmesa, ndw + 1))
      return;

   pkt = lg_cmdbuf_packet(&lmesa->cmdbuf, LAGUNA_PKT_PRIM, ndw);
   if (pkt)
      memcpy(pkt, lmesa->vb, ndw * 4);
}

/**
 * Flush everything queued so far to the kernel.
 */
void
lgFlushCmdBuf( lgContextPtr lmesa )
{
   FLUSH_BATCH(lmesa);
   lgSubmit(lmesa);
}

/**
 * Submit at the end of a frame and wait for the previous frame, so the
 * application can not queue up an unbounded number of frames.
 */
void
lgFlushFrame( lgContextPtr lmesa )
{
   struct lg_bo **bo = &lmesa->throttle_bo[lmesa->frame & 1];
   struct lg_bo *prev = lmesa->throttle_bo[(lmesa->frame + 1) & 1];

   FLUSH_BATCH(lmesa);

   if (lmesa->cmdbuf.used) {
      if (!*bo)
         *bo = lg_bo_create(&lmesa->lgScreen->bom, 4096,
                             LAGUNA_GEM_DOMAIN_VRAM);
      if (*bo)
         lg_cmdbuf_add_bo(&lmesa->cmdbuf, *bo, LAGUNA_SUBMIT_BO_READ);
      lgSubmit(lmesa);
      lmesa->frame++;
   }

   if (prev) {
      lg_bo_wait(prev, 0);
      lgTexHeapFrame(&lmesa->lgScreen->texheap);
   }
}

/**
 * Prepare a renderbuffer for CPU access.
 */
void
lgWaitRenderbuffer( lgContextPtr lmesa, struct lg_renderbuffer *rb,
                     GLbitfield mode )
{
   if (!rb->bo)
      return;

   if (lg_cmdbuf_references(&lmesa->cmdbuf, rb->bo) ||
       (lmesa->vb_used && (rb == lmesa->draw_rb || rb == lmesa->depth_rb)))
      lgFlushCmdBuf(lmesa);

   lg_bo_wait(rb->bo, (mode & GL_MAP_WRITE_BIT) ? 0 : LAGUNA_GEM_WAIT_READ);
   lgWaitIdle(lmesa);
}

/*
 * CPU accesses of video memory with the engine idle (vram_access_idle):
 * the vendor's DirectDraw Lock waits for the engine before handing out a
 * frame buffer pointer; Quake 1 locked the board while textures were
 * written during rendering.  Waits for all work of the context.
 */
void
lgWaitIdle( lgContextPtr lmesa )
{
   if (!lmesa->vram_access_idle)
      return;
   FLUSH_BATCH(lmesa);
   if (lmesa->cmdbuf.used)
      lgFlushCmdBuf(lmesa);
   if (lmesa->sync_bo)
      lg_bo_wait(lmesa->sync_bo, 0);
}

/* Surfaces of the kernel interface: at the global pitch, offset 0 */
static GLboolean
lgBlitTarget( const struct lg_renderbuffer *rb )
{
   return rb->bo && (rb->cpp == 1 || rb->cpp == 2 || rb->cpp == 4) &&
	  rb->base.Base.Width * rb->cpp <= rb->pitch;
}

/**
 * Screen to screen copy between two renderbuffers of the same format.
 * Coordinates are buffer relative (top to bottom).
 */
static GLboolean
lgBlit( lgContextPtr lmesa,
	struct lg_renderbuffer *src, GLint srcx, GLint srcy,
	struct lg_renderbuffer *dst, GLint dstx, GLint dsty,
	GLsizei width, GLsizei height )
{
   struct drm_laguna_pkt_blit *blit;
   struct lg_bo *bos[2] = { src->bo, dst->bo };

   if (!lgBlitTarget(src) || !lgBlitTarget(dst) || src->cpp != dst->cpp ||
       src->pitch != dst->pitch)
      return GL_FALSE;

   FLUSH_BATCH(lmesa);

   if (!lgReserveBatch(lmesa, bos, 2, 1 + sizeof(*blit) / 4))
      return GL_FALSE;

   blit = (struct drm_laguna_pkt_blit *)
      lg_cmdbuf_packet(&lmesa->cmdbuf, LAGUNA_PKT_BLIT, sizeof(*blit) / 4);
   if (!blit)
      return GL_FALSE;

   blit->src_bo = lg_cmdbuf_add_bo(&lmesa->cmdbuf, src->bo,
				   LAGUNA_SUBMIT_BO_READ);
   blit->src_offset = srcy * src->pitch + srcx * src->cpp;
   blit->dst_bo = lg_cmdbuf_add_bo(&lmesa->cmdbuf, dst->bo,
				   LAGUNA_SUBMIT_BO_WRITE);
   blit->dst_offset = dsty * dst->pitch + dstx * dst->cpp;
   blit->width = width * dst->cpp;
   blit->height = height;
   return GL_TRUE;
}

static GLboolean
lgFillBuffer( lgContextPtr lmesa, struct lg_renderbuffer *rb,
	      GLint x, GLint y, GLint w, GLint h, GLuint value )
{
   struct drm_laguna_pkt_fill *fill;

   if (!lgBlitTarget(rb))
      return GL_FALSE;

   if (!lgReserveBatch(lmesa, &rb->bo, 1, 1 + sizeof(*fill) / 4))
      return GL_FALSE;

   fill = (struct drm_laguna_pkt_fill *)
      lg_cmdbuf_packet(&lmesa->cmdbuf, LAGUNA_PKT_FILL, sizeof(*fill) / 4);
   if (!fill)
      return GL_FALSE;

   fill->bo = lg_cmdbuf_add_bo(&lmesa->cmdbuf, rb->bo,
			       LAGUNA_SUBMIT_BO_WRITE);
   fill->offset = y * rb->pitch + x * rb->cpp;
   fill->width = w * rb->cpp;
   fill->height = h;
   /* The 32 bit colour register repeats per byte offset */
   fill->color = rb->cpp == 1 ? value * 0x01010101 :
		 rb->cpp == 2 ? value * 0x00010001 : value;
   fill->pad = 0;
   return GL_TRUE;
}

static GLuint
lgPackColor( mesa_format format, const GLubyte c[4] )
{
   switch (format) {
   case MESA_FORMAT_B5G6R5_UNORM:
      return PACK_COLOR_565( c[0], c[1], c[2] );
   case MESA_FORMAT_B8G8R8A8_UNORM:
   case MESA_FORMAT_B8G8R8X8_UNORM:
      return PACK_COLOR_8888( c[3], c[0], c[1], c[2] );
   default:
      return ~0u;
   }
}

static void
lgClear( struct gl_context *ctx, GLbitfield mask )
{
   lgContextPtr lmesa = LG_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   GLint cx, cy, cw, ch;
   GLuint i;

   lgPrepareRender( lmesa );
   FLUSH_BATCH( lmesa );

   if (!_mesa_is_winsys_fbo(fb) || (lmesa->Fallback & LG_FALLBACK_DISABLE)) {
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
      const GLfloat *c = ctx->Color.ClearColor.f;
      GLubyte ub[4];
      GLuint value;
      int j;

      if (idx == BUFFER_NONE || !rb || !(mask & BITFIELD_BIT(idx)) ||
	  GET_COLORMASK(ctx->Color.ColorMask, i) != 0xf)
         continue;

      for (j = 0; j < 4; j++)
         UNCLAMPED_FLOAT_TO_UBYTE(ub[j], c[j]);
      value = lgPackColor( rb->Format, ub );
      if (value == ~0u)
	 continue;

      if (lgFillBuffer(lmesa, lg_renderbuffer(rb), cx, cy, cw, ch, value)) {
         mask &= ~BITFIELD_BIT(idx);
         if (idx == BUFFER_FRONT_LEFT)
            lmesa->front_buffer_dirty = GL_TRUE;
      }
   }

   if ((mask & BUFFER_BIT_DEPTH) && lmesa->depth_rb) {
      if (!ctx->Depth.Mask ||
	  lgFillBuffer(lmesa, lmesa->depth_rb, cx, cy, cw, ch,
		       (GLuint) (ctx->Depth.Clear * 0xffff)))
	 mask &= ~BUFFER_BIT_DEPTH;
   }

   if (mask)
      _swrast_Clear( ctx, mask );
}

static void
lgFinish( struct gl_context *ctx )
{
   lgContextPtr lmesa = LG_CONTEXT(ctx);

   ctx->Driver.Flush(ctx, 0);

   if (lmesa->sync_bo)
      lg_bo_wait(lmesa->sync_bo, 0);
}

static void
lgFlush( struct gl_context *ctx, unsigned gallium_flush_flags )
{
   lgContextPtr lmesa = LG_CONTEXT(ctx);
   __DRIcontext *driContext = lmesa->driContext;

   lgFlushCmdBuf( lmesa );

   /* Teardown binds the context without a drawable */
   if (lmesa->front_buffer_dirty && ctx->DrawBuffer &&
       _mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      __DRIscreen *const screen = lmesa->lgScreen->sPriv;

      if (screen->dri2.loader && screen->dri2.loader->base.version >= 2 &&
          screen->dri2.loader->flushFrontBuffer &&
          driContext->driDrawablePriv &&
          driContext->driDrawablePriv->loaderPrivate) {
         /* The loader flushes this context again while copying, rendering
          * to the front buffer sets the flag again
          */
         lmesa->front_buffer_dirty = GL_FALSE;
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
lgTryCopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
		  GLsizei width, GLsizei height,
		  GLint dstx, GLint dsty, GLenum type )
{
   lgContextPtr lmesa = LG_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct gl_framebuffer *read_fb = ctx->ReadBuffer;
   struct lg_renderbuffer *src, *dst;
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

   dst = lg_renderbuffer(fb->_ColorDrawBuffers[0]);
   src = lg_renderbuffer(read_fb->_ColorReadBuffer);
   if (!src->bo || !dst->bo)
      return GL_FALSE;

   lgPrepareRender( lmesa );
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
   if (!lgBlit( lmesa, src, srcx, read_fb->Height - srcy - height,
		 dst, dstx, fb->Height - dsty - height, width, height ))
      return GL_FALSE;

   if (_mesa_is_front_buffer_drawing(fb))
      lmesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

static void
lgCopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
	       GLsizei width, GLsizei height,
	       GLint dstx, GLint dsty, GLenum type )
{
   if (!lgTryCopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type ))
      _swrast_CopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type );
}

void lgInitIoctlFuncs( struct dd_function_table *functions )
{
   functions->Clear = lgClear;
   functions->Flush = lgFlush;
   functions->Finish = lgFinish;
   functions->CopyPixels = lgCopyPixels;
}
