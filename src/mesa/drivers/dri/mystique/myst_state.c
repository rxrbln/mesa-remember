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
 * \file myst_state.c
 * GL state to drawing engine state of the Mystique driver.  The engine has
 * Gouraud shading, a 16 bit depth buffer with all compare functions, a
 * plane mask, dithering and one nearest sampled texture, modulated or not;
 * fog goes into the vertex colors (myst_fog.c); blending, alpha test, logic
 * ops with shading and stencil are done by swrast.
 */

#include "main/glheader.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/stencil.h"
#include "main/state.h"
#include "main/viewport.h"
#include "main/enums.h"
#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"

#include "myst_context.h"
#include "myst_fog.h"
#include "myst_ioctl.h"
#include "myst_state.h"
#include "myst_tex.h"
#include "myst_tris.h"
#include "myst_vb.h"

/* =============================================================
 * Window position and viewport transformation
 */

/* Window coordinates with y up and depth in [0, 1], the triangle setup
 * flips y and scales the depth for the engine.
 */
void mystCalcViewport( struct gl_context *ctx )
{
   mystContextPtr mmesa = MYST_CONTEXT(ctx);
   float scale[3], translate[3];

   _mesa_get_viewport_xform(ctx, 0, scale, translate);
   _math_matrix_viewport(&mmesa->ViewportMatrix, scale, translate, 1.0);
}

/* Clip rectangle in buffer coordinates: the drawable intersected with
 * the scissor rectangle.
 */
static void mystUpdateClipping( struct gl_context *ctx )
{
   mystContextPtr mmesa = MYST_CONTEXT(ctx);
   const struct gl_framebuffer *fb = ctx->DrawBuffer;
   int y1 = fb->_Ymin;
   int y2 = fb->_Ymax;

   if (_mesa_is_winsys_fbo(fb)) {
      y1 = fb->Height - fb->_Ymax;
      y2 = fb->Height - fb->_Ymin;
   }

   mmesa->clip.x1 = MAX2(fb->_Xmin, 0);
   mmesa->clip.y1 = MAX2(y1, 0);
   mmesa->clip.x2 = MAX2(fb->_Xmax, 0);
   mmesa->clip.y2 = MAX2(y2, 0);
   mmesa->dirty |= MYST_UPLOAD_CLIP;
}

/* Render target limits of the kernel interface: linearized pitches and
 * buffers at offset 0 of their buffer objects
 */
static GLboolean
mystRenderTarget( const struct myst_renderbuffer *rb )
{
   return rb->bo && (rb->cpp == 2 || rb->cpp == 4) &&
	  mystPitchOk( rb->pitch / rb->cpp ) &&
	  rb->base.Base.Width * rb->cpp <= rb->pitch &&
	  rb->base.Base.Height <= 4096;
}

/* Select the render target, falling back to software for buffers the
 * hardware can not render to.
 */
void mystUpdateDrawBuffer( struct gl_context *ctx )
{
   mystContextPtr mmesa = MYST_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct myst_renderbuffer *rb = NULL;
   struct myst_renderbuffer *drb = NULL;
   GLboolean fallback = GL_FALSE;

   FLUSH_BATCH( mmesa );

   if (!_mesa_is_winsys_fbo(fb) || fb->_NumColorDrawBuffers != 1) {
      /* GL_NONE or GL_FRONT_AND_BACK or user framebuffer objects */
      fallback = GL_TRUE;
   } else {
      switch ( fb->_ColorDrawBufferIndexes[0] ) {
      case BUFFER_FRONT_LEFT:
      case BUFFER_BACK_LEFT:
	 rb = myst_renderbuffer(fb->_ColorDrawBuffers[0]);
	 break;
      default:
	 fallback = GL_TRUE;
	 break;
      }
   }

   if (rb && !mystRenderTarget(rb))
      fallback = GL_TRUE;

   /* The depth buffer shares PITCH with the color buffer */
   if (rb && !fallback && fb->Visual.depthBits) {
      drb = ((struct myst_framebuffer *) fb)->depth_rb;
      if (!drb || !drb->bo || drb->cpp != 2 ||
	  drb->pitch / drb->cpp != rb->pitch / rb->cpp ||
	  drb->base.Base.Width < rb->base.Base.Width ||
	  drb->base.Base.Height < rb->base.Base.Height)
	 fallback = GL_TRUE;
   }

   if (fallback) {
      rb = NULL;
      drb = NULL;
   }

   if (rb != mmesa->draw_rb || drb != mmesa->depth_rb) {
      mmesa->dirty |= MYST_UPLOAD_ALL;
      mmesa->NewGLState |= _NEW_DEPTH | _NEW_COLOR;
   }

   mmesa->draw_rb = rb;
   mmesa->depth_rb = drb;

   mystUpdateClipping( ctx );
   mystCalcViewport( ctx );

   FALLBACK( ctx, MYST_FALLBACK_DRAW_BUFFER, fallback );
}

