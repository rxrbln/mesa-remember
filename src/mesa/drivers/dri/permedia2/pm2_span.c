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
 * \file pm2_span.c
 * Renderbuffers and their CPU access by the software rasterizer.
 *
 * All buffers live in the unified video memory and are mapped through the
 * linear aperture without byte swapping: pixels are little-endian.  A depth
 * buffer with the stencil bit (15 bit depth, stencil in bit 15) is shown to
 * the software rasterizer as converted 16 bit depth and 8 bit stencil
 * copies: core Mesa scales integer depth by the visual's depth bits, which
 * must match the format of the depth renderbuffer.
 */

#include <stdlib.h>
#include <string.h>

#include "main/mtypes.h"
#include "main/formats.h"
#include "main/renderbuffer.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "swrast/swrast.h"
#include "swrast/s_context.h"
#include "swrast/s_renderbuffer.h"
#include "util/u_endian.h"
#include "util/u_memory.h"

#include "pm2_context.h"

#define PM2_RB_CLASS 0x706d3272	/* "pm2r" */


static void
pm2DeleteRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
   free(pm2_renderbuffer(rb)->map_buffer);
   pm2_bo_reference(&pm2_renderbuffer(rb)->bo, NULL);
   _mesa_delete_renderbuffer(ctx, rb);
}

/* Window renderbuffers are sized by the window system */
static GLboolean
pm2AllocWindowStorage(struct gl_context *ctx, struct gl_renderbuffer *rb,
                      GLenum internalFormat, GLuint width, GLuint height)
{
   rb->Width = width;
   rb->Height = height;
   rb->InternalFormat = internalFormat;
   return GL_TRUE;
}

struct pm2_renderbuffer *
pm2_create_renderbuffer(mesa_format format, __DRIdrawable *driDrawPriv)
{
   struct pm2_renderbuffer *prb = CALLOC_STRUCT(pm2_renderbuffer);
   struct gl_renderbuffer *rb;

   if (!prb)
      return NULL;

   rb = &prb->base.Base;
   _mesa_init_renderbuffer(rb, 0);
   rb->ClassID = PM2_RB_CLASS;
   rb->Format = format;
   rb->_BaseFormat = _mesa_get_format_base_format(format);
   rb->InternalFormat = _mesa_get_format_base_format(format);
   rb->Delete = pm2DeleteRenderbuffer;
   rb->AllocStorage = pm2AllocWindowStorage;

   prb->cpp = _mesa_get_format_bytes(format);
   prb->dPriv = driDrawPriv;
   return prb;
}

/* Bytes per pixel of the swrast copy */
static GLuint
pm2_view_bpp(const struct pm2_renderbuffer *prb)
{
   return prb->stencil_view ? 1 : prb->cpp;
}

/*
 * Convert between the buffer rows and the swrast copy.  A depth buffer
 * with the stencil bit is seen as 16 bit depth (bits 14-0 widened) and as
 * an 8 bit stencil buffer (bit 15); writes keep the other part.
 */
static void
pm2_convert_rows(struct pm2_renderbuffer *prb, GLubyte *buf, GLubyte *map,
                 GLboolean to_buffer)
{
   const GLuint stride = prb->map_w * pm2_view_bpp(prb);
   GLuint x, y;

   for (y = 0; y < prb->map_h; y++) {
      GLubyte *row = map + (size_t) (prb->map_y + y) * prb->pitch +
                     prb->map_x * prb->cpp;
      GLubyte *b = buf + (size_t) y * stride;

      for (x = 0; x < prb->map_w; x++) {
         if (prb->stencil || prb->stencil_view) {
            uint16_t p, v;

            memcpy(&p, row + 2 * x, 2);
            p = util_le16_to_cpu(p);
            if (prb->stencil_view) {
               if (to_buffer)
                  p = (p & 0x7fff) | ((b[x] & 1) << 15);
               else
                  b[x] = p >> 15;
            } else if (to_buffer) {
               memcpy(&v, b + 2 * x, 2);
               p = (p & 0x8000) | (v >> 1);
            } else {
               v = ((p & 0x7fff) << 1) | ((p & 0x7fff) >> 14);
               memcpy(b + 2 * x, &v, 2);
            }
            if (to_buffer) {
               p = util_cpu_to_le16(p);
               memcpy(row + 2 * x, &p, 2);
            }
         } else if (prb->cpp == 2) {
            uint16_t v;

            memcpy(&v, to_buffer ? b + 2 * x : row + 2 * x, 2);
            v = util_bswap16(v);
            memcpy(to_buffer ? row + 2 * x : b + 2 * x, &v, 2);
         } else {
            uint32_t v;

            memcpy(&v, to_buffer ? b + 4 * x : row + 4 * x, 4);
            v = util_bswap32(v);
            memcpy(to_buffer ? row + 4 * x : b + 4 * x, &v, 4);
         }
      }
   }
}

