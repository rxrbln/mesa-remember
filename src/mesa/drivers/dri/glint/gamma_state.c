/*
 * Copyright 2001 by Alan Hourihane.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission to use, copy, modify, distribute, and sell this software and its
 * documentation for any purpose is hereby granted without fee, provided that
 * the above copyright notice appear in all copies and that both that
 * copyright notice and this permission notice appear in supporting
 * documentation, and that the name of Alan Hourihane not be used in
 * advertising or publicity pertaining to distribution of the software without
 * specific, written prior permission.  Alan Hourihane makes no representations
 * about the suitability of this software for any purpose.  It is provided
 * "as is" without express or implied warranty.
 *
 * ALAN HOURIHANE DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE,
 * INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS, IN NO
 * EVENT SHALL ALAN HOURIHANE BE LIABLE FOR ANY SPECIAL, INDIRECT OR
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE,
 * DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
 * TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 *
 * Authors:  Alan Hourihane, <alanh@tungstengraphics.com>
 *
 * 3DLabs Gamma driver
 */

#include <stdio.h>
#include <string.h>

#include "main/mtypes.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/state.h"
#include "main/stencil.h"
#include "main/viewport.h"
#include "util/u_math.h"

#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "vbo/vbo.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"

#include "gamma_context.h"
#include "gamma_ioctl.h"
#include "gamma_tris.h"

/* Share of the frame buffer referenced by one submission */
#define GAMMA_BATCH_FB_PERCENT	70

/* Widths supported by the partial products, from the X driver */
#define PARTPROD(a,b,c) (((a)<<6) | ((b)<<3) | (c))

static const int partprod500TX[] = {
	-1,
	PARTPROD(0,0,1), PARTPROD(0,0,2), PARTPROD(0,1,2), PARTPROD(0,0,3),
	PARTPROD(0,1,3), PARTPROD(0,2,3), PARTPROD(1,2,3), PARTPROD(0,0,4),
	PARTPROD(0,1,4), PARTPROD(0,2,4), PARTPROD(1,2,4), PARTPROD(0,3,4),
	PARTPROD(1,3,4), PARTPROD(2,3,4),              -1, PARTPROD(0,0,5),
	PARTPROD(0,1,5), PARTPROD(0,2,5), PARTPROD(1,2,5), PARTPROD(0,3,5),
	PARTPROD(1,3,5), PARTPROD(2,3,5),              -1, PARTPROD(0,4,5),
	PARTPROD(1,4,5), PARTPROD(2,4,5), PARTPROD(3,4,5),              -1,
	             -1,              -1,              -1, PARTPROD(0,0,6),
	PARTPROD(0,1,6), PARTPROD(0,2,6), PARTPROD(1,2,6), PARTPROD(0,3,6),
	PARTPROD(1,3,6), PARTPROD(2,3,6),              -1, PARTPROD(0,4,6),
	PARTPROD(1,4,6), PARTPROD(2,4,6),              -1, PARTPROD(3,4,6),
	             -1,              -1,              -1, PARTPROD(0,5,6),
	PARTPROD(1,5,6), PARTPROD(2,5,6),              -1, PARTPROD(3,5,6),
	             -1,              -1,              -1, PARTPROD(4,5,6),
	             -1,              -1,              -1,              -1,
		     -1,              -1,              -1, PARTPROD(0,0,7),
	             -1, PARTPROD(0,2,7), PARTPROD(1,2,7), PARTPROD(0,3,7),
	PARTPROD(1,3,7), PARTPROD(2,3,7),              -1, PARTPROD(0,4,7),
	PARTPROD(1,4,7), PARTPROD(2,4,7),              -1, PARTPROD(3,4,7),
	             -1,              -1,              -1, PARTPROD(0,5,7),
	PARTPROD(1,5,7), PARTPROD(2,5,7),              -1, PARTPROD(3,5,7),
	             -1,              -1,              -1, PARTPROD(4,5,7),
	             -1,              -1,              -1,              -1,
		     -1,              -1,              -1, PARTPROD(0,6,7),
	PARTPROD(1,6,7), PARTPROD(2,6,7),              -1, PARTPROD(3,6,7),
	             -1,              -1,              -1, PARTPROD(4,6,7),
	             -1,              -1,              -1,              -1,
		     -1,              -1,              -1, PARTPROD(5,6,7),
	             -1,              -1,              -1,              -1,
		     -1,              -1,              -1,              -1,
		     -1,              -1,              -1,              -1,
		     -1,              -1,              -1, PARTPROD(0,7,7),
};

