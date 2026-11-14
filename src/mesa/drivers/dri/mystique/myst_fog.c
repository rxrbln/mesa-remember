/*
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
 * THE AUTHORS AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

/**
 * \file myst_fog.c
 * Fog of the Mystique driver.  The engine has no fog unit: the fog factor f
 * of each vertex (GL allows per vertex fog) goes into the Gouraud color.
 * Without a texture color f * C + (1 - f) * Cf is GL's fog of the vertex;
 * under a modulating texture only the factor fits, texel * C * f drops the
 * (1 - f) * Cf term, done only for fog colors within MYST_FOG_SCALE_LSB.
 */

#include <math.h>

#include "main/glheader.h"
#include "main/macros.h"
#include "main/mtypes.h"
#include "math/m_vector.h"
#include "tnl/t_context.h"

#include "myst_context.h"
#include "myst_fog.h"
#include "myst_regs.h"

enum myst_fog_mode {
   MYST_FOG_NONE,
   MYST_FOG_BLEND,		/* f * C + (1 - f) * Cf, exact */
   MYST_FOG_SCALE,		/* f * C under texel * C */
   MYST_FOG_WHITE,		/* f under texel * f, REPLACE turned MODULATE */
};

struct myst_fog_data {
   GLvector4f color[2];		/* front and back */
   GLvector4f spec[2];
   GLfloat *factor;
   enum myst_fog_mode mode;
   GLboolean alpha_one;		/* the texel replaces the alpha */
   GLboolean scale_ok;		/* driconf fog_vertex_scale */
};

static GLboolean run_myst_fog( struct gl_context *ctx,
			       struct tnl_pipeline_stage *stage );

static struct myst_fog_data *
myst_fog_data( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   GLuint i;

   for (i = 0; i < tnl->pipeline.nr_stages; i++)
      if (tnl->pipeline.stages[i].run == run_myst_fog)
	 return tnl->pipeline.stages[i].privatePtr;
   return NULL;
}

/* Fog factors from the fog stage's coordinates, as swrast does per pixel */
static void
myst_fog_factors( const struct gl_context *ctx, const GLvector4f *in,
		  GLuint n, GLfloat *f )
{
   const GLfloat *z = in->start;
   const GLuint stride = in->stride;
   const GLfloat d = ctx->Fog.Density;
   GLfloat s;
   GLuint i;

   switch (ctx->Fog.Mode) {
   case GL_LINEAR:
      s = ctx->Fog.Start == ctx->Fog.End ? 1.0f :
	  1.0f / (ctx->Fog.End - ctx->Fog.Start);
      for (i = 0; i < n; i++, STRIDE_F(z, stride))
	 f[i] = (ctx->Fog.End - *z) * s;
      break;
   case GL_EXP:
      for (i = 0; i < n; i++, STRIDE_F(z, stride))
	 f[i] = expf( -d * *z );
      break;
   default:
      for (i = 0; i < n; i++, STRIDE_F(z, stride))
	 f[i] = expf( -(d * *z) * (d * *z) );
      break;
   }
   for (i = 0; i < n; i++)
      f[i] = CLAMP( f[i], 0.0f, 1.0f );
}

/* Lit colors are clamped before fog, as GL does after lighting */
static GLvector4f *
myst_fog_fold( GLvector4f *out, const GLvector4f *in, const GLfloat *f,
	       GLuint n, enum myst_fog_mode mode, const GLfloat *fc,
	       GLboolean alpha_one, GLboolean clamp )
{
   const GLfloat *c = in->start;
   GLfloat (*o)[4] = out->data;
   GLuint i, k;

   for (i = 0; i < n; i++, STRIDE_F(c, in->stride)) {
      const GLfloat a = in->size == 4 ? c[3] : 1.0f;

      for (k = 0; k < 3; k++) {
	 const GLfloat ck = clamp ? CLAMP( c[k], 0.0f, 1.0f ) : c[k];

	 switch (mode) {
	 case MYST_FOG_BLEND:
	    o[i][k] = f[i] * ck + (1.0f - f[i]) * fc[k];
	    break;
	 case MYST_FOG_SCALE:
	    o[i][k] = f[i] * ck;
	    break;
	 default:
	    o[i][k] = f[i];
	    break;
	 }
      }
      o[i][3] = alpha_one ? 1.0f : a;
   }
   out->start = (GLfloat *) out->data;
   out->stride = 4 * sizeof(GLfloat);
   out->count = n;
   out->size = 4;
   return out;
}