static void
pm2MapRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb,
                   GLuint x, GLuint y, GLuint w, GLuint h,
                   GLbitfield mode, GLubyte **out_map, GLint *out_stride,
                   bool flip_y)
{
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);
   struct pm2_renderbuffer *prb = pm2_renderbuffer(rb);
   GLubyte *map;
   GLint stride;

   if (rb->ClassID != PM2_RB_CLASS) {
      _swrast_map_soft_renderbuffer(ctx, rb, x, y, w, h, mode,
                                    out_map, out_stride, flip_y);
      return;
   }

   /* driver does not support GL_FRAMEBUFFER_FLIP_Y_MESA */
   assert((rb->Name == 0) == flip_y);

   *out_map = NULL;
   *out_stride = 0;

   if (!prb->bo || !w || !h)
      return;

   pm2WaitRenderbuffer(pm2, prb, mode);

   map = pm2_bo_map(prb->bo);
   if (!map)
      return;

   /* Window system buffers are stored top to bottom */
   if (prb->stencil || prb->stencil_view || UTIL_ARCH_BIG_ENDIAN) {
      const GLuint bpp = pm2_view_bpp(prb);

      prb->map_x = x;
      prb->map_y = (rb->Name == 0) ? rb->Height - y - h : y;
      prb->map_w = w;
      prb->map_h = h;
      prb->map_mode = mode;
      stride = w * bpp;
      prb->map_buffer = malloc((size_t) h * stride);
      if (!prb->map_buffer)
         return;
      pm2_convert_rows(prb, prb->map_buffer, map, GL_FALSE);

      map = prb->map_buffer;
      if (rb->Name == 0) {
         map += (size_t) stride * (h - 1);
         stride = -stride;
      }
      *out_map = map;
      *out_stride = stride;
      return;
   }

   stride = prb->pitch;
   if (rb->Name == 0) {
      map += (size_t) stride * (rb->Height - 1);
      stride = -stride;
   }
   map += x * prb->cpp;
   map += (GLint) y * stride;

   *out_map = map;
   *out_stride = stride;
}

static void
pm2UnmapRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
   struct pm2_renderbuffer *prb = pm2_renderbuffer(rb);

   if (rb->ClassID != PM2_RB_CLASS) {
      _swrast_unmap_soft_renderbuffer(ctx, rb);
      return;
   }

   if (!prb->map_buffer)
      return;

   if (prb->map_mode & GL_MAP_WRITE_BIT) {
      GLubyte *map = pm2_bo_map(prb->bo);

      if (map)
         pm2_convert_rows(prb, prb->map_buffer, map, GL_TRUE);
   }

   free(prb->map_buffer);
   prb->map_buffer = NULL;
}


static void
pm2SpanRenderStart(struct gl_context *ctx)
{
   pm2FlushCmdBuf(PM2_CONTEXT(ctx));
   _swrast_span_render_start(ctx);
}

static void
pm2SpanRenderFinish(struct gl_context *ctx)
{
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);

   _swrast_flush(ctx);
   _swrast_span_render_finish(ctx);

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer) &&
       _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
      pm2->front_buffer_dirty = GL_TRUE;
}


void
pm2InitRenderbufferFuncs(struct dd_function_table *functions)
{
   functions->MapRenderbuffer = pm2MapRenderbuffer;
   functions->UnmapRenderbuffer = pm2UnmapRenderbuffer;
}

void
pm2DDInitSpanFuncs(struct gl_context *ctx)
{
   struct swrast_device_driver *swdd = _swrast_GetDeviceDriverReference(ctx);

   swdd->SpanRenderStart = pm2SpanRenderStart;
   swdd->SpanRenderFinish = pm2SpanRenderFinish;
}