GLboolean gammaPitchSupported( unsigned pitch )
{
   return pitch && pitch % 32 == 0 &&
	  pitch / 32 < ARRAY_SIZE(partprod500TX) &&
	  partprod500TX[pitch / 32] != -1;
}

/* =============================================================
 * Alpha test and blending
 */

static GLuint gammaBlendFactor( GLenum factor, GLboolean src, GLuint *fbread )
{
   switch (factor) {
   case GL_ZERO:
      return src ? AB_Src_Zero : AB_Dst_Zero;
   case GL_ONE:
      return src ? AB_Src_One : AB_Dst_One;
   case GL_DST_COLOR:
      return src ? AB_Src_DstColor : ~0u;
   case GL_ONE_MINUS_DST_COLOR:
      return src ? AB_Src_OneMinusDstColor : ~0u;
   case GL_SRC_COLOR:
      return src ? ~0u : AB_Dst_SrcColor;
   case GL_ONE_MINUS_SRC_COLOR:
      return src ? ~0u : AB_Dst_OneMinusSrcColor;
   case GL_SRC_ALPHA:
      return src ? AB_Src_SrcAlpha : AB_Dst_SrcAlpha;
   case GL_ONE_MINUS_SRC_ALPHA:
      return src ? AB_Src_OneMinusSrcAlpha : AB_Dst_OneMinusSrcAlpha;
   case GL_DST_ALPHA:
      *fbread |= FBReadSrcEnable;
      return src ? AB_Src_DstAlpha : AB_Dst_DstAlpha;
   case GL_ONE_MINUS_DST_ALPHA:
      *fbread |= FBReadSrcEnable;
      return src ? AB_Src_OneMinusDstAlpha : AB_Dst_OneMinusDstAlpha;
   case GL_SRC_ALPHA_SATURATE:
      return src ? AB_Src_SrcAlphaSaturate : ~0u;
   default:
      return ~0u;
   }
}

static GLboolean gammaUpdateAlphaMode( struct gl_context *ctx,
				       struct gamma_hw_modes *m )
{
   uint32_t a = AT_Never;
   uint32_t b = (AB_ColorOrder_RGB | AB_OpenGLType | AB_AlphaDst_FBData |
		 AB_ColorConversionScale | AB_AlphaConversionScale |
		 AB_ColorFmt_8888);
   uint32_t f = 0, src, dst;
   GLubyte refByte;

   if (!ctx->DrawBuffer->Visual.alphaBits)
      b |= AB_NoAlphaBufferPresent;

   CLAMPED_FLOAT_TO_UBYTE(refByte, ctx->Color.AlphaRef);
   a |= refByte << 4;

   switch (ctx->Color.AlphaFunc) {
   case GL_NEVER:    a |= AT_Never; break;
   case GL_LESS:     a |= AT_Less; break;
   case GL_EQUAL:    a |= AT_Equal; break;
   case GL_LEQUAL:   a |= AT_LessEqual; break;
   case GL_GEQUAL:   a |= AT_GreaterEqual; break;
   case GL_GREATER:  a |= AT_Greater; break;
   case GL_NOTEQUAL: a |= AT_NotEqual; break;
   case GL_ALWAYS:   a |= AT_Always; break;
   }

   if (ctx->Color.AlphaEnabled) {
      f |= FBReadDstEnable;
      a |= AlphaTestModeEnable;
   }

   if (ctx->Color.BlendEnabled & 1) {
      const __typeof__(ctx->Color.Blend[0]) *bs = &ctx->Color.Blend[0];

      /* Only the separate factors and equations of GL 1.1 are supported */
      if (bs->EquationRGB != GL_FUNC_ADD || bs->EquationA != GL_FUNC_ADD ||
	  bs->SrcRGB != bs->SrcA || bs->DstRGB != bs->DstA)
	 return GL_FALSE;

      src = gammaBlendFactor( bs->SrcRGB, GL_TRUE, &f );
      dst = gammaBlendFactor( bs->DstRGB, GL_FALSE, &f );
      if (src == ~0u || dst == ~0u)
	 return GL_FALSE;

      b |= src | dst | AlphaBlendModeEnable;
      f |= FBReadDstEnable;
   } else {
      b |= AB_Src_One | AB_Dst_Zero;
   }

