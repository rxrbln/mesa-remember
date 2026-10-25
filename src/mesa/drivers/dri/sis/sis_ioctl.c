/*
 * Copyright 2000 Silicon Integrated Systems Corp, Inc., HsinChu, Taiwan.
 * Copyright 2003 Eric Anholt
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
 * \file sis_ioctl.c
 * Command submission, clears and buffer copies through the sis kernel
 * driver.
 *
 * \author Sung-Ching Lin <sclin@sis.com.tw>
 * \author Eric Anholt <anholt@FreeBSD.org>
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

#include "sis_context.h"
#include "sis_ioctl.h"
#include "sis_state.h"
#include "sis_tris.h"

/* Share of video memory referenced by one submission */
#define SIS_BATCH_VRAM_PERCENT	70

/* SIS_DEBUG=dump: buffer list and packets of a submission, the input
 * of tools/sis-replay.c
 */
static void
sisDumpCmds( const struct sis_cmdbuf *cb )
{
   unsigned i, pos = 0;

   fprintf(stderr, "submit %u dwords %u bos\n", cb->used, cb->nr_bos);
   for (i = 0; i < cb->nr_bos; i++)
      fprintf(stderr, "bo %u size %llu flags %x\n", i,
	      (unsigned long long) cb->bos[i]->size, cb->bo_list[i].flags);
   while (pos < cb->used) {
      const uint32_t hdr = cb->buf[pos++];
      const unsigned ndw = SIS_PKT_NDW(hdr);

      fprintf(stderr, "pkt %u ndw %u:", SIS_PKT_TYPE(hdr), ndw);
      for (i = 0; i < ndw && pos + i < cb->used; i++)
	 fprintf(stderr, " %08x", cb->buf[pos + i]);
      fprintf(stderr, "\n");
      pos += ndw;
   }
}

static void
sisSubmit( sisContextPtr smesa )
{
   if (smesa->cmdbuf.used == 0)
      return;

   /* Every submission references the sync buffer, see sisFinish */
   if (smesa->sync_bo)
      sis_cmdbuf_add_bo(&smesa->cmdbuf, smesa->sync_bo, SIS_SUBMIT_BO_READ,
                        false);

   if (SIS_DEBUG & DEBUG_IOCTL)
      fprintf(stderr, "%s: %u dwords, %u bos\n", __func__,
              smesa->cmdbuf.used, smesa->cmdbuf.nr_bos);

   if (SIS_DEBUG & DEBUG_DUMP)
      sisDumpCmds(&smesa->cmdbuf);

   sis_cmdbuf_submit(&smesa->cmdbuf, smesa->sisScreen->driScreen->fd);

   /* The kernel does not preserve hardware state across submissions. */
   smesa->dirty |= SIS_UPLOAD_ALL;
}

/**
 * Make room for ndw dwords referencing the given buffers in the current
 * batch, submitting it first if it would exceed the limits.  Buffers only
 * used as textures may be placed in AGP memory, render targets need video
 * memory.  Returns GL_FALSE if the buffers can never fit together.
 */
GLboolean
sisReserveBatch( sisContextPtr smesa, struct sis_bo *const *bos,
                 const bool *texture, unsigned nr_bos, unsigned ndw )
{
   const sisScreenRec *screen = smesa->sisScreen;
   const uint64_t rt_limit = screen->vram_avail * SIS_BATCH_VRAM_PERCENT / 100;
   const uint64_t limit = (screen->vram_avail + screen->agp_size) *
                          SIS_BATCH_VRAM_PERCENT / 100;
   struct sis_cmdbuf *cb = &smesa->cmdbuf;
   uint64_t rt, tex;

   sis_cmdbuf_extra_size(cb, bos, texture, nr_bos, &rt, &tex);
   if (cb->rt_size + rt > rt_limit ||
       cb->rt_size + cb->tex_size + rt + tex > limit ||
       cb->used + ndw > SIS_CMDBUF_FLUSH_DWORDS)
      sisSubmit(smesa);

   sis_cmdbuf_extra_size(cb, bos, texture, nr_bos, &rt, &tex);
   return rt <= rt_limit && rt + tex <= limit;
}

