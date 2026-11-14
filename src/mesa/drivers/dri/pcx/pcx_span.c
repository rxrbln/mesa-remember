/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pcx_span.c
 * CPU access to the colour buffers for software fallbacks and readback:
 * the open scene is rendered first (the PCX keeps nothing between
 * renders), the buffer mapped through its dma-buf after the render.
 * RGB565 / 8888 are little-endian in the display card's memory;
 * big-endian hosts get a byte swapped copy of the rows.
 */

#include <stdlib.h>
#include <string.h>

#include "main/mtypes.h"
#include "main/formats.h"
#include "main/renderbuffer.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "main/format_pack.h"
#include "swrast/swrast.h"
#include "swrast/s_context.h"
#include "swrast/s_renderbuffer.h"
#include "util/u_endian.h"
#include "util/u_math.h"
#include "util/u_memory.h"

#include "pcx_context.h"
#include "pcx_ioctl.h"
#include "pcx_span.h"

#define PCX_RB_CLASS 0x70637832	/* "pcx2" */

/* n bytes of 16 or 32 bit pixels */
static void
pcx_swap(void *dst, const void *src, size_t n, unsigned cpp)
{
   size_t i;

   if (cpp == 4) {
      uint32_t *d = dst;
      const uint32_t *s = src;

      for (i = 0; i < n / 4; i++)
         d[i] = util_bswap32(s[i]);
   } else {
      uint16_t *d = dst;
      const uint16_t *s = src;

      for (i = 0; i < n / 2; i++)
         d[i] = util_bswap16(s[i]);
   }
}

static void
pcxDeleteRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
   struct pcx_renderbuffer *prb = pcx_renderbuffer(rb);

   free(prb->swap);
   pcx_bo_reference(&prb->bo, NULL);
   _mesa_delete_renderbuffer(ctx, rb);
}

/* Window renderbuffers are sized by pcx_update_renderbuffers */
static GLboolean
pcxAllocWindowStorage(struct gl_context *ctx, struct gl_renderbuffer *rb,
                         GLenum internalFormat, GLuint width, GLuint height)
{
   rb->Width = width;
   rb->Height = height;
   rb->InternalFormat = internalFormat;
   return GL_TRUE;
}

struct pcx_renderbuffer *
pcx_create_renderbuffer(mesa_format format, __DRIdrawable *driDrawPriv)
{
   struct pcx_renderbuffer *prb = CALLOC_STRUCT(pcx_renderbuffer);
   struct gl_renderbuffer *rb;

   if (!prb)
      return NULL;

   rb = &prb->base.Base;
   _mesa_init_renderbuffer(rb, 0);
   rb->ClassID = PCX_RB_CLASS;
   rb->Format = format;
   rb->_BaseFormat = _mesa_get_format_base_format(format);
   rb->InternalFormat = _mesa_get_format_base_format(format);
   rb->Delete = pcxDeleteRenderbuffer;
   rb->AllocStorage = pcxAllocWindowStorage;

   prb->cpp = _mesa_get_format_bytes(format);
   prb->dPriv = driDrawPriv;
   return prb;
}

/* one value over a whole swrast renderbuffer */
static void
soft_fill(struct gl_context *ctx, struct gl_renderbuffer *rb, const uint8_t *px)
{
   const unsigned bpp = _mesa_get_format_bytes(rb->Format);
   GLubyte *map, *row;
   GLint stride;
   unsigned x, y;

   _swrast_map_soft_renderbuffer(ctx, rb, 0, 0, rb->Width, rb->Height,
                                 GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT,
                                 &map, &stride, true);
   if (!map)
      return;
   for (y = 0; y < rb->Height; y++) {
      row = map + (ptrdiff_t) y * stride;
      if (bpp == 1) {
         memset(row, px[0], rb->Width);
         continue;
      }
      for (x = 0; x < rb->Width; x++)
         memcpy(row + x * bpp, px, bpp);
   }
   _swrast_unmap_soft_renderbuffer(ctx, rb);
}

