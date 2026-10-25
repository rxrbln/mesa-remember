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
 * \file s3v_ioctl.c
 * S3 ViRGE command submission and buffer synchronization.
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

#include "s3v_context.h"
#include "s3v_ioctl.h"
#include "s3v_state.h"

/* Share of video memory referenced by one submission */
#define S3V_BATCH_VRAM_PERCENT	70

static void
s3vSubmit( s3vContextPtr vmesa )
{
   if (vmesa->cmdbuf.used == 0)
      return;

   /* Every submission references the sync buffer, see s3vFinish */
   if (vmesa->sync_bo)
      s3v_cmdbuf_add_bo(&vmesa->cmdbuf, vmesa->sync_bo, S3VIRGE_SUBMIT_BO_READ);

   if (S3V_DEBUG & DEBUG_VERBOSE_IOCTL)
      fprintf(stderr, "%s: %u dwords, %u bos\n", __func__,
              vmesa->cmdbuf.used, vmesa->cmdbuf.nr_bos);

   s3v_cmdbuf_submit(&vmesa->cmdbuf, vmesa->s3vScreen->sPriv->fd);

   /* The kernel does not preserve hardware state across submissions. */
   vmesa->dirty |= S3V_UPLOAD_ALL;
}

/**
 * Make room for ndw dwords referencing the given buffers in the current
 * batch, submitting it first if it would exceed the limits.  Returns
 * GL_FALSE if the buffers can never fit together.
 */
GLboolean
s3vReserveBatch( s3vContextPtr vmesa, struct s3v_bo *const *bos,
                 unsigned nr_bos, unsigned ndw )
{
   const uint64_t limit = vmesa->s3vScreen->vram_avail *
                          S3V_BATCH_VRAM_PERCENT / 100;
   struct s3v_cmdbuf *cb = &vmesa->cmdbuf;

   if (cb->bo_size + s3v_cmdbuf_extra_size(cb, bos, nr_bos) > limit ||
       cb->used + ndw > S3V_CMDBUF_FLUSH_DWORDS)
      s3vSubmit(vmesa);

   return s3v_cmdbuf_extra_size(cb, bos, nr_bos) <= limit;
}

