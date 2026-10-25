/*
 * Copyright 1998-2003 VIA Technologies, Inc. All Rights Reserved.
 * Copyright 2001-2003 S3 Graphics, Inc. All Rights Reserved.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sub license,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
 * VIA, S3 GRAPHICS, AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

/**
 * \file savagespan.c
 * CPU access to the tiled renderbuffers: mapped rectangles are copied
 * through a linear staging buffer object with the 2D engine.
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
#include "util/u_memory.h"

#include "savagecontext.h"
#include "savageioctl.h"
#include "savagespan.h"
#include "savage_swap.h"

#define SAVAGE_RB_CLASS 0x53415652	/* "SAVR" */


static void
savageDeleteRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   struct savage_renderbuffer *srb = savage_renderbuffer(rb);

   free( srb->map_buffer );
   savage_bo_reference( &srb->map_bo, NULL );
   savage_bo_reference( &srb->bo, NULL );
   _mesa_delete_renderbuffer( ctx, rb );
}

/* Window renderbuffers are sized by the window system, see
 * savage_update_renderbuffers.
 */
static GLboolean
savageAllocWindowStorage( struct gl_context *ctx, struct gl_renderbuffer *rb,
                          GLenum internalFormat, GLuint width, GLuint height )
{
   rb->Width = width;
   rb->Height = height;
   rb->InternalFormat = internalFormat;
   return GL_TRUE;
}

struct savage_renderbuffer *
savage_create_renderbuffer( mesa_format format, __DRIdrawable *driDrawPriv )
{
   struct savage_renderbuffer *srb = CALLOC_STRUCT( savage_renderbuffer );
   struct gl_renderbuffer *rb;

   if (!srb)
      return NULL;

   rb = &srb->base.Base;
   _mesa_init_renderbuffer( rb, 0 );
   rb->ClassID = SAVAGE_RB_CLASS;
   rb->Format = format;
   rb->_BaseFormat = _mesa_get_format_base_format( format );
   rb->InternalFormat = _mesa_get_format_base_format( format );
   rb->Delete = savageDeleteRenderbuffer;
   rb->AllocStorage = savageAllocWindowStorage;

   srb->cpp = _mesa_get_format_bytes( format );
   srb->dPriv = driDrawPriv;
   return srb;
}

static GLboolean
savage_is_depth( const struct savage_renderbuffer *srb )
{
   const GLenum base = srb->base.Base._BaseFormat;

   return base == GL_DEPTH_COMPONENT || base == GL_DEPTH_STENCIL;
}

/* Depth is stored reversed (and optionally as float), see
 * savageCalcViewport.  The conversion is its own inverse for integers.
 */
static void
savage_convert_depth( savageContextPtr imesa, struct savage_renderbuffer *srb,
                      GLubyte *row, GLuint w, GLboolean to_hw )
{
   GLuint i;

   if (srb->cpp == 2) {
      uint16_t *p = (uint16_t *) row;

      for (i = 0; i < w; i++) {
         if (!imesa->float_depth)
            p[i] = 0xffff - p[i];
         else if (to_hw)
            p[i] = savageEncodeFloat16( 1.0 - p[i] / 65535.0 );
         else
            p[i] = (uint16_t) ((1.0 - savageDecodeFloat16( p[i] )) * 65535.0);
      }
   } else {
      uint32_t *p = (uint32_t *) row;

      for (i = 0; i < w; i++) {
         uint32_t d = p[i] & 0x00ffffff;

         if (!imesa->float_depth)
            d = 0x00ffffff - d;
         else if (to_hw)
            d = savageEncodeFloat24( 1.0 - d / 16777215.0 );
         else
            d = (uint32_t) ((1.0 - savageDecodeFloat24( d )) * 16777215.0);
         p[i] = (p[i] & 0xff000000) | d;
      }
   }
}

/* Copy rows between the staging map and the host copy of a mapping */
static void
savage_copy_rows( savageContextPtr imesa, struct savage_renderbuffer *srb,
                  GLubyte *bo_map, GLuint bo_pitch, GLboolean to_hw )
{
   const unsigned swap = imesa->savageScreen->aperture_swap;
   const GLuint bytes = srb->map_w * srb->cpp;
   const GLboolean depth = savage_is_depth(srb);
   GLuint y;

   for (y = 0; y < srb->map_h; y++) {
      GLubyte *host = srb->map_buffer + y * srb->map_pitch;
      GLubyte *hw = bo_map + y * bo_pitch;

      if (to_hw) {
         if (depth)
            savage_convert_depth(imesa, srb, host, srb->map_w, GL_TRUE);
         savage_copy_swapped(hw, host, bytes, srb->cpp, swap);
      } else {
         savage_copy_swapped(host, hw, bytes, srb->cpp, swap);
         if (depth)
            savage_convert_depth(imesa, srb, host, srb->map_w, GL_FALSE);
      }
   }
}

