/*
 * Author: Max Lingua <sunmax@libero.it>
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */

#ifndef _S3V_TEX_H_
#define _S3V_TEX_H_

#include "s3v_context.h"

static inline GLboolean
s3vMipmapFilter( GLenum filter )
{
   return filter != GL_NEAREST && filter != GL_LINEAR;
}

void s3vInitTextureFuncs( struct dd_function_table *functions );
void s3vSetTexSampler( s3vTextureObjectPtr t,
		       const struct gl_sampler_object *samp );
void s3vDestroyTexObj( s3vContextPtr vmesa, s3vTextureObjectPtr t );
GLboolean s3vSetupTexture( s3vContextPtr vmesa, s3vTextureObjectPtr t,
			   const struct gl_sampler_object *samp );
GLuint s3vUpdateTextureState( struct gl_context *ctx );
void s3vSelectTexLevel( s3vContextPtr vmesa, GLfloat lambda );

#endif
