/**************************************************************************

Copyright 1999, 2000 ATI Technologies Inc. and Precision Insight, Inc.,
                                               Cedar Park, Texas.
Copyright 2026 René Rebe <rene@exactco.de>
All Rights Reserved.

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
on the rights to use, copy, modify, merge, publish, distribute, sub
license, and/or sell copies of the Software, and to permit persons to whom
the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice (including the next
paragraph) shall be included in all copies or substantial portions of the
Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
ATI, PRECISION INSIGHT AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Gareth Hughes <gareth@valinux.com>
 *
 */

#include <errno.h>
#include <string.h>

#include "util/u_math.h"

#include "main/macros.h"
#include "main/framebuffer.h"
#include "main/image.h"
#include "main/state.h"
#include "main/stencil.h"
#include "main/fbobject.h"
#include "swrast/swrast.h"

#include "r128_context.h"
#include "r128_state.h"
#include "r128_ioctl.h"
#include "r128_blit.h"
#include "r128_span.h"
#include "r128_tex.h"

/* Share of video memory referenced by one submission */
#define R128_BATCH_VRAM_PERCENT	70

/* Vertex buffer objects of a context, at most a quarter of the GART */
#define R128_VBO_SIZE		(256 * 1024)
#define R128_VBO_MIN_SIZE	(16 * 1024)
#define R128_VBO_MAX		8	/* buffers, created with the context */

void
r128Submit( r128ContextPtr rmesa )
{
   if (rmesa->cmdbuf.used == 0)
      return;

   /* Every submission references the sync buffer, see r128Finish */
   if (rmesa->sync_bo)
      r128_cmdbuf_add_bo(&rmesa->cmdbuf, rmesa->sync_bo,
                           R128_SUBMIT_BO_READ, false);

   if (R128_DEBUG & DEBUG_VERBOSE_IOCTL)
      fprintf(stderr, "%s: %u dwords, %u bos\n", __func__,
              rmesa->cmdbuf.used, rmesa->cmdbuf.nr_bos);

   r128_cmdbuf_submit(&rmesa->cmdbuf, rmesa->r128Screen->driScreen->fd);

   /* The kernel does not preserve hardware state across submissions. */
   rmesa->dirty |= R128_UPLOAD_ALL;
   rmesa->vb_sent = GL_FALSE;
}

/**
 * Make room for ndw dwords referencing the given buffers in the current
 * batch, submitting it first if it would exceed the limits.  Buffers only
 * used as textures may be placed in bus master memory, render targets need video
 * memory.  Returns GL_FALSE if the buffers can never fit together.
 */
GLboolean
r128ReserveBatch( r128ContextPtr rmesa, struct r128_bo *const *bos,
                    const bool *texture, unsigned nr_bos, unsigned ndw )
{
   const r128ScreenRec *screen = rmesa->r128Screen;
   const uint64_t rt_limit = screen->vram_avail * R128_BATCH_VRAM_PERCENT / 100;
   const uint64_t limit = (screen->vram_avail + screen->gart_size) *
                          R128_BATCH_VRAM_PERCENT / 100;
   struct r128_cmdbuf *cb = &rmesa->cmdbuf;
   uint64_t rt, tex;

   r128_cmdbuf_extra_size(cb, bos, texture, nr_bos, &rt, &tex);
   if (cb->rt_size + rt > rt_limit ||
       cb->rt_size + cb->tex_size + rt + tex > limit ||
       cb->used + ndw > R128_CMDBUF_FLUSH_DWORDS)
      r128Submit(rmesa);

   r128_cmdbuf_extra_size(cb, bos, texture, nr_bos, &rt, &tex);
   return rt <= rt_limit && rt + tex <= limit;
}

GLboolean
r128GrowElts( r128ContextPtr rmesa, unsigned n )
{
   unsigned total = MAX3(rmesa->elt_total * 2, rmesa->elt_used + n + 1, 256);
   uint16_t *buf;

   total = MIN2(ALIGN_POT(total, 2), R128_MAX_INDICES + 2);
   buf = realloc(rmesa->elt_buf, total * sizeof(*buf));
   if (!buf)
      return GL_FALSE;
   rmesa->elt_buf = buf;
   rmesa->elt_total = total;
   return GL_TRUE;
}

