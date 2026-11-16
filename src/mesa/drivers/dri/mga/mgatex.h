/*
 * Copyright 2000-2001 VA Linux Systems, Inc.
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
 * VA LINUX SYSTEMS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors:
 *    Keith Whitwell <keith@tungstengraphics.com>
 */

#ifndef MGATEX_INC
#define MGATEX_INC

#include "mgacontext.h"
#include "swrast/s_context.h"

typedef struct mga_texture_object_s *mgaTextureObjectPtr;

/* A texture image in the mipmap tree of its texture object's buffer
 * object, or with a system memory copy like swrast keeps
 */
typedef struct mga_texture_image {
   struct swrast_texture_image base;
   GLboolean in_tree;

   /* A mapped write staged for a blit into the tree at unmap */
   struct mga_bo *stage_bo;
   GLuint stage_pitch;			/* pixels */
   GLuint stage_x, stage_y, stage_w, stage_h;
} mga_texture_image;

static inline mga_texture_image *
mga_tex_image( struct gl_texture_image *img )
{
   return (mga_texture_image *) img;
}

static inline mgaTextureObjectPtr
mga_tex_obj( struct gl_texture_object *tObj )
{
   return (mgaTextureObjectPtr) tObj;
}

/* Called before a primitive is rendered to make sure the texture
 * state is properly setup and the images are in video memory.
 */
void mgaUpdateTextureState( struct gl_context *ctx );

int mgaUploadTexImages( mgaContextPtr mmesa, mgaTextureObjectPtr t );

GLuint mgaTexLevelBytes( mesa_format format, GLuint width, GLuint height );
GLboolean mgaTreeFits( mgaTextureObjectPtr t,
                       const struct gl_texture_image *img );
GLboolean mgaTreeDirectFormat( mgaContextPtr mmesa, mesa_format format );
GLboolean mgaTreeCreate( mgaContextPtr mmesa, mgaTextureObjectPtr t,
                         const struct gl_texture_image *img );
GLboolean mgaTreeValidate( mgaContextPtr mmesa, mgaTextureObjectPtr t,
                           GLint first, GLint last );

void mgaDestroyTexObj( mgaContextPtr mmesa, mgaTextureObjectPtr t );

void mgaSetTexSampler( mgaTextureObjectPtr t,
                       const struct gl_sampler_object *samp );

void mgaInitTextureFuncs( struct dd_function_table *functions );

GLboolean mgaUpdateTextureEnvCombine( struct gl_context *ctx, int unit );

#endif
