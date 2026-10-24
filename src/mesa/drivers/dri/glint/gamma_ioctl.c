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
 * \file gamma_ioctl.c
 * Command submission, clears and blits.
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "main/mtypes.h"
#include "main/macros.h"
#include "main/dd.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/image.h"
#include "main/state.h"
#include "main/stencil.h"
#include "swrast/swrast.h"

#include "gamma_context.h"
#include "gamma_ioctl.h"
#include "gamma_tris.h"

void gammaSubmit( gammaContextPtr gmesa )
{
   if (gmesa->cmdbuf.used == 0)
      return;

   gmesa->hw_primitive = 0;

   /* Every submission references the sync buffer, see gammaFinish */
   if (gmesa->sync_bo)
      gamma_cmdbuf_add_bo( &gmesa->cmdbuf, gmesa->sync_bo,
			   GLINT_SUBMIT_BO_READ );

   if (GAMMA_DEBUG & DEBUG_VERBOSE_IOCTL)
      fprintf(stderr, "%s: %u dwords, %u bos\n", __func__,
	      gmesa->cmdbuf.used, gmesa->cmdbuf.nr_bos);

   gamma_cmdbuf_submit( &gmesa->cmdbuf, gmesa->gammaScreen->driScreen->fd );

   /* The kernel resets the engine for every submission */
   gmesa->dirty |= GAMMA_UPLOAD_ALL;
}

void gammaFlushCmdBuf( gammaContextPtr gmesa )
{
   FLUSH_BATCH( gmesa );
   gammaSubmit( gmesa );
}

/**
 * Submit at the end of a frame and wait for the previous frame, so the
 * application can not queue up an unbounded number of frames.
 */
void gammaFlushFrame( gammaContextPtr gmesa )
{
   struct gamma_bo **bo = &gmesa->throttle_bo[gmesa->frame & 1];
   struct gamma_bo *prev = gmesa->throttle_bo[(gmesa->frame + 1) & 1];

   FLUSH_BATCH( gmesa );

   if (gmesa->cmdbuf.used) {
      if (!*bo)
	 *bo = gamma_bo_create( &gmesa->gammaScreen->bom, 4096,
				GLINT_GEM_DOMAIN_FB );
      if (*bo)
	 gamma_cmdbuf_add_bo( &gmesa->cmdbuf, *bo, GLINT_SUBMIT_BO_READ );
      gammaSubmit( gmesa );
      gmesa->frame++;
   }

   if (prev)
      gamma_bo_wait( prev, 0 );
}

void gammaFinishRendering( gammaContextPtr gmesa )
{
   gammaFlushCmdBuf( gmesa );
   if (gmesa->sync_bo)
      gamma_bo_wait( gmesa->sync_bo, 0 );
}

/**
 * Prepare a renderbuffer for CPU access.
 */
void gammaWaitRenderbuffer( gammaContextPtr gmesa,
			    struct gamma_renderbuffer *rb, GLbitfield mode )
{
   if (!rb->bo)
      return;

   if (gamma_cmdbuf_references( &gmesa->cmdbuf, rb->bo ) ||
       (gmesa->hw_primitive &&
	(rb == gmesa->draw_rb || rb == gmesa->depth_rb)))
      gammaFlushCmdBuf( gmesa );

   gamma_bo_wait( rb->bo, (mode & GL_MAP_WRITE_BIT) ? 0
						     : GLINT_GEM_WAIT_READ );
}

/**
 * Screen to screen copy between two renderbuffers of the same format and
 * engine pitch.  Coordinates are buffer relative, top to bottom.
 */
GLboolean gammaBlit( gammaContextPtr gmesa,
		     struct gamma_renderbuffer *src, GLint srcx, GLint srcy,
		     struct gamma_renderbuffer *dst, GLint dstx, GLint dsty,
		     GLsizei width, GLsizei height )
{
   struct drm_glint_pkt_blit *blit;

   if (!src->bo || !dst->bo || src->cpp != dst->cpp ||
       src->hw_pitch != dst->hw_pitch || !gammaPitchSupported( dst->hw_pitch ))
      return GL_FALSE;

   /* With interleaved rasterizers rows stay on their rasterizer */
   if (gmesa->gammaScreen->rasterizers == 2 && ((srcy ^ dsty) & 1))
      return GL_FALSE;

   FLUSH_BATCH( gmesa );

   if (gmesa->cmdbuf.used + 1 + sizeof(*blit) / 4 > GAMMA_CMDBUF_FLUSH_DWORDS)
      gammaSubmit( gmesa );

   blit = (struct drm_glint_pkt_blit *)
      gamma_cmdbuf_packet( &gmesa->cmdbuf, GLINT_PKT_BLIT, sizeof(*blit) / 4 );
   if (!blit)
      return GL_FALSE;

   blit->src_bo = gamma_cmdbuf_add_bo( &gmesa->cmdbuf, src->bo,
				       GLINT_SUBMIT_BO_READ );
   blit->src_offset = 0;
   blit->dst_bo = gamma_cmdbuf_add_bo( &gmesa->cmdbuf, dst->bo,
				       GLINT_SUBMIT_BO_WRITE );
   blit->dst_offset = 0;
   blit->pitch = dst->hw_pitch;
   blit->cpp = dst->cpp;
   blit->src_x = srcx;
   blit->src_y = srcy;
   blit->dst_x = dstx;
   blit->dst_y = dsty;
   blit->width = width;
   blit->height = height;

   /* The engine state is reset after a blit */
   gmesa->dirty |= GAMMA_UPLOAD_ALL;
   return GL_TRUE;
}