static struct r128_bo *
r128NewVertexBo( r128ContextPtr rmesa )
{
   struct r128_bo *bo = r128_bo_create(&rmesa->r128Screen->bom,
                                       rmesa->vbo_size, R128_GEM_DOMAIN_GART);

   if (bo && !r128_bo_map(bo)) {
      r128_bo_unref(bo);
      bo = NULL;
   }
   return bo;
}

/**
 * Size the vertex buffer object ring by the GART beside the ring.  All
 * buffers are created up front: storing vertices never fails later and no
 * GART bind, which may wait for the engine to drain (UniNorth), happens
 * while rendering.
 */
void
r128InitVertexBos( r128ContextPtr rmesa )
{
   const uint64_t gart = rmesa->r128Screen->vertex_bo;
   unsigned size = MIN2(R128_VBO_SIZE, gart / 8) & ~4095;

   if (size < R128_VBO_MIN_SIZE || (R128_DEBUG & DEBUG_NO_VBO))
      return;

   rmesa->vbo_size = size;
   rmesa->vbo_max = CLAMP(gart / 4 / size, 2, R128_VBO_MAX);
   rmesa->vbo = calloc(rmesa->vbo_max, sizeof(*rmesa->vbo));
   if (rmesa->vbo)
      rmesa->vbo[0] = r128NewVertexBo(rmesa);
   if (!rmesa->vbo || !rmesa->vbo[0]) {
      free(rmesa->vbo);
      rmesa->vbo = NULL;
      rmesa->vbo_size = 0;
      return;
   }
   rmesa->vbo_nr = 1;
   while (rmesa->vbo_nr < rmesa->vbo_max &&
	  (rmesa->vbo[rmesa->vbo_nr] = r128NewVertexBo(rmesa)))
      rmesa->vbo_nr++;
   rmesa->vbo_cur = 0;
   rmesa->vbo_used = 0;
}

void
r128FreeVertexBos( r128ContextPtr rmesa )
{
   unsigned i;

   for (i = 0; i < rmesa->vbo_nr; i++)
      r128_bo_unref(rmesa->vbo[i]);
   free(rmesa->vbo);
   rmesa->vbo = NULL;
   rmesa->vbo_nr = 0;
   rmesa->vbo_size = 0;
}

/* Move on to the next buffer of the ring.  While the engine still reads it
 * a new buffer is inserted, at the maximum the engine is waited for.
 */
static void
r128NextVertexBo( r128ContextPtr rmesa )
{
   struct r128_cmdbuf *cb = &rmesa->cmdbuf;
   unsigned next = (rmesa->vbo_cur + 1) % rmesa->vbo_nr;
   struct r128_bo *bo = rmesa->vbo[next];

   if (rmesa->vbo_nr < rmesa->vbo_max &&
       (r128_cmdbuf_references(cb, bo) || r128_bo_busy(bo))) {
      struct r128_bo *nbo = r128NewVertexBo(rmesa);

      if (nbo) {
         memmove(&rmesa->vbo[next + 1], &rmesa->vbo[next],
                 (rmesa->vbo_nr - next) * sizeof(*rmesa->vbo));
         rmesa->vbo[next] = nbo;
         rmesa->vbo_nr++;
         bo = nbo;
      }
   }

   if (r128_cmdbuf_references(cb, bo))
      r128Submit(rmesa);
   r128_bo_wait(bo, 0);

   rmesa->vbo_cur = next;
   rmesa->vbo_used = 0;
}

/* Store the vertices of the pipeline run in a vertex buffer object once,
 * the engine reads them in place
 */
