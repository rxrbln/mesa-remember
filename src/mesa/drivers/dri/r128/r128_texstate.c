/**************************************************************************

Copyright 1999, 2000 ATI Technologies Inc. and Precision Insight, Inc.,
                                               Cedar Park, Texas.
Copyright 2026 René Rebe <rene@exactco.de>
All Rights Reserved.

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
on the rights to use, copy, modify, merge, publish, distribute, sub
license, and/or sell copies of the Software, and to permit persons to whom
the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice (including the next
paragraph) shall be included in all copies or substantial portions of the
Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
ATI, PRECISION INSIGHT AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Gareth Hughes <gareth@valinux.com>
 *   Kevin E. Martin <martin@valinux.com>
 *   Brian Paul <brianp@valinux.com>
 */

#include "main/glheader.h"
#include "main/context.h"
#include "main/macros.h"
#include "main/samplerobj.h"

#include "r128_context.h"
#include "r128_ioctl.h"
#include "r128_tris.h"
#include "r128_tex.h"

/* Datatype of a texture format, 0 if the hardware can not texture from it */
uint32_t r128TexFormat( mesa_format format )
{
   switch ( format ) {
   case MESA_FORMAT_B8G8R8A8_UNORM:	return R128_TEX_DATATYPE_ARGB8888;
   case MESA_FORMAT_B4G4R4A4_UNORM:	return R128_TEX_DATATYPE_ARGB4444;
   case MESA_FORMAT_B5G6R5_UNORM:	return R128_TEX_DATATYPE_RGB565;
   case MESA_FORMAT_B5G5R5A1_UNORM:	return R128_TEX_DATATYPE_ARGB1555;
   case MESA_FORMAT_B2G3R3_UNORM:	return R128_TEX_DATATYPE_RGB332;
   case MESA_FORMAT_YCBCR:		return R128_TEX_DATATYPE_YVYU422;
   case MESA_FORMAT_YCBCR_REV:		return R128_TEX_DATATYPE_VYUY422;
   default:				return 0;
   }
}

static GLboolean r128IsMipmapFilter( GLenum minf )
{
   return minf != GL_NEAREST && minf != GL_LINEAR;
}

/**
 * Compute the image dependent register state and gather the levels in one
 * buffer object.  There is no LOD clamping, the LOD range selects the
 * levels loaded like the DRI1 driver did.
 */
static GLboolean r128SetTexImages( r128ContextPtr rmesa,
				   struct gl_texture_object *tObj,
				   const struct gl_sampler_object *samp )
{
   r128TexObjPtr t = r128_tex_obj( tObj );
   struct gl_texture_image *baseImage;
   GLint log2Pitch, log2Height, log2Size, log2MinSize;
   GLint firstLevel, lastLevel, numLevels, i;

   if ( R128_DEBUG & DEBUG_VERBOSE_API )
      fprintf( stderr, "%s( %p )\n", __func__, (void *) tObj );

   firstLevel = tObj->Attrib.BaseLevel;
   lastLevel = firstLevel;
   if ( r128IsMipmapFilter( samp->Attrib.MinFilter ) ) {
      firstLevel += MAX2( (GLint) samp->Attrib.MinLod, 0 );
      firstLevel = MIN2( firstLevel, tObj->Attrib.MaxLevel );
      if ( !tObj->Image[0][firstLevel] )
	 firstLevel = tObj->Attrib.BaseLevel;
      lastLevel = tObj->Attrib.BaseLevel + (GLint) (samp->Attrib.MaxLod + 0.5f);
      lastLevel = MIN2( lastLevel, tObj->Attrib.MaxLevel );
      lastLevel = MIN2( lastLevel, firstLevel +
			tObj->Image[0][firstLevel]->MaxNumLevels - 1 );
      lastLevel = MAX2( lastLevel, firstLevel );
   }

   baseImage = tObj->Image[0][firstLevel];
   t->textureFormat = r128TexFormat( baseImage->TexFormat );
   if ( !t->textureFormat || baseImage->WidthLog2 > 10 ||
	baseImage->HeightLog2 > 10 ||
	baseImage->Width != 1u << baseImage->WidthLog2 ||
	baseImage->Height != 1u << baseImage->HeightLog2 )
      return GL_FALSE;

   log2Pitch = baseImage->WidthLog2;
   log2Height = baseImage->HeightLog2;
   log2Size = MAX2( log2Pitch, log2Height );
   log2MinSize = log2Size;

   numLevels = MIN2( lastLevel - firstLevel + 1, R128_MAX_TEXTURE_LEVELS );
   for ( i = 0 ; i < numLevels ; i++ ) {
      const struct gl_texture_image *texImage =
	 tObj->Image[0][i + firstLevel];

      if ( !texImage || texImage->TexFormat != baseImage->TexFormat )
	 break;

      log2MinSize = texImage->MaxNumLevels - 1;
   }
   numLevels = i;

   if ( !r128ValidateTexStorage( rmesa, t, firstLevel, numLevels ) )
      return GL_FALSE;
   t->firstLevel = firstLevel;
   t->lastLevel = firstLevel + numLevels - 1;

   t->setup.tex_cntl &= ~(R128_TEX_DATATYPE_MASK | R128_MIP_MAP_DISABLE);
   t->setup.tex_cntl |= t->textureFormat;
   if ( numLevels == 1 )
      t->setup.tex_cntl |= R128_MIP_MAP_DISABLE;

   t->setup.tex_size_pitch = ((log2Pitch   << R128_TEX_PITCH_SHIFT) |
			      (log2Size    << R128_TEX_SIZE_SHIFT) |
			      (log2Height  << R128_TEX_HEIGHT_SHIFT) |
			      (log2MinSize << R128_TEX_MIN_SIZE_SHIFT));

   return GL_TRUE;
}


