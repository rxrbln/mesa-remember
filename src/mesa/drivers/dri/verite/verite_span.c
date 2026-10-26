/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright 2026 René Rebe <rene@exactco.de>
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

#include "verite_context.h"
#include "verite_ioctl.h"
#include "verite_span.h"
#include "verite_swap.h"



static void
veriteDeleteRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   free( verite_renderbuffer(rb)->map_buffer );
   verite_bo_reference( &verite_renderbuffer(rb)->bo, NULL );
   _mesa_delete_renderbuffer( ctx, rb );
}

/* Window renderbuffers are sized by the window system, see
 * verite_update_renderbuffers.
 */
static GLboolean
veriteAllocWindowStorage( struct gl_context *ctx, struct gl_renderbuffer *rb,
		       GLenum internalFormat, GLuint width, GLuint height )
{
   rb->Width = width;
   rb->Height = height;
   rb->InternalFormat = internalFormat;
   return GL_TRUE;
}

struct verite_renderbuffer *
verite_create_renderbuffer( mesa_format format, __DRIdrawable *driDrawPriv )
{
   struct verite_renderbuffer *vrb = CALLOC_STRUCT( verite_renderbuffer );
   struct gl_renderbuffer *rb;

   if (!vrb)
      return NULL;

   rb = &vrb->base.Base;
   _mesa_init_renderbuffer( rb, 0 );
   rb->ClassID = VERITE_RB_CLASS;
   rb->Format = format;
   rb->_BaseFormat = _mesa_get_format_base_format( format );
   rb->InternalFormat = _mesa_get_format_base_format( format );
   rb->Delete = veriteDeleteRenderbuffer;
   rb->AllocStorage = veriteAllocWindowStorage;

   vrb->cpp = _mesa_get_format_bytes( format );
   vrb->dPriv = driDrawPriv;
   return vrb;
}

static void
veriteMapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb,
		    GLuint x, GLuint y, GLuint w, GLuint h,
		    GLbitfield mode, GLubyte **out_map, GLint *out_stride,
		    bool flip_y )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   struct verite_renderbuffer *vrb = verite_renderbuffer(rb);
   GLubyte *map;
   GLint stride;

   if (rb->ClassID != VERITE_RB_CLASS) {
      _swrast_map_soft_renderbuffer( ctx, rb, x, y, w, h, mode,
				     out_map, out_stride, flip_y );
      return;
   }

   /* driver does not support GL_FRAMEBUFFER_FLIP_Y_MESA */
   assert((rb->Name == 0) == flip_y);

   if (!vrb->bo) {
      *out_map = NULL;
      *out_stride = 0;
      return;
   }

   veriteWaitRenderbuffer( vmesa, vrb, mode );

   map = verite_bo_map( vrb->bo );
   if (!map) {
      *out_map = NULL;
      *out_stride = 0;
      return;
   }
   map += vrb->offset;

   stride = vrb->pitch;

   /* Map a converted copy of the rows if the byte order differs */
   if (verite_perm_down( vmesa->veriteScreen, vrb->cpp )->kind !=
       VERITE_PERM_IDENTITY) {
      const GLuint row = (rb->Name == 0) ? rb->Height - y - h : y;

      vrb->map_buffer = malloc( (size_t) h * stride );
      if (!vrb->map_buffer) {
	 *out_map = NULL;
	 *out_stride = 0;
	 return;
      }
      verite_copy_perm( vrb->map_buffer, map + (size_t) row * stride,
			(size_t) h * stride,
			verite_perm_down( vmesa->veriteScreen, vrb->cpp ) );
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
veriteUnmapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   struct verite_renderbuffer *vrb = verite_renderbuffer(rb);

   if (rb->ClassID != VERITE_RB_CLASS) {
      _swrast_unmap_soft_renderbuffer( ctx, rb );
      return;
   }

   if (!vrb->map_buffer)
      return;

   if (vrb->map_mode & GL_MAP_WRITE_BIT) {
      GLubyte *map = verite_bo_map( vrb->bo );

      if (map)
	 verite_copy_perm( map + vrb->offset +
			   (size_t) vrb->map_row * vrb->pitch,
			   vrb->map_buffer, (size_t) vrb->map_rows * vrb->pitch,
			   verite_perm_up( vmesa->veriteScreen, vrb->cpp ) );
   }

   free( vrb->map_buffer );
   vrb->map_buffer = NULL;
}


static void
veriteSpanRenderStart( struct gl_context *ctx )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);

   veriteFlushCmdBuf( vmesa );
   _swrast_span_render_start( ctx );
}

static void
veriteSpanRenderFinish( struct gl_context *ctx )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);

   _swrast_flush( ctx );
   _swrast_span_render_finish( ctx );

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer) &&
       _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
      vmesa->front_buffer_dirty = GL_TRUE;
}


void veriteInitRenderbufferFuncs( struct dd_function_table *functions )
{
   functions->MapRenderbuffer = veriteMapRenderbuffer;
   functions->UnmapRenderbuffer = veriteUnmapRenderbuffer;
}

void veriteDDInitSpanFuncs( struct gl_context *ctx )
{
   struct swrast_device_driver *swdd = _swrast_GetDeviceDriverReference(ctx);

   swdd->SpanRenderStart = veriteSpanRenderStart;
   swdd->SpanRenderFinish = veriteSpanRenderFinish;
}
