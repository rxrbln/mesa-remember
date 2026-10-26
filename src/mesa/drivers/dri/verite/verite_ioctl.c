/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright 2026 René Rebe <rene@exactco.de>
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
 * GARETH HUGHES BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *	Leif Delgass <ldelgass@retinalburn.net>
 *	José Fonseca <j_r_fonseca@yahoo.co.uk>
 */

#include <errno.h>
#include <string.h>

#include "main/macros.h"
#include "main/framebuffer.h"
#include "main/image.h"
#include "main/state.h"
#include "main/stencil.h"
#include "main/fbobject.h"
#include "main/condrender.h"
#include "swrast/swrast.h"

#include "verite_context.h"
#include "verite_state.h"
#include "verite_ioctl.h"

/* Share of video memory referenced by one submission */
#define VERITE_BATCH_VRAM_PERCENT	70

/* Prints the packets of the batch, primitive packets as vertex rows */
/* CPU uploads (textures, palettes) are invisible in the packet stream:
 * dump the content of read-only buffers whenever it changed, so a replay
 * can restore it before the submission.
 */
static void
veriteDumpData( const struct verite_cmdbuf *cb )
{
   static struct { uint32_t handle; uint32_t hash; } *seen;
   static unsigned nseen, capseen;
   unsigned i, j, n;
   static char *line;
   static unsigned linesz;

   for (i = 0; i < cb->nr_bos; i++) {
      struct verite_bo *bo = cb->bos[i];
      const uint32_t *w;
      uint32_t hash = 2166136261u;
      unsigned words = bo->size / 4, s;

      if (cb->bo_list[i].flags != VERITE_SUBMIT_BO_READ)
         continue;
      w = verite_bo_map(bo);
      if (!w)
         continue;
      for (j = 0; j < words; j++) {
         hash ^= w[j];
         hash *= 16777619u;
      }
      for (s = 0; s < nseen && seen[s].handle != bo->handle; s++)
         ;
      if (s < nseen && seen[s].hash == hash)
         continue;
      if (s == nseen) {
         if (nseen == capseen) {
            capseen = capseen ? 2 * capseen : 64;
            seen = realloc(seen, capseen * sizeof(*seen));
         }
         seen[nseen++].handle = bo->handle;
      }
      seen[s].hash = hash;
      if (linesz < 16 * 9 + 8) {
         linesz = 16 * 9 + 8;
         line = realloc(line, linesz);
      }
      fprintf(stderr, "data %u %llu\n", bo->handle, (unsigned long long) bo->size);
      for (j = 0; j < words; j += 16) {
         n = 0;
         for (unsigned k = j; k < words && k < j + 16; k++)
            n += snprintf(line + n, linesz - n, "%08x ", w[k]);
         line[n - 1] = '\n';
         line[n] = 0;
         fputs(line, stderr);
      }
   }
}

static void
veriteDumpCmds( const struct verite_cmdbuf *cb )
{
   /* one write per line so other output of the process can interleave only
    * between lines; %.9g round-trips every float exactly
    */
   static char *line;
   static unsigned linesz;
   unsigned i = 0, j, n;

   while (i < cb->used) {
      const unsigned type = VERITE_PKT_TYPE(cb->buf[i]);
      const unsigned ndw = VERITE_PKT_NDW(cb->buf[i]);
      const uint32_t *p = cb->buf + i + 1;

      if (linesz < ndw * 9 + 256) {
         linesz = ndw * 9 + 256;
         line = realloc(line, linesz);
      }
      if ((type == VERITE_PKT_TRIANGLES || type == VERITE_PKT_STRIP ||
           type == VERITE_PKT_FAN) && ndw &&
          p[0] >= 1 && p[0] <= VERITE_VTX_MAX_FMT) {
         static const unsigned attr[6] = { 0, 3, 4, 1, 4, 5 };
         static const unsigned geom[4] = { 2, 3, 5, 6 };
         const unsigned vw = attr[VERITE_VTX_ATTR(p[0])] +
                             geom[VERITE_VTX_GEOM(p[0])];

         fprintf(stderr, "pkt %u ndw %u: fmt %u\n", type, ndw, p[0]);
         for (j = 1; j + vw <= ndw; j += vw) {
            const float *f = (const float *) p + j;

            n = snprintf(line, linesz, " ");
            for (unsigned k = 0; k < vw; k++)
               n += snprintf(line + n, linesz - n, " %.9g", f[k]);
            fprintf(stderr, "%s\n", line);
         }
      } else {
         n = snprintf(line, linesz, "pkt %u ndw %u:", type, ndw);
         for (j = 0; j < ndw; j++)
            n += snprintf(line + n, linesz - n, " %08x", p[j]);
         fprintf(stderr, "%s\n", line);
      }
      i += 1 + ndw;
   }
}

