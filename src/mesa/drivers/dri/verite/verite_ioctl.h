/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright 2026 René Rebe <rene@exactco.de>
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

#ifndef __VERITE_IOCTL_H__
#define __VERITE_IOCTL_H__

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>

#include "verite_context.h"

void veriteFlushCmdBuf( veriteContextPtr vmesa );
void veriteFlushFrame( veriteContextPtr vmesa );
GLboolean veriteReserveBatch( veriteContextPtr vmesa,
			      struct verite_bo *const *bos,
			      unsigned nr_bos, unsigned ndw );
void veriteWaitBo( veriteContextPtr vmesa, struct verite_bo *bo,
		   GLboolean write );
void veriteWaitRenderbuffer( veriteContextPtr vmesa,
			     struct verite_renderbuffer *rb,
			     GLbitfield mode );
GLboolean veriteBlitBo( veriteContextPtr vmesa, GLuint cpp,
			struct verite_bo *src, GLuint src_offset,
			GLuint src_pitch, GLint srcx, GLint srcy,
			struct verite_bo *dst, GLuint dst_offset,
			GLuint dst_pitch, GLint dstx, GLint dsty,
			GLsizei width, GLsizei height );
GLboolean veriteBlit( veriteContextPtr vmesa,
		      struct verite_renderbuffer *src, GLint srcx, GLint srcy,
		      struct verite_renderbuffer *dst, GLint dstx, GLint dsty,
		      GLsizei width, GLsizei height );
GLboolean veriteSurfaceOk( const struct verite_renderbuffer *rb );
GLuint veriteRenderFormat( GLuint cpp );
GLuint veriteColorPlaneMask( GLuint cpp, GLuint mask );
GLuint veritePackColor( GLuint cpp, const GLubyte c[4] );

void veriteInitIoctlFuncs( struct dd_function_table *functions );

/* ================================================================
 * Helper macros:
 */

/* State changes end the open primitive packet, the next primitive emits
 * the new state in front of a new one
 */
#define FLUSH_BATCH( vmesa )						\
do {									\
   if ( VERITE_DEBUG & DEBUG_VERBOSE_IOCTL )				\
      fprintf( stderr, "FLUSH_BATCH in %s\n", __func__ );		\
   (vmesa)->prim_hdr = ~0u;						\
} while (0)

#endif /* __VERITE_IOCTL_H__ */
