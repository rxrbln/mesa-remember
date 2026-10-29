/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * Texture unit state of the CL-GD5465 DRI2 driver, after the s3v driver
 * by Max Lingua <sunmax@libero.it>.
 */

#include <math.h>

#include "main/glheader.h"
#include "main/macros.h"
#include "main/mtypes.h"
#include "main/samplerobj.h"
#include "util/u_math.h"

#include "lg_context.h"
#include "lg_ioctl.h"
#include "lg_tex.h"

/* Texture environments of the engine: modulate or replace (decal) */
static GLboolean
lgTexEnv( GLenum mode, const struct gl_texture_image *img, GLuint *flags )
{
   switch (mode) {
   case GL_REPLACE:
      /* GL_ALPHA replaces only alpha, the stored colour is white */
      *flags = 0;
      return img->_BaseFormat != GL_ALPHA;
   case GL_MODULATE:
      *flags = LAGUNA_PRIM_MODULATE;
      return GL_TRUE;
   case GL_DECAL:
      /* Equal to replace without texture alpha */
      *flags = 0;
      return img->_BaseFormat == GL_RGB;
   default:
      return GL_FALSE;
   }
}

/* Point the texture state at a stored level */
static void
lgBindTexLevel( lgContextPtr lmesa, GLuint i, GLuint filter )
{
   const lgTextureObjectPtr t = lmesa->CurrentTexObj;
   const struct lg_tex_level *l = &t->levels[i];

   lmesa->tex_cur = i;
   lmesa->tex_offset = t->origin + l->offset;
   lmesa->tex_control = (t->control & ~LAGUNA_TEX_BILINEAR) | filter |
			(l->wcode << LAGUNA_TEX_WIDTH_SHIFT) |
			(l->hcode << LAGUNA_TEX_HEIGHT_SHIFT);
   /* Coordinates in texels of the stored rectangle: replicated power of
    * two levels fill it, padded ones only their image
    */
   if (t->base.Target == GL_TEXTURE_RECTANGLE) {
      lmesa->setup.tex_w = 1.0f;
      lmesa->setup.tex_h = 1.0f;
   } else {
      lmesa->setup.tex_w = util_is_power_of_two_nonzero( l->width ) ?
			   16u << l->wcode : l->width;
      lmesa->setup.tex_h = util_is_power_of_two_nonzero( l->height ) ?
			   16u << l->hcode : l->height;
   }
   lmesa->dirty |= LG_UPLOAD_TEXTURE;
}

/**
 * Bind the level and filter of a primitive's level of detail lambda (GL 1.2
 * 3.8.5-3.8.8), flushing the primitives of the previous binding.  The
 * engine samples one level, LINEAR_MIPMAP_* take the nearest level.
 */
void
lgSelectTexLevel( lgContextPtr lmesa, GLfloat lambda )
{
   const lgTextureObjectPtr t = lmesa->CurrentTexObj;
   GLuint i = 0, filter = lmesa->tex_mag_filter;

   lambda = CLAMP( lambda + lmesa->tex_lod_bias, lmesa->tex_min_lod,
		   lmesa->tex_max_lod );
   if (lambda > lmesa->tex_lod_thresh) {
      filter = lmesa->tex_min_filter;
      if (lambda > 0.5f)
	 i = lambda < t->numLevels - 0.5f ?
	     (GLuint) ceilf( lambda + 0.5f ) - 1 : t->numLevels - 1;
   }

   if (i == lmesa->tex_cur &&
       filter == (lmesa->tex_control & LAGUNA_TEX_BILINEAR))
      return;

   FLUSH_BATCH( lmesa );
   lgBindTexLevel( lmesa, i, filter );
}

/**
 * Validate texture unit 0, the only one of the hardware.  Returns the
 * primitive header flags of the texture, called after the pending
 * primitives were flushed.
 */