/* ================================================================
 * Texture combine functions
 */

#define COLOR_COMB_DISABLE		(R128_COMB_DIS |		\
					 R128_COLOR_FACTOR_TEX)
#define COLOR_COMB_COPY_INPUT		(R128_COMB_COPY_INP |		\
					 R128_COLOR_FACTOR_TEX)
#define COLOR_COMB_MODULATE		(R128_COMB_MODULATE |		\
					 R128_COLOR_FACTOR_TEX)
#define COLOR_COMB_MODULATE_NTEX	(R128_COMB_MODULATE |		\
					 R128_COLOR_FACTOR_NTEX)
#define COLOR_COMB_ADD			(R128_COMB_ADD |		\
					 R128_COLOR_FACTOR_TEX)
#define COLOR_COMB_BLEND_TEX		(R128_COMB_BLEND_TEXTURE |	\
					 R128_COLOR_FACTOR_TEX)
/* Rage 128 Pro/M3 only! */
#define COLOR_COMB_BLEND_COLOR		(R128_COMB_MODULATE2X |		\
					 R128_COMB_FCN_MSB |		\
					 R128_COLOR_FACTOR_CONST_COLOR)

#define ALPHA_COMB_DISABLE		(R128_COMB_ALPHA_DIS |		\
					 R128_ALPHA_FACTOR_TEX_ALPHA)
#define ALPHA_COMB_COPY_INPUT		(R128_COMB_ALPHA_COPY_INP |	\
					 R128_ALPHA_FACTOR_TEX_ALPHA)
#define ALPHA_COMB_MODULATE		(R128_COMB_ALPHA_MODULATE |	\
					 R128_ALPHA_FACTOR_TEX_ALPHA)
#define ALPHA_COMB_MODULATE_NTEX	(R128_COMB_ALPHA_MODULATE |	\
					 R128_ALPHA_FACTOR_NTEX_ALPHA)
#define ALPHA_COMB_ADD			(R128_COMB_ALPHA_ADD |		\
					 R128_ALPHA_FACTOR_TEX_ALPHA)

#define INPUT_INTERP			(R128_INPUT_FACTOR_INT_COLOR |	\
					 R128_INP_FACTOR_A_INT_ALPHA)
#define INPUT_PREVIOUS			(R128_INPUT_FACTOR_PREV_COLOR |	\
					 R128_INP_FACTOR_A_PREV_ALPHA)


/* ================================================================
 * GL_COMBINE: the combiner computes op(color factor, input factor) like a
 * Direct3D texture stage, the color factor is the texture side argument
 * (texture, constant or previous color), the input factor the fragment
 * side one (interpolated, constant or previous color).
 */

#define R128_NO_ARG		0xffffffff

/* Combiner arguments with GL_PREVIOUS of the first stage resolved */
struct r128_comb_args {
   GLenum src[3];
   GLenum op[3];
};

static GLboolean r128TexHasAlpha( uint32_t datatype )
{
   return datatype == R128_TEX_DATATYPE_ARGB8888 ||
	  datatype == R128_TEX_DATATYPE_ARGB4444 ||
	  datatype == R128_TEX_DATATYPE_ARGB1555;
}

static GLuint r128ColorFactor( GLenum src, GLenum op, GLboolean texAlpha )
{
   switch ( src ) {
   case GL_TEXTURE:
      switch ( op ) {
      case GL_SRC_COLOR:		return R128_COLOR_FACTOR_TEX;
      case GL_ONE_MINUS_SRC_COLOR:	return R128_COLOR_FACTOR_NTEX;
      case GL_SRC_ALPHA:
	 return texAlpha ? R128_COLOR_FACTOR_ALPHA : R128_NO_ARG;
      case GL_ONE_MINUS_SRC_ALPHA:
	 return texAlpha ? R128_COLOR_FACTOR_NALPHA : R128_NO_ARG;
      }
      break;
   case GL_CONSTANT:
      if ( op == GL_SRC_COLOR )
	 return R128_COLOR_FACTOR_CONST_COLOR;
      if ( op == GL_ONE_MINUS_SRC_COLOR )
	 return R128_COLOR_FACTOR_NCONST_COLOR;
      break;
   case GL_PREVIOUS:
      if ( op == GL_SRC_COLOR )
	 return R128_COLOR_FACTOR_PREV_COLOR;
      break;
   }
   return R128_NO_ARG;
}