/**
 * Turn the pending vertices into a vertex packet, preceded by any
 * state changes.
 */
void
sisFlushVertices( sisContextPtr smesa )
{
   struct drm_sis_pkt_vertex *hdr;
   const GLuint hdw = sizeof(*hdr) / 4;
   GLuint ndw = smesa->vb_used / 4;

   if (!ndw)
      return;

   smesa->vb_used = 0;

   if (!smesa->draw_rb || !smesa->draw_rb->bo)
      return;

   if (!sisEmitHwState(smesa, 1 + hdw + ndw))
      return;

   hdr = (struct drm_sis_pkt_vertex *)
      sis_cmdbuf_packet(&smesa->cmdbuf, SIS_PKT_VERTEX, hdw + ndw);
   if (!hdr)
      return;

   hdr->prim = smesa->hw_primitive;
   if (smesa->is6326)
      hdr->flags = smesa->vtx_format | SIS_VTX_DIR;
   else
      hdr->flags = smesa->vtx_format |
		   (smesa->flat_shade ? SIS_VTX_FLAT : 0) |
		   (smesa->cull_ccw ? SIS_VTX_CULL_CCW : 0);
   memcpy(hdr + 1, smesa->vb, ndw * 4);
}

/**
 * Flush everything queued so far to the kernel.
 */
void
sisFlushCmdBuf( sisContextPtr smesa )
{
   FLUSH_BATCH(smesa);
   sisSubmit(smesa);
}

/**
 * Submit at the end of a frame and wait for the previous frame, so the
 * application can not queue up an unbounded number of frames.
 */
void
sisFlushFrame( sisContextPtr smesa )
{
   struct sis_bo **bo = &smesa->throttle_bo[smesa->frame & 1];
   struct sis_bo *prev = smesa->throttle_bo[(smesa->frame + 1) & 1];

   FLUSH_BATCH(smesa);

   if (smesa->cmdbuf.used) {
      if (!*bo)
         *bo = sis_bo_create(&smesa->sisScreen->bom, 4096,
                             SIS_GEM_DOMAIN_VRAM);
      if (*bo)
         sis_cmdbuf_add_bo(&smesa->cmdbuf, *bo, SIS_SUBMIT_BO_READ, false);
      sisSubmit(smesa);
      smesa->frame++;
   }

   if (prev)
      sis_bo_wait(prev, 0);
}

/**
 * Prepare a renderbuffer for CPU access.
 */
void
sisWaitRenderbuffer( sisContextPtr smesa, struct sis_renderbuffer *rb,
                     GLbitfield mode )
{
   if (!rb->bo)
      return;

   if (sis_cmdbuf_references(&smesa->cmdbuf, rb->bo) ||
       (smesa->vb_used && (rb == smesa->draw_rb || rb == smesa->depth_rb)))
      sisFlushCmdBuf(smesa);

   sis_bo_wait(rb->bo, (mode & GL_MAP_WRITE_BIT) ? 0 : SIS_GEM_WAIT_READ);
}

/* The 6326 2D engine works in the 16 bpp display mode with 12 bit pitches */
static GLboolean
sis_2d_ok( const sisContextPtr smesa, const struct sis_renderbuffer *rb )
{
   if (smesa->is6326)
      return rb->bo && rb->cpp == 2 && rb->pitch % 4 == 0 &&
	     rb->pitch <= 4095 && rb->base.Base.Width <= 2048 &&
	     rb->base.Base.Height <= 4096;
   return rb->bo && (rb->cpp == 2 || rb->cpp == 4) && rb->pitch % 4 == 0 &&
	  rb->pitch <= 0xfffc && rb->base.Base.Width <= 4096 &&
	  rb->base.Base.Height <= 2048;
}

/**
 * Screen to screen copy between two renderbuffers of the same format.
 * Coordinates are buffer relative.
 */
