/*
 * After the s3v driver by Max Lingua <sunmax@libero.it>.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * GL state to 3D command translation of the DRI2 port.
 */

#include "main/enums.h"
#include "main/glheader.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/stencil.h"
#include "main/state.h"
#include "main/viewport.h"
#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"

#include "lg_context.h"
#include "lg_ioctl.h"
#include "lg_state.h"
#include "lg_tex.h"
#include "lg_tris.h"
#include "lg_vb.h"

/* =============================================================
 * Window position and viewport transformation
 */

/* Window coordinates with y up and depth in [0, 1], the triangle setup
 * flips y and scales the depth for the engine.
 */
void lgCalcViewport( struct gl_context *ctx )
{
   lgContextPtr lmesa = LG_CONTEXT(ctx);
   float scale[3], translate[3];

   _mesa_get_viewport_xform(ctx, 0, scale, translate);
   _math_matrix_viewport(&lmesa->ViewportMatrix, scale, translate, 1.0);
}

/* The engine clips to the render target only, primitives are clipped to
 * the scissor rectangle on the CPU
 */
static void lgUpdateClipping( struct gl_context *ctx )
{
   lgContextPtr lmesa = LG_CONTEXT(ctx);
   const struct gl_framebuffer *fb = ctx->DrawBuffer;

   lmesa->clip_x0 = fb->_Xmin;
   lmesa->clip_x1 = fb->_Xmax;
   lmesa->clip_y0 = (GLint) fb->Height - fb->_Ymax;
   lmesa->clip_y1 = (GLint) fb->Height - fb->_Ymin;
}

/* Render target limits of the kernel interface */
static GLboolean
lgRenderTarget( const struct lg_renderbuffer *rb, GLuint cpp )
{
   return rb->bo && rb->cpp == cpp && rb->pitch &&
	  rb->base.Base.Width * rb->cpp <= rb->pitch &&
	  rb->base.Base.Width <= 2048 && rb->base.Base.Height <= 2048;
}

/* Select the render target, falling back to software for buffers the
 * hardware can not render to.
 */
void lgUpdateDrawBuffer( struct gl_context *ctx )
{
   lgContextPtr lmesa = LG_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct lg_renderbuffer *rb = NULL;
   struct lg_renderbuffer *drb = NULL;
   GLboolean fallback = GL_FALSE;

   FLUSH_BATCH( lmesa );

   if (!_mesa_is_winsys_fbo(fb) || fb->_NumColorDrawBuffers != 1) {
      /* GL_NONE or GL_FRONT_AND_BACK or user framebuffer objects */
      fallback = GL_TRUE;
   } else {
      switch ( fb->_ColorDrawBufferIndexes[0] ) {
      case BUFFER_FRONT_LEFT:
      case BUFFER_BACK_LEFT:
	 rb = lg_renderbuffer(fb->_ColorDrawBuffers[0]);
	 break;
      default:
	 fallback = GL_TRUE;
	 break;
      }
   }

   /* 16 and 32 bpp destinations of the engine */
   if (rb && ((rb->base.Base.Format != MESA_FORMAT_B5G6R5_UNORM &&
	       rb->base.Base.Format != MESA_FORMAT_B8G8R8X8_UNORM &&
	       rb->base.Base.Format != MESA_FORMAT_B8G8R8A8_UNORM) ||
	      !lgRenderTarget(rb, rb->cpp)))
      fallback = GL_TRUE;

   if (rb && !fallback && fb->Visual.depthBits) {
      drb = ((struct lg_framebuffer *) fb)->depth_rb;
      if (!drb || !lgRenderTarget(drb, 2) || drb->pitch != rb->pitch ||
	  drb->base.Base.Width < rb->base.Base.Width ||
	  drb->base.Base.Height < rb->base.Base.Height)
	 fallback = GL_TRUE;
   }

   /* Colour and depth buffer of every batch together in video memory */
   if (rb && !fallback &&
       rb->bo->size + (drb && drb->bo ? drb->bo->size : 0) >
       lmesa->lgScreen->vram_avail)
      fallback = GL_TRUE;

   if (fallback && (LG_DEBUG & DEBUG_VERBOSE_FALLBACK))
      fprintf( stderr, "laguna: draw buffer fallback: %d buffers, index %d, "
	       "colour bo %p cpp %u pitch %u %ux%u, depth bo %p pitch %u %ux%u\n",
	       fb->_NumColorDrawBuffers, fb->_ColorDrawBufferIndexes[0],
	       rb ? (void *) rb->bo : NULL, rb ? rb->cpp : 0, rb ? rb->pitch : 0,
	       rb ? rb->base.Base.Width : 0, rb ? rb->base.Base.Height : 0,
	       drb ? (void *) drb->bo : NULL, drb ? drb->pitch : 0,
	       drb ? drb->base.Base.Width : 0, drb ? drb->base.Base.Height : 0 );
   if (fallback) {
      rb = NULL;
      drb = NULL;
   }

   /* The depth mode of the 3D command follows the depth buffer */
   if (rb != lmesa->draw_rb || drb != lmesa->depth_rb) {
      lmesa->dirty |= LG_UPLOAD_ALL;
      lmesa->NewGLState |= _NEW_DEPTH;
   }

   lmesa->draw_rb = rb;
   lmesa->depth_rb = drb;

   lgUpdateClipping( ctx );
   lgCalcViewport( ctx );

   FALLBACK( ctx, LG_FALLBACK_DRAW_BUFFER, fallback );
}

