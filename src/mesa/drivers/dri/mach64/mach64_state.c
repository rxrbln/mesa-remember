/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * GARETH HUGHES BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *	Leif Delgass <ldelgass@retinalburn.net>
 *	José Fonseca <j_r_fonseca@yahoo.co.uk>
 */

#include "mach64_context.h"
#include "mach64_state.h"
#include "mach64_ioctl.h"
#include "mach64_tris.h"
#include "mach64_vb.h"
#include "mach64_tex.h"

#include "main/enums.h"
#include "main/colormac.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/state.h"
#include "main/viewport.h"
#include "swrast/swrast.h"
#include "vbo/vbo.h"
#include "tnl/tnl.h"
#include "swrast_setup/swrast_setup.h"


/* =============================================================
 * Alpha blending
 */

static void mach64UpdateAlphaMode( struct gl_context *ctx )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);
   GLuint a = mmesa->setup.alpha_tst_cntl;
   GLuint s = mmesa->setup.scale_3d_cntl;
   GLuint m = mmesa->setup.dp_write_mask;

   if ( ctx->Color.AlphaEnabled ) {
      GLubyte ref;

      CLAMPED_FLOAT_TO_UBYTE(ref, ctx->Color.AlphaRef);

      a &= ~(MACH64_ALPHA_TEST_MASK | MACH64_REF_ALPHA_MASK);

      switch ( ctx->Color.AlphaFunc ) {
      case GL_NEVER:
	 a |= MACH64_ALPHA_TEST_NEVER;
	 break;
      case GL_LESS:
	 a |= MACH64_ALPHA_TEST_LESS;
         break;
      case GL_LEQUAL:
	 a |= MACH64_ALPHA_TEST_LEQUAL;
	 break;
      case GL_EQUAL:
	 a |= MACH64_ALPHA_TEST_EQUAL;
	 break;
      case GL_GEQUAL:
	 a |= MACH64_ALPHA_TEST_GEQUAL;
	 break;
      case GL_GREATER:
	 a |= MACH64_ALPHA_TEST_GREATER;
	 break;
      case GL_NOTEQUAL:
	 a |= MACH64_ALPHA_TEST_NOTEQUAL;
	 break;
      case GL_ALWAYS:
	 a |= MACH64_ALPHA_TEST_ALWAYS;
	 break;
      }

      a |= (ref << MACH64_REF_ALPHA_SHIFT);
      a |=  MACH64_ALPHA_TEST_EN;
   } else {
      a &= ~MACH64_ALPHA_TEST_EN;
   }

   FALLBACK( mmesa, MACH64_FALLBACK_BLEND_FUNC, GL_FALSE );

   if ( ctx->Color.BlendEnabled ) {
      s &= ~(MACH64_ALPHA_BLEND_SRC_MASK |
	     MACH64_ALPHA_BLEND_DST_MASK |
	     MACH64_ALPHA_BLEND_SAT);

      switch ( ctx->Color.Blend[0].SrcRGB ) {
      case GL_ZERO:
	 s |= MACH64_ALPHA_BLEND_SRC_ZERO;
	 break;
      case GL_ONE:
	 s |= MACH64_ALPHA_BLEND_SRC_ONE;
	 break;
      case GL_DST_COLOR:
	 s |= MACH64_ALPHA_BLEND_SRC_DSTCOLOR;
	 break;
      case GL_ONE_MINUS_DST_COLOR:
	 s |= MACH64_ALPHA_BLEND_SRC_INVDSTCOLOR;
	 break;
      case GL_SRC_ALPHA:
	 s |= MACH64_ALPHA_BLEND_SRC_SRCALPHA;
	 break;
      case GL_ONE_MINUS_SRC_ALPHA:
	 s |= MACH64_ALPHA_BLEND_SRC_INVSRCALPHA;
	 break;
      case GL_DST_ALPHA:
	 s |= MACH64_ALPHA_BLEND_SRC_DSTALPHA;
	 break;
      case GL_ONE_MINUS_DST_ALPHA:
	 s |= MACH64_ALPHA_BLEND_SRC_INVDSTALPHA;
	 break;
      case GL_SRC_ALPHA_SATURATE:
	 s |= (MACH64_ALPHA_BLEND_SRC_SRCALPHA |
	       MACH64_ALPHA_BLEND_SAT);
	 break;
      default:
         FALLBACK( mmesa, MACH64_FALLBACK_BLEND_FUNC, GL_TRUE );
      }

      switch ( ctx->Color.Blend[0].DstRGB ) {
      case GL_ZERO:
	 s |= MACH64_ALPHA_BLEND_DST_ZERO;
	 break;
      case GL_ONE:
	 s |= MACH64_ALPHA_BLEND_DST_ONE;
	 break;
      case GL_SRC_COLOR:
	 s |= MACH64_ALPHA_BLEND_DST_SRCCOLOR;
	 break;
      case GL_ONE_MINUS_SRC_COLOR:
	 s |= MACH64_ALPHA_BLEND_DST_INVSRCCOLOR;
	 break;
      case GL_SRC_ALPHA:
	 s |= MACH64_ALPHA_BLEND_DST_SRCALPHA;
	 break;
      case GL_ONE_MINUS_SRC_ALPHA:
	 s |= MACH64_ALPHA_BLEND_DST_INVSRCALPHA;
	 break;
      case GL_DST_ALPHA:
	 s |= MACH64_ALPHA_BLEND_DST_DSTALPHA;
	 break;
      case GL_ONE_MINUS_DST_ALPHA:
	 s |= MACH64_ALPHA_BLEND_DST_INVDSTALPHA;
	 break;
      default:
         FALLBACK( mmesa, MACH64_FALLBACK_BLEND_FUNC, GL_TRUE );
      }

      m = 0xffffffff; /* Can't color mask and blend at the same time */
      s &= ~MACH64_ALPHA_FOG_EN_FOG; /* Can't fog and blend at the same time */
      s |=  MACH64_ALPHA_FOG_EN_ALPHA;
   } else {
      s &= ~MACH64_ALPHA_FOG_EN_ALPHA;
   }

   if ( mmesa->setup.alpha_tst_cntl != a ) {
      mmesa->setup.alpha_tst_cntl = a;
      mmesa->dirty |= MACH64_UPLOAD_CONTEXT;
   }
   if ( mmesa->setup.scale_3d_cntl != s ) {
      mmesa->setup.scale_3d_cntl = s;
      mmesa->dirty |= MACH64_UPLOAD_CONTEXT;
   }
   if ( mmesa->setup.dp_write_mask != m ) {
      mmesa->setup.dp_write_mask = m;
      mmesa->dirty |= MACH64_UPLOAD_CONTEXT;
   }
}

