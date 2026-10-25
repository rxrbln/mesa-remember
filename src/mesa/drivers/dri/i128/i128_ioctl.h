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

#ifndef __I128_IOCTL_H__
#define __I128_IOCTL_H__

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>

#include "i128_context.h"
#include "i128_reg.h"

void i128FlushCmdBuf( i128ContextPtr mmesa );
void i128FlushFrame( i128ContextPtr mmesa );
GLboolean i128ReserveBatch( i128ContextPtr mmesa,
                            struct i128_bo *const *bos,
                            unsigned nr_bos, unsigned ndw );
void i128WaitRenderbuffer( i128ContextPtr mmesa,
                           struct i128_renderbuffer *rb,
                           GLbitfield mode );
GLboolean i128Blit( i128ContextPtr mmesa,
                    struct i128_renderbuffer *src, GLint srcx, GLint srcy,
                    struct i128_renderbuffer *dst, GLint dstx, GLint dsty,
                    GLsizei width, GLsizei height );
GLuint i128RenderFormat( GLuint cpp );

void i128InitIoctlFuncs( struct dd_function_table *functions );

/* ================================================================
 * Helper macros:
 */

/* State changes end the open triangle packet, the next primitive emits
 * the new state in front of a new one
 */
#define FLUSH_BATCH( mmesa )						\
do {									\
   if ( I128_DEBUG & DEBUG_VERBOSE_IOCTL )				\
      fprintf( stderr, "FLUSH_BATCH in %s\n", __func__ );		\
   (mmesa)->tri_hdr = ~0u;						\
} while (0)

#endif /* __I128_IOCTL_H__ */