/* A screen aligned rectangle with the current rasterizer setup */
static uint32_t *gamma_rect( uint32_t *p, GLint x, GLint y, GLint w, GLint h,
			     uint32_t render )
{
   OUT(p, dY, 1 << 16);
   OUT(p, dXDom, 0);
   OUT(p, dXSub, 0);
   OUT(p, StartXSub, (x + w) << 16);
   OUT(p, GLINTCount, h);
   OUT(p, StartXDom, x << 16);
   OUT(p, StartY, y << 16);
   OUT(p, Render, render);
   return p;
}

static void gammaClearColor( gammaContextPtr gmesa, GLint x, GLint y,
			     GLint w, GLint h, GLuint color, GLuint mask )
{
   uint32_t *p;

   if (!gammaEmitState( gmesa, 2 * 16 ))
      return;

   p = gamma_cmdbuf_regs_begin( &gmesa->cmdbuf, 2 * 16 );
   if (!p)
      return;
   OUT(p, FBBlockColor, color);
   OUT(p, FBHardwareWriteMask, mask);
   OUT(p, ColorDDAMode, ColorDDADisable);
   OUT(p, FBReadMode, 0);
   OUT(p, FBWriteMode, FBWriteModeEnable);
   OUT(p, LBWriteMode, LBWriteModeDisable);
   OUT(p, DepthMode, DepthModeDisable);
   OUT(p, AlphaBlendMode, AlphaBlendModeDisable);
   p = gamma_rect( p, x, y, w, h, PrimitiveTrapezoid | FastFillEnable );
   gamma_cmdbuf_regs_end( &gmesa->cmdbuf, p );

   gmesa->dirty |= GAMMA_UPLOAD_MODES;
}

static void gammaClearDepth( gammaContextPtr gmesa, GLint x, GLint y,
			     GLint w, GLint h, GLuint depth )
{
   uint32_t *p;

   if (!gammaEmitState( gmesa, 2 * 16 ))
      return;

   p = gamma_cmdbuf_regs_begin( &gmesa->cmdbuf, 2 * 16 );
   if (!p)
      return;
   OUT(p, FBWriteMode, FBWriteModeDisable);
   OUT(p, LBReadMode, 0);
   OUT(p, LBWriteMode, LBWriteModeEnable);
   OUT(p, GLINTWindow, WindowDisable);
   OUT(p, DeltaMode, DM_DepthEnable);
   OUT(p, DepthMode, (DepthModeEnable | DM_Always |
		      DM_SourceDepthRegister | DM_WriteMask));
   OUT(p, GLINTDepth, depth);
   p = gamma_rect( p, x, y, w, h, PrimitiveTrapezoid );
   gamma_cmdbuf_regs_end( &gmesa->cmdbuf, p );

   gmesa->dirty |= GAMMA_UPLOAD_MODES;
}

