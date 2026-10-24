/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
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

#include "mach64_context.h"
#include "mach64_ioctl.h"
#include "mach64_span.h"
#include "mach64_swap.h"

#define MACH64_RB_CLASS 0x6d363472	/* "m64r" */


static void
mach64DeleteRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   free( mach64_renderbuffer(rb)->map_buffer );
   mach64_bo_reference( &mach64_renderbuffer(rb)->bo, NULL );
   _mesa_delete_renderbuffer( ctx, rb );
}

/* Window renderbuffers are sized by the window system, see
 * mach64_update_renderbuffers.
 */
static GLboolean
mach64AllocWindowStorage( struct gl_context *ctx, struct gl_renderbuffer *rb,
		       GLenum internalFormat, GLuint width, GLuint height )
{
   rb->Width = width;
   rb->Height = height;
   rb->InternalFormat = internalFormat;
   return GL_TRUE;
}

struct mach64_renderbuffer *
mach64_create_renderbuffer( mesa_format format, __DRIdrawable *driDrawPriv )
{
   struct mach64_renderbuffer *mrb = CALLOC_STRUCT( mach64_renderbuffer );
   struct gl_renderbuffer *rb;

   if (!mrb)
      return NULL;

   rb = &mrb->base.Base;
   _mesa_init_renderbuffer( rb, 0 );
   rb->ClassID = MACH64_RB_CLASS;
   rb->Format = format;
   rb->_BaseFormat = _mesa_get_format_base_format( format );
   rb->InternalFormat = _mesa_get_format_base_format( format );
   rb->Delete = mach64DeleteRenderbuffer;
   rb->AllocStorage = mach64AllocWindowStorage;

   mrb->cpp = _mesa_get_format_bytes( format );
   mrb->dPriv = driDrawPriv;
   return mrb;
}

static void
mach64MapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb,
		    GLuint x, GLuint y, GLuint w, GLuint h,
		    GLbitfield mode, GLubyte **out_map, GLint *out_stride,
		    bool flip_y )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);
   struct mach64_renderbuffer *mrb = mach64_renderbuffer(rb);
   GLubyte *map;
   GLint stride;

   if (rb->ClassID != MACH64_RB_CLASS) {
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

   mach64WaitRenderbuffer( mmesa, mrb, mode );

   map = mach64_bo_map( mrb->bo );
   if (!map) {
      *out_map = NULL;
      *out_stride = 0;
      return;
   }

   /* The first CPU read after drawing may return zeroes on VTB and later
    * chips, an engine caching effect described in the X driver
    */
   if (mode & GL_MAP_READ_BIT)
      (void) *(volatile GLuint *) map;

   stride = mrb->pitch;

   /* Map a converted copy of the rows if the byte order differs */
   if (mach64_swap_needed( mrb->cpp, mmesa->mach64Screen->aperture_swap )) {
      const GLuint row = (rb->Name == 0) ? rb->Height - y - h : y;

      mrb->map_buffer = malloc( (size_t) h * stride );
      if (!mrb->map_buffer) {
	 *out_map = NULL;
	 *out_stride = 0;
	 return;
      }
      mach64_copy_swapped( mrb->map_buffer, map + (size_t) row * stride,
			(size_t) h * stride, mrb->cpp,
			mmesa->mach64Screen->aperture_swap );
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
mach64UnmapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);
   struct mach64_renderbuffer *mrb = mach64_renderbuffer(rb);

   if (rb->ClassID != MACH64_RB_CLASS) {
      _swrast_unmap_soft_renderbuffer( ctx, rb );
      return;
   }

   if (!mrb->map_buffer)
      return;

   if (mrb->map_mode & GL_MAP_WRITE_BIT) {
      GLubyte *map = mach64_bo_map( mrb->bo );

      if (map)
	 mach64_copy_swapped( map + (size_t) mrb->map_row * mrb->pitch,
			   mrb->map_buffer, (size_t) mrb->map_rows * mrb->pitch,
			   mrb->cpp, mmesa->mach64Screen->aperture_swap );
   }

   free( mrb->map_buffer );
   mrb->map_buffer = NULL;
}


static void
mach64SpanRenderStart( struct gl_context *ctx )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);

   mach64FlushCmdBuf( mmesa );
   _swrast_span_render_start( ctx );
}

static void
mach64SpanRenderFinish( struct gl_context *ctx )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);

   _swrast_flush( ctx );
   _swrast_span_render_finish( ctx );

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer) &&
       _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
      mmesa->front_buffer_dirty = GL_TRUE;
}


void mach64InitRenderbufferFuncs( struct dd_function_table *functions )
{
   functions->MapRenderbuffer = mach64MapRenderbuffer;
   functions->UnmapRenderbuffer = mach64UnmapRenderbuffer;
}

void mach64DDInitSpanFuncs( struct gl_context *ctx )
{
   struct swrast_device_driver *swdd = _swrast_GetDeviceDriverReference(ctx);

   swdd->SpanRenderStart = mach64SpanRenderStart;
   swdd->SpanRenderFinish = mach64SpanRenderFinish;
}