GLboolean
sisBlit( sisContextPtr smesa,
         struct sis_renderbuffer *src, GLint srcx, GLint srcy,
         struct sis_renderbuffer *dst, GLint dstx, GLint dsty,
         GLsizei width, GLsizei height )
{
   struct drm_sis_pkt_blit *blit;
   struct sis_bo *bos[2] = { src->bo, dst->bo };
   static const bool tex[2] = { false, false };

   if (!sis_2d_ok(smesa, src) || !sis_2d_ok(smesa, dst) || src->cpp != dst->cpp)
      return GL_FALSE;

   FLUSH_BATCH(smesa);

   if (!sisReserveBatch(smesa, bos, tex, 2, 1 + sizeof(*blit) / 4))
      return GL_FALSE;

   blit = (struct drm_sis_pkt_blit *)
      sis_cmdbuf_packet(&smesa->cmdbuf, SIS_PKT_BLIT, sizeof(*blit) / 4);
   if (!blit)
      return GL_FALSE;

   blit->src_bo = sis_cmdbuf_add_bo(&smesa->cmdbuf, src->bo,
                                    SIS_SUBMIT_BO_READ, false);
   blit->src_offset = 0;
   blit->src_pitch = src->pitch;
   blit->dst_bo = sis_cmdbuf_add_bo(&smesa->cmdbuf, dst->bo,
                                    SIS_SUBMIT_BO_WRITE, false);
   blit->dst_offset = 0;
   blit->dst_pitch = dst->pitch;
   blit->cpp = dst->cpp;
   blit->src_x = srcx;
   blit->src_y = srcy;
   blit->dst_x = dstx;
   blit->dst_y = dsty;
   blit->width = width;
   blit->height = height;
   blit->pad = 0;
   return GL_TRUE;
}

/* Unmasked clear by the 2D engine, 16 bit values are replicated */
static GLboolean
sisFillBuffer( sisContextPtr smesa, struct sis_renderbuffer *rb,
               GLint x, GLint y, GLint w, GLint h, GLuint value )
{
   struct drm_sis_pkt_fill *fill;
   static const bool tex = false;

   if (!sis_2d_ok(smesa, rb))
      return GL_FALSE;

   if (!sisReserveBatch(smesa, &rb->bo, &tex, 1, 1 + sizeof(*fill) / 4))
      return GL_FALSE;

   fill = (struct drm_sis_pkt_fill *)
      sis_cmdbuf_packet(&smesa->cmdbuf, SIS_PKT_FILL, sizeof(*fill) / 4);
   if (!fill)
      return GL_FALSE;

   if (rb->cpp == 2)
      value = (value & 0xffff) | (value << 16);

   fill->bo = sis_cmdbuf_add_bo(&smesa->cmdbuf, rb->bo,
                                SIS_SUBMIT_BO_WRITE, false);
   fill->offset = 0;
   fill->pitch = rb->pitch;
   fill->cpp = rb->cpp;
   fill->x = x;
   fill->y = y;
   fill->width = w;
   fill->height = h;
   fill->value = value;
   fill->pad = 0;
   return GL_TRUE;
}

/*
 * 6326 colour clears: no colour write masks, the A8 planes are filled as
 * 16 bit pixels, so only even aligned spans
 */
static GLboolean
sis6326ClearColor( sisContextPtr smesa, struct sis_renderbuffer *rb,
		   GLuint cmask, GLint x, GLint y, GLint w, GLint h,
		   const GLubyte *ub )
{
   struct sis_renderbuffer *arb = rb->alpha_rb;
   const GLboolean alpha = arb && (cmask & 0x8);
   struct drm_sis_pkt_fill *fill;
   static const bool tex = false;

   if ((cmask & 0x7) != 0x7 && (cmask & 0x7) != 0)
      return GL_FALSE;
   if (alpha && (!arb->bo || ((x | w) & 1) || arb->pitch > 4095 ||
		 h > 4096))
      return GL_FALSE;

   if ((cmask & 0x7) &&
       !sisFillBuffer(smesa, rb, x, y, w, h, SISPACKCOLOR565(ub[0], ub[1], ub[2])))
      return GL_FALSE;
   if (!alpha)
      return GL_TRUE;

   if (!sisReserveBatch(smesa, &arb->bo, &tex, 1, 1 + sizeof(*fill) / 4))
      return GL_FALSE;
   fill = (struct drm_sis_pkt_fill *)
      sis_cmdbuf_packet(&smesa->cmdbuf, SIS_PKT_FILL, sizeof(*fill) / 4);
   if (!fill)
      return GL_FALSE;
   fill->bo = sis_cmdbuf_add_bo(&smesa->cmdbuf, arb->bo, SIS_SUBMIT_BO_WRITE,
				false);
   fill->offset = 0;
   fill->pitch = arb->pitch;
   fill->cpp = 2;
   fill->x = x / 2;
   fill->y = y;
   fill->width = w / 2;
   fill->height = h;
   fill->value = ub[3] | (ub[3] << 8);
   fill->pad = 0;
   return GL_TRUE;
}