static void
veriteSubmit( veriteContextPtr vmesa )
{
   if (vmesa->cmdbuf.used == 0)
      return;

   /* Every submission references the sync buffer, see veriteFinish */
   if (vmesa->sync_bo)
      verite_cmdbuf_add_bo(&vmesa->cmdbuf, vmesa->sync_bo,
                           VERITE_SUBMIT_BO_READ);

   if (VERITE_DEBUG & DEBUG_VERBOSE_IOCTL)
      fprintf(stderr, "%s: %u dwords, %u bos\n", __func__,
              vmesa->cmdbuf.used, vmesa->cmdbuf.nr_bos);
   if (VERITE_DEBUG & DEBUG_DUMP_CMDS) {
      unsigned i;

      /* replayable submit header: buffers by identity and size, not index */
      fprintf(stderr, "veriteSubmit: %u dwords, %u bos\n",
              vmesa->cmdbuf.used, vmesa->cmdbuf.nr_bos);
      for (i = 0; i < vmesa->cmdbuf.nr_bos; i++)
         fprintf(stderr, "bo %u handle %u size %llu flags %u\n", i,
                 vmesa->cmdbuf.bos[i]->handle,
                 (unsigned long long) vmesa->cmdbuf.bos[i]->size,
                 vmesa->cmdbuf.bo_list[i].flags);
      veriteDumpData(&vmesa->cmdbuf);
      veriteDumpCmds(&vmesa->cmdbuf);
   }

   verite_cmdbuf_submit(&vmesa->cmdbuf, vmesa->veriteScreen->driScreen->fd);

   /* The kernel does not preserve hardware state across submissions. */
   vmesa->dirty |= VERITE_UPLOAD_ALL;

   if ((VERITE_DEBUG & DEBUG_ALWAYS_SYNC) && vmesa->sync_bo)
      verite_bo_wait(vmesa->sync_bo, 0);
}

/**
 * Make room for ndw dwords referencing the given buffers in the current
 * batch, submitting it first if it would exceed the limits.  Returns
 * GL_FALSE if the buffers can never fit together.
 */
GLboolean
veriteReserveBatch( veriteContextPtr vmesa, struct verite_bo *const *bos,
                    unsigned nr_bos, unsigned ndw )
{
   const veriteScreenRec *screen = vmesa->veriteScreen;
   const uint64_t limit = screen->vram_avail * VERITE_BATCH_VRAM_PERCENT / 100;
   const unsigned max_dw = MIN2( VERITE_CMDBUF_FLUSH_DWORDS,
                                 screen->max_submit / 4 );
   struct verite_cmdbuf *cb = &vmesa->cmdbuf;

   if (ndw > max_dw)
      return GL_FALSE;

   if (cb->vram_size + verite_cmdbuf_extra_size(cb, bos, nr_bos) > limit ||
       cb->used + ndw > max_dw) {
      FLUSH_BATCH(vmesa);
      veriteSubmit(vmesa);
   }

   return verite_cmdbuf_extra_size(cb, bos, nr_bos) <= limit;
}

/**
 * Flush everything queued so far to the kernel.
 */
void
veriteFlushCmdBuf( veriteContextPtr vmesa )
{
   FLUSH_BATCH(vmesa);
   veriteSubmit(vmesa);
}

/**
 * Submit at the end of a frame and wait for the previous frame, so the
 * application can not queue up an unbounded number of frames.
 */
