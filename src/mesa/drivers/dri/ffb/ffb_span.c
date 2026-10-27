/*
 *
 * GLX Hardware Device Driver for Sun Creator/Creator3D
 * Copyright (C) 2000 David S. Miller
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * DAVID MILLER, OR ANY OTHER CONTRIBUTORS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE
 * OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 *
 *    David S. Miller <davem@redhat.com>
 */

#include <stdlib.h>
#include <string.h>

#include "main/mtypes.h"
#include "main/formats.h"
#include "main/renderbuffer.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "swrast/swrast.h"
#include "swrast/s_renderbuffer.h"
#include "util/u_memory.h"

#include "drm-uapi/ffb_drm.h"
#include "ffb_context.h"
#include "ffb_span.h"

#define FFB_RB_CLASS 0x66666272	/* "ffbr" */

bool
ffb_is_ffb_renderbuffer(const struct gl_renderbuffer *rb)
{
   return rb->ClassID == FFB_RB_CLASS;
}

static bool
ffb_is_depth(const struct ffb_renderbuffer *frb)
{
   return frb->base.Base._BaseFormat == GL_DEPTH_COMPONENT;
}

/*
 * Plane C words carry Z in bits 0-27 and Y in 28-31.  Mesa sees 24 bit Z
 * (GL_DEPTH_BITS), the low 4 bits go to zlow when given.
 */
static void
ffb_from_hw(const struct ffb_renderbuffer *frb, const uint32_t *src,
            uint8_t *dst, uint8_t *zlow, size_t n)
{
   uint32_t *d = (uint32_t *) dst;
   size_t i;

   if (frb->cpp == 1) {
      for (i = 0; i < n; i++)
         dst[i] = src[i] >> 28;
   } else if (ffb_is_depth(frb)) {
      for (i = 0; i < n; i++)
         d[i] = (src[i] & 0x0fffffff) >> 4;
      if (zlow)
         for (i = 0; i < n; i++)
            zlow[i] = src[i] & 0xf;
   } else if (d != src) {
      memcpy(d, src, n * 4);
   }
}

static void
ffb_free_shadow(struct ffb_renderbuffer *frb)
{
   free(frb->shadow);
   free(frb->orig);
   free(frb->zlow);
   frb->zlow = NULL;
   frb->shadow = NULL;
   frb->orig = NULL;
   frb->shadow_w = frb->shadow_h = 0;
   frb->shadow_dirty = false;
}

/*
 * After a hardware clear: buffers cleared as a whole hold the clear value
 * until the hardware draws again (hw_gen).  Front buffers are excluded,
 * the X server draws into them.
 */
void
ffb_clear_known(ffbContextPtr fmesa, struct gl_framebuffer *fb,
                unsigned color_wb, unsigned depth_wb, bool stencil,
                bool whole, uint32_t color, uint32_t depth, uint8_t sval)
{
   const struct gl_renderbuffer *back = fb->Attachment[BUFFER_BACK_LEFT].Renderbuffer;
   unsigned i;

   for (i = 0; i < 2; i++) {
      struct ffb_renderbuffer *frb = fmesa->color_rb[i];

      if (!frb || !(color_wb & (i ? FFB_FBC_WB_B : FFB_FBC_WB_A)))
         continue;
      frb->clear_known = whole && &frb->base.Base == back &&
                         (fmesa->pmask & 0x00ffffff) == 0x00ffffff;
      frb->clear_gen = fmesa->hw_gen;
      frb->clear_value = color;
   }
   if (fmesa->depth_rb && depth_wb) {
      fmesa->depth_rb->clear_known = whole;
      fmesa->depth_rb->clear_gen = fmesa->hw_gen;
      fmesa->depth_rb->clear_value = depth;
   }
   if (fmesa->stencil_rb && stencil) {
      fmesa->stencil_rb->clear_known = whole;
      fmesa->stencil_rb->clear_gen = fmesa->hw_gen;
      fmesa->stencil_rb->clear_value = sval;
   }
}

static bool
ffb_contents_known(const ffbContextPtr fmesa, const struct ffb_renderbuffer *frb)
{
   return frb->clear_known && frb->clear_gen == fmesa->hw_gen;
}

static void
ffb_fill(const struct ffb_renderbuffer *frb, uint8_t *dst, size_t n, uint32_t v)
{
   uint32_t *p = (uint32_t *) dst;
   size_t i;

   if (frb->cpp == 1) {
      memset(dst, v, n);
      return;
   }
   if (ffb_is_depth(frb))
      v = (v & 0x0fffffff) >> 4;
   for (i = 0; i < n; i++)
      p[i] = v;
}

