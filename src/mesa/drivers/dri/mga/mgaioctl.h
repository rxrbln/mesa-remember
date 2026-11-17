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
 *    Gareth Hughes <gareth@valinux.com>
 */

#ifndef MGA_IOCTL_H
#define MGA_IOCTL_H

#include "util/u_cache_zero.h"
#include "mgacontext.h"
#include "mga_xmesa.h"

void mgaFlushVertices( mgaContextPtr mmesa );
void mgaFlushCmdBuf( mgaContextPtr mmesa );
void mgaFlushFrame( mgaContextPtr mmesa );
GLboolean mgaReserveBatch( mgaContextPtr mmesa, struct mga_bo *const *bos,
                           const bool *texture, unsigned nr_bos,
                           unsigned ndw );
void mgaWaitRenderbuffer( mgaContextPtr mmesa, struct mga_renderbuffer *rb,
                          GLbitfield mode );
GLboolean mgaBlitBo( mgaContextPtr mmesa, GLuint cpp,
                     struct mga_bo *src_bo, GLuint src_offset, GLuint src_pitch,
                     GLint srcx, GLint srcy,
                     struct mga_bo *dst_bo, GLuint dst_offset, GLuint dst_pitch,
                     GLint dstx, GLint dsty, GLsizei width, GLsizei height );
GLboolean mgaBlit( mgaContextPtr mmesa,
                   struct mga_renderbuffer *src, GLint srcx, GLint srcy,
                   struct mga_renderbuffer *dst, GLint dstx, GLint dsty,
                   GLsizei width, GLsizei height );

void mgaInitIoctlFuncs( struct dd_function_table *functions );
GLboolean mgaVtxInit( mgaContextPtr mmesa );
GLboolean mgaVtxIndexedBegin( mgaContextPtr mmesa, GLuint count );
GLboolean mgaVtxIndexedRoom( mgaContextPtr mmesa, GLuint bytes );
void mgaVtxListMode( mgaContextPtr mmesa );
void mgaVtxFini( mgaContextPtr mmesa );

#define FLUSH_BATCH(mmesa) do {						\
	if (MGA_DEBUG&DEBUG_VERBOSE_IOCTL)  				\
	      fprintf(stderr, "FLUSH_BATCH in %s\n", __func__);	\
	if ((mmesa)->vb_used) mgaFlushVertices(mmesa);			\
} while (0)

#define MGA_STATECHANGE(mmesa, flag) do {	\
   FLUSH_BATCH(mmesa);				\
   (mmesa)->dirty |= flag;			\
} while (0)

static inline
GLuint *mgaAllocDmaLow( mgaContextPtr mmesa, int bytes )
{
   GLuint *head;

   if (mmesa->vb_indexed)
      mgaVtxListMode( mmesa );
   assert(bytes <= (int)mmesa->vb_size);

   /* Vertex packets are flushed whole, primitives never straddle two. */
   if ( mmesa->vb_used + bytes > mmesa->vb_size )
      mgaFlushVertices( mmesa );

   head = (GLuint *)((char *)mmesa->vb + mmesa->vb_used);
   mmesa->vb_used += bytes;
   /* every byte is written next: no line fills for the write misses */
   util_cache_zero_range( head, bytes );
   return head;
}

/* n indices of indexed triangles (see mgaVtxIndexedBegin), NULL when the
 * vertex block can not be placed again
 */
static inline GLushort *
mgaAllocIdx( mgaContextPtr mmesa, GLuint n )
{
   const GLuint bytes = n * 2;
   GLushort *head;

   if (mmesa->vb_used + bytes > mmesa->vb_size &&
       !mgaVtxIndexedRoom( mmesa, bytes ))
      return NULL;
   head = (GLushort *)((char *)mmesa->vb + mmesa->vb_used);
   mmesa->vb_used += bytes;
   return head;
}

#endif