static void gammaClear( struct gl_context *ctx, GLbitfield mask )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   GLint cx, cy, cw, ch;

   gammaPrepareRender( gmesa );
   FLUSH_BATCH( gmesa );

   if (gmesa->NewGLState)
      gammaValidateState( ctx );

   if (!_mesa_is_winsys_fbo(fb) || !gmesa->draw_rb || !gmesa->draw_rb->bo ||
       (gmesa->Fallback & (GAMMA_FALLBACK_DISABLE | GAMMA_FALLBACK_TARGET))) {
      _swrast_Clear( ctx, mask );
      return;
   }

   cx = fb->_Xmin;
   cy = fb->_Ymin;
   cw = fb->_Xmax - cx;
   ch = fb->_Ymax - cy;
   if (cw <= 0 || ch <= 0)
      return;

   /* Window system buffers are stored top to bottom */
   cy = fb->Height - cy - ch;

   if (fb->_NumColorDrawBuffers == 1 && fb->_ColorDrawBuffers[0] &&
       gamma_renderbuffer(fb->_ColorDrawBuffers[0]) == gmesa->draw_rb) {
      const gl_buffer_index idx = fb->_ColorDrawBufferIndexes[0];

      if (idx != BUFFER_NONE && (mask & BITFIELD_BIT(idx))) {
	 const GLfloat *c = ctx->Color.ClearColor.f;
	 GLubyte ub[4], m[4];
	 int j;

	 for (j = 0; j < 4; j++) {
	    UNCLAMPED_FLOAT_TO_UBYTE(ub[j], c[j]);
	    m[j] = GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, j) ? 0xff : 0;
	 }

	 gammaClearColor( gmesa, cx, cy, cw, ch,
			  gammaPackColor( ub[0], ub[1], ub[2], ub[3] ),
			  gammaPackColor( m[0], m[1], m[2], m[3] ) );
	 mask &= ~BITFIELD_BIT(idx);
	 if (idx == BUFFER_FRONT_LEFT)
	    gmesa->front_buffer_dirty = GL_TRUE;
      }
   }

   if ((mask & BUFFER_BIT_DEPTH) && gmesa->depth_rb && gmesa->depth_rb->bo) {
      if (ctx->Depth.Mask) {
	 const GLuint maxval = gmesa->DepthSize == 16 ? 0xffff : 0xffffff;

	 gammaClearDepth( gmesa, cx, cy, cw, ch,
			  (GLuint) (ctx->Depth.Clear * maxval) );
      }
      mask &= ~BUFFER_BIT_DEPTH;
   }

   if (mask)
      _swrast_Clear( ctx, mask );
}

static void gammaFinish( struct gl_context *ctx )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);

   ctx->Driver.Flush( ctx, 0 );

   if (gmesa->sync_bo)
      gamma_bo_wait( gmesa->sync_bo, 0 );
}

static void gammaFlush( struct gl_context *ctx, unsigned gallium_flush_flags )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);
   __DRIcontext *driContext = gmesa->driContext;

   gammaFlushCmdBuf( gmesa );

   /* Teardown binds the context without a drawable */
   if (gmesa->front_buffer_dirty && ctx->DrawBuffer &&
       _mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      __DRIscreen *const screen = gmesa->gammaScreen->driScreen;

      if (screen->dri2.loader && screen->dri2.loader->base.version >= 2 &&
	  screen->dri2.loader->flushFrontBuffer &&
	  driContext->driDrawablePriv &&
	  driContext->driDrawablePriv->loaderPrivate) {
	 /* The loader flushes this context again while copying */
	 gmesa->front_buffer_dirty = GL_FALSE;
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
gammaTryCopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
		    GLsizei width, GLsizei height,
		    GLint dstx, GLint dsty, GLenum type )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct gl_framebuffer *read_fb = ctx->ReadBuffer;
   struct gamma_renderbuffer *src, *dst;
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

   dst = gamma_renderbuffer(fb->_ColorDrawBuffers[0]);
   src = gamma_renderbuffer(read_fb->_ColorReadBuffer);
   if (!src->bo || !dst->bo)
      return GL_FALSE;

   gammaPrepareRender( gmesa );
   _mesa_update_state( ctx );

   orig_dstx = dstx;
   orig_dsty = dsty;
   if (!_mesa_clip_to_region(fb->_Xmin, fb->_Ymin, fb->_Xmax, fb->_Ymax,
			     &dstx, &dsty, &width, &height))
      return GL_TRUE;
   srcx += dstx - orig_dstx;
   srcy += dsty - orig_dsty;

   orig_srcx = srcx;
   orig_srcy = srcy;
   if (!_mesa_clip_to_region(0, 0, read_fb->Width, read_fb->Height,
			     &srcx, &srcy, &width, &height))
      return GL_TRUE;
   dstx += srcx - orig_srcx;
   dsty += srcy - orig_srcy;

   if (!gammaBlit( gmesa, src, srcx, read_fb->Height - srcy - height,
		   dst, dstx, fb->Height - dsty - height, width, height ))
      return GL_FALSE;

   if (_mesa_is_front_buffer_drawing(fb))
      gmesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

static void
gammaCopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
		 GLsizei width, GLsizei height,
		 GLint dstx, GLint dsty, GLenum type )
{
   if (!gammaTryCopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type ))
      _swrast_CopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type );
}

void gammaInitIoctlFuncs( struct dd_function_table *functions )
{
   functions->Clear = gammaClear;
   functions->Flush = gammaFlush;
   functions->Finish = gammaFinish;
   functions->CopyPixels = gammaCopyPixels;
}
