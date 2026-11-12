/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_span.c
 * CPU access to the render buffers for software fallbacks and readback.
 *
 * The Z24S8 buffer holds Z as an unsigned E7 M17 float (3D-NOTES "Depth
 * formats"), mapped as a converted S8_UINT_Z24_UNORM shadow.
 */

#include <stdlib.h>

#include "main/mtypes.h"
#include "main/formats.h"
#include "main/renderbuffer.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "main/stencil.h"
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
   sis315_bo_reference(&sis315_renderbuffer(rb)->cz_bo, NULL);
   free(sis315_renderbuffer(rb)->shadow);
   free(sis315_renderbuffer(rb)->orig);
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

/* E7 M17 to 24 bit unorm in integers, float to int conversions are slow on x87 */
static inline uint32_t
sis315_z24_to_unorm(uint32_t z)
{
   const unsigned e = (z >> 17) & 0x7f;
   const uint32_t m = (z & 0x1ffff) | 0x20000;
   uint32_t u;

   if ((z & 0x00ffffff) >= 0x00800000)
      return 0x00ffffff;
   if (!(z & 0x00ffffff) || e < 57 - 19)
      return 0;
   u = e >= 57 ? m << (e - 57) : (m + (1u << (56 - e))) >> (57 - e);
   return u - (u >> 23);
}

static inline uint32_t
sis315_z24_from_unorm(uint32_t v)
{
   return (v & 0xff000000) |
          sis315_z24_from_float((v & 0xffffff) * (1.0f / 16777215.0f));
}

static inline uint32_t
sis315_ld32(const GLubyte *p)
{
   uint32_t v;

   memcpy(&v, p, 4);
   return v;
}

/* Buffer rows y0 .. y1 - 1, pixels x0 .. x1 - 1 to the shadow and orig */
static void
sis315_shadow_fill(struct sis315_renderbuffer *srb, const GLubyte *map,
                   int x0, int y0, int x1, int y1)
{
   const unsigned cpp = srb->cpp;
   const size_t bytes = (size_t) (x1 - x0) * cpp;
   int x, y;

   if (x0 >= x1 || y0 >= y1)
      return;

   for (y = y0; y < y1; y++) {
      const size_t off = (size_t) y * srb->pitch + (size_t) x0 * cpp;
      GLubyte *dst = srb->shadow + off;

      if (srb->z24f) {
         memcpy(dst, map + off, bytes);
         for (x = 0; x < x1 - x0; x++) {
            uint32_t v = sis315_ld32(dst + 4 * x);

            v = UTIL_ARCH_BIG_ENDIAN ? __builtin_bswap32(v) : v;
            v = (v & 0xff000000) | sis315_z24_to_unorm(v);
            memcpy(dst + 4 * x, &v, 4);
         }
      } else {
         sis315_copy_swapped(dst, map + off, bytes, cpp);
      }
      memcpy(srb->orig + off, dst, bytes);
   }
}

/* Changed pixels of the converted rectangle back to the buffer */
static void
sis315_shadow_write(struct sis315_renderbuffer *srb, GLubyte *map)
{
   const unsigned cpp = srb->cpp;
   int x, y;

   for (y = srb->valid_y0; y < srb->valid_y1; y++) {
      const size_t row = (size_t) y * srb->pitch + (size_t) srb->valid_x0 * cpp;
      GLubyte *s = srb->shadow + row, *o = srb->orig + row, *d = map + row;

      for (x = 0; x < srb->valid_x1 - srb->valid_x0; x++, s += cpp, o += cpp,
           d += cpp) {
         if (cpp == 4) {
            uint32_t v = sis315_ld32(s);

            if (v == sis315_ld32(o))
               continue;
            memcpy(o, &v, 4);
            if (srb->z24f)
               v = sis315_z24_from_unorm(v);
            v = UTIL_ARCH_BIG_ENDIAN ? __builtin_bswap32(v) : v;
            memcpy(d, &v, 4);
         } else if (memcmp(s, o, cpp)) {
            memcpy(o, s, cpp);
            sis315_copy_swapped(d, s, cpp, cpp);
         }
      }
   }
}

/* Grows the converted rectangle to cover the request, nested mappings */
static void
sis315_shadow_extend(struct sis315_renderbuffer *srb, const GLubyte *map,
                     int x0, int y0, int x1, int y1)
{
   const int vx0 = srb->valid_x0, vy0 = srb->valid_y0;
   const int vx1 = srb->valid_x1, vy1 = srb->valid_y1;
   int ux0, uy0, ux1, uy1;

   if (x0 >= x1 || y0 >= y1)
      return;
   if (vx0 >= vx1 || vy0 >= vy1) {
      sis315_shadow_fill(srb, map, x0, y0, x1, y1);
      srb->valid_x0 = x0;
      srb->valid_y0 = y0;
      srb->valid_x1 = x1;
      srb->valid_y1 = y1;
      return;
   }

   ux0 = MIN2(x0, vx0);
   uy0 = MIN2(y0, vy0);
   ux1 = MAX2(x1, vx1);
   uy1 = MAX2(y1, vy1);
   sis315_shadow_fill(srb, map, ux0, uy0, ux1, vy0);
   sis315_shadow_fill(srb, map, ux0, vy1, ux1, uy1);
   sis315_shadow_fill(srb, map, ux0, vy0, vx0, vy1);
   sis315_shadow_fill(srb, map, vx1, vy0, ux1, vy1);
   srb->valid_x0 = ux0;
   srb->valid_y0 = uy0;
   srb->valid_x1 = ux1;
   srb->valid_y1 = uy1;
}

/*
 * Buffers the engine stores in another format are mapped as a converted
 * shadow of the whole buffer, of which only the requested rectangle within
 * the current software operation's bounds is converted.
 */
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

   if (!srb->map_count)
      sis315WaitRenderbuffer(smesa, srb, mode);
   if (mode & GL_MAP_WRITE_BIT) {
      sis315CpuWrite(srb);
      smesa->dirty |= SIS315_UPLOAD_FRAME;
   }

   map = sis315_bo_map(srb->bo);
   if (!map)
      return;
   stride = srb->pitch;

   if (srb->z24f || sis315_swap_needed(srb->cpp)) {
      const size_t size = (size_t) srb->pitch * rb->Height;
      int x0 = x, y0 = y, x1 = x + w, y1 = y + h;

      if (!srb->map_count && srb->shadow_size != size) {
         free(srb->shadow);
         free(srb->orig);
         srb->shadow = calloc(1, size);
         srb->orig = calloc(1, size);
         srb->shadow_size = srb->shadow && srb->orig ? size : 0;
      }
      if (!srb->shadow_size)
         return;

      if (smesa->sw.set) {
         x0 = MAX2(x0, smesa->sw.x0);
         y0 = MAX2(y0, smesa->sw.y0);
         x1 = MIN2(x1, smesa->sw.x1);
         y1 = MIN2(y1, smesa->sw.y1);
      }
      x0 = MAX2(x0, 0);
      y0 = MAX2(y0, 0);
      x1 = MIN2(x1, (int) rb->Width);
      y1 = MIN2(y1, (int) rb->Height);
      if (flip_y)
         sis315_shadow_extend(srb, map, x0, rb->Height - y1, x1, rb->Height - y0);
      else
         sis315_shadow_extend(srb, map, x0, y0, x1, y1);

      srb->map_mode = srb->map_count++ ? srb->map_mode | mode : mode;
      map = srb->shadow;
   }

   /* Window system buffers are stored top to bottom */
   if (flip_y) {
      map += (size_t) stride * (rb->Height - 1);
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

   if (!srb->map_count || --srb->map_count)
      return;

   if (srb->map_mode & GL_MAP_WRITE_BIT) {
      GLubyte *map = sis315_bo_map(srb->bo);

      if (map)
         sis315_shadow_write(srb, map);
   }
   srb->valid_x0 = srb->valid_x1 = 0;
   srb->valid_y0 = srb->valid_y1 = 0;
}

void
sis315SpanAddBounds(struct sis315_context *smesa, int x, int y, int w, int h,
                    bool zs)
{
   int x1 = x + w, y1 = y + h;

   if (w < 0) {
      x1 = x;
      x += w;
   }
   if (h < 0) {
      y1 = y;
      y += h;
   }
   if (smesa->sw.set) {
      x = MIN2(x, smesa->sw.x0);
      y = MIN2(y, smesa->sw.y0);
      x1 = MAX2(x1, smesa->sw.x1);
      y1 = MAX2(y1, smesa->sw.y1);
   }
   smesa->sw.set = true;
   smesa->sw.zs |= zs;
   smesa->sw.x0 = x;
   smesa->sw.y0 = y;
   smesa->sw.x1 = x1;
   smesa->sw.y1 = y1;
}

void
sis315SpanClearBounds(struct sis315_context *smesa)
{
   smesa->sw.set = false;
   smesa->sw.zs = false;
}

/* find_renderbuffer_colortype of s_renderbuffer.c */
static void
sis315_colortype(struct gl_renderbuffer *rb)
{
   struct swrast_renderbuffer *srb = swrast_renderbuffer(rb);

   srb->ColorType = (_mesa_get_format_datatype(rb->Format) ==
                     GL_UNSIGNED_NORMALIZED &&
                     _mesa_get_format_max_bits(rb->Format) <= 8) ?
                    GL_UNSIGNED_BYTE : GL_FLOAT;
}

static void
sis315_map_attachment(struct gl_context *ctx, struct gl_framebuffer *fb,
                      gl_buffer_index idx, GLbitfield mode)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   struct gl_renderbuffer *rb = fb->Attachment[idx].Renderbuffer;
   struct swrast_renderbuffer *srb = swrast_renderbuffer(rb);

   ctx->Driver.MapRenderbuffer(ctx, rb, 0, 0, rb->Width, rb->Height, mode,
                               &srb->Map, &srb->RowStride, fb->FlipY);
   smesa->sw.mapped |= BITFIELD_BIT(idx);
}