static void
r128StoreVertexBo( r128ContextPtr rmesa )
{
   const GLuint ndw = rmesa->vb_count * rmesa->vertex_size;
   const uint32_t *src = (const uint32_t *) rmesa->verts;
   uint32_t *dst;
   GLuint i;

   if (rmesa->vb_bo || ndw * 4 > rmesa->vbo_size)
      return;

   if (rmesa->vbo_used + ndw * 4 > rmesa->vbo_size)
      r128NextVertexBo(rmesa);

   rmesa->vb_bo = rmesa->vbo[rmesa->vbo_cur];
   rmesa->vb_offset = rmesa->vbo_used;
   rmesa->vbo_used = ALIGN_POT(rmesa->vbo_used + ndw * 4, 32);

   /* Byte reversing stores on big-endian hosts */
   dst = (uint32_t *) ((char *) rmesa->vb_bo->map + rmesa->vb_offset);
#if UTIL_ARCH_BIG_ENDIAN
   for (i = 0; i < ndw; i++)
      dst[i] = util_cpu_to_le32(src[i]);
#else
   (void) i;
   memcpy(dst, src, ndw * 4);
#endif
}

/* The vertices of the pipeline run become the vertex buffer */
static GLboolean
r128EmitVertexBuffer( r128ContextPtr rmesa )
{
   struct drm_r128_pkt_vertex_buffer *pkt;
   GLuint ndw = rmesa->vb_count * rmesa->vertex_size;

   if (rmesa->vb_bo) {
      struct drm_r128_pkt_vertex_bo *vbo;
      /* In the GART like texture only buffers */
      int index = r128_cmdbuf_add_bo(&rmesa->cmdbuf, rmesa->vb_bo,
                                     R128_SUBMIT_BO_READ, true);

      if (index < 0)
         return GL_FALSE;
      vbo = (struct drm_r128_pkt_vertex_bo *)
         r128_cmdbuf_packet(&rmesa->cmdbuf, R128_PKT_VERTEX_BO,
                            sizeof(*vbo) / 4);
      if (!vbo)
         return GL_FALSE;
      vbo->bo = index;
      vbo->offset = rmesa->vb_offset;
      vbo->format = rmesa->vertex_format;
      vbo->count = rmesa->vb_count;
      rmesa->vb_sent = GL_TRUE;
      return GL_TRUE;
   }

   pkt = (struct drm_r128_pkt_vertex_buffer *)
      r128_cmdbuf_packet(&rmesa->cmdbuf, R128_PKT_VERTEX_BUFFER,
                         sizeof(*pkt) / 4 + ndw);
   if (!pkt)
      return GL_FALSE;

   pkt->format = rmesa->vertex_format;
   pkt->count = rmesa->vb_count;
   memcpy(pkt + 1, rmesa->verts, ndw * 4);
   rmesa->vb_sent = GL_TRUE;
   return GL_TRUE;
}

/* Turn the pending indices into an index packet, preceded by any state
 * changes and the vertex buffer if the submission does not hold it yet.
 */
static void
r128FlushElts( r128ContextPtr rmesa )
{
   struct drm_r128_pkt_indices *pkt;
   GLuint count = rmesa->elt_used;
   GLuint ndw = (count + 1) / 2;
   GLuint i, vb_ndw;

   rmesa->elt_used = 0;

   if (!rmesa->draw_rb || !rmesa->draw_rb->bo)
      return;

   /* May submit, ahead of the state of this packet */
   if (rmesa->vbo_size)
      r128StoreVertexBo(rmesa);

   if (rmesa->vb_bo)
      vb_ndw = 1 + sizeof(struct drm_r128_pkt_vertex_bo) / 4;
   else
      vb_ndw = 1 + sizeof(struct drm_r128_pkt_vertex_buffer) / 4 +
               rmesa->vb_count * rmesa->vertex_size;

   if (!r128EmitHwState(rmesa, vb_ndw + 1 + sizeof(*pkt) / 4 + ndw))
      return;

   if (!rmesa->vb_sent && !r128EmitVertexBuffer(rmesa))
      return;

   if (count & 1)
      rmesa->elt_buf[count ^ R128_ELT_XOR] = 0;

   /* Elements beyond the vertices are undefined in GL, the kernel would
    * reject the submission
    */
   for (i = 0; i < 2 * ndw; i++)
      if (rmesa->elt_buf[i] >= rmesa->vb_count)
         rmesa->elt_buf[i] = 0;

   pkt = (struct drm_r128_pkt_indices *)
      r128_cmdbuf_packet(&rmesa->cmdbuf, R128_PKT_INDICES,
                         sizeof(*pkt) / 4 + ndw);
   if (pkt) {
      pkt->prim = rmesa->hw_primitive;
      pkt->count = count;
      memcpy(pkt + 1, rmesa->elt_buf, ndw * 4);
   }

   if (R128_DEBUG & DEBUG_ALWAYS_SYNC)
      r128FlushCmdBuf(rmesa);
}

