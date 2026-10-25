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

#include "via_context.h"
#include "via_ioctl.h"
#include "via_span.h"
#include "via_swap.h"

#define VIA_RB_CLASS 0x76696172	/* "viar" */


static void
viaDeleteRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
   free(via_renderbuffer(rb)->map_buffer);
   via_bo_reference(&via_renderbuffer(rb)->bo, NULL);
   _mesa_delete_renderbuffer(ctx, rb);
}

/* Window renderbuffers are sized by the window system, see
 * via_update_renderbuffers.
 */
static GLboolean
viaAllocWindowStorage(struct gl_context *ctx, struct gl_renderbuffer *rb,
                      GLenum internalFormat, GLuint width, GLuint height)
{
   rb->Width = width;
   rb->Height = height;
   rb->InternalFormat = internalFormat;
   return GL_TRUE;
}

struct via_renderbuffer *
via_create_renderbuffer(mesa_format format, __DRIdrawable *driDrawPriv)
{
   struct via_renderbuffer *vrb = CALLOC_STRUCT(via_renderbuffer);
   struct gl_renderbuffer *rb;

   if (!vrb)
      return NULL;

   rb = &vrb->base.Base;
   _mesa_init_renderbuffer(rb, 0);
   rb->ClassID = VIA_RB_CLASS;
   rb->Format = format;
   rb->_BaseFormat = _mesa_get_format_base_format(format);
   rb->InternalFormat = _mesa_get_format_base_format(format);
   rb->Delete = viaDeleteRenderbuffer;
   rb->AllocStorage = viaAllocWindowStorage;

   vrb->cpp = _mesa_get_format_bytes(format);
   vrb->dPriv = driDrawPriv;
   return vrb;
}

static void
viaMapRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb,
                   GLuint x, GLuint y, GLuint w, GLuint h,
                   GLbitfield mode, GLubyte **out_map, GLint *out_stride,
                   bool flip_y)
{
   struct via_context *vmesa = VIA_CONTEXT(ctx);
   struct via_renderbuffer *vrb = via_renderbuffer(rb);
   GLubyte *map;
   GLint stride;

   if (rb->ClassID != VIA_RB_CLASS) {
      _swrast_map_soft_renderbuffer(ctx, rb, x, y, w, h, mode,
                                    out_map, out_stride, flip_y);
      return;
   }

   /* driver does not support GL_FRAMEBUFFER_FLIP_Y_MESA */
   assert((rb->Name == 0) == flip_y);

   if (!vrb->bo) {
      *out_map = NULL;
      *out_stride = 0;
      return;
   }

   viaWaitRenderbuffer(vmesa, vrb, mode);

   map = via_bo_map(vrb->bo);
   if (!map) {
      *out_map = NULL;
      *out_stride = 0;
      return;
   }

   stride = vrb->pitch;

   /* Map a converted copy of the rows if the byte order differs */
   if (via_swap_needed(vrb->cpp)) {
      const GLuint row = (rb->Name == 0) ? rb->Height - y - h : y;

      vrb->map_buffer = malloc((size_t) h * stride);
      if (!vrb->map_buffer) {
         *out_map = NULL;
         *out_stride = 0;
         return;
      }
      via_copy_swapped(vrb->map_buffer, map + (size_t) row * stride,
                       (size_t) h * stride, vrb->cpp);
      vrb->map_mode = mode;
      vrb->map_row = row;
      vrb->map_rows = h;

      map = vrb->map_buffer;
      if (rb->Name == 0) {
         map += stride * (h - 1);
         stride = -stride;
      }
      *out_map = map + x * vrb->cpp;
      *out_stride = stride;
      return;
   }

   /* Window system buffers are stored top to bottom */
   if (rb->Name == 0) {
      map += stride * (rb->Height - 1);
      stride = -stride;
   }

   map += x * vrb->cpp;
   map += (GLint) y * stride;

   *out_map = map;
   *out_stride = stride;
}

static void
viaUnmapRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
   struct via_renderbuffer *vrb = via_renderbuffer(rb);

   if (rb->ClassID != VIA_RB_CLASS) {
      _swrast_unmap_soft_renderbuffer(ctx, rb);
      return;
   }

   if (!vrb->map_buffer)
      return;

   if (vrb->map_mode & GL_MAP_WRITE_BIT) {
      GLubyte *map = via_bo_map(vrb->bo);

      if (map)
         via_copy_swapped(map + (size_t) vrb->map_row * vrb->pitch,
                          vrb->map_buffer, (size_t) vrb->map_rows * vrb->pitch,
                          vrb->cpp);
   }

   free(vrb->map_buffer);
   vrb->map_buffer = NULL;
}


void viaSpanRenderStart( struct gl_context *ctx )
{
   struct via_context *vmesa = VIA_CONTEXT(ctx);

   viaFlushCmdBuf(vmesa);
   _swrast_span_render_start(ctx);
}

void viaSpanRenderFinish( struct gl_context *ctx )
{
   struct via_context *vmesa = VIA_CONTEXT(ctx);

   _swrast_flush(ctx);
   _swrast_span_render_finish(ctx);

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer) &&
       _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
      vmesa->front_buffer_dirty = GL_TRUE;
}


void viaInitRenderbufferFuncs(struct dd_function_table *functions)
{
   functions->MapRenderbuffer = viaMapRenderbuffer;
   functions->UnmapRenderbuffer = viaUnmapRenderbuffer;
}

void viaInitSpanFuncs(struct gl_context *ctx)
{
   struct swrast_device_driver *swdd = _swrast_GetDeviceDriverReference(ctx);

   swdd->SpanRenderStart = viaSpanRenderStart;
   swdd->SpanRenderFinish = viaSpanRenderFinish;
}