/*
 * _swrast_span_render_start for window system buffers: depth / stencil
 * only when the operation uses them, conversions within the bounds of the
 * operation or the scissored buffer.
 */
static void
sis315SpanRenderStart(struct gl_context *ctx)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct gl_renderbuffer *depth, *stencil;
   const bool stencil_on = _mesa_stencil_is_enabled(ctx);
   unsigned i;

   sis315FlushCmdBuf(smesa);

   smesa->sw.mapped = 0;
   smesa->sw.swrast = !_mesa_is_winsys_fbo(fb);
   if (smesa->sw.swrast) {
      _swrast_span_render_start(ctx);
      return;
   }

   /* Primitives stay within the scissored buffer */
   smesa->sw.auto_bounds = !smesa->sw.set;
   if (smesa->sw.auto_bounds)
      sis315SpanAddBounds(smesa, fb->_Xmin, fb->_Ymin, fb->_Xmax - fb->_Xmin,
                          fb->_Ymax - fb->_Ymin, false);

   _swrast_map_textures(ctx);

   depth = fb->Attachment[BUFFER_DEPTH].Renderbuffer;
   stencil = fb->Attachment[BUFFER_STENCIL].Renderbuffer;
   if (smesa->sw.zs || ctx->Depth.Test || stencil_on ||
       ctx->Depth.BoundsTest) {
      const bool writes = smesa->sw.zs || stencil_on ||
                          (ctx->Depth.Test && ctx->Depth.Mask);
      const GLbitfield mode = GL_MAP_READ_BIT | (writes ? GL_MAP_WRITE_BIT : 0);

      if (depth)
         sis315_map_attachment(ctx, fb, BUFFER_DEPTH, mode);
      if (stencil && stencil != depth)
         sis315_map_attachment(ctx, fb, BUFFER_STENCIL, mode);
   }

   for (i = 0; i < fb->_NumColorDrawBuffers; i++) {
      const gl_buffer_index idx = fb->_ColorDrawBufferIndexes[i];

      if (idx != BUFFER_NONE && !(smesa->sw.mapped & BITFIELD_BIT(idx))) {
         sis315_map_attachment(ctx, fb, idx,
                               GL_MAP_READ_BIT | GL_MAP_WRITE_BIT);
         sis315_colortype(fb->_ColorDrawBuffers[i]);
      }
   }
}

static void
sis315SpanRenderFinish(struct gl_context *ctx)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   unsigned i;

   _swrast_flush(ctx);

   if (smesa->sw.swrast) {
      _swrast_span_render_finish(ctx);
   } else {
      _swrast_unmap_textures(ctx);
      for (i = 0; i < BUFFER_COUNT; i++) {
         struct gl_renderbuffer *rb = fb->Attachment[i].Renderbuffer;

         if (!(smesa->sw.mapped & BITFIELD_BIT(i)) || !rb)
            continue;
         ctx->Driver.UnmapRenderbuffer(ctx, rb);
         swrast_renderbuffer(rb)->Map = NULL;
      }
      if (smesa->sw.auto_bounds)
         sis315SpanClearBounds(smesa);
   }
   smesa->sw.mapped = 0;
   smesa->sw.swrast = false;
   smesa->sw.auto_bounds = false;

   if (_mesa_is_winsys_fbo(fb) && _mesa_is_front_buffer_drawing(fb))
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