/* =============================================================
 * Drawing engine state
 */

static GLuint
mystDepthCompare( GLenum func )
{
   switch (func) {
   case GL_LESS:
      return MYST_ZMODE_ZLT;
   case GL_EQUAL:
      return MYST_ZMODE_ZE;
   case GL_LEQUAL:
      return MYST_ZMODE_ZLTE;
   case GL_GREATER:
      return MYST_ZMODE_ZGT;
   case GL_NOTEQUAL:
      return MYST_ZMODE_ZNE;
   case GL_GEQUAL:
      return MYST_ZMODE_ZGTE;
   default:
      return MYST_ZMODE_NOZCMP;
   }
}

/* Plane mask of the color mask, the cpp 2 value replicated */
static GLuint
mystPlaneMask( const struct gl_context *ctx, GLuint cpp )
{
   GLubyte m[4];
   GLuint mask;
   int i;

   for (i = 0; i < 4; i++)
      m[i] = GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, i) ? 0xff : 0;
   mask = mystPackColor( cpp, m[0], m[1], m[2], m[3] );
   return cpp == 2 ? (mask & 0xffff) | (mask << 16) : mask;
}

/* Blending that leaves the destination untouched by the source factors */
static GLboolean
mystBlendIsReplace( const struct gl_context *ctx )
{
   return ctx->Color.Blend[0].EquationRGB == GL_FUNC_ADD &&
	  ctx->Color.Blend[0].EquationA == GL_FUNC_ADD &&
	  ctx->Color.Blend[0].SrcRGB == GL_ONE &&
	  ctx->Color.Blend[0].DstRGB == GL_ZERO &&
	  ctx->Color.Blend[0].SrcA == GL_ONE &&
	  ctx->Color.Blend[0].DstA == GL_ZERO;
}

/* The one blend of the HAL, source alpha against its inverse; the alpha
 * channel factors do not matter without destination alpha
 */
static GLboolean
mystBlendIsSrcAlpha( const struct gl_context *ctx )
{
   return ctx->Color.Blend[0].EquationRGB == GL_FUNC_ADD &&
	  ctx->Color.Blend[0].SrcRGB == GL_SRC_ALPHA &&
	  ctx->Color.Blend[0].DstRGB == GL_ONE_MINUS_SRC_ALPHA &&
	  !ctx->DrawBuffer->Visual.alphaBits;
}

/* Additive blending of the source, plain or by its alpha */
static GLboolean
mystBlendIsAdditive( const struct gl_context *ctx )
{
   return ctx->Color.Blend[0].EquationRGB == GL_FUNC_ADD &&
	  (ctx->Color.Blend[0].SrcRGB == GL_ONE ||
	   ctx->Color.Blend[0].SrcRGB == GL_SRC_ALPHA) &&
	  ctx->Color.Blend[0].DstRGB == GL_ONE &&
	  !ctx->DrawBuffer->Visual.alphaBits;
}

/* Destination times twice the source */
static GLboolean
mystBlendIsMod2x( const struct gl_context *ctx )
{
   return ctx->Color.Blend[0].EquationRGB == GL_FUNC_ADD &&
	  ctx->Color.Blend[0].SrcRGB == GL_DST_COLOR &&
	  ctx->Color.Blend[0].DstRGB == GL_SRC_COLOR &&
	  !ctx->DrawBuffer->Visual.alphaBits;
}

