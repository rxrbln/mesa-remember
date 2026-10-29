/*
 * After the s3v driver by Max Lingua <sunmax@libero.it>.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */

#ifndef _LG_TEX_H_
#define _LG_TEX_H_

#include "lg_context.h"

static inline GLboolean
lgMipmapFilter( GLenum filter )
{
   return filter != GL_NEAREST && filter != GL_LINEAR;
}

void lgInitTextureFuncs( struct dd_function_table *functions );
void lgSetTexSampler( lgTextureObjectPtr t,
		       const struct gl_sampler_object *samp );
void lgDestroyTexObj( lgContextPtr lmesa, lgTextureObjectPtr t );
void lgTexReleaseBo( lgScreenPrivate *screen, lgTextureObjectPtr t );
GLuint lgTexFormatBits( mesa_format format );
GLboolean lgSetupTexture( lgContextPtr lmesa, lgTextureObjectPtr t,
			   const struct gl_sampler_object *samp );
GLuint lgUpdateTextureState( struct gl_context *ctx );
void lgSelectTexLevel( lgContextPtr lmesa, GLfloat lambda );

#endif