/* A buffer the engine filled completely needs no readback: the copy is
 * filled on the CPU with the value of the last fills
 */
void
savageRenderbufferFilled( struct savage_renderbuffer *srb,
                          GLint x, GLint y, GLint w, GLint h,
                          GLuint value, GLuint mask )
{
   const GLuint full = srb->cpp == 2 ? 0xffff : 0xffffffff;

   value &= full;
   mask &= full;
   if (x > 0 || y > 0 || x + w < (GLint) srb->base.Base.Width ||
       y + h < (GLint) srb->base.Base.Height)
      srb->fill_known = GL_FALSE;
   else if (mask == full) {
      srb->fill_known = GL_TRUE;
      srb->fill_value = value;
   } else if (srb->fill_known)
      srb->fill_value = (srb->fill_value & ~mask) | (value & mask);
}

static void
savage_fill_rows( savageContextPtr imesa, struct savage_renderbuffer *srb )
{
   GLuint x, y;

   for (y = 0; y < srb->map_h; y++) {
      GLubyte *row = srb->map_buffer + y * srb->map_pitch;

      if (srb->cpp == 2) {
	 uint16_t *p = (uint16_t *) row;

	 for (x = 0; x < srb->map_w; x++)
	    p[x] = srb->fill_value;
      } else {
	 uint32_t *p = (uint32_t *) row;

	 for (x = 0; x < srb->map_w; x++)
	    p[x] = srb->fill_value;
      }
      if (savage_is_depth(srb))
	 savage_convert_depth(imesa, srb, row, srb->map_w, GL_FALSE);
   }
}

/* Linear staging buffer of the mapped rectangle, reused while big enough */
static GLboolean
savage_staging( savageContextPtr imesa, struct savage_renderbuffer *srb,
                struct savage_surface *lin )
{
   const uint64_t size = ALIGN((uint64_t) srb->map_pitch * srb->map_h, 4096);

   if (!srb->map_bo || srb->map_bo->size < size) {
      struct savage_bo *bo = savage_bo_create( &imesa->savageScreen->bom, size,
                                               SAVAGE_GEM_DOMAIN_VRAM );
      if (!bo)
         return GL_FALSE;
      savage_bo_reference( &srb->map_bo, NULL );
      srb->map_bo = bo;
   }

   lin->bo = srb->map_bo;
   lin->offset = 0;
   lin->pitch = srb->map_pitch;
   lin->cpp = srb->cpp;
   lin->tiled = GL_FALSE;
   return GL_TRUE;
}

/* Wait for the GPU to finish with a buffer before CPU access */
static void
savage_wait_bo( savageContextPtr imesa, struct savage_bo *bo, uint32_t flags )
{
   if (savage_cmdbuf_references(&imesa->cmdbuf, bo) || imesa->vb_used)
      savageFlushCmdBuf(imesa);
   savage_bo_wait(bo, flags);
}

/* Copies of the back and depth buffers stay valid between mappings until
 * the engine uses the buffer, the front buffer belongs to the window system.
 */
static GLboolean
savage_cacheable( const struct savage_renderbuffer *srb )
{
   const struct savage_framebuffer *sfb =
      srb->dPriv ? srb->dPriv->driverPrivate : NULL;

   return srb->tiled && sfb &&
	  (srb == sfb->color_rb[1] || srb == sfb->depth_rb);
}

