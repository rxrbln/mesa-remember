/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */

#include <stdio.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/macros.h"
#include "main/dd.h"
#include "main/colormac.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "main/state.h"
#include "main/viewport.h"
#include "swrast/swrast.h"
#include "tnl/tnl.h"
#include "tnl/t_pipeline.h"
#include "vbo/vbo.h"
#include "swrast_setup/swrast_setup.h"

#include "i810context.h"
#include "i810state.h"
#include "i810tex.h"
#include "i810tris.h"
#include "i810vb.h"
#include "i810ioctl.h"


static void i810AlphaFunc(struct gl_context *ctx, GLenum func, GLfloat ref)
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);
   GLuint a = (ZA_UPDATE_ALPHAFUNC|ZA_UPDATE_ALPHAREF);
   GLubyte refByte;

   CLAMPED_FLOAT_TO_UBYTE(refByte, ctx->Color.AlphaRef);

   switch (ctx->Color.AlphaFunc) {
   case GL_NEVER:    a |= ZA_ALPHA_NEVER;    break;
   case GL_LESS:     a |= ZA_ALPHA_LESS;     break;
   case GL_GEQUAL:   a |= ZA_ALPHA_GEQUAL;   break;
   case GL_LEQUAL:   a |= ZA_ALPHA_LEQUAL;   break;
   case GL_GREATER:  a |= ZA_ALPHA_GREATER;  break;
   case GL_NOTEQUAL: a |= ZA_ALPHA_NOTEQUAL; break;
   case GL_EQUAL:    a |= ZA_ALPHA_EQUAL;    break;
   case GL_ALWAYS:   a |= ZA_ALPHA_ALWAYS;   break;
   default: return;
   }

   /* The low reference bits are reserved */
   a |= ((refByte & ~ZA_ALPHAREF_RESERVED) << ZA_ALPHAREF_SHIFT);

   I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
   imesa->Setup[I810_CTXREG_ZA] &= ~(ZA_ALPHA_MASK|ZA_ALPHAREF_MASK);
   imesa->Setup[I810_CTXREG_ZA] |= a;
}

static void i810BlendEquationSeparate(struct gl_context *ctx,
				      GLenum modeRGB, GLenum modeA)
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);

   /* Can only do GL_ADD equation in hardware */
   FALLBACK( imesa, I810_FALLBACK_BLEND_EQ,
	     ctx->Color.Blend[0].EquationRGB != GL_FUNC_ADD ||
	     ctx->Color.Blend[0].EquationA != GL_FUNC_ADD );

   /* BlendEquation sets ColorLogicOpEnabled in an unexpected
    * manner.
    */
   FALLBACK( imesa, I810_FALLBACK_LOGICOP,
	     (ctx->Color.ColorLogicOpEnabled &&
	      ctx->Color.LogicOp != GL_COPY));
}

static void i810BlendFuncSeparate( struct gl_context *ctx, GLenum sfactorRGB,
				   GLenum dfactorRGB, GLenum sfactorA,
				   GLenum dfactorA )
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);
   GLuint a = SDM_UPDATE_SRC_BLEND | SDM_UPDATE_DST_BLEND;
   GLboolean fallback = GL_FALSE;

   switch (ctx->Color.Blend[0].SrcRGB) {
   case GL_ZERO:                a |= SDM_SRC_ZERO; break;
   case GL_ONE:                 a |= SDM_SRC_ONE; break;
   case GL_SRC_COLOR:           a |= SDM_SRC_SRC_COLOR; break;
   case GL_ONE_MINUS_SRC_COLOR: a |= SDM_SRC_INV_SRC_COLOR; break;
   case GL_SRC_ALPHA:           a |= SDM_SRC_SRC_ALPHA; break;
   case GL_ONE_MINUS_SRC_ALPHA: a |= SDM_SRC_INV_SRC_ALPHA; break;
   case GL_DST_ALPHA:           a |= SDM_SRC_ONE; break;
   case GL_ONE_MINUS_DST_ALPHA: a |= SDM_SRC_ZERO; break;
   case GL_DST_COLOR:           a |= SDM_SRC_DST_COLOR; break;
   case GL_ONE_MINUS_DST_COLOR: a |= SDM_SRC_INV_DST_COLOR; break;

   /* (f, f, f, 1), f = min(As, 1 - Ad) = min(As, 1 - 1) = 0
    * So (f, f, f, 1) = (0, 0, 0, 1).  Since there is no destination alpha and
    * the only supported alpha operation is GL_FUNC_ADD, the result modulating
    * the source alpha with the alpha factor is largely irrelevant.
    */
   case GL_SRC_ALPHA_SATURATE:  a |= SDM_SRC_ZERO; break;

   default:
      fallback = GL_TRUE;
      break;
   }

   switch (ctx->Color.Blend[0].DstRGB) {
   case GL_ZERO:                a |= SDM_DST_ZERO; break;
   case GL_ONE:                 a |= SDM_DST_ONE; break;
   case GL_SRC_COLOR:           a |= SDM_DST_SRC_COLOR; break;
   case GL_ONE_MINUS_SRC_COLOR: a |= SDM_DST_INV_SRC_COLOR; break;
   case GL_SRC_ALPHA:           a |= SDM_DST_SRC_ALPHA; break;
   case GL_ONE_MINUS_SRC_ALPHA: a |= SDM_DST_INV_SRC_ALPHA; break;
   case GL_DST_ALPHA:           a |= SDM_DST_ONE; break;
   case GL_ONE_MINUS_DST_ALPHA: a |= SDM_DST_ZERO; break;
   case GL_DST_COLOR:           a |= SDM_DST_DST_COLOR; break;
   case GL_ONE_MINUS_DST_COLOR: a |= SDM_DST_INV_DST_COLOR; break;

   default:
      fallback = GL_TRUE;
      break;
   }

   FALLBACK( imesa, I810_FALLBACK_BLEND_FUNC, fallback);
   if (!fallback) {
      I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
      imesa->Setup[I810_CTXREG_SDM] &= ~(SDM_SRC_MASK|SDM_DST_MASK);
      imesa->Setup[I810_CTXREG_SDM] |= a;
   }
}