/* =============================================================
 * 3D command
 */

/* GL depth functions in the compare codes the HAL maps D3D's to */
static GLuint
lgDepthCompare( GLenum func )
{
   switch (func) {
   case GL_LESS:
      return LAGUNA_RENDER_ZFUNC_LESS;
   case GL_EQUAL:
      return LAGUNA_RENDER_ZFUNC_EQUAL;
   case GL_LEQUAL:
      return LAGUNA_RENDER_ZFUNC_LEQUAL;
   case GL_GREATER:
      return LAGUNA_RENDER_ZFUNC_GREATER;
   case GL_NOTEQUAL:
      return LAGUNA_RENDER_ZFUNC_NOTEQUAL;
   case GL_GEQUAL:
      return LAGUNA_RENDER_ZFUNC_GEQUAL;
   default:
      return LAGUNA_RENDER_ZFUNC_LEQUAL | LAGUNA_RENDER_ZALWAYS;
   }
}

/* The engine only blends with the source alpha */
static GLboolean
lgBlendSupported( const struct gl_context *ctx )
{
   return ctx->Color.Blend[0].EquationRGB == GL_FUNC_ADD &&
	  ctx->Color.Blend[0].EquationA == GL_FUNC_ADD &&
	  ctx->Color.Blend[0].SrcRGB == GL_SRC_ALPHA &&
	  ctx->Color.Blend[0].DstRGB == GL_ONE_MINUS_SRC_ALPHA &&
	  (ctx->Color.Blend[0].SrcA == GL_SRC_ALPHA ||
	   ctx->Color.Blend[0].SrcA == GL_ONE) &&
	  (ctx->Color.Blend[0].DstA == GL_ONE_MINUS_SRC_ALPHA ||
	   ctx->Color.Blend[0].DstA == GL_ZERO);
}

/*
 * Multiplying blends as a black source blended by its alpha: 1 for
 * dst * src (alpha 1 - luminance), DST_COLOR / SRC_COLOR (2 * dst * src)
 * approximated by it; 2 for dst * (1 - src) (alpha = luminance).  Exact
 * for grey sources.
 */
static GLuint
lgMultiplyBlend( const struct gl_context *ctx )
{
   const GLenum src = ctx->Color.Blend[0].SrcRGB;
   const GLenum dst = ctx->Color.Blend[0].DstRGB;

   if (ctx->Color.Blend[0].EquationRGB != GL_FUNC_ADD)
      return 0;
   if ((src == GL_ZERO && dst == GL_SRC_COLOR) ||
       (src == GL_DST_COLOR && (dst == GL_ZERO || dst == GL_SRC_COLOR)))
      return 1;
   if (src == GL_ZERO && dst == GL_ONE_MINUS_SRC_COLOR)
      return 2;
   return 0;
}

/*
 * Constant factor blending of the HAL (CLVMD3D 0xb00b79b6, run-tri.py):
 * ONE / ONE, ZERO / ONE and ZERO / ZERO as source and destination factors
 * 0xffffff / 0; ONE / ZERO is no blend.  Returns the factors' GL enums
 * valid, false for any other function.
 */
static GLboolean
lgConstBlend( const struct gl_context *ctx, GLuint *src, GLuint *dst )
{
   const GLenum s = ctx->Color.Blend[0].SrcRGB, d = ctx->Color.Blend[0].DstRGB;

   if (ctx->Color.Blend[0].EquationRGB != GL_FUNC_ADD ||
       (s != GL_ZERO && s != GL_ONE) || (d != GL_ZERO && d != GL_ONE) ||
       (ctx->DrawBuffer->Visual.alphaBits &&
	(ctx->Color.Blend[0].EquationA != GL_FUNC_ADD ||
	 ctx->Color.Blend[0].SrcA != s || ctx->Color.Blend[0].DstA != d)))
      return GL_FALSE;
   *src = s == GL_ONE ? 0xffffff : 0;
   *dst = d == GL_ONE ? 0xffffff : 0;
   return GL_TRUE;
}