GLuint
lgUpdateTextureState( struct gl_context *ctx )
{
   lgContextPtr lmesa = LG_CONTEXT(ctx);
   struct gl_texture_object *tObj = ctx->Texture.Unit[0]._Current;
   const struct gl_sampler_object *samp = _mesa_get_samplerobj( ctx, 0 );
   lgTextureObjectPtr t;
   GLuint flags = 0, variant = LG_TEX_IMAGE;
   GLenum minf, magf;
   GLboolean ok;

   if (lmesa->tex_bo)
      lmesa->dirty |= LG_UPLOAD_TEXTURE;
   lmesa->CurrentTexObj = NULL;
   lmesa->tex_bo = NULL;
   lmesa->tex_lod = GL_FALSE;
   lmesa->colorkey = GL_FALSE;

   if (!ctx->Texture._EnabledCoordUnits) {
      FALLBACK( ctx, LG_FALLBACK_TEXTURE, GL_FALSE );
      return 0;
   }

   t = lg_tex_obj( tObj );
   ok = ctx->Texture._EnabledCoordUnits == 0x1 && tObj &&
	(tObj->Target == GL_TEXTURE_2D || tObj->Target == GL_TEXTURE_RECTANGLE) &&
	tObj->Image[0][tObj->Attrib.BaseLevel] &&
	lgTexEnv( ctx->Texture.FixedFuncUnit[0].EnvMode,
		  tObj->Image[0][tObj->Attrib.BaseLevel], &flags );

   /* Multiplying blends store 1 - luminance as alpha (the texture colour
    * must carry the luminance), alpha tests of 0 / 1 alpha the colour key
    */
   if (ok && lmesa->mul_blend) {
      variant = LG_TEX_INVLUM;
      ok = tObj->Image[0][tObj->Attrib.BaseLevel]->_BaseFormat != GL_ALPHA;
   } else if (ok && ctx->Color.AlphaEnabled && lmesa->alpha_test_colorkey &&
	      lgAlphaKey( ctx ) == 1 &&
	      lgTexAlphaBinary( lmesa, t, lgTexLevels( t, samp ) )) {
      variant = LG_TEX_COLORKEY;
   }
   ok = ok && lgSetupTexture( lmesa, t, samp, variant );

   FALLBACK( ctx, LG_FALLBACK_TEXTURE, !ok );
   if (!ok)
      return 0;

   lmesa->CurrentTexObj = t;
   lmesa->tex_bo = t->bo;
   lmesa->colorkey = variant == LG_TEX_COLORKEY;
   lmesa->tex_persp = ctx->Hint.PerspectiveCorrection != GL_FASTEST;
   flags |= LAGUNA_PRIM_TEXTURE;

   minf = samp->Attrib.MinFilter;
   magf = samp->Attrib.MagFilter;
   lmesa->tex_mag_filter = magf == GL_LINEAR ? LAGUNA_TEX_BILINEAR : 0;
   if (!lgMipmapFilter( minf )) {
      lgBindTexLevel( lmesa, 0, t->control & LAGUNA_TEX_BILINEAR );
      return flags;
   }

   lmesa->tex_lod = GL_TRUE;
   lmesa->tex_lod_bias = CLAMP( ctx->Texture.Unit[0].LodBias +
				samp->Attrib.LodBias,
				-ctx->Const.MaxTextureLodBias,
				ctx->Const.MaxTextureLodBias );
   lmesa->tex_min_lod = samp->Attrib.MinLod;
   lmesa->tex_max_lod = samp->Attrib.MaxLod;
   lmesa->tex_min_filter = (minf == GL_LINEAR_MIPMAP_NEAREST ||
			    minf == GL_LINEAR_MIPMAP_LINEAR) ?
			   LAGUNA_TEX_BILINEAR : 0;
   /* GL 1.2 3.8.8 */
   lmesa->tex_lod_thresh = magf == GL_LINEAR &&
      (minf == GL_NEAREST_MIPMAP_NEAREST ||
       minf == GL_NEAREST_MIPMAP_LINEAR) ? 0.5f : 0.0f;

   /* The base level with magnification until a primitive selects */
   lgBindTexLevel( lmesa, 0, lmesa->tex_mag_filter );
   return flags;
}