static void mach64DDAlphaFunc( struct gl_context *ctx, GLenum func, GLfloat ref )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );
   mmesa->new_state |= MACH64_NEW_ALPHA;
}

static void mach64DDBlendEquationSeparate( struct gl_context *ctx, 
					   GLenum modeRGB, GLenum modeA )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);

   assert( modeRGB == modeA );
   FLUSH_BATCH( mmesa );

   /* BlendEquation affects ColorLogicOpEnabled
    */
   FALLBACK( MACH64_CONTEXT(ctx), MACH64_FALLBACK_LOGICOP,
	     (ctx->Color.ColorLogicOpEnabled &&
	      ctx->Color.LogicOp != GL_COPY));

   /* Can only do blend addition, not min, max, subtract, etc. */
   FALLBACK( MACH64_CONTEXT(ctx), MACH64_FALLBACK_BLEND_EQ,
	     modeRGB != GL_FUNC_ADD);

   mmesa->new_state |= MACH64_NEW_ALPHA;
}

static void mach64DDBlendFuncSeparate( struct gl_context *ctx,
				       GLenum sfactorRGB, GLenum dfactorRGB,
				       GLenum sfactorA, GLenum dfactorA )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );
   mmesa->new_state |= MACH64_NEW_ALPHA;
}


/* =============================================================
 * Depth testing
 */

static void mach64UpdateZMode( struct gl_context *ctx )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);
   GLuint z = mmesa->setup.z_cntl;

   if ( MACH64_DEBUG & DEBUG_VERBOSE_MSG ) {
      fprintf( stderr, "%s:\n", __func__ );
   }

   if ( ctx->Depth.Test ) {
      z &= ~MACH64_Z_TEST_MASK;

      switch ( ctx->Depth.Func ) {
      case GL_NEVER:
	 z |= MACH64_Z_TEST_NEVER;
	 break;
      case GL_ALWAYS:
	 z |= MACH64_Z_TEST_ALWAYS;
	 break;
      case GL_LESS:
	 z |= MACH64_Z_TEST_LESS;
	 break;
      case GL_LEQUAL:
	 z |= MACH64_Z_TEST_LEQUAL;
	 break;
      case GL_EQUAL:
	 z |= MACH64_Z_TEST_EQUAL;
	 break;
      case GL_GEQUAL:
	 z |= MACH64_Z_TEST_GEQUAL;
	 break;
      case GL_GREATER:
	 z |= MACH64_Z_TEST_GREATER;
	 break;
      case GL_NOTEQUAL:
	 z |= MACH64_Z_TEST_NOTEQUAL;
	 break;
      }

      z |=  MACH64_Z_EN;
   } else {
      z &= ~MACH64_Z_EN;
   }

   if ( ctx->Depth.Mask ) {
      z |=  MACH64_Z_MASK_EN;
   } else {
      z &= ~MACH64_Z_MASK_EN;
   }

   if ( mmesa->setup.z_cntl != z ) {
      mmesa->setup.z_cntl = z;
      mmesa->dirty |= MACH64_UPLOAD_CONTEXT;
   }
}

static void mach64DDDepthFunc( struct gl_context *ctx, GLenum func )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );
   mmesa->new_state |= MACH64_NEW_DEPTH;
}

static void mach64DDDepthMask( struct gl_context *ctx, GLboolean flag )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );
   mmesa->new_state |= MACH64_NEW_DEPTH;
}

/* =============================================================
 * Fog
 */

