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

#ifndef MYST_TEX_H
#define MYST_TEX_H

#include "myst_context.h"

static inline GLboolean
mystMipmapFilter( GLenum filter )
{
   return filter != GL_NEAREST && filter != GL_LINEAR;
}

void mystInitTextureFuncs( struct dd_function_table *functions );
struct myst_bo *mystTexBoGet( mystContextPtr mmesa, uint64_t size );
void mystTexBoPut( mystContextPtr mmesa, struct myst_bo **bo );
void mystTexBoCacheFini( mystContextPtr mmesa );
void mystSetTexSampler( mystTextureObjectPtr t,
			const struct gl_sampler_object *samp );
void mystDestroyTexObj( mystContextPtr mmesa, mystTextureObjectPtr t );
GLboolean mystSetupTexture( mystContextPtr mmesa, mystTextureObjectPtr t,
			    const struct gl_sampler_object *samp );
GLboolean mystSetupKeyTexture( mystContextPtr mmesa, mystTextureObjectPtr t,
			       GLenum func, GLfloat ref );
void mystUpdateTextureState( struct gl_context *ctx );
void mystSelectTexLevel( mystContextPtr mmesa, GLfloat lambda );
void mystSetLightmapPlane( mystContextPtr mmesa, GLint plane );

#endif