/* The destination times the source color (or its inverse): lightmaps */
static GLboolean
mystBlendIsLightmap( const struct gl_context *ctx, GLboolean *inv )
{
   *inv = ctx->Color.Blend[0].DstRGB == GL_ONE_MINUS_SRC_COLOR;
   return ctx->Color.Blend[0].EquationRGB == GL_FUNC_ADD &&
	  ctx->Color.Blend[0].SrcRGB == GL_ZERO &&
	  (ctx->Color.Blend[0].DstRGB == GL_SRC_COLOR || *inv) &&
	  !ctx->DrawBuffer->Visual.alphaBits;
}

/* GL logic op to access type and boolean op (the mga rop table) */
static const GLuint myst_rop[16] = {
   MYST_ATYPE_RPL  | 0x00000000, MYST_ATYPE_RSTR | 0x00080000,
   MYST_ATYPE_RSTR | 0x00040000, MYST_ATYPE_RPL  | 0x000c0000,
   MYST_ATYPE_RSTR | 0x00020000, MYST_ATYPE_RSTR | 0x000a0000,
   MYST_ATYPE_RSTR | 0x00060000, MYST_ATYPE_RSTR | 0x000e0000,
   MYST_ATYPE_RSTR | 0x00010000, MYST_ATYPE_RSTR | 0x00090000,
   MYST_ATYPE_RSTR | 0x00050000, MYST_ATYPE_RSTR | 0x000d0000,
   MYST_ATYPE_RPL  | 0x00030000, MYST_ATYPE_RSTR | 0x000b0000,
   MYST_ATYPE_RSTR | 0x00070000, MYST_ATYPE_RPL  | 0x000f0000
};

/**
 * Alpha test and blending: the engine keys texels with alpha 0 out
 * (ARGB1555 alpha key, the HAL's SRCALPHA blend), a constant vertex alpha
 * decides on the CPU per primitive, see myst_alpha_check.  Blending by the
 * key or by skipping primitives drops depth writes, so only without them.
 * Returns GL_FALSE if swrast has to rasterize.
 */
static GLboolean mystUpdateAlpha( struct gl_context *ctx )
{
   mystContextPtr mmesa = MYST_CONTEXT(ctx);
   const GLboolean test = ctx->Color.AlphaEnabled &&
			  ctx->Color.AlphaFunc != GL_ALWAYS;
   const GLboolean blend = ctx->Color.BlendEnabled && !mystBlendIsReplace( ctx );
   const GLboolean zwrite = ctx->Depth.Test && ctx->Depth.Mask &&
			    mmesa->depth_rb;

   mmesa->alpha_mode = MYST_ALPHA_OFF;
   mmesa->alpha_test_key = GL_FALSE;
   mmesa->alpha_func = ctx->Color.AlphaFunc;
   UNCLAMPED_FLOAT_TO_UBYTE( mmesa->alpha_ref, ctx->Color.AlphaRef );

   /* A lower bound test before SRC_ALPHA blending narrows the stipple key */
   if (test && blend) {
      if (!mmesa->alpha_stipple || !mystBlendIsSrcAlpha( ctx ) ||
	  (ctx->Color.AlphaFunc != GL_GREATER &&
	   ctx->Color.AlphaFunc != GL_GEQUAL))
	 return GL_FALSE;
      mmesa->alpha_mode = MYST_ALPHA_STIPPLE;
      mmesa->alpha_test_key = GL_TRUE;
      return GL_TRUE;
   }
   if (test)
      mmesa->alpha_mode = MYST_ALPHA_TEST;
   else if (blend) {
      /* Additive: the bright texels as transparency pattern, 2x
       * modulating: the dark ones, optional
       */
      if (mmesa->blend_stipple && mystBlendIsAdditive( ctx )) {
	 mmesa->alpha_mode = MYST_ALPHA_ADDITIVE;
	 mmesa->additive_alpha = ctx->Color.Blend[0].SrcRGB == GL_SRC_ALPHA;
	 return GL_TRUE;
      }
      if (mmesa->blend_stipple && mystBlendIsMod2x( ctx )) {
	 mmesa->alpha_mode = MYST_ALPHA_MOD2X;
	 return GL_TRUE;
      }
      /* Multiplying textures: black patterns as dense as the texel is dark */
      if (mmesa->blend_stipple && ctx->Texture._EnabledCoordUnits == 0x1 &&
	  mystBlendIsLightmap( ctx, &mmesa->lightmap_inv )) {
	 mmesa->alpha_mode = MYST_ALPHA_LIGHTMAP;
	 return GL_TRUE;
      }
      if (!mystBlendIsSrcAlpha( ctx ))
	 return GL_FALSE;
      /* The HAL blends with transparency patterns, depth writes included */
      if (mmesa->alpha_stipple)
	 mmesa->alpha_mode = MYST_ALPHA_STIPPLE;
      else if (zwrite)
	 return GL_FALSE;
      else
	 mmesa->alpha_mode = MYST_ALPHA_BLEND;
   }
   return GL_TRUE;
}