/* Emit the dirty state ahead of ndw dwords of triangle data. */
static GLboolean
s3vEmitHwState( s3vContextPtr vmesa, unsigned ndw )
{
   struct s3v_renderbuffer *rb = vmesa->draw_rb;
   struct s3v_renderbuffer *drb = vmesa->depth_rb;
   const GLboolean zbuf = drb && (vmesa->cmd & S3VIRGE_CMD_ZBUF_MASK) ==
				S3VIRGE_CMD_ZBUF_ON;
   struct s3v_bo *bos[3];
   unsigned nr_bos = 0, extra;

   bos[nr_bos++] = rb->bo;
   if (zbuf)
      bos[nr_bos++] = drb->bo;
   if (vmesa->tex_bo)
      bos[nr_bos++] = vmesa->tex_bo;

   extra = (1 + sizeof(struct drm_s3virge_pkt_context) / 4) +
	   (1 + sizeof(struct drm_s3virge_pkt_clip) / 4);

   if (!s3vReserveBatch( vmesa, bos, nr_bos, extra + ndw )) {
      fprintf(stderr, "s3virge: render target and texture exceed video memory\n");
      return GL_FALSE;
   }

   if (vmesa->dirty & S3V_UPLOAD_CONTEXT) {
      struct drm_s3virge_pkt_context *c;

      c = (struct drm_s3virge_pkt_context *)
	 s3v_cmdbuf_packet( &vmesa->cmdbuf, S3VIRGE_PKT_CONTEXT, sizeof(*c) / 4 );
      if (!c)
	 return GL_FALSE;

      c->color_bo = s3v_cmdbuf_add_bo( &vmesa->cmdbuf, rb->bo,
				       S3VIRGE_SUBMIT_BO_WRITE );
      c->color_offset = 0;
      c->color_pitch = rb->pitch;
      c->width = rb->base.Base.Width;
      c->height = rb->base.Base.Height;
      if (zbuf) {
	 c->depth_bo = s3v_cmdbuf_add_bo( &vmesa->cmdbuf, drb->bo,
					  S3VIRGE_SUBMIT_BO_READ |
					  S3VIRGE_SUBMIT_BO_WRITE );
	 c->depth_pitch = drb->pitch;
      } else {
	 c->depth_bo = S3VIRGE_NO_BO;
	 c->depth_pitch = 0;
      }
      c->depth_offset = 0;
      if (vmesa->tex_bo) {
	 c->tex_bo = s3v_cmdbuf_add_bo( &vmesa->cmdbuf, vmesa->tex_bo,
					S3VIRGE_SUBMIT_BO_READ );
	 c->tex_offset = vmesa->tex_offset;
	 c->tex_pitch = vmesa->tex_pitch;
	 c->tex_border_color = vmesa->CurrentTexObj->border_color;
      } else {
	 c->tex_bo = S3VIRGE_NO_BO;
	 c->tex_offset = 0;
	 c->tex_pitch = 0;
	 c->tex_border_color = 0;
      }
      c->cmd = vmesa->cmd;
      if (!zbuf)
	 c->cmd = (c->cmd & ~(S3VIRGE_CMD_ZBUF_MASK | S3VIRGE_CMD_ZUPDATE)) |
		  S3VIRGE_CMD_ZBUF_OFF;
      c->fog_color = vmesa->fog_color;

      vmesa->dirty |= S3V_UPLOAD_CLIP;
   }

   if (vmesa->dirty & S3V_UPLOAD_CLIP) {
      const GLuint x1 = MIN2(vmesa->clip.x1, rb->base.Base.Width);
      const GLuint y1 = MIN2(vmesa->clip.y1, rb->base.Base.Height);
      const GLuint x2 = MIN2(vmesa->clip.x2, rb->base.Base.Width);
      const GLuint y2 = MIN2(vmesa->clip.y2, rb->base.Base.Height);
      struct drm_s3virge_pkt_clip *clip;

      /* An empty scissor draws nothing, the triangles are dropped */
      if (x1 >= x2 || y1 >= y2) {
	 vmesa->dirty = S3V_UPLOAD_CLIP;
	 return GL_FALSE;
      }

      clip = (struct drm_s3virge_pkt_clip *)
	 s3v_cmdbuf_packet( &vmesa->cmdbuf, S3VIRGE_PKT_CLIP, sizeof(*clip) / 4 );
      if (!clip)
	 return GL_FALSE;
      clip->x1 = x1;
      clip->y1 = y1;
      clip->x2 = x2;
      clip->y2 = y2;
   }

   vmesa->dirty = 0;

   if (rb->base.Base.Name == 0 &&
       vmesa->glCtx.DrawBuffer->_ColorDrawBufferIndexes[0] == BUFFER_FRONT_LEFT)
      vmesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

/**
 * Turn the pending register blocks into a triangle packet, preceded by
 * any state changes.
 */
void
s3vFlushVertices( s3vContextPtr vmesa )
{
   GLuint ndw = vmesa->vb_used;
   uint32_t *pkt;

   if (!ndw)
      return;

   vmesa->vb_used = 0;

   if (!vmesa->draw_rb || !vmesa->draw_rb->bo)
      return;

   if (!s3vEmitHwState(vmesa, ndw + 2))
      return;

   pkt = s3v_cmdbuf_packet(&vmesa->cmdbuf, S3VIRGE_PKT_TRI, ndw + 1);
   if (pkt) {
      pkt[0] = vmesa->vb_prim;
      memcpy(pkt + 1, vmesa->vb, ndw * 4);
   }
}

/**
 * Flush everything queued so far to the kernel.
 */
void
s3vFlushCmdBuf( s3vContextPtr vmesa )
{
   FLUSH_BATCH(vmesa);
   s3vSubmit(vmesa);
}

/**
 * Submit at the end of a frame and wait for the previous frame, so the
 * application can not queue up an unbounded number of frames.
 */
void
s3vFlushFrame( s3vContextPtr vmesa )
{
   struct s3v_bo **bo = &vmesa->throttle_bo[vmesa->frame & 1];
   struct s3v_bo *prev = vmesa->throttle_bo[(vmesa->frame + 1) & 1];

   FLUSH_BATCH(vmesa);

   if (vmesa->cmdbuf.used) {
      if (!*bo)
         *bo = s3v_bo_create(&vmesa->s3vScreen->bom, 4096,
                             S3VIRGE_GEM_DOMAIN_VRAM);
      if (*bo)
         s3v_cmdbuf_add_bo(&vmesa->cmdbuf, *bo, S3VIRGE_SUBMIT_BO_READ);
      s3vSubmit(vmesa);
      vmesa->frame++;
   }

   if (prev)
      s3v_bo_wait(prev, 0);
}

/**
 * Prepare a renderbuffer for CPU access.
 */
void
s3vWaitRenderbuffer( s3vContextPtr vmesa, struct s3v_renderbuffer *rb,
                     GLbitfield mode )
{
   if (!rb->bo)
      return;

   if (s3v_cmdbuf_references(&vmesa->cmdbuf, rb->bo) ||
       (vmesa->vb_used && (rb == vmesa->draw_rb || rb == vmesa->depth_rb)))
      s3vFlushCmdBuf(vmesa);

   s3v_bo_wait(rb->bo, (mode & GL_MAP_WRITE_BIT) ? 0 : S3VIRGE_GEM_WAIT_READ);
}

/* The 2D engine limits of the kernel interface */
static GLboolean
s3vBlitTarget( const struct s3v_renderbuffer *rb )
{
   return rb->bo && rb->cpp >= 1 && rb->cpp <= 3 && !(rb->pitch % 8) &&
	  rb->pitch < 4096 && rb->base.Base.Width <= 2048 &&
	  rb->base.Base.Height <= 2048;
}

/**
 * Screen to screen copy between two renderbuffers of the same format.
 * Coordinates are buffer relative.
 */
static GLboolean
s3vBlit( s3vContextPtr vmesa,
         struct s3v_renderbuffer *src, GLint srcx, GLint srcy,
         struct s3v_renderbuffer *dst, GLint dstx, GLint dsty,
         GLsizei width, GLsizei height )
{
   struct drm_s3virge_pkt_blit *blit;
   struct s3v_bo *bos[2] = { src->bo, dst->bo };

   if (!s3vBlitTarget(src) || !s3vBlitTarget(dst) || src->cpp != dst->cpp)
      return GL_FALSE;

   FLUSH_BATCH(vmesa);

   if (!s3vReserveBatch(vmesa, bos, 2, 1 + sizeof(*blit) / 4))
      return GL_FALSE;

   blit = (struct drm_s3virge_pkt_blit *)
      s3v_cmdbuf_packet(&vmesa->cmdbuf, S3VIRGE_PKT_BLIT, sizeof(*blit) / 4);
   if (!blit)
      return GL_FALSE;

   blit->src_bo = s3v_cmdbuf_add_bo(&vmesa->cmdbuf, src->bo,
                                    S3VIRGE_SUBMIT_BO_READ);
   blit->src_offset = 0;
   blit->src_pitch = src->pitch;
   blit->dst_bo = s3v_cmdbuf_add_bo(&vmesa->cmdbuf, dst->bo,
                                    S3VIRGE_SUBMIT_BO_WRITE);
   blit->dst_offset = 0;
   blit->dst_pitch = dst->pitch;
   blit->cpp = dst->cpp;
   blit->src_x = srcx;
   blit->src_y = srcy;
   blit->dst_x = dstx;
   blit->dst_y = dsty;
   blit->width = width;
   blit->height = height;

   /* Restore the 3D state before the next primitive */
   vmesa->dirty |= S3V_UPLOAD_ALL;
   return GL_TRUE;
}

static GLboolean
s3vFillBuffer( s3vContextPtr vmesa, struct s3v_renderbuffer *rb,
               GLint x, GLint y, GLint w, GLint h, GLuint value )
{
   struct drm_s3virge_pkt_fill *fill;

   if (!s3vBlitTarget(rb))
      return GL_FALSE;

   if (!s3vReserveBatch(vmesa, &rb->bo, 1, 1 + sizeof(*fill) / 4))
      return GL_FALSE;

   fill = (struct drm_s3virge_pkt_fill *)
      s3v_cmdbuf_packet(&vmesa->cmdbuf, S3VIRGE_PKT_FILL, sizeof(*fill) / 4);
   if (!fill)
      return GL_FALSE;

   fill->bo = s3v_cmdbuf_add_bo(&vmesa->cmdbuf, rb->bo,
                                S3VIRGE_SUBMIT_BO_WRITE);
   fill->offset = 0;
   fill->pitch = rb->pitch;
   fill->cpp = rb->cpp;
   fill->x = x;
   fill->y = y;
   fill->width = w;
   fill->height = h;
   fill->color = value;

   vmesa->dirty |= S3V_UPLOAD_ALL;
   return GL_TRUE;
}

static void
s3vClear( struct gl_context *ctx, GLbitfield mask )
{
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   GLint cx, cy, cw, ch;
   GLuint i;

   s3vPrepareRender( vmesa );
   FLUSH_BATCH( vmesa );

   if (!_mesa_is_winsys_fbo(fb) || (vmesa->Fallback & S3V_FALLBACK_DISABLE)) {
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
      GLubyte ub[3];
      int j;

      if (idx == BUFFER_NONE || !rb || !(mask & BITFIELD_BIT(idx)) ||
	  (GET_COLORMASK(ctx->Color.ColorMask, i) & 0x7) != 0x7 ||
	  rb->Format != MESA_FORMAT_B5G5R5X1_UNORM)
         continue;

      for (j = 0; j < 3; j++)
         UNCLAMPED_FLOAT_TO_UBYTE(ub[j], c[j]);

      if (s3vFillBuffer(vmesa, s3v_renderbuffer(rb), cx, cy, cw, ch,
                        s3vPack1555(ub[0], ub[1], ub[2]))) {
         mask &= ~BITFIELD_BIT(idx);
         if (idx == BUFFER_FRONT_LEFT)
            vmesa->front_buffer_dirty = GL_TRUE;
      }
   }

   if ((mask & BUFFER_BIT_DEPTH) && vmesa->depth_rb) {
      if (!ctx->Depth.Mask ||
	  s3vFillBuffer(vmesa, vmesa->depth_rb, cx, cy, cw, ch,
			(GLuint) (ctx->Depth.Clear * 0xffff)))
	 mask &= ~BUFFER_BIT_DEPTH;
   }

   if (mask)
      _swrast_Clear( ctx, mask );
}

static void
s3vFinish( struct gl_context *ctx )
{
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);

   ctx->Driver.Flush(ctx, 0);

   if (vmesa->sync_bo)
      s3v_bo_wait(vmesa->sync_bo, 0);
}