/* performs the deferred whole depth / stencil clears of a window framebuffer */
void
pcx_soft_resolve(struct gl_context *ctx, struct gl_framebuffer *fb)
{
   struct pcx_framebuffer *pfb = (struct pcx_framebuffer *) fb;
   struct gl_renderbuffer *rb;
   uint8_t px[8];

   if (!fb || !_mesa_is_winsys_fbo(fb) || !(pfb->depth_pending || pfb->stencil_pending))
      return;
   rb = fb->Attachment[BUFFER_DEPTH].Renderbuffer;
   if (pfb->depth_pending && rb && rb->Width && rb->Height) {
      assert(_mesa_get_format_bytes(rb->Format) <= sizeof(px));
      _mesa_pack_float_z_row(rb->Format, 1, &pfb->depth_value, px);
      soft_fill(ctx, rb, px);
   }
   rb = fb->Attachment[BUFFER_STENCIL].Renderbuffer;
   if (pfb->stencil_pending && rb && rb->Width && rb->Height) {
      assert(_mesa_get_format_bytes(rb->Format) <= sizeof(px));
      _mesa_pack_ubyte_stencil_row(rb->Format, 1, &pfb->stencil_value, px);
      soft_fill(ctx, rb, px);
   }
   pfb->depth_pending = pfb->stencil_pending = false;
}

static void
pcxMapRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb,
                      GLuint x, GLuint y, GLuint w, GLuint h,
                      GLbitfield mode, GLubyte **out_map, GLint *out_stride,
                      bool flip_y)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   struct pcx_renderbuffer *prb = pcx_renderbuffer(rb);
   GLubyte *map;
   GLint stride;

   if (rb->ClassID != PCX_RB_CLASS) {
      for (unsigned i = 0; i < 2; i++) {
         struct gl_framebuffer *f = i ? ctx->ReadBuffer : ctx->DrawBuffer;

         if (f && (rb == f->Attachment[BUFFER_DEPTH].Renderbuffer ||
                   rb == f->Attachment[BUFFER_STENCIL].Renderbuffer))
            pcx_soft_resolve(ctx, f);
      }
      _swrast_map_soft_renderbuffer(ctx, rb, x, y, w, h, mode,
                                    out_map, out_stride, flip_y);
      return;
   }
   assert((rb->Name == 0) == flip_y);

   *out_map = NULL;
   *out_stride = 0;
   if (!prb->bo)
      return;

   pcxWaitRenderbuffer(pmesa, prb, mode);
   if (mode & GL_MAP_WRITE_BIT) {
      prb->undefined = false;
      if (prb == pmesa->draw_rb)
         pcxChainBreak(pmesa);
   }
   map = pcx_bo_map(prb->bo);
   if (!map)
      return;
   pcx_bo_cpu_sync(prb->bo, true, mode & GL_MAP_WRITE_BIT);
   prb->map_mode = mode;
   stride = prb->pitch;

   if (UTIL_ARCH_BIG_ENDIAN) {
      const unsigned row = rb->Name == 0 ? rb->Height - y - h : y;
      const size_t n = (size_t) h * stride;

      prb->swap = malloc(n);
      if (!prb->swap)
         return;
      pcx_swap(prb->swap, map + (size_t) row * stride, n, prb->cpp);
      prb->swap_row = row;
      prb->swap_rows = h;
      prb->swap_mode = mode;
      map = (GLubyte *) prb->swap;
      if (rb->Name == 0) {
         map += (size_t) stride * (h - 1);
         stride = -stride;
      }
      *out_map = map + x * prb->cpp;
      *out_stride = stride;
      return;
   }

   if (rb->Name == 0) {
      map += (size_t) stride * (rb->Height - 1);
      stride = -stride;
   }
   *out_map = map + x * prb->cpp + (GLint) y * stride;
   *out_stride = stride;
}

static void
pcxUnmapRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
   struct pcx_renderbuffer *prb = pcx_renderbuffer(rb);

   if (rb->ClassID != PCX_RB_CLASS) {
      _swrast_unmap_soft_renderbuffer(ctx, rb);
      return;
   }
   if (prb->bo && prb->bo->map)
      pcx_bo_cpu_sync(prb->bo, false, prb->map_mode & GL_MAP_WRITE_BIT);
   if (!prb->swap)
      return;

   if (prb->swap_mode & GL_MAP_WRITE_BIT) {
      GLubyte *map = pcx_bo_map(prb->bo);

      if (map)
         pcx_swap(map + (size_t) prb->swap_row * prb->pitch, prb->swap,
                     (size_t) prb->swap_rows * prb->pitch, prb->cpp);
   }
   free(prb->swap);
   prb->swap = NULL;
}