/**
 * Turn the pending vertices into a vertex packet, or the pending indices
 * into an index packet, preceded by any state changes.
 */
void
r128FlushVertices( r128ContextPtr rmesa )
{
   struct drm_r128_pkt_vertex *pkt;
   GLuint ndw = rmesa->vert_used / 4;
   GLuint count = rmesa->num_verts;

   if (rmesa->elt_used)
      r128FlushElts(rmesa);

   rmesa->num_verts = 0;
   if (!ndw)
      return;

   rmesa->vert_used = 0;

   if (!rmesa->draw_rb || !rmesa->draw_rb->bo || !count)
      return;

   if (!r128EmitHwState(rmesa, 1 + sizeof(*pkt) / 4 + ndw))
      return;

   /* Host endian dwords, the kernel converts them for the engine */
   pkt = (struct drm_r128_pkt_vertex *)
      r128_cmdbuf_packet(&rmesa->cmdbuf, R128_PKT_VERTEX,
                         sizeof(*pkt) / 4 + ndw);
   if (pkt) {
      pkt->prim = rmesa->hw_primitive;
      pkt->format = rmesa->vertex_format;
      pkt->count = count;
      memcpy(pkt + 1, rmesa->vert_buf, ndw * 4);
   }

   if (R128_DEBUG & DEBUG_ALWAYS_SYNC)
      r128FlushCmdBuf(rmesa);
}

/**
 * Flush everything queued so far to the kernel.
 */
void
r128FlushCmdBuf( r128ContextPtr rmesa )
{
   FLUSH_BATCH(rmesa);
   r128Submit(rmesa);
}

/**
 * Submit at the end of a frame and wait for the previous frame, so the
 * application can not queue up an unbounded number of frames.
 */
void
r128FlushFrame( r128ContextPtr rmesa )
{
   struct r128_bo **bo = &rmesa->throttle_bo[rmesa->frame & 1];
   struct r128_bo *prev = rmesa->throttle_bo[(rmesa->frame + 1) & 1];

   FLUSH_BATCH(rmesa);

   if (rmesa->cmdbuf.used) {
      if (!*bo)
         *bo = r128_bo_create(&rmesa->r128Screen->bom, 4096,
                                R128_GEM_DOMAIN_VRAM);
      if (*bo)
         r128_cmdbuf_add_bo(&rmesa->cmdbuf, *bo, R128_SUBMIT_BO_READ,
                              false);
      r128Submit(rmesa);
      rmesa->frame++;
   }

   /* Staging buffers hold video memory, keep them for one frame only */
   if (!rmesa->staging_maps)
      r128FreeStaging(rmesa);

   if (prev && !(R128_DEBUG & DEBUG_NOWAIT))
      r128_bo_wait(prev, 0);
}

/**
 * Prepare a renderbuffer for CPU access.
 */
void
r128WaitRenderbuffer( r128ContextPtr rmesa, struct r128_renderbuffer *rb,
                        GLbitfield mode )
{
   if (!rb->bo)
      return;

   if (r128_cmdbuf_references(&rmesa->cmdbuf, rb->bo) ||
       ((rmesa->vert_used || rmesa->elt_used) &&
        (rb == rmesa->draw_rb || rb == rmesa->depth_rb)))
      r128FlushCmdBuf(rmesa);

   r128_bo_wait(rb->bo, (mode & GL_MAP_WRITE_BIT) ? 0 : R128_GEM_WAIT_READ);
}

