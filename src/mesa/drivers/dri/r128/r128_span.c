/**************************************************************************

Copyright 1999, 2000 ATI Technologies Inc. and Precision Insight, Inc.,
                                               Cedar Park, Texas.
Copyright 2026 René Rebe <rene@exactco.de>
All Rights Reserved.

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
on the rights to use, copy, modify, merge, publish, distribute, sub
license, and/or sell copies of the Software, and to permit persons to whom
the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice (including the next
paragraph) shall be included in all copies or substantial portions of the
Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
ATI, PRECISION INSIGHT AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Gareth Hughes <gareth@valinux.com>
 *   Keith Whitwell <keith@tungstengraphics.com>
 *   Kevin E. Martin <martin@valinux.com>
 *
 */

#include <stdlib.h>
#include <string.h>

#include "main/mtypes.h"
#include "main/errors.h"
#include "main/formats.h"
#include "main/renderbuffer.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "swrast/swrast.h"
#include "swrast/s_context.h"
#include "swrast/s_renderbuffer.h"
#include "util/u_memory.h"

#include "r128_context.h"
#include "r128_ioctl.h"
#include "r128_span.h"
#include "r128_swap.h"
#include "r128_tex.h"


void
r128DeleteRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   free( r128_renderbuffer(rb)->map_buffer );
   r128_bo_reference( &r128_renderbuffer(rb)->bo, NULL );
   _mesa_delete_renderbuffer( ctx, rb );
}

/* Window renderbuffers are sized by the window system, see
 * r128_update_renderbuffers.
 */
static GLboolean
r128AllocWindowStorage( struct gl_context *ctx, struct gl_renderbuffer *rb,
		       GLenum internalFormat, GLuint width, GLuint height )
{
   rb->Width = width;
   rb->Height = height;
   rb->InternalFormat = internalFormat;
   return GL_TRUE;
}

struct r128_renderbuffer *
r128_create_renderbuffer( mesa_format format, __DRIdrawable *driDrawPriv )
{
   struct r128_renderbuffer *rrb = CALLOC_STRUCT( r128_renderbuffer );
   struct gl_renderbuffer *rb;

   if (!rrb)
      return NULL;

   rb = &rrb->base.Base;
   _mesa_init_renderbuffer( rb, 0 );
   rb->ClassID = R128_RB_CLASS;
   rb->Format = format;
   rb->_BaseFormat = _mesa_get_format_base_format( format );
   rb->InternalFormat = _mesa_get_format_base_format( format );
   rb->Delete = r128DeleteRenderbuffer;
   rb->AllocStorage = r128AllocWindowStorage;

   rrb->cpp = _mesa_get_format_bytes( format );
   rrb->dPriv = driDrawPriv;
   return rrb;
}

/* Copy between the rows of a tiled buffer and the linear map_bo */
static GLboolean
r128TiledCopy( r128ContextPtr rmesa, struct r128_renderbuffer *rrb,
	       GLboolean to_linear )
{
   struct r128_renderbuffer lin;

   if (!rrb->map_w || !rrb->map_rows)
      return GL_TRUE;

   memset( &lin, 0, sizeof(lin) );
   lin.bo = rrb->map_bo;
   lin.cpp = rrb->cpp;
   lin.pitch = rrb->pitch;

   if (to_linear)
      return r128Blit( rmesa, rrb, rrb->map_x, rrb->map_row,
		       &lin, rrb->map_x, 0, rrb->map_w, rrb->map_rows );
   return r128Blit( rmesa, &lin, rrb->map_x, 0,
		    rrb, rrb->map_x, rrb->map_row, rrb->map_w, rrb->map_rows );
}

/*
 * The tile layout is not documented, the engine copies the mapped rows of
 * a tiled buffer into a linear buffer object, like the DRI1 driver read
 * depth spans, and back after CPU writes.
 */
static GLubyte *
r128MapTiled( r128ContextPtr rmesa, struct r128_renderbuffer *rrb,
	      GLuint x, GLuint row, GLuint w, GLuint h, GLbitfield mode )
{
   GLubyte *map;

   rrb->map_bo = r128_bo_create( &rmesa->r128Screen->bom,
				 ALIGN((uint64_t) rrb->pitch * MAX2(h, 1), 4096),
				 R128_GEM_DOMAIN_VRAM );
   if (!rrb->map_bo)
      return NULL;
   rrb->map_x = x;
   rrb->map_w = w;
   rrb->map_row = row;
   rrb->map_rows = h;
   rrb->map_mode = mode;

   /* Queued behind the pending rendering */
   if (!r128TiledCopy( rmesa, rrb, GL_TRUE ))
      goto fail;
   r128FlushCmdBuf( rmesa );
   if (r128_bo_wait( rrb->map_bo, R128_GEM_WAIT_READ ))
      goto fail;

   map = r128_bo_map( rrb->map_bo );
   if (map)
      return map;
fail:
   r128_bo_unref( rrb->map_bo );
   rrb->map_bo = NULL;
   return NULL;
}