/* Write the host copy back into the buffer */
static void
savage_write_back( savageContextPtr imesa, struct savage_renderbuffer *srb )
{
   struct savage_surface surf, lin;
   GLubyte *bo_map;

   if (srb->tiled) {
      lin.bo = srb->map_bo;
      lin.offset = 0;
      lin.pitch = srb->map_pitch;
      lin.cpp = srb->cpp;
      lin.tiled = GL_FALSE;

      savage_wait_bo( imesa, lin.bo, 0 );
      bo_map = savage_bo_map( lin.bo );
      if (bo_map) {
	 savage_copy_rows( imesa, srb, bo_map, lin.pitch, GL_TRUE );
	 savageRenderbufferSurface( srb, &surf );
	 if (!savageBlitSurface( imesa, &lin, 0, 0, &surf,
				 srb->map_x, srb->map_y,
				 srb->map_w, srb->map_h ))
	    fprintf(stderr, "savage: renderbuffer write back of %ux%u failed\n",
		    srb->map_w, srb->map_h);
      }
   } else {
      bo_map = savage_bo_map( srb->bo );
      if (bo_map)
	 savage_copy_rows( imesa, srb, bo_map + srb->offset +
			   (size_t) srb->map_y * srb->pitch +
			   srb->map_x * srb->cpp, srb->pitch, GL_TRUE );
   }
}

/* Write deferred CPU changes back before the engine or the window system
 * reads the buffer.
 */
void
savageRenderbufferSync( savageContextPtr imesa, struct savage_renderbuffer *srb )
{
   if (srb && srb->map_dirty && !srb->map_count) {
      srb->map_dirty = GL_FALSE;
      savage_write_back( imesa, srb );
   }
}

/* Drop the host copy before the engine writes the buffer */
void
savageRenderbufferRelease( savageContextPtr imesa,
			   struct savage_renderbuffer *srb )
{
   if (!srb || !srb->map_buffer || srb->map_count)
      return;
   savageRenderbufferSync( imesa, srb );
   free( srb->map_buffer );
   srb->map_buffer = NULL;
}

/* Deferred changes of the window buffers before a flush */
void
savageSyncRenderbuffers( savageContextPtr imesa )
{
   struct gl_context *ctx = &imesa->glCtx;
   struct gl_framebuffer *fbs[2] = { ctx->DrawBuffer, ctx->ReadBuffer };
   unsigned i, j;

   for (i = 0; i < 2; i++) {
      struct savage_framebuffer *sfb;

      if (!fbs[i] || !_mesa_is_winsys_fbo(fbs[i]) ||
	  fbs[i] == _mesa_get_incomplete_framebuffer())
	 continue;
      sfb = (struct savage_framebuffer *) fbs[i];
      for (j = 0; j < 2; j++)
	 savageRenderbufferSync( imesa, sfb->color_rb[j] );
      savageRenderbufferSync( imesa, sfb->depth_rb );
   }
}