GLuint
r128RenderFormat( GLuint cpp )
{
   return cpp == 2 ? R128_DATATYPE_RGB565 : R128_DATATYPE_ARGB8888;
}

/* Surfaces the engine can address, see the kernel limits */
static GLboolean
r128SurfaceOk( const struct r128_renderbuffer *rb )
{
   const GLuint pitch = rb->cpp ? rb->pitch / rb->cpp : 0;

   return rb->bo && (rb->cpp == 2 || rb->cpp == 4) &&
	  pitch && pitch % 8 == 0 && pitch <= 8184 && rb->offset % 32 == 0;
}

/**
 * Screen to screen copy between two renderbuffers of the same format.
 * Coordinates are buffer relative.
 */
GLboolean
r128Blit( r128ContextPtr rmesa,
            struct r128_renderbuffer *src, GLint srcx, GLint srcy,
            struct r128_renderbuffer *dst, GLint dstx, GLint dsty,
            GLsizei width, GLsizei height )
{
   struct drm_r128_pkt_blit *blit;
   struct r128_bo *bos[2] = { src->bo, dst->bo };
   static const bool tex[2] = { false, false };

   if (!r128SurfaceOk(src) || !r128SurfaceOk(dst) || src->cpp != dst->cpp)
      return GL_FALSE;

   FLUSH_BATCH(rmesa);

   if (!r128ReserveBatch(rmesa, bos, tex, 2, 1 + sizeof(*blit) / 4))
      return GL_FALSE;

   blit = (struct drm_r128_pkt_blit *)
      r128_cmdbuf_packet(&rmesa->cmdbuf, R128_PKT_BLIT, sizeof(*blit) / 4);
   if (!blit)
      return GL_FALSE;

   blit->src_bo = r128_cmdbuf_add_bo(&rmesa->cmdbuf, src->bo,
                                       R128_SUBMIT_BO_READ, false);
   blit->src_offset = src->offset;
   blit->src_pitch = src->pitch / src->cpp;
   blit->dst_bo = r128_cmdbuf_add_bo(&rmesa->cmdbuf, dst->bo,
                                       R128_SUBMIT_BO_WRITE, false);
   blit->dst_offset = dst->offset;
   blit->dst_pitch = dst->pitch / dst->cpp;
   blit->format = r128RenderFormat(dst->cpp);
   blit->src_x = srcx;
   blit->src_y = srcy;
   blit->dst_x = dstx;
   blit->dst_y = dsty;
   blit->width = width;
   blit->height = height;
   blit->write_mask = ~0;

   /* Restore the 3D state before the next primitive */
   rmesa->dirty |= R128_UPLOAD_ALL;
   return GL_TRUE;
}

static GLboolean
r128ClearBuffer( r128ContextPtr rmesa, struct r128_renderbuffer *rb,
                   GLint x, GLint y, GLint w, GLint h,
                   GLuint value, GLuint mask )
{
   struct drm_r128_pkt_clear *clear;
   static const bool tex = false;

   if (!r128SurfaceOk(rb))
      return GL_FALSE;

   if (!r128ReserveBatch(rmesa, &rb->bo, &tex, 1, 1 + sizeof(*clear) / 4))
      return GL_FALSE;

   clear = (struct drm_r128_pkt_clear *)
      r128_cmdbuf_packet(&rmesa->cmdbuf, R128_PKT_CLEAR, sizeof(*clear) / 4);
   if (!clear)
      return GL_FALSE;

   clear->bo = r128_cmdbuf_add_bo(&rmesa->cmdbuf, rb->bo,
                                    R128_SUBMIT_BO_WRITE, false);
   clear->offset = rb->offset;
   clear->pitch = rb->pitch / rb->cpp;
   clear->format = r128RenderFormat(rb->cpp);
   clear->x = x;
   clear->y = y;
   clear->width = w;
   clear->height = h;
   clear->value = value;
   clear->write_mask = mask;

   rmesa->dirty |= R128_UPLOAD_ALL;
   return GL_TRUE;
}