static void lgUpdateHwState( struct gl_context *ctx )
{
   lgContextPtr lmesa = LG_CONTEXT(ctx);
   GLuint bsrc = 0xffffff, bdst = 0;
   GLboolean blend = ctx->Color.BlendEnabled;
   GLboolean const_blend = blend && lgConstBlend( ctx, &bsrc, &bdst );
   const GLboolean colorkey = lmesa->colorkey;
   /* Without depth test the engine must neither read nor write Z */
   GLuint render = LAGUNA_RENDER_ZALWAYS | LAGUNA_RENDER_ZWRITE_DISABLE;
   GLuint flags, fog;
   GLboolean dither = ctx->Color.DitherFlag;
   GLubyte c[3];

   if (const_blend && bsrc && !bdst)
      blend = const_blend = GL_FALSE;
   lmesa->mul_blend = blend && lmesa->lightmap_blend ? lgMultiplyBlend( ctx ) : 0;
   flags = lgUpdateTextureState( ctx );

   if (ctx->Light.ShadeModel == GL_SMOOTH)
      flags |= LAGUNA_PRIM_GOURAUD;

   if (ctx->Depth.Test && lmesa->depth_rb) {
      flags |= LAGUNA_PRIM_Z;
      render = lgDepthCompare( ctx->Depth.Func );
      if (!ctx->Depth.Mask)
	 render |= LAGUNA_RENDER_ZWRITE_DISABLE;
   }
   /* Nothing passes GL_NEVER: the HAL draws nothing either */
   lmesa->draw_none = (ctx->Depth.Test && lmesa->depth_rb &&
		       ctx->Depth.Func == GL_NEVER) ||
		      (ctx->Color.AlphaEnabled && ctx->Color.AlphaFunc == GL_NEVER);

   if (const_blend) {
      render |= LAGUNA_RENDER_BLEND_CONST;
      flags |= LAGUNA_PRIM_BLEND;
   } else if (blend) {
      /* The HAL blends by the texture alpha with 4444 / 8888 textures, by
       * the iterated alpha otherwise, 1555 alpha with LAGUNA_TEX_ALPHA1
       */
      const GLuint fmt = (flags & LAGUNA_PRIM_TEXTURE) ?
	 lmesa->tex_control & LAGUNA_TEX_FORMAT_MASK : ~0u;

      render |= (fmt == LAGUNA_TEX_FORMAT_ARGB4444 ||
		 fmt == LAGUNA_TEX_FORMAT_ARGB8888) ?
		LAGUNA_RENDER_BLEND_TEXALPHA : LAGUNA_RENDER_BLEND_SRCALPHA;
      flags |= LAGUNA_PRIM_ALPHA | LAGUNA_PRIM_BLEND;
   } else if (ctx->Fog.Enabled) {
      /* The fog factor of the vertices takes the alpha interpolator */
      render |= LAGUNA_RENDER_FOG;
      flags |= LAGUNA_PRIM_ALPHA;
   }
   /* The secondary colour would be added before the multiply */
   if ((LG_DEBUG & DEBUG_VERBOSE_FALLBACK) && blend && !const_blend &&
       !lmesa->mul_blend && !lgBlendSupported( ctx ) &&
       !(lmesa->Fallback & LG_FALLBACK_BLEND))
      fprintf( stderr, "laguna: blend %s %s / %s %s eq %s\n",
	       _mesa_enum_to_string( ctx->Color.Blend[0].SrcRGB ),
	       _mesa_enum_to_string( ctx->Color.Blend[0].DstRGB ),
	       _mesa_enum_to_string( ctx->Color.Blend[0].SrcA ),
	       _mesa_enum_to_string( ctx->Color.Blend[0].DstA ),
	       _mesa_enum_to_string( ctx->Color.Blend[0].EquationRGB ) );
   FALLBACK( ctx, LG_FALLBACK_BLEND, blend && !const_blend &&
	     (lmesa->mul_blend ? _mesa_need_secondary_color( ctx ) :
	      !lgBlendSupported( ctx )) );
   /* Fog and blending share the alpha interpolator: the HAL drops the fog
    * (run-tri.py FOGENABLE with ALPHABLENDENABLE), exact by software
    */
   FALLBACK( ctx, LG_FALLBACK_FOG, blend && ctx->Fog.Enabled &&
	     lmesa->fog_blend_software );

   if (_mesa_need_secondary_color( ctx ))
      flags |= LAGUNA_PRIM_SPECULAR;
   if (dither)
      flags |= LAGUNA_PRIM_DITHER;

   FALLBACK( ctx, LG_FALLBACK_ALPHA_TEST, ctx->Color.AlphaEnabled &&
	     !lmesa->colorkey && !lmesa->draw_none && lgAlphaKey( ctx ) != 0 );
   FALLBACK( ctx, LG_FALLBACK_LOGICOP, ctx->Color.ColorLogicOpEnabled &&
	     ctx->Color.LogicOp != GL_COPY );
   FALLBACK( ctx, LG_FALLBACK_COLORMASK,
	     (GET_COLORMASK(ctx->Color.ColorMask, 0) & 0x7) != 0x7 );
   FALLBACK( ctx, LG_FALLBACK_STENCIL, _mesa_stencil_is_enabled( ctx ) );

   UNCLAMPED_FLOAT_TO_UBYTE( c[0], ctx->Fog.Color[0] );
   UNCLAMPED_FLOAT_TO_UBYTE( c[1], ctx->Fog.Color[1] );
   UNCLAMPED_FLOAT_TO_UBYTE( c[2], ctx->Fog.Color[2] );
   fog = (c[0] << 16) | (c[1] << 8) | c[2];

   if (render != lmesa->render || fog != lmesa->fog_color ||
       dither != lmesa->dither || colorkey != lmesa->colorkey ||
       (const_blend && (bsrc != lmesa->blend_src || bdst != lmesa->blend_dst))) {
      /* The texture packet carries the 1555 blend alpha bit */
      if ((render ^ lmesa->render) & LAGUNA_RENDER_BLEND_MASK)
	 lmesa->dirty |= LG_UPLOAD_TEXTURE;
      lmesa->render = render;
      lmesa->blend_src = bsrc;
      lmesa->blend_dst = bdst;
      lmesa->fog_color = fog;
      lmesa->dither = dither;
      lmesa->dirty |= LG_UPLOAD_STATE;
   }
   lmesa->setup.flags = flags;
}