static void i810DepthFunc(struct gl_context *ctx, GLenum func)
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);
   int zmode;

   switch (ctx->Depth.Func) {
   case GL_NEVER: zmode = LCS_Z_NEVER; break;
   case GL_ALWAYS: zmode = LCS_Z_ALWAYS; break;
   case GL_LESS: zmode = LCS_Z_LESS; break;
   case GL_LEQUAL: zmode = LCS_Z_LEQUAL; break;
   case GL_EQUAL: zmode = LCS_Z_EQUAL; break;
   case GL_GREATER: zmode = LCS_Z_GREATER; break;
   case GL_GEQUAL: zmode = LCS_Z_GEQUAL; break;
   case GL_NOTEQUAL: zmode = LCS_Z_NOTEQUAL; break;
   default: return;
   }

   I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
   imesa->Setup[I810_CTXREG_LCS] &= ~LCS_Z_MASK;
   imesa->Setup[I810_CTXREG_LCS] |= zmode;
}

static void i810DepthMask(struct gl_context *ctx, GLboolean flag)
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);
   I810_STATECHANGE(imesa, I810_UPLOAD_CTX);

   if (ctx->Depth.Mask)
      imesa->Setup[I810_CTXREG_B2] |= B2_ZB_WRITE_ENABLE;
   else
      imesa->Setup[I810_CTXREG_B2] &= ~B2_ZB_WRITE_ENABLE;
}


/* =============================================================
 * Polygon stipple
 *
 * The i810 supports a 4x4 stipple natively, GL wants 32x32.
 * Fortunately stipple is usually a repeating pattern.
 */
static void i810PolygonStipple( struct gl_context *ctx, const GLubyte *mask )
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);
   const GLubyte *m = mask;
   GLubyte p[4];
   int i,j,k;
   int active = (ctx->Polygon.StippleFlag &&
		 imesa->reduced_primitive == GL_TRIANGLES);
   GLuint newMask;

   if (active) {
      I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
      imesa->Setup[I810_CTXREG_ST1] &= ~ST1_ENABLE;
   }

   p[0] = mask[12] & 0xf; p[0] |= p[0] << 4;
   p[1] = mask[8] & 0xf; p[1] |= p[1] << 4;
   p[2] = mask[4] & 0xf; p[2] |= p[2] << 4;
   p[3] = mask[0] & 0xf; p[3] |= p[3] << 4;

   for (k = 0 ; k < 8 ; k++)
      for (j = 0 ; j < 4; j++)
	 for (i = 0 ; i < 4 ; i++)
	    if (*m++ != p[j]) {
	       imesa->stipple_in_hw = 0;
	       return;
	    }

   newMask = ((p[0] & 0xf) << 0) |
             ((p[1] & 0xf) << 4) |
             ((p[2] & 0xf) << 8) |
             ((p[3] & 0xf) << 12);

   if (newMask == 0xffff) {
      /* this is needed to make conform pass */
      imesa->stipple_in_hw = 0;
      return;
   }

   imesa->Setup[I810_CTXREG_ST1] &= ~0xffff;
   imesa->Setup[I810_CTXREG_ST1] |= newMask;
   imesa->stipple_in_hw = 1;

   if (active)
      imesa->Setup[I810_CTXREG_ST1] |= ST1_ENABLE;
}



/* =============================================================
 * Hardware clipping
 */

/* Clip rectangle in buffer coordinates: the drawable intersected with
 * the scissor rectangle.
 */
static void i810UpdateClipping( struct gl_context *ctx )
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);
   const struct gl_framebuffer *fb = ctx->DrawBuffer;
   int x1 = fb->_Xmin;
   int x2 = fb->_Xmax;
   int y1 = fb->_Ymin;
   int y2 = fb->_Ymax;

   if (_mesa_is_winsys_fbo(fb)) {
      y1 = fb->Height - fb->_Ymax;
      y2 = fb->Height - fb->_Ymin;
   }

   imesa->clip.x1 = MAX2(x1, 0);
   imesa->clip.y1 = MAX2(y1, 0);
   imesa->clip.x2 = MAX2(x2, 0);
   imesa->clip.y2 = MAX2(y2, 0);
   imesa->scissor = ctx->Scissor.EnableFlags != 0;

   imesa->dirty |= I810_UPLOAD_CLIPRECTS;
}

static void i810Scissor( struct gl_context *ctx )
{
   if (ctx->Scissor.EnableFlags) {
      FLUSH_BATCH( I810_CONTEXT(ctx) );	/* don't pipeline cliprect changes */
      _mesa_update_draw_buffer_bounds( ctx, ctx->DrawBuffer );
      i810UpdateClipping( ctx );
   }
}


static void i810LogicOp( struct gl_context *ctx, enum gl_logicop_mode opcode )
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);
   FALLBACK( imesa, I810_FALLBACK_LOGICOP,
	     (ctx->Color.ColorLogicOpEnabled && opcode != COLOR_LOGICOP_COPY) );
}

/* Fallback to swrast for select and feedback.
 */
static void i810RenderMode( struct gl_context *ctx, GLenum mode )
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);
   FALLBACK( imesa, I810_FALLBACK_RENDERMODE, (mode != GL_RENDER) );
}


/* Render targets of the kernel: 16 bpp with a pitch of 512 to 4096 bytes
 * shared with the depth buffer, see drm_i810_pkt_dest.
 */
