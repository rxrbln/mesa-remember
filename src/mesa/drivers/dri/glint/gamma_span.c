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
 * \file gamma_span.c
 * Renderbuffers and their CPU access by the software rasterizer.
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

#include "gamma_context.h"
#include "gamma_ioctl.h"

#define GAMMA_RB_CLASS 0x676c6e74	/* "glnt" */


static void
gammaDeleteRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   free( gamma_renderbuffer(rb)->map_buffer );
   gamma_bo_reference( &gamma_renderbuffer(rb)->bo, NULL );
   _mesa_delete_renderbuffer( ctx, rb );
}

/* Window renderbuffers are sized by the window system, see
 * gamma_update_renderbuffers.
 */
static GLboolean
gammaAllocWindowStorage( struct gl_context *ctx, struct gl_renderbuffer *rb,
			 GLenum internalFormat, GLuint width, GLuint height )
{
   rb->Width = width;
   rb->Height = height;
   rb->InternalFormat = internalFormat;
   return GL_TRUE;
}

struct gamma_renderbuffer *
gamma_create_renderbuffer( mesa_format format, __DRIdrawable *driDrawPriv )
{
   struct gamma_renderbuffer *grb = CALLOC_STRUCT( gamma_renderbuffer );
   struct gl_renderbuffer *rb;

   if (!grb)
      return NULL;

   rb = &grb->base.Base;
   _mesa_init_renderbuffer( rb, 0 );
   rb->ClassID = GAMMA_RB_CLASS;
   rb->Format = format;
   rb->_BaseFormat = _mesa_get_format_base_format( format );
   rb->InternalFormat = _mesa_get_format_base_format( format );
   rb->Delete = gammaDeleteRenderbuffer;
   rb->AllocStorage = gammaAllocWindowStorage;

   grb->cpp = _mesa_get_format_bytes( format );
   grb->dPriv = driDrawPriv;
   return grb;
}

static void
gamma_swap_rows( GLubyte *dst, const GLubyte *src, size_t bytes )
{
   size_t i;

   for (i = 0; i + 4 <= bytes; i += 4) {
      uint32_t v;

      memcpy( &v, src + i, 4 );
      v = __builtin_bswap32( v );
      memcpy( dst + i, &v, 4 );
   }
}

/*
 * The local buffer has no CPU view.  Software paths see a depth buffer
 * cleared to the far value, their depth writes are discarded.
 */
static void
gammaMapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb,
		      GLuint x, GLuint y, GLuint w, GLuint h,
		      GLbitfield mode, GLubyte **out_map, GLint *out_stride,
		      bool flip_y )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);
   struct gamma_renderbuffer *grb = gamma_renderbuffer(rb);
   const GLboolean lb = grb->bo && grb->bo->domain == GLINT_GEM_DOMAIN_LB;
   GLubyte *map;
   GLint stride;

   if (rb->ClassID != GAMMA_RB_CLASS) {
      _swrast_map_soft_renderbuffer( ctx, rb, x, y, w, h, mode,
				     out_map, out_stride, flip_y );
      return;
   }

   /* driver does not support GL_FRAMEBUFFER_FLIP_Y_MESA */
   assert((rb->Name == 0) == flip_y);

   *out_map = NULL;
   *out_stride = 0;

   if (!grb->bo)
      return;

   if (lb) {
      stride = w * grb->cpp;
      grb->map_buffer = malloc( (size_t) h * stride );
      if (!grb->map_buffer)
	 return;
      memset( grb->map_buffer, 0xff, (size_t) h * stride );
      grb->map_mode = 0;
      *out_map = grb->map_buffer;
      *out_stride = stride;
      return;
   }

   gammaWaitRenderbuffer( gmesa, grb, mode );

   map = gamma_bo_map( grb->bo );
   if (!map)
      return;

   stride = grb->pitch;

   /* The frame buffer holds little-endian pixels */
   if (UTIL_ARCH_BIG_ENDIAN) {
      const GLuint row = (rb->Name == 0) ? rb->Height - y - h : y;

      grb->map_buffer = malloc( (size_t) h * stride );
      if (!grb->map_buffer)
	 return;
      gamma_swap_rows( grb->map_buffer, map + (size_t) row * stride,
		       (size_t) h * stride );
      grb->map_mode = mode;
      grb->map_row = row;
      grb->map_rows = h;

      map = grb->map_buffer;
      if (rb->Name == 0) {
	 map += stride * (h - 1);
	 stride = -stride;
      }
      *out_map = map + x * grb->cpp;
      *out_stride = stride;
      return;
   }

   /* Window system buffers are stored top to bottom */
   if (rb->Name == 0) {
      map += stride * (rb->Height - 1);
      stride = -stride;
   }

   map += x * grb->cpp;
   map += (GLint) y * stride;

   *out_map = map;
   *out_stride = stride;
}

static void
gammaUnmapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   struct gamma_renderbuffer *grb = gamma_renderbuffer(rb);

   if (rb->ClassID != GAMMA_RB_CLASS) {
      _swrast_unmap_soft_renderbuffer( ctx, rb );
      return;
   }

   if (!grb->map_buffer)
      return;

   if (grb->map_mode & GL_MAP_WRITE_BIT) {
      GLubyte *map = gamma_bo_map( grb->bo );

      if (map)
	 gamma_swap_rows( map + (size_t) grb->map_row * grb->pitch,
			  grb->map_buffer, (size_t) grb->map_rows * grb->pitch );
   }

   free( grb->map_buffer );
   grb->map_buffer = NULL;
}


static void
gammaSpanRenderStart( struct gl_context *ctx )
{
   gammaFlushCmdBuf( GAMMA_CONTEXT(ctx) );
   _swrast_span_render_start( ctx );
}

static void
gammaSpanRenderFinish( struct gl_context *ctx )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);

   _swrast_flush( ctx );
   _swrast_span_render_finish( ctx );

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer) &&
       _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
      gmesa->front_buffer_dirty = GL_TRUE;
}


void gammaInitRenderbufferFuncs( struct dd_function_table *functions )
{
   functions->MapRenderbuffer = gammaMapRenderbuffer;
   functions->UnmapRenderbuffer = gammaUnmapRenderbuffer;
}

void gammaDDInitSpanFuncs( struct gl_context *ctx )
{
   struct swrast_device_driver *swdd = _swrast_GetDeviceDriverReference(ctx);

   swdd->SpanRenderStart = gammaSpanRenderStart;
   swdd->SpanRenderFinish = gammaSpanRenderFinish;
}