   m->AlphaTestMode = a;
   m->AlphaBlendMode = b;
   m->FBReadMode = f;
   return GL_TRUE;
}

/* =============================================================
 * Depth buffer
 */

static void gammaUpdateZMode( struct gl_context *ctx, struct gamma_hw_modes *m,
			      GLboolean hw_depth )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);
   uint32_t z = DepthModeDisable;

   switch (ctx->Depth.Func) {
   case GL_NEVER:    z |= DM_Never; break;
   case GL_ALWAYS:   z |= DM_Always; break;
   case GL_LESS:     z |= DM_Less; break;
   case GL_LEQUAL:   z |= DM_LessEqual; break;
   case GL_EQUAL:    z |= DM_Equal; break;
   case GL_GEQUAL:   z |= DM_GreaterEqual; break;
   case GL_GREATER:  z |= DM_Greater; break;
   case GL_NOTEQUAL: z |= DM_NotEqual; break;
   }

   m->DeltaMode = (DM_SubPixlCorrectionEnable | DM_SmoothShadingEnable |
		   DM_Target500TXMX);
   m->LBReadMode = 0;
   m->LBWriteMode = LBWriteModeDisable;
   m->LBReadFormat = 0;

   if (!hw_depth)
      return;

   m->DeltaMode |= gmesa->DepthSize == 16 ? DM_Depth16 : DM_Depth24;
   m->LBWriteMode = LBWriteModeEnable;

   /* LB layouts of the DRI1 driver */
   if (gmesa->DepthSize == 16)
      m->LBReadFormat = (LBRF_DepthWidth16 | LBRF_StencilWidth8 |
			 LBRF_StencilPos16 | LBRF_FrameCount8 |
			 LBRF_FrameCountPos24 | LBRF_GIDWidth4 |
			 LBRF_GIDPos32);
   else
      m->LBReadFormat = (LBRF_DepthWidth24 | LBRF_StencilWidth8 |
			 LBRF_StencilPos24 | LBRF_FrameCount8 |
			 LBRF_FrameCountPos32 | LBRF_GIDWidth4 |
			 LBRF_GIDPos36);

   if (ctx->Depth.Test) {
      z |= DepthModeEnable;
      m->DeltaMode |= DM_DepthEnable;
      m->LBReadMode |= LBReadDstEnable;
   }

   if (ctx->Depth.Mask)
      z |= DM_WriteMask;

   m->DepthMode = z;
}

/* =============================================================
 * Geometry, culling, polygons, lines and points
 */

