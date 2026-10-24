/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */

#include <stdlib.h>

#include "main/glheader.h"
#include "main/macros.h"
#include "main/mtypes.h"
#include "main/formats.h"
#include "main/renderbuffer.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "swrast/swrast.h"
#include "swrast/s_context.h"
#include "swrast/s_renderbuffer.h"
#include "util/u_memory.h"

#include "i810context.h"
#include "i810ioctl.h"
#include "i810span.h"
#include "i810_swap.h"

#define I810_RB_CLASS 0x69383130	/* "i810" */


static void
i810DeleteRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   free( i810_renderbuffer(rb)->map_buffer );
   i810_bo_reference( &i810_renderbuffer(rb)->bo, NULL );
   _mesa_delete_renderbuffer( ctx, rb );
}

/* Window renderbuffers are sized by the window system, see
 * i810_update_renderbuffers.
 */
static GLboolean
i810AllocWindowStorage( struct gl_context *ctx, struct gl_renderbuffer *rb,
			GLenum internalFormat, GLuint width, GLuint height )
{
   rb->Width = width;
   rb->Height = height;
   rb->InternalFormat = internalFormat;
   return GL_TRUE;
}

struct i810_renderbuffer *
i810_create_renderbuffer( mesa_format format, __DRIdrawable *driDrawPriv )
{
   struct i810_renderbuffer *irb = CALLOC_STRUCT( i810_renderbuffer );
   struct gl_renderbuffer *rb;

   if (!irb)
      return NULL;

   rb = &irb->base.Base;
   _mesa_init_renderbuffer( rb, 0 );
   rb->ClassID = I810_RB_CLASS;
   rb->Format = format;
   rb->_BaseFormat = _mesa_get_format_base_format( format );
   rb->InternalFormat = _mesa_get_format_base_format( format );
   rb->Delete = i810DeleteRenderbuffer;
   rb->AllocStorage = i810AllocWindowStorage;

   irb->cpp = _mesa_get_format_bytes( format );
   irb->dPriv = driDrawPriv;
   return irb;
}

static void
i810MapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb,
		     GLuint x, GLuint y, GLuint w, GLuint h,
		     GLbitfield mode, GLubyte **out_map, GLint *out_stride,
		     bool flip_y )
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);
   struct i810_renderbuffer *irb = i810_renderbuffer(rb);
   GLubyte *map;
   GLint stride;

   if (rb->ClassID != I810_RB_CLASS) {
      _swrast_map_soft_renderbuffer( ctx, rb, x, y, w, h, mode,
				     out_map, out_stride, flip_y );
      return;
   }

   /* driver does not support GL_FRAMEBUFFER_FLIP_Y_MESA */
   assert((rb->Name == 0) == flip_y);

   if (!irb->bo) {
      *out_map = NULL;
      *out_stride = 0;
      return;
   }

   i810WaitRenderbuffer( imesa, irb, mode );

   map = i810_bo_map( irb->bo );
   if (!map) {
      *out_map = NULL;
      *out_stride = 0;
      return;
   }

   stride = irb->pitch;

   /* Map a converted copy of the rows if the byte order differs */
   if (i810_swap_needed( irb->cpp )) {
      const GLuint row = (rb->Name == 0) ? rb->Height - y - h : y;

      irb->map_buffer = malloc( (size_t) h * stride );
      if (!irb->map_buffer) {
	 *out_map = NULL;
	 *out_stride = 0;
	 return;
      }
      i810_copy_swapped( irb->map_buffer, map + (size_t) row * stride,
			 (size_t) h * stride, irb->cpp );
      irb->map_mode = mode;
      irb->map_row = row;
      irb->map_rows = h;

      map = irb->map_buffer;
      if (rb->Name == 0) {
	 map += stride * (h - 1);
	 stride = -stride;
      }
      *out_map = map + x * irb->cpp;
      *out_stride = stride;
      return;
   }

   /* Window system buffers are stored top to bottom */
   if (rb->Name == 0) {
      map += stride * (rb->Height - 1);
      stride = -stride;
   }

   map += x * irb->cpp;
   map += (GLint) y * stride;

   *out_map = map;
   *out_stride = stride;
}

static void
i810UnmapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   struct i810_renderbuffer *irb = i810_renderbuffer(rb);

   if (rb->ClassID != I810_RB_CLASS) {
      _swrast_unmap_soft_renderbuffer( ctx, rb );
      return;
   }

   if (!irb->map_buffer)
      return;

   if (irb->map_mode & GL_MAP_WRITE_BIT) {
      GLubyte *map = i810_bo_map( irb->bo );

      if (map)
	 i810_copy_swapped( map + (size_t) irb->map_row * irb->pitch,
			    irb->map_buffer,
			    (size_t) irb->map_rows * irb->pitch, irb->cpp );
   }

   free( irb->map_buffer );
   irb->map_buffer = NULL;
}


static void
i810SpanRenderStart( struct gl_context *ctx )
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);

   i810FlushCmdBuf( imesa );
   _swrast_span_render_start( ctx );
}

static void
i810SpanRenderFinish( struct gl_context *ctx )
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);

   _swrast_flush( ctx );
   _swrast_span_render_finish( ctx );

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer) &&
       _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
      imesa->front_buffer_dirty = GL_TRUE;
}


void i810InitRenderbufferFuncs( struct dd_function_table *functions )
{
   functions->MapRenderbuffer = i810MapRenderbuffer;
   functions->UnmapRenderbuffer = i810UnmapRenderbuffer;
}

void i810InitSpanFuncs( struct gl_context *ctx )
{
   struct swrast_device_driver *swdd = _swrast_GetDeviceDriverReference(ctx);

   swdd->SpanRenderStart = i810SpanRenderStart;
   swdd->SpanRenderFinish = i810SpanRenderFinish;
}