void
veriteFlushFrame( veriteContextPtr vmesa )
{
   struct verite_bo **bo = &vmesa->throttle_bo[vmesa->frame & 1];
   struct verite_bo *prev = vmesa->throttle_bo[(vmesa->frame + 1) & 1];

   FLUSH_BATCH(vmesa);

   if (vmesa->cmdbuf.used) {
      if (!*bo)
         *bo = verite_bo_create(&vmesa->veriteScreen->bom, 4096,
                                VERITE_GEM_DOMAIN_VRAM);
      if (*bo)
         verite_cmdbuf_add_bo(&vmesa->cmdbuf, *bo, VERITE_SUBMIT_BO_READ);
      veriteSubmit(vmesa);
      vmesa->frame++;
   }

   if (prev && !(VERITE_DEBUG & DEBUG_NOWAIT))
      verite_bo_wait(prev, 0);
}

/**
 * Prepare a buffer object for CPU access: queued commands using it are
 * submitted and the engine finishes with it.
 */
void
veriteWaitBo( veriteContextPtr vmesa, struct verite_bo *bo, GLboolean write )
{
   if (!bo)
      return;

   if (verite_cmdbuf_references(&vmesa->cmdbuf, bo))
      veriteFlushCmdBuf(vmesa);

   verite_bo_wait(bo, write ? 0 : VERITE_GEM_WAIT_READ);
}

void
veriteWaitRenderbuffer( veriteContextPtr vmesa, struct verite_renderbuffer *rb,
                        GLbitfield mode )
{
   veriteWaitBo(vmesa, rb->bo, (mode & GL_MAP_WRITE_BIT) != 0);
}

GLuint
veriteRenderFormat( GLuint cpp )
{
   return cpp == 2 ? VERITE_FMT_RGB565 : VERITE_FMT_ARGB8888;
}

/* Plane mask of the enabled RGBA channels, replicated to 32 bits */
GLuint
veriteColorPlaneMask( GLuint cpp, GLuint mask )
{
   GLuint m = 0;

   if (cpp == 2) {
      if (mask & 0x1) m |= 0xf800;
      if (mask & 0x2) m |= 0x07e0;
      if (mask & 0x4) m |= 0x001f;
      return m | m << 16;
   }

   if (mask & 0x1) m |= 0x00ff0000;
   if (mask & 0x2) m |= 0x0000ff00;
   if (mask & 0x4) m |= 0x000000ff;
   if (mask & 0x8) m |= 0xff000000;
   return m;
}

GLuint
veritePackColor( GLuint cpp, const GLubyte c[4] )
{
   if (cpp == 2)
      return ((c[0] & 0xf8) << 8) | ((c[1] & 0xfc) << 3) | (c[2] >> 3);
   return ((GLuint) c[3] << 24) | (c[0] << 16) | (c[1] << 8) | c[2];
}

/* Surfaces the engine can address, see the kernel checks */
GLboolean
veriteSurfaceOk( const struct verite_renderbuffer *rb )
{
   return rb->bo && (rb->cpp == 2 || rb->cpp == 4) &&
	  verite_pitch_ok(rb->pitch) && rb->offset % 4 == 0 &&
	  rb->base.Base.Width * rb->cpp <= rb->pitch &&
	  rb->base.Base.Width <= VERITE_MAX_DIM &&
	  rb->base.Base.Height <= VERITE_MAX_DIM;
}

/**
 * Screen to screen copy between two surfaces of cpp bytes per pixel,
 * coordinates are top to bottom.
 */
