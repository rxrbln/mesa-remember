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

#ifndef MYST_IOCTL_H
#define MYST_IOCTL_H

#include "myst_context.h"
#include "myst_regs.h"

void mystFlushVertices( mystContextPtr mmesa );
void mystFlushCmdBuf( mystContextPtr mmesa );
void mystFlushFrame( mystContextPtr mmesa );
void mystWaitRenderbuffer( mystContextPtr mmesa, struct myst_renderbuffer *rb,
                           GLbitfield mode );
GLboolean mystPitchOk( GLuint pitch );
GLboolean mystBuffersFit( const mystContextPtr mmesa, uint64_t bytes );
void mystInitIoctlFuncs( struct dd_function_table *functions );

#define FLUSH_BATCH(mmesa) do {						\
	if ((mmesa)->vb_used) mystFlushVertices(mmesa);			\
} while (0)

/* Room for nregs more register writes in the pending draw packet */
static inline void
mystReserveRegs( mystContextPtr mmesa, GLuint nregs )
{
   if (mmesa->vb_used + (nregs + 3) / 4 * 5 + 5 > mmesa->vb_size)
      mystFlushVertices( mmesa );
}

/* Append a register write, blocks start with DMAPAD indices */
static inline void
mystReg( mystContextPtr mmesa, GLuint reg, GLuint val )
{
   GLuint *vb = mmesa->vb;
   const GLuint n = mmesa->blk_n;

   if (!n) {
      mmesa->blk = mmesa->vb_used;
      vb[mmesa->blk] = MYST_PAD_HEADER;
      vb[mmesa->blk + 1] = 0;
      vb[mmesa->blk + 2] = 0;
      vb[mmesa->blk + 3] = 0;
      vb[mmesa->blk + 4] = 0;
      mmesa->vb_used += 5;
   }
   vb[mmesa->blk] = (vb[mmesa->blk] & ~(0xffu << (8 * n))) |
		    ((GLuint) MYST_INDEX(reg) << (8 * n));
   vb[mmesa->blk + 1 + n] = val;
   mmesa->blk_n = (n + 1) & 3;
}

/* The DR slope registers are static (2164W 3-43ff): written only when
 * they change within a draw packet, i indexes mmesa->slope
 */
static inline void
mystSlope( mystContextPtr mmesa, GLuint i, GLuint reg, GLuint val )
{
   if ((mmesa->slope_valid & (1u << i)) && mmesa->slope[i] == val)
      return;
   mmesa->slope[i] = val;
   mmesa->slope_valid |= 1u << i;
   mystReg( mmesa, reg, val );
}

#endif