/* swrast draws over what the hardware rendered so far */
static void
pcxSpanRenderStart(struct gl_context *ctx)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);

   pcxRenderScene(pmesa, PCX_R_FALLBACK);
   pcx_soft_resolve(ctx, ctx->DrawBuffer);
   pcx_soft_resolve(ctx, ctx->ReadBuffer);
   _swrast_span_render_start(ctx);
}

static void
pcxSpanRenderFinish(struct gl_context *ctx)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);

   _swrast_flush(ctx);
   _swrast_span_render_finish(ctx);

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer) &&
       _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
      pmesa->front_buffer_dirty = true;
}

void
pcxInitRenderbufferFuncs(struct dd_function_table *functions)
{
   functions->MapRenderbuffer = pcxMapRenderbuffer;
   functions->UnmapRenderbuffer = pcxUnmapRenderbuffer;
}

void
pcxDDInitSpanFuncs(struct gl_context *ctx)
{
   struct swrast_device_driver *swdd = _swrast_GetDeviceDriverReference(ctx);

   swdd->SpanRenderStart = pcxSpanRenderStart;
   swdd->SpanRenderFinish = pcxSpanRenderFinish;
}

/*
 * PCX_DUMP=<dir>:<first>[:<step>[:<count>]]: the back buffer at those
 * SwapBuffers (counted from 1) as <dir>/frame-<swap>.ppm (with
 * no_rast=true: swrast's frames of the same driver)
 */
void
pcx_dump_frame(struct pcx_context *pmesa, struct pcx_renderbuffer *prb)
{
   struct gl_context *ctx = &pmesa->glCtx;
   struct gl_renderbuffer *rb = &prb->base.Base;
   const char *env = getenv("PCX_DUMP"), *c;
   unsigned long first, step = 1, count = 1, n = pmesa->swaps;
   char path[4096], *end;
   GLubyte *map, *line;
   GLint stride;
   unsigned x, y;
   FILE *f;

   if (!env || !(c = strrchr(env, '/')) || !(c = strchr(c, ':')))
      return;
   first = strtoul(c + 1, &end, 10);
   if (*end == ':')
      step = strtoul(end + 1, &end, 10);
   if (*end == ':')
      count = strtoul(end + 1, &end, 10);
   if (!step || n < first || (n - first) % step || (n - first) / step >= count)
      return;
   snprintf(path, sizeof(path), "%.*s/frame-%05lu.ppm", (int) (c - env), env, n);
   pcxMapRenderbuffer(ctx, rb, 0, 0, rb->Width, rb->Height, GL_MAP_READ_BIT,
                      &map, &stride, true);
   if (!map)
      return;
   line = malloc(rb->Width * 3);
   f = line ? fopen(path, "wb") : NULL;
   if (f) {
      fprintf(f, "P6\n%u %u\n255\n", rb->Width, rb->Height);
      for (y = rb->Height; y-- > 0;) {
         const GLubyte *row = map + (ptrdiff_t) y * stride;

         for (x = 0; x < rb->Width; x++) {
            GLubyte *o = line + 3 * x;

            if (prb->cpp == 4) {
               const uint32_t p = ((const uint32_t *) row)[x];

               o[0] = p >> 16;
               o[1] = p >> 8;
               o[2] = p;
            } else if (rb->Format == MESA_FORMAT_B5G6R5_UNORM) {
               const unsigned p = ((const uint16_t *) row)[x];

               o[0] = ((p >> 11) << 3) | (p >> 13);
               o[1] = (((p >> 5) & 63) << 2) | ((p >> 9) & 3);
               o[2] = ((p & 31) << 3) | ((p >> 2) & 7);
            } else {
               const unsigned p = ((const uint16_t *) row)[x];

               o[0] = (((p >> 10) & 31) << 3) | ((p >> 12) & 7);
               o[1] = (((p >> 5) & 31) << 3) | ((p >> 7) & 7);
               o[2] = ((p & 31) << 3) | ((p >> 2) & 7);
            }
         }
         fwrite(line, 3, rb->Width, f);
      }
      fclose(f);
   }
   free(line);
   pcxUnmapRenderbuffer(ctx, rb);
}