GLboolean
veriteBlitBo( veriteContextPtr vmesa, GLuint cpp,
              struct verite_bo *src, GLuint src_offset, GLuint src_pitch,
              GLint srcx, GLint srcy,
              struct verite_bo *dst, GLuint dst_offset, GLuint dst_pitch,
              GLint dstx, GLint dsty, GLsizei width, GLsizei height )
{
   struct drm_verite_pkt_blit *blit;
   struct verite_bo *bos[2] = { src, dst };

   if (width <= 0 || height <= 0)
      return GL_TRUE;

   if (!src || !dst || !verite_pitch_ok(src_pitch) ||
       !verite_pitch_ok(dst_pitch) || src_offset % 4 || dst_offset % 4 ||
       srcx < 0 || srcy < 0 || dstx < 0 || dsty < 0 ||
       srcx + width > VERITE_MAX_DIM || dstx + width > VERITE_MAX_DIM ||
       srcy + height > VERITE_MAX_DIM || dsty + height > VERITE_MAX_DIM ||
       (GLuint) (srcx + width) * cpp > src_pitch ||
       (GLuint) (dstx + width) * cpp > dst_pitch)
      return GL_FALSE;

   FLUSH_BATCH(vmesa);

   if (!veriteReserveBatch(vmesa, bos, 2, 1 + sizeof(*blit) / 4))
      return GL_FALSE;

   blit = (struct drm_verite_pkt_blit *)
      verite_cmdbuf_packet(&vmesa->cmdbuf, VERITE_PKT_BLIT, sizeof(*blit) / 4);
   if (!blit)
      return GL_FALSE;

   blit->src_bo = verite_cmdbuf_add_bo(&vmesa->cmdbuf, src,
                                       VERITE_SUBMIT_BO_READ);
   blit->src_offset = src_offset;
   blit->src_pitch = src_pitch;
   blit->dst_bo = verite_cmdbuf_add_bo(&vmesa->cmdbuf, dst,
                                       VERITE_SUBMIT_BO_WRITE);
   blit->dst_offset = dst_offset;
   blit->dst_pitch = dst_pitch;
   blit->cpp = cpp;
   blit->src_x = srcx;
   blit->src_y = srcy;
   blit->dst_x = dstx;
   blit->dst_y = dsty;
   blit->width = width;
   blit->height = height;
   return GL_TRUE;
}

/* Copy between two renderbuffers of the same format, buffer coordinates */
GLboolean
veriteBlit( veriteContextPtr vmesa,
            struct verite_renderbuffer *src, GLint srcx, GLint srcy,
            struct verite_renderbuffer *dst, GLint dstx, GLint dsty,
            GLsizei width, GLsizei height )
{
   if (!veriteSurfaceOk(src) || !veriteSurfaceOk(dst) || src->cpp != dst->cpp ||
       src->base.Base.Format != dst->base.Base.Format)
      return GL_FALSE;

   return veriteBlitBo(vmesa, dst->cpp,
                       src->bo, src->offset, src->pitch, srcx, srcy,
                       dst->bo, dst->offset, dst->pitch, dstx, dsty,
                       width, height);
}

static GLboolean
veriteClearBuffer( veriteContextPtr vmesa, struct verite_renderbuffer *rb,
                   GLint x, GLint y, GLint w, GLint h, GLuint value )
{
   struct drm_verite_pkt_clear *clear;

   if (!veriteSurfaceOk(rb))
      return GL_FALSE;

   FLUSH_BATCH(vmesa);

   if (!veriteReserveBatch(vmesa, &rb->bo, 1, 1 + sizeof(*clear) / 4))
      return GL_FALSE;

   clear = (struct drm_verite_pkt_clear *)
      verite_cmdbuf_packet(&vmesa->cmdbuf, VERITE_PKT_CLEAR, sizeof(*clear) / 4);
   if (!clear)
      return GL_FALSE;

   clear->bo = verite_cmdbuf_add_bo(&vmesa->cmdbuf, rb->bo,
                                    VERITE_SUBMIT_BO_WRITE);
   clear->offset = rb->offset;
   clear->pitch = rb->pitch;
   clear->cpp = rb->cpp;
   clear->x = x;
   clear->y = y;
   clear->width = w;
   clear->height = h;
   clear->value = value;
   return GL_TRUE;
}

/**
 * Clear through the pixel engine with a quad, for colour masks the fill
 * engine does not have: copy with the plane mask, depth written always.
 */