static GLboolean
run_myst_fog( struct gl_context *ctx, struct tnl_pipeline_stage *stage )
{
   struct myst_fog_data *d = stage->privatePtr;
   mystContextPtr mmesa = MYST_CONTEXT(ctx);
   struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
   const GLuint n = VB->Count;
   const GLboolean twoside = ctx->Light.Enabled && ctx->Light.Model.TwoSide;
   const GLfloat *fc = ctx->Fog.Color;
   const GLboolean clamp = ctx->Light._ClampVertexColor;

   if (d->mode == MYST_FOG_NONE || mmesa->Fallback || !ctx->Fog.Enabled)
      return GL_TRUE;

   myst_fog_factors( ctx, VB->AttribPtr[_TNL_ATTRIB_FOG], n, d->factor );

   VB->AttribPtr[_TNL_ATTRIB_COLOR0] =
      myst_fog_fold( &d->color[0], VB->AttribPtr[_TNL_ATTRIB_COLOR0],
		     d->factor, n, d->mode, fc, d->alpha_one, clamp );
   if (twoside && VB->BackfaceColorPtr)
      VB->BackfaceColorPtr =
	 myst_fog_fold( &d->color[1], VB->BackfaceColorPtr, d->factor, n,
			d->mode, fc, d->alpha_one, clamp );

   /* The secondary color reaches the engine untextured only, times f */
   if (mmesa->spec_add) {
      VB->AttribPtr[_TNL_ATTRIB_COLOR1] =
	 myst_fog_fold( &d->spec[0], VB->AttribPtr[_TNL_ATTRIB_COLOR1],
			d->factor, n, MYST_FOG_SCALE, fc, GL_FALSE, clamp );
      if (twoside && VB->BackfaceSecondaryColorPtr)
	 VB->BackfaceSecondaryColorPtr =
	    myst_fog_fold( &d->spec[1], VB->BackfaceSecondaryColorPtr,
			   d->factor, n, MYST_FOG_SCALE, fc, GL_FALSE, clamp );
   }
   return GL_TRUE;
}

static GLboolean
create_myst_fog( struct gl_context *ctx, struct tnl_pipeline_stage *stage )
{
   const GLuint size = TNL_CONTEXT(ctx)->vb.Size;
   struct myst_fog_data *d = calloc( 1, sizeof(*d) );
   int i;

   if (!d)
      return GL_FALSE;
   for (i = 0; i < 2; i++) {
      _mesa_vector4f_alloc( &d->color[i], 0, size, 32 );
      _mesa_vector4f_alloc( &d->spec[i], 0, size, 32 );
   }
   d->factor = malloc( size * sizeof(GLfloat) );
   d->scale_ok = driQueryOptionb( &MYST_CONTEXT(ctx)->optionCache,
				  "fog_vertex_scale" );
   stage->privatePtr = d;
   return d->factor != NULL;
}

static void
destroy_myst_fog( struct tnl_pipeline_stage *stage )
{
   struct myst_fog_data *d = stage->privatePtr;
   int i;

   if (!d)
      return;
   for (i = 0; i < 2; i++) {
      _mesa_vector4f_free( &d->color[i] );
      _mesa_vector4f_free( &d->spec[i] );
   }
   free( d->factor );
   free( d );
   stage->privatePtr = NULL;
}

static const struct tnl_pipeline_stage myst_fog_stage = {
   "mystique vertex fog",
   NULL,
   create_myst_fog,
   destroy_myst_fog,
   NULL,
   run_myst_fog
};

