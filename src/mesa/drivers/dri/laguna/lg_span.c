/*
 * After the s3v driver by Max Lingua <sunmax@libero.it>.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * Renderbuffer mapping of the DRI2 port, replacing the DRI1 span functions.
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

#include "lg_context.h"
#include "lg_ioctl.h"
#include "lg_span.h"
#include "lg_swap.h"

#define LG_RB_CLASS 0x6c67726e	/* "lgrn" */


static void
lgDeleteRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   free( lg_renderbuffer(rb)->map_buffer );
   free( lg_renderbuffer(rb)->scratch );
   lg_bo_reference( &lg_renderbuffer(rb)->bo, NULL );
   _mesa_delete_renderbuffer( ctx, rb );
}

/* Window renderbuffers are sized by the window system, see
 * lg_update_renderbuffers.
 */
static GLboolean
lgAllocWindowStorage( struct gl_context *ctx, struct gl_renderbuffer *rb,
		       GLenum internalFormat, GLuint width, GLuint height )
{
   rb->Width = width;
   rb->Height = height;
   rb->InternalFormat = internalFormat;
   return GL_TRUE;
}

struct lg_renderbuffer *
lg_create_renderbuffer( mesa_format format, __DRIdrawable *driDrawPriv )
{
   struct lg_renderbuffer *mrb = CALLOC_STRUCT( lg_renderbuffer );
   struct gl_renderbuffer *rb;

   if (!mrb)
      return NULL;

   rb = &mrb->base.Base;
   _mesa_init_renderbuffer( rb, 0 );
   rb->ClassID = LG_RB_CLASS;
   rb->Format = format;
   rb->_BaseFormat = _mesa_get_format_base_format( format );
   rb->InternalFormat = _mesa_get_format_base_format( format );
   rb->Delete = lgDeleteRenderbuffer;
   rb->AllocStorage = lgAllocWindowStorage;

   mrb->cpp = _mesa_get_format_bytes( format );
   mrb->dPriv = driDrawPriv;
   return mrb;
}

static void
lgMapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb,
		    GLuint x, GLuint y, GLuint w, GLuint h,
		    GLbitfield mode, GLubyte **out_map, GLint *out_stride,
		    bool flip_y )
{
   lgContextPtr lmesa = LG_CONTEXT(ctx);
   struct lg_renderbuffer *mrb = lg_renderbuffer(rb);
   GLubyte *map;
   GLint stride;

   if (rb->ClassID != LG_RB_CLASS) {
      _swrast_map_soft_renderbuffer( ctx, rb, x, y, w, h, mode,
				     out_map, out_stride, flip_y );
      return;
   }

   /* driver does not support GL_FRAMEBUFFER_FLIP_Y_MESA */
   assert((rb->Name == 0) == flip_y);

   /* Without a buffer from the X server the fallback draws into a store
    * nothing displays (no pixels owned)
    */
   if (!mrb->bo) {
      const size_t stride = MAX2( rb->Width, 1 ) * MAX2( mrb->cpp, 1 );
      const size_t size = stride * MAX2( rb->Height, 1 );

      if (mrb->scratch_size < size) {
	 free( mrb->scratch );
	 mrb->scratch = calloc( 1, size );
	 mrb->scratch_size = mrb->scratch ? size : 0;
      }
      *out_map = mrb->scratch ? mrb->scratch + y * stride + x * mrb->cpp : NULL;
      *out_stride = stride;
      return;
   }

   lgWaitRenderbuffer( lmesa, mrb, mode );
   lg_trace("M rb %u %ux%u+%u+%u mode %x\n", mrb->bo->handle, w, h, x, y, mode);

   map = lg_bo_map( mrb->bo );
   if (!map) {
      *out_map = NULL;
      *out_stride = 0;
      return;
   }

   stride = mrb->pitch;

   /* Map a converted copy of the rows if the byte order differs */
   if (lg_swap_needed( mrb->cpp, 0 )) {
      const GLuint row = (rb->Name == 0) ? rb->Height - y - h : y;

      mrb->map_buffer = malloc( (size_t) h * stride );
      if (!mrb->map_buffer) {
	 *out_map = NULL;
	 *out_stride = 0;
	 return;
      }
      lg_copy_swapped( mrb->map_buffer, map + (size_t) row * stride,
			(size_t) h * stride, mrb->cpp,
			0 );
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
lgUnmapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   struct lg_renderbuffer *mrb = lg_renderbuffer(rb);

   if (rb->ClassID != LG_RB_CLASS) {
      _swrast_unmap_soft_renderbuffer( ctx, rb );
      return;
   }

   lg_trace("U rb %u\n", mrb->bo ? mrb->bo->handle : 0);
   if (!mrb->map_buffer)
      return;

   if (mrb->map_mode & GL_MAP_WRITE_BIT) {
      GLubyte *map = lg_bo_map( mrb->bo );

      if (map)
	 lg_copy_swapped( map + (size_t) mrb->map_row * mrb->pitch,
			   mrb->map_buffer, (size_t) mrb->map_rows * mrb->pitch,
			   mrb->cpp, 0 );
   }

   free( mrb->map_buffer );
   mrb->map_buffer = NULL;
}


static void
lgSpanRenderStart( struct gl_context *ctx )
{
   lgContextPtr lmesa = LG_CONTEXT(ctx);

   lgFlushCmdBuf( lmesa );
   _swrast_span_render_start( ctx );
}

static void
lgSpanRenderFinish( struct gl_context *ctx )
{
   lgContextPtr lmesa = LG_CONTEXT(ctx);

   _swrast_flush( ctx );
   _swrast_span_render_finish( ctx );

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer) &&
       _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
      lmesa->front_buffer_dirty = GL_TRUE;
}


void lgInitRenderbufferFuncs( struct dd_function_table *functions )
{
   functions->MapRenderbuffer = lgMapRenderbuffer;
   functions->UnmapRenderbuffer = lgUnmapRenderbuffer;
}

void lgInitSpanFuncs( struct gl_context *ctx )
{
   struct swrast_device_driver *swdd = _swrast_GetDeviceDriverReference(ctx);

   swdd->SpanRenderStart = lgSpanRenderStart;
   swdd->SpanRenderFinish = lgSpanRenderFinish;
}