static GLboolean
veriteClearQuad( veriteContextPtr vmesa, struct verite_renderbuffer *rb,
                 struct verite_renderbuffer *drb,
                 GLint x, GLint y, GLint w, GLint h,
                 const GLubyte color[4], GLuint pmask, GLuint depth )
{
   const GLuint geom = drb ? VERITE_GEOM_XYZ : VERITE_GEOM_XY;
   const GLuint vw = 4 + 2 + (drb ? 1 : 0);
   struct verite_cmdbuf *cb = &vmesa->cmdbuf;
   struct drm_verite_pkt_context *c;
   struct drm_verite_pkt_scissor *sc;
   struct verite_bo *bos[2] = { rb->bo, drb ? drb->bo : NULL };
   const GLfloat x1 = x - 1.0f, y1 = y - 1.0f;
   const GLfloat x2 = x + w + 1.0f, y2 = y + h + 1.0f;
   const GLfloat xy[4][2] = { { x1, y1 }, { x2, y1 }, { x2, y2 }, { x1, y2 } };
   uint32_t *p;
   unsigned i;

   if (!veriteSurfaceOk(rb) || (drb && !veriteSurfaceOk(drb)))
      return GL_FALSE;

   FLUSH_BATCH(vmesa);

   if (!veriteReserveBatch(vmesa, bos, drb ? 2 : 1,
                           (1 + sizeof(*c) / 4) + (1 + sizeof(*sc) / 4) +
                           2 + 4 * vw))
      return GL_FALSE;

   c = (struct drm_verite_pkt_context *)
      verite_cmdbuf_packet(cb, VERITE_PKT_CONTEXT, sizeof(*c) / 4);
   if (!c)
      return GL_FALSE;
   memset(c, 0, sizeof(*c));
   c->color_bo = verite_cmdbuf_add_bo(cb, rb->bo, VERITE_SUBMIT_BO_READ |
                                      VERITE_SUBMIT_BO_WRITE);
   c->color_offset = rb->offset;
   c->color_pitch = rb->pitch;
   c->color_format = veriteRenderFormat(rb->cpp);
   if (drb) {
      c->depth_bo = verite_cmdbuf_add_bo(cb, drb->bo, VERITE_SUBMIT_BO_READ |
                                         VERITE_SUBMIT_BO_WRITE);
      c->depth_offset = drb->offset;
      c->depth_pitch = drb->pitch;
   } else {
      c->depth_bo = VERITE_NO_BO;
   }
   c->width = rb->base.Base.Width;
   c->height = rb->base.Base.Height;
   c->dst_mode = VERITE_ALU_COPY << VERITE_DST_ALU_SHIFT |
                 VERITE_Z_ALWAYS << VERITE_DST_ZMODE_SHIFT |
                 (drb ? VERITE_DST_ZWRITE : 0);
   c->pmask = pmask;
   c->fg_color = 0;

   sc = (struct drm_verite_pkt_scissor *)
      verite_cmdbuf_packet(cb, VERITE_PKT_SCISSOR, sizeof(*sc) / 4);
   if (!sc)
      return GL_FALSE;
   sc->x1 = x;
   sc->y1 = y;
   sc->x2 = x + w;
   sc->y2 = y + h;

   p = verite_cmdbuf_packet(cb, VERITE_PKT_FAN, 1 + 4 * vw);
   if (!p)
      return GL_FALSE;
   *p++ = VERITE_VTX_FMT(geom, VERITE_ATTR_KA);
   for (i = 0; i < 4; i++) {
      GLfloat *f = (GLfloat *) p;

      f[0] = color[0];
      f[1] = color[3];
      f[2] = color[1];
      f[3] = color[2];
      f[4] = xy[i][0];
      f[5] = xy[i][1];
      if (drb)
	 f[6] = depth;
      p += vw;
   }

   /* The next primitive brings back the GL state */
   vmesa->dirty |= VERITE_UPLOAD_ALL;
   return GL_TRUE;
}

/* ================================================================
 * Buffer clear
 */

