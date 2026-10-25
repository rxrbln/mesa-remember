/*
 * Author: Max Lingua <sunmax@libero.it>
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * Texture unit state of the DRI2 port.
 */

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
   s3vTextureObjectPtr t;
   GLuint blend, prim;
   GLboolean ok;

   vmesa->CurrentTexObj = NULL;
   vmesa->tex_bo = NULL;
   vmesa->tri_prim = S3VIRGE_TRI_GOURAUD;

   if (!ctx->Texture._EnabledCoordUnits) {
      FALLBACK( ctx, S3V_FALLBACK_TEXTURE, GL_FALSE );
      return S3VIRGE_CMD_FILTER_NEAREST;
   }

   t = s3v_tex_obj( tObj );
   ok = ctx->Texture._EnabledCoordUnits == 0x1 && tObj &&
	(tObj->Target == GL_TEXTURE_2D || tObj->Target == GL_TEXTURE_RECTANGLE) &&
	s3vTexEnv( ctx->Texture.FixedFuncUnit[0].EnvMode, &blend, &prim ) &&
	s3vSetupTexture( vmesa, t, _mesa_get_samplerobj( ctx, 0 ) );

   FALLBACK( ctx, S3V_FALLBACK_TEXTURE, !ok );
   if (!ok)
      return S3VIRGE_CMD_FILTER_NEAREST;

   vmesa->CurrentTexObj = t;
   vmesa->tex_bo = t->bo;
   vmesa->tex_offset = t->levels[0].offset;
   vmesa->tex_pitch = t->levels[0].pitch;
   vmesa->tex_level = t->levels[0].level;
   /* Rectangle textures are addressed in texels already */
   if (tObj->Target == GL_TEXTURE_RECTANGLE) {
      vmesa->tex_scale_s = 1.0f;
      vmesa->tex_scale_t = 1.0f;
   } else {
      vmesa->tex_scale_s = t->levels[0].width;
      vmesa->tex_scale_t = t->levels[0].height;
   }
   vmesa->tri_prim = prim;
   return t->cmd | blend;
}
