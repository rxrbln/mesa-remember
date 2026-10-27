/* -*- mode: c; c-basic-offset: 3 -*-
 *
 * Copyright 2000 VA Linux Systems Inc., Fremont, California.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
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
 * VA LINUX SYSTEMS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF
 * OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/*
 * New fixes:
 *	Daniel Borca <dborca@users.sourceforge.net>, 19 Jul 2004
 *
 * Original rewrite:
 *	Gareth Hughes <gareth@valinux.com>, 29 Sep - 1 Oct 2000
 *
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *	Brian Paul <brianp@valinux.com>
 *
 */

#include <errno.h>
#include <fcntl.h>
#include <sys/uio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/state.h"
#include "main/stencil.h"
#include "swrast/swrast.h"

#include "tdfx_context.h"
#include "tdfx_regs.h"
#include "tdfx_render.h"
#include "tdfx_state.h"
#include "tdfx_texman.h"


/* ================================================================
 * Command submission
 */

/*
 * Appends the stream (dword count, dwords) to TDFX_DUMP_FILE in one write,
 * other processes may append theirs in submission order
 */
static void
tdfx_dump_stream( const struct tdfx_cmdbuf *cb )
{
   static int fd = -1;
   struct iovec iov[2] = {
      { (void *) &cb->used, sizeof(uint32_t) },
      { cb->buf, cb->used * sizeof(uint32_t) },
   };

   if (fd < 0) {
      const char *name = getenv("TDFX_DUMP_FILE");

      fd = open(name ? name : "tdfx-dump.bin",
                O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
      if (fd < 0)
         return;
   }
   if (writev(fd, iov, 2) < 0)
      fprintf(stderr, "tdfx: stream dump failed\n");
}

void
tdfxFlushCmdBuf( tdfxContextPtr fxMesa )
{
   if (fxMesa->cmdbuf.used == 0)
      return;

   /* Every submission references the sync buffer, see tdfxFinish */
   if (fxMesa->sync_bo)
      tdfx_cmdbuf_add_bo(&fxMesa->cmdbuf, fxMesa->sync_bo,
                         TDFX_SUBMIT_BO_READ);

   if (TDFX_DEBUG & DEBUG_VERBOSE_IOCTL)
      fprintf(stderr, "%s: %u dwords, %u relocs, %u bos\n", __func__,
              fxMesa->cmdbuf.used, fxMesa->cmdbuf.nr_relocs,
              fxMesa->cmdbuf.nr_bos);

   if (TDFX_DEBUG & DEBUG_DUMP)
      tdfx_dump_stream(&fxMesa->cmdbuf);

   tdfx_cmdbuf_submit(&fxMesa->cmdbuf, fxMesa->fxScreen->driScrnPriv->fd);

   /* The kernel does not preserve hardware state across submissions. */
   tdfx_hw_lost_context(fxMesa);

   if (TDFX_DEBUG & DEBUG_ALWAYS_SYNC)
      tdfx_bo_wait(fxMesa->sync_bo, 0);
}

/**
 * Submit at the end of a frame and wait for the previous frame, so the
 * application can not queue up an unbounded number of frames.
 */
void
tdfxFlushFrame( tdfxContextPtr fxMesa )
{
   struct tdfx_bo **bo = &fxMesa->throttle_bo[fxMesa->frame & 1];
   struct tdfx_bo *prev = fxMesa->throttle_bo[(fxMesa->frame + 1) & 1];

   if (fxMesa->cmdbuf.used) {
      if (!*bo)
         *bo = tdfx_bo_create(&fxMesa->fxScreen->bom, 4096,
                              fxMesa->fxScreen->buf_domain);
      if (*bo)
         tdfx_cmdbuf_add_bo(&fxMesa->cmdbuf, *bo, TDFX_SUBMIT_BO_READ);
      tdfxFlushCmdBuf(fxMesa);
      fxMesa->frame++;
      fxMesa->stats.swapBuffer++;
   }

   if (prev)
      tdfx_bo_wait(prev, 0);
}

/**
 * Prepare a renderbuffer for CPU access.
 */
void
tdfxWaitRenderbuffer( tdfxContextPtr fxMesa, struct tdfx_renderbuffer *rb,
                      GLbitfield mode )
{
   if (!rb->bo)
      return;

   if (tdfx_cmdbuf_references(&fxMesa->cmdbuf, rb->bo) ||
       ((rb == fxMesa->draw_rb || rb == fxMesa->depth_rb ||
         rb == fxMesa->alpha_rb) &&
        fxMesa->cmdbuf.used))
      tdfxFlushCmdBuf(fxMesa);

   tdfx_bo_wait(rb->bo, (mode & GL_MAP_WRITE_BIT) ? 0 : TDFX_GEM_WAIT_READ);
}


/* ================================================================
 * Buffer clears
 */

/*
 * Voodoo2: one fastfill per color buffer, the first one also fills the
 * fixed aux buffer with depth.
 */
static void tdfxClearCVG( struct gl_context *ctx, GLbitfield mask,
			  GLbitfield softwareMask )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   const GLuint rgb = SST_RM_RED_WMASK | SST_RM_GREEN_WMASK |
		      SST_RM_BLUE_WMASK;
   GLuint cmask = 0, color, depth = 0, zmask = 0;
   GLubyte c[4];
   GLuint i;

   /* stencil is in software */
   softwareMask |= mask & BUFFER_BIT_STENCIL;
   mask &= ~BUFFER_BIT_STENCIL;
   if (!ctx->Depth.Mask)
      mask &= ~BUFFER_BIT_DEPTH;
   if ((mask & BUFFER_BIT_DEPTH) &&
       (!fxMesa->depth_rb || fxMesa->depth_rb->cvg_buffer != TDFX_CVG_AUX)) {
      softwareMask |= BUFFER_BIT_DEPTH;
      mask &= ~BUFFER_BIT_DEPTH;
   }
   if (mask & BUFFER_BIT_DEPTH) {
      depth = (GLuint) (fb->_DepthMaxF * ctx->Depth.Clear) & 0xffff;
      zmask = SST_ZAWRMASK;
   }
   /* the alpha planes in the aux buffer take the zaColor alpha */
   if (fxMesa->alpha_rb && GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 3) &&
       (mask & (BUFFER_BIT_FRONT_LEFT | BUFFER_BIT_BACK_LEFT))) {
      GLubyte a;

      CLAMPED_FLOAT_TO_UBYTE(a, ctx->Color.ClearColor.f[3]);
      depth = (GLuint) a << 24;
      zmask = SST_ZAWRMASK | SST_ENALPHABUFFER;
   }

   CLAMPED_FLOAT_TO_UBYTE(c[0], ctx->Color.ClearColor.f[0]);
   CLAMPED_FLOAT_TO_UBYTE(c[1], ctx->Color.ClearColor.f[1]);
   CLAMPED_FLOAT_TO_UBYTE(c[2], ctx->Color.ClearColor.f[2]);
   for (i = 0; i < 3; i++)
      if (GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, i))
	 cmask |= SST_RM_RED_WMASK << i;
   color = TDFX_PACK_ARGB(c[0], c[1], c[2], 0);

   for (i = 0; i < fb->_NumColorDrawBuffers; i++) {
      gl_buffer_index idx = fb->_ColorDrawBufferIndexes[i];
      struct gl_renderbuffer *rb = fb->_ColorDrawBuffers[i];
      struct tdfx_renderbuffer *trb;

      if (idx == BUFFER_NONE || !rb || !(mask & BITFIELD_BIT(idx)))
	 continue;
      trb = tdfx_renderbuffer(rb);
      /* the color mask is all or nothing in 16 bpp */
      if (trb->cvg_buffer < 0 || trb->cvg_buffer > TDFX_CVG_BACK ||
	  ((cmask & rgb) != rgb && cmask))
	 continue;
      if (cmask || zmask)
	 tdfx_hw_fill_cvg(fxMesa, trb->cvg_buffer, color, depth,
			  (cmask ? SST_RGBWRMASK : 0) | zmask);
      zmask = 0;
      mask &= ~(BITFIELD_BIT(idx) | BUFFER_BIT_DEPTH);
      if (idx == BUFFER_FRONT_LEFT)
	 fxMesa->front_buffer_dirty = GL_TRUE;
   }

   /* depth alone fills the back buffer clip rectangle without color */
   if (zmask) {
      tdfx_hw_fill_cvg(fxMesa, TDFX_CVG_BACK, 0, depth, zmask);
      mask &= ~BUFFER_BIT_DEPTH;
   }

   softwareMask |= mask;
   if (softwareMask)
      _swrast_Clear(ctx, softwareMask);
}