static void mach64UpdateFogAttrib( struct gl_context *ctx )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);

   CARD32 s = mmesa->setup.scale_3d_cntl;
   GLubyte c[4];
   CARD32 col;

   /* Can't fog if blending is on */
   if ( ctx->Color.BlendEnabled )
      return;

   if ( ctx->Fog.Enabled ) {
      s |= MACH64_ALPHA_FOG_EN_FOG;
      s &= ~(MACH64_ALPHA_BLEND_SRC_MASK |
	     MACH64_ALPHA_BLEND_DST_MASK |
	     MACH64_ALPHA_BLEND_SAT);
      /* From Utah-glx: "fog color is now dest and fog factor is alpha, so
       * use GL_SRC_ALPHA GL_ONE_MINUS_SRC_ALPHA"
       */
      s |= (MACH64_ALPHA_BLEND_SRC_SRCALPHA | 
	    MACH64_ALPHA_BLEND_DST_INVSRCALPHA);
      /* From Utah-glx: "can't use texture alpha when fogging" */
      s &= ~MACH64_TEX_MAP_AEN;
   } else {
      s &= ~(MACH64_ALPHA_BLEND_SRC_MASK |
	     MACH64_ALPHA_BLEND_DST_MASK |
	     MACH64_ALPHA_BLEND_SAT);
      s |= (MACH64_ALPHA_BLEND_SRC_ONE | 
	    MACH64_ALPHA_BLEND_DST_ZERO);
      s &= ~MACH64_ALPHA_FOG_EN_FOG;
   }

   c[0] = FLOAT_TO_UBYTE( ctx->Fog.Color[0] );
   c[1] = FLOAT_TO_UBYTE( ctx->Fog.Color[1] );
   c[2] = FLOAT_TO_UBYTE( ctx->Fog.Color[2] );
   c[3] = FLOAT_TO_UBYTE( ctx->Fog.Color[3] );

   col = mach64PackColor( 4, c[0], c[1], c[2], c[3] );

   if ( mmesa->setup.dp_fog_clr != col ) {
      mmesa->setup.dp_fog_clr = col;
      mmesa->dirty |= MACH64_UPLOAD_CONTEXT;
   }
   if ( mmesa->setup.scale_3d_cntl != s ) {
      mmesa->setup.scale_3d_cntl = s;
      mmesa->dirty |= MACH64_UPLOAD_CONTEXT;
   }

}

static void mach64DDFogfv( struct gl_context *ctx, GLenum pname, const GLfloat *param )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );
   mmesa->new_state |= MACH64_NEW_FOG;
}


/* =============================================================
 * Clipping
 */

/* The scissor in drawable coordinates, the window system buffers are
 * stored top to bottom
 */
static void mach64UpdateClipping( struct gl_context *ctx )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);
   const struct gl_framebuffer *fb = ctx->DrawBuffer;
   int x1 = fb->_Xmin;
   int x2 = fb->_Xmax;
   int y1 = fb->Height - fb->_Ymax;
   int y2 = fb->Height - fb->_Ymin;

   mmesa->clip.x1 = MAX2(x1, 0);
   mmesa->clip.y1 = MAX2(y1, 0);
   mmesa->clip.x2 = MAX2(x2, 0);
   mmesa->clip.y2 = MAX2(y2, 0);

   mmesa->dirty |= MACH64_UPLOAD_CLIPRECTS;
}


static void mach64DDScissor( struct gl_context *ctx )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );
   mmesa->new_state |= MACH64_NEW_CLIP;
}


/* =============================================================
 * Culling
 */

static void mach64UpdateCull( struct gl_context *ctx )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);
   GLboolean ccw = ctx->Polygon.FrontFace == GL_CCW;
   GLenum mode = ctx->Polygon.CullFlag ? ctx->Polygon.CullFaceMode : GL_NONE;

   /* CCW front faces have a negative window area */
   mmesa->cull_neg_area = mode == GL_FRONT_AND_BACK ||
			  (mode == GL_FRONT && ccw) || (mode == GL_BACK && !ccw);
   mmesa->cull_pos_area = mode == GL_FRONT_AND_BACK ||
			  (mode == GL_FRONT && !ccw) || (mode == GL_BACK && ccw);
}

static void mach64DDCullFace( struct gl_context *ctx, GLenum mode )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );
   mmesa->new_state |= MACH64_NEW_CULL;
}

static void mach64DDFrontFace( struct gl_context *ctx, GLenum mode )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );
   mmesa->new_state |= MACH64_NEW_CULL;
}


/* =============================================================
 * Masks
 */

static void mach64UpdateMasks( struct gl_context *ctx )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);
   GLuint mask = 0xffffffff;

   /* mach64 can't color mask with alpha blending enabled */
   if ( !ctx->Color.BlendEnabled ) {
      mask = mach64PackColor( mmesa->cpp,
			      GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 0) * 0xff,
			      GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 1) * 0xff,
			      GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 2) * 0xff,
			      GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 3) * 0xff );
   }

   if ( mmesa->setup.dp_write_mask != mask ) {
      mmesa->setup.dp_write_mask = mask;
      mmesa->dirty |= MACH64_UPLOAD_CONTEXT;
   }
}

static void mach64DDColorMask( struct gl_context *ctx,
			       GLboolean r, GLboolean g,
			       GLboolean b, GLboolean a )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );
   mmesa->new_state |= MACH64_NEW_MASKS;
}


/* =============================================================
 * Rendering attributes
 *
 * We really don't want to recalculate all this every time we bind a
 * texture.  These things shouldn't change all that often, so it makes
 * sense to break them out of the core texture state update routines.
 */