/* ================================================================
 * Buffer clear
 */

/* Clear value of a depth buffer, the 24-bit one holds the stencil bits in
 * the top byte
 */
static GLuint
r128DepthClearValue( struct gl_context *ctx, mesa_format format,
		     GLuint *depth_mask )
{
   switch ( format ) {
   case MESA_FORMAT_Z_UNORM16:
      *depth_mask = 0xffff;
      return (GLuint) (ctx->Depth.Clear * 0xffff);
   case MESA_FORMAT_Z_UNORM32:
      *depth_mask = 0xffffffff;
      return (GLuint) (ctx->Depth.Clear * 0xffffffff);
   default:
      *depth_mask = 0x00ffffff;
      return ((GLuint) (ctx->Depth.Clear * 0xffffff) & 0xffffff) |
	     ((ctx->Stencil.Clear & 0xff) << 24);
   }
}

/* Renderbuffer of an attachment the engine can access */
static struct r128_renderbuffer *
r128EngineBuffer( struct gl_renderbuffer *rb )
{
   struct r128_renderbuffer *rrb;

   if ( !rb || rb->ClassID != R128_RB_CLASS )
      return NULL;
   rrb = r128_renderbuffer(rb);
   r128UpdateTextureRenderbuffer( rrb );
   return rrb;
}

static void r128DDClear( struct gl_context *ctx, GLbitfield mask )
{
   r128ContextPtr rmesa = R128_CONTEXT( ctx );
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct r128_renderbuffer *drb, *srb;
   GLint cx, cy, cw, ch;
   GLuint i;

   if ( R128_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "r128DDClear\n");
   }

   r128PrepareRender( rmesa );
   FLUSH_BATCH( rmesa );

   if (rmesa->Fallback & R128_FALLBACK_DISABLE) {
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
   if (_mesa_is_winsys_fbo(fb))
      cy = fb->Height - cy - ch;

   for (i = 0; i < fb->_NumColorDrawBuffers; i++) {
      gl_buffer_index idx = fb->_ColorDrawBufferIndexes[i];
      struct r128_renderbuffer *rrb;
      const GLfloat *c = ctx->Color.ClearColor.f;
      GLubyte ub[4], m[4];
      int j;

      if (idx == BUFFER_NONE || !(mask & BITFIELD_BIT(idx)))
         continue;

      rrb = r128EngineBuffer( fb->_ColorDrawBuffers[i] );
      if (!rrb || !r128ColorFormat( rrb ))
         continue;

      for (j = 0; j < 4; j++) {
         UNCLAMPED_FLOAT_TO_UBYTE(ub[j], c[j]);
         m[j] = GET_COLORMASK_BIT(ctx->Color.ColorMask, i, j) ? 0xff : 0;
      }

      if (r128ClearBuffer(rmesa, rrb, cx, cy, cw, ch,
                          r128PackFormatColor(rrb->base.Base.Format, ub),
                          r128PackFormatColor(rrb->base.Base.Format, m))) {
         mask &= ~BITFIELD_BIT(idx);
         if (idx == BUFFER_FRONT_LEFT)
            rmesa->front_buffer_dirty = GL_TRUE;
      }
   }

   drb = (mask & BUFFER_BIT_DEPTH) ?
         r128EngineBuffer( fb->Attachment[BUFFER_DEPTH].Renderbuffer ) : NULL;
   srb = (mask & BUFFER_BIT_STENCIL) ?
         r128EngineBuffer( fb->Attachment[BUFFER_STENCIL].Renderbuffer ) : NULL;

   /* Stencil bits are only in the 24-bit depth buffer */
   if (srb && srb->base.Base.Format != MESA_FORMAT_Z24_UNORM_S8_UINT)
      srb = NULL;

   if (drb) {
      GLuint depth_mask, wmask = 0;
      const GLuint value = r128DepthClearValue( ctx, drb->base.Base.Format,
                                                &depth_mask );

      if (ctx->Depth.Mask)
         wmask = depth_mask;
      if (srb == drb)
         wmask |= (ctx->Stencil.WriteMask[0] & 0xff) << 24;

      if (!wmask ||
          r128ClearBuffer(rmesa, drb, cx, cy, cw, ch, value, wmask)) {
         mask &= ~BUFFER_BIT_DEPTH;
         if (srb == drb)
            mask &= ~BUFFER_BIT_STENCIL;
      }
   }

   if ((mask & BUFFER_BIT_STENCIL) && srb && srb != drb) {
      const GLuint wmask = (ctx->Stencil.WriteMask[0] & 0xff) << 24;

      if (!wmask ||
          r128ClearBuffer(rmesa, srb, cx, cy, cw, ch,
                          (ctx->Stencil.Clear & 0xff) << 24, wmask))
         mask &= ~BUFFER_BIT_STENCIL;
   }

   if (mask)
      _swrast_Clear( ctx, mask );
}