static void gammaUpdateGeometry( struct gl_context *ctx,
				 struct gamma_hw_modes *m )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);
   uint32_t g = (GM_FogDisable | GM_FrontPolyFill | GM_BackPolyFill |
		 GM_ClipShortLinesDisable | GM_ClipSmallTrisDisable |
		 GM_RenderMode | GM_Feedback2D | GM_CullFaceNormDisable |
		 GM_AutoFaceNormDisable | GM_UserClipNone |
		 GM_InvertFaceNormCullDisable);
   GLboolean ccw = ctx->Polygon.FrontFace == GL_CCW;

   if (gmesa->CurrentTexObj) {
      g |= GM_TextureEnable;
      m->DeltaMode |= DM_TextureEnable;
   }

   if (ctx->Polygon.OffsetFill)
      g |= GM_PolyOffsetFillEnable;
   if (ctx->Polygon.OffsetPoint)
      g |= GM_PolyOffsetPointEnable;
   if (ctx->Polygon.OffsetLine)
      g |= GM_PolyOffsetLineEnable;

   /* Rendering top to bottom inverts the winding */
   if (_mesa_is_winsys_fbo(ctx->DrawBuffer))
      ccw = !ccw;
   g |= ccw ? GM_FrontFaceCCW : GM_FrontFaceCW;

   switch (ctx->Polygon.CullFaceMode) {
   case GL_FRONT:
      g |= GM_PolyCullFront;
      break;
   case GL_BACK:
      g |= GM_PolyCullBack;
      break;
   case GL_FRONT_AND_BACK:
      g |= GM_PolyCullBoth;
      break;
   }
   if (ctx->Polygon.CullFlag)
      g |= GM_PolyCullEnable;

   if (ctx->Light.ShadeModel == GL_FLAT) {
      g |= GM_FlatShading;
      m->ColorDDAMode = ColorDDAEnable | ColorDDAFlat;
   } else {
      g |= GM_GouraudShading;
      m->ColorDDAMode = ColorDDAEnable | ColorDDAGouraud;
   }

   m->GeometryMode = g;
   m->PolygonOffsetBias = ctx->Polygon.OffsetUnits;
   m->PolygonOffsetFactor = ctx->Polygon.OffsetFactor;

   m->AntialiasMode = AntialiasModeDisable;
   m->PointMode = PM_AntialiasQuality_4x4;
   m->LineMode = LM_AntialiasQuality_4x4;
   m->TriangleMode = TM_AntialiasQuality_4x4;

   if (ctx->Line.SmoothFlag) {
      m->AntialiasMode = AntialiasModeEnable;
      m->LineMode |= LM_AntialiasEnable;
   }
   if (ctx->Point.SmoothFlag) {
      m->AntialiasMode = AntialiasModeEnable;
      m->PointMode |= PM_AntialiasEnable;
   }
   if (ctx->Polygon.SmoothFlag) {
      m->AntialiasMode = AntialiasModeEnable;
      m->TriangleMode |= TM_AntialiasEnable;
   }

   if (ctx->Line.StippleFlag)
      m->LineMode |= LM_StippleEnable;
   m->LineMode |= ((GLuint)(ctx->Line.StippleFactor - 1) << 1) |
		  ((GLuint)ctx->Line.StipplePattern << 10);

   m->LineWidth = (GLuint) ctx->Line.Width;
   m->AAlineWidth = ctx->Line.Width;
   m->LineWidthOffset = (GLuint) (ctx->Line.Width - 1) / 2;
   m->PointSize = (GLuint) ctx->Point.Size;
   m->AApointSize = ctx->Point.Size;

   m->AreaStippleMode = ctx->Polygon.StippleFlag ? AreaStippleModeEnable
						 : AreaStippleModeDisable;
}

/* =============================================================
 * Color masks, dithering and logic ops
 */

static void gammaUpdateMasks( struct gl_context *ctx,
			      struct gamma_hw_modes *m )
{
   m->FBHardwareWriteMask =
      gammaPackColor( GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 0) ? 0xff : 0,
		      GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 1) ? 0xff : 0,
		      GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 2) ? 0xff : 0,
		      GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 3) ? 0xff : 0 );

   m->DitherMode = DitherModeEnable | DM_ColorOrder_RGB | DM_ColorFmt_8888;
   if (ctx->Color.DitherFlag)
      m->DitherMode |= DM_DitherEnable;

   if (ctx->Color.ColorLogicOpEnabled)
      m->LogicalOpMode = ((ctx->Color._LogicOp & 0xf) << 1) |
			 LogicalOpModeEnable;
   else
      m->LogicalOpMode = LogicalOpModeDisable;
}

/* =============================================================
 * Scissor and viewport, buffers are stored top to bottom
 */

static void gammaUpdateClipping( struct gl_context *ctx,
				 struct gamma_hw_modes *m )
{
   const struct gl_framebuffer *fb = ctx->DrawBuffer;
   GLint x1 = fb->_Xmin, x2 = fb->_Xmax;
   GLint y1 = fb->Height - fb->_Ymax, y2 = fb->Height - fb->_Ymin;

   m->ScissorMinXY = MAX2(x1, 0) | (MAX2(y1, 0) << 16);
   m->ScissorMaxXY = MAX2(x2, 0) | (MAX2(y2, 0) << 16);
   m->ScissorMode = ctx->Scissor.EnableFlags ? UserScissorEnable
					     : UserScissorDisable;
}

static void gammaUpdateViewport( struct gl_context *ctx )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);
   float scale[3], translate[3];

   _mesa_get_viewport_xform(ctx, 0, scale, translate);

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      scale[1] = -scale[1];
      translate[1] = ctx->DrawBuffer->Height - translate[1];
   }

   if (memcmp(scale, gmesa->ViewportScale, sizeof(scale)) ||
       memcmp(translate, gmesa->ViewportOffset, sizeof(translate))) {
      memcpy(gmesa->ViewportScale, scale, sizeof(scale));
      memcpy(gmesa->ViewportOffset, translate, sizeof(translate));
      gmesa->dirty |= GAMMA_UPLOAD_VIEWPORT;
   }
}