/**
 * Masked clears by drawing two triangles, the 2D engine has no write
 * masks.  The rectangle is the clip rectangle, so pixel coverage rules do
 * not matter.
 */
static GLboolean
sis3DClear( sisContextPtr smesa, GLboolean color, GLboolean depth,
            GLboolean stencil, GLint x, GLint y, GLint w, GLint h )
{
   struct gl_context *ctx = &smesa->glCtx;
   struct sis_renderbuffer *rb = smesa->draw_rb;
   struct sis_renderbuffer *drb = smesa->depth_rb;
   struct drm_sis_pkt_context *c;
   struct drm_sis_pkt_clip *clip;
   struct drm_sis_pkt_vertex *hdr;
   struct sis_bo *bos[2];
   static const bool tex[2] = { false, false };
   const GLuint ndw = 6 * 4;
   GLfloat x1 = x, y1 = y, x2 = x + w, y2 = y + h, z = 0.0f;
   GLuint *v, argb, zmask = 0, i;
   GLubyte cc[4];

   if (!rb || !rb->bo || ((depth || stencil) && (!drb || !drb->bo)))
      return GL_FALSE;

   bos[0] = rb->bo;
   bos[1] = drb ? drb->bo : NULL;
   if (!sisReserveBatch(smesa, bos, tex, 2,
			3 + (sizeof(*c) + sizeof(*clip) + sizeof(*hdr)) / 4 +
			ndw))
      return GL_FALSE;

   c = (struct drm_sis_pkt_context *)
      sis_cmdbuf_packet(&smesa->cmdbuf, SIS_PKT_CONTEXT, sizeof(*c) / 4);
   if (!c)
      return GL_FALSE;
   sisSetupContextPacket(smesa, c);

   /* Only the cleared buffers are written, without tests and blending */
   c->tenable = 0;
   c->tenable2 = MASK_ColorMaskWriteEnable;
   c->dstset = LOP_COPY;
   c->dstmask = color ? smesa->hw.hwDstMask : 0;
   c->blend = SiS_S_ONE | SiS_D_ZERO;

   if (depth || stencil) {
      c->tenable |= MASK_ZWriteEnable;
      c->tenable2 |= MASK_ZMaskWriteEnable;
      c->zset = SiS_Z_COMP_ALWAYS;
   }
   if (depth) {
      zmask = (drb->cpp == 2 || smesa->zFormat != SIS_DEPTH_S8Z24) ?
	      0xffffffff : 0x00ffffff;
      z = ctx->Depth.Clear;
   }
   if (stencil) {
      c->tenable |= MASK_StencilBufferEnable | MASK_StencilTestEnable |
		    MASK_StencilWriteEnable;
      c->stencilset = STENCIL_FORMAT_8 | SiS_STENCIL_ALWAYS |
		      ((ctx->Stencil.Clear & 0xff) << 8) | 0xff;
      c->stencilset2 = SiS_SFAIL_REPLACE | SiS_SPASS_ZFAIL_REPLACE |
		       SiS_SPASS_ZPASS_REPLACE |
		       ((ctx->Stencil.WriteMask[0] & 0xff) << 24);
      zmask |= (ctx->Stencil.WriteMask[0] & 0xff) << 24;
   }
   c->zmask = zmask;

   clip = (struct drm_sis_pkt_clip *)
      sis_cmdbuf_packet(&smesa->cmdbuf, SIS_PKT_CLIP, sizeof(*clip) / 4);
   if (!clip)
      return GL_FALSE;
   clip->x1 = x;
   clip->y1 = y;
   clip->x2 = x + w;
   clip->y2 = y + h;

   hdr = (struct drm_sis_pkt_vertex *)
      sis_cmdbuf_packet(&smesa->cmdbuf, SIS_PKT_VERTEX,
			sizeof(*hdr) / 4 + ndw);
   if (!hdr)
      return GL_FALSE;
   hdr->prim = SIS_PRIM_TRIANGLES;
   hdr->flags = SIS_VTX_FLAT;

   for (i = 0; i < 4; i++)
      UNCLAMPED_FLOAT_TO_UBYTE(cc[i], ctx->Color.ClearColor.f[i]);
   argb = SISPACKCOLOR8888(cc[0], cc[1], cc[2], cc[3]);

   /* x, y, z, color for (x2,y1) (x1,y1) (x1,y2) and (x2,y1) (x1,y2) (x2,y2) */
   v = (GLuint *)(hdr + 1);
#define CLEAR_VERT(vx, vy) do {					\
      fi_type fx, fy, fz;					\
      fx.f = (vx); fy.f = (vy); fz.f = z;			\
      *v++ = fx.u; *v++ = fy.u; *v++ = fz.u; *v++ = argb;	\
   } while (0)
   CLEAR_VERT(x2, y1);
   CLEAR_VERT(x1, y1);
   CLEAR_VERT(x1, y2);
   CLEAR_VERT(x2, y1);
   CLEAR_VERT(x1, y2);
   CLEAR_VERT(x2, y2);