static void
r128MapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb,
		    GLuint x, GLuint y, GLuint w, GLuint h,
		    GLbitfield mode, GLubyte **out_map, GLint *out_stride,
		    bool flip_y )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   struct r128_renderbuffer *rrb = r128_renderbuffer(rb);
   GLubyte *map;
   GLint stride;
   GLuint row;

   if (rb->ClassID != R128_RB_CLASS) {
      _swrast_map_soft_renderbuffer( ctx, rb, x, y, w, h, mode,
				     out_map, out_stride, flip_y );
      return;
   }

   /* driver does not support GL_FRAMEBUFFER_FLIP_Y_MESA */
   assert((rb->Name == 0) == flip_y);

   /* Texture images are mapped as such */
   if (rb->TexImage) {
      ctx->Driver.MapTextureImage( ctx, rb->TexImage, rrb->layer, x, y, w, h,
				   mode, out_map, out_stride );
      return;
   }

   *out_map = NULL;
   *out_stride = 0;
   if (!rrb->bo)
      return;

   /* Window system buffers are stored top to bottom */
   row = (rb->Name == 0) ? rb->Height - y - h : y;
   stride = rrb->pitch;

   if (rrb->tiled) {
      map = r128MapTiled( rmesa, rrb, x, row, w, h, mode );
      if (!map)
	 return;
   } else {
      r128WaitRenderbuffer( rmesa, rrb, mode );
      map = r128_bo_map( rrb->bo );
      if (!map)
	 return;
      map += (size_t) row * stride;
   }

   /* Map a converted copy of the rows if the byte order differs */
   if (r128_swap_needed( rrb->cpp, rmesa->r128Screen->aperture_swap )) {
      rrb->map_buffer = malloc( (size_t) h * stride );
      if (!rrb->map_buffer) {
	 if (rrb->tiled) {
	    r128_bo_unref( rrb->map_bo );
	    rrb->map_bo = NULL;
	 }
	 return;
      }
      r128_copy_swapped( rrb->map_buffer, map, (size_t) h * stride,
			rrb->cpp, rmesa->r128Screen->aperture_swap );
      rrb->map_mode = mode;
      rrb->map_row = row;
      rrb->map_rows = h;
      map = rrb->map_buffer;
   }

   if (rb->Name == 0) {
      map += stride * (h - 1);
      stride = -stride;
   }
   *out_map = map + x * rrb->cpp;
   *out_stride = stride;
}

static void
r128UnmapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   struct r128_renderbuffer *rrb = r128_renderbuffer(rb);

   if (rb->ClassID != R128_RB_CLASS) {
      _swrast_unmap_soft_renderbuffer( ctx, rb );
      return;
   }

   if (rb->TexImage) {
      ctx->Driver.UnmapTextureImage( ctx, rb->TexImage, rrb->layer );
      return;
   }

   if (rrb->map_buffer) {
      if (rrb->map_mode & GL_MAP_WRITE_BIT) {
	 GLubyte *map = r128_bo_map( rrb->tiled ? rrb->map_bo : rrb->bo );

	 if (map && !rrb->tiled)
	    map += (size_t) rrb->map_row * rrb->pitch;
	 if (map)
	    r128_copy_swapped( map, rrb->map_buffer,
			      (size_t) rrb->map_rows * rrb->pitch,
			      rrb->cpp, rmesa->r128Screen->aperture_swap );
      }
      free( rrb->map_buffer );
      rrb->map_buffer = NULL;
   }

   if (rrb->map_bo) {
      if ((rrb->map_mode & GL_MAP_WRITE_BIT) &&
	  !r128TiledCopy( rmesa, rrb, GL_FALSE ))
	 _mesa_error( ctx, GL_OUT_OF_MEMORY, "depth buffer write back" );
      r128_bo_unref( rrb->map_bo );
      rrb->map_bo = NULL;
   }
}


static void
r128SpanRenderStart( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   r128FlushCmdBuf( rmesa );
   r128MapBoundTextures( ctx );
   _swrast_span_render_start( ctx );
}

static void
r128SpanRenderFinish( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   _swrast_flush( ctx );
   _swrast_span_render_finish( ctx );

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer) &&
       _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
      rmesa->front_buffer_dirty = GL_TRUE;
}


void r128InitRenderbufferFuncs( struct dd_function_table *functions )
{
   functions->MapRenderbuffer = r128MapRenderbuffer;
   functions->UnmapRenderbuffer = r128UnmapRenderbuffer;
}

void r128DDInitSpanFuncs( struct gl_context *ctx )
{
   struct swrast_device_driver *swdd = _swrast_GetDeviceDriverReference(ctx);

   swdd->SpanRenderStart = r128SpanRenderStart;
   swdd->SpanRenderFinish = r128SpanRenderFinish;
}