static GLuint r128InputFactor( GLenum src, GLenum op )
{
   const GLboolean alpha = (op == GL_SRC_ALPHA);

   if ( op != GL_SRC_COLOR && op != GL_SRC_ALPHA )
      return R128_NO_ARG;

   switch ( src ) {
   case GL_PRIMARY_COLOR:
      return alpha ? R128_INPUT_FACTOR_INT_ALPHA : R128_INPUT_FACTOR_INT_COLOR;
   case GL_CONSTANT:
      return alpha ? R128_INPUT_FACTOR_CONST_ALPHA :
		     R128_INPUT_FACTOR_CONST_COLOR;
   case GL_PREVIOUS:
      return alpha ? R128_INPUT_FACTOR_PREV_ALPHA :
		     R128_INPUT_FACTOR_PREV_COLOR;
   }
   return R128_NO_ARG;
}

static GLuint r128AlphaFactor( GLenum src, GLenum op, GLboolean texAlpha )
{
   if ( src != GL_TEXTURE || !texAlpha )
      return R128_NO_ARG;
   return op == GL_SRC_ALPHA ? R128_ALPHA_FACTOR_TEX_ALPHA :
			       R128_ALPHA_FACTOR_NTEX_ALPHA;
}

static GLuint r128AlphaInput( GLenum src, GLenum op )
{
   if ( op != GL_SRC_ALPHA )
      return R128_NO_ARG;

   switch ( src ) {
   case GL_PRIMARY_COLOR:	return R128_INP_FACTOR_A_INT_ALPHA;
   case GL_CONSTANT:		return R128_INP_FACTOR_A_CONST_ALPHA;
   case GL_PREVIOUS:		return R128_INP_FACTOR_A_PREV_ALPHA;
   }
   return R128_NO_ARG;
}

static GLboolean r128SameArg( const struct r128_comb_args *a, int i, int j )
{
   return a->src[i] == a->src[j] && a->op[i] == a->op[j];
}

/* Assign two arguments of a commutative function to the factor and input,
 * the previous stage preferably as input like the X driver used it
 */
static GLboolean r128CommuteArgs( const struct r128_comb_args *a,
				  GLboolean texAlpha, GLboolean alpha,
				  GLuint *f, GLuint *i )
{
   const int first = (a->src[0] == GL_PREVIOUS);
   int n, k;

   for ( n = 0 ; n < 2 ; n++ ) {
      k = n ^ first;
      if ( alpha ) {
	 *f = r128AlphaFactor( a->src[k], a->op[k], texAlpha );
	 *i = r128AlphaInput( a->src[!k], a->op[!k] );
      } else {
	 *f = r128ColorFactor( a->src[k], a->op[k], texAlpha );
	 *i = r128InputFactor( a->src[!k], a->op[!k] );
      }
      if ( *f != R128_NO_ARG && *i != R128_NO_ARG )
	 return GL_TRUE;
   }
   return GL_FALSE;
}

static GLboolean r128CombineColor( r128ContextPtr rmesa,
				   const struct gl_tex_env_combine_state *c,
				   struct r128_comb_args *a, GLboolean texAlpha,
				   GLuint input, GLuint *out )
{
   GLuint f = R128_COLOR_FACTOR_TEX, i = input, func;
   GLenum tmp;

   switch ( c->ModeRGB ) {
   case GL_INTERPOLATE:
      if ( c->ScaleShiftRGB )
	 return GL_FALSE;

      /* The function weights the factor, swap for the inverted weight */
      if ( a->op[2] == GL_ONE_MINUS_SRC_ALPHA ||
	   a->op[2] == GL_ONE_MINUS_SRC_COLOR ) {
	 tmp = a->src[0]; a->src[0] = a->src[1]; a->src[1] = tmp;
	 tmp = a->op[0]; a->op[0] = a->op[1]; a->op[1] = tmp;
      }

      /* Equal arguments or the alpha 1 of a texture without alpha */
      if ( r128SameArg( a, 0, 1 ) ||
	   (a->src[2] == GL_TEXTURE && !texAlpha &&
	    (a->op[2] == GL_SRC_ALPHA || a->op[2] == GL_ONE_MINUS_SRC_ALPHA)) )
	 goto replace;

      if ( a->op[2] == GL_SRC_ALPHA || a->op[2] == GL_ONE_MINUS_SRC_ALPHA ) {
	 switch ( a->src[2] ) {
	 case GL_TEXTURE:	func = R128_COMB_BLEND_TEXTURE;	break;
	 case GL_PRIMARY_COLOR:	func = R128_COMB_BLEND_VERTEX;	break;
	 case GL_CONSTANT:	func = R128_COMB_BLEND_CONST;	break;
	 case GL_PREVIOUS:	func = R128_COMB_BLEND_PREV;	break;
	 default:		return GL_FALSE;
	 }
      } else {
	 /* Weighted by the texture color, the GL_BLEND function of the Pro */
	 if ( a->src[2] != GL_TEXTURE || R128_IS_PLAIN( rmesa ) )
	    return GL_FALSE;
	 func = R128_COMB_MODULATE2X | R128_COMB_FCN_MSB;
      }

      f = r128ColorFactor( a->src[0], a->op[0], texAlpha );
      i = r128InputFactor( a->src[1], a->op[1] );
      if ( f == R128_NO_ARG || i == R128_NO_ARG )
	 return GL_FALSE;
      break;

   case GL_REPLACE:
      if ( c->ScaleShiftRGB )
	 return GL_FALSE;
   replace:
      func = R128_COMB_COPY_INP;
      i = r128InputFactor( a->src[0], a->op[0] );
      if ( i == R128_NO_ARG ) {
	 func = R128_COMB_COPY;
	 i = input;
	 f = r128ColorFactor( a->src[0], a->op[0], texAlpha );
	 if ( f == R128_NO_ARG )
	    return GL_FALSE;
      }
      break;

   case GL_MODULATE:
      func = c->ScaleShiftRGB == 2 ? R128_COMB_MODULATE4X :
	     c->ScaleShiftRGB == 1 ? R128_COMB_MODULATE2X : R128_COMB_MODULATE;
      if ( !r128CommuteArgs( a, texAlpha, GL_FALSE, &f, &i ) )
	 return GL_FALSE;
      break;

   case GL_ADD:
      if ( c->ScaleShiftRGB )
	 return GL_FALSE;
      func = R128_COMB_ADD;
      if ( !r128CommuteArgs( a, texAlpha, GL_FALSE, &f, &i ) )
	 return GL_FALSE;
      break;

   case GL_ADD_SIGNED:
      if ( c->ScaleShiftRGB > 1 )
	 return GL_FALSE;
      func = c->ScaleShiftRGB ? R128_COMB_ADD_SIGNED2X : R128_COMB_ADD_SIGNED;
      if ( !r128CommuteArgs( a, texAlpha, GL_FALSE, &f, &i ) )
	 return GL_FALSE;
      break;

   default:
      return GL_FALSE;
   }

   *out = func | f | i;
   return GL_TRUE;
}