/* Write the bounding box of the software changes back to the plane */
static void
ffb_writeback(struct ffb_renderbuffer *frb)
{
   const unsigned w = frb->shadow_w, h = frb->shadow_h, cpp = frb->cpp;
   /* the X byte: window IDs of color planes, unused in Z24X8 */
   const uint32_t mask = 0x00ffffff;
   const bool depth = ffb_is_depth(frb);
   unsigned x0 = w, x1 = 0, y0 = h, y1 = 0, x, y;

   if (!frb->shadow || !frb->shadow_dirty || !frb->bo)
      return;
   frb->shadow_dirty = false;

   for (y = 0; y < h; y++) {
      const uint8_t *sr = frb->shadow + (size_t) y * w * cpp;
      const uint8_t *or = frb->orig + (size_t) y * w * cpp;

      if (cpp == 1) {
         for (x = 0; x < w; x++) {
            if (sr[x] != or[x]) {
               if (x < x0) x0 = x;
               if (x > x1) x1 = x;
               if (y < y0) y0 = y;
               y1 = y;
            }
         }
      } else {
         const uint32_t *s = (const uint32_t *) sr, *o = (const uint32_t *) or;

         for (x = 0; x < w; x++) {
            if ((s[x] ^ o[x]) & mask) {
               if (x < x0) x0 = x;
               if (x > x1) x1 = x;
               if (y < y0) y0 = y;
               y1 = y;
            }
         }
      }
   }
   if (y0 > y1)
      return;
   frb->clear_known = false;

   if (depth || cpp == 1) {
      const unsigned bw = x1 - x0 + 1, bh = y1 - y0 + 1;
      uint32_t *raw = malloc((size_t) bw * bh * sizeof(uint32_t));

      if (!raw)
         return;
      for (y = 0; y < bh; y++) {
         const size_t o = (size_t) (y0 + y) * w + x0;
         const uint8_t *row = frb->shadow + o * cpp;
         const uint32_t *orow = (const uint32_t *) (frb->orig + o * cpp);

         for (x = 0; x < bw; x++) {
            uint32_t z;

            if (cpp == 1) {
               raw[(size_t) y * bw + x] = (uint32_t) row[x] << 28;
               continue;
            }
            /* unchanged Z keeps its low bits, software Z replicates the
             * top ones so the range ends at 0x0fffffff
             */
            z = ((const uint32_t *) row)[x] & 0x00ffffff;
            if (z != (orow[x] & 0x00ffffff))
               frb->zlow[o + x] = z >> 20;
            raw[(size_t) y * bw + x] = z << 4 | frb->zlow[o + x];
         }
      }
      ffb_bo_pixels(frb->bo, FFB_PIXELS_WRITE, cpp == 1 ? FFB_PIXELS_STENCIL : 0,
                    x0, y0, bw, bh, raw, bw * 4);
      free(raw);
   } else {
      ffb_bo_pixels(frb->bo, FFB_PIXELS_WRITE, 0, x0, y0, x1 - x0 + 1,
                    y1 - y0 + 1, frb->shadow + ((size_t) y0 * w + x0) * 4, w * 4);
   }

   for (y = y0; y <= y1; y++)
      memcpy(frb->orig + (size_t) y * w * cpp, frb->shadow + (size_t) y * w * cpp,
             (size_t) w * cpp);
}

static void
ffbDeleteRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
   struct ffb_renderbuffer *frb = ffb_renderbuffer(rb);

   ffb_free_shadow(frb);
   free(frb->tmp);
   ffb_bo_reference(&frb->bo, NULL);
   _mesa_delete_renderbuffer(ctx, rb);
}

/* Window renderbuffers are sized by the window system */
static GLboolean
ffbAllocWindowStorage(struct gl_context *ctx, struct gl_renderbuffer *rb,
                      GLenum internalFormat, GLuint width, GLuint height)
{
   rb->Width = width;
   rb->Height = height;
   rb->InternalFormat = internalFormat;
   return GL_TRUE;
}