static void veriteDDClear( struct gl_context *ctx, GLbitfield mask )
{
   veriteContextPtr vmesa = VERITE_CONTEXT( ctx );
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct verite_renderbuffer *drb = vmesa->depth_rb;
   GLuint depth = 0;
   GLint cx, cy, cw, ch;
   GLuint i;

   if ( VERITE_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "veriteDDClear\n");
   }

   veritePrepareRender( vmesa );
   FLUSH_BATCH( vmesa );

   if (!_mesa_is_winsys_fbo(fb) || (vmesa->Fallback & VERITE_FALLBACK_DISABLE)) {
      _swrast_Clear( ctx, mask );
      return;
   }

   cx = fb->_Xmin;
   cy = fb->_Ymin;
   cw = fb->_Xmax - cx;
   ch = fb->_Ymax - cy;
   if (cw <= 0 || ch <= 0)
      return;

   /* Flip top to bottom */
   cy = fb->Height - cy - ch;

   /* Depth writes masked off leave the depth buffer alone */
   if ((mask & BUFFER_BIT_DEPTH) && !ctx->Depth.Mask)
      mask &= ~BUFFER_BIT_DEPTH;
   if (!drb || !drb->bo)
      drb = NULL;
   if (drb)
      depth = (GLuint) (CLAMP(ctx->Depth.Clear, 0.0, 1.0) * 65535.0 + 0.5);

   for (i = 0; i < fb->_NumColorDrawBuffers; i++) {
      gl_buffer_index idx = fb->_ColorDrawBufferIndexes[i];
      struct gl_renderbuffer *rb = fb->_ColorDrawBuffers[i];
      struct verite_renderbuffer *vrb;
      const GLfloat *c = ctx->Color.ClearColor.f;
      GLuint pmask, full;
      GLubyte ub[4];
      int j;

      if (idx == BUFFER_NONE || !rb || !(mask & BITFIELD_BIT(idx)))
         continue;

      vrb = verite_renderbuffer(rb);
      if (rb->ClassID != VERITE_RB_CLASS || !vrb->bo)
         continue;

      for (j = 0; j < 4; j++)
         UNCLAMPED_FLOAT_TO_UBYTE(ub[j], c[j]);

      pmask = veriteColorPlaneMask(vrb->cpp, GET_COLORMASK(ctx->Color.ColorMask, i));
      full = veriteColorPlaneMask(vrb->cpp, 0xf);

      if (pmask == 0) {
         mask &= ~BITFIELD_BIT(idx);
         continue;
      }

      /* Always clear through the pixel engine quad: the fill engine
       * (veriteClearBuffer) hard-deadlocks the memory controller under
       * active scanout, the pixel engine does not.  The quad clears colour
       * and, in the same pass, depth. */
      if (veriteClearQuad(vmesa, vrb,
                          (mask & BUFFER_BIT_DEPTH) ? drb : NULL,
                          cx, cy, cw, ch, ub, pmask, depth)) {
         if ((mask & BUFFER_BIT_DEPTH) && drb)
            mask &= ~BUFFER_BIT_DEPTH;
         mask &= ~BITFIELD_BIT(idx);
         if (idx == BUFFER_FRONT_LEFT)
            vmesa->front_buffer_dirty = GL_TRUE;
      }
   }

   /* A depth-only clear (no colour quad cleared it) has no pixel-engine
    * target here; the fill engine would wedge under scanout, so let swrast
    * handle that rare case below. */

   if (mask)
      _swrast_Clear( ctx, mask );
}

static void
veriteFinish( struct gl_context *ctx )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);

   ctx->Driver.Flush(ctx, 0);

   if (vmesa->sync_bo)
      verite_bo_wait(vmesa->sync_bo, 0);
}

static void
veriteFlush( struct gl_context *ctx, unsigned gallium_flush_flags )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   __DRIcontext *driContext = vmesa->driContext;

   veriteFlushCmdBuf( vmesa );

   /* Teardown binds the context without a drawable */
   if (vmesa->front_buffer_dirty && ctx->DrawBuffer &&
       _mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      __DRIscreen *const screen = vmesa->veriteScreen->driScreen;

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

/* Window system colour buffer of the engine, NULL otherwise */
static struct verite_renderbuffer *
veriteColorRb( struct gl_renderbuffer *rb )
{
   if (!rb || rb->ClassID != VERITE_RB_CLASS || !verite_renderbuffer(rb)->bo)
      return NULL;
   return verite_renderbuffer(rb);
}

/**
 * CopyPixels with the blitter, without zoom, pixel transfer or per
 * fragment operations.
 */
static GLboolean
veriteTryCopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
                     GLsizei width, GLsizei height,
                     GLint dstx, GLint dsty, GLenum type )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct gl_framebuffer *read_fb = ctx->ReadBuffer;
   struct verite_renderbuffer *src, *dst;
   GLint orig_dstx, orig_dsty, orig_srcx, orig_srcy;

   if (type != GL_COLOR ||
       !_mesa_is_winsys_fbo(fb) || !_mesa_is_winsys_fbo(read_fb) ||
       fb->_NumColorDrawBuffers != 1 ||
       ctx->_ImageTransferState ||
       ctx->Depth.Test || _mesa_stencil_is_enabled(ctx) ||
       ctx->Fog.Enabled || ctx->Texture._MaxEnabledTexImageUnit != -1 ||
       ctx->Color.AlphaEnabled || ctx->Color.BlendEnabled ||
       ctx->Color.ColorLogicOpEnabled ||
       ctx->FragmentProgram._Current ||
       GET_COLORMASK(ctx->Color.ColorMask, 0) != 0xf ||
       ctx->Pixel.ZoomX != 1.0F || ctx->Pixel.ZoomY != 1.0F)
      return GL_FALSE;

   dst = veriteColorRb(fb->_ColorDrawBuffers[0]);
   src = veriteColorRb(read_fb->_ColorReadBuffer);
   if (!src || !dst)
      return GL_FALSE;

   veritePrepareRender( vmesa );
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
   if (!veriteBlit( vmesa, src, srcx, read_fb->Height - srcy - height,
                    dst, dstx, fb->Height - dsty - height, width, height ))
      return GL_FALSE;

   if (_mesa_is_front_buffer_drawing(fb))
      vmesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

