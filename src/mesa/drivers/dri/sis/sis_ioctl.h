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
 * \file sis_ioctl.h
 * Command submission, clears and buffer copies.
 */

#ifndef SIS_IOCTL_H
#define SIS_IOCTL_H

#include "sis_context.h"

void sisFlushVertices( sisContextPtr smesa );
void sisFlushCmdBuf( sisContextPtr smesa );
void sisFlushFrame( sisContextPtr smesa );
GLboolean sisReserveBatch( sisContextPtr smesa, struct sis_bo *const *bos,
                           const bool *texture, unsigned nr_bos,
                           unsigned ndw );
void sisWaitRenderbuffer( sisContextPtr smesa, struct sis_renderbuffer *rb,
                          GLbitfield mode );
GLboolean sisBlit( sisContextPtr smesa,
                   struct sis_renderbuffer *src, GLint srcx, GLint srcy,
                   struct sis_renderbuffer *dst, GLint dstx, GLint dsty,
                   GLsizei width, GLsizei height );

void sisInitIoctlFuncs( struct dd_function_table *functions );

#define FLUSH_BATCH(smesa) do {						\
   if (SIS_DEBUG & DEBUG_IOCTL)						\
      fprintf(stderr, "FLUSH_BATCH in %s\n", __func__);			\
   if ((smesa)->vb_used) sisFlushVertices(smesa);			\
} while (0)

#define SIS_STATECHANGE(smesa, flag) do {				\
   FLUSH_BATCH(smesa);							\
   (smesa)->dirty |= flag;						\
} while (0)

/* Vertex packets are flushed whole, primitives never straddle two */
static inline GLuint *
sisAllocDmaLow( sisContextPtr smesa, int bytes )
{
   GLuint *head;

   assert(bytes <= (int)smesa->vb_size);

   if (smesa->vb_used + bytes > smesa->vb_size)
      sisFlushVertices( smesa );

   head = (GLuint *)((char *)smesa->vb + smesa->vb_used);
   smesa->vb_used += bytes;
   return head;
}

#endif
