/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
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
 * GARETH HUGHES BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *	Leif Delgass <ldelgass@retinalburn.net>
 *	José Fonseca <j_r_fonseca@yahoo.co.uk>
 */

#ifndef __MACH64_IOCTL_H__
#define __MACH64_IOCTL_H__

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>

#include "mach64_context.h"
#include "mach64_reg.h"

void mach64FlushVertices( mach64ContextPtr mmesa );
void mach64FlushCmdBuf( mach64ContextPtr mmesa );
void mach64FlushFrame( mach64ContextPtr mmesa );
GLboolean mach64ReserveBatch( mach64ContextPtr mmesa,
                              struct mach64_bo *const *bos,
                              const bool *texture, unsigned nr_bos,
                              unsigned ndw );
void mach64WaitRenderbuffer( mach64ContextPtr mmesa,
                             struct mach64_renderbuffer *rb,
                             GLbitfield mode );
GLboolean mach64Blit( mach64ContextPtr mmesa,
                      struct mach64_renderbuffer *src, GLint srcx, GLint srcy,
                      struct mach64_renderbuffer *dst, GLint dstx, GLint dsty,
                      GLsizei width, GLsizei height );

void mach64InitIoctlFuncs( struct dd_function_table *functions );

/* ================================================================
 * Helper macros:
 */

#define FLUSH_BATCH( mmesa )						\
do {									\
   if ( MACH64_DEBUG & DEBUG_VERBOSE_IOCTL )				\
      fprintf( stderr, "FLUSH_BATCH in %s\n", __func__ );		\
   if ( (mmesa)->vert_used ) {						\
      mach64FlushVertices( mmesa );					\
   }									\
} while (0)

static inline void *mach64AllocDmaLow( mach64ContextPtr mmesa, int bytes )
{
   CARD32 *head;

   assert( bytes <= (int) mmesa->vert_total );

   /* Vertex packets are flushed whole, primitives never straddle two */
   if ( mmesa->vert_used + bytes > mmesa->vert_total )
      mach64FlushVertices( mmesa );

   head = (CARD32 *)((char *)mmesa->vert_buf + mmesa->vert_used);
   mmesa->vert_used += bytes;

   return head;
}

#endif /* __MACH64_IOCTL_H__ */
