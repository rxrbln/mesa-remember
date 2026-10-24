/*
 * GLX Hardware Device Driver for Intel i810
 * Copyright (C) 1999 Keith Whitwell
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * KEITH WHITWELL, OR ANY OTHER CONTRIBUTORS BE LIABLE FOR ANY CLAIM, 
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR 
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE 
 * OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 */

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/enums.h"
#include "main/mipmap.h"
#include "main/samplerobj.h"
#include "main/texstore.h"
#include "main/teximage.h"
#include "main/texobj.h"
#include "main/texformat.h"
#include "main/colormac.h"
#include "swrast/swrast.h"
#include "util/u_memory.h"

#include "i810context.h"
#include "i810tex.h"
#include "i810ioctl.h"
#include "i810state.h"


/*
 * Compute the 'S2.4' lod bias factor from the floating point OpenGL bias.
 */
static GLuint i810ComputeLodBias(GLfloat bias)
{
   int b = (int) (bias * 16.0) + 12;
   if (b > 63)
      b = 63;
   else if (b < -64)
      b = -64;
   return (GLuint) (b & MLC_LOD_BIAS_MASK);
}


static void i810SetTexWrapping(i810TextureObjectPtr tex,
			       GLenum swrap, GLenum twrap)
{
   tex->Setup[I810_TEXREG_MCS] &= ~(MCS_U_STATE_MASK| MCS_V_STATE_MASK);

   switch( swrap ) {
   case GL_REPEAT:
      tex->Setup[I810_TEXREG_MCS] |= MCS_U_WRAP;
      break;
   case GL_MIRRORED_REPEAT:
      tex->Setup[I810_TEXREG_MCS] |= MCS_U_MIRROR;
      break;
   default:
      tex->Setup[I810_TEXREG_MCS] |= MCS_U_CLAMP;
      break;
   }

   switch( twrap ) {
   case GL_REPEAT:
      tex->Setup[I810_TEXREG_MCS] |= MCS_V_WRAP;
      break;
   case GL_MIRRORED_REPEAT:
      tex->Setup[I810_TEXREG_MCS] |= MCS_V_MIRROR;
      break;
   default:
      tex->Setup[I810_TEXREG_MCS] |= MCS_V_CLAMP;
      break;
   }
}


static void i810SetTexFilter(i810ContextPtr imesa,
			     i810TextureObjectPtr t,
			     GLenum minf, GLenum magf,
			     GLfloat bias)
{
   t->Setup[I810_TEXREG_MF] &= ~(MF_MIN_MASK|
				 MF_MAG_MASK|
				 MF_MIP_MASK);
   t->Setup[I810_TEXREG_MLC] &= ~(MLC_LOD_BIAS_MASK);

   switch (minf) {
   case GL_NEAREST:
      t->Setup[I810_TEXREG_MF] |= MF_MIN_NEAREST | MF_MIP_NONE;
      break;
   case GL_LINEAR:
      t->Setup[I810_TEXREG_MF] |= MF_MIN_LINEAR | MF_MIP_NONE;
      break;
   case GL_NEAREST_MIPMAP_NEAREST:
      t->Setup[I810_TEXREG_MF] |= MF_MIN_NEAREST | MF_MIP_NEAREST;
      break;
   case GL_LINEAR_MIPMAP_NEAREST:
      t->Setup[I810_TEXREG_MF] |= MF_MIN_LINEAR | MF_MIP_NEAREST;
      break;
   case GL_NEAREST_MIPMAP_LINEAR:
      if (IS_I815(imesa))
	 t->Setup[I810_TEXREG_MF] |= MF_MIN_NEAREST | MF_MIP_LINEAR;
      else
	 t->Setup[I810_TEXREG_MF] |= MF_MIN_NEAREST | MF_MIP_DITHER;
      bias -= 0.5; /* always biasing here looks better */
      break;
   case GL_LINEAR_MIPMAP_LINEAR:
      if (IS_I815(imesa))
	 t->Setup[I810_TEXREG_MF] |= MF_MIN_LINEAR | MF_MIP_LINEAR;
      else
	 t->Setup[I810_TEXREG_MF] |= MF_MIN_LINEAR | MF_MIP_DITHER;
      break;
   default:
      return;
   }

   switch (magf) {
   case GL_NEAREST:
      t->Setup[I810_TEXREG_MF] |= MF_MAG_NEAREST;
      break;
   case GL_LINEAR:
      t->Setup[I810_TEXREG_MF] |= MF_MAG_LINEAR;
      break;
   default:
      return;
   }

   t->Setup[I810_TEXREG_MLC] |= i810ComputeLodBias(bias);
}