static GLboolean r128CombineAlpha( const struct gl_tex_env_combine_state *c,
				   struct r128_comb_args *a, GLboolean texAlpha,
				   GLuint input, GLuint *out )
{
   GLuint f = R128_ALPHA_FACTOR_TEX_ALPHA, i = input, func;

   switch ( c->ModeA ) {
   case GL_INTERPOLATE:
      if ( c->ScaleShiftA )
	 return GL_FALSE;
      if ( a->src[2] == GL_TEXTURE && !texAlpha ) {
	 /* Weight 1 or 0 */
	 if ( a->op[2] == GL_ONE_MINUS_SRC_ALPHA ) {
	    a->src[0] = a->src[1];
	    a->op[0] = a->op[1];
	 }
      } else if ( !r128SameArg( a, 0, 1 ) ) {
	 return GL_FALSE;
      }
      goto replace;

   case GL_REPLACE:
      if ( c->ScaleShiftA )
	 return GL_FALSE;
   replace:
      func = R128_COMB_ALPHA_COPY_INP;
      i = r128AlphaInput( a->src[0], a->op[0] );
      if ( i == R128_NO_ARG ) {
	 func = R128_COMB_ALPHA_COPY;
	 i = input;
	 f = r128AlphaFactor( a->src[0], a->op[0], texAlpha );
	 if ( f == R128_NO_ARG )
	    return GL_FALSE;
      }
      break;

   case GL_MODULATE:
      func = c->ScaleShiftA == 2 ? R128_COMB_ALPHA_MODULATE4X :
	     c->ScaleShiftA == 1 ? R128_COMB_ALPHA_MODULATE2X :
	     R128_COMB_ALPHA_MODULATE;
      if ( !r128CommuteArgs( a, texAlpha, GL_TRUE, &f, &i ) )
	 return GL_FALSE;
      break;

   case GL_ADD:
      if ( c->ScaleShiftA )
	 return GL_FALSE;
      func = R128_COMB_ALPHA_ADD;
      if ( !r128CommuteArgs( a, texAlpha, GL_TRUE, &f, &i ) )
	 return GL_FALSE;
      break;

   case GL_ADD_SIGNED:
      if ( c->ScaleShiftA > 1 )
	 return GL_FALSE;
      func = c->ScaleShiftA ? R128_COMB_ALPHA_ADD_SIGNED2X :
			      R128_COMB_ALPHA_ADD_SIGNED;
      if ( !r128CommuteArgs( a, texAlpha, GL_TRUE, &f, &i ) )
	 return GL_FALSE;
      break;

   default:
      return GL_FALSE;
   }

   *out = func | f | i;
   return GL_TRUE;
}

static GLboolean r128UsesConstant( const struct gl_tex_env_combine_state *c )
{
   int k;

   for ( k = 0 ; k < c->_NumArgsRGB ; k++ ) {
      if ( c->SourceRGB[k] == GL_CONSTANT )
	 return GL_TRUE;
   }
   for ( k = 0 ; k < c->_NumArgsA ; k++ ) {
      if ( c->SourceA[k] == GL_CONSTANT )
	 return GL_TRUE;
   }
   return GL_FALSE;
}

