/**************************************************************************

Copyright 1999, 2000 ATI Technologies Inc. and Precision Insight, Inc.,
                                               Cedar Park, Texas.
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
ATI, PRECISION INSIGHT AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Gareth Hughes <gareth@valinux.com>
 *
 */

#ifndef __R128_IOCTL_H__
#define __R128_IOCTL_H__

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>

#include "util/u_endian.h"
#include "r128_context.h"
#include "r128_reg.h"

void r128Submit( r128ContextPtr rmesa );
void r128FlushVertices( r128ContextPtr rmesa );
void r128FlushCmdBuf( r128ContextPtr rmesa );
void r128FlushFrame( r128ContextPtr rmesa );
GLboolean r128ReserveBatch( r128ContextPtr rmesa,
                            struct r128_bo *const *bos,
                            const bool *texture, unsigned nr_bos,
                            unsigned ndw );
void r128WaitRenderbuffer( r128ContextPtr rmesa,
                           struct r128_renderbuffer *rb,
                           GLbitfield mode );
GLboolean r128Blit( r128ContextPtr rmesa,
                    struct r128_renderbuffer *src, GLint srcx, GLint srcy,
                    struct r128_renderbuffer *dst, GLint dstx, GLint dsty,
                    GLsizei width, GLsizei height );
GLuint r128RenderFormat( GLuint cpp );
GLboolean r128GrowElts( r128ContextPtr rmesa, unsigned n );
void r128InitVertexBos( r128ContextPtr rmesa );
void r128FreeVertexBos( r128ContextPtr rmesa );

extern void r128InitIoctlFuncs( struct dd_function_table *functions );


/* ================================================================
 * Helper macros:
 */

#define FLUSH_BATCH( rmesa )						\
do {									\
   if ( R128_DEBUG & DEBUG_VERBOSE_IOCTL )				\
      fprintf( stderr, "FLUSH_BATCH in %s\n", __func__ );		\
   if ( (rmesa)->vert_used || (rmesa)->elt_used ) {			\
      r128FlushVertices( rmesa );					\
   }									\
} while (0)

/* Vertex packets hold whole primitives of one type */
static inline void *r128AllocDmaLow( r128ContextPtr rmesa, int count,
				     int vert_size )
{
   GLuint *head;
   int bytes = count * vert_size;

   assert( bytes <= (int) rmesa->vert_total );

   if ( rmesa->elt_used ||
	rmesa->vert_used + bytes > rmesa->vert_total )
      r128FlushVertices( rmesa );

   head = (GLuint *)((char *)rmesa->vert_buf + rmesa->vert_used);
   rmesa->vert_used += bytes;
   rmesa->num_verts += count;

   return head;
}

/* Index n of a packet is stored at elt_buf[n ^ R128_ELT_XOR], two indices
 * form a host endian dword with the first one in the low half
 */
#if UTIL_ARCH_BIG_ENDIAN
#define R128_ELT_XOR	1
#else
#define R128_ELT_XOR	0
#endif

/* Room for n more indices of one primitive type, n <= R128_MAX_INDICES */
static inline GLboolean r128ReserveElts( r128ContextPtr rmesa, unsigned n )
{
   if ( rmesa->vert_used || rmesa->elt_used + n > R128_MAX_INDICES )
      r128FlushVertices( rmesa );
   if ( rmesa->elt_used + n + 1 > rmesa->elt_total )
      return r128GrowElts( rmesa, n );
   return GL_TRUE;
}

#define R128_EMIT_ELT( rmesa, e )					\
   ((rmesa)->elt_buf[(rmesa)->elt_used++ ^ R128_ELT_XOR] = (e))

#endif /* __R128_IOCTL_H__ */
