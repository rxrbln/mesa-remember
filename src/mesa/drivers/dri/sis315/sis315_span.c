/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_span.c
 * CPU access to the render buffers for software fallbacks and readback.
 *
 * The Z24S8 buffer holds Z as an unsigned E7 M17 float (3D-NOTES "Depth
 * formats"), mapped as a converted S8_UINT_Z24_UNORM copy.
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
#include "util/u_memory.h"

#include "sis315_context.h"
#include "sis315_ioctl.h"
#include "sis315_span.h"
#include "sis315_swap.h"

#define SIS315_RB_CLASS 0x73333135	/* "s315" */

static void
sis315DeleteRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
   free(sis315_renderbuffer(rb)->map_buffer);
   sis315_bo_reference(&sis315_renderbuffer(rb)->bo, NULL);
   _mesa_delete_renderbuffer(ctx, rb);
}

/* Window renderbuffers are sized by sis315_update_renderbuffers */
static GLboolean
sis315AllocWindowStorage(struct gl_context *ctx, struct gl_renderbuffer *rb,
                         GLenum internalFormat, GLuint width, GLuint height)
{
   rb->Width = width;
   rb->Height = height;
   rb->InternalFormat = internalFormat;
   return GL_TRUE;
}

struct sis315_renderbuffer *
sis315_create_renderbuffer(mesa_format format, __DRIdrawable *driDrawPriv)
{
   struct sis315_renderbuffer *srb = CALLOC_STRUCT(sis315_renderbuffer);
   struct gl_renderbuffer *rb;

   if (!srb)
      return NULL;

   rb = &srb->base.Base;
   _mesa_init_renderbuffer(rb, 0);
   rb->ClassID = SIS315_RB_CLASS;
   rb->Format = format;
   rb->_BaseFormat = _mesa_get_format_base_format(format);
   rb->InternalFormat = _mesa_get_format_base_format(format);
   rb->Delete = sis315DeleteRenderbuffer;
   rb->AllocStorage = sis315AllocWindowStorage;

   srb->cpp = _mesa_get_format_bytes(format);
   srb->dPriv = driDrawPriv;
   srb->z24f = format == MESA_FORMAT_S8_UINT_Z24_UNORM;
   return srb;
}

/* Hardware words to the mapped format and back, n dwords */
static void
sis315_z24_read(uint32_t *dst, const GLubyte *src, size_t n)
{
   size_t i;

   for (i = 0; i < n; i++) {
      uint32_t v;

      memcpy(&v, src + 4 * i, 4);
      v = UTIL_ARCH_BIG_ENDIAN ? __builtin_bswap32(v) : v;
      dst[i] = (v & 0xff000000) |
               (uint32_t) (sis315_z24_to_float(v) * 16777215.0f + 0.5f);
   }
}

static void
sis315_z24_write(GLubyte *dst, const uint32_t *src, size_t n)
{
   size_t i;

   for (i = 0; i < n; i++) {
      uint32_t v = (src[i] & 0xff000000) |
                   sis315_z24_from_float((src[i] & 0xffffff) / 16777215.0f);

      v = UTIL_ARCH_BIG_ENDIAN ? __builtin_bswap32(v) : v;
      memcpy(dst + 4 * i, &v, 4);
   }
}

static void
sis315MapRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb,
                      GLuint x, GLuint y, GLuint w, GLuint h,
                      GLbitfield mode, GLubyte **out_map, GLint *out_stride,
                      bool flip_y)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   struct sis315_renderbuffer *srb = sis315_renderbuffer(rb);
   GLubyte *map;
   GLint stride;

   if (rb->ClassID != SIS315_RB_CLASS) {
      _swrast_map_soft_renderbuffer(ctx, rb, x, y, w, h, mode,
                                    out_map, out_stride, flip_y);
      return;
   }

   assert((rb->Name == 0) == flip_y);

   *out_map = NULL;
   *out_stride = 0;
   if (!srb->bo)
      return;

   sis315WaitRenderbuffer(smesa, srb, mode);

   map = sis315_bo_map(srb->bo);
   if (!map)
      return;
   stride = srb->pitch;

   /* Converted copy of the rows y .. y + h - 1 */
   if (srb->z24f || sis315_swap_needed(srb->cpp)) {
      const GLuint row = (rb->Name == 0) ? rb->Height - y - h : y;
      const size_t bytes = (size_t) h * stride;

      srb->map_buffer = malloc(bytes);
      if (!srb->map_buffer)
         return;
      if (srb->z24f)
         sis315_z24_read((uint32_t *) srb->map_buffer,
                         map + (size_t) row * stride, bytes / 4);
      else
         sis315_copy_swapped(srb->map_buffer, map + (size_t) row * stride,
                             bytes, srb->cpp);
      srb->map_mode = mode;
      srb->map_row = row;
      srb->map_rows = h;

      map = srb->map_buffer;
      if (rb->Name == 0) {
         map += stride * (h - 1);
         stride = -stride;
      }
      *out_map = map + x * srb->cpp;
      *out_stride = stride;
      return;
   }

   /* Window system buffers are stored top to bottom */
   if (rb->Name == 0) {
      map += stride * (rb->Height - 1);
      stride = -stride;
   }

   *out_map = map + x * srb->cpp + (GLint) y * stride;
   *out_stride = stride;
}

static void
sis315UnmapRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
   struct sis315_renderbuffer *srb = sis315_renderbuffer(rb);

   if (rb->ClassID != SIS315_RB_CLASS) {
      _swrast_unmap_soft_renderbuffer(ctx, rb);
      return;
   }

   if (!srb->map_buffer)
      return;

   if (srb->map_mode & GL_MAP_WRITE_BIT) {
      GLubyte *map = sis315_bo_map(srb->bo);
      const size_t bytes = (size_t) srb->map_rows * srb->pitch;

      if (map && srb->z24f)
         sis315_z24_write(map + (size_t) srb->map_row * srb->pitch,
                          (const uint32_t *) srb->map_buffer, bytes / 4);
      else if (map)
         sis315_copy_swapped(map + (size_t) srb->map_row * srb->pitch,
                             srb->map_buffer, bytes, srb->cpp);
   }

   free(srb->map_buffer);
   srb->map_buffer = NULL;
}

static void
sis315SpanRenderStart(struct gl_context *ctx)
{
   sis315FlushCmdBuf(SIS315_CONTEXT(ctx));
   _swrast_span_render_start(ctx);
}

static void
sis315SpanRenderFinish(struct gl_context *ctx)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);

   _swrast_flush(ctx);
   _swrast_span_render_finish(ctx);

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer) &&
       _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
      smesa->front_buffer_dirty = true;
}

void
sis315InitRenderbufferFuncs(struct dd_function_table *functions)
{
   functions->MapRenderbuffer = sis315MapRenderbuffer;
   functions->UnmapRenderbuffer = sis315UnmapRenderbuffer;
}

void
sis315DDInitSpanFuncs(struct gl_context *ctx)
{
   struct swrast_device_driver *swdd = _swrast_GetDeviceDriverReference(ctx);

   swdd->SpanRenderStart = sis315SpanRenderStart;
   swdd->SpanRenderFinish = sis315SpanRenderFinish;
}