static GLboolean r128UpdateTextureCombine( struct gl_context *ctx, int unit,
					   GLuint *combine )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   const struct gl_tex_env_combine_state *c =
      &ctx->Texture.FixedFuncUnit[rmesa->tmu_source[unit]].Combine;
   const GLboolean texAlpha =
      r128TexHasAlpha( rmesa->CurrentTexObj[unit]->textureFormat );
   struct r128_comb_args rgb, alpha;
   GLuint color, a;
   int k;

   for ( k = 0 ; k < 3 ; k++ ) {
      /* The previous stage of the first one is the primary color */
      rgb.src[k] = (c->SourceRGB[k] == GL_PREVIOUS && unit == 0) ?
		   GL_PRIMARY_COLOR : c->SourceRGB[k];
      rgb.op[k] = c->OperandRGB[k];
      alpha.src[k] = (c->SourceA[k] == GL_PREVIOUS && unit == 0) ?
		     GL_PRIMARY_COLOR : c->SourceA[k];
      alpha.op[k] = c->OperandA[k];
   }

   if ( !r128CombineColor( rmesa, c, &rgb, texAlpha,
			   unit ? R128_INPUT_FACTOR_PREV_COLOR :
				  R128_INPUT_FACTOR_INT_COLOR, &color ) ||
	!r128CombineAlpha( c, &alpha, texAlpha,
			   unit ? R128_INP_FACTOR_A_PREV_ALPHA :
				  R128_INP_FACTOR_A_INT_ALPHA, &a ) )
      return GL_FALSE;

   if ( r128UsesConstant( c ) )
      rmesa->const_units |= 1 << unit;

   *combine = color | a;
   return GL_TRUE;
}