#undef CLEAR_VERT

   /* Restore the 3D state before the next primitive */
   smesa->dirty |= SIS_UPLOAD_ALL;
   return GL_TRUE;
}

static void
sisClear( struct gl_context *ctx, GLbitfield mask )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct sis_renderbuffer *drb = smesa->depth_rb;
   GLboolean color_masked, front = GL_FALSE;
   GLint cx, cy, cw, ch;
   GLuint cmask;

   sisPrepareRender( smesa );
   if (smesa->NewGLState)
      sisValidateState( ctx );
   FLUSH_BATCH( smesa );

   if (!_mesa_is_winsys_fbo(fb) || (smesa->Fallback & SIS_FALLBACK_DISABLE) ||
       !smesa->draw_rb) {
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

   if (ctx->Visual.depthBits == 0 || !ctx->Depth.Mask)
      mask &= ~BUFFER_BIT_DEPTH;
   if (ctx->Visual.stencilBits == 0)
      mask &= ~BUFFER_BIT_STENCIL;

   cmask = GET_COLORMASK(ctx->Color.ColorMask, 0);
   if (!ctx->Visual.alphaBits)
      cmask |= 0x8;
   color_masked = cmask != 0xf;

   /* The one hardware render target, other color buffers use swrast */
   if (fb->_NumColorDrawBuffers == 1 && fb->_ColorDrawBuffers[0] &&
       sis_renderbuffer(fb->_ColorDrawBuffers[0]) == smesa->draw_rb) {
      gl_buffer_index idx = fb->_ColorDrawBufferIndexes[0];
      struct sis_renderbuffer *rb = smesa->draw_rb;

      if (idx != BUFFER_NONE && (mask & BITFIELD_BIT(idx))) {
	 GLboolean done;

	 if (cmask == 0x8 && ctx->Visual.alphaBits == 0) {
	    done = GL_TRUE;
	 } else if (smesa->is6326) {
	    const GLfloat *c = ctx->Color.ClearColor.f;
	    GLubyte ub[4];
	    int j;

	    for (j = 0; j < 4; j++)
	       UNCLAMPED_FLOAT_TO_UBYTE(ub[j], c[j]);
	    done = sis6326ClearColor(smesa, rb, cmask, cx, cy, cw, ch, ub);
	 } else if (color_masked) {
	    done = sis3DClear(smesa, GL_TRUE, GL_FALSE, GL_FALSE,
			      cx, cy, cw, ch);
	 } else {
	    const GLfloat *c = ctx->Color.ClearColor.f;
	    GLubyte ub[4];
	    int j;

	    for (j = 0; j < 4; j++)
	       UNCLAMPED_FLOAT_TO_UBYTE(ub[j], c[j]);
	    done = sisFillBuffer(smesa, rb, cx, cy, cw, ch,
				 rb->cpp == 2 ?
				 SISPACKCOLOR565(ub[0], ub[1], ub[2]) :
				 SISPACKCOLOR8888(ub[0], ub[1], ub[2], ub[3]));
	 }
	 if (done) {
	    mask &= ~BITFIELD_BIT(idx);
	    front = idx == BUFFER_FRONT_LEFT;
	 }
      }
   }

   if ((mask & (BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL)) && drb && drb->bo) {
      const GLboolean depth = (mask & BUFFER_BIT_DEPTH) != 0;
      const GLboolean stencil = (mask & BUFFER_BIT_STENCIL) != 0;
      const GLboolean s8z24 = smesa->zFormat == SIS_DEPTH_S8Z24;
      GLboolean done;

      /* Partial updates of the interleaved stencil need write masks */
      if (s8z24 && (depth != stencil ||
		    (stencil && (ctx->Stencil.WriteMask[0] & 0xff) != 0xff))) {
	 done = sis3DClear(smesa, GL_FALSE, depth, stencil, cx, cy, cw, ch);
      } else {
	 GLuint value;

	 switch (smesa->zFormat) {
	 case SIS_DEPTH_Z16:
	    CLAMPED_FLOAT_TO_USHORT(value, ctx->Depth.Clear);
	    break;
	 case SIS_DEPTH_S8Z24:
	    value = (FLOAT_TO_UINT(ctx->Depth.Clear) >> 8) |
		    ((ctx->Stencil.Clear & 0xff) << 24);
	    break;
	 default:
	    value = FLOAT_TO_UINT(ctx->Depth.Clear);
	    break;
	 }
	 done = sisFillBuffer(smesa, drb, cx, cy, cw, ch, value);
      }
      if (done)
	 mask &= ~(BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL);
   }

   if (front)
      smesa->front_buffer_dirty = GL_TRUE;

   if (mask)
      _swrast_Clear( ctx, mask );
}