static void
s3vFlush( struct gl_context *ctx, unsigned gallium_flush_flags )
{
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);
   __DRIcontext *driContext = vmesa->driContext;

   s3vFlushCmdBuf( vmesa );

   /* Teardown binds the context without a drawable */
   if (vmesa->front_buffer_dirty && ctx->DrawBuffer &&
       _mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      __DRIscreen *const screen = vmesa->s3vScreen->sPriv;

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
s3vTryCopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
		  GLsizei width, GLsizei height,
		  GLint dstx, GLint dsty, GLenum type )
{
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct gl_framebuffer *read_fb = ctx->ReadBuffer;
   struct s3v_renderbuffer *src, *dst;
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

   dst = s3v_renderbuffer(fb->_ColorDrawBuffers[0]);
   src = s3v_renderbuffer(read_fb->_ColorReadBuffer);
   if (!src->bo || !dst->bo)
      return GL_FALSE;

   s3vPrepareRender( vmesa );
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
   if (!s3vBlit( vmesa, src, srcx, read_fb->Height - srcy - height,
		 dst, dstx, fb->Height - dsty - height, width, height ))
      return GL_FALSE;

   if (_mesa_is_front_buffer_drawing(fb))
      vmesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

static void
s3vCopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
	       GLsizei width, GLsizei height,
	       GLint dstx, GLint dsty, GLenum type )
{
   if (!s3vTryCopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type ))
      _swrast_CopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type );
}

void s3vInitIoctlFuncs( struct dd_function_table *functions )
{
   functions->Clear = s3vClear;
   functions->Flush = s3vFlush;
   functions->Finish = s3vFinish;
   functions->CopyPixels = s3vCopyPixels;
}