static GLboolean i810RenderTargetOk( const struct i810_renderbuffer *rb )
{
   return rb->bo && rb->cpp == 2 &&
	  (rb->pitch == 512 || rb->pitch == 1024 ||
	   rb->pitch == 2048 || rb->pitch == 4096) &&
	  rb->base.Base.Width * rb->cpp <= rb->pitch &&
	  rb->base.Base.Width <= 2048 && rb->base.Base.Height <= 2048;
}

/* Select the render target, falling back to software for buffers the
 * hardware can not render to.
 */
void i810UpdateDrawBuffer( struct gl_context *ctx )
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct i810_renderbuffer *rb = NULL;
   struct i810_renderbuffer *drb = NULL;
   GLboolean fallback = GL_FALSE;

   FLUSH_BATCH( imesa );

   if (!_mesa_is_winsys_fbo(fb) || fb->_NumColorDrawBuffers != 1) {
      /* GL_NONE or GL_FRONT_AND_BACK or user framebuffer objects */
      fallback = GL_TRUE;
   } else {
      switch (fb->_ColorDrawBufferIndexes[0]) {
      case BUFFER_FRONT_LEFT:
      case BUFFER_BACK_LEFT:
	 rb = i810_renderbuffer(fb->_ColorDrawBuffers[0]);
	 break;
      default:
	 fallback = GL_TRUE;
	 break;
      }
   }

   if (rb && !i810RenderTargetOk(rb))
      fallback = GL_TRUE;

   if (rb && !fallback && fb->Visual.depthBits) {
      drb = ((struct i810_framebuffer *) fb)->depth_rb;
      if (!drb || !drb->bo || drb->pitch != rb->pitch)
	 fallback = GL_TRUE;
   }

   if (fallback) {
      rb = NULL;
      drb = NULL;
   }

   if (rb != imesa->draw_rb || drb != imesa->depth_rb)
      imesa->dirty |= I810_UPLOAD_ALL;

   imesa->draw_rb = rb;
   imesa->depth_rb = drb;

   i810UpdateClipping( ctx );
   i810CalcViewport( ctx );

   FALLBACK( imesa, I810_FALLBACK_DRAW_BUFFER, fallback );
}

/* The front buffer is fetched from the window system on first use */
static void i810DrawBuffer( struct gl_context *ctx )
{
   __DRIcontext *driContext = I810_CONTEXT(ctx)->driContext;

   if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer) &&
       driContext->driDrawablePriv)
      i810_update_renderbuffers( driContext, driContext->driDrawablePriv );

   i810UpdateDrawBuffer( ctx );
}

static void i810ReadBuffer( struct gl_context *ctx, GLenum mode )
{
   __DRIcontext *driContext = I810_CONTEXT(ctx)->driContext;

   if (_mesa_is_front_buffer_reading(ctx->ReadBuffer) &&
       driContext->driReadablePriv)
      i810_update_renderbuffers( driContext, driContext->driReadablePriv );
}


/* =============================================================
 * Culling - the i810 isn't quite as clean here as the rest of
 *           its interfaces, but it's not bad.
 */
static void i810CullFaceFrontFace(struct gl_context *ctx, GLenum unused)
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);
   GLuint mode = LCS_CULL_BOTH;

   if (ctx->Polygon.CullFaceMode != GL_FRONT_AND_BACK) {
      mode = LCS_CULL_CW;
      if (ctx->Polygon.CullFaceMode == GL_FRONT)
	 mode ^= (LCS_CULL_CW ^ LCS_CULL_CCW);
      if (ctx->Polygon.FrontFace != GL_CCW)
	 mode ^= (LCS_CULL_CW ^ LCS_CULL_CCW);
   }

   imesa->LcsCullMode = mode;

   if (ctx->Polygon.CullFlag)
   {
      I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
      imesa->Setup[I810_CTXREG_LCS] &= ~LCS_CULL_MASK;
      imesa->Setup[I810_CTXREG_LCS] |= mode;
   }
}


static void i810LineWidth( struct gl_context *ctx, GLfloat widthf )
{
   i810ContextPtr imesa = I810_CONTEXT( ctx );
   /* AA, non-AA limits are same */
   const int width = (int) CLAMP(ctx->Line.Width,
                                 ctx->Const.MinLineWidth,
                                 ctx->Const.MaxLineWidth);

   imesa->LcsLineWidth = 0;
   if (width & 1) imesa->LcsLineWidth |= LCS_LINEWIDTH_1_0;
   if (width & 2) imesa->LcsLineWidth |= LCS_LINEWIDTH_2_0;

   if (imesa->reduced_primitive == GL_LINES) {
      I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
      imesa->Setup[I810_CTXREG_LCS] &= ~LCS_LINEWIDTH_3_0;
      imesa->Setup[I810_CTXREG_LCS] |= imesa->LcsLineWidth;
   }
}

static void i810PointSize( struct gl_context *ctx, GLfloat sz )
{
   i810ContextPtr imesa = I810_CONTEXT( ctx );
   /* AA, non-AA limits are same */
   const int size = (int) CLAMP(ctx->Point.Size,
                                ctx->Const.MinPointSize,
                                ctx->Const.MaxPointSize);

   imesa->LcsPointSize = 0;
   if (size & 1) imesa->LcsPointSize |= LCS_LINEWIDTH_1_0;
   if (size & 2) imesa->LcsPointSize |= LCS_LINEWIDTH_2_0;

   if (imesa->reduced_primitive == GL_POINTS) {
      I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
      imesa->Setup[I810_CTXREG_LCS] &= ~LCS_LINEWIDTH_3_0;
      imesa->Setup[I810_CTXREG_LCS] |= imesa->LcsPointSize;
   }
}

/* =============================================================
 * Color masks
 */

