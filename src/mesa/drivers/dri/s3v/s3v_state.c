/*
 * Author: Max Lingua <sunmax@libero.it>
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * GL state to 3D command translation of the DRI2 port.
 */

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

#include "s3v_context.h"
#include "s3v_ioctl.h"
#include "s3v_state.h"
#include "s3v_tex.h"
#include "s3v_tris.h"
#include "s3v_vb.h"

/* =============================================================
 * Window position and viewport transformation
 */

/* Window coordinates with y up and depth in [0, 1], the triangle setup
 * flips y and scales the depth for the engine.
 */
void s3vCalcViewport( struct gl_context *ctx )
{
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);
   float scale[3], translate[3];

   _mesa_get_viewport_xform(ctx, 0, scale, translate);
   _math_matrix_viewport(&vmesa->ViewportMatrix, scale, translate, 1.0);
}

/* Clip rectangle in buffer coordinates: the drawable intersected with
 * the scissor rectangle.
 */
static void s3vUpdateClipping( struct gl_context *ctx )
{
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);
   const struct gl_framebuffer *fb = ctx->DrawBuffer;
   int y1 = fb->_Ymin;
   int y2 = fb->_Ymax;

   if (_mesa_is_winsys_fbo(fb)) {
      y1 = fb->Height - fb->_Ymax;
      y2 = fb->Height - fb->_Ymin;
   }

   vmesa->clip.x1 = MAX2(fb->_Xmin, 0);
   vmesa->clip.y1 = MAX2(y1, 0);
   vmesa->clip.x2 = MAX2(fb->_Xmax, 0);
   vmesa->clip.y2 = MAX2(y2, 0);
   vmesa->dirty |= S3V_UPLOAD_CLIP;
}

/* Render target limits of the kernel interface */
static GLboolean
s3vRenderTarget( const struct s3v_renderbuffer *rb )
{
   return rb->bo && rb->cpp == 2 && !(rb->pitch % 8) && rb->pitch < 4096 &&
	  rb->base.Base.Width * rb->cpp <= rb->pitch &&
	  rb->base.Base.Width <= 2048 && rb->base.Base.Height <= 2048;
}

/* Select the render target, falling back to software for buffers the
 * hardware can not render to.
 */
void s3vUpdateDrawBuffer( struct gl_context *ctx )
{
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct s3v_renderbuffer *rb = NULL;
   struct s3v_renderbuffer *drb = NULL;
   GLboolean fallback = GL_FALSE;

   FLUSH_BATCH( vmesa );

   if (!_mesa_is_winsys_fbo(fb) || fb->_NumColorDrawBuffers != 1) {
      /* GL_NONE or GL_FRONT_AND_BACK or user framebuffer objects */
      fallback = GL_TRUE;
   } else {
      switch ( fb->_ColorDrawBufferIndexes[0] ) {
      case BUFFER_FRONT_LEFT:
      case BUFFER_BACK_LEFT:
	 rb = s3v_renderbuffer(fb->_ColorDrawBuffers[0]);
	 break;
      default:
	 fallback = GL_TRUE;
	 break;
      }
   }

   /* Only the ZRGB1555 destination of the engine is offered */
   if (rb && (rb->base.Base.Format != MESA_FORMAT_B5G5R5X1_UNORM ||
	      !s3vRenderTarget(rb)))
      fallback = GL_TRUE;

   if (rb && !fallback && fb->Visual.depthBits) {
      drb = ((struct s3v_framebuffer *) fb)->depth_rb;
      if (!drb || !s3vRenderTarget(drb) ||
	  drb->base.Base.Width < rb->base.Base.Width ||
	  drb->base.Base.Height < rb->base.Base.Height)
	 fallback = GL_TRUE;
   }

   if (fallback) {
      rb = NULL;
      drb = NULL;
   }

   /* The depth mode of the 3D command follows the depth buffer */
   if (rb != vmesa->draw_rb || drb != vmesa->depth_rb) {
      vmesa->dirty |= S3V_UPLOAD_ALL;
      vmesa->NewGLState |= _NEW_DEPTH;
   }

   vmesa->draw_rb = rb;
   vmesa->depth_rb = drb;

   s3vUpdateClipping( ctx );
   s3vCalcViewport( ctx );

   FALLBACK( ctx, S3V_FALLBACK_DRAW_BUFFER, fallback );
}

