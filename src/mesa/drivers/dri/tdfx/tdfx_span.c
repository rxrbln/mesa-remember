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
#include <string.h>
#include <xf86drm.h>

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
   mrb->cvg_buffer = -1;
   return mrb;
}

/* Voodoo2: 16 bit words of a buffer inside the screen, the rest zero */
static void
tdfx_cvg_read( tdfxContextPtr fxMesa, unsigned buffer, GLuint cx, GLuint y,
	       GLuint cw, GLuint h, uint16_t *dst )
{
   const GLuint sw = MIN2(fxMesa->cvg_width, cx + cw);
   const GLuint sh = MIN2(fxMesa->cvg_height, y + h);
   struct drm_tdfx_cvg_read r;

   if (sw <= cx || sh <= y)
      return;
   memset( &r, 0, sizeof(r) );
   r.buffer = buffer;
   r.x = cx;
   r.y = y;
   r.width = sw - cx;
   r.height = sh - y;
   r.pitch = cw * 2;
   r.data = (uintptr_t) dst;
   if (drmCommandWrite( fxMesa->fxScreen->driScrnPriv->fd,
			DRM_TDFX_CVG_READ, &r, sizeof(r) ))
      fprintf( stderr, "tdfx: CVG_READ of %ux%u failed\n", r.width, r.height );
}

/* Voodoo2: rows of 16 bit words inside the screen as TDFX_PKT_LFB writes */
static void
tdfx_cvg_write( tdfxContextPtr fxMesa, unsigned buffer, GLuint cx, GLuint y,
		GLuint cw, GLuint h, const uint16_t *src )
{
   struct tdfx_cmdbuf *cb = &fxMesa->cmdbuf;
   const GLuint sw = MIN2(fxMesa->cvg_width, cx + cw);
   const GLuint sh = MIN2(fxMesa->cvg_height, y + h);
   const GLuint n = sw > cx ? (sw - cx) / 2 : 0;
   const GLuint y0 = y;

   while (n && y < sh) {
      const GLuint fit = cb->limit > 16 ? (cb->limit - 16) / n : 0;
      const GLuint rows = MIN2(sh - y, fit);
      struct drm_tdfx_pkt_lfb *pkt;
      uint32_t *dw;
      GLuint i, j;

      if (!rows)
	 return;
      if (!tdfx_cmdbuf_reserve( cb, 6 + rows * n ))
	 tdfxFlushCmdBuf( fxMesa );
      dw = tdfx_cmdbuf_packet( cb, TDFX_PKT_LFB, 6 + rows * n );
      if (!dw)
	 return;
      pkt = (struct drm_tdfx_pkt_lfb *) dw;
      memset( pkt, 0, sizeof(*pkt) );
      pkt->buffer = buffer;
      pkt->x = cx;
      pkt->y = y;
      pkt->width = n * 2;
      pkt->height = rows;
      dw += 6;
      for (j = 0; j < rows; j++) {
	 const uint16_t *p = src + (size_t) (y + j - y0) * cw;

	 for (i = 0; i < n; i++)
	    *dw++ = p[2 * i] | (uint32_t) p[2 * i + 1] << 16;
      }
      y += rows;
   }
}

/*
 * Voodoo2: a copy of the rows y ... y + h - 1 (top to bottom) and columns
 * x ... x + w - 1 widened to even columns.  With alpha planes, which hold
 * alpha in the low byte of the aux buffer words, it is B8G8R8A8.  Pixels
 * outside the screen read as zero and are not written back.
 */
static GLubyte *
tdfx_map_cvg( tdfxContextPtr fxMesa, struct tdfx_renderbuffer *mrb,
	      GLuint x, GLuint y, GLuint w, GLuint h, GLbitfield mode )
{
   const GLuint cx = x & ~1u, cw = ALIGN(x + w, 2) - cx;
   const GLboolean read = (mode & GL_MAP_READ_BIT) || cx != x || cw != w ||
			  mrb->alpha_rb;
   const size_t n = (size_t) cw * h;
   GLubyte *buf;

   tdfxFlushCmdBuf( fxMesa );

   buf = calloc( n, mrb->alpha_rb ? 4 + 2 + 2 : 2 );
   if (!buf)
      return NULL;
   mrb->map_x = cx;
   mrb->map_w = cw;

   if (!mrb->alpha_rb) {
      if (read)
	 tdfx_cvg_read( fxMesa, mrb->cvg_buffer, cx, y, cw, h, (uint16_t *) buf );
   } else {
      uint16_t *c = (uint16_t *) (buf + n * 4), *a = c + n;
      uint32_t *d = (uint32_t *) buf;
      size_t i;

      tdfx_cvg_read( fxMesa, mrb->cvg_buffer, cx, y, cw, h, c );
      tdfx_cvg_read( fxMesa, TDFX_CVG_AUX, cx, y, cw, h, a );
      for (i = 0; i < n; i++) {
	 const GLuint r = c[i] >> 11, g = (c[i] >> 5) & 0x3f, b = c[i] & 0x1f;

	 d[i] = (uint32_t) (a[i] & 0xff) << 24 |
		((r << 3) | (r >> 2)) << 16 | ((g << 2) | (g >> 4)) << 8 |
		((b << 3) | (b >> 2));
      }
   }
   return buf;
}

