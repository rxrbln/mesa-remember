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
			   const struct gl_sampler_object *samp, GLuint variant );
GLuint lgTexLevels( const lgTextureObjectPtr t,
		    const struct gl_sampler_object *samp );
GLboolean lgTexAlphaBinary( lgContextPtr lmesa, lgTextureObjectPtr t,
			    GLuint nr );

/*
 * Alpha test against texture alpha 0 / 1: 0 passes every fragment, 1 rejects
 * exactly the transparent texels (the colour key), -1 not expressible.
 * Opaque texels are assumed to keep a fragment alpha above the reference.
 */
static inline int
lgAlphaKey( const struct gl_context *ctx )
{
   const GLfloat ref = ctx->Color.AlphaRef;

   switch (ctx->Color.AlphaFunc) {
   case GL_ALWAYS:
      return 0;
   case GL_GREATER:
      return ref < 1.0f ? 1 : -1;
   case GL_GEQUAL:
      return ref <= 0.0f ? 0 : 1;
   case GL_NOTEQUAL:
      return ref == 0.0f ? 1 : ref < 1.0f ? 0 : -1;
   default:
      return -1;
   }
}
GLuint lgUpdateTextureState( struct gl_context *ctx );
void lgSelectTexLevel( lgContextPtr lmesa, GLfloat lambda );

#endif