/* =============================================================
 * Driver hooks
 */

static void lgRenderMode( struct gl_context *ctx, GLenum mode )
{
   FALLBACK( ctx, LG_FALLBACK_RENDERMODE, (mode != GL_RENDER) );
}

/* The front buffer is fetched from the window system on first use */
static void lgDDDrawBuffer( struct gl_context *ctx )
{
   __DRIcontext *driContext = LG_CONTEXT(ctx)->driContext;

   if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer) &&
       driContext->driDrawablePriv)
      lg_update_renderbuffers( driContext, driContext->driDrawablePriv );

   lgUpdateDrawBuffer( ctx );
}

static void lgDDReadBuffer( struct gl_context *ctx, GLenum mode )
{
   __DRIcontext *driContext = LG_CONTEXT(ctx)->driContext;

   if (_mesa_is_front_buffer_reading(ctx->ReadBuffer) &&
       driContext->driReadablePriv)
      lg_update_renderbuffers( driContext, driContext->driReadablePriv );
}

static void lgViewport( struct gl_context *ctx )
{
   lgCalcViewport( ctx );
}

static void lgDDValidateState( struct gl_context *ctx )
{
   lgContextPtr lmesa = LG_CONTEXT( ctx );

   FLUSH_BATCH( lmesa );

   if (lmesa->NewGLState & _NEW_BUFFERS)
      lgUpdateDrawBuffer( ctx );

   if (lmesa->NewGLState & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT)) {
      lgUpdateClipping( ctx );
      lgCalcViewport( ctx );
   }

   lgUpdateHwState( ctx );

   if (!lmesa->Fallback)
      lgChooseRenderState( ctx );

   lmesa->NewGLState = 0;
}

static void lgDDInvalidateState( struct gl_context *ctx )
{
   GLuint new_state = ctx->NewState;

   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);

   _swrast_InvalidateState( ctx, new_state );
   _swsetup_InvalidateState( ctx, new_state );
   _tnl_InvalidateState( ctx, new_state );
   LG_CONTEXT(ctx)->NewGLState |= new_state;
}

static void lgRunPipeline( struct gl_context *ctx )
{
   lgContextPtr lmesa = LG_CONTEXT(ctx);

   lgPrepareRender( lmesa );

   if (lmesa->NewGLState)
      lgDDValidateState( ctx );

   _tnl_run_pipeline( ctx );
}

void lgInitState( lgContextPtr lmesa )
{
   lmesa->render = LAGUNA_RENDER_ZFUNC_LEQUAL;
   lmesa->setup.flags = LAGUNA_PRIM_GOURAUD;
   lmesa->dirty = LG_UPLOAD_ALL;
   lmesa->NewGLState = ~0;
}

void lgInitStateFuncs( struct gl_context *ctx )
{
   ctx->Driver.UpdateState = lgDDInvalidateState;
   ctx->Driver.DrawBuffer = lgDDDrawBuffer;
   ctx->Driver.ReadBuffer = lgDDReadBuffer;
   ctx->Driver.DepthRange = lgViewport;
   ctx->Driver.Viewport = lgViewport;
   ctx->Driver.RenderMode = lgRenderMode;

   TNL_CONTEXT(ctx)->Driver.RunPipeline = lgRunPipeline;
}