static void
tdfx_unmap_cvg( tdfxContextPtr fxMesa, struct tdfx_renderbuffer *mrb )
{
   const GLuint cx = mrb->map_x, cw = mrb->map_w;
   const size_t n = (size_t) cw * mrb->map_rows;

   if (!mrb->alpha_rb) {
      tdfx_cvg_write( fxMesa, mrb->cvg_buffer, cx, mrb->map_row, cw,
		      mrb->map_rows, (const uint16_t *) mrb->map_buffer );
   } else {
      const uint32_t *s = (const uint32_t *) mrb->map_buffer;
      uint16_t *c = (uint16_t *) (mrb->map_buffer + n * 4), *a = c + n;
      size_t i;

      for (i = 0; i < n; i++) {
	 const uint32_t p = s[i];

	 c[i] = (((p >> 16 & 0xff) * 31 + 127) / 255) << 11 |
		(((p >> 8 & 0xff) * 63 + 127) / 255) << 5 |
		((p & 0xff) * 31 + 127) / 255;
	 a[i] = p >> 24;
      }
      tdfx_cvg_write( fxMesa, mrb->cvg_buffer, cx, mrb->map_row, cw,
		      mrb->map_rows, c );
      tdfx_cvg_write( fxMesa, TDFX_CVG_AUX, cx, mrb->map_row, cw,
		      mrb->map_rows, a );
   }
}

/*
 * A 565 buffer with alpha planes is mapped as a B8G8R8A8 copy of the rows
 * y ... y + h - 1 (top to bottom) and columns x ... x + w - 1.  Video memory
 * is copied in whole dwords for the aperture swizzle.
 */
static GLubyte *
tdfx_map_alpha( tdfxContextPtr fxMesa, struct tdfx_renderbuffer *mrb,
		GLuint x, GLuint y, GLuint w, GLuint h )
{
   struct tdfx_renderbuffer *arb = mrb->alpha_rb;
   const unsigned swizzle = fxMesa->fxScreen->swizzle;
   const GLuint cx = x & ~1u, cw = ALIGN(x + w, 2) - cx;
   const GLuint ax = x & ~3u, aw = ALIGN(x + w, 4) - ax;
   GLubyte *cmap = tdfx_bo_map( mrb->bo ), *amap = tdfx_bo_map( arb->bo );
   GLubyte *buf, *row;
   GLuint i, j;

   if (!cmap || !amap)
      return NULL;
   buf = malloc( (size_t) w * h * 4 + cw * 2 + aw );
   if (!buf)
      return NULL;
   row = buf + (size_t) w * h * 4;

   for (j = 0; j < h; j++) {
      const uint16_t *c = (const uint16_t *) row;
      const GLubyte *a = row + cw * 2;
      uint32_t *d = (uint32_t *) (buf + (size_t) j * w * 4);

      tdfx_copy_swapped( row, cmap + (size_t) (y + j) * mrb->pitch + cx * 2,
			 cw * 2, 2, swizzle );
      tdfx_copy_swapped( row + cw * 2,
			 amap + (size_t) (y + j) * arb->pitch + ax, aw, 1,
			 swizzle );
      for (i = 0; i < w; i++) {
	 const uint16_t p = c[x - cx + i];
	 const GLuint r = p >> 11, g = (p >> 5) & 0x3f, b = p & 0x1f;

	 d[i] = (uint32_t) a[x - ax + i] << 24 |
		((r << 3) | (r >> 2)) << 16 | ((g << 2) | (g >> 4)) << 8 |
		((b << 3) | (b >> 2));
      }
   }
   return buf;
}