/**
 * Update the wrap and filter state from the sampler in effect for a unit,
 * bias is the LOD bias of the unit.
 */
void i810SetTexSampler( i810ContextPtr imesa, i810TextureObjectPtr t,
			const struct gl_sampler_object *samp, GLfloat bias )
{
   i810SetTexWrapping( t, samp->Attrib.WrapS, samp->Attrib.WrapT );
   i810SetTexFilter( imesa, t, samp->Attrib.MinFilter, samp->Attrib.MagFilter,
		     bias + samp->Attrib.LodBias );
}


/**
 * Setup hardware bits for new texture environment settings.
 */
static void i810TexEnv( struct gl_context *ctx, GLenum target,
			GLenum pname, const GLfloat *param )
{
   i810ContextPtr imesa = I810_CONTEXT( ctx );
   const GLuint unit = ctx->Texture.CurrentUnit;
   const struct gl_fixedfunc_texture_unit *texUnit =
      &ctx->Texture.FixedFuncUnit[unit];

   /* Only one env color.  Need a fallback if env colors are different
    * and texture setup references env color in both units.
    */
   switch (pname) {
   case GL_TEXTURE_ENV_COLOR: {
      GLubyte c[4];
      GLuint envColor;

      UNCLAMPED_FLOAT_TO_UBYTE(c[0], texUnit->EnvColor[0]);
      UNCLAMPED_FLOAT_TO_UBYTE(c[1], texUnit->EnvColor[1]);
      UNCLAMPED_FLOAT_TO_UBYTE(c[2], texUnit->EnvColor[2]);
      UNCLAMPED_FLOAT_TO_UBYTE(c[3], texUnit->EnvColor[3]);
      envColor = PACK_COLOR_8888( c[3], c[0], c[1], c[2] );

      if (imesa->Setup[I810_CTXREG_CF1] != envColor) {
	 I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
	 imesa->Setup[I810_CTXREG_CF1] = envColor;
      }
      break;
   }

   default:
      break;
   }
}


static void i810DeleteTexture( struct gl_context *ctx,
			       struct gl_texture_object *tObj )
{
   i810ContextPtr imesa = I810_CONTEXT( ctx );

   FLUSH_BATCH( imesa );
   i810DestroyTexObj( imesa, i810_tex_obj( tObj ) );

   /* Free mipmap images and the texture object itself */
   _mesa_delete_texture_object(ctx, tObj);
}

/**
 * Choose a Mesa texture format to match the requested format.
 *
 * The i810 only supports 5 texture modes that are useful to Mesa.  That
 * makes this routine pretty simple.
 */
static mesa_format
i810ChooseTextureFormat( struct gl_context *ctx, GLenum target,
			 GLint internalFormat, GLenum format, GLenum type )
{
   switch ( internalFormat ) {
   case 4:
   case GL_RGBA:
   case GL_RGBA2:
   case GL_RGBA4:
   case GL_RGB5_A1:
   case GL_RGBA8:
   case GL_RGB10_A2:
   case GL_RGBA12:
   case GL_RGBA16:
   case GL_COMPRESSED_RGBA:
      if ( ((format == GL_BGRA) && (type == GL_UNSIGNED_SHORT_1_5_5_5_REV))
	   || ((format == GL_RGBA) && (type == GL_UNSIGNED_SHORT_5_5_5_1))
	   || (internalFormat == GL_RGB5_A1) ) {
	 return MESA_FORMAT_B5G5R5A1_UNORM;
      }
      return MESA_FORMAT_B4G4R4A4_UNORM;

   case 3:
   case GL_RGB:
   case GL_COMPRESSED_RGB:
   case GL_R3_G3_B2:
   case GL_RGB4:
   case GL_RGB5:
   case GL_RGB8:
   case GL_RGB10:
   case GL_RGB12:
   case GL_RGB16:
      return MESA_FORMAT_B5G6R5_UNORM;

   case GL_ALPHA:
   case GL_ALPHA4:
   case GL_ALPHA8:
   case GL_ALPHA12:
   case GL_ALPHA16:
   case GL_COMPRESSED_ALPHA:
   case 1:
   case GL_LUMINANCE:
   case GL_LUMINANCE4:
   case GL_LUMINANCE8:
   case GL_LUMINANCE12:
   case GL_LUMINANCE16:
   case GL_COMPRESSED_LUMINANCE:
   case 2:
   case GL_LUMINANCE_ALPHA:
   case GL_LUMINANCE4_ALPHA4:
   case GL_LUMINANCE6_ALPHA2:
   case GL_LUMINANCE8_ALPHA8:
   case GL_LUMINANCE12_ALPHA4:
   case GL_LUMINANCE12_ALPHA12:
   case GL_LUMINANCE16_ALPHA16:
   case GL_COMPRESSED_LUMINANCE_ALPHA:
   case GL_INTENSITY:
   case GL_INTENSITY4:
   case GL_INTENSITY8:
   case GL_INTENSITY12:
   case GL_INTENSITY16:
   case GL_COMPRESSED_INTENSITY:
      return MESA_FORMAT_LA_UNORM8;

   case GL_YCBCR_MESA:
      if (type == GL_UNSIGNED_SHORT_8_8_MESA ||
	  type == GL_UNSIGNED_BYTE)
	 return MESA_FORMAT_YCBCR;
      else
	 return MESA_FORMAT_YCBCR_REV;

   default:
      return _mesa_choose_tex_format( ctx, target, internalFormat,
				      format, type );
   }
}