static void tdfxClear( struct gl_context *ctx, GLbitfield mask )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct tdfx_renderbuffer *drb = fxMesa->depth_rb;
   GLbitfield softwareMask = mask & BUFFER_BIT_ACCUM;
   GLuint cmask = 0, color = 0;
   GLboolean alpha = GL_FALSE;
   GLubyte c[4];
   GLuint i;

   if ( TDFX_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "tdfxClear(0x%x)\n", mask);
   }

   tdfxPrepareRender( fxMesa );

   if (!_mesa_is_winsys_fbo(fb) || (fxMesa->Fallback & TDFX_FALLBACK_DISABLE)) {
      _swrast_Clear( ctx, mask );
      return;
   }

   /* the fill covers the clip rectangle of the current state */
   tdfxDDUpdateHwState(ctx);
   mask &= ~BUFFER_BIT_ACCUM;

   if (TDFX_IS_CVG(fxMesa)) {
      tdfxClearCVG(ctx, mask, softwareMask);
      return;
   }

   /* only whole stencil bytes are filled */
   if ((mask & BUFFER_BIT_STENCIL) &&
       (!fxMesa->haveHwStencil || (ctx->Stencil.WriteMask[0] & 0xff) != 0xff)) {
      mask &= ~BUFFER_BIT_STENCIL;
      softwareMask |= BUFFER_BIT_STENCIL;
   }
   if (!ctx->Depth.Mask)
      mask &= ~BUFFER_BIT_DEPTH;
   if (!drb || !drb->bo) {
      softwareMask |= mask & (BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL);
      mask &= ~(BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL);
   }

   CLAMPED_FLOAT_TO_UBYTE(c[0], ctx->Color.ClearColor.f[0]);
   CLAMPED_FLOAT_TO_UBYTE(c[1], ctx->Color.ClearColor.f[1]);
   CLAMPED_FLOAT_TO_UBYTE(c[2], ctx->Color.ClearColor.f[2]);
   CLAMPED_FLOAT_TO_UBYTE(c[3], ctx->Color.ClearColor.f[3]);
   for (i = 0; i < 4; i++)
      if (GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, i))
	 cmask |= SST_RM_RED_WMASK << i;

   for (i = 0; i < fb->_NumColorDrawBuffers; i++) {
      gl_buffer_index idx = fb->_ColorDrawBufferIndexes[i];
      struct gl_renderbuffer *rb = fb->_ColorDrawBuffers[i];
      struct tdfx_renderbuffer *trb;

      if (idx == BUFFER_NONE || !rb || !(mask & BITFIELD_BIT(idx)))
         continue;
      trb = tdfx_renderbuffer(rb);
      if (!trb->bo || (trb->cpp != 2 && trb->cpp != 4))
         continue;

      if (trb->cpp == 2) {
	 /* color1 is truncated to 565, the color mask is all or nothing */
	 const GLuint rgb = SST_RM_RED_WMASK | SST_RM_GREEN_WMASK |
			    SST_RM_BLUE_WMASK;

	 if ((cmask & rgb) != rgb && (cmask & rgb))
	    continue;
	 /* the bound alpha planes are filled once for all buffers */
	 if (trb->alpha_rb && (cmask & SST_RM_ALPHA_WMASK)) {
	    if (trb->alpha_rb != fxMesa->alpha_rb)
	       continue;
	    alpha = GL_TRUE;
	 }
	 color = TDFX_PACK_ARGB(c[0], c[1], c[2], 0);
	 if (cmask & rgb)
	    tdfx_hw_fill(fxMesa, trb->bo, trb->pitch, 2, color,
			 SST_RM_RGBA_WMASK);
      } else {
	 color = TDFX_PACK_ARGB(c[0], c[1], c[2], c[3]);
	 if (cmask)
	    tdfx_hw_fill(fxMesa, trb->bo, trb->pitch, 4, color, cmask);
      }
      mask &= ~BITFIELD_BIT(idx);
      if (idx == BUFFER_FRONT_LEFT)
         fxMesa->front_buffer_dirty = GL_TRUE;
   }

   if (alpha)
      tdfx_hw_fill_alpha(fxMesa, fxMesa->width, fxMesa->height, c[3]);

   /* the aux buffer holds 16 bit depth or 24 bit depth and 8 bit stencil */
   if (mask & (BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL)) {
      const GLuint depth = (GLuint) (fb->_DepthMaxF * ctx->Depth.Clear);

      if (drb->cpp == 2) {
	 /* expanded so the truncation to 565 keeps every bit */
	 color = TDFX_PACK_ARGB(((depth >> 11) & 0x1f) << 3,
				((depth >> 5) & 0x3f) << 2,
				(depth & 0x1f) << 3, 0);
	 tdfx_hw_fill(fxMesa, drb->bo, drb->pitch, 2, color,
		      SST_RM_RGBA_WMASK);
      } else {
	 GLuint wmask = 0;

	 if (mask & BUFFER_BIT_DEPTH)
	    wmask |= SST_RM_RED_WMASK | SST_RM_GREEN_WMASK | SST_RM_BLUE_WMASK;
	 if (mask & BUFFER_BIT_STENCIL)
	    wmask |= SST_RM_ALPHA_WMASK;
	 color = (depth & 0xffffff) | ((GLuint) (ctx->Stencil.Clear & 0xff) << 24);
	 tdfx_hw_fill(fxMesa, drb->bo, drb->pitch, 4, color, wmask);
      }
      mask &= ~(BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL);
   }

   softwareMask |= mask;

   if (softwareMask)
      _swrast_Clear(ctx, softwareMask);
}