static GLboolean r128UpdateTextureEnv( struct gl_context *ctx, int unit )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   GLint source = rmesa->tmu_source[unit];
   const struct gl_fixedfunc_texture_unit *texUnit =
      &ctx->Texture.FixedFuncUnit[source];
   const struct gl_texture_object *tObj = ctx->Texture.Unit[source]._Current;
   const GLenum format = tObj->Image[0][tObj->Attrib.BaseLevel]->_BaseFormat;
   GLuint combine, env_color;
   GLubyte c[4];
   int k;

   if ( R128_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "%s( %p, %d )\n",
	       __func__, (void *) ctx, unit );
   }

   for ( k = 0 ; k < 4 ; k++ )
      CLAMPED_FLOAT_TO_UBYTE( c[k], texUnit->EnvColor[k] );
   env_color = r128PackColor( 4, c[0], c[1], c[2], c[3] );
   rmesa->env_color[unit] = env_color;

   if ( texUnit->EnvMode == GL_COMBINE ) {
      if ( !r128UpdateTextureCombine( ctx, unit, &combine ) )
	 return GL_FALSE;
      goto done;
   }

   if ( unit == 0 ) {
      combine = INPUT_INTERP;
   } else {
      combine = INPUT_PREVIOUS;
   }

   /* Set the texture environment state */
   switch ( texUnit->EnvMode ) {
   case GL_REPLACE:
      switch ( format ) {
      case GL_RGBA:
      case GL_LUMINANCE_ALPHA:
      case GL_INTENSITY:
	 combine |= (COLOR_COMB_DISABLE |		/* C = Ct            */
		     ALPHA_COMB_DISABLE);		/* A = At            */
	 break;
      case GL_RGB:
      case GL_LUMINANCE:
	 combine |= (COLOR_COMB_DISABLE |		/* C = Ct            */
		     ALPHA_COMB_COPY_INPUT);		/* A = Af            */
	 break;
      case GL_ALPHA:
	 combine |= (COLOR_COMB_COPY_INPUT |		/* C = Cf            */
		     ALPHA_COMB_DISABLE);		/* A = At            */
	 break;
      case GL_COLOR_INDEX:
      default:
	 return GL_FALSE;
      }
      break;

   case GL_MODULATE:
      switch ( format ) {
      case GL_RGBA:
      case GL_LUMINANCE_ALPHA:
      case GL_INTENSITY:
	 combine |= (COLOR_COMB_MODULATE |		/* C = CfCt          */
		     ALPHA_COMB_MODULATE);		/* A = AfAt          */
	 break;
      case GL_RGB:
      case GL_LUMINANCE:
	 combine |= (COLOR_COMB_MODULATE |		/* C = CfCt          */
		     ALPHA_COMB_COPY_INPUT);		/* A = Af            */
	 break;
      case GL_ALPHA:
	 combine |= (COLOR_COMB_COPY_INPUT |		/* C = Cf            */
		     ALPHA_COMB_MODULATE);		/* A = AfAt          */
	 break;
      case GL_COLOR_INDEX:
      default:
	 return GL_FALSE;
      }
      break;

   case GL_DECAL:
      switch ( format ) {
      case GL_RGBA:
	 combine |= (COLOR_COMB_BLEND_TEX |		/* C = Cf(1-At)+CtAt */
		     ALPHA_COMB_COPY_INPUT);		/* A = Af            */
	 break;
      case GL_RGB:
	 combine |= (COLOR_COMB_DISABLE |		/* C = Ct            */
		     ALPHA_COMB_COPY_INPUT);		/* A = Af            */
	 break;
      case GL_ALPHA:
      case GL_LUMINANCE:
      case GL_LUMINANCE_ALPHA:
      case GL_INTENSITY:
	 /* Undefined behaviour - just copy the incoming fragment */
	 combine |= (COLOR_COMB_COPY_INPUT |		/* C = undefined     */
		     ALPHA_COMB_COPY_INPUT);		/* A = undefined     */
	 break;
      case GL_COLOR_INDEX:
      default:
	 return GL_FALSE;
      }
      break;

   case GL_BLEND:
      /* Rage 128 Pro and M3 can handle GL_BLEND texturing.
       */
      if ( !R128_IS_PLAIN( rmesa ) ) {
         /* XXX this hasn't been fully tested, I don't have a Pro card. -BP */
	 rmesa->const_units |= 1 << unit;
	 switch ( format ) {
	 case GL_RGBA:
	 case GL_LUMINANCE_ALPHA:
	    combine |= (COLOR_COMB_BLEND_COLOR |	/* C = Cf(1-Ct)+CcCt */
			ALPHA_COMB_MODULATE);		/* A = AfAt          */
	    break;

	 case GL_RGB:
	 case GL_LUMINANCE:
	    combine |= (COLOR_COMB_BLEND_COLOR |	/* C = Cf(1-Ct)+CcCt */
			ALPHA_COMB_COPY_INPUT);		/* A = Af            */
	    break;

	 case GL_ALPHA:
	    combine |= (COLOR_COMB_COPY_INPUT |		/* C = Cf            */
			ALPHA_COMB_MODULATE);		/* A = AfAt          */
	    break;

	 case GL_INTENSITY:
	    /* GH: We could be smarter about this... */
	    switch ( env_color & 0xff000000 ) {
	    case 0x00000000:
	       combine |= (COLOR_COMB_BLEND_COLOR |	/* C = Cf(1-It)+CcIt */
			   ALPHA_COMB_MODULATE_NTEX);	/* A = Af(1-It)      */
	       break;
	    default:
	       combine |= (COLOR_COMB_MODULATE |	/* C = fallback      */
			   ALPHA_COMB_MODULATE);	/* A = fallback      */
	       return GL_FALSE;
	    }
	    break;

	 case GL_COLOR_INDEX:
	 default:
	    return GL_FALSE;
	 }
	 break;
      }

      /* Rage 128 has to fake some cases of GL_BLEND, otherwise fallback
       * to software rendering.
       */
      if ( (rmesa->blend_flags & R128_BLEND_MULTITEX) ||
	   (env_color != 0x00000000 && env_color != 0xff000000 &&
	    env_color != 0x00ffffff && env_color != 0xffffffff) ) {
	 return GL_FALSE;
      }
      switch ( format ) {
      case GL_RGBA:
      case GL_LUMINANCE_ALPHA:
	 switch ( env_color & 0x00ffffff ) {
	 case 0x00000000:
	    combine |= (COLOR_COMB_MODULATE_NTEX |	/* C = Cf(1-Ct)      */
			ALPHA_COMB_MODULATE);		/* A = AfAt          */
	    break;
#if 0
         /* This isn't right - BP */
	 case 0x00ffffff:
	    if ( unit == 0 ) {
	       combine |= (COLOR_COMB_MODULATE_NTEX |	/* C = Cf(1-Ct)      */
			   ALPHA_COMB_MODULATE);	/* A = AfAt          */
	    } else {
	       combine |= (COLOR_COMB_ADD |		/* C = Cf+Ct         */
			   ALPHA_COMB_COPY_INPUT);	/* A = Af            */
	    }
	    break;
#endif
	 default:
	    combine |= (COLOR_COMB_MODULATE |		/* C = fallback      */
			ALPHA_COMB_MODULATE);		/* A = fallback      */
	    return GL_FALSE;
	 }
	 break;
      case GL_RGB:
      case GL_LUMINANCE:
	 switch ( env_color & 0x00ffffff ) {
	 case 0x00000000:
	    combine |= (COLOR_COMB_MODULATE_NTEX |	/* C = Cf(1-Ct)      */
			ALPHA_COMB_COPY_INPUT);		/* A = Af            */
	    break;
#if 0
         /* This isn't right - BP */
	 case 0x00ffffff:
	    if ( unit == 0 ) {
	       combine |= (COLOR_COMB_MODULATE_NTEX |	/* C = Cf(1-Ct)      */
			   ALPHA_COMB_COPY_INPUT);	/* A = Af            */
	    } else {
	       combine |= (COLOR_COMB_ADD |		/* C = Cf+Ct         */
			   ALPHA_COMB_COPY_INPUT);	/* A = Af            */
	    }
	    break;
#endif
	 default:
	    combine |= (COLOR_COMB_MODULATE |		/* C = fallback      */
			ALPHA_COMB_COPY_INPUT);		/* A = fallback      */
	    return GL_FALSE;
	 }
	 break;
      case GL_ALPHA:
	 if ( unit == 0 ) {
	    combine |= (COLOR_COMB_COPY_INPUT |		/* C = Cf            */
			ALPHA_COMB_MODULATE);		/* A = AfAt          */
	 } else {
	    combine |= (COLOR_COMB_COPY_INPUT |		/* C = Cf            */
			ALPHA_COMB_COPY_INPUT);		/* A = Af            */
	 }
	 break;
      case GL_INTENSITY:
	 switch ( env_color & 0x00ffffff ) {
	 case 0x00000000:
	    combine |= COLOR_COMB_MODULATE_NTEX;	/* C = Cf(1-It)      */
	    break;
#if 0
         /* This isn't right - BP */
	 case 0x00ffffff:
	    if ( unit == 0 ) {
	       combine |= COLOR_COMB_MODULATE_NTEX;	/* C = Cf(1-It)      */
	    } else {
	       combine |= COLOR_COMB_ADD;		/* C = Cf+It         */
	    }
	    break;
#endif
	 default:
	    combine |= (COLOR_COMB_MODULATE |		/* C = fallback      */
			ALPHA_COMB_MODULATE);		/* A = fallback      */
	    return GL_FALSE;
	 }
	 switch ( env_color & 0xff000000 ) {
	 case 0x00000000:
	    combine |= ALPHA_COMB_MODULATE_NTEX;	/* A = Af(1-It)      */
	    break;
#if 0
         /* This isn't right - BP */
	 case 0xff000000:
	    if ( unit == 0 ) {
	       combine |= ALPHA_COMB_MODULATE_NTEX;	/* A = Af(1-It)      */
	    } else {
	       combine |= ALPHA_COMB_ADD;		/* A = Af+It         */
	    }
	    break;
#endif
	 default:
	    combine |= (COLOR_COMB_MODULATE |		/* C = fallback      */
			ALPHA_COMB_MODULATE);		/* A = fallback      */
	    return GL_FALSE;
	 }
	 break;
      case GL_COLOR_INDEX:
      default:
	 return GL_FALSE;
      }
      break;

   case GL_ADD:
      switch ( format ) {
      case GL_RGBA:
      case GL_LUMINANCE_ALPHA:
	 combine |= (COLOR_COMB_ADD |			/* C = Cf+Ct         */
		     ALPHA_COMB_MODULATE);		/* A = AfAt          */
	 break;
      case GL_RGB:
      case GL_LUMINANCE:
	 combine |= (COLOR_COMB_ADD |			/* C = Cf+Ct         */
		     ALPHA_COMB_COPY_INPUT);		/* A = Af            */
	 break;
      case GL_ALPHA:
	 combine |= (COLOR_COMB_COPY_INPUT |		/* C = Cf            */
		     ALPHA_COMB_MODULATE);		/* A = AfAt          */
	 break;
      case GL_INTENSITY:
	 combine |= (COLOR_COMB_ADD |			/* C = Cf+Ct         */
		     ALPHA_COMB_ADD);			/* A = Af+At         */
	 break;
      case GL_COLOR_INDEX:
      default:
	 return GL_FALSE;
      }
      break;

   default:
      return GL_FALSE;
   }

