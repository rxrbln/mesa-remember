/**************************************************************************

Copyright 2000 Silicon Integrated Systems Corp, Inc., HsinChu, Taiwan.
Copyright 2003 Eric Anholt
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
ERIC ANHOLT OR SILICON INTEGRATED SYSTEMS CORP BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Sung-Ching Lin <sclin@sis.com.tw>
 *   Eric Anholt <anholt@FreeBSD.org>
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

#include "sis_context.h"
#include "sis_ioctl.h"
#include "sis_span.h"
#include "sis_swap.h"

#define SIS_RB_CLASS 0x73697372	/* "sisr" */

static void
sisDeleteRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   free( sis_renderbuffer(rb)->map_buffer );
   sis_bo_reference( &sis_renderbuffer(rb)->bo, NULL );
   _mesa_delete_renderbuffer( ctx, rb );
}

/* Window renderbuffers are sized by the window system, see
 * sis_update_renderbuffers.
 */
static GLboolean
sisAllocWindowStorage( struct gl_context *ctx, struct gl_renderbuffer *rb,
		       GLenum internalFormat, GLuint width, GLuint height )
{
   rb->Width = width;
   rb->Height = height;
   rb->InternalFormat = internalFormat;
   return GL_TRUE;
}

struct sis_renderbuffer *
sis_create_renderbuffer( mesa_format format, __DRIdrawable *driDrawPriv )
{
   struct sis_renderbuffer *srb = CALLOC_STRUCT( sis_renderbuffer );
   struct gl_renderbuffer *rb;

   if (!srb)
      return NULL;

   rb = &srb->base.Base;
   _mesa_init_renderbuffer( rb, 0 );
   rb->ClassID = SIS_RB_CLASS;
   rb->Format = format;
   rb->_BaseFormat = _mesa_get_format_base_format( format );
   rb->InternalFormat = _mesa_get_format_base_format( format );
   rb->Delete = sisDeleteRenderbuffer;
   rb->AllocStorage = sisAllocWindowStorage;

   srb->cpp = _mesa_get_format_bytes( format );
   srb->dPriv = driDrawPriv;
   return srb;
}

/*
 * An RGB565 buffer with 6326 alpha planes is mapped as a B8G8R8A8 copy of
 * the rows y ... y + h - 1 (top to bottom) and columns x ... x + w - 1.
 */
static GLubyte *
sis_map_alpha( struct sis_renderbuffer *srb, GLuint x, GLuint y, GLuint w,
	       GLuint h )
{
   struct sis_renderbuffer *arb = srb->alpha_rb;
   GLubyte *cmap = sis_bo_map( srb->bo ), *amap = sis_bo_map( arb->bo );
   GLubyte *buf, *row;
   GLuint i, j;

   if (!cmap || !amap)
      return NULL;
   buf = malloc( (size_t) w * h * 4 + w * 2 );
   if (!buf)
      return NULL;
   row = buf + (size_t) w * h * 4;

   for (j = 0; j < h; j++) {
      const uint16_t *c = (const uint16_t *) row;
      const GLubyte *a = amap + (size_t) (y + j) * arb->pitch + x;
      uint32_t *d = (uint32_t *) (buf + (size_t) j * w * 4);

      sis_copy_swapped( row, cmap + (size_t) (y + j) * srb->pitch + x * 2,
			w * 2, 2 );
      for (i = 0; i < w; i++) {
	 const uint16_t p = c[i];
	 const GLuint r = p >> 11, g = (p >> 5) & 0x3f, b = p & 0x1f;

	 d[i] = (uint32_t) a[i] << 24 |
		((r << 3) | (r >> 2)) << 16 | ((g << 2) | (g >> 4)) << 8 |
		((b << 3) | (b >> 2));
      }
   }
   return buf;
}

static void
sis_unmap_alpha( struct sis_renderbuffer *srb )
{
   struct sis_renderbuffer *arb = srb->alpha_rb;
   const GLuint x = srb->map_x, w = srb->map_w, y = srb->map_row;
   GLubyte *cmap = sis_bo_map( srb->bo ), *amap = sis_bo_map( arb->bo );
   uint16_t *c = (uint16_t *) (srb->map_buffer + (size_t) w * srb->map_rows * 4);
   GLuint i, j;

   if (!cmap || !amap)
      return;

   for (j = 0; j < srb->map_rows; j++) {
      const uint32_t *s = (const uint32_t *)
			  (srb->map_buffer + (size_t) j * w * 4);
      GLubyte *a = amap + (size_t) (y + j) * arb->pitch + x;

      for (i = 0; i < w; i++) {
	 const uint32_t p = s[i];

	 c[i] = (((p >> 16 & 0xff) * 31 + 127) / 255) << 11 |
		(((p >> 8 & 0xff) * 63 + 127) / 255) << 5 |
		((p & 0xff) * 31 + 127) / 255;
	 a[i] = p >> 24;
      }
      sis_copy_swapped( cmap + (size_t) (y + j) * srb->pitch + x * 2, c,
			w * 2, 2 );
   }
}