static void tdfxFinish( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);

   ctx->Driver.Flush(ctx, 0);

   if (fxMesa->sync_bo)
      tdfx_bo_wait(fxMesa->sync_bo, 0);
}

static void tdfxFlush( struct gl_context *ctx, unsigned gallium_flush_flags )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   __DRIcontext *driContext = fxMesa->driContext;

   tdfxFlushCmdBuf( fxMesa );

   /* Teardown binds the context without a drawable */
   if (fxMesa->front_buffer_dirty && ctx->DrawBuffer &&
       _mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      __DRIscreen *const screen = fxMesa->fxScreen->driScrnPriv;

      if (screen->dri2.loader && screen->dri2.loader->base.version >= 2 &&
          screen->dri2.loader->flushFrontBuffer &&
          driContext->driDrawablePriv &&
          driContext->driDrawablePriv->loaderPrivate) {
         /* The loader flushes this context again while copying, rendering
          * to the front buffer sets the flag again
          */
         fxMesa->front_buffer_dirty = GL_FALSE;
         (*screen->dri2.loader->flushFrontBuffer)(driContext->driDrawablePriv,
                       driContext->driDrawablePriv->loaderPrivate);
      }
   }
}


void tdfxInitRenderFuncs( struct dd_function_table *functions )
{
   functions->Clear	= tdfxClear;
   functions->Finish	= tdfxFinish;
   functions->Flush	= tdfxFlush;
}