done:
   if ( rmesa->tex_combine[unit] != combine ) {
     rmesa->tex_combine[unit] = combine;
     rmesa->dirty |= R128_UPLOAD_TEX0 << unit;
   }
   return GL_TRUE;
}


static void disable_tex( struct gl_context *ctx, int unit )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   rmesa->CurrentTexObj[unit] = NULL;
   rmesa->setup.tex_cntl_c &= ~(R128_TEXMAP_ENABLE << unit);
   rmesa->dirty |= R128_UPLOAD_CONTEXT;

   /* If either texture unit is disabled, then multitexturing is not
    * happening.
    */
   rmesa->blend_flags &= ~R128_BLEND_MULTITEX;
}

static GLboolean update_tex_common( struct gl_context *ctx, int unit )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   const int source = rmesa->tmu_source[unit];
   struct gl_texture_object *tObj = ctx->Texture.Unit[source]._Current;
   r128TexObjPtr t = r128_tex_obj( tObj );
   const struct gl_sampler_object *samp = _mesa_get_samplerobj( ctx, source );

   /* Fallback if there's a texture border */
   if ( tObj->Image[0][tObj->Attrib.BaseLevel]->Border > 0 )
      return GL_FALSE;

   /* The border color mode clamps the coordinates to [0,1] like GL_CLAMP */
   if ( samp->Attrib.WrapS == GL_CLAMP_TO_BORDER ||
	(tObj->Target != GL_TEXTURE_1D &&
	 samp->Attrib.WrapT == GL_CLAMP_TO_BORDER) )
      return GL_FALSE;

   r128SetTexSampler( t, samp );
   if ( !r128SetTexImages( rmesa, tObj, samp ) )
      return GL_FALSE;

   rmesa->CurrentTexObj[unit] = t;
   rmesa->dirty |= R128_UPLOAD_TEX0 << unit;

   /* The texture unit samples 1/64 texel too low at positive coordinates
    * (probed), see r128SetupTexShift()
    */
   {
      const struct gl_texture_image *base = tObj->Image[0][t->firstLevel];
      const GLenum wrap[2] = { samp->Attrib.WrapS,
			       tObj->Target == GL_TEXTURE_1D ? GL_REPEAT :
			       samp->Attrib.WrapT };
      int j;

      rmesa->st_bias[unit][0] = 1.0F / (64 * base->Width);
      rmesa->st_bias[unit][1] = 1.0F / (64 * base->Height);
      for ( j = 0 ; j < 2 ; j++ )
	 rmesa->st_wrap[unit][j] = wrap[j] == GL_REPEAT ? 1 :
				   wrap[j] == GL_MIRRORED_REPEAT ? 2 : 0;
   }

   if ( unit == 0 ) {
      rmesa->setup.tex_cntl_c       |= R128_TEXMAP_ENABLE;
      rmesa->setup.scale_3d_cntl    &= ~R128_TEX_CACHE_SPLIT;
   }
   else {
      rmesa->setup.tex_cntl_c       |= R128_SEC_TEXMAP_ENABLE;
      rmesa->setup.scale_3d_cntl    |= R128_TEX_CACHE_SPLIT;

      /* If the second TMU is enabled, then multitexturing is happening.
       */
      if ( R128_IS_PLAIN( rmesa ) )
	  rmesa->blend_flags            |= R128_BLEND_MULTITEX;
   }

   rmesa->dirty |= R128_UPLOAD_CONTEXT;

   return r128UpdateTextureEnv( ctx, unit );
}