/* The area stipple rows follow the hardware y, GL counts from the bottom */
static void gammaUpdateStipple( struct gl_context *ctx )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);
   const GLuint h = ctx->DrawBuffer->Height;
   uint32_t stipple[32];
   unsigned i;

   for (i = 0; i < 32; i++)
      stipple[i] = ctx->PolygonStipple[(h - 1 - i) & 31];

   if (memcmp(stipple, gmesa->AreaStipple, sizeof(stipple))) {
      memcpy(gmesa->AreaStipple, stipple, sizeof(stipple));
      gmesa->dirty |= GAMMA_UPLOAD_STIPPLE;
   }
}

/* =============================================================
 * Render target
 */

void gammaUpdateDrawBuffer( struct gl_context *ctx )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct gamma_renderbuffer *rb = NULL, *drb = NULL;
   GLboolean fallback = GL_FALSE;

   FLUSH_BATCH( gmesa );

   if (!_mesa_is_winsys_fbo(fb) || fb->_NumColorDrawBuffers != 1) {
      fallback = GL_TRUE;
   } else {
      switch (fb->_ColorDrawBufferIndexes[0]) {
      case BUFFER_FRONT_LEFT:
      case BUFFER_BACK_LEFT:
	 rb = gamma_renderbuffer(fb->_ColorDrawBuffers[0]);
	 break;
      default:
	 fallback = GL_TRUE;
	 break;
      }
   }

   if (rb && (!rb->bo || rb->cpp != 4 || !gammaPitchSupported(rb->hw_pitch) ||
	      fb->Width > rb->hw_pitch || fb->Height > 4096))
      fallback = GL_TRUE;

   if (fallback)
      rb = NULL;
   else
      drb = ((struct gamma_framebuffer *) fb)->depth_rb;

   if (drb && (!drb->bo || drb->hw_pitch != rb->hw_pitch))
      drb = NULL;

   if (rb != gmesa->draw_rb || drb != gmesa->depth_rb)
      gmesa->dirty |= GAMMA_UPLOAD_TARGET;

   gmesa->draw_rb = rb;
   gmesa->depth_rb = drb;

   FALLBACK( gmesa, GAMMA_FALLBACK_TARGET, fallback );
}

/* =============================================================
 * State validation
 */

static void gammaUpdateHwState( struct gl_context *ctx )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);
   struct gamma_hw_modes m;
   GLuint begin;
   GLboolean blend_ok, sw_depth;

   memset(&m, 0, sizeof(m));

   /* A software depth buffer can only be used by the software rasterizer */
   sw_depth = ctx->DrawBuffer->Visual.depthBits && !gmesa->depth_rb;
   FALLBACK( gmesa, GAMMA_FALLBACK_DEPTH, sw_depth && ctx->Depth.Test );
   FALLBACK( gmesa, GAMMA_FALLBACK_STENCIL, _mesa_stencil_is_enabled(ctx) );
   FALLBACK( gmesa, GAMMA_FALLBACK_FOG, ctx->Fog.Enabled );

   blend_ok = gammaUpdateAlphaMode( ctx, &m );
   FALLBACK( gmesa, GAMMA_FALLBACK_BLEND, !blend_ok );

   gammaUpdateZMode( ctx, &m, gmesa->depth_rb != NULL );
   gammaUpdateGeometry( ctx, &m );
   gammaUpdateMasks( ctx, &m );
   gammaUpdateClipping( ctx, &m );

   if (memcmp(&m, &gmesa->modes, sizeof(m))) {
      gmesa->modes = m;
      gmesa->dirty |= GAMMA_UPLOAD_MODES;
   }

   gammaUpdateViewport( ctx );
   gammaUpdateStipple( ctx );

   begin = B_SubPixelCorrectEnable;
   if (ctx->Line.SmoothFlag || ctx->Polygon.SmoothFlag ||
       ctx->Point.SmoothFlag)
      begin |= B_AntiAliasEnable;
   if (gmesa->CurrentTexObj)
      begin |= B_TextureEnable;
   if (ctx->Line.StippleFlag)
      begin |= B_LineStippleEnable;
   if (ctx->Polygon.StippleFlag)
      begin |= B_AreaStippleEnable;
   gmesa->Begin = begin;
}