static void
sisMapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb,
		    GLuint x, GLuint y, GLuint w, GLuint h,
		    GLbitfield mode, GLubyte **out_map, GLint *out_stride,
		    bool flip_y )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   struct sis_renderbuffer *srb = sis_renderbuffer(rb);
   GLubyte *map;
   GLint stride;

   if (rb->ClassID != SIS_RB_CLASS) {
      _swrast_map_soft_renderbuffer( ctx, rb, x, y, w, h, mode,
				     out_map, out_stride, flip_y );
      return;
   }

   /* driver does not support GL_FRAMEBUFFER_FLIP_Y_MESA */
   assert((rb->Name == 0) == flip_y);

   if (!srb->bo) {
      *out_map = NULL;
      *out_stride = 0;
      return;
   }

   sisWaitRenderbuffer( smesa, srb, mode );

   if (srb->alpha_rb) {
      const GLuint row = (rb->Name == 0) ? rb->Height - y - h : y;

      if (srb->alpha_rb->bo)
	 sisWaitRenderbuffer( smesa, srb->alpha_rb, mode );
      srb->map_buffer = srb->alpha_rb->bo ?
			sis_map_alpha( srb, x, row, w, h ) : NULL;
      if (!srb->map_buffer) {
	 *out_map = NULL;
	 *out_stride = 0;
	 return;
      }
      srb->map_mode = mode;
      srb->map_row = row;
      srb->map_rows = h;
      srb->map_x = x;
      srb->map_w = w;

      stride = w * 4;
      map = srb->map_buffer;
      if (rb->Name == 0) {
	 map += stride * (h - 1);
	 stride = -stride;
      }
      *out_map = map;
      *out_stride = stride;
      return;
   }

   map = sis_bo_map( srb->bo );
   if (!map) {
      *out_map = NULL;
      *out_stride = 0;
      return;
   }

   stride = srb->pitch;

   /* Map a converted copy of the rows if the byte order differs */
   if (sis_swap_needed( srb->cpp )) {
      const GLuint row = (rb->Name == 0) ? rb->Height - y - h : y;

      srb->map_buffer = malloc( (size_t) h * stride );
      if (!srb->map_buffer) {
	 *out_map = NULL;
	 *out_stride = 0;
	 return;
      }
      sis_copy_swapped( srb->map_buffer, map + (size_t) row * stride,
			(size_t) h * stride, srb->cpp );
      srb->map_mode = mode;
      srb->map_row = row;
      srb->map_rows = h;

      map = srb->map_buffer;
      if (rb->Name == 0) {
	 map += stride * (h - 1);
	 stride = -stride;
      }
      *out_map = map + x * srb->cpp;
      *out_stride = stride;
      return;
   }

   /* Window system buffers are stored top to bottom */
   if (rb->Name == 0) {
      map += stride * (rb->Height - 1);
      stride = -stride;
   }

   map += x * srb->cpp;
   map += (GLint) y * stride;

   *out_map = map;
   *out_stride = stride;
}

static void
sisUnmapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   struct sis_renderbuffer *srb = sis_renderbuffer(rb);

   if (rb->ClassID != SIS_RB_CLASS) {
      _swrast_unmap_soft_renderbuffer( ctx, rb );
      return;
   }

   if (!srb->map_buffer)
      return;

   if (srb->alpha_rb) {
      if (srb->map_mode & GL_MAP_WRITE_BIT)
	 sis_unmap_alpha( srb );
   } else if (srb->map_mode & GL_MAP_WRITE_BIT) {
      GLubyte *map = sis_bo_map( srb->bo );

      if (map)
	 sis_copy_swapped( map + (size_t) srb->map_row * srb->pitch,
			   srb->map_buffer, (size_t) srb->map_rows * srb->pitch,
			   srb->cpp );
   }

   free( srb->map_buffer );
   srb->map_buffer = NULL;
}

void
sisSpanRenderStart( struct gl_context *ctx )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);

   sisFlushCmdBuf( smesa );
   _swrast_span_render_start( ctx );
}

void
sisSpanRenderFinish( struct gl_context *ctx )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);

   _swrast_flush( ctx );
   _swrast_span_render_finish( ctx );

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer) &&
       _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
      smesa->front_buffer_dirty = GL_TRUE;
}

void
sisInitRenderbufferFuncs( struct dd_function_table *functions )
{
   functions->MapRenderbuffer = sisMapRenderbuffer;
   functions->UnmapRenderbuffer = sisUnmapRenderbuffer;
}

void
sisDDInitSpanFuncs( struct gl_context *ctx )
{
   struct swrast_device_driver *swdd = _swrast_GetDeviceDriverReference(ctx);

   swdd->SpanRenderStart = sisSpanRenderStart;
   swdd->SpanRenderFinish = sisSpanRenderFinish;
}