const struct tnl_pipeline_stage *myst_pipeline[] = {
   &_tnl_vertex_transform_stage,
   &_tnl_normal_transform_stage,
   &_tnl_lighting_stage,
   &_tnl_texgen_stage,
   &_tnl_texture_transform_stage,
   &_tnl_point_attenuation_stage,
   &_tnl_vertex_program_stage,
   &_tnl_fog_coordinate_stage,
   &myst_fog_stage,
   &_tnl_render_stage,
   NULL
};

/* The fog color is lost under the texel: only up to the LSB bound */
static GLboolean
myst_fog_color_small( const struct gl_context *ctx )
{
   const struct gl_config *vis = &ctx->DrawBuffer->Visual;
   const int bits[3] = { vis->redBits, vis->greenBits, vis->blueBits };
   int k;

   for (k = 0; k < 3; k++)
      if (ctx->Fog.Color[k] * ((1 << bits[k]) - 1) > MYST_FOG_SCALE_LSB)
	 return GL_FALSE;
   return GL_TRUE;
}

static GLboolean
myst_base_has_alpha( GLenum base )
{
   return base == GL_ALPHA || base == GL_LUMINANCE_ALPHA ||
	  base == GL_INTENSITY || base == GL_RGBA;
}

/**
 * Choose the fog of the hardware path, called after the texture state.
 * Returns GL_FALSE if swrast has to fog per fragment.
 */
GLboolean
mystUpdateFog( struct gl_context *ctx )
{
   mystContextPtr mmesa = MYST_CONTEXT(ctx);
   struct myst_fog_data *d = myst_fog_data( ctx );
   const struct gl_texture_object *tObj = ctx->Texture.Unit[0]._Current;
   GLenum env = ctx->Texture.FixedFuncUnit[0].EnvMode;
   GLenum base = GL_RGBA;

   d->mode = MYST_FOG_NONE;
   d->alpha_one = GL_FALSE;
   if (!ctx->Fog.Enabled)
      return GL_TRUE;
   /* GL interpolates the factor across flat shaded primitives too */
   if (ctx->Light.ShadeModel == GL_FLAT || ctx->FragmentProgram._Current)
      return GL_FALSE;
   /* swrast takes |coordinate|: no coordinate means no fog for these */
   if (ctx->Fog.Mode == GL_LINEAR &&
       (ctx->Fog.Start < 0.0f || ctx->Fog.Start == ctx->Fog.End))
      return GL_FALSE;
   if (!mmesa->tex_enabled) {
      d->mode = MYST_FOG_BLEND;
      return GL_TRUE;
   }

   if (tObj && tObj->Image[0][tObj->Attrib.BaseLevel])
      base = tObj->Image[0][tObj->Attrib.BaseLevel]->_BaseFormat;
   /* The keyed copy of an alpha texture is white, the color the vertex's */
   if (mmesa->tex_key && base == GL_ALPHA) {
      d->mode = MYST_FOG_BLEND;
      return GL_TRUE;
   }
   if (!d->scale_ok || !myst_fog_color_small( ctx ))
      return GL_FALSE;

   /* Blending modes whose key or patterns ignore the vertex color stay
    * exact in swrast
    */
   if (mmesa->alpha_mode == MYST_ALPHA_MOD2X ||
       mmesa->alpha_mode == MYST_ALPHA_LIGHTMAP)
      return GL_FALSE;

   if (mmesa->texctl & MYST_TC_TMODULATE) {
      d->mode = MYST_FOG_SCALE;
      return GL_TRUE;
   }
   /* REPLACE and DECAL of a texel without alpha: the texel times white f */
   d->mode = MYST_FOG_WHITE;
   d->alpha_one = env == GL_REPLACE && myst_base_has_alpha( base );
   mmesa->texctl |= MYST_TC_TMODULATE;
   return GL_TRUE;
}

/* Fog coordinate of no fog for swrast primitives of the hardware path,
 * whose colors carry the fog already
 */
void
mystFogClearCoord( const struct gl_context *ctx, SWvertex *v, int n )
{
   const GLfloat z = ctx->Fog.Mode == GL_LINEAR ? ctx->Fog.Start : 0.0f;
   int i;

   for (i = 0; i < n; i++)
      v[i].attrib[VARYING_SLOT_FOGC][0] = z;
}