static void
tdfx_unmap_alpha( tdfxContextPtr fxMesa, struct tdfx_renderbuffer *mrb )
{
   struct tdfx_renderbuffer *arb = mrb->alpha_rb;
   const unsigned swizzle = fxMesa->fxScreen->swizzle;
   const GLuint x = mrb->map_x, w = mrb->map_w, y = mrb->map_row;
   const GLuint cx = x & ~1u, cw = ALIGN(x + w, 2) - cx;
   const GLuint ax = x & ~3u, aw = ALIGN(x + w, 4) - ax;
   GLubyte *cmap = tdfx_bo_map( mrb->bo ), *amap = tdfx_bo_map( arb->bo );
   GLubyte *row = mrb->map_buffer + (size_t) w * mrb->map_rows * 4;
   GLuint i, j;

   if (!cmap || !amap)
      return;

   for (j = 0; j < mrb->map_rows; j++) {
      GLubyte *cdst = cmap + (size_t) (y + j) * mrb->pitch + cx * 2;
      GLubyte *adst = amap + (size_t) (y + j) * arb->pitch + ax;
      uint16_t *c = (uint16_t *) row;
      GLubyte *a = row + cw * 2;
      const uint32_t *s = (const uint32_t *)
			  (mrb->map_buffer + (size_t) j * w * 4);

      /* partial dwords at the edges keep their neighbours */
      tdfx_copy_swapped( row, cdst, cw * 2, 2, swizzle );
      tdfx_copy_swapped( a, adst, aw, 1, swizzle );
      for (i = 0; i < w; i++) {
	 const uint32_t p = s[i];

	 c[x - cx + i] = (((p >> 16 & 0xff) * 31 + 127) / 255) << 11 |
			 (((p >> 8 & 0xff) * 63 + 127) / 255) << 5 |
			 ((p & 0xff) * 31 + 127) / 255;
	 a[x - ax + i] = p >> 24;
      }
      tdfx_copy_swapped( cdst, row, cw * 2, 2, swizzle );
      tdfx_copy_swapped( adst, a, aw, 1, swizzle );
   }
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

   if (mrb->cvg_buffer >= 0) {
      const GLuint row = (rb->Name == 0) ? rb->Height - y - h : y;

      mrb->map_buffer = tdfx_map_cvg( fxMesa, mrb, x, row, w, h, mode );
      if (!mrb->map_buffer) {
	 *out_map = NULL;
	 *out_stride = 0;
	 return;
      }
      mrb->map_mode = mode;
      mrb->map_row = row;
      mrb->map_rows = h;

      stride = mrb->map_w * (mrb->alpha_rb ? 4 : 2);
      map = mrb->map_buffer + (x - mrb->map_x) * (mrb->alpha_rb ? 4 : 2);
      if (rb->Name == 0) {
	 map += stride * (h - 1);
	 stride = -stride;
      }
      *out_map = map;
      *out_stride = stride;
      return;
   }

   if (!mrb->bo) {
      *out_map = NULL;
      *out_stride = 0;
      return;
   }

   tdfxWaitRenderbuffer( fxMesa, mrb, mode );

   if (mrb->alpha_rb) {
      const GLuint row = (rb->Name == 0) ? rb->Height - y - h : y;

      if (mrb->alpha_rb->bo)
	 tdfxWaitRenderbuffer( fxMesa, mrb->alpha_rb, mode );
      mrb->map_buffer = mrb->alpha_rb->bo ?
			tdfx_map_alpha( fxMesa, mrb, x, row, w, h ) : NULL;
      if (!mrb->map_buffer) {
	 *out_map = NULL;
	 *out_stride = 0;
	 return;
      }
      mrb->map_mode = mode;
      mrb->map_row = row;
      mrb->map_rows = h;
      mrb->map_x = x;
      mrb->map_w = w;

      stride = w * 4;
      map = mrb->map_buffer;
      if (rb->Name == 0) {
	 map += stride * (h - 1);
	 stride = -stride;
      }
      *out_map = map;
      *out_stride = stride;
      return;
   }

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

   if (mrb->cvg_buffer >= 0) {
      if (mrb->map_mode & GL_MAP_WRITE_BIT)
	 tdfx_unmap_cvg( fxMesa, mrb );
   } else if (mrb->alpha_rb) {
      if (mrb->map_mode & GL_MAP_WRITE_BIT)
	 tdfx_unmap_alpha( fxMesa, mrb );
   } else if (mrb->map_mode & GL_MAP_WRITE_BIT) {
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
