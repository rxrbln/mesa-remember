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
 * \file savageioctl.c
 * Command submission, clears, copies and buffer synchronization.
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
#include "util/bitscan.h"
#include "swrast/swrast.h"

#include "savagecontext.h"
#include "savageioctl.h"
#include "savagestate.h"
#include "savagetex.h"
#include "savagespan.h"

#define DEPTH_SCALE_16 ((1<<16)-1)

/* The engine converts depth to 24 bits keeping 16 significant bits
 * (truncated), clear like a primitive at the same depth so GL_EQUAL holds.
 * The float math follows savageCalcViewport.
 */
static GLuint
savageDepthValue24( GLfloat depth_max, GLclampd depth )
{
   const GLfloat z = (1.0f - (GLfloat) depth) * (depth_max / (depth_max + 1.0f));
   GLuint v = (GLuint) (z * 16777216.0f);

   if (v >= 1u << 16)
      v &= ~0u << (util_last_bit(v) - 16);
   return MIN2(v, 0xffffffu);
}

/* Share of video (plus AGP) memory referenced by one submission */
#define SAVAGE_BATCH_VRAM_PERCENT	70

static void
savageSubmit( savageContextPtr imesa )
{
   if (imesa->cmdbuf.used == 0)
      return;

   /* Every submission references the sync buffer, see savageDDFinish */
   if (imesa->sync_bo)
      savage_cmdbuf_add_bo(&imesa->cmdbuf, imesa->sync_bo,
                           SAVAGE_SUBMIT_BO_READ, false);

   if (SAVAGE_DEBUG & DEBUG_DMA)
      fprintf(stderr, "%s: %u dwords, %u bos\n", __func__,
              imesa->cmdbuf.used, imesa->cmdbuf.nr_bos);

   savage_cmdbuf_submit(&imesa->cmdbuf, imesa->savageScreen->sPriv->fd);

   /* The kernel does not preserve hardware state across submissions. */
   imesa->dirty |= SAVAGE_UPLOAD_ALL;
}

/**
 * Make room for ndw dwords referencing the given buffers in the current
 * batch, submitting it first if it would exceed the limits.  Buffers only
 * used as textures may be placed in AGP memory, everything else needs
 * video memory.  Returns GL_FALSE if the buffers can never fit together.
 */
GLboolean
savageReserveBatch( savageContextPtr imesa, struct savage_bo *const *bos,
                    const bool *texture, unsigned nr_bos, unsigned ndw )
{
   const savageScreenPrivate *screen = imesa->savageScreen;
   const uint64_t rt_limit = screen->vram_size *
                             SAVAGE_BATCH_VRAM_PERCENT / 100;
   const uint64_t limit = (screen->vram_size + screen->agp_size) *
                          SAVAGE_BATCH_VRAM_PERCENT / 100;
   struct savage_cmdbuf *cb = &imesa->cmdbuf;
   uint64_t rt, tex;

   savage_cmdbuf_extra_size(cb, bos, texture, nr_bos, &rt, &tex);
   if (cb->rt_size + rt > rt_limit ||
       cb->rt_size + cb->tex_size + rt + tex > limit ||
       cb->used + ndw > SAVAGE_CMDBUF_FLUSH_DWORDS)
      savageSubmit(imesa);

   /* Room for the buffers and the sync and throttle buffers, the
    * packets then always get valid bo indices
    */
   if (!savage_cmdbuf_reserve_bos(cb, cb->nr_bos + nr_bos + 2))
      return GL_FALSE;

   savage_cmdbuf_extra_size(cb, bos, texture, nr_bos, &rt, &tex);
   return rt <= rt_limit && rt + tex <= limit;
}

