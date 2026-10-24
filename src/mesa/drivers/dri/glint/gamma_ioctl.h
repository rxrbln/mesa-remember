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
 * \file gamma_ioctl.h
 * Command submission, clears and blits.
 */

#ifndef GAMMA_IOCTL_H
#define GAMMA_IOCTL_H

#include "gamma_context.h"

void gammaSubmit( gammaContextPtr gmesa );
void gammaFlushCmdBuf( gammaContextPtr gmesa );
void gammaFlushFrame( gammaContextPtr gmesa );
void gammaFinishRendering( gammaContextPtr gmesa );
void gammaWaitRenderbuffer( gammaContextPtr gmesa,
			    struct gamma_renderbuffer *rb, GLbitfield mode );
GLboolean gammaBlit( gammaContextPtr gmesa,
		     struct gamma_renderbuffer *src, GLint srcx, GLint srcy,
		     struct gamma_renderbuffer *dst, GLint dstx, GLint dsty,
		     GLsizei width, GLsizei height );
void gammaInitIoctlFuncs( struct dd_function_table *functions );

#endif
