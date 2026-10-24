/*
 * Author: Max Lingua <sunmax@libero.it>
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

#include "s3v_context.h"
#include "s3v_ioctl.h"
#include "s3v_span.h"
#include "s3v_swap.h"

#define S3V_RB_CLASS 0x73337672	/* "s3vr" */


static void
s3vDeleteRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   free( s3v_renderbuffer(rb)->map_buffer );
   s3v_bo_reference( &s3v_renderbuffer(rb)->bo, NULL );
   _mesa_delete_renderbuffer( ctx, rb );
}

/* Window renderbuffers are sized by the window system, see
 * s3v_update_renderbuffers.
 */
static GLboolean
s3vAllocWindowStorage( struct gl_context *ctx, struct gl_renderbuffer *rb,
		       GLenum internalFormat, GLuint width, GLuint height )
{
   rb->Width = width;
   rb->Height = height;
   rb->InternalFormat = internalFormat;
   return GL_TRUE;
}

struct s3v_renderbuffer *
s3v_create_renderbuffer( mesa_format format, __DRIdrawable *driDrawPriv )
{
   struct s3v_renderbuffer *mrb = CALLOC_STRUCT( s3v_renderbuffer );
   struct gl_renderbuffer *rb;

   if (!mrb)
      return NULL;

   rb = &mrb->base.Base;
   _mesa_init_renderbuffer( rb, 0 );
   rb->ClassID = S3V_RB_CLASS;
   rb->Format = format;
   rb->_BaseFormat = _mesa_get_format_base_format( format );
   rb->InternalFormat = _mesa_get_format_base_format( format );
   rb->Delete = s3vDeleteRenderbuffer;
   rb->AllocStorage = s3vAllocWindowStorage;

   mrb->cpp = _mesa_get_format_bytes( format );
   mrb->dPriv = driDrawPriv;
   return mrb;
}

static void
s3vMapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb,
		    GLuint x, GLuint y, GLuint w, GLuint h,
		    GLbitfield mode, GLubyte **out_map, GLint *out_stride,
		    bool flip_y )
{
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);
   struct s3v_renderbuffer *mrb = s3v_renderbuffer(rb);
   GLubyte *map;
   GLint stride;

   if (rb->ClassID != S3V_RB_CLASS) {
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

   s3vWaitRenderbuffer( vmesa, mrb, mode );

   map = s3v_bo_map( mrb->bo );
   if (!map) {
      *out_map = NULL;
      *out_stride = 0;
      return;
   }

   stride = mrb->pitch;

   /* Map a converted copy of the rows if the byte order differs */
   if (s3v_swap_needed( mrb->cpp, vmesa->s3vScreen->aperture_swap )) {
      const GLuint row = (rb->Name == 0) ? rb->Height - y - h : y;

      mrb->map_buffer = malloc( (size_t) h * stride );
      if (!mrb->map_buffer) {
	 *out_map = NULL;
	 *out_stride = 0;
	 return;
      }
      s3v_copy_swapped( mrb->map_buffer, map + (size_t) row * stride,
			(size_t) h * stride, mrb->cpp,
			vmesa->s3vScreen->aperture_swap );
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
s3vUnmapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);
   struct s3v_renderbuffer *mrb = s3v_renderbuffer(rb);

   if (rb->ClassID != S3V_RB_CLASS) {
      _swrast_unmap_soft_renderbuffer( ctx, rb );
      return;
   }

   if (!mrb->map_buffer)
      return;

   if (mrb->map_mode & GL_MAP_WRITE_BIT) {
      GLubyte *map = s3v_bo_map( mrb->bo );

      if (map)
	 s3v_copy_swapped( map + (size_t) mrb->map_row * mrb->pitch,
			   mrb->map_buffer, (size_t) mrb->map_rows * mrb->pitch,
			   mrb->cpp, vmesa->s3vScreen->aperture_swap );
   }

   free( mrb->map_buffer );
   mrb->map_buffer = NULL;
}


static void
s3vSpanRenderStart( struct gl_context *ctx )
{
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);

   s3vFlushCmdBuf( vmesa );
   _swrast_span_render_start( ctx );
}

static void
s3vSpanRenderFinish( struct gl_context *ctx )
{
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);

   _swrast_flush( ctx );
   _swrast_span_render_finish( ctx );

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer) &&
       _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
      vmesa->front_buffer_dirty = GL_TRUE;
}


void s3vInitRenderbufferFuncs( struct dd_function_table *functions )
{
   functions->MapRenderbuffer = s3vMapRenderbuffer;
   functions->UnmapRenderbuffer = s3vUnmapRenderbuffer;
}

void s3vInitSpanFuncs( struct gl_context *ctx )
{
   struct swrast_device_driver *swdd = _swrast_GetDeviceDriverReference(ctx);

   swdd->SpanRenderStart = s3vSpanRenderStart;
   swdd->SpanRenderFinish = s3vSpanRenderFinish;
}