/* The front buffer is fetched from the window system on first use */
static void gammaDDDrawBuffer( struct gl_context *ctx )
{
   __DRIcontext *driContext = GAMMA_CONTEXT(ctx)->driContext;

   if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer) &&
       driContext->driDrawablePriv)
      gamma_update_renderbuffers( driContext, driContext->driDrawablePriv );
}

static void gammaDDReadBuffer( struct gl_context *ctx, GLenum mode )
{
   __DRIcontext *driContext = GAMMA_CONTEXT(ctx)->driContext;

   if (_mesa_is_front_buffer_reading(ctx->ReadBuffer) &&
       driContext->driReadablePriv)
      gamma_update_renderbuffers( driContext, driContext->driReadablePriv );
}

void gammaValidateState( struct gl_context *ctx )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);
   GLuint new_state = gmesa->NewGLState;

   FLUSH_BATCH( gmesa );

   if (new_state & _NEW_BUFFERS)
      gammaUpdateDrawBuffer( ctx );

   if (new_state & (_NEW_TEXTURE_OBJECT | _NEW_TEXTURE_STATE))
      gammaUpdateTextureState( ctx );

   gammaUpdateHwState( ctx );
   gammaChooseRenderState( ctx );

   gmesa->NewGLState = 0;
}

/* =============================================================
 * State emission
 */

static GLboolean gammaEmitTarget( gammaContextPtr gmesa )
{
   struct gl_framebuffer *fb = gmesa->glCtx.DrawBuffer;
   struct gamma_renderbuffer *rb = gmesa->draw_rb;
   struct gamma_renderbuffer *drb = gmesa->depth_rb;
   struct drm_glint_pkt_target *t;

   t = (struct drm_glint_pkt_target *)
      gamma_cmdbuf_packet( &gmesa->cmdbuf, GLINT_PKT_TARGET, sizeof(*t) / 4 );
   if (!t)
      return GL_FALSE;

   t->color_bo = gamma_cmdbuf_add_bo( &gmesa->cmdbuf, rb->bo,
				      GLINT_SUBMIT_BO_WRITE );
   t->color_offset = 0;
   if (drb) {
      t->depth_bo = gamma_cmdbuf_add_bo( &gmesa->cmdbuf, drb->bo,
					 GLINT_SUBMIT_BO_READ |
					 GLINT_SUBMIT_BO_WRITE );
   } else {
      t->depth_bo = GLINT_NO_BO;
   }
   t->depth_offset = 0;
   t->pitch = rb->hw_pitch;
   t->width = fb->Width;
   t->height = fb->Height;
   t->cpp = rb->cpp;
   return GL_TRUE;
}

static GLboolean gammaEmitModes( gammaContextPtr gmesa )
{
   const struct gamma_hw_modes *m = &gmesa->modes;
   uint32_t *p;

   p = gamma_cmdbuf_regs_begin( &gmesa->cmdbuf, 2 * 34 );
   if (!p)
      return GL_FALSE;

   OUT(p, AlphaTestMode, m->AlphaTestMode);
   OUT(p, AlphaBlendMode, m->AlphaBlendMode);
   OUT(p, FBReadMode, m->FBReadMode);
   OUT(p, DitherMode, m->DitherMode);
   OUT(p, LogicalOpMode, m->LogicalOpMode);
   OUT(p, FBHardwareWriteMask, m->FBHardwareWriteMask);
   OUT(p, FBWriteMode, FBWriteModeEnable);
   OUT(p, LBWriteMode, m->LBWriteMode);
   OUT(p, LBReadMode, m->LBReadMode);
   if (m->LBReadFormat) {
      OUT(p, LBReadFormat, m->LBReadFormat);
      OUT(p, LBWriteFormat, m->LBReadFormat);
   }
   OUT(p, GLINTWindow, WindowDisable);
   OUT(p, DepthMode, m->DepthMode);
   OUT(p, DeltaMode, m->DeltaMode);
   OUT(p, ColorDDAMode, m->ColorDDAMode);
   OUT(p, GeometryMode, m->GeometryMode);
   OUT(p, AntialiasMode, m->AntialiasMode);
   OUT(p, PointMode, m->PointMode);
   OUT(p, LineMode, m->LineMode);
   OUT(p, LineStippleMode, m->LineMode);
   OUT(p, TriangleMode, m->TriangleMode);
   OUT(p, LineWidth, m->LineWidth);
   OUTF(p, AAlineWidth, m->AAlineWidth);
   OUT(p, LineWidthOffset, m->LineWidthOffset);
   OUT(p, PointSize, m->PointSize);
   OUTF(p, AApointSize, m->AApointSize);
   OUTF(p, PolygonOffsetBias, m->PolygonOffsetBias);
   OUTF(p, PolygonOffsetFactor, m->PolygonOffsetFactor);
   OUT(p, AreaStippleMode, m->AreaStippleMode);
   OUT(p, ScissorMinXY, m->ScissorMinXY);
   OUT(p, ScissorMaxXY, m->ScissorMaxXY);
   OUT(p, ScissorMode, m->ScissorMode);
   gamma_cmdbuf_regs_end( &gmesa->cmdbuf, p );
   return GL_TRUE;
}