static void i810ColorMask(struct gl_context *ctx,
			  GLboolean r, GLboolean g,
			  GLboolean b, GLboolean a )
{
   i810ContextPtr imesa = I810_CONTEXT( ctx );
   const GLuint rgb = GET_COLORMASK(ctx->Color.ColorMask, 0) & 0x7;
   GLuint tmp = 0;

   if (rgb == 0x7) {
      tmp = imesa->Setup[I810_CTXREG_B2] | B2_FB_WRITE_ENABLE;
      FALLBACK( imesa, I810_FALLBACK_COLORMASK, GL_FALSE );
   } else if (rgb == 0) {
      tmp = imesa->Setup[I810_CTXREG_B2] & ~B2_FB_WRITE_ENABLE;
      FALLBACK( imesa, I810_FALLBACK_COLORMASK, GL_FALSE );
   } else {
      FALLBACK( imesa, I810_FALLBACK_COLORMASK, GL_TRUE );
      return;
   }

   if (tmp != imesa->Setup[I810_CTXREG_B2]) {
      I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
      imesa->Setup[I810_CTXREG_B2] = tmp;
   }
}

/* Seperate specular is not available on the i810, but on the i815.
 */
static void i810LightModelfv(struct gl_context *ctx, GLenum pname,
			     const GLfloat *param)
{
   i810ContextPtr imesa = I810_CONTEXT( ctx );

   if (pname != GL_LIGHT_MODEL_COLOR_CONTROL)
      return;

   if (IS_I815(imesa)) {
      I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
      if (ctx->Light.Model.ColorControl == GL_SEPARATE_SPECULAR_COLOR)
	 imesa->Setup[I810_CTXREG_B1] |= B1_SPEC_ENABLE;
      else
	 imesa->Setup[I810_CTXREG_B1] &= ~B1_SPEC_ENABLE;
   } else {
      FALLBACK( imesa, I810_FALLBACK_SPECULAR,
		(ctx->Light.Enabled &&
		 ctx->Light.Model.ColorControl == GL_SEPARATE_SPECULAR_COLOR));
   }
}

static void i810ShadeModel(struct gl_context *ctx, GLenum mode)
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);
   I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
   if (ctx->Light.ShadeModel == GL_FLAT)
      imesa->Setup[I810_CTXREG_LCS] |= LCS_INTERP_FLAT;
   else
      imesa->Setup[I810_CTXREG_LCS] &= ~LCS_INTERP_FLAT;
}



/* =============================================================
 * Fog
 */
static void i810Fogfv(struct gl_context *ctx, GLenum pname, const GLfloat *param)
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);

   if (pname == GL_FOG_COLOR) {
      GLubyte c[3];
      GLuint color;

      UNCLAMPED_FLOAT_TO_UBYTE(c[0], ctx->Fog.Color[0]);
      UNCLAMPED_FLOAT_TO_UBYTE(c[1], ctx->Fog.Color[1]);
      UNCLAMPED_FLOAT_TO_UBYTE(c[2], ctx->Fog.Color[2]);
      color = (c[0] << FOG_RED_SHIFT) | (c[1] << FOG_GREEN_SHIFT) |
	      (c[2] << FOG_BLUE_SHIFT);

      I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
      imesa->Setup[I810_CTXREG_FOG] = GFX_OP_FOG_COLOR |
				      (color & ~FOG_RESERVED_MASK);
   }
}


/* =============================================================
 */
static void i810Enable(struct gl_context *ctx, GLenum cap, GLboolean state)
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);

   switch(cap) {
   case GL_ALPHA_TEST:
      I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
      imesa->Setup[I810_CTXREG_B1] &= ~B1_ALPHA_TEST_ENABLE;
      if (state)
	 imesa->Setup[I810_CTXREG_B1] |= B1_ALPHA_TEST_ENABLE;
      break;
   case GL_BLEND:
      I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
      imesa->Setup[I810_CTXREG_B1] &= ~B1_BLEND_ENABLE;
      if (state)
	 imesa->Setup[I810_CTXREG_B1] |= B1_BLEND_ENABLE;

      /* For some reason enable(GL_BLEND) affects ColorLogicOpEnabled.
       */
      FALLBACK( imesa, I810_FALLBACK_LOGICOP,
		(ctx->Color.ColorLogicOpEnabled &&
		 ctx->Color.LogicOp != GL_COPY));
      break;
   case GL_DEPTH_TEST:
      I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
      imesa->Setup[I810_CTXREG_B1] &= ~B1_Z_TEST_ENABLE;
      if (state)
	 imesa->Setup[I810_CTXREG_B1] |= B1_Z_TEST_ENABLE;
      break;
   case GL_SCISSOR_TEST:
      FLUSH_BATCH(imesa);	/* don't pipeline cliprect changes */
      i810UpdateClipping( ctx );
      break;
   case GL_POLYGON_STIPPLE:
      if (imesa->stipple_in_hw && imesa->reduced_primitive == GL_TRIANGLES)
      {
	 I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
	 imesa->Setup[I810_CTXREG_ST1] &= ~ST1_ENABLE;
	 if (state)
	    imesa->Setup[I810_CTXREG_ST1] |= ST1_ENABLE;
      }
      break;
   case GL_LINE_SMOOTH:
      /* Need to fatten the lines by .5, or they disappear...
       */
      if (imesa->reduced_primitive == GL_LINES) {
	 I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
	 imesa->Setup[I810_CTXREG_AA] &= ~AA_ENABLE;
	 imesa->Setup[I810_CTXREG_LCS] &= ~LCS_LINEWIDTH_0_5;
	 if (state) {
	    imesa->Setup[I810_CTXREG_AA] |= AA_ENABLE;
	    imesa->Setup[I810_CTXREG_LCS] |= LCS_LINEWIDTH_0_5;
	 }
      }
      break;
   case GL_POINT_SMOOTH:
      if (imesa->reduced_primitive == GL_POINTS) {
	 I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
	 imesa->Setup[I810_CTXREG_AA] &= ~AA_ENABLE;
	 imesa->Setup[I810_CTXREG_LCS] &= ~LCS_LINEWIDTH_0_5;
	 if (state) {
	    imesa->Setup[I810_CTXREG_AA] |= AA_ENABLE;
	    imesa->Setup[I810_CTXREG_LCS] |= LCS_LINEWIDTH_0_5;
	 }
      }
      break;
   case GL_POLYGON_SMOOTH:
      if (imesa->reduced_primitive == GL_TRIANGLES) {
	 I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
	 imesa->Setup[I810_CTXREG_AA] &= ~AA_ENABLE;
	 if (state)
	    imesa->Setup[I810_CTXREG_AA] |= AA_ENABLE;
      }
      break;
   case GL_FOG:
      I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
      imesa->Setup[I810_CTXREG_B1] &= ~B1_FOG_ENABLE;
      if (state)
	 imesa->Setup[I810_CTXREG_B1] |= B1_FOG_ENABLE;
      break;
   case GL_CULL_FACE:
      I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
      imesa->Setup[I810_CTXREG_LCS] &= ~LCS_CULL_MASK;
      if (state)
	 imesa->Setup[I810_CTXREG_LCS] |= imesa->LcsCullMode;
      else
	 imesa->Setup[I810_CTXREG_LCS] |= LCS_CULL_DISABLE;
      break;
   case GL_LIGHTING:
      i810LightModelfv( ctx, GL_LIGHT_MODEL_COLOR_CONTROL, NULL );
      break;
   case GL_COLOR_LOGIC_OP:
      FALLBACK( imesa, I810_FALLBACK_LOGICOP,
		(state && ctx->Color.LogicOp != GL_COPY));
      break;
   case GL_STENCIL_TEST:
      FALLBACK( imesa, I810_FALLBACK_STENCIL, state );
      break;
   default:
      ;
   }
}


