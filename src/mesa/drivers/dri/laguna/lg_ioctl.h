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
 * \file lg_ioctl.h
 * CL-GD5465 command submission and buffer synchronization.
 */

#ifndef LG_IOCTL_H
#define LG_IOCTL_H

#include "lg_context.h"

/* Share of video and AGP memory a batch fills before it is submitted, and
 * of video memory for textures beside the buffers drawn
 */
#define LG_BATCH_VRAM_PERCENT	70
#define LG_TEX_VRAM_PERCENT	70

void lgFlushVertices( lgContextPtr lmesa );
void lgFlushCmdBuf( lgContextPtr lmesa );
void lgFlushFrame( lgContextPtr lmesa );
GLboolean lgReserveBatch( lgContextPtr lmesa, struct lg_bo *const *bos,
                           unsigned nr_bos, unsigned ndw );
void lgWaitRenderbuffer( lgContextPtr lmesa, struct lg_renderbuffer *rb,
                          GLbitfield mode );
void lgWaitIdle( lgContextPtr lmesa );
void lgInitIoctlFuncs( struct dd_function_table *functions );

#define FLUSH_BATCH(lmesa) do {						\
	if ((lmesa)->vb_used) lgFlushVertices(lmesa);			\
} while (0)

/* Room for ndw dwords of hardware primitive packets */
static inline GLuint *
lgAllocVerts( lgContextPtr lmesa, GLuint ndw )
{
   GLuint *head;

   if (lmesa->vb_used + ndw > lmesa->vb_size)
      lgFlushVertices( lmesa );

   head = lmesa->vb + lmesa->vb_used;
   lmesa->vb_used += ndw;
   return head;
}

#endif
