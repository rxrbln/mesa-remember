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
 * \file r128_blit.h
 * Engine copies and fills between buffer objects.
 */

#ifndef R128_BLIT_H
#define R128_BLIT_H

#include "r128_context.h"

GLboolean r128EmitBlit( r128ContextPtr rmesa, GLuint cpp,
                        struct r128_bo *src, GLuint src_offset,
                        GLuint src_pitch, GLint sx, GLint sy,
                        struct r128_bo *dst, GLuint dst_offset,
                        GLuint dst_pitch, GLint dx, GLint dy,
                        GLsizei width, GLsizei height, GLuint mask );
GLboolean r128EmitClear( r128ContextPtr rmesa, GLuint cpp,
                         struct r128_bo *bo, GLuint offset, GLuint pitch,
                         GLint x, GLint y, GLsizei width, GLsizei height,
                         GLuint value, GLuint mask );
GLubyte *r128AllocStaging( r128ContextPtr rmesa, GLuint bytes,
                           struct r128_bo **bo, GLuint *offset );
void r128FreeStaging( r128ContextPtr rmesa );
GLboolean r128CopyLinear( r128ContextPtr rmesa,
                          struct r128_bo *src, GLuint src_offset,
                          struct r128_bo *dst, GLuint dst_offset,
                          GLuint bytes );

#endif