/* =============================================================
 * Viewport
 */

void i810CalcViewport( struct gl_context *ctx )
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);
   float scale[3], translate[3];

   _mesa_get_viewport_xform(ctx, 0, scale, translate);

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      scale[1] = -scale[1];
      translate[1] = ctx->DrawBuffer->Height - translate[1];
   }

   /* See also i810_translate_vertex.  The hardware expects depth in [0, 1].
    */
   translate[0] += SUBPIXEL_X;
   translate[1] += SUBPIXEL_Y;

   _math_matrix_viewport(&imesa->ViewportMatrix, scale, translate, 1.0);
}

static void i810Viewport( struct gl_context *ctx )
{
   i810CalcViewport( ctx );
}

static void i810DepthRange( struct gl_context *ctx )
{
   i810CalcViewport( ctx );
}


void i810PrintDirty( const char *msg, GLuint state )
{
   fprintf(stderr, "%s (0x%x): %s%s%s%s%s\n",
	   msg,
	   (unsigned int) state,
	   (state & I810_UPLOAD_TEX0)  ? "upload-tex0, " : "",
	   (state & I810_UPLOAD_TEX1)  ? "upload-tex1, " : "",
	   (state & I810_UPLOAD_CTX)        ? "upload-ctx, " : "",
	   (state & I810_UPLOAD_BUFFERS)    ? "upload-bufs, " : "",
	   (state & I810_UPLOAD_CLIPRECTS)  ? "upload-clip, " : ""
	   );
}


/* =============================================================
 * State emission
 */

/*
 * Emit the dirty state ahead of ndw dwords of vertex data.  Returns
 * GL_FALSE if nothing can be drawn, the vertices are dropped then.
 */
