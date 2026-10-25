/*
 * Copyright 1998-2003 VIA Technologies, Inc. All Rights Reserved.
 * Copyright 2001-2003 S3 Graphics, Inc. All Rights Reserved.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sub license,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
 * VIA, S3 GRAPHICS, AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */


#ifndef SAVAGE_IOCTL_H
#define SAVAGE_IOCTL_H

#include "savagecontext.h"

/* Maximum payload dwords of one packet */
#define SAVAGE_PKT_MAX_DWORDS	0xffff

/* A 2D engine surface, see struct drm_savage_pkt_fill */
struct savage_surface {
   struct savage_bo *bo;
   GLuint offset;		/* bytes into bo */
   GLuint pitch;		/* bytes */
   GLuint cpp;
   GLboolean tiled;
};

void savageFlushVertices( savageContextPtr imesa );
void savageFlushCmdBuf( savageContextPtr imesa );
void savageFlushFrame( savageContextPtr imesa );
GLboolean savageReserveBatch( savageContextPtr imesa,
                              struct savage_bo *const *bos,
                              const bool *texture, unsigned nr_bos,
                              unsigned ndw );
GLboolean savageEmitHwState( savageContextPtr imesa, unsigned ndw );
GLubyte *savageAllocVertexDMA( savageContextPtr imesa, GLuint size,
                               struct savage_bo **pbo, GLuint *poffset );
GLboolean savageBlitSurface( savageContextPtr imesa,
                             const struct savage_surface *src,
                             GLint srcx, GLint srcy,
                             const struct savage_surface *dst,
                             GLint dstx, GLint dsty,
                             GLsizei width, GLsizei height );
void savageRenderbufferSurface( const struct savage_renderbuffer *rb,
                                struct savage_surface *surf );

void savageDDInitIoctlFuncs( struct dd_function_table *functions );

#define FLUSH_BATCH(imesa) do {						\
    if (SAVAGE_DEBUG & DEBUG_VERBOSE_MSG)				\
        fprintf (stderr, "FLUSH_BATCH in %s\n", __func__);		\
    if ((imesa)->vb_used) savageFlushVertices(imesa);			\
} while (0)

/* Room for words dwords of vertices of the current primitive type */
static inline
uint32_t *savageAllocVtxBuf( savageContextPtr imesa, GLuint words )
{
   uint32_t *head;

   assert(words <= imesa->vb_size);

   if (imesa->vb_used &&
       (imesa->vb_prim != imesa->HwPrim || imesa->vb_skip != imesa->skip ||
	imesa->vb_used + words > imesa->vb_size))
      savageFlushVertices(imesa);

   imesa->vb_prim = imesa->HwPrim;
   imesa->vb_skip = imesa->skip;
   imesa->vb_vsize = imesa->HwVertexSize;

   head = imesa->vb + imesa->vb_used;
   imesa->vb_used += words;
   return head;
}

#endif