/* =============================================================
 * 3D command
 */

static GLuint
s3vDepthCompare( GLenum func )
{
   switch (func) {
   case GL_NEVER:
      return S3VIRGE_CMD_ZCMP_NEVER;
   case GL_LESS:
      return S3VIRGE_CMD_ZCMP_LESS;
   case GL_EQUAL:
      return S3VIRGE_CMD_ZCMP_EQUAL;
   case GL_LEQUAL:
      return S3VIRGE_CMD_ZCMP_LEQUAL;
   case GL_GREATER:
      return S3VIRGE_CMD_ZCMP_GREATER;
   case GL_NOTEQUAL:
      return S3VIRGE_CMD_ZCMP_NOTEQUAL;
   case GL_GEQUAL:
      return S3VIRGE_CMD_ZCMP_GEQUAL;
   default:
      return S3VIRGE_CMD_ZCMP_ALWAYS;
   }
}

/* The engine only blends with the source alpha */
static GLboolean
s3vBlendSupported( const struct gl_context *ctx )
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

/**
 * Recompute the 3D command from the GL state, called with no triangles
 * pending.
 */
static void s3vUpdateHwState( struct gl_context *ctx )
{
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);
   GLuint cmd = S3VIRGE_CMD_DEST_ZRGB1555;
   GLubyte fog[3];

   cmd |= s3vUpdateTextureState( ctx );

   if (ctx->Depth.Test && vmesa->depth_rb) {
      cmd |= S3VIRGE_CMD_ZBUF_ON | s3vDepthCompare( ctx->Depth.Func );
      if (ctx->Depth.Mask)
	 cmd |= S3VIRGE_CMD_ZUPDATE;
   } else {
      cmd |= S3VIRGE_CMD_ZBUF_OFF;
   }
   /* compare mode 000 turns Z buffering off instead of failing (databook 15.4.6) */
   FALLBACK( ctx, S3V_FALLBACK_DEPTH_NEVER, ctx->Depth.Test && vmesa->depth_rb &&
	     ctx->Depth.Func == GL_NEVER );

   /* Textured triangles take the alpha of the texture unit */
   if (ctx->Color.BlendEnabled)
      cmd |= vmesa->tri_prim == S3VIRGE_TRI_GOURAUD ?
	 S3VIRGE_CMD_ALPHA_SRC : S3VIRGE_CMD_ALPHA_TEX;

   FALLBACK( ctx, S3V_FALLBACK_BLEND,
	     ctx->Color.BlendEnabled && !s3vBlendSupported( ctx ) );
   FALLBACK( ctx, S3V_FALLBACK_ALPHA_TEST, ctx->Color.AlphaEnabled );
   FALLBACK( ctx, S3V_FALLBACK_LOGICOP, ctx->Color.ColorLogicOpEnabled &&
	     ctx->Color.LogicOp != GL_COPY );
   FALLBACK( ctx, S3V_FALLBACK_COLORMASK,
	     (GET_COLORMASK(ctx->Color.ColorMask, 0) & 0x7) != 0x7 );
   FALLBACK( ctx, S3V_FALLBACK_FOG, ctx->Fog.Enabled );
   FALLBACK( ctx, S3V_FALLBACK_STENCIL, _mesa_stencil_is_enabled( ctx ) );
   /* No specular color add in the engine */
   FALLBACK( ctx, S3V_FALLBACK_SPECULAR, _mesa_need_secondary_color( ctx ) );

   UNCLAMPED_FLOAT_TO_UBYTE( fog[0], ctx->Fog.Color[0] );
   UNCLAMPED_FLOAT_TO_UBYTE( fog[1], ctx->Fog.Color[1] );
   UNCLAMPED_FLOAT_TO_UBYTE( fog[2], ctx->Fog.Color[2] );
   vmesa->fog_color = s3vPack1555( fog[0], fog[1], fog[2] );

   if (cmd != vmesa->cmd || vmesa->tex_bo) {
      vmesa->cmd = cmd;
      vmesa->dirty |= S3V_UPLOAD_CONTEXT;
   }
}

