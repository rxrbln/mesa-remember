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
 * \file s3v_ioctl.h
 * S3 ViRGE command submission and buffer synchronization.
 */

#ifndef S3V_IOCTL_H
#define S3V_IOCTL_H

#include "s3v_context.h"

void s3vFlushVertices( s3vContextPtr vmesa );
void s3vFlushCmdBuf( s3vContextPtr vmesa );
void s3vFlushFrame( s3vContextPtr vmesa );
GLboolean s3vReserveBatch( s3vContextPtr vmesa, struct s3v_bo *const *bos,
                           unsigned nr_bos, unsigned ndw );
void s3vWaitRenderbuffer( s3vContextPtr vmesa, struct s3v_renderbuffer *rb,
                          GLbitfield mode );
void s3vInitIoctlFuncs( struct dd_function_table *functions );

#define FLUSH_BATCH(vmesa) do {						\
	if ((vmesa)->vb_used) s3vFlushVertices(vmesa);			\
} while (0)

/* Room for ndw dwords of register blocks of the triangle command prim */
static inline GLuint *
s3vAllocVerts( s3vContextPtr vmesa, GLuint prim, GLuint ndw )
{
   GLuint *head;

   if (vmesa->vb_used && (vmesa->vb_prim != prim ||
			  vmesa->vb_used + ndw > vmesa->vb_size))
      s3vFlushVertices( vmesa );

   vmesa->vb_prim = prim;
   head = vmesa->vb + vmesa->vb_used;
   vmesa->vb_used += ndw;
   return head;
}

#endif