static void
sisFinish( struct gl_context *ctx )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);

   ctx->Driver.Flush(ctx, 0);

   if (smesa->sync_bo)
      sis_bo_wait(smesa->sync_bo, 0);
}

static void
sisFlush( struct gl_context *ctx, unsigned gallium_flush_flags )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   __DRIcontext *driContext = smesa->driContext;

   sisFlushCmdBuf( smesa );

   /* Teardown binds the context without a drawable */
   if (smesa->front_buffer_dirty && ctx->DrawBuffer &&
       _mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      __DRIscreen *const screen = smesa->sisScreen->driScreen;

      if (screen->dri2.loader && screen->dri2.loader->base.version >= 2 &&
          screen->dri2.loader->flushFrontBuffer &&
          driContext->driDrawablePriv &&
          driContext->driDrawablePriv->loaderPrivate) {
         /* The loader flushes this context again while copying, rendering
          * to the front buffer sets the flag again
          */
         smesa->front_buffer_dirty = GL_FALSE;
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
sisTryCopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
		  GLsizei width, GLsizei height,
		  GLint dstx, GLint dsty, GLenum type )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct gl_framebuffer *read_fb = ctx->ReadBuffer;
   struct sis_renderbuffer *src, *dst;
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

   dst = sis_renderbuffer(fb->_ColorDrawBuffers[0]);
   src = sis_renderbuffer(read_fb->_ColorReadBuffer);
   if (!src->bo || !dst->bo)
      return GL_FALSE;

   sisPrepareRender( smesa );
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
   if (!sisBlit( smesa, src, srcx, read_fb->Height - srcy - height,
		 dst, dstx, fb->Height - dsty - height, width, height ))
      return GL_FALSE;

   if (_mesa_is_front_buffer_drawing(fb))
      smesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

static void
sisCopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
	       GLsizei width, GLsizei height,
	       GLint dstx, GLint dsty, GLenum type )
{
   if (!sisTryCopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type ))
      _swrast_CopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type );
}

void sisInitIoctlFuncs( struct dd_function_table *functions )
{
   functions->Clear = sisClear;
   functions->Flush = sisFlush;
   functions->Finish = sisFinish;
   functions->CopyPixels = sisCopyPixels;
}