static GLboolean updateTextureUnit( struct gl_context *ctx, int unit,
				    GLboolean enabled )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   const int source = rmesa->tmu_source[unit];
   const struct gl_texture_object *tObj = ctx->Texture.Unit[source]._Current;

   if ( !enabled || !tObj ) {
      disable_tex( ctx, unit );
      return GL_TRUE;
   }

   /* 3D, cube map and rectangle textures need the software rasterizer */
   if ( tObj->Target != GL_TEXTURE_1D && tObj->Target != GL_TEXTURE_2D ) {
      disable_tex( ctx, unit );
      return GL_FALSE;
   }

   return update_tex_common( ctx, unit );
}


/**
 * The LOD bias of TEX_CNTL_C is shared by both units.  The DRI1 driver
 * used 0x3f without bias, the field is taken as 1/128 mip level per step
 * (strides of 0.5 to 2.0).  Units whose bias makes no difference (no
 * mipmaps and one filter) are ignored, different or out of range biases
 * need the software rasterizer.
 */
static GLboolean r128UpdateLodBias( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   const GLfloat max = ctx->Const.MaxTextureLodBias;
   GLboolean found = GL_FALSE;
   GLfloat bias = 0.0F;
   uint32_t t;
   long field;
   int unit;

   for ( unit = 0 ; unit < 2 ; unit++ ) {
      const int source = rmesa->tmu_source[unit];
      const struct gl_sampler_object *samp;
      GLfloat b;

      if ( !rmesa->CurrentTexObj[unit] )
	 continue;

      samp = _mesa_get_samplerobj( ctx, source );
      if ( !r128IsMipmapFilter( samp->Attrib.MinFilter ) &&
	   samp->Attrib.MinFilter == samp->Attrib.MagFilter )
	 continue;

      b = CLAMP( ctx->Texture.Unit[source].LodBias + samp->Attrib.LodBias,
		 -max, max );
      if ( found && b != bias )
	 return GL_FALSE;
      bias = b;
      found = GL_TRUE;
   }

   field = 0x3f - _mesa_lroundevenf( bias * 128.0F );
   if ( field < -128 || field > 127 )
      return GL_FALSE;

   t = (rmesa->setup.tex_cntl_c & ~R128_LOD_BIAS_MASK) |
       (((uint32_t) field & 0xff) << R128_LOD_BIAS_SHIFT);
   if ( rmesa->setup.tex_cntl_c != t ) {
      rmesa->setup.tex_cntl_c = t;
      rmesa->dirty |= R128_UPLOAD_CONTEXT;
   }
   return GL_TRUE;
}

void r128UpdateTextureState( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   const GLbitfield enabled = ctx->Texture._EnabledCoordUnits;
   GLboolean ok;

   FLUSH_BATCH( rmesa );

   /* This works around a quirk with the R128 hardware.  If only OpenGL
    * TEXTURE1 is enabled, then the hardware TEXTURE0 must be used.  The
    * hardware TEXTURE1 can ONLY be used when hardware TEXTURE0 is also used.
    */
   rmesa->tmu_source[0] = 0;
   rmesa->tmu_source[1] = 1;

   if ((enabled & 0x03) == 0x02) {
      /* only texture 1 enabled */
      rmesa->tmu_source[0] = 1;
      rmesa->tmu_source[1] = 0;
   }

   rmesa->const_units = 0;
   ok = (updateTextureUnit( ctx, 0, (enabled & 0x03) != 0 ) &&
	 updateTextureUnit( ctx, 1, (enabled & 0x03) == 0x03 ));

   /* Both units share the constant color register */
   if ( ok && rmesa->const_units ) {
      const int unit = (rmesa->const_units & 1) ? 0 : 1;

      if ( rmesa->const_units == 0x3 &&
	   rmesa->env_color[0] != rmesa->env_color[1] )
	 ok = GL_FALSE;
      else if ( rmesa->setup.constant_color_c != rmesa->env_color[unit] ) {
	 rmesa->setup.constant_color_c = rmesa->env_color[unit];
	 rmesa->dirty |= R128_UPLOAD_CONTEXT;
      }
   }

   if ( ok )
      ok = r128UpdateLodBias( ctx );

   FALLBACK( rmesa, R128_FALLBACK_TEXTURE, !ok );
}