static void mach64UpdateSpecularLighting( struct gl_context *ctx )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);
   GLuint a = mmesa->setup.alpha_tst_cntl;

   if ( MACH64_DEBUG & DEBUG_VERBOSE_MSG ) {
      fprintf( stderr, "%s:\n", __func__ );
   }

   if ( _mesa_need_secondary_color( ctx ) ) {
      a |=  MACH64_SPECULAR_LIGHT_EN;
   } else {
      a &= ~MACH64_SPECULAR_LIGHT_EN;
   }

   if ( mmesa->setup.alpha_tst_cntl != a ) {
      mmesa->setup.alpha_tst_cntl = a;
      mmesa->dirty |= MACH64_UPLOAD_CONTEXT;
      mmesa->new_state |= MACH64_NEW_CONTEXT;
   }
}

static void mach64DDLightModelfv( struct gl_context *ctx, GLenum pname,
				  const GLfloat *param )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);

   if ( pname == GL_LIGHT_MODEL_COLOR_CONTROL ) {
      FLUSH_BATCH( mmesa );
      mach64UpdateSpecularLighting(ctx);
   }
}

static void mach64DDShadeModel( struct gl_context *ctx, GLenum mode )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);
   GLuint s = mmesa->setup.setup_cntl;

   s &= ~MACH64_FLAT_SHADE_MASK;

   switch ( mode ) {
   case GL_FLAT:
      s |= MACH64_FLAT_SHADE_VERTEX_3;
      break;
   case GL_SMOOTH:
      s |= MACH64_FLAT_SHADE_OFF;
      break;
   default:
      return;
   }

   if ( mmesa->setup.setup_cntl != s ) {
      FLUSH_BATCH( mmesa );
      mmesa->setup.setup_cntl = s;

      mmesa->dirty |= MACH64_UPLOAD_CONTEXT;
   }
}


/* =============================================================
 * Viewport
 */


void mach64CalcViewport( struct gl_context *ctx )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);
   GLfloat *m = mmesa->hw_viewport;
   float scale[3], translate[3];

   _mesa_get_viewport_xform(ctx, 0, scale, translate);

   /* The 16-bit depth buffer, see also mach64_translate_vertex */
   m[MAT_SX] =   scale[0];
   m[MAT_TX] =   translate[0] + SUBPIXEL_X;
   m[MAT_SY] = - scale[1];
   m[MAT_TY] = - translate[1] + ctx->DrawBuffer->Height + SUBPIXEL_Y;
   m[MAT_SZ] =   scale[2] * 65535.0F * mmesa->depth_scale;
   m[MAT_TZ] =   translate[2] * 65535.0F * mmesa->depth_scale;

   mmesa->SetupNewInputs = ~0;
}

static void mach64Viewport( struct gl_context *ctx )
{
   mach64CalcViewport( ctx );
}

static void mach64DepthRange( struct gl_context *ctx )
{
   mach64CalcViewport( ctx );
}


/* =============================================================
 * Miscellaneous
 */

static void mach64DDLogicOpCode( struct gl_context *ctx,
				 enum gl_logicop_mode opcode )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);

   if ( ctx->Color.ColorLogicOpEnabled ) {
      FLUSH_BATCH( mmesa );

      FALLBACK( mmesa, MACH64_FALLBACK_LOGICOP, opcode != COLOR_LOGICOP_COPY );
   }
}

/* Select the render target, falling back to software for buffers the
 * hardware can not render to.
 */
void mach64UpdateDrawBuffer( struct gl_context *ctx )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct mach64_renderbuffer *rb = NULL;
   struct mach64_renderbuffer *drb = NULL;
   GLboolean fallback = GL_FALSE;

   FLUSH_BATCH( mmesa );

   if (!_mesa_is_winsys_fbo(fb) || fb->_NumColorDrawBuffers != 1) {
      /* GL_NONE or GL_FRONT_AND_BACK or user framebuffer objects */
      fallback = GL_TRUE;
   } else {
      switch ( fb->_ColorDrawBufferIndexes[0] ) {
      case BUFFER_FRONT_LEFT:
      case BUFFER_BACK_LEFT:
	 rb = mach64_renderbuffer(fb->_ColorDrawBuffers[0]);
	 break;
      default:
	 fallback = GL_TRUE;
	 break;
      }
   }

   /* Render target limits of the kernel, see drm_mach64_pkt_context */
   if (rb && (!rb->bo || (rb->cpp != 2 && rb->cpp != 4) ||
	      (rb->pitch / rb->cpp) % 8 || rb->pitch / rb->cpp > 4088 ||
	      rb->base.Base.Width > rb->pitch / rb->cpp ||
	      rb->base.Base.Height > 16384))
      fallback = GL_TRUE;

   if (rb && !fallback && fb->Visual.depthBits) {
      drb = ((struct mach64_framebuffer *) fb)->depth_rb;
      if (!drb || !drb->bo ||
	  rb->base.Base.Width > drb->pitch / drb->cpp)
	 fallback = GL_TRUE;
   }

   if (fallback) {
      rb = NULL;
      drb = NULL;
   }

   if (rb != mmesa->draw_rb || drb != mmesa->depth_rb)
      mmesa->dirty |= MACH64_UPLOAD_ALL;

   mmesa->draw_rb = rb;
   mmesa->depth_rb = drb;

   mach64UpdateClipping( ctx );
   mach64CalcViewport( ctx );

   FALLBACK( mmesa, MACH64_FALLBACK_DRAW_BUFFER, fallback );
}