struct ffb_renderbuffer *
ffb_create_renderbuffer(mesa_format format, __DRIdrawable *dPriv)
{
   struct ffb_renderbuffer *frb = CALLOC_STRUCT(ffb_renderbuffer);
   struct gl_renderbuffer *rb;

   if (!frb)
      return NULL;

   rb = &frb->base.Base;
   _mesa_init_renderbuffer(rb, 0);
   rb->ClassID = FFB_RB_CLASS;
   rb->Format = format;
   rb->_BaseFormat = _mesa_get_format_base_format(format);
   rb->InternalFormat = _mesa_get_format_base_format(format);
   rb->Delete = ffbDeleteRenderbuffer;
   rb->AllocStorage = ffbAllocWindowStorage;

   frb->dPriv = dPriv;
   frb->cpp = _mesa_get_format_bytes(format);
   return frb;
}

/* Read a rectangle into dst, stride in pixels */
static bool
ffb_read(struct ffb_renderbuffer *frb, unsigned x, unsigned y, unsigned w,
         unsigned h, uint8_t *dst, uint8_t *zlow, unsigned stride)
{
   uint32_t *raw = (uint32_t *) dst;
   unsigned row, rstride = stride;

   /* Y bytes are extracted from whole plane C words */
   if (frb->cpp == 1) {
      raw = malloc((size_t) w * h * sizeof(uint32_t));
      if (!raw)
         return false;
      rstride = w;
   }
   if (ffb_bo_pixels(frb->bo, FFB_PIXELS_READ, 0, x, y, w, h, raw, rstride * 4)) {
      if (raw != (uint32_t *) dst)
         free(raw);
      return false;
   }
   for (row = 0; row < h; row++)
      ffb_from_hw(frb, raw + (size_t) row * rstride,
                  dst + (size_t) row * stride * frb->cpp,
                  zlow ? zlow + (size_t) row * stride : NULL, w);
   if (raw != (uint32_t *) dst)
      free(raw);
   return true;
}

static void
ffbMapRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb,
                   GLuint x, GLuint y, GLuint w, GLuint h,
                   GLbitfield mode, GLubyte **out_map, GLint *out_stride,
                   bool flip_y)
{
   ffbContextPtr fmesa = FFB_CONTEXT(ctx);
   struct ffb_renderbuffer *frb = ffb_renderbuffer(rb);
   const unsigned W = rb->Width, H = rb->Height, cpp = frb->cpp;
   GLubyte *map;

   if (rb->ClassID != FFB_RB_CLASS) {
      _swrast_map_soft_renderbuffer(ctx, rb, x, y, w, h, mode,
                                    out_map, out_stride, flip_y);
      return;
   }

   /* driver does not support GL_FRAMEBUFFER_FLIP_Y_MESA */
   assert((rb->Name == 0) == flip_y);

   *out_map = NULL;
   *out_stride = 0;
   if (!W || !H || !w || !h)
      return;

   /* Without a view from the window system the buffer is software only */
   if (!frb->bo) {
      if (frb->shadow && (frb->shadow_w != W || frb->shadow_h != H))
         ffb_free_shadow(frb);
      if (!frb->shadow) {
         frb->shadow = calloc((size_t) W * H, cpp);
         if (!frb->shadow)
            return;
         frb->shadow_w = W;
         frb->shadow_h = H;
      }
      *out_map = frb->shadow + ((size_t) (H - 1 - y) * W + x) * cpp;
      *out_stride = -(GLint) (W * cpp);
      return;
   }

   /* Hardware rendering has to reach the plane first */
   ffbFlushCmdBuf(fmesa);

   /* Software only contents before the view arrived are dropped */
   if (frb->shadow && !frb->orig)
      ffb_free_shadow(frb);
   if (frb->shadow && (frb->shadow_w != W || frb->shadow_h != H)) {
      ffb_writeback(frb);
      ffb_free_shadow(frb);
   }

   /* Small reads do not need a copy of the whole buffer */
   if (!frb->shadow && !(mode & GL_MAP_WRITE_BIT) &&
       (uint64_t) w * h * 2 < (uint64_t) W * H) {
      free(frb->tmp);
      frb->tmp = malloc((size_t) w * h * cpp);
      if (frb->tmp && ffb_contents_known(fmesa, frb))
         ffb_fill(frb, frb->tmp, (size_t) w * h, frb->clear_value);
      else if (!frb->tmp || !ffb_read(frb, x, H - y - h, w, h, frb->tmp, NULL, w))
         return;
      *out_map = frb->tmp + (size_t) (h - 1) * w * cpp;
      *out_stride = -(GLint) (w * cpp);
      return;
   }

   if (!frb->shadow) {
      frb->shadow = malloc((size_t) W * H * cpp);
      frb->orig = malloc((size_t) W * H * cpp);
      if (ffb_is_depth(frb))
         frb->zlow = malloc((size_t) W * H);
      /* a cleared buffer is not read back */
      if (frb->shadow && frb->orig && (frb->zlow || !ffb_is_depth(frb)) &&
          ffb_contents_known(fmesa, frb)) {
         ffb_fill(frb, frb->orig, (size_t) W * H, frb->clear_value);
         if (frb->zlow)
            memset(frb->zlow, frb->clear_value & 0xf, (size_t) W * H);
      } else if (!frb->shadow || !frb->orig || (ffb_is_depth(frb) && !frb->zlow) ||
                 !ffb_read(frb, 0, 0, W, H, frb->orig, frb->zlow, W)) {
         ffb_free_shadow(frb);
         return;
      }
      memcpy(frb->shadow, frb->orig, (size_t) W * H * cpp);
      frb->shadow_w = W;
      frb->shadow_h = H;
      fmesa->have_shadows = GL_TRUE;
   }

   if (mode & GL_MAP_WRITE_BIT)
      frb->shadow_dirty = true;

   /* Window system buffers are stored top to bottom */
   map = frb->shadow + ((size_t) (H - 1 - y) * W + x) * cpp;
   *out_map = map;
   *out_stride = -(GLint) (W * cpp);
}