static void
veriteCopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
                  GLsizei width, GLsizei height,
                  GLint dstx, GLint dsty, GLenum type )
{
   if (!veriteTryCopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type ))
      _swrast_CopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type );
}

/**
 * glBlitFramebuffer between window system colour buffers without scaling
 * or mirroring, e.g. back to front copies; the rest in software.
 */
static void
veriteBlitFramebuffer( struct gl_context *ctx,
                       struct gl_framebuffer *readFb,
                       struct gl_framebuffer *drawFb,
                       GLint srcX0, GLint srcY0, GLint srcX1, GLint srcY1,
                       GLint dstX0, GLint dstY0, GLint dstX1, GLint dstY1,
                       GLbitfield mask, GLenum filter )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   GLint sx0 = srcX0, sy0 = srcY0, sx1 = srcX1, sy1 = srcY1;
   GLint dx0 = dstX0, dy0 = dstY0, dx1 = dstX1, dy1 = dstY1;

   if ((mask & GL_COLOR_BUFFER_BIT) &&
       _mesa_is_winsys_fbo(readFb) && _mesa_is_winsys_fbo(drawFb) &&
       drawFb->_NumColorDrawBuffers == 1 &&
       _mesa_check_conditional_render(ctx)) {
      struct verite_renderbuffer *src = veriteColorRb(readFb->_ColorReadBuffer);
      struct verite_renderbuffer *dst = veriteColorRb(drawFb->_ColorDrawBuffers[0]);

      veritePrepareRender( vmesa );

      if (!_mesa_clip_blit(ctx, readFb, drawFb, &sx0, &sy0, &sx1, &sy1,
                           &dx0, &dy0, &dx1, &dy1)) {
         mask &= ~GL_COLOR_BUFFER_BIT;
      } else if (src && dst &&
                 sx1 - sx0 == dx1 - dx0 && sy1 - sy0 == dy1 - dy0 &&
                 sx0 < sx1 && sy0 < sy1 && dx0 < dx1 && dy0 < dy1 &&
                 veriteBlit(vmesa, src, sx0, readFb->Height - sy1,
                            dst, dx0, drawFb->Height - dy1,
                            dx1 - dx0, dy1 - dy0)) {
         mask &= ~GL_COLOR_BUFFER_BIT;
         if (_mesa_is_front_buffer_drawing(drawFb))
            vmesa->front_buffer_dirty = GL_TRUE;
      }
   }

   if (mask)
      _swrast_BlitFramebuffer(ctx, readFb, drawFb, srcX0, srcY0, srcX1, srcY1,
                              dstX0, dstY0, dstX1, dstY1, mask, filter);
}

void veriteInitIoctlFuncs( struct dd_function_table *functions )
{
   functions->Clear = veriteDDClear;
   functions->Flush = veriteFlush;
   functions->Finish = veriteFinish;
   functions->CopyPixels = veriteCopyPixels;
   functions->BlitFramebuffer = veriteBlitFramebuffer;
}
