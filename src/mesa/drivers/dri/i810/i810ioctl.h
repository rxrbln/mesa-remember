/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */

#ifndef I810_IOCTL_H
#define I810_IOCTL_H

#include <assert.h>
#include "i810context.h"

void i810FlushVertices( i810ContextPtr imesa );
void i810FlushCmdBuf( i810ContextPtr imesa );
void i810FlushFrame( i810ContextPtr imesa );
GLboolean i810ReserveBatch( i810ContextPtr imesa,
			    struct i810_bo *const *bos, unsigned nr_bos,
			    unsigned ndw );
void i810WaitRenderbuffer( i810ContextPtr imesa,
			   struct i810_renderbuffer *rb, GLbitfield mode );
GLboolean i810Blit( i810ContextPtr imesa,
		    struct i810_renderbuffer *src, GLint srcx, GLint srcy,
		    struct i810_renderbuffer *dst, GLint dstx, GLint dsty,
		    GLsizei width, GLsizei height );
void i810InitIoctlFuncs( struct dd_function_table *functions );

#define FLUSH_BATCH( imesa )						\
do {									\
   if ( (imesa)->vert_used )						\
      i810FlushVertices( imesa );					\
} while (0)

#define I810_STATECHANGE( imesa, flag )					\
do {									\
   FLUSH_BATCH( imesa );						\
   (imesa)->dirty |= (flag);						\
} while (0)

#define I810_FIREVERTICES( imesa )	FLUSH_BATCH( imesa )

/* Vertex packets are flushed whole, primitives never straddle two */
static inline GLuint *i810AllocDmaLow( i810ContextPtr imesa, int bytes )
{
   GLuint *start;

   assert( bytes <= (int) imesa->vert_total );

   if ( imesa->vert_used + bytes > imesa->vert_total ||
	(imesa->vert_used && imesa->vert_prim != imesa->hw_primitive) )
      i810FlushVertices( imesa );

   imesa->vert_prim = imesa->hw_primitive;
   start = (GLuint *)((char *)imesa->vert_buf + imesa->vert_used);
   imesa->vert_used += bytes;
   return start;
}

#endif