GLboolean i810EmitHwState( i810ContextPtr imesa, unsigned ndw )
{
   struct i810_renderbuffer *rb = imesa->draw_rb;
   struct i810_renderbuffer *drb = imesa->depth_rb;
   i810TextureObjectPtr t[2] = { imesa->CurrentTexObj[0],
				 imesa->CurrentTexObj[1] };
   struct i810_bo *bos[4];
   unsigned nr_bos = 0, extra, i;

   bos[nr_bos++] = rb->bo;
   if (drb)
      bos[nr_bos++] = drb->bo;
   for (i = 0; i < 2; i++) {
      if (t[i] && !t[i]->bo)
	 t[i] = NULL;
      if (t[i])
	 bos[nr_bos++] = t[i]->bo;
   }

   /* Nothing is drawn outside the scissor rectangle */
   if (imesa->clip.x1 >= MIN2(imesa->clip.x2, rb->base.Base.Width) ||
       imesa->clip.y1 >= MIN2(imesa->clip.y2, rb->base.Base.Height))
      return GL_FALSE;

   extra = (1 + sizeof(struct drm_i810_pkt_dest) / 4) +
	   (1 + I810_CTX_SETUP_SIZE + 4) +
	   2 * (1 + sizeof(struct drm_i810_pkt_texture) / 4);

   if (!i810ReserveBatch( imesa, bos, nr_bos, extra + ndw )) {
      fprintf(stderr, "i810: render target and textures exceed the aperture\n");
      return GL_FALSE;
   }

   if (I810_DEBUG & DEBUG_STATE)
      i810PrintDirty( __func__, imesa->dirty );

   if (imesa->dirty & I810_UPLOAD_BUFFERS) {
      struct drm_i810_pkt_dest *d;

      d = (struct drm_i810_pkt_dest *)
	 i810_cmdbuf_packet( &imesa->cmdbuf, I810_PKT_DEST, sizeof(*d) / 4 );
      if (!d)
	 return GL_FALSE;

      d->color_bo = i810_cmdbuf_add_bo( &imesa->cmdbuf, rb->bo,
					I810_SUBMIT_BO_WRITE );
      d->color_offset = 0;
      if (drb) {
	 d->depth_bo = i810_cmdbuf_add_bo( &imesa->cmdbuf, drb->bo,
					   I810_SUBMIT_BO_READ |
					   I810_SUBMIT_BO_WRITE );
      } else {
	 d->depth_bo = I810_NO_BO;
      }
      d->depth_offset = 0;
      d->pitch = rb->pitch;
      d->width = rb->base.Base.Width;
      d->height = rb->base.Base.Height;
      d->format = I810_DEST_RGB565;
      d->dither = 0;
      d->x1 = 0;
      d->y1 = 0;
      d->x2 = rb->base.Base.Width;
      d->y2 = rb->base.Base.Height;
      d->xorg = 0;
      d->yorg = 0;
   }

   if (imesa->dirty & (I810_UPLOAD_CTX | I810_UPLOAD_CLIPRECTS)) {
      const GLuint x2 = MIN2(imesa->clip.x2, rb->base.Base.Width);
      const GLuint y2 = MIN2(imesa->clip.y2, rb->base.Base.Height);
      uint32_t *p;

      p = i810_cmdbuf_packet( &imesa->cmdbuf, I810_PKT_STATE,
			      I810_CTX_SETUP_SIZE + 4 );
      if (!p)
	 return GL_FALSE;

      memcpy( p, imesa->Setup, sizeof(imesa->Setup) );

      /* Depth accesses would hit the color buffer */
      if (!drb) {
	 p[I810_CTXREG_B1] &= ~B1_Z_TEST_ENABLE;
	 p[I810_CTXREG_B2] &= ~B2_ZB_WRITE_ENABLE;
      }

      /* The scissor bounds are inclusive */
      p += I810_CTX_SETUP_SIZE;
      p[0] = GFX_OP_SCISSOR | SC_UPDATE_SCISSOR | SC_ENABLE;
      p[1] = GFX_OP_SCISSOR_INFO;
      p[2] = (imesa->clip.y1 << 16) | imesa->clip.x1;
      p[3] = ((y2 - 1) << 16) | (x2 - 1);
   }

   for (i = 0; i < 2; i++) {
      struct drm_i810_pkt_texture *p;

      if (!t[i] || !(imesa->dirty & I810_UPLOAD_TEX(i)))
	 continue;

      p = (struct drm_i810_pkt_texture *)
	 i810_cmdbuf_packet( &imesa->cmdbuf, I810_PKT_TEXTURE,
			     sizeof(*p) / 4 );
      if (!p)
	 return GL_FALSE;

      p->unit = i;
      p->bo = i810_cmdbuf_add_bo( &imesa->cmdbuf, t[i]->bo,
				  I810_SUBMIT_BO_READ );
      p->offset = 0;
      p->mi1 = imesa->TexSetup[i][I810_TEXREG_MI1];
      p->mi2 = imesa->TexSetup[i][I810_TEXREG_MI2];
      p->mf = imesa->TexSetup[i][I810_TEXREG_MF];
      p->mlc = imesa->TexSetup[i][I810_TEXREG_MLC];
      p->mll = imesa->TexSetup[i][I810_TEXREG_MLL];
      p->mcs = imesa->TexSetup[i][I810_TEXREG_MCS];
   }

   imesa->dirty = 0;

   if (imesa->glCtx.DrawBuffer->_ColorDrawBufferIndexes[0] == BUFFER_FRONT_LEFT)
      imesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

/* =============================================================
 */

void i810InitState( struct gl_context *ctx )
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);

   memset(imesa->Setup, 0, sizeof(imesa->Setup));

   imesa->Setup[I810_CTXREG_VF] = 0;

   imesa->Setup[I810_CTXREG_MT] = (GFX_OP_MAP_TEXELS |
				   MT_UPDATE_TEXEL1_STATE |
				   MT_TEXEL1_COORD1 |
				   MT_TEXEL1_MAP1 |
				   MT_TEXEL1_DISABLE |
				   MT_UPDATE_TEXEL0_STATE |
				   MT_TEXEL0_COORD0 |
				   MT_TEXEL0_MAP0 |
				   MT_TEXEL0_DISABLE);

   imesa->Setup[I810_CTXREG_MC0] = ( GFX_OP_MAP_COLOR_STAGES |
				     MC_STAGE_0 |
				     MC_UPDATE_DEST |
				     MC_DEST_CURRENT |
				     MC_UPDATE_ARG1 |
				     ((MC_ARG_ITERATED_COLOR |
				       MC_ARG_DONT_REPLICATE_ALPHA |
				       MC_ARG_DONT_INVERT) << MC_ARG1_SHIFT) |
				     MC_UPDATE_ARG2 |
				     ((MC_ARG_ONE |
				       MC_ARG_DONT_REPLICATE_ALPHA |
				       MC_ARG_DONT_INVERT) << MC_ARG2_SHIFT) |
				     MC_UPDATE_OP |
				     MC_OP_ARG1 );

   imesa->Setup[I810_CTXREG_MC1] = ( GFX_OP_MAP_COLOR_STAGES |
				     MC_STAGE_1 |
				     MC_UPDATE_DEST |
				     MC_DEST_CURRENT |
				     MC_UPDATE_ARG1 |
				     ((MC_ARG_ONE |
				       MC_ARG_DONT_REPLICATE_ALPHA |
				       MC_ARG_DONT_INVERT) << MC_ARG1_SHIFT) |
				     MC_UPDATE_ARG2 |
				     ((MC_ARG_ONE |
				       MC_ARG_DONT_REPLICATE_ALPHA |
				       MC_ARG_DONT_INVERT) << MC_ARG2_SHIFT) |
				     MC_UPDATE_OP |
				     MC_OP_DISABLE );


   imesa->Setup[I810_CTXREG_MC2] = ( GFX_OP_MAP_COLOR_STAGES |
				     MC_STAGE_2 |
				     MC_UPDATE_DEST |
				     MC_DEST_CURRENT |
				     MC_UPDATE_ARG1 |
				     ((MC_ARG_CURRENT_COLOR |
				       MC_ARG_REPLICATE_ALPHA |
				       MC_ARG_DONT_INVERT) << MC_ARG1_SHIFT) |
				     MC_UPDATE_ARG2 |
				     ((MC_ARG_ONE |
				       MC_ARG_DONT_REPLICATE_ALPHA |
				       MC_ARG_DONT_INVERT) << MC_ARG2_SHIFT) |
				     MC_UPDATE_OP |
				     MC_OP_DISABLE );


   imesa->Setup[I810_CTXREG_MA0] = ( GFX_OP_MAP_ALPHA_STAGES |
				     MA_STAGE_0 |
				     MA_UPDATE_ARG1 |
				     ((MA_ARG_ITERATED_ALPHA |
				       MA_ARG_DONT_INVERT) << MA_ARG1_SHIFT) |
				     MA_UPDATE_ARG2 |
				     ((MA_ARG_CURRENT_ALPHA |
				       MA_ARG_DONT_INVERT) << MA_ARG2_SHIFT) |
				     MA_UPDATE_OP |
				     MA_OP_ARG1 );


   imesa->Setup[I810_CTXREG_MA1] = ( GFX_OP_MAP_ALPHA_STAGES |
				     MA_STAGE_1 |
				     MA_UPDATE_ARG1 |
				     ((MA_ARG_CURRENT_ALPHA |
				       MA_ARG_DONT_INVERT) << MA_ARG1_SHIFT) |
				     MA_UPDATE_ARG2 |
				     ((MA_ARG_CURRENT_ALPHA |
				       MA_ARG_DONT_INVERT) << MA_ARG2_SHIFT) |
				     MA_UPDATE_OP |
				     MA_OP_ARG1 );


   imesa->Setup[I810_CTXREG_MA2] = ( GFX_OP_MAP_ALPHA_STAGES |
				     MA_STAGE_2 |
				     MA_UPDATE_ARG1 |
				     ((MA_ARG_CURRENT_ALPHA |
				       MA_ARG_DONT_INVERT) << MA_ARG1_SHIFT) |
				     MA_UPDATE_ARG2 |
				     ((MA_ARG_CURRENT_ALPHA |
				       MA_ARG_DONT_INVERT) << MA_ARG2_SHIFT) |
				     MA_UPDATE_OP |
				     MA_OP_ARG1 );


   imesa->Setup[I810_CTXREG_SDM] = ( GFX_OP_SRC_DEST_MONO |
				     SDM_UPDATE_MONO_ENABLE |
				     0 |
				     SDM_UPDATE_SRC_BLEND |
				     SDM_SRC_ONE |
				     SDM_UPDATE_DST_BLEND |
				     SDM_DST_ZERO );

   /* Use for colormask:
    */
   imesa->Setup[I810_CTXREG_CF0] = GFX_OP_COLOR_FACTOR;
   imesa->Setup[I810_CTXREG_CF1] = 0xffffffff;

   imesa->Setup[I810_CTXREG_ZA] = (GFX_OP_ZBIAS_ALPHAFUNC |
				   ZA_UPDATE_ALPHAFUNC |
				   ZA_ALPHA_ALWAYS |
				   ZA_UPDATE_ZBIAS |
				   0 |
				   ZA_UPDATE_ALPHAREF |
				   0x0);

   imesa->Setup[I810_CTXREG_FOG] = (GFX_OP_FOG_COLOR |
				    (0xffffff & ~FOG_RESERVED_MASK));

   /* Choose a pipe
    */
   imesa->Setup[I810_CTXREG_B1] = ( GFX_OP_BOOL_1 |
				    B1_UPDATE_SPEC_SETUP_ENABLE |
				    0 |
				    B1_UPDATE_ALPHA_SETUP_ENABLE |
				    B1_ALPHA_SETUP_ENABLE |
				    B1_UPDATE_CI_KEY_ENABLE |
				    0 |
				    B1_UPDATE_CHROMAKEY_ENABLE |
				    0 |
				    B1_UPDATE_Z_BIAS_ENABLE |
				    0 |
				    B1_UPDATE_SPEC_ENABLE |
				    0 |
				    B1_UPDATE_FOG_ENABLE |
				    0 |
				    B1_UPDATE_ALPHA_TEST_ENABLE |
				    0 |
				    B1_UPDATE_BLEND_ENABLE |
				    0 |
				    B1_UPDATE_Z_TEST_ENABLE |
				    0 );

   imesa->Setup[I810_CTXREG_B2] = ( GFX_OP_BOOL_2 |
				    B2_UPDATE_MAP_CACHE_ENABLE |
				    B2_MAP_CACHE_ENABLE |
				    B2_UPDATE_ALPHA_DITHER_ENABLE |
				    0 |
				    B2_UPDATE_FOG_DITHER_ENABLE |
				    0 |
				    B2_UPDATE_SPEC_DITHER_ENABLE |
				    0 |
				    B2_UPDATE_RGB_DITHER_ENABLE |
				    B2_RGB_DITHER_ENABLE |
				    B2_UPDATE_FB_WRITE_ENABLE |
				    B2_FB_WRITE_ENABLE |
				    B2_UPDATE_ZB_WRITE_ENABLE |
				    B2_ZB_WRITE_ENABLE );

   imesa->Setup[I810_CTXREG_LCS] = ( GFX_OP_LINEWIDTH_CULL_SHADE_MODE |
				     LCS_UPDATE_ZMODE |
				     LCS_Z_LESS |
				     LCS_UPDATE_LINEWIDTH |
				     LCS_LINEWIDTH_1_0 |
				     LCS_UPDATE_ALPHA_INTERP |
				     LCS_ALPHA_INTERP |
				     LCS_UPDATE_FOG_INTERP |
				     0 |
				     LCS_UPDATE_SPEC_INTERP |
				     0 |
				     LCS_UPDATE_RGB_INTERP |
				     LCS_RGB_INTERP |
				     LCS_UPDATE_CULL_MODE |
				     LCS_CULL_DISABLE);

   imesa->LcsCullMode = LCS_CULL_CW;
   imesa->LcsLineWidth = LCS_LINEWIDTH_1_0;
   imesa->LcsPointSize = LCS_LINEWIDTH_1_0;

   imesa->Setup[I810_CTXREG_PV] = ( GFX_OP_PV_RULE |
				    PV_UPDATE_PIXRULE |
				    PV_PIXRULE_ENABLE |
				    PV_UPDATE_LINELIST |
				    PV_LINELIST_PV1 |
				    PV_UPDATE_TRIFAN |
				    PV_TRIFAN_PV2 |
				    PV_UPDATE_TRISTRIP |
				    PV_TRISTRIP_PV2 );


   imesa->Setup[I810_CTXREG_ST0] = GFX_OP_STIPPLE;
   imesa->Setup[I810_CTXREG_ST1] = 0;

   imesa->Setup[I810_CTXREG_AA] = ( GFX_OP_ANTIALIAS |
				    AA_UPDATE_EDGEFLAG |
				    0 |
				    AA_UPDATE_POLYWIDTH |
				    AA_POLYWIDTH_05 |
				    AA_UPDATE_LINEWIDTH |
				    AA_LINEWIDTH_05 |
				    AA_UPDATE_BB_EXPANSION |
				    0 |
				    AA_UPDATE_AA_ENABLE |
				    0 );

   imesa->Setup[I810_CTXREG_VF] = (GFX_OP_VERTEX_FMT |
				   VF_TEXCOORD_COUNT_0 |
				   VF_RGBA_ENABLE |
				   VF_XYZW);
   imesa->vertex_size = 0;
   imesa->reduced_primitive = GL_TRIANGLES;
   imesa->hw_primitive = I810_PRIM_TRIANGLES;
   imesa->dirty = I810_UPLOAD_ALL;
}