/* The front buffer is fetched from the window system on first use */
static void mach64DDDrawBuffer( struct gl_context *ctx )
{
   __DRIcontext *driContext = MACH64_CONTEXT(ctx)->driContext;

   if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer) &&
       driContext->driDrawablePriv)
      mach64_update_renderbuffers( driContext, driContext->driDrawablePriv );

   mach64UpdateDrawBuffer( ctx );
}

static void mach64DDReadBuffer( struct gl_context *ctx, GLenum mode )
{
   __DRIcontext *driContext = MACH64_CONTEXT(ctx)->driContext;

   if (_mesa_is_front_buffer_reading(ctx->ReadBuffer) &&
       driContext->driReadablePriv)
      mach64_update_renderbuffers( driContext, driContext->driReadablePriv );
}

/* =============================================================
 * State enable/disable
 */

static void mach64DDEnable( struct gl_context *ctx, GLenum cap, GLboolean state )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);

   if ( MACH64_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "%s( %s = %s )\n",
	       __func__, _mesa_enum_to_string( cap ),
	       state ? "GL_TRUE" : "GL_FALSE" );
   }

   switch ( cap ) {
   case GL_ALPHA_TEST:
      FLUSH_BATCH( mmesa );
      mmesa->new_state |= MACH64_NEW_ALPHA;
      break;

   case GL_BLEND:
      FLUSH_BATCH( mmesa );
      mmesa->new_state |= MACH64_NEW_ALPHA | MACH64_NEW_MASKS;

      /* enable(GL_BLEND) affects ColorLogicOpEnabled.
       */
      FALLBACK( mmesa, MACH64_FALLBACK_LOGICOP,
		(ctx->Color.ColorLogicOpEnabled &&
		 ctx->Color.LogicOp != GL_COPY));
      break;

   case GL_CULL_FACE:
      FLUSH_BATCH( mmesa );
      mmesa->new_state |= MACH64_NEW_CULL;
      break;

   case GL_DEPTH_TEST:
      FLUSH_BATCH( mmesa );
      mmesa->new_state |= MACH64_NEW_DEPTH;
      break;

   case GL_DITHER:
      do {
	 GLuint s = mmesa->setup.scale_3d_cntl;
	 FLUSH_BATCH( mmesa );

	 if ( ctx->Color.DitherFlag ) {
	    /* Dithering causes problems w/ 24bpp depth */
	    if ( mmesa->cpp == 4 )
	       s |=  MACH64_ROUND_EN;
	    else
	       s |=  MACH64_DITHER_EN;
	 } else {
	    s &= ~MACH64_DITHER_EN;
	    s &= ~MACH64_ROUND_EN;
	 }

	 if ( mmesa->setup.scale_3d_cntl != s ) {
	    mmesa->setup.scale_3d_cntl = s;
	    mmesa->dirty |= MACH64_UPLOAD_CONTEXT;
	 }
      } while (0);
      break;

   case GL_FOG:
      FLUSH_BATCH( mmesa );
      mmesa->new_state |= MACH64_NEW_FOG;
      break;

   case GL_INDEX_LOGIC_OP:
   case GL_COLOR_LOGIC_OP:
      FLUSH_BATCH( mmesa );
      FALLBACK( mmesa, MACH64_FALLBACK_LOGICOP,
		state && ctx->Color.LogicOp != GL_COPY );
      break;

   case GL_LIGHTING:
   case GL_COLOR_SUM_EXT:
      FLUSH_BATCH( mmesa );
      mach64UpdateSpecularLighting(ctx);
      break;

   case GL_SCISSOR_TEST:
      FLUSH_BATCH( mmesa );
      mmesa->new_state |= MACH64_NEW_CLIP;
      break;

   case GL_STENCIL_TEST:
      FLUSH_BATCH( mmesa );
      FALLBACK( mmesa, MACH64_FALLBACK_STENCIL, state );
      break;

   case GL_TEXTURE_1D:
   case GL_TEXTURE_2D:
   case GL_TEXTURE_3D:
      FLUSH_BATCH( mmesa );
      mmesa->new_state |= MACH64_NEW_TEXTURE;
      break;

   default:
      return;
   }
}

/* =============================================================
 * Render mode
 */

static void mach64DDRenderMode( struct gl_context *ctx, GLenum mode )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);
   FALLBACK( mmesa, MACH64_FALLBACK_RENDER_MODE, (mode != GL_RENDER) );
}

/* =============================================================
 * State initialization, management
 */

static void mach64DDPrintDirty( const char *msg, GLuint state )
{
   fprintf( stderr,
	    "%s: (0x%x) %s%s%s\n",
	    msg,
	    state,
	    (state & MACH64_UPLOAD_CONTEXT)	? "context, " : "",
	    (state & MACH64_UPLOAD_TEXTURE)	? "texture, " : "",
	    (state & MACH64_UPLOAD_CLIPRECTS)	? "cliprects, " : "" );
}

static GLuint
mach64RenderFormat( GLuint cpp )
{
   return cpp == 2 ? MACH64_DATATYPE_RGB565 : MACH64_DATATYPE_ARGB8888;
}

/*
 * Emit the dirty state ahead of ndw dwords of vertex data.  A context
 * packet resets the texture and clip state in the kernel, so they are
 * emitted with it.
 */