static GLboolean gammaEmitViewport( gammaContextPtr gmesa )
{
   uint32_t *p = gamma_cmdbuf_regs_begin( &gmesa->cmdbuf, 2 * 6 );

   if (!p)
      return GL_FALSE;
   OUTF(p, ViewPortOffsetX, gmesa->ViewportOffset[0]);
   OUTF(p, ViewPortOffsetY, gmesa->ViewportOffset[1]);
   OUTF(p, ViewPortOffsetZ, gmesa->ViewportOffset[2]);
   OUTF(p, ViewPortScaleX, gmesa->ViewportScale[0]);
   OUTF(p, ViewPortScaleY, gmesa->ViewportScale[1]);
   OUTF(p, ViewPortScaleZ, gmesa->ViewportScale[2]);
   gamma_cmdbuf_regs_end( &gmesa->cmdbuf, p );
   return GL_TRUE;
}

static GLboolean gammaEmitStipple( gammaContextPtr gmesa )
{
   uint32_t *p = gamma_cmdbuf_regs_begin( &gmesa->cmdbuf, 2 * 32 );
   unsigned i;

   if (!p)
      return GL_FALSE;
   for (i = 0; i < 32; i++)
      p = gamma_out( p, GlintAreaStipplePattern0Tag + i, gmesa->AreaStipple[i] );
   gamma_cmdbuf_regs_end( &gmesa->cmdbuf, p );
   return GL_TRUE;
}

static GLboolean gammaEmitTexture( gammaContextPtr gmesa )
{
   gammaTextureObjectPtr t = gmesa->CurrentTexObj;
   struct drm_glint_pkt_texture *tex;
   uint32_t *p;
   GLint i;

   tex = (struct drm_glint_pkt_texture *)
      gamma_cmdbuf_packet( &gmesa->cmdbuf, GLINT_PKT_TEXTURE,
			   sizeof(*tex) / 4 );
   if (!tex)
      return GL_FALSE;
   memset(tex, 0, sizeof(*tex));

   if (!t || !t->bo) {
      tex->bo = GLINT_NO_BO;
      tex->num_levels = 1;
      p = gamma_cmdbuf_regs_begin( &gmesa->cmdbuf, 2 * 3 );
      if (!p)
	 return GL_FALSE;
      OUT(p, TextureAddressMode, TextureAddressModeDisable);
      OUT(p, TextureFilterMode, TextureFilterModeDisable);
      OUT(p, TextureColorMode, TextureColorModeDisable);
      gamma_cmdbuf_regs_end( &gmesa->cmdbuf, p );
      return GL_TRUE;
   }

   tex->bo = gamma_cmdbuf_add_bo( &gmesa->cmdbuf, t->bo, GLINT_SUBMIT_BO_READ );
   tex->read_mode = t->TextureReadMode;
   tex->num_levels = t->lastLevel - t->firstLevel + 1;
   for (i = 0; i < (GLint) tex->num_levels; i++)
      tex->offset[i] = t->offsets[i];

   p = gamma_cmdbuf_regs_begin( &gmesa->cmdbuf, 2 * 7 );
   if (!p)
      return GL_FALSE;
   OUT(p, TextureAddressMode, t->TextureAddressMode);
   OUT(p, TextureColorMode, t->TextureColorMode);
   OUT(p, TextureFilterMode, t->TextureFilterMode);
   OUT(p, TextureFormat, t->TextureFormat);
   OUT(p, GLINTBorderColor, t->TextureBorderColor);
   OUT(p, TextureEnvColor, gmesa->TextureEnvColor);
   OUT(p, TextureCacheControl, TCC_Enable | TCC_Invalidate);
   gamma_cmdbuf_regs_end( &gmesa->cmdbuf, p );
   return GL_TRUE;
}