static void i810ValidateState( struct gl_context *ctx )
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);

   FLUSH_BATCH( imesa );

   if (imesa->NewGLState & _NEW_BUFFERS)
      i810UpdateDrawBuffer( ctx );

   if (imesa->NewGLState & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT)) {
      i810UpdateClipping( ctx );
      i810CalcViewport( ctx );
   }

   if (imesa->NewGLState & _NEW_TEXTURE)
      i810UpdateTextureState( ctx );	/* may modify imesa->NewGLState */

   if (!imesa->Fallback) {
      if (imesa->NewGLState & _I810_NEW_VERTEX)
	 i810ChooseVertexState( ctx );

      if (imesa->NewGLState & _I810_NEW_RENDERSTATE)
	 i810ChooseRenderState( ctx );
   }

   imesa->NewGLState = 0;
}

static void i810InvalidateState( struct gl_context *ctx )
{
   GLuint new_state = ctx->NewState;

   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      _mesa_update_draw_buffer_bounds( ctx, ctx->DrawBuffer );

   _swrast_InvalidateState( ctx, new_state );
   _swsetup_InvalidateState( ctx, new_state );
   _tnl_InvalidateState( ctx, new_state );
   I810_CONTEXT(ctx)->NewGLState |= new_state;
}

static void i810RunPipeline( struct gl_context *ctx )
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);

   i810PrepareRender( imesa );

   if (imesa->NewGLState)
      i810ValidateState( ctx );

   _tnl_run_pipeline( ctx );
}