GLboolean mach64EmitHwState( mach64ContextPtr mmesa, unsigned ndw )
{
   struct mach64_renderbuffer *rb = mmesa->draw_rb;
   struct mach64_renderbuffer *drb = mmesa->depth_rb;
   mach64TexObjPtr t[2] = { mmesa->CurrentTexObj[0],
			    mmesa->multitex ? mmesa->CurrentTexObj[1] : NULL };
   struct mach64_bo *bos[4];
   bool tex[4];
   unsigned nr_bos = 0, extra, i;

   tex[nr_bos] = false;
   bos[nr_bos++] = rb->bo;
   if (drb) {
      tex[nr_bos] = false;
      bos[nr_bos++] = drb->bo;
   }
   for (i = 0; i < 2; i++) {
      if (t[i] && t[i]->bo) {
	 tex[nr_bos] = true;
	 bos[nr_bos++] = t[i]->bo;
      }
   }

   extra = (1 + sizeof(struct drm_mach64_pkt_context) / 4) +
	   (1 + sizeof(struct drm_mach64_pkt_texture_mip) / 4) +
	   (1 + sizeof(struct drm_mach64_pkt_clip) / 4);

   if (!mach64ReserveBatch( mmesa, bos, tex, nr_bos, extra + ndw )) {
      fprintf(stderr, "mach64: render target and textures exceed video memory\n");
      return GL_FALSE;
   }

   if (mmesa->dirty & MACH64_UPLOAD_CONTEXT)
      mmesa->dirty |= MACH64_UPLOAD_TEXTURE | MACH64_UPLOAD_CLIPRECTS;

   if ( MACH64_DEBUG & DEBUG_VERBOSE_MSG ) {
      mach64DDPrintDirty( __func__, mmesa->dirty );
   }

   if (mmesa->dirty & MACH64_UPLOAD_CONTEXT) {
      struct drm_mach64_pkt_context *c;

      c = (struct drm_mach64_pkt_context *)
	 mach64_cmdbuf_packet( &mmesa->cmdbuf, MACH64_PKT_CONTEXT,
			       sizeof(*c) / 4 );
      if (!c)
	 return GL_FALSE;

      c->color_bo = mach64_cmdbuf_add_bo( &mmesa->cmdbuf, rb->bo,
					  MACH64_SUBMIT_BO_WRITE, false );
      c->color_offset = 0;
      c->color_pitch = rb->pitch / rb->cpp;
      c->color_format = mach64RenderFormat( rb->cpp );
      if (drb) {
	 c->depth_bo = mach64_cmdbuf_add_bo( &mmesa->cmdbuf, drb->bo,
					     MACH64_SUBMIT_BO_READ |
					     MACH64_SUBMIT_BO_WRITE, false );
	 c->depth_pitch = drb->pitch / drb->cpp;
      } else {
	 c->depth_bo = MACH64_NO_BO;
	 c->depth_pitch = 0;
      }
      c->depth_offset = 0;
      c->width = rb->base.Base.Width;
      c->height = rb->base.Base.Height;
      c->z_cntl = drb ? mmesa->setup.z_cntl : 0;
      c->alpha_tst_cntl = mmesa->setup.alpha_tst_cntl;
      c->scale_3d_cntl = mmesa->setup.scale_3d_cntl;
      c->setup_cntl = mmesa->setup.setup_cntl;
      c->dp_mix = mmesa->setup.dp_mix;
      c->dp_write_mask = mmesa->setup.dp_write_mask;
      c->dp_fog_clr = mmesa->setup.dp_fog_clr;
   }

   if ((mmesa->dirty & MACH64_UPLOAD_TEXTURE) && t[0] && t[0]->bo) {
      struct drm_mach64_pkt_texture *p;

      if (t[0]->levels > 1) {
	 struct drm_mach64_pkt_texture_mip *mip;

	 mip = (struct drm_mach64_pkt_texture_mip *)
	    mach64_cmdbuf_packet( &mmesa->cmdbuf, MACH64_PKT_TEXTURE_MIP,
				  sizeof(*mip) / 4 );
	 if (!mip)
	    return GL_FALSE;
	 mip->levels = t[0]->levels;
	 for (i = 0; i < MACH64_TEX_MAX_LEVELS; i++)
	    mip->level_offset[i] = i < t[0]->levels ? t[0]->levelOffset[i] : 0;
	 p = &mip->tex;
      } else {
	 p = (struct drm_mach64_pkt_texture *)
	    mach64_cmdbuf_packet( &mmesa->cmdbuf, MACH64_PKT_TEXTURE,
				  sizeof(*p) / 4 );
	 if (!p)
	    return GL_FALSE;
      }

      p->tex_cntl = mmesa->setup.tex_cntl;
      p->pad = 0;
      for (i = 0; i < 2; i++) {
	 if (!t[i] || !t[i]->bo) {
	    p->unit[i].bo = MACH64_NO_BO;
	    p->unit[i].offset = 0;
	    p->unit[i].format = 0;
	    p->unit[i].log2_width = 0;
	    p->unit[i].log2_height = 0;
	    continue;
	 }
	 p->unit[i].bo = mach64_cmdbuf_add_bo( &mmesa->cmdbuf, t[i]->bo,
					       MACH64_SUBMIT_BO_READ, true );
	 p->unit[i].offset = 0;
	 p->unit[i].format = t[i]->textureFormat;
	 p->unit[i].log2_width = t[i]->widthLog2;
	 p->unit[i].log2_height = t[i]->heightLog2;
      }
   }

   if (mmesa->dirty & MACH64_UPLOAD_CLIPRECTS) {
      const GLuint x1 = MIN2(mmesa->clip.x1, rb->base.Base.Width);
      const GLuint y1 = MIN2(mmesa->clip.y1, rb->base.Base.Height);
      const GLuint x2 = MIN2(mmesa->clip.x2, rb->base.Base.Width);
      const GLuint y2 = MIN2(mmesa->clip.y2, rb->base.Base.Height);
      struct drm_mach64_pkt_clip *clip;

      /* An empty scissor draws nothing, the vertices are dropped */
      if (x1 >= x2 || y1 >= y2) {
	 mmesa->dirty = MACH64_UPLOAD_CLIPRECTS;
	 return GL_FALSE;
      }

      clip = (struct drm_mach64_pkt_clip *)
	 mach64_cmdbuf_packet( &mmesa->cmdbuf, MACH64_PKT_CLIP,
			       sizeof(*clip) / 4 );
      if (!clip)
	 return GL_FALSE;
      clip->x1 = x1;
      clip->y1 = y1;
      clip->x2 = x2;
      clip->y2 = y2;
   }

   /* Turn off the texture cache flushing.
    */
   mmesa->setup.tex_cntl &= ~MACH64_TEX_CACHE_FLUSH;
   mmesa->dirty = 0;

   if (rb->base.Base.Name == 0 &&
       mmesa->glCtx.DrawBuffer->_ColorDrawBufferIndexes[0] == BUFFER_FRONT_LEFT)
      mmesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

static void mach64DDPrintState( const char *msg, GLuint flags )
{
   fprintf( stderr,
	    "%s: (0x%x) %s%s%s%s%s%s%s%s%s\n",
	    msg,
	    flags,
	    (flags & MACH64_NEW_CONTEXT)	? "context, " : "",
	    (flags & MACH64_NEW_ALPHA)		? "alpha, " : "",
	    (flags & MACH64_NEW_DEPTH)		? "depth, " : "",
	    (flags & MACH64_NEW_FOG)		? "fog, " : "",
	    (flags & MACH64_NEW_CLIP)		? "clip, " : "",
	    (flags & MACH64_NEW_TEXTURE)	? "texture, " : "",
	    (flags & MACH64_NEW_CULL)		? "cull, " : "",
	    (flags & MACH64_NEW_MASKS)		? "masks, " : "",
	    (flags & MACH64_NEW_WINDOW)		? "window, " : "" );
}

/* Update the hardware state */
void mach64DDUpdateHWState( struct gl_context *ctx )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);
   int new_state = mmesa->new_state;

   if ( MACH64_DEBUG & DEBUG_VERBOSE_MSG ) {
      fprintf( stderr, "%s:\n", __func__ );
   }

   if ( new_state )
   {
      FLUSH_BATCH( mmesa );

      mmesa->new_state = 0;

      if ( MACH64_DEBUG & DEBUG_VERBOSE_MSG )
	 mach64DDPrintState( __func__, new_state );

      /* Update the various parts of the context's state.
       */
      if ( new_state & MACH64_NEW_ALPHA )
	 mach64UpdateAlphaMode( ctx );

      if ( new_state & MACH64_NEW_DEPTH )
	 mach64UpdateZMode( ctx );

      if ( new_state & MACH64_NEW_FOG )
	 mach64UpdateFogAttrib( ctx );

      if ( new_state & MACH64_NEW_CLIP )
	 mach64UpdateClipping( ctx );

      if ( new_state & MACH64_NEW_WINDOW )
	 mach64CalcViewport( ctx );

      if ( new_state & MACH64_NEW_CULL )
	 mach64UpdateCull( ctx );

      if ( new_state & MACH64_NEW_MASKS )
	 mach64UpdateMasks( ctx );

      if ( new_state & MACH64_NEW_TEXTURE )
	 mach64UpdateTextureState( ctx );
   }
}

