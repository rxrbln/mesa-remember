/* -*- mode: c; c-basic-offset: 3 -*-
 *
 * Copyright 2000 VA Linux Systems Inc., Fremont, California.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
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
 * VA LINUX SYSTEMS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF
 * OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/*
 * Original rewrite:
 *	Gareth Hughes <gareth@valinux.com>, 29 Sep - 1 Oct 2000
 *
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *	Brian Paul <brianp@valinux.com>
 *	Keith Whitwell <keith@tungstengraphics.com>
 *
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

#include "tdfx_dd.h"
#include "tdfx_context.h"
#include "tdfx_render.h"
#include "tdfx_span.h"
#include "tdfx_swap.h"

#define TDFX_RB_CLASS 0x74646672	/* "tdfr" */


static void
tdfxDeleteRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   free( tdfx_renderbuffer(rb)->map_buffer );
   tdfx_bo_reference( &tdfx_renderbuffer(rb)->bo, NULL );
   _mesa_delete_renderbuffer( ctx, rb );
}

/* Window renderbuffers are sized by the window system, see
 * tdfx_update_renderbuffers.
 */
static GLboolean
tdfxAllocWindowStorage( struct gl_context *ctx, struct gl_renderbuffer *rb,
		       GLenum internalFormat, GLuint width, GLuint height )
{
   rb->Width = width;
   rb->Height = height;
   rb->InternalFormat = internalFormat;
   return GL_TRUE;
}

struct tdfx_renderbuffer *
tdfx_create_renderbuffer( mesa_format format, __DRIdrawable *driDrawPriv )
{
   struct tdfx_renderbuffer *mrb = CALLOC_STRUCT( tdfx_renderbuffer );
   struct gl_renderbuffer *rb;

   if (!mrb)
      return NULL;

   rb = &mrb->base.Base;
   _mesa_init_renderbuffer( rb, 0 );
   rb->ClassID = TDFX_RB_CLASS;
   rb->Format = format;
   rb->_BaseFormat = _mesa_get_format_base_format( format );
   rb->InternalFormat = _mesa_get_format_base_format( format );
   rb->Delete = tdfxDeleteRenderbuffer;
   rb->AllocStorage = tdfxAllocWindowStorage;

   mrb->cpp = _mesa_get_format_bytes( format );
   mrb->dPriv = driDrawPriv;
   return mrb;
}

static void
tdfxMapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb,
		    GLuint x, GLuint y, GLuint w, GLuint h,
		    GLbitfield mode, GLubyte **out_map, GLint *out_stride,
		    bool flip_y )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   struct tdfx_renderbuffer *mrb = tdfx_renderbuffer(rb);
   GLubyte *map;
   GLint stride;

   if (rb->ClassID != TDFX_RB_CLASS) {
      _swrast_map_soft_renderbuffer( ctx, rb, x, y, w, h, mode,
				     out_map, out_stride, flip_y );
      return;
   }

   /* driver does not support GL_FRAMEBUFFER_FLIP_Y_MESA */
   assert((rb->Name == 0) == flip_y);

   if (!mrb->bo) {
      *out_map = NULL;
      *out_stride = 0;
      return;
   }

   tdfxWaitRenderbuffer( fxMesa, mrb, mode );

   map = tdfx_bo_map( mrb->bo );
   if (!map) {
      *out_map = NULL;
      *out_stride = 0;
      return;
   }

   stride = mrb->pitch;

   /* Map a converted copy of the rows if the byte order differs */
   if (tdfx_swap_needed( mrb->cpp, fxMesa->fxScreen->swizzle )) {
      const GLuint row = (rb->Name == 0) ? rb->Height - y - h : y;

      mrb->map_buffer = malloc( (size_t) h * stride );
      if (!mrb->map_buffer) {
	 *out_map = NULL;
	 *out_stride = 0;
	 return;
      }
      tdfx_copy_swapped( mrb->map_buffer, map + (size_t) row * stride,
			(size_t) h * stride, mrb->cpp,
			fxMesa->fxScreen->swizzle );
      mrb->map_mode = mode;
      mrb->map_row = row;
      mrb->map_rows = h;

      map = mrb->map_buffer;
      if (rb->Name == 0) {
	 map += stride * (h - 1);
	 stride = -stride;
      }
      *out_map = map + x * mrb->cpp;
      *out_stride = stride;
      return;
   }

   /* Window system buffers are stored top to bottom */
   if (rb->Name == 0) {
      map += stride * (rb->Height - 1);
      stride = -stride;
   }

   map += x * mrb->cpp;
   map += (GLint) y * stride;

   *out_map = map;
   *out_stride = stride;
}

static void
tdfxUnmapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   struct tdfx_renderbuffer *mrb = tdfx_renderbuffer(rb);

   if (rb->ClassID != TDFX_RB_CLASS) {
      _swrast_unmap_soft_renderbuffer( ctx, rb );
      return;
   }

   if (!mrb->map_buffer)
      return;

   if (mrb->map_mode & GL_MAP_WRITE_BIT) {
      GLubyte *map = tdfx_bo_map( mrb->bo );

      if (map)
	 tdfx_copy_swapped( map + (size_t) mrb->map_row * mrb->pitch,
			   mrb->map_buffer, (size_t) mrb->map_rows * mrb->pitch,
			   mrb->cpp, fxMesa->fxScreen->swizzle );
   }

   free( mrb->map_buffer );
   mrb->map_buffer = NULL;
}


static void
tdfxSpanRenderStart( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);

   tdfxFlushCmdBuf( fxMesa );
   _swrast_span_render_start( ctx );
}

static void
tdfxSpanRenderFinish( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);

   _swrast_flush( ctx );
   _swrast_span_render_finish( ctx );

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer) &&
       _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
      fxMesa->front_buffer_dirty = GL_TRUE;
}


void tdfxInitRenderbufferFuncs( struct dd_function_table *functions )
{
   functions->MapRenderbuffer = tdfxMapRenderbuffer;
   functions->UnmapRenderbuffer = tdfxUnmapRenderbuffer;
}

void tdfxDDInitSpanFuncs( struct gl_context *ctx )
{
   struct swrast_device_driver *swdd = _swrast_GetDeviceDriverReference(ctx);

   swdd->SpanRenderStart = tdfxSpanRenderStart;
   swdd->SpanRenderFinish = tdfxSpanRenderFinish;
}