void i810InitStateFuncs(struct gl_context *ctx)
{
   /* Callbacks for internal Mesa events.
    */
   ctx->Driver.UpdateState = i810InvalidateState;

   /* API callbacks
    */
   ctx->Driver.AlphaFunc = i810AlphaFunc;
   ctx->Driver.BlendEquationSeparate = i810BlendEquationSeparate;
   ctx->Driver.BlendFuncSeparate = i810BlendFuncSeparate;
   ctx->Driver.ColorMask = i810ColorMask;
   ctx->Driver.CullFace = i810CullFaceFrontFace;
   ctx->Driver.DepthFunc = i810DepthFunc;
   ctx->Driver.DepthMask = i810DepthMask;
   ctx->Driver.Enable = i810Enable;
   ctx->Driver.Fogfv = i810Fogfv;
   ctx->Driver.FrontFace = i810CullFaceFrontFace;
   ctx->Driver.LineWidth = i810LineWidth;
   ctx->Driver.LogicOpcode = i810LogicOp;
   ctx->Driver.PolygonStipple = i810PolygonStipple;
   ctx->Driver.RenderMode = i810RenderMode;
   ctx->Driver.Scissor = i810Scissor;
   ctx->Driver.DrawBuffer = i810DrawBuffer;
   ctx->Driver.ReadBuffer = i810ReadBuffer;
   ctx->Driver.ShadeModel = i810ShadeModel;
   ctx->Driver.DepthRange = i810DepthRange;
   ctx->Driver.Viewport = i810Viewport;
   ctx->Driver.PointSize = i810PointSize;
   ctx->Driver.LightModelfv = i810LightModelfv;

   TNL_CONTEXT(ctx)->Driver.RunPipeline = i810RunPipeline;
}
