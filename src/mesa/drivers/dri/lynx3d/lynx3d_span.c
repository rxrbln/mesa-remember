/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file lynx3d_span.c
 * CPU access to the render buffers for software fallbacks and readback:
 * GEM mmap after the batch using the buffer completed.  RGB565 / 8888
 * and the Z16 buffer (vertex Z x 65535, Z_UNORM16) are little-endian in
 * video memory; big-endian hosts get a byte swapped copy of the rows.
 */

#include <stdlib.h>

#include "main/mtypes.h"
#include "main/formats.h"
#include "main/renderbuffer.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "swrast/swrast.h"
#include "swrast/s_context.h"
#include "swrast/s_renderbuffer.h"
#include "util/u_endian.h"
#include "util/u_math.h"
#include "util/u_memory.h"

#include "lynx3d_context.h"
#include "lynx3d_ioctl.h"
#include "lynx3d_span.h"

#define LYNX3D_RB_CLASS 0x6c793364	/* "ly3d" */

/* Byte swapped rows of a big-endian mapping */
struct lynx3d_map {
   uint16_t *buf;
   unsigned row, rows;
   GLbitfield mode;
};

/* n bytes of 16 or 32 bit pixels */
static void
lynx3d_swap(void *dst, const void *src, size_t n, unsigned cpp)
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
lynx3dDeleteRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
   struct lynx3d_renderbuffer *lrb = lynx3d_renderbuffer(rb);

   free(lrb->swap);
   lynx3d_bo_reference(&lrb->bo, NULL);
   _mesa_delete_renderbuffer(ctx, rb);
}

/* Window renderbuffers are sized by lynx3d_update_renderbuffers */
static GLboolean
lynx3dAllocWindowStorage(struct gl_context *ctx, struct gl_renderbuffer *rb,
                         GLenum internalFormat, GLuint width, GLuint height)
{
   rb->Width = width;
   rb->Height = height;
   rb->InternalFormat = internalFormat;
   return GL_TRUE;
}

struct lynx3d_renderbuffer *
lynx3d_create_renderbuffer(mesa_format format, __DRIdrawable *driDrawPriv)
{
   struct lynx3d_renderbuffer *lrb = CALLOC_STRUCT(lynx3d_renderbuffer);
   struct gl_renderbuffer *rb;

   if (!lrb)
      return NULL;

   rb = &lrb->base.Base;
   _mesa_init_renderbuffer(rb, 0);
   rb->ClassID = LYNX3D_RB_CLASS;
   rb->Format = format;
   rb->_BaseFormat = _mesa_get_format_base_format(format);
   rb->InternalFormat = _mesa_get_format_base_format(format);
   rb->Delete = lynx3dDeleteRenderbuffer;
   rb->AllocStorage = lynx3dAllocWindowStorage;

   lrb->cpp = _mesa_get_format_bytes(format);
   lrb->dPriv = driDrawPriv;
   return lrb;
}

static void
lynx3dMapRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb,
                      GLuint x, GLuint y, GLuint w, GLuint h,
                      GLbitfield mode, GLubyte **out_map, GLint *out_stride,
                      bool flip_y)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);
   struct lynx3d_renderbuffer *lrb = lynx3d_renderbuffer(rb);
   GLubyte *map;
   GLint stride;

   if (rb->ClassID != LYNX3D_RB_CLASS) {
      _swrast_map_soft_renderbuffer(ctx, rb, x, y, w, h, mode,
                                    out_map, out_stride, flip_y);
      return;
   }
   assert((rb->Name == 0) == flip_y);

   *out_map = NULL;
   *out_stride = 0;
   if (!lrb->bo)
      return;

   lynx3dWaitRenderbuffer(lmesa, lrb, mode);
   map = lynx3d_bo_map(lrb->bo);
   if (!map)
      return;
   stride = lrb->pitch;

   if (UTIL_ARCH_BIG_ENDIAN) {
      const unsigned row = rb->Name == 0 ? rb->Height - y - h : y;
      const size_t n = (size_t) h * stride;

      lrb->swap = malloc(n);
      if (!lrb->swap)
         return;
      lynx3d_swap(lrb->swap, map + (size_t) row * stride, n, lrb->cpp);
      lrb->swap_row = row;
      lrb->swap_rows = h;
      lrb->swap_mode = mode;
      map = (GLubyte *) lrb->swap;
      if (rb->Name == 0) {
         map += (size_t) stride * (h - 1);
         stride = -stride;
      }
      *out_map = map + x * lrb->cpp;
      *out_stride = stride;
      return;
   }

   if (rb->Name == 0) {
      map += (size_t) stride * (rb->Height - 1);
      stride = -stride;
   }
   *out_map = map + x * lrb->cpp + (GLint) y * stride;
   *out_stride = stride;
}

static void
lynx3dUnmapRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
   struct lynx3d_renderbuffer *lrb = lynx3d_renderbuffer(rb);

   if (rb->ClassID != LYNX3D_RB_CLASS) {
      _swrast_unmap_soft_renderbuffer(ctx, rb);
      return;
   }
   if (!lrb->swap)
      return;

   if (lrb->swap_mode & GL_MAP_WRITE_BIT) {
      GLubyte *map = lynx3d_bo_map(lrb->bo);

      if (map)
         lynx3d_swap(map + (size_t) lrb->swap_row * lrb->pitch, lrb->swap,
                     (size_t) lrb->swap_rows * lrb->pitch, lrb->cpp);
   }
   free(lrb->swap);
   lrb->swap = NULL;
}

static void
lynx3dSpanRenderStart(struct gl_context *ctx)
{
   lynx3dFlushCmdBuf(LYNX3D_CONTEXT(ctx));
   _swrast_span_render_start(ctx);
}

static void
lynx3dSpanRenderFinish(struct gl_context *ctx)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);

   _swrast_flush(ctx);
   _swrast_span_render_finish(ctx);

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer) &&
       _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
      lmesa->front_buffer_dirty = true;
}

void
lynx3dInitRenderbufferFuncs(struct dd_function_table *functions)
{
   functions->MapRenderbuffer = lynx3dMapRenderbuffer;
   functions->UnmapRenderbuffer = lynx3dUnmapRenderbuffer;
}

void
lynx3dDDInitSpanFuncs(struct gl_context *ctx)
{
   struct swrast_device_driver *swdd = _swrast_GetDeviceDriverReference(ctx);

   swdd->SpanRenderStart = lynx3dSpanRenderStart;
   swdd->SpanRenderFinish = lynx3dSpanRenderFinish;
}