/* =============================================================
 * Driver hooks
 */

static void s3vRenderMode( struct gl_context *ctx, GLenum mode )
{
   FALLBACK( ctx, S3V_FALLBACK_RENDERMODE, (mode != GL_RENDER) );
}

/* The front buffer is fetched from the window system on first use */
static void s3vDDDrawBuffer( struct gl_context *ctx )
{
   __DRIcontext *driContext = S3V_CONTEXT(ctx)->driContext;

   if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer) &&
       driContext->driDrawablePriv)
      s3v_update_renderbuffers( driContext, driContext->driDrawablePriv );

   s3vUpdateDrawBuffer( ctx );
}

static void s3vDDReadBuffer( struct gl_context *ctx, GLenum mode )
{
   __DRIcontext *driContext = S3V_CONTEXT(ctx)->driContext;

   if (_mesa_is_front_buffer_reading(ctx->ReadBuffer) &&
       driContext->driReadablePriv)
      s3v_update_renderbuffers( driContext, driContext->driReadablePriv );
}

static void s3vViewport( struct gl_context *ctx )
{
   s3vCalcViewport( ctx );
}

static void s3vDDValidateState( struct gl_context *ctx )
{
   s3vContextPtr vmesa = S3V_CONTEXT( ctx );

   FLUSH_BATCH( vmesa );

   if (vmesa->NewGLState & _NEW_BUFFERS)
      s3vUpdateDrawBuffer( ctx );

   if (vmesa->NewGLState & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT)) {
      s3vUpdateClipping( ctx );
      s3vCalcViewport( ctx );
   }

   s3vUpdateHwState( ctx );

   if (!vmesa->Fallback)
      s3vChooseRenderState( ctx );

   vmesa->NewGLState = 0;
}

static void s3vDDInvalidateState( struct gl_context *ctx )
{
   GLuint new_state = ctx->NewState;

   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);

   _swrast_InvalidateState( ctx, new_state );
   _swsetup_InvalidateState( ctx, new_state );
   _tnl_InvalidateState( ctx, new_state );
   S3V_CONTEXT(ctx)->NewGLState |= new_state;
}

static void s3vRunPipeline( struct gl_context *ctx )
{
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);

   s3vPrepareRender( vmesa );

   if (vmesa->NewGLState)
      s3vDDValidateState( ctx );

   _tnl_run_pipeline( ctx );
}

void s3vInitState( s3vContextPtr vmesa )
{
   vmesa->cmd = S3VIRGE_CMD_DEST_ZRGB1555 | S3VIRGE_CMD_ZBUF_OFF |
		S3VIRGE_CMD_FILTER_NEAREST;
   vmesa->tri_prim = S3VIRGE_TRI_GOURAUD;
   vmesa->dirty = S3V_UPLOAD_ALL;
   vmesa->NewGLState = ~0;
}

void s3vInitStateFuncs( struct gl_context *ctx )
{
   ctx->Driver.UpdateState = s3vDDInvalidateState;
   ctx->Driver.DrawBuffer = s3vDDDrawBuffer;
   ctx->Driver.ReadBuffer = s3vDDReadBuffer;
   ctx->Driver.DepthRange = s3vViewport;
   ctx->Driver.Viewport = s3vViewport;
   ctx->Driver.RenderMode = s3vRenderMode;

   TNL_CONTEXT(ctx)->Driver.RunPipeline = s3vRunPipeline;
}