static void
r128Finish( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   ctx->Driver.Flush(ctx, 0);

   if (rmesa->sync_bo)
      r128_bo_wait(rmesa->sync_bo, 0);
}

static void
r128Flush( struct gl_context *ctx, unsigned gallium_flush_flags )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   __DRIcontext *driContext = rmesa->driContext;

   r128FlushCmdBuf( rmesa );

   /* Teardown binds the context without a drawable */
   if (rmesa->front_buffer_dirty && ctx->DrawBuffer &&
       _mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      __DRIscreen *const screen = rmesa->r128Screen->driScreen;

      if (screen->dri2.loader && screen->dri2.loader->base.version >= 2 &&
          screen->dri2.loader->flushFrontBuffer &&
          driContext->driDrawablePriv &&
          driContext->driDrawablePriv->loaderPrivate) {
         /* The loader flushes this context again while copying, rendering
          * to the front buffer sets the flag again
          */
         rmesa->front_buffer_dirty = GL_FALSE;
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
r128TryCopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
                     GLsizei width, GLsizei height,
                     GLint dstx, GLint dsty, GLenum type )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct gl_framebuffer *read_fb = ctx->ReadBuffer;
   struct r128_renderbuffer *src, *dst;
   GLint orig_dstx, orig_dsty, orig_srcx, orig_srcy, sy, dy, i;
   GLboolean reverse;

   if (type != GL_COLOR ||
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

   dst = r128EngineBuffer( fb->_ColorDrawBuffers[0] );
   src = r128EngineBuffer( read_fb->_ColorReadBuffer );
   if (!src || !dst || !src->bo || !dst->bo ||
       src->base.Base.Format != dst->base.Base.Format)
      return GL_FALSE;

   r128PrepareRender( rmesa );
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

   /* Window system buffers are stored top to bottom, the rows are copied
    * one by one between buffers of opposite orientation; after a failure
    * swrast copies all rows again
    */
   sy = _mesa_is_winsys_fbo(read_fb) ? read_fb->Height - srcy - height : srcy;
   dy = _mesa_is_winsys_fbo(fb) ? fb->Height - dsty - height : dsty;
   reverse = _mesa_is_winsys_fbo(read_fb) != _mesa_is_winsys_fbo(fb);

   if (!reverse) {
      if (!r128Blit( rmesa, src, srcx, sy, dst, dstx, dy, width, height ))
         return GL_FALSE;
   } else {
      for (i = 0; i < height; i++)
         if (!r128Blit( rmesa, src, srcx, sy + i,
                        dst, dstx, dy + height - 1 - i, width, 1 ))
            return GL_FALSE;
   }

   if (_mesa_is_front_buffer_drawing(fb))
      rmesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

static void
r128CopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
                  GLsizei width, GLsizei height,
                  GLint dstx, GLint dsty, GLenum type )
{
   if (!r128TryCopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type ))
      _swrast_CopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type );
}

void r128InitIoctlFuncs( struct dd_function_table *functions )
{
   functions->Clear = r128DDClear;
   functions->Flush = r128Flush;
   functions->Finish = r128Finish;
   functions->CopyPixels = r128CopyPixels;
}