/* Driver state derived from the core state, the per state hooks above
 * cover the same state but are not the only way it changes
 */
static void mach64DDInvalidateState( struct gl_context *ctx )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);
   GLuint new_state = ctx->NewState;

   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);

   _swrast_InvalidateState( ctx, new_state );
   _swsetup_InvalidateState( ctx, new_state );
   _tnl_InvalidateState( ctx, new_state );
   mmesa->NewGLState |= new_state;

   if (new_state & _NEW_COLOR)
      mmesa->new_state |= MACH64_NEW_ALPHA | MACH64_NEW_MASKS | MACH64_NEW_FOG;
   if (new_state & _NEW_DEPTH)
      mmesa->new_state |= MACH64_NEW_DEPTH;
   if (new_state & _NEW_FOG)
      mmesa->new_state |= MACH64_NEW_FOG;
   if (new_state & _NEW_POLYGON)
      mmesa->new_state |= MACH64_NEW_CULL;
   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      mmesa->new_state |= MACH64_NEW_CLIP | MACH64_NEW_WINDOW;
   if (new_state & (_NEW_TEXTURE_OBJECT | _NEW_TEXTURE_STATE | _NEW_FOG))
      mmesa->new_state |= MACH64_NEW_TEXTURE;
}

/* Validate the derived state ahead of rendering */
void mach64DDValidateState( struct gl_context *ctx )
{
   mach64ContextPtr mmesa = MACH64_CONTEXT(ctx);

   if (mmesa->NewGLState & _NEW_BUFFERS)
      mach64UpdateDrawBuffer( ctx );

   if (mmesa->NewGLState & (_NEW_LIGHT | _NEW_PROGRAM))
      mach64UpdateSpecularLighting( ctx );

   if (mmesa->new_state)
      mach64DDUpdateHWState( ctx );
}