static void
savageMapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb,
                       GLuint x, GLuint y, GLuint w, GLuint h,
                       GLbitfield mode, GLubyte **out_map, GLint *out_stride,
                       bool flip_y )
{
   savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
   struct savage_renderbuffer *srb = savage_renderbuffer(rb);
   struct savage_surface surf, lin;
   GLubyte *map, *bo_map;
   GLint stride;
   GLuint ty;

   if (rb->ClassID != SAVAGE_RB_CLASS) {
      _swrast_map_soft_renderbuffer( ctx, rb, x, y, w, h, mode,
                                     out_map, out_stride, flip_y );
      return;
   }

   /* driver does not support GL_FRAMEBUFFER_FLIP_Y_MESA */
   assert((rb->Name == 0) == flip_y);

   *out_map = NULL;
   *out_stride = 0;
   if (!srb->bo || !w || !h)
      return;

   /* Window system buffers are stored top to bottom */
   ty = (rb->Name == 0) ? rb->Height - y - h : y;

   /* A cached copy outside the request is written back and dropped */
   if (srb->map_buffer && !srb->map_count &&
       (x < srb->map_x || ty < srb->map_y ||
	x + w > srb->map_x + srb->map_w || ty + h > srb->map_y + srb->map_h))
      savageRenderbufferRelease( imesa, srb );

   /* swrast maps a buffer read and drawn at once a second time, the copy
    * of the previous mapping is reused until the engine draws to the buffer
    */
   if (srb->map_buffer) {
      if (x < srb->map_x || ty < srb->map_y ||
	  x + w > srb->map_x + srb->map_w || ty + h > srb->map_y + srb->map_h) {
	 fprintf(stderr, "savage: nested renderbuffer mapping outside the first\n");
	 return;
      }
      srb->map_mode = srb->map_count++ ? srb->map_mode | mode : mode;
      map = srb->map_buffer + (size_t) (ty - srb->map_y) * srb->map_pitch +
	    (x - srb->map_x) * srb->cpp;
      stride = srb->map_pitch;
      goto out;
   }

   srb->map_x = x;
   srb->map_y = ty;
   srb->map_w = w;
   srb->map_h = h;
   srb->map_pitch = ALIGN(w * srb->cpp, 32);
   srb->map_mode = mode;
   srb->map_count = 1;
   srb->map_dirty = GL_FALSE;

   srb->map_buffer = malloc( (size_t) srb->map_pitch * h );
   if (!srb->map_buffer)
      return;

   if (srb->fill_known && savage_cacheable(srb)) {
      /* The staging buffer carries the write back */
      if (!savage_staging( imesa, srb, &lin )) {
         free( srb->map_buffer );
         srb->map_buffer = NULL;
         return;
      }
      if (!(mode & GL_MAP_INVALIDATE_RANGE_BIT) || !(mode & GL_MAP_WRITE_BIT))
	 savage_fill_rows( imesa, srb );
   } else if (srb->tiled) {
      if (!savage_staging( imesa, srb, &lin )) {
         free( srb->map_buffer );
         srb->map_buffer = NULL;
         return;
      }

      if (!(mode & GL_MAP_INVALIDATE_RANGE_BIT) || !(mode & GL_MAP_WRITE_BIT)) {
         savageRenderbufferSurface( srb, &surf );
         if (!savageBlitSurface( imesa, &surf, srb->map_x, srb->map_y,
                                 &lin, 0, 0, w, h ))
            fprintf(stderr, "savage: renderbuffer readback of %ux%u failed\n",
                    w, h);
         savage_wait_bo( imesa, lin.bo, SAVAGE_GEM_WAIT_READ );
         bo_map = savage_bo_map( lin.bo );
         if (bo_map)
            savage_copy_rows( imesa, srb, bo_map, lin.pitch, GL_FALSE );
      }
   } else {
      /* Linear buffers are copied directly through the aperture */
      savage_wait_bo( imesa, srb->bo,
                      (mode & GL_MAP_WRITE_BIT) ? 0 : SAVAGE_GEM_WAIT_READ );
      bo_map = savage_bo_map( srb->bo );
      if (!bo_map) {
         free( srb->map_buffer );
         srb->map_buffer = NULL;
         return;
      }
      savage_copy_rows( imesa, srb, bo_map + srb->offset + (size_t) srb->map_y * srb->pitch +
                        srb->map_x * srb->cpp, srb->pitch, GL_FALSE );
   }

   map = srb->map_buffer;
   stride = srb->map_pitch;
out:
   if (rb->Name == 0) {
      map += (size_t) stride * (h - 1);
      stride = -stride;
   }

   *out_map = map;
   *out_stride = stride;
}

static void
savageUnmapRenderbuffer( struct gl_context *ctx, struct gl_renderbuffer *rb )
{
   savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
   struct savage_renderbuffer *srb = savage_renderbuffer(rb);

   if (rb->ClassID != SAVAGE_RB_CLASS) {
      _swrast_unmap_soft_renderbuffer( ctx, rb );
      return;
   }

   if (!srb->map_buffer || !srb->map_count || --srb->map_count)
      return;

   if (srb->map_mode & GL_MAP_WRITE_BIT) {
      srb->map_dirty = GL_TRUE;
      srb->fill_known = GL_FALSE;
   }

   /* Cached copies are written back when the buffer is used next */
   if (!savage_cacheable(srb)) {
      savageRenderbufferRelease( imesa, srb );
   }
}


static void
savageSpanRenderStart( struct gl_context *ctx )
{
   savageContextPtr imesa = SAVAGE_CONTEXT(ctx);

   FLUSH_BATCH( imesa );
   _swrast_span_render_start( ctx );
}

static void
savageSpanRenderFinish( struct gl_context *ctx )
{
   savageContextPtr imesa = SAVAGE_CONTEXT(ctx);

   _swrast_flush( ctx );
   _swrast_span_render_finish( ctx );

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer) &&
       _mesa_is_front_buffer_drawing(ctx->DrawBuffer))
      imesa->front_buffer_dirty = GL_TRUE;
}


void savageInitRenderbufferFuncs( struct dd_function_table *functions )
{
   functions->MapRenderbuffer = savageMapRenderbuffer;
   functions->UnmapRenderbuffer = savageUnmapRenderbuffer;
}

void savageDDInitSpanFuncs( struct gl_context *ctx )
{
   struct swrast_device_driver *swdd = _swrast_GetDeviceDriverReference(ctx);

   swdd->SpanRenderStart = savageSpanRenderStart;
   swdd->SpanRenderFinish = savageSpanRenderFinish;
}
