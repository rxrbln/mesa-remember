/*
 * Copyright 2000-2001 VA Linux Systems, Inc.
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
 * VA LINUX SYSTEMS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors:
 *    Keith Whitwell <keith@tungstengraphics.com>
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

#include "mgadd.h"
#include "mgacontext.h"
#include "mgaioctl.h"
#include "mgaspan.h"
#include "mga_xmesa.h"
#include "mga_swap.h"
#include "mgatex.h"

#define MGA_RB_CLASS 0x6d676172	/* "mgar" */


static void
mgaDeleteRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   free( mga_renderbuffer(rb)->map_buffer );
   mga_bo_reference( &mga_renderbuffer(rb)->bo, NULL );
   _mesa_delete_renderbuffer( ctx, rb );
}

/* Window renderbuffers are sized by the window system, see
 * mga_update_renderbuffers.
 */
static GLboolean
mgaAllocWindowStorage( struct gl_context *ctx, struct gl_renderbuffer *rb,
		       GLenum internalFormat, GLuint width, GLuint height )
{
   rb->Width = width;
   rb->Height = height;
   rb->InternalFormat = internalFormat;
   return GL_TRUE;
}

struct mga_renderbuffer *
mga_create_renderbuffer( mesa_format format, __DRIdrawable *driDrawPriv )
{
   struct mga_renderbuffer *mrb = CALLOC_STRUCT( mga_renderbuffer );
   struct gl_renderbuffer *rb;

   if (!mrb)
      return NULL;

   rb = &mrb->base.Base;
   _mesa_init_renderbuffer( rb, 0 );
   rb->ClassID = MGA_RB_CLASS;
   rb->Format = format;
   rb->_BaseFormat = _mesa_get_format_base_format( format );
   rb->InternalFormat = _mesa_get_format_base_format( format );
   rb->Delete = mgaDeleteRenderbuffer;
   rb->AllocStorage = mgaAllocWindowStorage;

   mrb->cpp = _mesa_get_format_bytes( format );
   mrb->dPriv = driDrawPriv;
   return mrb;
}

static void
mgaMapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb,
		    GLuint x, GLuint y, GLuint w, GLuint h,
		    GLbitfield mode, GLubyte **out_map, GLint *out_stride,
		    bool flip_y )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   struct mga_renderbuffer *mrb = mga_renderbuffer(rb);
   GLubyte *map;
   GLint stride;

   if (rb->ClassID != MGA_RB_CLASS) {
      /* Render to texture: a tree image lives in the texture's buffer
       * object, swrast's buffer of the attachment is empty
       */
      if (rb->TexImage && mga_tex_image( rb->TexImage )->in_tree) {
	 ctx->Driver.MapTextureImage( ctx, rb->TexImage, 0, x, y, w, h, mode,
				      out_map, out_stride );
	 return;
      }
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

   mgaWaitRenderbuffer( mmesa, mrb, mode );

   map = mga_bo_map( mrb->bo );
   if (!map) {
      *out_map = NULL;
      *out_stride = 0;
      return;
   }

   stride = mrb->pitch;

   /* Map a converted copy of the rows if the byte order differs */
   if (mga_swap_needed( mrb->cpp, mmesa->mgaScreen->aperture_swap )) {
      const GLuint row = (rb->Name == 0) ? rb->Height - y - h : y;

      mrb->map_buffer = malloc( (size_t) h * stride );
      if (!mrb->map_buffer) {
	 *out_map = NULL;
	 *out_stride = 0;
	 return;
      }
      mga_copy_swapped( mrb->map_buffer, map + (size_t) row * stride,
			(size_t) h * stride, mrb->cpp,
			mmesa->mgaScreen->aperture_swap );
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
mgaUnmapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   struct mga_renderbuffer *mrb = mga_renderbuffer(rb);

   if (rb->ClassID != MGA_RB_CLASS) {
      if (rb->TexImage && mga_tex_image( rb->TexImage )->in_tree)
	 ctx->Driver.UnmapTextureImage( ctx, rb->TexImage, 0 );
      else
	 _swrast_unmap_soft_renderbuffer( ctx, rb );
      return;
   }

   if (!mrb->map_buffer)
      return;

   if (mrb->map_mode & GL_MAP_WRITE_BIT) {
      GLubyte *map = mga_bo_map( mrb->bo );

      if (map)
	 mga_copy_swapped( map + (size_t) mrb->map_row * mrb->pitch,
			   mrb->map_buffer, (size_t) mrb->map_rows * mrb->pitch,
			   mrb->cpp, mmesa->mgaScreen->aperture_swap );
   }

   free( mrb->map_buffer );
   mrb->map_buffer = NULL;
}


static void
mgaSpanRenderStart( struct gl_context *ctx )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);

   mgaFlushCmdBuf( mmesa );
   _swrast_span_render_start( ctx );
}

static void
mgaSpanRenderFinish( struct gl_context *ctx )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);

   _swrast_flush( ctx );
   _swrast_span_render_finish( ctx );

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer) &&
       _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
      mmesa->front_buffer_dirty = GL_TRUE;
}


void mgaInitRenderbufferFuncs( struct dd_function_table *functions )
{
   functions->MapRenderbuffer = mgaMapRenderbuffer;
   functions->UnmapRenderbuffer = mgaUnmapRenderbuffer;
}

void mgaDDInitSpanFuncs( struct gl_context *ctx )
{
   struct swrast_device_driver *swdd = _swrast_GetDeviceDriverReference(ctx);

   swdd->SpanRenderStart = mgaSpanRenderStart;
   swdd->SpanRenderFinish = mgaSpanRenderFinish;
}