/* Emit the dirty state ahead of ndw dwords of primitive packets. */
GLboolean
savageEmitHwState( savageContextPtr imesa, unsigned ndw )
{
   struct savage_renderbuffer *rb = imesa->draw_rb;
   struct savage_renderbuffer *drb = imesa->depth_rb;
   struct savage_bo *bos[4];
   bool tex[4];
   unsigned nr_bos = 0, extra, u;

   /* The engine draws to the buffers, CPU copies are written back first */
   if (rb->map_buffer)
      savageRenderbufferRelease( imesa, rb );
   if (drb && drb->map_buffer)
      savageRenderbufferRelease( imesa, drb );

   tex[nr_bos] = false;
   bos[nr_bos++] = rb->bo;
   if (drb) {
      tex[nr_bos] = false;
      bos[nr_bos++] = drb->bo;
   }
   for (u = 0; u < 2; u++) {
      struct savage_bo *bo = savageTexUnitBO(imesa, u);

      if (bo) {
	 tex[nr_bos] = true;
	 bos[nr_bos++] = bo;
      }
   }

   extra = (1 + sizeof(struct drm_savage_pkt_target) / 4) +
	   2 * (1 + sizeof(struct drm_savage_pkt_texture) / 4) +
	   (1 + sizeof(struct drm_savage_pkt_clip) / 4) +
	   SAVAGE_STATE_MAX_DWORDS;

   if (!savageReserveBatch( imesa, bos, tex, nr_bos, extra + ndw )) {
      fprintf(stderr, "savage: render target and textures exceed video memory\n");
      return GL_FALSE;
   }

   if (imesa->dirty & SAVAGE_UPLOAD_TARGET) {
      struct drm_savage_pkt_target *t;

      t = (struct drm_savage_pkt_target *)
	 savage_cmdbuf_packet( &imesa->cmdbuf, SAVAGE_PKT_TARGET, sizeof(*t) / 4 );
      if (!t)
	 return GL_FALSE;

      t->color_bo = savage_cmdbuf_add_bo( &imesa->cmdbuf, rb->bo,
					  SAVAGE_SUBMIT_BO_WRITE, false );
      t->color_offset = rb->offset;
      t->color_pitch = rb->pitch;
      t->color_cpp = rb->cpp;
      t->width = rb->base.Base.Width;
      t->height = rb->base.Base.Height;
      if (drb) {
	 t->depth_bo = savage_cmdbuf_add_bo( &imesa->cmdbuf, drb->bo,
					     SAVAGE_SUBMIT_BO_READ |
					     SAVAGE_SUBMIT_BO_WRITE, false );
	 t->depth_pitch = drb->pitch;
	 t->depth_cpp = drb->cpp;
      } else {
	 t->depth_bo = SAVAGE_NO_BO;
	 t->depth_pitch = 0;
	 t->depth_cpp = 0;
      }
      t->depth_offset = 0;

      imesa->dirty |= SAVAGE_UPLOAD_CLIP;
   }

   for (u = 0; u < 2; u++) {
      struct savage_bo *bo = savageTexUnitBO(imesa, u);
      struct drm_savage_pkt_texture *t;

      if (!(imesa->dirty & (SAVAGE_UPLOAD_TEX0 << u)) || !bo)
	 continue;

      t = (struct drm_savage_pkt_texture *)
	 savage_cmdbuf_packet( &imesa->cmdbuf, SAVAGE_PKT_TEXTURE, sizeof(*t) / 4 );
      if (!t)
	 return GL_FALSE;
      t->unit = u;
      t->bo = savage_cmdbuf_add_bo( &imesa->cmdbuf, bo,
				    SAVAGE_SUBMIT_BO_READ, true );
      t->offset = 0;
      t->pad = 0;
   }

   if (!savageEmitChangedState( imesa ))
      return GL_FALSE;

   if (imesa->dirty & SAVAGE_UPLOAD_CLIP) {
      const GLuint x1 = MIN2(imesa->clip.x1, rb->base.Base.Width);
      const GLuint y1 = MIN2(imesa->clip.y1, rb->base.Base.Height);
      const GLuint x2 = MIN2(imesa->clip.x2, rb->base.Base.Width);
      const GLuint y2 = MIN2(imesa->clip.y2, rb->base.Base.Height);
      struct drm_savage_pkt_clip *clip;

      /* An empty scissor draws nothing, the vertices are dropped */
      if (x1 >= x2 || y1 >= y2) {
	 imesa->dirty = SAVAGE_UPLOAD_CLIP;
	 return GL_FALSE;
      }

      clip = (struct drm_savage_pkt_clip *)
	 savage_cmdbuf_packet( &imesa->cmdbuf, SAVAGE_PKT_CLIP, sizeof(*clip) / 4 );
      if (!clip)
	 return GL_FALSE;
      clip->x1 = x1;
      clip->y1 = y1;
      clip->x2 = x2;
      clip->y2 = y2;
   }

   imesa->dirty = 0;

   if (rb->base.Base.Name == 0 &&
       imesa->glCtx.DrawBuffer->_ColorDrawBufferIndexes[0] == BUFFER_FRONT_LEFT)
      imesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

/**
 * Turn the pending vertices into primitive packets, preceded by any state
 * changes.  Triangle lists are split at multiples of three vertices.
 */
void
savageFlushVertices( savageContextPtr imesa )
{
   const GLuint vsize = imesa->vb_vsize;
   const GLuint ndw = imesa->vb_used;
   GLuint nverts, maxverts, packets, start, n;

   if (!ndw)
      return;

   imesa->vb_used = 0;

   if (!imesa->draw_rb || !imesa->draw_rb->bo)
      return;

   nverts = ndw / vsize;
   maxverts = (SAVAGE_PKT_MAX_DWORDS - 2) / vsize / 3 * 3;
   packets = DIV_ROUND_UP(nverts, maxverts);

   if (!savageEmitHwState(imesa, ndw + packets * 3))
      return;

   for (start = 0; start < nverts; start += n) {
      uint32_t *pkt;

      n = MIN2(nverts - start, maxverts);
      pkt = savage_cmdbuf_packet(&imesa->cmdbuf, SAVAGE_PKT_PRIM, 2 + n * vsize);
      if (!pkt)
	 return;
      pkt[0] = SAVAGE_PRIM(imesa->vb_prim, imesa->vb_skip);
      pkt[1] = n;
      memcpy(pkt + 2, imesa->vb + start * vsize, n * vsize * 4);
   }
}

/**
 * Room for size bytes of bus master vertices at a 32 byte aligned offset
 * of a ring buffer.  A buffer is only reused once the engine finished with
 * it, the ring grows instead up to SAVAGE_VTX_RING_MAX buffers.  Returns
 * the CPU address, NULL if the vertices do not fit.
 */
GLubyte *
savageAllocVertexDMA( savageContextPtr imesa, GLuint size,
                      struct savage_bo **pbo, GLuint *poffset )
{
   struct savage_vtx_ring *r = &imesa->vring;
   GLubyte *map;

   size = ALIGN(size, 32);
   if (size > SAVAGE_VTX_BO_SIZE)
      return NULL;

   if (!r->nr || r->used + size > SAVAGE_VTX_BO_SIZE) {
      unsigned next = r->nr ? (r->cur + 1) % r->nr : 0;

      if (!r->nr || ((savage_cmdbuf_references(&imesa->cmdbuf, r->bo[next]) ||
		      savage_bo_busy(r->bo[next])) &&
		     r->nr < SAVAGE_VTX_RING_MAX)) {
	 struct savage_bo *bo = savage_bo_create(&imesa->savageScreen->bom,
						 SAVAGE_VTX_BO_SIZE,
						 SAVAGE_GEM_DOMAIN_VERTEX);
	 if (bo) {
	    next = r->nr;
	    r->bo[r->nr++] = bo;
	 } else if (!r->nr) {
	    return NULL;
	 }
      }

      if (savage_cmdbuf_references(&imesa->cmdbuf, r->bo[next]))
	 savageFlushCmdBuf(imesa);
      savage_bo_wait(r->bo[next], 0);
      r->cur = next;
      r->used = 0;
   }

   map = savage_bo_map(r->bo[r->cur]);
   if (!map)
      return NULL;

   *pbo = r->bo[r->cur];
   *poffset = r->used;
   r->used += size;
   return map + *poffset;
}

/**
 * Flush everything queued so far to the kernel.
 */
void
savageFlushCmdBuf( savageContextPtr imesa )
{
   FLUSH_BATCH(imesa);
   savageSubmit(imesa);
}

/**
 * Submit at the end of a frame and wait for the previous frame, so the
 * application can not queue up an unbounded number of frames.
 */
void
savageFlushFrame( savageContextPtr imesa )
{
   struct savage_bo **bo = &imesa->throttle_bo[imesa->frame & 1];
   struct savage_bo *prev = imesa->throttle_bo[(imesa->frame + 1) & 1];

   savageSyncRenderbuffers(imesa);
   FLUSH_BATCH(imesa);

   if (imesa->cmdbuf.used) {
      if (!*bo)
         *bo = savage_bo_create(&imesa->savageScreen->bom, 4096,
                                SAVAGE_GEM_DOMAIN_VRAM);
      if (*bo)
         savage_cmdbuf_add_bo(&imesa->cmdbuf, *bo, SAVAGE_SUBMIT_BO_READ,
                              false);
      savageSubmit(imesa);
      imesa->frame++;

      /* sync_frames waits for the frame just submitted */
      if (imesa->sync_frames && *bo)
         savage_bo_wait(*bo, 0);
   }

   if (prev)
      savage_bo_wait(prev, 0);
}

void
savageRenderbufferSurface( const struct savage_renderbuffer *rb,
                           struct savage_surface *surf )
{
   surf->bo = rb->bo;
   surf->offset = rb->offset;
   surf->pitch = rb->pitch;
   surf->cpp = rb->cpp;
   surf->tiled = rb->tiled;
}

/* The 2D engine limits of the kernel interface for a rectangle */
static GLboolean
savageSurfaceOK( const struct savage_surface *s, GLint x, GLint y,
                 GLsizei w, GLsizei h )
{
   uint64_t size;

   if (!s->bo || x < 0 || y < 0 || w <= 0 || h <= 0 ||
       x + w > 4096 || y + h > 4096 ||
       (s->cpp != 1 && s->cpp != 2 && s->cpp != 4) ||
       (s->tiled && s->cpp == 1) || !s->pitch || s->pitch % s->cpp ||
       (uint64_t) (x + w) * s->cpp > s->pitch)
      return GL_FALSE;

   if (s->tiled) {
      if (s->pitch % SAVAGE_TILE_PITCH || s->offset % SAVAGE_TILE_SIZE)
	 return GL_FALSE;
      size = (uint64_t) ALIGN(y + h, SAVAGE_TILE_ROWS) * s->pitch;
   } else {
      if (s->pitch % 32 || s->offset % 16)
	 return GL_FALSE;
      size = (uint64_t) (y + h - 1) * s->pitch + (uint64_t) (x + w) * s->cpp;
   }
   return s->offset + size <= s->bo->size;
}

/**
 * Copy a rectangle between two surfaces of the same cpp, each tiled or
 * linear.  Coordinates are top-down buffer coordinates.
 */
GLboolean
savageBlitSurface( savageContextPtr imesa,
                   const struct savage_surface *src, GLint srcx, GLint srcy,
                   const struct savage_surface *dst, GLint dstx, GLint dsty,
                   GLsizei width, GLsizei height )
{
   struct drm_savage_pkt_blit *blit;
   struct savage_bo *bos[2] = { src->bo, dst->bo };
   static const bool tex[2] = { false, false };

   if (src->cpp != dst->cpp ||
       !savageSurfaceOK(src, srcx, srcy, width, height) ||
       !savageSurfaceOK(dst, dstx, dsty, width, height))
      return GL_FALSE;

   FLUSH_BATCH(imesa);

   if (!savageReserveBatch(imesa, bos, tex, 2, 1 + sizeof(*blit) / 4))
      return GL_FALSE;

   blit = (struct drm_savage_pkt_blit *)
      savage_cmdbuf_packet(&imesa->cmdbuf, SAVAGE_PKT_BLIT, sizeof(*blit) / 4);
   if (!blit)
      return GL_FALSE;

   blit->src_bo = savage_cmdbuf_add_bo(&imesa->cmdbuf, src->bo,
                                       SAVAGE_SUBMIT_BO_READ, false);
   blit->src_offset = src->offset;
   blit->src_pitch = src->pitch;
   blit->src_tiled = src->tiled;
   blit->dst_bo = savage_cmdbuf_add_bo(&imesa->cmdbuf, dst->bo,
                                       SAVAGE_SUBMIT_BO_WRITE, false);
   blit->dst_offset = dst->offset;
   blit->dst_pitch = dst->pitch;
   blit->dst_tiled = dst->tiled;
   blit->cpp = dst->cpp;
   blit->src_x = srcx;
   blit->src_y = srcy;
   blit->dst_x = dstx;
   blit->dst_y = dsty;
   blit->width = width;
   blit->height = height;
   return GL_TRUE;
}

/* Solid fill through the bit plane write mask, 16 bit values replicated */
static GLboolean
savageFillRenderbuffer( savageContextPtr imesa, struct savage_renderbuffer *rb,
                        GLint x, GLint y, GLint w, GLint h,
                        GLuint value, GLuint mask )
{
   struct drm_savage_pkt_fill *fill;
   struct savage_surface surf;
   static const bool tex = false;

   savageRenderbufferSurface(rb, &surf);
   if (!surf.tiled || !savageSurfaceOK(&surf, x, y, w, h))
      return GL_FALSE;

   savageRenderbufferRelease( imesa, rb );

   if (!savageReserveBatch(imesa, &rb->bo, &tex, 1, 1 + sizeof(*fill) / 4))
      return GL_FALSE;

   fill = (struct drm_savage_pkt_fill *)
      savage_cmdbuf_packet(&imesa->cmdbuf, SAVAGE_PKT_FILL, sizeof(*fill) / 4);
   if (!fill)
      return GL_FALSE;

   if (rb->cpp == 2) {
      value = (value & 0xffff) | (value << 16);
      mask = (mask & 0xffff) | (mask << 16);
   }

   fill->bo = savage_cmdbuf_add_bo(&imesa->cmdbuf, rb->bo,
                                   SAVAGE_SUBMIT_BO_WRITE, false);
   fill->offset = surf.offset;
   fill->pitch = rb->pitch;
   fill->cpp = rb->cpp;
   fill->tiled = 1;
   fill->x = x;
   fill->y = y;
   fill->width = w;
   fill->height = h;
   fill->color = value;
   fill->mask = mask;
   return GL_TRUE;
}

static GLuint
savagePackColor( GLuint cpp, const GLubyte c[4] )
{
   return cpp == 2 ? SAVAGEPACKCOLOR565(c[0], c[1], c[2]) :
		     SAVAGEPACKCOLOR8888(c[0], c[1], c[2], c[3]);
}

static void
savageDDClear( struct gl_context *ctx, GLbitfield mask )
{
   savageContextPtr imesa = SAVAGE_CONTEXT( ctx );
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   GLint cx, cy, cw, ch;
   GLuint i;

   if (SAVAGE_DEBUG & DEBUG_VERBOSE_MSG)
       fprintf (stderr, "%s\n", __func__);

   savagePrepareRender( imesa );
   savageValidateState( ctx );
   FLUSH_BATCH( imesa );

   if (!_mesa_is_winsys_fbo(fb) || imesa->no_rast) {
      _swrast_Clear( ctx, mask );
      return;
   }

   /* The scissor box, top-down */
   cx = fb->_Xmin;
   cy = fb->_Ymin;
   cw = fb->_Xmax - cx;
   ch = fb->_Ymax - cy;
   if (cw <= 0 || ch <= 0)
      return;
   cy = fb->Height - cy - ch;

   for (i = 0; i < fb->_NumColorDrawBuffers; i++) {
      gl_buffer_index idx = fb->_ColorDrawBufferIndexes[i];
      struct gl_renderbuffer *rb = fb->_ColorDrawBuffers[i];
      struct savage_renderbuffer *srb;
      const GLfloat *c = ctx->Color.ClearColor.f;
      GLubyte ub[4], m[4];
      int j;

      if (idx == BUFFER_NONE || !rb || !(mask & BITFIELD_BIT(idx)))
         continue;

      srb = savage_renderbuffer(rb);
      for (j = 0; j < 4; j++) {
         UNCLAMPED_FLOAT_TO_UBYTE(ub[j], c[j]);
         m[j] = GET_COLORMASK_BIT(ctx->Color.ColorMask, i, j) ? 0xff : 0;
      }

      if (savageFillRenderbuffer(imesa, srb, cx, cy, cw, ch,
                                 savagePackColor(srb->cpp, ub),
                                 savagePackColor(srb->cpp, m))) {
         mask &= ~BITFIELD_BIT(idx);
         if (idx == BUFFER_FRONT_LEFT)
            imesa->front_buffer_dirty = GL_TRUE;
      }
   }

   if ((mask & (BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL)) && imesa->depth_rb) {
      struct savage_renderbuffer *drb = imesa->depth_rb;
      GLuint value = 0, wmask = 0;
      GLbitfield done = 0;

      if (mask & BUFFER_BIT_DEPTH) {
         /* Depth range is reversed, see savageCalcViewport */
         if (ctx->Depth.Mask) {
            const GLdouble z = 1.0 - ctx->Depth.Clear;

            if (drb->cpp == 2) {
               value = imesa->float_depth ? savageEncodeFloat16(z) :
                  (GLuint) (z * DEPTH_SCALE_16);
               wmask = 0xffffffff;
            } else {
               value = imesa->float_depth ? savageEncodeFloat24(z) :
                  savageDepthValue24(ctx->DrawBuffer->_DepthMaxF,
                                     ctx->Depth.Clear);
               wmask = 0x00ffffff;
            }
         }
         done |= BUFFER_BIT_DEPTH;
      }

      if ((mask & BUFFER_BIT_STENCIL) && imesa->hw_stencil) {
         value |= (ctx->Stencil.Clear & 0xff) << 24;
         wmask |= (ctx->Stencil.WriteMask[0] & 0xff) << 24;
         done |= BUFFER_BIT_STENCIL;
      }

      if (!wmask || savageFillRenderbuffer(imesa, drb, cx, cy, cw, ch,
                                           value, wmask))
         mask &= ~done;
   }

   if (mask)
      _swrast_Clear( ctx, mask );
}

static void
savageDDFinish( struct gl_context *ctx )
{
   savageContextPtr imesa = SAVAGE_CONTEXT(ctx);

   ctx->Driver.Flush(ctx, 0);

   if (imesa->sync_bo)
      savage_bo_wait(imesa->sync_bo, 0);
}

static void
savageDDFlush( struct gl_context *ctx, unsigned gallium_flush_flags )
{
   savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
   __DRIcontext *driContext = imesa->driContext;

   savageSyncRenderbuffers( imesa );
   savageFlushCmdBuf( imesa );

   /* Teardown binds the context without a drawable */
   if (imesa->front_buffer_dirty && ctx->DrawBuffer &&
       _mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      __DRIscreen *const screen = imesa->savageScreen->sPriv;

      if (screen->dri2.loader && screen->dri2.loader->base.version >= 2 &&
          screen->dri2.loader->flushFrontBuffer &&
          driContext->driDrawablePriv &&
          driContext->driDrawablePriv->loaderPrivate) {
         /* The loader flushes this context again while copying, rendering
          * to the front buffer sets the flag again
          */
         imesa->front_buffer_dirty = GL_FALSE;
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
savageTryCopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
                     GLsizei width, GLsizei height,
                     GLint dstx, GLint dsty, GLenum type )
{
   savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct gl_framebuffer *read_fb = ctx->ReadBuffer;
   struct savage_surface src, dst;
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

   savagePrepareRender( imesa );
   _mesa_update_state( ctx );

   savageRenderbufferSurface(savage_renderbuffer(fb->_ColorDrawBuffers[0]),
                             &dst);
   savageRenderbufferSurface(savage_renderbuffer(read_fb->_ColorReadBuffer),
                             &src);
   if (!src.bo || !dst.bo || !src.tiled || !dst.tiled)
      return GL_FALSE;

   savageRenderbufferSync( imesa, savage_renderbuffer(read_fb->_ColorReadBuffer) );
   savageRenderbufferRelease( imesa,
                              savage_renderbuffer(fb->_ColorDrawBuffers[0]) );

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
   if (!savageBlitSurface( imesa, &src, srcx, read_fb->Height - srcy - height,
                           &dst, dstx, fb->Height - dsty - height,
                           width, height ))
      return GL_FALSE;

   if (_mesa_is_front_buffer_drawing(fb))
      imesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

static void
savageDDCopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
                    GLsizei width, GLsizei height,
                    GLint dstx, GLint dsty, GLenum type )
{
   if (!savageTryCopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type ))
      _swrast_CopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type );
}

void savageDDInitIoctlFuncs( struct dd_function_table *functions )
{
   functions->Clear = savageDDClear;
   functions->Flush = savageDDFlush;
   functions->Finish = savageDDFinish;
   functions->CopyPixels = savageDDCopyPixels;
}