/* Initialize the context's hardware state */
void mach64DDInitState( mach64ContextPtr mmesa )
{
   /* Always have a 16-bit depth buffer
    * but Z coordinates are specified in 16.1 format to the setup engine.
    */
   mmesa->depth_scale = 2.0;

   mmesa->Fallback = 0;

   /* Harware state:
    */
   mmesa->setup.z_cntl = (MACH64_Z_TEST_LESS |
			  MACH64_Z_MASK_EN);

   mmesa->setup.alpha_tst_cntl = (MACH64_ALPHA_TEST_ALWAYS |
				  MACH64_ALPHA_DST_SRCALPHA |
				  MACH64_ALPHA_TST_SRC_TEXEL |
				  (0 << MACH64_REF_ALPHA_SHIFT));

   mmesa->setup.scale_3d_cntl = (MACH64_SCALE_PIX_EXPAND_DYNAMIC_RANGE |
				 /*  MACH64_SCALE_DITHER_ERROR_DIFFUSE | */
				 MACH64_SCALE_DITHER_2D_TABLE |
				 /*  MACH64_DITHER_INIT_CURRENT | */
				 MACH64_DITHER_INIT_RESET |
				 MACH64_SCALE_3D_FCN_SHADE |
				 MACH64_ALPHA_FOG_DIS |
				 MACH64_ALPHA_BLEND_SRC_ONE |
				 MACH64_ALPHA_BLEND_DST_ZERO |
				 MACH64_TEX_LIGHT_FCN_MODULATE |
				 MACH64_MIP_MAP_DISABLE |
				 MACH64_BILINEAR_TEX_EN |
				 MACH64_TEX_BLEND_FCN_LINEAR);

   /* GL spec says dithering initially enabled, but dithering causes
    * problems w/ 24bpp depth
    */
   if ( mmesa->cpp == 4 )
      mmesa->setup.scale_3d_cntl |= MACH64_ROUND_EN;
   else
      mmesa->setup.scale_3d_cntl |= MACH64_DITHER_EN;

   mmesa->setup.dp_fog_clr    = 0x00ffffff;
   mmesa->setup.dp_write_mask = 0xffffffff;

   mmesa->setup.dp_mix = (MACH64_BKGD_MIX_S |
			  MACH64_FRGD_MIX_S);

   mmesa->setup.setup_cntl = 0;

   mmesa->setup.tex_cntl = ((0 << MACH64_LOD_BIAS_SHIFT) |
			    (0 << MACH64_COMP_FACTOR_SHIFT) |
			    MACH64_COMP_COMBINE_MODULATE |
			    MACH64_COMP_BLEND_NEAREST |
			    MACH64_COMP_FILTER_NEAREST |
			    /* MACH64_TEXTURE_TILING | */
#ifdef MACH64_PREMULT_TEXCOORDS
			    MACH64_TEX_ST_DIRECT |
#endif
			    MACH64_TEX_SRC_LOCAL |
			    MACH64_TEX_UNCOMPRESSED |
			    MACH64_TEX_CACHE_FLUSH |
			    MACH64_TEX_CACHE_SIZE_4K);

   mmesa->new_state = MACH64_NEW_ALL;
   mmesa->dirty = MACH64_UPLOAD_ALL;
}

/* Initialize the driver's state functions.
  */
void mach64DDInitStateFuncs( struct gl_context *ctx )
{
   ctx->Driver.UpdateState		= mach64DDInvalidateState;

   ctx->Driver.DrawBuffer		= mach64DDDrawBuffer;
   ctx->Driver.ReadBuffer		= mach64DDReadBuffer;

   ctx->Driver.ColorMask		= mach64DDColorMask;
   ctx->Driver.AlphaFunc		= mach64DDAlphaFunc;
   ctx->Driver.BlendEquationSeparate	= mach64DDBlendEquationSeparate;
   ctx->Driver.BlendFuncSeparate	= mach64DDBlendFuncSeparate;
   ctx->Driver.CullFace			= mach64DDCullFace;
   ctx->Driver.FrontFace		= mach64DDFrontFace;
   ctx->Driver.DepthFunc		= mach64DDDepthFunc;
   ctx->Driver.DepthMask		= mach64DDDepthMask;
   ctx->Driver.Enable			= mach64DDEnable;
   ctx->Driver.Fogfv			= mach64DDFogfv;
   ctx->Driver.LightModelfv		= mach64DDLightModelfv;
   ctx->Driver.LogicOpcode		= mach64DDLogicOpCode;
   ctx->Driver.RenderMode		= mach64DDRenderMode;
   ctx->Driver.Scissor			= mach64DDScissor;
   ctx->Driver.ShadeModel		= mach64DDShadeModel;

   ctx->Driver.DepthRange		= mach64DepthRange;
   ctx->Driver.Viewport			= mach64Viewport;
}