/**
 * Allocate a new texture object.
 * Called via ctx->Driver.NewTextureObject.
 */
static struct gl_texture_object *
i810NewTextureObject( struct gl_context *ctx, GLuint name, GLenum target )
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);
   i810TextureObjectPtr t = CALLOC_STRUCT( i810_texture_object_t );

   if (t == NULL)
      return NULL;

   _mesa_initialize_texture_object( ctx, &t->base, name, target );

   /* Initialize non-image-dependent parts of the state:
    */
   t->Setup[I810_TEXREG_MI1] = MI1_MAP_0;
   t->Setup[I810_TEXREG_MI2] = MI2_DIMENSIONS_ARE_LOG2;
   t->Setup[I810_TEXREG_MLC] = (GFX_OP_MAP_LOD_CTL |
				MLC_MAP_0 |
				MLC_DITHER_WEIGHT_12 |
				MLC_UPDATE_LOD_BIAS |
				0x0);
   t->Setup[I810_TEXREG_MCS] = (GFX_OP_MAP_COORD_SETS |
				MCS_COORD_0 |
				MCS_UPDATE_NORMALIZED |
				MCS_NORMALIZED_COORDS |
				MCS_UPDATE_V_STATE |
				MCS_V_WRAP |
				MCS_UPDATE_U_STATE |
				MCS_U_WRAP);
   t->Setup[I810_TEXREG_MF] = (GFX_OP_MAP_FILTER |
			       MF_MAP_0 |
			       MF_UPDATE_ANISOTROPIC |
			       MF_UPDATE_MIP_FILTER |
			       MF_UPDATE_MAG_FILTER |
			       MF_UPDATE_MIN_FILTER);
   t->Setup[I810_TEXREG_MLL] = (GFX_OP_MAP_LOD_LIMITS |
				MLL_MAP_0 |
				MLL_UPDATE_MAX_MIP |
				MLL_UPDATE_MIN_MIP);
   t->dirty = GL_TRUE;

   i810SetTexSampler( imesa, t, &t->base.Sampler, 0.0 );

   return &t->base;
}


/* Every write to a texture image goes through here, the buffer object
 * copy is refreshed before the texture is used next.
 */
static void
i810MapTextureImage( struct gl_context *ctx, struct gl_texture_image *texImage,
		     GLuint slice, GLuint x, GLuint y, GLuint w, GLuint h,
		     GLbitfield mode, GLubyte **map, GLint *stride )
{
   if (mode & GL_MAP_WRITE_BIT) {
      i810_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
      I810_CONTEXT(ctx)->NewGLState |= _NEW_TEXTURE;
   }

   _swrast_map_teximage( ctx, texImage, slice, x, y, w, h, mode, map, stride );
}

static GLboolean
i810AllocTextureImageBuffer( struct gl_context *ctx,
			     struct gl_texture_image *texImage )
{
   i810_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
   I810_CONTEXT(ctx)->NewGLState |= _NEW_TEXTURE;

   return _swrast_alloc_texture_image_buffer( ctx, texImage );
}

void i810InitTextureFuncs( struct dd_function_table *functions )
{
   functions->ChooseTextureFormat	= i810ChooseTextureFormat;
   functions->NewTextureObject		= i810NewTextureObject;
   functions->DeleteTexture		= i810DeleteTexture;
   functions->TexEnv			= i810TexEnv;
   functions->MapTextureImage		= i810MapTextureImage;
   functions->AllocTextureImageBuffer	= i810AllocTextureImageBuffer;
   functions->GenerateMipmap		= _mesa_generate_mipmap;
}