static void
ffbUnmapRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
   struct ffb_renderbuffer *frb = ffb_renderbuffer(rb);

   if (rb->ClassID != FFB_RB_CLASS) {
      _swrast_unmap_soft_renderbuffer(ctx, rb);
      return;
   }

   /* The shadow stays until the hardware renders again */
   free(frb->tmp);
   frb->tmp = NULL;
}

void
ffbFlushShadows(ffbContextPtr fmesa, struct gl_framebuffer *fb)
{
   static const gl_buffer_index idx[] = {
      BUFFER_FRONT_LEFT, BUFFER_BACK_LEFT, BUFFER_DEPTH, BUFFER_STENCIL
   };
   unsigned i;

   if (!fb || !_mesa_is_winsys_fbo(fb))
      return;

   for (i = 0; i < ARRAY_SIZE(idx); i++) {
      struct gl_renderbuffer *rb = fb->Attachment[idx[i]].Renderbuffer;

      if (rb && rb->ClassID == FFB_RB_CLASS && ffb_renderbuffer(rb)->bo) {
         ffb_writeback(ffb_renderbuffer(rb));
         ffb_free_shadow(ffb_renderbuffer(rb));
      }
   }
}

/* Finish software rendering before the hardware touches the buffers */
void
ffbSyncSoftware(ffbContextPtr fmesa)
{
   struct gl_context *ctx = &fmesa->glCtx;

   if (fmesa->sw_active) {
      fmesa->sw_active = GL_FALSE;
      _swrast_render_finish(ctx);
   }
   if (fmesa->have_shadows) {
      fmesa->have_shadows = GL_FALSE;
      ffbFlushShadows(fmesa, ctx->DrawBuffer);
      if (ctx->ReadBuffer != ctx->DrawBuffer)
         ffbFlushShadows(fmesa, ctx->ReadBuffer);
   }
}

static void
ffbSpanRenderStart(struct gl_context *ctx)
{
   ffbFlushCmdBuf(FFB_CONTEXT(ctx));
   _swrast_span_render_start(ctx);
}

static void
ffbSpanRenderFinish(struct gl_context *ctx)
{
   ffbContextPtr fmesa = FFB_CONTEXT(ctx);

   _swrast_flush(ctx);
   _swrast_span_render_finish(ctx);

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer) &&
       _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
      fmesa->front_buffer_dirty = GL_TRUE;
}

void
ffbInitRenderbufferFuncs(struct dd_function_table *functions)
{
   functions->MapRenderbuffer = ffbMapRenderbuffer;
   functions->UnmapRenderbuffer = ffbUnmapRenderbuffer;
}

void
ffbDDInitSpanFuncs(struct gl_context *ctx)
{
   struct swrast_device_driver *swdd = _swrast_GetDeviceDriverReference(ctx);

   swdd->SpanRenderStart = ffbSpanRenderStart;
   swdd->SpanRenderFinish = ffbSpanRenderFinish;
}
