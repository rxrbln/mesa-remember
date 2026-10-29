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
void lgTexRelease( lgContextPtr lmesa, lgTextureObjectPtr t );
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
/*
 * Alpha test as a texel threshold: the function (relative to GL_NEVER) and
 * the 8 bit reference, texels failing it take the colour key.  The texture
 * alpha stands for the fragment alpha; with bilinear filtering GL tests
 * the filtered alpha.  Returns false for functions without a threshold.
 */
static inline GLboolean
lgAlphaTexelKey( const struct gl_context *ctx, GLuint *key )
{
   GLubyte ref;

   if (ctx->Color.AlphaFunc == GL_NEVER || ctx->Color.AlphaFunc == GL_ALWAYS)
      return GL_FALSE;
   UNCLAMPED_FLOAT_TO_UBYTE( ref, ctx->Color.AlphaRef );
   *key = ((ctx->Color.AlphaFunc - GL_NEVER) << 8) | ref;
   return GL_TRUE;
}

static inline GLboolean
lgAlphaTexelPass( GLuint key, GLubyte a )
{
   const GLubyte ref = key & 0xff;

   switch ((key >> 8) + GL_NEVER) {
   case GL_LESS:     return a < ref;
   case GL_EQUAL:    return a == ref;
   case GL_LEQUAL:   return a <= ref;
   case GL_GREATER:  return a > ref;
   case GL_NOTEQUAL: return a != ref;
   case GL_GEQUAL:   return a >= ref;
   default:          return GL_TRUE;
   }
}

GLuint lgUpdateTextureState( struct gl_context *ctx );
void lgSelectTexLevel( lgContextPtr lmesa, GLfloat lambda );

#endif