/* Upper bound of the dwords emitted by gammaEmitState() */
#define GAMMA_STATE_DWORDS	(GAMMA_BASELINE_DWORDS + 2 * 34 + 2 * 6 + \
				 2 * 32 + 2 * 7 + 32 + 16)

/**
 * Emit the dirty state ahead of ndw dwords of primitives, submitting the
 * batch first if it would exceed its limits.  Returns GL_FALSE without a
 * hardware render target.
 */
GLboolean gammaEmitState( gammaContextPtr gmesa, unsigned ndw )
{
   const gammaScreenRec *screen = gmesa->gammaScreen;
   struct gamma_cmdbuf *cb = &gmesa->cmdbuf;
   struct gamma_renderbuffer *rb = gmesa->draw_rb;
   const uint64_t fb_limit = screen->fb_avail * GAMMA_BATCH_FB_PERCENT / 100;

   if (!rb || !rb->bo)
      return GL_FALSE;

   /* Another context may have released the texture storage */
   if (gmesa->CurrentTexObj &&
       (!gmesa->CurrentTexObj->bo || gmesa->CurrentTexObj->dirty)) {
      gammaUploadTexImages( gmesa, gmesa->CurrentTexObj );
      gmesa->dirty |= GAMMA_UPLOAD_TEX0;
   }

   if (cb->used + GAMMA_STATE_DWORDS + ndw > GAMMA_CMDBUF_FLUSH_DWORDS ||
       (!gamma_cmdbuf_references( cb, rb->bo ) &&
	cb->fb_size + rb->bo->size > fb_limit))
      gammaSubmit( gmesa );

   if (GAMMA_DEBUG & DEBUG_VERBOSE_MSG)
      fprintf(stderr, "%s: dirty 0x%x\n", __func__, gmesa->dirty);

   if ((gmesa->dirty & GAMMA_UPLOAD_TARGET) && !gammaEmitTarget( gmesa ))
      return GL_FALSE;
   if ((gmesa->dirty & GAMMA_UPLOAD_BASE) && !gammaEmitBaseline( gmesa ))
      return GL_FALSE;
   if ((gmesa->dirty & GAMMA_UPLOAD_MODES) && !gammaEmitModes( gmesa ))
      return GL_FALSE;
   if ((gmesa->dirty & GAMMA_UPLOAD_VIEWPORT) && !gammaEmitViewport( gmesa ))
      return GL_FALSE;
   if ((gmesa->dirty & GAMMA_UPLOAD_STIPPLE) && !gammaEmitStipple( gmesa ))
      return GL_FALSE;
   if ((gmesa->dirty & GAMMA_UPLOAD_TEX0) && !gammaEmitTexture( gmesa ))
      return GL_FALSE;

   gmesa->dirty = 0;
   return GL_TRUE;
}

/* =============================================================
 * Driver callbacks
 */

static void gammaDDInvalidateState( struct gl_context *ctx )
{
   GLuint new_state = ctx->NewState;

   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);

   _swrast_InvalidateState( ctx, new_state );
   _swsetup_InvalidateState( ctx, new_state );
   _tnl_InvalidateState( ctx, new_state );
   GAMMA_CONTEXT(ctx)->NewGLState |= new_state;
}

static void gammaRenderMode( struct gl_context *ctx, GLenum mode )
{
   FALLBACK( GAMMA_CONTEXT(ctx), GAMMA_FALLBACK_RENDERMODE, mode != GL_RENDER );
}

static void gammaRunPipeline( struct gl_context *ctx )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);

   gammaPrepareRender( gmesa );

   if (gmesa->NewGLState)
      gammaValidateState( ctx );

   _tnl_run_pipeline( ctx );
}

void gammaDDInitStateFuncs( struct gl_context *ctx )
{
   ctx->Driver.UpdateState = gammaDDInvalidateState;
   ctx->Driver.DrawBuffer = gammaDDDrawBuffer;
   ctx->Driver.ReadBuffer = gammaDDReadBuffer;
   ctx->Driver.RenderMode = gammaRenderMode;

   TNL_CONTEXT(ctx)->Driver.RunPipeline = gammaRunPipeline;
}