/**
 * Recompute the engine state from the GL state, called with no trapezoids
 * pending.
 */
static void mystUpdateHwState( struct gl_context *ctx )
{
   mystContextPtr mmesa = MYST_CONTEXT(ctx);
   struct myst_renderbuffer *rb = mmesa->draw_rb;
   GLuint maccess, plnwt, dwgctl;
   GLboolean alpha_ok, logic;

   alpha_ok = mystUpdateAlpha( ctx );
   if (!alpha_ok && !(mmesa->Fallback & MYST_FALLBACK_BLEND) &&
       (MYST_DEBUG & DEBUG_VERBOSE_FALLBACK))
      fprintf(stderr, "mystique blend %s,%s alpha test %s\n",
	      _mesa_enum_to_string(ctx->Color.Blend[0].SrcRGB),
	      _mesa_enum_to_string(ctx->Color.Blend[0].DstRGB),
	      ctx->Color.AlphaEnabled ?
	      _mesa_enum_to_string(ctx->Color.AlphaFunc) : "off");
   mystUpdateTextureState( ctx );

   /* Gouraud shading needs the ZI or I access type, I compares without
    * updating; I with NOZCMP draws without depth buffer
    */
   dwgctl = MYST_OPCOD_TRAP | MYST_SHFTZERO | MYST_BOP_COPY;
   mmesa->draw_nothing = GL_FALSE;
   if (ctx->Depth.Test && mmesa->depth_rb) {
      dwgctl |= mystDepthCompare( ctx->Depth.Func );
      dwgctl |= ctx->Depth.Mask ? MYST_ATYPE_ZI : MYST_ATYPE_I;
      mmesa->draw_nothing = ctx->Depth.Func == GL_NEVER;
   } else {
      dwgctl |= MYST_ATYPE_I | MYST_ZMODE_NOZCMP;
   }

   maccess = 0;
   if (rb) {
      maccess = rb->cpp == 4 ? MYST_MA_PW32 : MYST_MA_PW16;
      if (!ctx->Color.DitherFlag)
	 maccess |= MYST_MA_NODITHER;
   }
   plnwt = rb ? mystPlaneMask( ctx, rb->cpp ) : ~0u;

   /* Logic ops draw the constant FCOL with RSTR, no Gouraud and no depth:
    * flat untextured primitives, the color checked per primitive
    */
   logic = ctx->Color.ColorLogicOpEnabled && ctx->Color.LogicOp != GL_COPY;
   mmesa->logic_dwgctl = 0;
   if (logic && !mmesa->tex_enabled && mmesa->alpha_mode == MYST_ALPHA_OFF &&
       !(ctx->Depth.Test && mmesa->depth_rb))
      mmesa->logic_dwgctl = MYST_OPCOD_TRAP | MYST_SOLID | MYST_SHFTZERO |
			    MYST_TRANSC | myst_rop[ctx->Color.LogicOp & 0xf];

   /* The secondary color of untextured primitives adds to the vertex color */
   mmesa->spec_add = _mesa_need_secondary_color( ctx ) && !mmesa->tex_enabled &&
		     !ctx->Texture._EnabledCoordUnits;

   FALLBACK( ctx, MYST_FALLBACK_BLEND, !alpha_ok );
   FALLBACK( ctx, MYST_FALLBACK_LOGICOP, logic && !mmesa->logic_dwgctl );
   FALLBACK( ctx, MYST_FALLBACK_FOG, !mystUpdateFog( ctx ) );
   FALLBACK( ctx, MYST_FALLBACK_STENCIL, _mesa_stencil_is_enabled( ctx ) );
   FALLBACK( ctx, MYST_FALLBACK_SPECULAR, _mesa_need_secondary_color( ctx ) &&
	     !mmesa->spec_add );

   if (maccess != mmesa->maccess || plnwt != mmesa->plnwt ||
       dwgctl != mmesa->dwgctl) {
      mmesa->maccess = maccess;
      mmesa->plnwt = plnwt;
      mmesa->dwgctl = dwgctl;
      mmesa->dirty |= MYST_UPLOAD_CONTEXT;
   }
}

