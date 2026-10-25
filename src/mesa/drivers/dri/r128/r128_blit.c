/*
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
 * THE AUTHORS AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

/**
 * \file r128_blit.c
 * Engine copies and fills between buffer objects.  Offsets are bytes,
 * pitches and coordinates pixels of cpp bytes.
 */

#include "r128_blit.h"
#include "r128_ioctl.h"

/* Limits of drm_r128_pkt_blit and drm_r128_pkt_clear */
static GLboolean
r128RectOk( GLuint offset, GLuint pitch, GLint x, GLint y,
            GLsizei width, GLsizei height )
{
   return offset % 32 == 0 && pitch && pitch % 8 == 0 && pitch <= 8184 &&
          x >= 0 && y >= 0 && width > 0 && height > 0 &&
          x + width <= (GLint) pitch && y + height <= 8191;
}

static GLuint
r128DatatypeOfCpp( GLuint cpp )
{
   switch ( cpp ) {
   case 1:
      return R128_DATATYPE_RGB8;
   case 2:
      return R128_DATATYPE_RGB565;
   case 4:
      return R128_DATATYPE_ARGB8888;
   default:
      return 0;
   }
}

/* Copies bits unchanged with all write mask bits set */
GLboolean
r128EmitBlit( r128ContextPtr rmesa, GLuint cpp,
              struct r128_bo *src, GLuint src_offset, GLuint src_pitch,
              GLint sx, GLint sy,
              struct r128_bo *dst, GLuint dst_offset, GLuint dst_pitch,
              GLint dx, GLint dy, GLsizei width, GLsizei height, GLuint mask )
{
   struct drm_r128_pkt_blit *blit;
   struct r128_bo *bos[2] = { src, dst };
   static const bool tex[2] = { false, false };
   const GLuint format = r128DatatypeOfCpp( cpp );

   if ( !format || !src || !dst ||
        !r128RectOk( src_offset, src_pitch, sx, sy, width, height ) ||
        !r128RectOk( dst_offset, dst_pitch, dx, dy, width, height ) )
      return GL_FALSE;

   FLUSH_BATCH( rmesa );

   if ( !r128ReserveBatch( rmesa, bos, tex, 2, 1 + sizeof(*blit) / 4 ) )
      return GL_FALSE;

   blit = (struct drm_r128_pkt_blit *)
      r128_cmdbuf_packet( &rmesa->cmdbuf, R128_PKT_BLIT, sizeof(*blit) / 4 );
   if ( !blit )
      return GL_FALSE;

   blit->src_bo = r128_cmdbuf_add_bo( &rmesa->cmdbuf, src,
                                      R128_SUBMIT_BO_READ, false );
   blit->src_offset = src_offset;
   blit->src_pitch = src_pitch;
   blit->dst_bo = r128_cmdbuf_add_bo( &rmesa->cmdbuf, dst,
                                      R128_SUBMIT_BO_WRITE, false );
   blit->dst_offset = dst_offset;
   blit->dst_pitch = dst_pitch;
   blit->format = format;
   blit->src_x = sx;
   blit->src_y = sy;
   blit->dst_x = dx;
   blit->dst_y = dy;
   blit->width = width;
   blit->height = height;
   blit->write_mask = mask;

   /* The kernel invalidates the 3D state after 2D packets */
   rmesa->dirty |= R128_UPLOAD_ALL;
   return GL_TRUE;
}

GLboolean
r128EmitClear( r128ContextPtr rmesa, GLuint cpp,
               struct r128_bo *bo, GLuint offset, GLuint pitch,
               GLint x, GLint y, GLsizei width, GLsizei height,
               GLuint value, GLuint mask )
{
   struct drm_r128_pkt_clear *clear;
   static const bool tex = false;
   const GLuint format = r128DatatypeOfCpp( cpp );

   if ( !format || !bo || !r128RectOk( offset, pitch, x, y, width, height ) )
      return GL_FALSE;

   FLUSH_BATCH( rmesa );

   if ( !r128ReserveBatch( rmesa, &bo, &tex, 1, 1 + sizeof(*clear) / 4 ) )
      return GL_FALSE;

   clear = (struct drm_r128_pkt_clear *)
      r128_cmdbuf_packet( &rmesa->cmdbuf, R128_PKT_CLEAR, sizeof(*clear) / 4 );
   if ( !clear )
      return GL_FALSE;

   clear->bo = r128_cmdbuf_add_bo( &rmesa->cmdbuf, bo,
                                   R128_SUBMIT_BO_WRITE, false );
   clear->offset = offset;
   clear->pitch = pitch;
   clear->format = format;
   clear->x = x;
   clear->y = y;
   clear->width = width;
   clear->height = height;
   clear->value = value;
   clear->write_mask = mask;

   rmesa->dirty |= R128_UPLOAD_ALL;
   return GL_TRUE;
}

/**
 * Copy bytes, a multiple of 32, between 32 byte aligned offsets as rows of
 * 32-bit pixels.
 */
GLboolean
r128CopyLinear( r128ContextPtr rmesa, struct r128_bo *src, GLuint src_offset,
                struct r128_bo *dst, GLuint dst_offset, GLuint bytes )
{
   GLuint pixels = bytes / 4;
   GLuint pitch = 8;

   if ( bytes % 32 )
      return GL_FALSE;

   while ( pitch < 1024 && pixels % (pitch * 2) == 0 )
      pitch *= 2;

   while ( pixels ) {
      const GLuint rows = MIN2( pixels / pitch, 8190 );

      if ( !r128EmitBlit( rmesa, 4, src, src_offset, pitch, 0, 0,
                          dst, dst_offset, pitch, 0, 0, pitch, rows, ~0 ) )
         return GL_FALSE;
      pixels -= rows * pitch;
      src_offset += rows * pitch * 4;
      dst_offset += rows * pitch * 4;
   }
   return GL_TRUE;
}
