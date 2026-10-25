/*
 * Author: Max Lingua <sunmax@libero.it>
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * Texture unit state of the DRI2 port.
 */

#include <math.h>

#include "main/glheader.h"
#include "main/macros.h"
#include "main/mtypes.h"
#include "main/samplerobj.h"

#include "s3v_context.h"
#include "s3v_ioctl.h"
#include "s3v_tex.h"

/* Texture environment as mapped by the experimental driver */
static GLboolean
s3vTexEnv( GLenum mode, GLuint *blend, GLuint *prim )
{
   switch (mode) {
   case GL_REPLACE:
      *blend = S3VIRGE_CMD_TEXBLEND_REFLECT;
      *prim = S3VIRGE_TRI_TEX_UNLIT;
      return GL_TRUE;
   case GL_MODULATE:
      *blend = S3VIRGE_CMD_TEXBLEND_MODULATE;
      *prim = S3VIRGE_TRI_TEX_LIT;
      return GL_TRUE;
   case GL_DECAL:
      *blend = S3VIRGE_CMD_TEXBLEND_DECAL;
      *prim = S3VIRGE_TRI_TEX_LIT;
      return GL_TRUE;
   default:
      return GL_FALSE;
   }
}

/* Point the texture state at a stored level */
static void
s3vBindTexLevel( s3vContextPtr vmesa, GLuint i )
{
   const s3vTextureObjectPtr t = vmesa->CurrentTexObj;
   const struct s3v_tex_level *l = &t->levels[i];

   vmesa->tex_cur = i;
   vmesa->tex_offset = l->offset;
   vmesa->tex_pitch = l->pitch;
   vmesa->tex_level = l->level;
   /* Rectangle textures are addressed in texels already */
   if (t->base.Target == GL_TEXTURE_RECTANGLE) {
      vmesa->tex_scale_s = 1.0f;
      vmesa->tex_scale_t = 1.0f;
   } else {
      vmesa->tex_scale_s = l->width;
      vmesa->tex_scale_t = l->height;
   }
}

static inline GLuint
s3vFilterBits( GLboolean linear )
{
   return linear ? S3VIRGE_CMD_FILTER_LINEAR : S3VIRGE_CMD_FILTER_NEAREST;
}

/**
 * Bind the level and filter of a primitive's level of detail lambda (GL 1.2
 * 3.8.5-3.8.8), flushing the triangles of the previous binding.  The
 * engine samples one flat level, LINEAR_MIPMAP_* take the nearest level.
 */
void
s3vSelectTexLevel( s3vContextPtr vmesa, GLfloat lambda )
{
   const s3vTextureObjectPtr t = vmesa->CurrentTexObj;
   GLuint i = 0, filter = vmesa->tex_mag_filter;

   lambda = CLAMP( lambda + vmesa->tex_lod_bias, vmesa->tex_min_lod,
		   vmesa->tex_max_lod );
   if (lambda > vmesa->tex_lod_thresh) {
      filter = vmesa->tex_min_filter;
      if (lambda > 0.5f)
	 i = lambda < t->numLevels - 0.5f ?
	     (GLuint) ceilf( lambda + 0.5f ) - 1 : t->numLevels - 1;
   }

   if (i == vmesa->tex_cur &&
       filter == (vmesa->cmd & S3VIRGE_CMD_FILTER_MASK))
      return;

   FLUSH_BATCH( vmesa );
   s3vBindTexLevel( vmesa, i );
   vmesa->cmd = (vmesa->cmd & ~(S3VIRGE_CMD_FILTER_MASK |
				S3VIRGE_CMD_MIP_LEVEL_MASK)) | filter |
		(t->levels[i].level << S3VIRGE_CMD_MIP_LEVEL_SHIFT);
   vmesa->dirty |= S3V_UPLOAD_CONTEXT;
}

/**
 * Validate texture unit 0, the only one of the hardware.  Returns the
 * texture bits of the 3D command, called after the pending triangles
 * were flushed.
 */
GLuint
s3vUpdateTextureState( struct gl_context *ctx )
{
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);
   struct gl_texture_object *tObj = ctx->Texture.Unit[0]._Current;
   const struct gl_sampler_object *samp = _mesa_get_samplerobj( ctx, 0 );
   s3vTextureObjectPtr t;
   GLuint blend, prim;
   GLenum minf, magf;
   GLboolean ok;

   vmesa->CurrentTexObj = NULL;
   vmesa->tex_bo = NULL;
   vmesa->tex_lod = GL_FALSE;
   vmesa->tri_prim = S3VIRGE_TRI_GOURAUD;

   if (!ctx->Texture._EnabledCoordUnits) {
      FALLBACK( ctx, S3V_FALLBACK_TEXTURE, GL_FALSE );
      return S3VIRGE_CMD_FILTER_NEAREST;
   }

   t = s3v_tex_obj( tObj );
   ok = ctx->Texture._EnabledCoordUnits == 0x1 && tObj &&
	(tObj->Target == GL_TEXTURE_2D || tObj->Target == GL_TEXTURE_RECTANGLE) &&
	s3vTexEnv( ctx->Texture.FixedFuncUnit[0].EnvMode, &blend, &prim ) &&
	s3vSetupTexture( vmesa, t, samp );

   FALLBACK( ctx, S3V_FALLBACK_TEXTURE, !ok );
   if (!ok)
      return S3VIRGE_CMD_FILTER_NEAREST;

   vmesa->CurrentTexObj = t;
   vmesa->tex_bo = t->bo;
   vmesa->tri_prim = prim;
   s3vBindTexLevel( vmesa, 0 );

   minf = samp->Attrib.MinFilter;
   magf = samp->Attrib.MagFilter;
   if (!s3vMipmapFilter( minf ))
      return t->cmd | blend;

   vmesa->tex_lod = GL_TRUE;
   vmesa->tex_lod_bias = CLAMP( ctx->Texture.Unit[0].LodBias +
				samp->Attrib.LodBias,
				-ctx->Const.MaxTextureLodBias,
				ctx->Const.MaxTextureLodBias );
   vmesa->tex_min_lod = samp->Attrib.MinLod;
   vmesa->tex_max_lod = samp->Attrib.MaxLod;
   vmesa->tex_min_filter = s3vFilterBits( minf == GL_LINEAR_MIPMAP_NEAREST ||
					  minf == GL_LINEAR_MIPMAP_LINEAR );
   vmesa->tex_mag_filter = s3vFilterBits( magf == GL_LINEAR );
   /* GL 1.2 3.8.8 */
   vmesa->tex_lod_thresh = magf == GL_LINEAR &&
      (minf == GL_NEAREST_MIPMAP_NEAREST ||
       minf == GL_NEAREST_MIPMAP_LINEAR) ? 0.5f : 0.0f;

   /* The base level with magnification until a primitive selects */
   return (t->cmd & ~S3VIRGE_CMD_FILTER_MASK) | vmesa->tex_mag_filter | blend;
}