/* =============================================================
 * Driver hooks
 */

static void mystRenderMode( struct gl_context *ctx, GLenum mode )
{
   FALLBACK( ctx, MYST_FALLBACK_RENDERMODE, (mode != GL_RENDER) );
}

/* The front buffer is fetched from the window system on first use */
static void mystDDDrawBuffer( struct gl_context *ctx )
{
   __DRIcontext *driContext = MYST_CONTEXT(ctx)->driContext;

   if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer) &&
       driContext->driDrawablePriv)
      myst_update_renderbuffers( driContext, driContext->driDrawablePriv );

   mystUpdateDrawBuffer( ctx );
}

static void mystDDReadBuffer( struct gl_context *ctx, GLenum mode )
{
   __DRIcontext *driContext = MYST_CONTEXT(ctx)->driContext;

   if (_mesa_is_front_buffer_reading(ctx->ReadBuffer) &&
       driContext->driReadablePriv)
      myst_update_renderbuffers( driContext, driContext->driReadablePriv );
}

static void mystViewport( struct gl_context *ctx )
{
   mystCalcViewport( ctx );
}

static void mystDDValidateState( struct gl_context *ctx )
{
   mystContextPtr mmesa = MYST_CONTEXT( ctx );

   FLUSH_BATCH( mmesa );

   if (mmesa->NewGLState & _NEW_BUFFERS)
      mystUpdateDrawBuffer( ctx );

   if (mmesa->NewGLState & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT)) {
      mystUpdateClipping( ctx );
      mystCalcViewport( ctx );
   }

   mystUpdateHwState( ctx );

   if (!mmesa->Fallback)
      mystChooseRenderState( ctx );

   mmesa->NewGLState = 0;
}

static void mystDDInvalidateState( struct gl_context *ctx )
{
   GLuint new_state = ctx->NewState;

   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);

   _swrast_InvalidateState( ctx, new_state );
   _swsetup_InvalidateState( ctx, new_state );
   _tnl_InvalidateState( ctx, new_state );
   MYST_CONTEXT(ctx)->NewGLState |= new_state;
}

/* Engine state of drawing, inside the TNL pipeline or not (glBitmap) */
void mystValidateState( struct gl_context *ctx )
{
   mystContextPtr mmesa = MYST_CONTEXT(ctx);

   mystPrepareRender( mmesa );

   if (mmesa->NewGLState)
      mystDDValidateState( ctx );
}

static void mystRunPipeline( struct gl_context *ctx )
{
   mystValidateState( ctx );
   _tnl_run_pipeline( ctx );
}

void mystInitState( mystContextPtr mmesa )
{
   mmesa->dwgctl = MYST_OPCOD_TRAP | MYST_ATYPE_I | MYST_ZMODE_NOZCMP |
		   MYST_SHFTZERO | MYST_BOP_COPY;
   mmesa->plnwt = ~0u;
   mmesa->cur_dwgctl = ~0u;
   mmesa->lm_plane = -1;
   mmesa->dirty = MYST_UPLOAD_ALL;
   mmesa->NewGLState = ~0;
}

void mystInitStateFuncs( struct gl_context *ctx )
{
   ctx->Driver.UpdateState = mystDDInvalidateState;
   ctx->Driver.DrawBuffer = mystDDDrawBuffer;
   ctx->Driver.ReadBuffer = mystDDReadBuffer;
   ctx->Driver.DepthRange = mystViewport;
   ctx->Driver.Viewport = mystViewport;
   ctx->Driver.RenderMode = mystRenderMode;

   TNL_CONTEXT(ctx)->Driver.RunPipeline = mystRunPipeline;
}
