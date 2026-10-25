/**************************************************************************

Copyright 1999, 2000 ATI Technologies Inc. and Precision Insight, Inc.,
                                               Cedar Park, Texas.
Copyright 2026 René Rebe <rene@exactco.de>
All Rights Reserved.

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
on the rights to use, copy, modify, merge, publish, distribute, sub
license, and/or sell copies of the Software, and to permit persons to whom
the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice (including the next
paragraph) shall be included in all copies or substantial portions of the
Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
ATI, PRECISION INSIGHT AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Gareth Hughes <gareth@valinux.com>
 *   Kevin E. Martin <martin@valinux.com>
 *   Keith Whitwell <keith@tungstengraphics.com>
 *
 */

#include <float.h>
#include <math.h>

#include "r128_context.h"
#include "r128_state.h"
#include "r128_ioctl.h"
#include "r128_span.h"
#include "r128_tris.h"
#include "r128_tex.h"

#include "main/context.h"
#include "main/enums.h"
#include "main/colormac.h"
#include "main/macros.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/renderbuffer.h"
#include "main/state.h"
#include "main/viewport.h"
#include "swrast/swrast.h"
#include "vbo/vbo.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "swrast_setup/swrast_setup.h"


/* =============================================================
 * Alpha blending
 */


/**
 * Calculate the hardware blend factor setting.  This same function is used
 * for source and destination of both alpha and RGB.
 *
 * \returns
 * The hardware register value for the specified blend factor.  This value
 * will need to be shifted into the correct position for either source or
 * destination factor.
 */
static int blend_factor( r128ContextPtr rmesa, GLenum factor, GLboolean is_src )
{
   int   func;

   switch ( factor ) {
   case GL_ZERO:
      func = R128_ALPHA_BLEND_ZERO;
      break;
   case GL_ONE:
      func = R128_ALPHA_BLEND_ONE;
      break;

   case GL_SRC_COLOR:
      func = R128_ALPHA_BLEND_SRCCOLOR;
      break;
   case GL_ONE_MINUS_SRC_COLOR:
      func = R128_ALPHA_BLEND_INVSRCCOLOR;
      break;
   case GL_SRC_ALPHA:
      func = R128_ALPHA_BLEND_SRCALPHA;
      break;
   case GL_ONE_MINUS_SRC_ALPHA:
      func = R128_ALPHA_BLEND_INVSRCALPHA;
      break;
   case GL_SRC_ALPHA_SATURATE:
      func = (is_src) ? R128_ALPHA_BLEND_SAT : R128_ALPHA_BLEND_ZERO;
      break;

   case GL_DST_COLOR:
      func = R128_ALPHA_BLEND_DSTCOLOR;
      break;
   case GL_ONE_MINUS_DST_COLOR:
      func = R128_ALPHA_BLEND_INVDSTCOLOR;
      break;
   case GL_DST_ALPHA:
      func = R128_ALPHA_BLEND_DSTALPHA;
      break;
   case GL_ONE_MINUS_DST_ALPHA:
      func = R128_ALPHA_BLEND_INVDSTALPHA;
      break;

   case GL_CONSTANT_COLOR:
   case GL_ONE_MINUS_CONSTANT_COLOR:
   case GL_CONSTANT_ALPHA:
   case GL_ONE_MINUS_CONSTANT_ALPHA:
   default:
      FALLBACK( rmesa, R128_FALLBACK_BLEND_FUNC, GL_TRUE );
      func = (is_src) ? R128_ALPHA_BLEND_ONE : R128_ALPHA_BLEND_ZERO;
      break;
   }
   
   return func;
}

static void r128UpdateAlphaMode( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   GLuint a = rmesa->setup.misc_3d_state_cntl_reg;
   GLuint t = rmesa->setup.tex_cntl_c;

   if ( ctx->Color.AlphaEnabled ) {
      GLubyte ref;

      CLAMPED_FLOAT_TO_UBYTE(ref, ctx->Color.AlphaRef);

      a &= ~(R128_ALPHA_TEST_MASK | R128_REF_ALPHA_MASK);

      switch ( ctx->Color.AlphaFunc ) {
      case GL_NEVER:
	 a |= R128_ALPHA_TEST_NEVER;
	 break;
      case GL_LESS:
	 a |= R128_ALPHA_TEST_LESS;
         break;
      case GL_LEQUAL:
	 a |= R128_ALPHA_TEST_LESSEQUAL;
	 break;
      case GL_EQUAL:
	 a |= R128_ALPHA_TEST_EQUAL;
	 break;
      case GL_GEQUAL:
	 a |= R128_ALPHA_TEST_GREATEREQUAL;
	 break;
      case GL_GREATER:
	 a |= R128_ALPHA_TEST_GREATER;
	 break;
      case GL_NOTEQUAL:
	 a |= R128_ALPHA_TEST_NEQUAL;
	 break;
      case GL_ALWAYS:
	 a |= R128_ALPHA_TEST_ALWAYS;
	 break;
      }

      a |= ref & R128_REF_ALPHA_MASK;
      t |= R128_ALPHA_TEST_ENABLE;
   } else {
      t &= ~R128_ALPHA_TEST_ENABLE;
   }

   FALLBACK( rmesa, R128_FALLBACK_BLEND_FUNC, GL_FALSE );

   if ( ctx->Color.BlendEnabled ) {
      a &= ~((R128_ALPHA_BLEND_MASK << R128_ALPHA_BLEND_SRC_SHIFT) |
	     (R128_ALPHA_BLEND_MASK << R128_ALPHA_BLEND_DST_SHIFT)
	     | R128_ALPHA_COMB_FCN_MASK);

      a |= blend_factor( rmesa, ctx->Color.Blend[0].SrcRGB, GL_TRUE ) 
	  << R128_ALPHA_BLEND_SRC_SHIFT;
      a |= blend_factor( rmesa, ctx->Color.Blend[0].DstRGB, GL_FALSE ) 
	  << R128_ALPHA_BLEND_DST_SHIFT;

      switch (ctx->Color.Blend[0].EquationRGB) {
      case GL_FUNC_ADD:
	 a |= R128_ALPHA_COMB_ADD_CLAMP;
	 break;
      case GL_FUNC_SUBTRACT:
	 a |= R128_ALPHA_COMB_SUB_SRC_DST_CLAMP;
	 break;
      default:
	 FALLBACK( rmesa, R128_FALLBACK_BLEND_EQ, GL_TRUE );
      }

      t |=  R128_ALPHA_ENABLE;
   } else {
      t &= ~R128_ALPHA_ENABLE;
   }

   if ( rmesa->setup.misc_3d_state_cntl_reg != a ) {
      rmesa->setup.misc_3d_state_cntl_reg = a;
      rmesa->dirty |= R128_UPLOAD_CONTEXT | R128_UPLOAD_MASKS;
   }
   if ( rmesa->setup.tex_cntl_c != t ) {
      rmesa->setup.tex_cntl_c = t;
      rmesa->dirty |= R128_UPLOAD_CONTEXT | R128_UPLOAD_MASKS;
   }
}

static void r128DDAlphaFunc( struct gl_context *ctx, GLenum func, GLfloat ref )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   FLUSH_BATCH( rmesa );
   rmesa->new_state |= R128_NEW_ALPHA;
}

static void r128DDBlendEquationSeparate( struct gl_context *ctx,
					 GLenum modeRGB, GLenum modeA )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   assert( modeRGB == modeA );
   FLUSH_BATCH( rmesa );

   /* BlendEquation sets ColorLogicOpEnabled in an unexpected
    * manner.
    */
   FALLBACK( rmesa, R128_FALLBACK_LOGICOP,
	     (ctx->Color.ColorLogicOpEnabled &&
	      ctx->Color.LogicOp != GL_COPY));

   /* Can only do blend addition and subtraction, not min, max etc. */
   FALLBACK( rmesa, R128_FALLBACK_BLEND_EQ,
	     (modeRGB != GL_FUNC_ADD) && (modeRGB != GL_FUNC_SUBTRACT));

   rmesa->new_state |= R128_NEW_ALPHA;
}

static void r128DDBlendFuncSeparate( struct gl_context *ctx,
				     GLenum sfactorRGB, GLenum dfactorRGB,
				     GLenum sfactorA, GLenum dfactorA )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   FLUSH_BATCH( rmesa );
   rmesa->new_state |= R128_NEW_ALPHA;
}

/* =============================================================
 * Stencil
 */

/* The hardware stencil bits live in the 24-bit depth buffer */
static GLboolean r128HwStencil( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   return ctx->DrawBuffer && ctx->DrawBuffer->Visual.stencilBits > 0 &&
	  rmesa->depth_rb && rmesa->depth_rb->cpp == 4;
}

static void r128UpdateStencil( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   GLuint refmask = (((ctx->Stencil.Ref[0] & 0xff) << 0) |
		     ((ctx->Stencil.ValueMask[0] & 0xff) << 16) |
		     ((ctx->Stencil.WriteMask[0] & 0xff) << 24));
   GLuint z = rmesa->setup.z_sten_cntl_c;
   GLuint t = rmesa->setup.tex_cntl_c;

   if ( !r128HwStencil( ctx ) ) {
      t &= ~R128_STENCIL_ENABLE;
      FALLBACK( rmesa, R128_FALLBACK_STENCIL, ctx->Stencil.Enabled );
      goto out;
   }

   if ( ctx->Stencil.Enabled )
      t |=  R128_STENCIL_ENABLE;
   else
      t &= ~R128_STENCIL_ENABLE;
   FALLBACK( rmesa, R128_FALLBACK_STENCIL, GL_FALSE );

   z &= ~R128_STENCIL_TEST_MASK;
   switch ( ctx->Stencil.Function[0] ) {
   case GL_NEVER:
      z |= R128_STENCIL_TEST_NEVER;
      break;
   case GL_LESS:
      z |= R128_STENCIL_TEST_LESS;
      break;
   case GL_EQUAL:
      z |= R128_STENCIL_TEST_EQUAL;
      break;
   case GL_LEQUAL:
      z |= R128_STENCIL_TEST_LESSEQUAL;
      break;
   case GL_GREATER:
      z |= R128_STENCIL_TEST_GREATER;
      break;
   case GL_NOTEQUAL:
      z |= R128_STENCIL_TEST_NEQUAL;
      break;
   case GL_GEQUAL:
      z |= R128_STENCIL_TEST_GREATEREQUAL;
      break;
   case GL_ALWAYS:
      z |= R128_STENCIL_TEST_ALWAYS;
      break;
   }

   z &= ~(R128_STENCIL_S_FAIL_MASK | R128_STENCIL_ZPASS_MASK |
	  R128_STENCIL_ZFAIL_MASK);

   switch ( ctx->Stencil.FailFunc[0] ) {
   case GL_KEEP:
      z |= R128_STENCIL_S_FAIL_KEEP;
      break;
   case GL_ZERO:
      z |= R128_STENCIL_S_FAIL_ZERO;
      break;
   case GL_REPLACE:
      z |= R128_STENCIL_S_FAIL_REPLACE;
      break;
   case GL_INCR:
      z |= R128_STENCIL_S_FAIL_INC;
      break;
   case GL_DECR:
      z |= R128_STENCIL_S_FAIL_DEC;
      break;
   case GL_INVERT:
      z |= R128_STENCIL_S_FAIL_INV;
      break;
   case GL_INCR_WRAP:
      z |= R128_STENCIL_S_FAIL_INC_WRAP;
      break;
   case GL_DECR_WRAP:
      z |= R128_STENCIL_S_FAIL_DEC_WRAP;
      break;
   }

   switch ( ctx->Stencil.ZFailFunc[0] ) {
   case GL_KEEP:
      z |= R128_STENCIL_ZFAIL_KEEP;
      break;
   case GL_ZERO:
      z |= R128_STENCIL_ZFAIL_ZERO;
      break;
   case GL_REPLACE:
      z |= R128_STENCIL_ZFAIL_REPLACE;
      break;
   case GL_INCR:
      z |= R128_STENCIL_ZFAIL_INC;
      break;
   case GL_DECR:
      z |= R128_STENCIL_ZFAIL_DEC;
      break;
   case GL_INVERT:
      z |= R128_STENCIL_ZFAIL_INV;
      break;
   case GL_INCR_WRAP:
      z |= R128_STENCIL_ZFAIL_INC_WRAP;
      break;
   case GL_DECR_WRAP:
      z |= R128_STENCIL_ZFAIL_DEC_WRAP;
      break;
   }

   switch ( ctx->Stencil.ZPassFunc[0] ) {
   case GL_KEEP:
      z |= R128_STENCIL_ZPASS_KEEP;
      break;
   case GL_ZERO:
      z |= R128_STENCIL_ZPASS_ZERO;
      break;
   case GL_REPLACE:
      z |= R128_STENCIL_ZPASS_REPLACE;
      break;
   case GL_INCR:
      z |= R128_STENCIL_ZPASS_INC;
      break;
   case GL_DECR:
      z |= R128_STENCIL_ZPASS_DEC;
      break;
   case GL_INVERT:
      z |= R128_STENCIL_ZPASS_INV;
      break;
   case GL_INCR_WRAP:
      z |= R128_STENCIL_ZPASS_INC_WRAP;
      break;
   case GL_DECR_WRAP:
      z |= R128_STENCIL_ZPASS_DEC_WRAP;
      break;
   }


   if ( rmesa->setup.sten_ref_mask_c != refmask ) {
      rmesa->setup.sten_ref_mask_c = refmask;
      rmesa->dirty |= R128_UPLOAD_MASKS;
   }
out:
   if ( rmesa->setup.z_sten_cntl_c != z ) {
      rmesa->setup.z_sten_cntl_c = z;
      rmesa->dirty |= R128_UPLOAD_CONTEXT;
   }
   if ( rmesa->setup.tex_cntl_c != t ) {
      rmesa->setup.tex_cntl_c = t;
      rmesa->dirty |= R128_UPLOAD_CONTEXT;
   }
}

static void
r128DDStencilFuncSeparate( struct gl_context *ctx, GLenum face, GLenum func,
                           GLint ref, GLuint mask )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   FLUSH_BATCH( rmesa );
   rmesa->new_state |= R128_NEW_STENCIL;
}

static void
r128DDStencilMaskSeparate( struct gl_context *ctx, GLenum face, GLuint mask )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   FLUSH_BATCH( rmesa );
   rmesa->new_state |= R128_NEW_STENCIL;
}

static void r128DDStencilOpSeparate( struct gl_context *ctx, GLenum face,
				     GLenum fail, GLenum zfail, GLenum zpass )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   FLUSH_BATCH( rmesa );
   rmesa->new_state |= R128_NEW_STENCIL;
}

/* =============================================================
 * Depth testing
 */

static void r128UpdateZMode( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   GLuint z = rmesa->setup.z_sten_cntl_c;
   GLuint t = rmesa->setup.tex_cntl_c;
   /* A stencil only buffer has no depth to test or write */
   const GLboolean depth = ctx->DrawBuffer->Visual.depthBits > 0;

   if ( ctx->Depth.Test && depth ) {
      z &= ~R128_Z_TEST_MASK;

      switch ( ctx->Depth.Func ) {
      case GL_NEVER:
	 z |= R128_Z_TEST_NEVER;
	 break;
      case GL_ALWAYS:
	 z |= R128_Z_TEST_ALWAYS;
	 break;
      case GL_LESS:
	 z |= R128_Z_TEST_LESS;
	 break;
      case GL_LEQUAL:
	 z |= R128_Z_TEST_LESSEQUAL;
	 break;
      case GL_EQUAL:
	 z |= R128_Z_TEST_EQUAL;
	 break;
      case GL_GEQUAL:
	 z |= R128_Z_TEST_GREATEREQUAL;
	 break;
      case GL_GREATER:
	 z |= R128_Z_TEST_GREATER;
	 break;
      case GL_NOTEQUAL:
	 z |= R128_Z_TEST_NEQUAL;
	 break;
      }

      t |=  R128_Z_ENABLE;
   } else {
      t &= ~R128_Z_ENABLE;
   }

   if ( ctx->Depth.Mask && depth ) {
      t |=  R128_Z_WRITE_ENABLE;
   } else {
      t &= ~R128_Z_WRITE_ENABLE;
   }

   if ( rmesa->setup.z_sten_cntl_c != z ) {
      rmesa->setup.z_sten_cntl_c = z;
      rmesa->dirty |= R128_UPLOAD_CONTEXT;
   }
   if ( rmesa->setup.tex_cntl_c != t ) {
      rmesa->setup.tex_cntl_c = t;
      rmesa->dirty |= R128_UPLOAD_CONTEXT;
   }
}

static void r128DDDepthFunc( struct gl_context *ctx, GLenum func )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   FLUSH_BATCH( rmesa );
   rmesa->new_state |= R128_NEW_DEPTH;
}

static void r128DDDepthMask( struct gl_context *ctx, GLboolean flag )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   FLUSH_BATCH( rmesa );
   rmesa->new_state |= R128_NEW_DEPTH;
}


/* =============================================================
 * Fog
 */

/*
 * Table fog: the hardware looks up the fog factor by window Z * 255.  The
 * eye distance of window Z follows from the depth range and the Z and W
 * rows of the projection, which must not depend on eye X and Y.
 */
static GLboolean r128ComputeFogTable( struct gl_context *ctx, GLubyte *table )
{
   const GLfloat *m = ctx->ProjectionMatrixStack.Top->m;
   const GLfloat n = ctx->ViewportArray[0].Near, f = ctx->ViewportArray[0].Far;
   const GLfloat start = ctx->Fog.Start, end = ctx->Fog.End;
   GLuint k;

   if (m[2] != 0.0F || m[6] != 0.0F || m[3] != 0.0F || m[7] != 0.0F ||
       n == f)
      return GL_FALSE;

   for (k = 0; k < 256; k++) {
      const GLfloat ndc = (2.0F * k / 255.0F - (n + f)) / (f - n);
      const GLfloat den = ndc * m[11] - m[10];
      GLfloat d, fog;

      /* eye Z from ndc = (m10 ze + m14) / (m11 ze + m15) */
      d = den != 0.0F ? fabsf((m[14] - ndc * m[15]) / den) : FLT_MAX;
      switch (ctx->Fog.Mode) {
      case GL_LINEAR:
	 fog = end != start ? (end - d) / (end - start) : 1.0F;
	 break;
      case GL_EXP:
	 fog = expf(-ctx->Fog.Density * d);
	 break;
      default:
	 fog = expf(-(ctx->Fog.Density * d) * (ctx->Fog.Density * d));
	 break;
      }
      table[k] = FLOAT_TO_UBYTE(CLAMP(fog, 0.0F, 1.0F));
   }
   return GL_TRUE;
}

static void r128UpdateFogAttrib( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   GLuint t = rmesa->setup.tex_cntl_c;
   GLuint scale = rmesa->setup.scale_3d_cntl & ~R128_FOG_TABLE;
   GLuint misc = rmesa->setup.misc_3d_state_cntl_reg & ~R128_FOG_TABLE;
   GLboolean table_fog = GL_FALSE;
   GLubyte table[256];
   GLubyte c[4];
   GLuint col;

   if ( ctx->Fog.Enabled ) {
      t |=  R128_FOG_ENABLE;
      /* Fog coordinates from glFogCoord need the vertex fog */
      table_fog = rmesa->r128Screen->fog_table &&
		  ctx->Fog.FogCoordinateSource == GL_FRAGMENT_DEPTH_EXT &&
		  r128ComputeFogTable( ctx, table );
   } else {
      t &= ~R128_FOG_ENABLE;
   }

   if ( table_fog ) {
      scale |= R128_FOG_TABLE;
      misc |= R128_FOG_TABLE;
      if ( !rmesa->table_fog || memcmp( rmesa->fog_table, table, 256 ) ) {
	 memcpy( rmesa->fog_table, table, 256 );
	 rmesa->dirty |= R128_UPLOAD_FOG;
      }
   }
   rmesa->table_fog = table_fog;
   TNL_CONTEXT(ctx)->_DoVertexFog = !table_fog;

   if ( rmesa->setup.scale_3d_cntl != scale ||
	rmesa->setup.misc_3d_state_cntl_reg != misc ) {
      rmesa->setup.scale_3d_cntl = scale;
      rmesa->setup.misc_3d_state_cntl_reg = misc;
      rmesa->dirty |= R128_UPLOAD_CONTEXT;
   }

   c[0] = FLOAT_TO_UBYTE( ctx->Fog.Color[0] );
   c[1] = FLOAT_TO_UBYTE( ctx->Fog.Color[1] );
   c[2] = FLOAT_TO_UBYTE( ctx->Fog.Color[2] );

   col = r128PackColor( 4, c[0], c[1], c[2], 0 );

   if ( rmesa->setup.fog_color_c != col ) {
      rmesa->setup.fog_color_c = col;
      rmesa->dirty |= R128_UPLOAD_CONTEXT;
   }
   if ( rmesa->setup.tex_cntl_c != t ) {
      rmesa->setup.tex_cntl_c = t;
      rmesa->dirty |= R128_UPLOAD_CONTEXT;
   }
}

static void r128DDFogfv( struct gl_context *ctx, GLenum pname, const GLfloat *param )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   FLUSH_BATCH( rmesa );
   rmesa->new_state |= R128_NEW_FOG;
}


/* =============================================================
 * Clipping
 */

/* The scissor in drawable coordinates, the window system buffers are
 * stored top to bottom
 */
static void r128UpdateClipping( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   const struct gl_framebuffer *fb = ctx->DrawBuffer;
   const GLboolean flip = _mesa_is_winsys_fbo(fb);
   int x1 = fb->_Xmin;
   int x2 = fb->_Xmax;
   int y1 = flip ? fb->Height - fb->_Ymax : fb->_Ymin;
   int y2 = flip ? fb->Height - fb->_Ymin : fb->_Ymax;

   rmesa->clip.x1 = MAX2(x1, 0);
   rmesa->clip.y1 = MAX2(y1, 0);
   rmesa->clip.x2 = MAX2(x2, 0);
   rmesa->clip.y2 = MAX2(y2, 0);

   rmesa->dirty |= R128_UPLOAD_CLIPRECTS;
}

static void r128DDScissor( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   FLUSH_BATCH( rmesa );
   rmesa->new_state |= R128_NEW_CLIP;
}


/* =============================================================
 * Culling
 */

static void r128UpdateCull( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   GLuint f = rmesa->setup.pm4_vc_fpu_setup;

   f &= ~R128_FRONT_DIR_MASK;

   /* The winding reverses without the window system y flip */
   if ( (ctx->Polygon.FrontFace == GL_CW) != rmesa->draw_y_up )
      f |= R128_FRONT_DIR_CW;
   else
      f |= R128_FRONT_DIR_CCW;

   f |= R128_BACKFACE_SOLID | R128_FRONTFACE_SOLID;

   if ( ctx->Polygon.CullFlag ) {
      switch ( ctx->Polygon.CullFaceMode ) {
      case GL_FRONT:
	 f &= ~R128_FRONTFACE_SOLID;
	 break;
      case GL_BACK:
	 f &= ~R128_BACKFACE_SOLID;
	 break;
      case GL_FRONT_AND_BACK:
	 f &= ~(R128_BACKFACE_SOLID |
		R128_FRONTFACE_SOLID);
	 break;
      }
   }

   if ( rmesa->setup.pm4_vc_fpu_setup != f ) {
      rmesa->setup.pm4_vc_fpu_setup = f;
      rmesa->dirty |= R128_UPLOAD_CONTEXT | R128_UPLOAD_SETUP;
   }
}

static void r128DDCullFace( struct gl_context *ctx, GLenum mode )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   FLUSH_BATCH( rmesa );
   rmesa->new_state |= R128_NEW_CULL;
}

static void r128DDFrontFace( struct gl_context *ctx, GLenum mode )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   FLUSH_BATCH( rmesa );
   rmesa->new_state |= R128_NEW_CULL;
}


/* =============================================================
 * Masks
 */

static void r128UpdateMasks( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   const GLuint cpp = rmesa->draw_rb ? rmesa->draw_rb->cpp : 4;
   GLuint mask = r128PackColor( cpp,
			GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 0) * 0xff,
			GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 1) * 0xff,
			GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 2) * 0xff,
			GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 3) * 0xff );

   if ( rmesa->setup.plane_3d_mask_c != mask ) {
      rmesa->setup.plane_3d_mask_c = mask;
      rmesa->dirty |= R128_UPLOAD_CONTEXT | R128_UPLOAD_MASKS;
   }
}

static void r128DDColorMask( struct gl_context *ctx,
			     GLboolean r, GLboolean g,
			     GLboolean b, GLboolean a )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   FLUSH_BATCH( rmesa );
   rmesa->new_state |= R128_NEW_MASKS;
}


/* =============================================================
 * Rendering attributes
 *
 * We really don't want to recalculate all this every time we bind a
 * texture.  These things shouldn't change all that often, so it makes
 * sense to break them out of the core texture state update routines.
 */

static void updateSpecularLighting( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   GLuint t = rmesa->setup.tex_cntl_c;

   if ( _mesa_need_secondary_color( ctx ) ) {
      if (ctx->Light.ShadeModel == GL_FLAT) {
         /* R128 can't do flat-shaded separate specular */
         t &= ~R128_SPEC_LIGHT_ENABLE;
         FALLBACK( rmesa, R128_FALLBACK_SEP_SPECULAR, GL_TRUE );
      }
      else {
         t |= R128_SPEC_LIGHT_ENABLE;
         FALLBACK( rmesa, R128_FALLBACK_SEP_SPECULAR, GL_FALSE );
      }
   }
   else {
      t &= ~R128_SPEC_LIGHT_ENABLE;
      FALLBACK( rmesa, R128_FALLBACK_SEP_SPECULAR, GL_FALSE );
   }

   if ( rmesa->setup.tex_cntl_c != t ) {
      rmesa->setup.tex_cntl_c = t;
      rmesa->dirty |= R128_UPLOAD_CONTEXT;
      rmesa->new_state |= R128_NEW_CONTEXT;
   }
}


static void r128DDLightModelfv( struct gl_context *ctx, GLenum pname,
				const GLfloat *param )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   if ( pname == GL_LIGHT_MODEL_COLOR_CONTROL ) {
      FLUSH_BATCH( rmesa );
      updateSpecularLighting(ctx);
   }

   if ( pname == GL_LIGHT_MODEL_TWO_SIDE ) {
      FLUSH_BATCH( rmesa );
      r128ChooseRenderState( ctx );
   }
}

static void r128DDShadeModel( struct gl_context *ctx, GLenum mode )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   GLuint s = rmesa->setup.pm4_vc_fpu_setup;

   s &= ~R128_FPU_COLOR_MASK;

   switch ( mode ) {
   case GL_FLAT:
      s |= R128_FPU_COLOR_FLAT;
      break;
   case GL_SMOOTH:
      s |= R128_FPU_COLOR_GOURAUD;
      break;
   default:
      return;
   }

   updateSpecularLighting(ctx);

   if ( rmesa->setup.pm4_vc_fpu_setup != s ) {
      FLUSH_BATCH( rmesa );
      rmesa->setup.pm4_vc_fpu_setup = s;

      rmesa->new_state |= R128_NEW_CONTEXT;
      rmesa->dirty |= R128_UPLOAD_SETUP;
   }
}


/* =============================================================
 * Viewport
 */

/* Window coordinates of the drawable, the depth is a float in [0,1] */
void r128CalcViewport( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   GLfloat *m = rmesa->hw_viewport;
   float scale[3], translate[3];

   _mesa_get_viewport_xform(ctx, 0, scale, translate);

   /* See also r128_translate_vertex.
    */
   m[MAT_SX] =   scale[0];
   m[MAT_TX] =   translate[0] + SUBPIXEL_X;
   if ( _mesa_is_winsys_fbo(ctx->DrawBuffer) ) {
      m[MAT_SY] = - scale[1];
      m[MAT_TY] = - translate[1] + ctx->DrawBuffer->Height + SUBPIXEL_Y;
   } else {
      m[MAT_SY] =   scale[1];
      m[MAT_TY] =   translate[1] + SUBPIXEL_Y;
   }
   m[MAT_SZ] =   scale[2];
   m[MAT_TZ] =   translate[2];
}

static void r128Viewport( struct gl_context *ctx )
{
   r128CalcViewport( ctx );
}

static void r128DepthRange( struct gl_context *ctx )
{
   r128CalcViewport( ctx );
}


/* =============================================================
 * Miscellaneous
 */

static void r128DDLogicOpCode( struct gl_context *ctx,
			       enum gl_logicop_mode opcode )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   if ( ctx->Color.ColorLogicOpEnabled ) {
      FLUSH_BATCH( rmesa );

      FALLBACK( rmesa, R128_FALLBACK_LOGICOP, opcode != COLOR_LOGICOP_COPY );
   }
}

/* Color datatype of a render target, 0 if the engine does not draw to it */
GLuint r128ColorFormat( const struct r128_renderbuffer *rb )
{
   switch ( rb->base.Base.Format ) {
   case MESA_FORMAT_B5G6R5_UNORM:
      return R128_DATATYPE_RGB565;
   case MESA_FORMAT_B8G8R8A8_UNORM:
   case MESA_FORMAT_B8G8R8X8_UNORM:
      return R128_DATATYPE_ARGB8888;
   default:
      return 0;
   }
}

/* Z_PIX_WIDTH of a depth buffer format */
static GLboolean r128DepthFormat( const struct r128_renderbuffer *rb,
				  GLuint *width )
{
   switch ( rb->base.Base.Format ) {
   case MESA_FORMAT_Z_UNORM16:
      *width = R128_Z_PIX_WIDTH_16;
      return GL_TRUE;
   case MESA_FORMAT_Z24_UNORM_S8_UINT:
   case MESA_FORMAT_Z24_UNORM_X8_UINT:
      *width = R128_Z_PIX_WIDTH_24;
      return GL_TRUE;
   case MESA_FORMAT_Z_UNORM32:
      *width = R128_Z_PIX_WIDTH_32;
      return GL_TRUE;
   default:
      return GL_FALSE;
   }
}

/* Surfaces the kernel accepts as render target, see drm_r128_pkt_context */
static GLboolean r128SurfaceAddressable( const struct r128_renderbuffer *rb,
					 GLuint width )
{
   const GLuint pitch = rb->cpp ? rb->pitch / rb->cpp : 0;

   return rb->base.Base.ClassID == R128_RB_CLASS && rb->bo &&
	  (rb->cpp == 2 || rb->cpp == 4) && pitch && pitch % 8 == 0 &&
	  pitch <= 8184 && rb->offset % 32 == 0 &&
	  width <= pitch && rb->base.Base.Height <= 8191;
}

static GLboolean r128RenderTargetOk( const struct r128_renderbuffer *rb )
{
   return r128SurfaceAddressable( rb, rb->base.Base.Width ) &&
	  r128ColorFormat( rb );
}

/* The depth and stencil attachment of user framebuffers have to be one
 * buffer, the stencil bits are part of the 24-bit depth buffer
 */
static struct r128_renderbuffer *
r128GetDepthBuffer( struct gl_framebuffer *fb )
{
   struct gl_renderbuffer *depth = fb->Attachment[BUFFER_DEPTH].Renderbuffer;
   struct gl_renderbuffer *stencil =
      fb->Attachment[BUFFER_STENCIL].Renderbuffer;

   if ( _mesa_is_winsys_fbo(fb) )
      return fb->Visual.depthBits ?
	     ((struct r128_framebuffer *) fb)->depth_rb : NULL;
   if ( depth && stencil && depth != stencil )
      return NULL;
   if ( !depth )
      depth = stencil;
   if ( !depth || depth->ClassID != R128_RB_CLASS )
      return NULL;
   return r128_renderbuffer(depth);
}

static void r128DDPolygonStipple( struct gl_context *ctx, const GLubyte *mask );

/* The render targets are referenced, queued vertices are flushed to them
 * after framebuffer objects and renderbuffers got deleted
 */
void r128ReferenceRenderbuffer( struct r128_renderbuffer **ptr,
				struct r128_renderbuffer *rb )
{
   struct gl_renderbuffer *old = *ptr ? &(*ptr)->base.Base : NULL;

   _mesa_reference_renderbuffer( &old, rb ? &rb->base.Base : NULL );
   *ptr = rb;
}

/* Select the render target, falling back to software for buffers the
 * hardware can not render to.
 */
void r128UpdateDrawBuffer( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct gl_renderbuffer *crb = fb->_ColorDrawBuffers[0];
   struct r128_renderbuffer *rb = NULL;
   struct r128_renderbuffer *drb = NULL;
   const GLboolean y_up = !_mesa_is_winsys_fbo(fb);
   GLboolean fallback = GL_FALSE;
   GLuint zwidth;

   FLUSH_BATCH( rmesa );

   if (fb->_NumColorDrawBuffers != 1 || !crb) {
      /* GL_NONE or GL_FRONT_AND_BACK */
      fallback = GL_TRUE;
   } else if (y_up) {
      if (crb->ClassID == R128_RB_CLASS) {
	 rb = r128_renderbuffer(crb);
	 if (r128UpdateTextureRenderbuffer( rb ))
	    rmesa->dirty |= R128_UPLOAD_ALL;
      } else {
	 fallback = GL_TRUE;
      }
   } else {
      switch ( fb->_ColorDrawBufferIndexes[0] ) {
      case BUFFER_FRONT_LEFT:
      case BUFFER_BACK_LEFT:
	 rb = r128_renderbuffer(crb);
	 break;
      default:
	 fallback = GL_TRUE;
	 break;
      }
   }

   if (rb && !r128RenderTargetOk( rb ))
      fallback = GL_TRUE;

   if (rb && !fallback &&
       (fb->Visual.depthBits || (y_up && fb->Visual.stencilBits))) {
      drb = r128GetDepthBuffer( fb );
      if (!drb || !r128SurfaceAddressable( drb, rb->base.Base.Width ) ||
	  drb->base.Base.Height < rb->base.Base.Height ||
	  !r128DepthFormat( drb, &zwidth ))
	 fallback = GL_TRUE;
   }

   if (fallback) {
      rb = NULL;
      drb = NULL;
   }

   if (rb != rmesa->draw_rb || drb != rmesa->depth_rb)
      rmesa->dirty |= R128_UPLOAD_ALL;

   r128ReferenceRenderbuffer( &rmesa->draw_rb, rb );
   r128ReferenceRenderbuffer( &rmesa->depth_rb, drb );

   if (drb) {
      GLuint z = (rmesa->setup.z_sten_cntl_c & ~R128_Z_PIX_WIDTH_MASK) |
		 zwidth;

      if (rmesa->setup.z_sten_cntl_c != z) {
	 rmesa->setup.z_sten_cntl_c = z;
	 rmesa->dirty |= R128_UPLOAD_CONTEXT;
      }
   }

   /* Winding and stipple rows follow the y orientation */
   if (rmesa->draw_y_up != y_up) {
      rmesa->draw_y_up = y_up;
      rmesa->new_state |= R128_NEW_CULL;
      r128DDPolygonStipple( ctx, NULL );
   }

   /* Color masks, depth and stencil depend on the buffers */
   rmesa->new_state |= R128_NEW_MASKS | R128_NEW_STENCIL | R128_NEW_DEPTH;

   r128UpdateClipping( ctx );
   r128CalcViewport( ctx );

   FALLBACK( rmesa, R128_FALLBACK_DRAW_BUFFER, fallback );
}

/* The front buffer is fetched from the window system on first use */
static void r128DDDrawBuffer( struct gl_context *ctx )
{
   __DRIcontext *driContext = R128_CONTEXT(ctx)->driContext;

   if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer) &&
       driContext->driDrawablePriv)
      r128_update_renderbuffers( driContext, driContext->driDrawablePriv );

   r128UpdateDrawBuffer( ctx );
}

static void r128DDReadBuffer( struct gl_context *ctx, GLenum mode )
{
   __DRIcontext *driContext = R128_CONTEXT(ctx)->driContext;

   if (_mesa_is_front_buffer_reading(ctx->ReadBuffer) &&
       driContext->driReadablePriv)
      r128_update_renderbuffers( driContext, driContext->driReadablePriv );
}


/* =============================================================
 * Polygon stipple
 */

/* The rows unpacked by Mesa, in the order of the render target */
static void r128DDPolygonStipple( struct gl_context *ctx, const GLubyte *mask )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   GLuint i;

   FLUSH_BATCH( rmesa );

   for (i = 0; i < 32; i++)
      rmesa->stipple[rmesa->draw_y_up ? i : 31 - i] = ctx->PolygonStipple[i];

   rmesa->dirty |= R128_UPLOAD_STIPPLE;
}


/* =============================================================
 * Render mode
 */

static void r128DDRenderMode( struct gl_context *ctx, GLenum mode )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   FALLBACK( rmesa, R128_FALLBACK_RENDER_MODE, (mode != GL_RENDER) );
}



/* =============================================================
 * State enable/disable
 */

static void r128DDEnable( struct gl_context *ctx, GLenum cap, GLboolean state )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   if ( R128_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "%s( %s = %s )\n",
	       __func__, _mesa_enum_to_string( cap ),
	       state ? "GL_TRUE" : "GL_FALSE" );
   }

   switch ( cap ) {
   case GL_ALPHA_TEST:
      FLUSH_BATCH( rmesa );
      rmesa->new_state |= R128_NEW_ALPHA;
      break;

   case GL_BLEND:
      FLUSH_BATCH( rmesa );
      rmesa->new_state |= R128_NEW_ALPHA;

      /* For some reason enable(GL_BLEND) affects ColorLogicOpEnabled.
       */
      FALLBACK( rmesa, R128_FALLBACK_LOGICOP,
		(ctx->Color.ColorLogicOpEnabled &&
		 ctx->Color.LogicOp != GL_COPY));
      break;

   case GL_CULL_FACE:
      FLUSH_BATCH( rmesa );
      rmesa->new_state |= R128_NEW_CULL;
      break;

   case GL_DEPTH_TEST:
      FLUSH_BATCH( rmesa );
      rmesa->new_state |= R128_NEW_DEPTH;
      break;

   case GL_DITHER:
      do {
	 GLuint t = rmesa->setup.tex_cntl_c;
	 FLUSH_BATCH( rmesa );

	 if ( ctx->Color.DitherFlag ) {
	    t |=  R128_DITHER_ENABLE;
	 } else {
	    t &= ~R128_DITHER_ENABLE;
	 }

	 if ( rmesa->setup.tex_cntl_c != t ) {
	    rmesa->setup.tex_cntl_c = t;
	    rmesa->dirty |= R128_UPLOAD_CONTEXT;
	 }
      } while (0);
      break;

   case GL_FOG:
      FLUSH_BATCH( rmesa );
      rmesa->new_state |= R128_NEW_FOG;
      break;

   case GL_COLOR_LOGIC_OP:
      FLUSH_BATCH( rmesa );
      FALLBACK( rmesa, R128_FALLBACK_LOGICOP,
		state && ctx->Color.LogicOp != GL_COPY );
      break;

   case GL_LIGHTING:
   case GL_COLOR_SUM_EXT:
      updateSpecularLighting(ctx);
      break;

   case GL_SCISSOR_TEST:
      FLUSH_BATCH( rmesa );
      rmesa->new_state |= R128_NEW_CLIP;
      break;

   case GL_STENCIL_TEST:
      FLUSH_BATCH( rmesa );
      rmesa->new_state |= R128_NEW_STENCIL;
      break;

   case GL_TEXTURE_1D:
   case GL_TEXTURE_2D:
   case GL_TEXTURE_3D:
      FLUSH_BATCH( rmesa );
      rmesa->new_state |= R128_NEW_TEXTURE;
      break;

   case GL_POLYGON_STIPPLE:
      if ( rmesa->render_primitive == GL_TRIANGLES ) {
	 FLUSH_BATCH( rmesa );
	 rmesa->setup.dp_gui_master_cntl_c &= ~R128_GMC_BRUSH_NONE;
	 if ( state ) {
	    rmesa->setup.dp_gui_master_cntl_c |=
	       R128_GMC_BRUSH_32x32_MONO_FG_LA;
	 } else {
	    rmesa->setup.dp_gui_master_cntl_c |=
	       R128_GMC_BRUSH_SOLID_COLOR;
	 }
	 rmesa->new_state |= R128_NEW_CONTEXT;
	 rmesa->dirty |= R128_UPLOAD_CONTEXT;
      }
      break;

   default:
      return;
   }
}


/* =============================================================
 * State initialization, management
 */

static void r128DDPrintDirty( const char *msg, GLuint state )
{
   fprintf( stderr,
	    "%s: (0x%x) %s%s%s%s%s\n",
	    msg,
	    state,
	    (state & R128_UPLOAD_CONTEXT)	? "context, " : "",
	    (state & R128_UPLOAD_TEX0)		? "tex0, " : "",
	    (state & R128_UPLOAD_TEX1)		? "tex1, " : "",
	    (state & R128_UPLOAD_CLIPRECTS)	? "cliprects, " : "",
	    (state & R128_UPLOAD_STIPPLE)	? "stipple, " : "" );
}

static void r128EmitTexture( r128ContextPtr rmesa, unsigned unit )
{
   r128TexObjPtr t = rmesa->CurrentTexObj[unit];
   struct drm_r128_pkt_texture *p;
   GLint i, last;

   p = (struct drm_r128_pkt_texture *)
      r128_cmdbuf_packet( &rmesa->cmdbuf, R128_PKT_TEXTURE, sizeof(*p) / 4 );
   if (!p)
      return;

   p->unit = unit;
   p->bo = r128_cmdbuf_add_bo( &rmesa->cmdbuf, t->bo,
			       R128_SUBMIT_BO_READ, true );
   /* The secondary unit takes the second texture coordinates */
   p->tex_cntl = (t->setup.tex_cntl & ~R128_SEC_SELECT_SEC_ST) |
		 (unit ? R128_SEC_SELECT_SEC_ST : 0);
   p->tex_combine_cntl = rmesa->tex_combine[unit];
   p->tex_size_pitch = t->setup.tex_size_pitch;
   p->tex_border_color = t->setup.tex_border_color;
   last = t->lastLevel - t->firstLevel;
   for (i = 0; i < R128_MAX_TEXTURE_LEVELS; i++)
      p->offset[i] = t->offsets[MIN2(i, last)];
   p->pad = 0;
}

/*
 * Emit the dirty state ahead of ndw dwords of a vertex packet.  A context
 * packet resets the clip rectangle, so it is emitted with it; the texture
 * units stay set up within a submission.
 */
GLboolean r128EmitHwState( r128ContextPtr rmesa, unsigned ndw )
{
   struct r128_renderbuffer *rb = rmesa->draw_rb;
   struct r128_renderbuffer *drb = rmesa->depth_rb;
   r128TexObjPtr t[2];
   struct r128_bo *bos[4];
   bool tex[4];
   unsigned nr_bos = 0, extra, i;

   /* Rendered texture levels may have moved to another buffer object */
   if (r128UpdateTextureRenderbuffer( rb )) {
      rmesa->dirty |= R128_UPLOAD_ALL;
      if (!rb->bo)
	 return GL_FALSE;
   }

   for (i = 0; i < 2; i++) {
      t[i] = (rmesa->setup.tex_cntl_c &
	      (i ? R128_SEC_TEXMAP_ENABLE : R128_TEXMAP_ENABLE)) ?
	     rmesa->CurrentTexObj[i] : NULL;
      if (t[i] && !t[i]->bo)
	 t[i] = NULL;
   }

   tex[nr_bos] = false;
   bos[nr_bos++] = rb->bo;
   if (drb) {
      tex[nr_bos] = false;
      bos[nr_bos++] = drb->bo;
   }
   for (i = 0; i < 2; i++) {
      if (t[i]) {
	 tex[nr_bos] = true;
	 bos[nr_bos++] = t[i]->bo;
      }
   }

   /* The texture unit only sees engine writes of earlier submissions */
   for (i = 0; i < 2; i++) {
      if (t[i] && (rmesa->dirty & (R128_UPLOAD_TEX0 << i)) &&
	  (r128_cmdbuf_bo_flags( &rmesa->cmdbuf, t[i]->bo ) &
	   R128_SUBMIT_BO_WRITE)) {
	 r128Submit( rmesa );
	 break;
      }
   }

   extra = (1 + sizeof(struct drm_r128_pkt_context) / 4) +
	   2 * (1 + sizeof(struct drm_r128_pkt_texture) / 4) +
	   (1 + sizeof(struct drm_r128_pkt_clip) / 4) +
	   (1 + sizeof(struct drm_r128_pkt_stipple) / 4) +
	   (1 + sizeof(struct drm_r128_pkt_fog_table) / 4);

   if (!r128ReserveBatch( rmesa, bos, tex, nr_bos, extra + ndw )) {
      fprintf(stderr, "r128: render target and textures exceed video memory\n");
      return GL_FALSE;
   }

   if (rmesa->dirty & R128_UPLOAD_CONTEXT)
      rmesa->dirty |= R128_UPLOAD_CLIPRECTS;

   if ( R128_DEBUG & DEBUG_VERBOSE_MSG ) {
      r128DDPrintDirty( __func__, rmesa->dirty );
   }

   if (rmesa->dirty & R128_UPLOAD_CONTEXT) {
      struct drm_r128_pkt_context *c;

      c = (struct drm_r128_pkt_context *)
	 r128_cmdbuf_packet( &rmesa->cmdbuf, R128_PKT_CONTEXT,
			     sizeof(*c) / 4 );
      if (!c)
	 return GL_FALSE;

      c->color_bo = r128_cmdbuf_add_bo( &rmesa->cmdbuf, rb->bo,
					R128_SUBMIT_BO_READ |
					R128_SUBMIT_BO_WRITE, false );
      c->color_offset = rb->offset;
      c->color_pitch = rb->pitch / rb->cpp;
      c->color_format = r128ColorFormat( rb );
      if (drb) {
	 c->depth_bo = r128_cmdbuf_add_bo( &rmesa->cmdbuf, drb->bo,
					   R128_SUBMIT_BO_READ |
					   R128_SUBMIT_BO_WRITE, false );
	 c->depth_offset = drb->offset;
	 c->depth_pitch = drb->pitch / drb->cpp;
      } else {
	 c->depth_bo = R128_NO_BO;
	 c->depth_offset = 0;
	 c->depth_pitch = 0;
      }
      c->width = rb->base.Base.Width;
      c->height = rb->base.Base.Height;
      c->dp_gui_master_cntl_c = rmesa->setup.dp_gui_master_cntl_c;
      c->z_sten_cntl_c = rmesa->setup.z_sten_cntl_c;
      c->tex_cntl_c = rmesa->setup.tex_cntl_c;
      c->misc_3d_state_cntl_reg = rmesa->setup.misc_3d_state_cntl_reg;
      c->texture_clr_cmp_clr_c = rmesa->setup.texture_clr_cmp_clr_c;
      c->texture_clr_cmp_msk_c = rmesa->setup.texture_clr_cmp_msk_c;
      c->fog_color_c = rmesa->setup.fog_color_c;
      c->constant_color_c = rmesa->setup.constant_color_c;
      c->pm4_vc_fpu_setup = rmesa->setup.pm4_vc_fpu_setup;
      c->setup_cntl = rmesa->setup.setup_cntl;
      c->dp_write_mask = rmesa->setup.dp_write_mask;
      c->sten_ref_mask_c = rmesa->setup.sten_ref_mask_c;
      c->plane_3d_mask_c = rmesa->setup.plane_3d_mask_c;
      c->scale_3d_cntl = rmesa->setup.scale_3d_cntl;
      c->pad = 0;
   }

   for (i = 0; i < 2; i++)
      if ((rmesa->dirty & (R128_UPLOAD_TEX0 << i)) && t[i])
	 r128EmitTexture( rmesa, i );

   if (rmesa->dirty & R128_UPLOAD_CLIPRECTS) {
      const GLuint x1 = MIN2(rmesa->clip.x1, rb->base.Base.Width);
      const GLuint y1 = MIN2(rmesa->clip.y1, rb->base.Base.Height);
      const GLuint x2 = MIN2(rmesa->clip.x2, rb->base.Base.Width);
      const GLuint y2 = MIN2(rmesa->clip.y2, rb->base.Base.Height);
      struct drm_r128_pkt_clip *clip;

      /* An empty scissor draws nothing, the vertices are dropped */
      if (x1 >= x2 || y1 >= y2) {
	 rmesa->dirty &= R128_UPLOAD_CLIPRECTS | R128_UPLOAD_STIPPLE |
			 R128_UPLOAD_FOG;
	 return GL_FALSE;
      }

      clip = (struct drm_r128_pkt_clip *)
	 r128_cmdbuf_packet( &rmesa->cmdbuf, R128_PKT_CLIP,
			     sizeof(*clip) / 4 );
      if (!clip)
	 return GL_FALSE;
      clip->x1 = x1;
      clip->y1 = y1;
      clip->x2 = x2;
      clip->y2 = y2;
   }

   if ((rmesa->dirty & R128_UPLOAD_FOG) && rmesa->table_fog) {
      struct drm_r128_pkt_fog_table *f;

      f = (struct drm_r128_pkt_fog_table *)
	 r128_cmdbuf_packet( &rmesa->cmdbuf, R128_PKT_FOG_TABLE,
			     sizeof(*f) / 4 );
      if (!f)
	 return GL_FALSE;
      memcpy( f->factor, rmesa->fog_table, sizeof(f->factor) );
   }

   if (rmesa->dirty & R128_UPLOAD_STIPPLE) {
      struct drm_r128_pkt_stipple *s;

      s = (struct drm_r128_pkt_stipple *)
	 r128_cmdbuf_packet( &rmesa->cmdbuf, R128_PKT_STIPPLE,
			     sizeof(*s) / 4 );
      if (!s)
	 return GL_FALSE;
      memcpy( s->mask, rmesa->stipple, sizeof(s->mask) );
   }

   /* Turn off the texture cache flushing */
   rmesa->setup.tex_cntl_c &= ~R128_TEX_CACHE_FLUSH;
   rmesa->dirty = 0;

   if (rb->base.Base.Name == 0 &&
       rmesa->glCtx.DrawBuffer->_ColorDrawBufferIndexes[0] == BUFFER_FRONT_LEFT)
      rmesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

static void r128DDPrintState( const char *msg, GLuint flags )
{
   fprintf( stderr,
	    "%s: (0x%x) %s%s%s%s%s%s%s%s%s%s\n",
	    msg,
	    flags,
	    (flags & R128_NEW_CONTEXT)	? "context, " : "",
	    (flags & R128_NEW_ALPHA)	? "alpha, " : "",
	    (flags & R128_NEW_DEPTH)	? "depth, " : "",
	    (flags & R128_NEW_FOG)	? "fog, " : "",
	    (flags & R128_NEW_CLIP)	? "clip, " : "",
	    (flags & R128_NEW_CULL)	? "cull, " : "",
	    (flags & R128_NEW_MASKS)	? "masks, " : "",
	    (flags & R128_NEW_WINDOW)	? "window, " : "",
	    (flags & R128_NEW_TEXTURE)	? "texture, " : "",
	    (flags & R128_NEW_STENCIL)	? "stencil, " : "" );
}

void r128DDUpdateHWState( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   int new_state = rmesa->new_state;

   if ( new_state )
   {
      FLUSH_BATCH( rmesa );

      rmesa->new_state = 0;

      if ( R128_DEBUG & DEBUG_VERBOSE_MSG )
	 r128DDPrintState( "r128UpdateHwState", new_state );

      /* Update the various parts of the context's state.
       */
      if ( new_state & R128_NEW_ALPHA )
	 r128UpdateAlphaMode( ctx );

      if ( new_state & R128_NEW_DEPTH )
	 r128UpdateZMode( ctx );

      if ( new_state & R128_NEW_FOG )
	 r128UpdateFogAttrib( ctx );

      if ( new_state & R128_NEW_CLIP )
	 r128UpdateClipping( ctx );

      if ( new_state & R128_NEW_CULL )
	 r128UpdateCull( ctx );

      if ( new_state & R128_NEW_MASKS )
	 r128UpdateMasks( ctx );

      if ( new_state & R128_NEW_STENCIL )
	 r128UpdateStencil( ctx );

      if ( new_state & R128_NEW_WINDOW )
	 r128CalcViewport( ctx );

      if ( new_state & R128_NEW_TEXTURE )
	 r128UpdateTextureState( ctx );
   }
}

/* Driver state derived from the core state, the per state hooks above
 * cover the same state but are not the only way it changes
 */
static void r128DDInvalidateState( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);
   GLuint new_state = ctx->NewState;

   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);

   _swrast_InvalidateState( ctx, new_state );
   _swsetup_InvalidateState( ctx, new_state );
   _tnl_InvalidateState( ctx, new_state );
   rmesa->NewGLState |= new_state;

   if (new_state & _NEW_COLOR)
      rmesa->new_state |= R128_NEW_ALPHA | R128_NEW_MASKS;
   if (new_state & _NEW_DEPTH)
      rmesa->new_state |= R128_NEW_DEPTH;
   if (new_state & (_NEW_FOG | _NEW_HINT) ||
       (ctx->Fog.Enabled && (new_state & (_NEW_PROJECTION | _NEW_VIEWPORT))))
      rmesa->new_state |= R128_NEW_FOG;
   if (new_state & _NEW_POLYGON)
      rmesa->new_state |= R128_NEW_CULL;
   if (new_state & _NEW_STENCIL)
      rmesa->new_state |= R128_NEW_STENCIL;
   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      rmesa->new_state |= R128_NEW_CLIP | R128_NEW_WINDOW;
   if (new_state & (_NEW_TEXTURE_OBJECT | _NEW_TEXTURE_STATE))
      rmesa->new_state |= R128_NEW_TEXTURE;
}

/* Validate the derived state ahead of rendering */
void r128DDValidateState( struct gl_context *ctx )
{
   r128ContextPtr rmesa = R128_CONTEXT(ctx);

   if (rmesa->NewGLState & _NEW_BUFFERS)
      r128UpdateDrawBuffer( ctx );

   if (rmesa->NewGLState & (_NEW_LIGHT | _NEW_PROGRAM))
      updateSpecularLighting( ctx );

   if (rmesa->new_state)
      r128DDUpdateHWState( ctx );
}



/* Initialize the context's hardware state.
 */
void r128DDInitState( r128ContextPtr rmesa )
{
   int depth_bpp;

   rmesa->ClearColor = 0x00000000;

   /* The 3D engine takes the depth as a float in [0,1], its 24 bit
    * mantissa limits the resolvable steps of the 32-bit depth buffer
    */
   rmesa->depth_scale = 1.0;
   switch ( rmesa->glCtx.Visual.depthBits ) {
   case 32:
      rmesa->ClearDepth = 0xffffffff;
      depth_bpp = R128_Z_PIX_WIDTH_32;
      rmesa->depth_scale = (GLfloat)0xffffffff / (GLfloat)0xffffff;
      break;
   case 24:
      rmesa->ClearDepth = 0x00ffffff;
      depth_bpp = R128_Z_PIX_WIDTH_24;
      break;
   case 16:
   default:
      rmesa->ClearDepth = 0x0000ffff;
      depth_bpp = R128_Z_PIX_WIDTH_16;
      break;
   }

   rmesa->Fallback = 0;

   /* Hardware state, the kernel fills in the destination datatype,
    * pitch/offset and clipping controls:
    */
   rmesa->setup.dp_gui_master_cntl_c = (R128_GMC_DST_PITCH_OFFSET_CNTL |
					R128_GMC_DST_CLIPPING |
					R128_GMC_BRUSH_SOLID_COLOR |
					R128_GMC_SRC_DATATYPE_COLOR |
					R128_GMC_BYTE_MSB_TO_LSB |
					R128_GMC_CONVERSION_TEMP_6500 |
					R128_ROP3_S |
					R128_DP_SRC_SOURCE_MEMORY |
					R128_GMC_3D_FCN_EN |
					R128_GMC_CLR_CMP_CNTL_DIS |
					R128_GMC_AUX_CLIP_DIS |
					R128_GMC_WR_MSK_DIS);

   rmesa->setup.z_sten_cntl_c = (depth_bpp |
				 R128_Z_TEST_LESS |
				 R128_STENCIL_TEST_ALWAYS |
				 R128_STENCIL_S_FAIL_KEEP |
				 R128_STENCIL_ZPASS_KEEP |
				 R128_STENCIL_ZFAIL_KEEP);

   rmesa->setup.tex_cntl_c = (R128_Z_WRITE_ENABLE |
			      R128_SHADE_ENABLE |
			      R128_DITHER_ENABLE |
			      R128_ALPHA_IN_TEX_COMPLETE_A |
			      R128_LIGHT_DIS |
			      R128_ALPHA_LIGHT_DIS |
			      R128_TEX_CACHE_FLUSH |
			      (0x3f << R128_LOD_BIAS_SHIFT));

   rmesa->setup.misc_3d_state_cntl_reg = (R128_MISC_SCALE_3D_TEXMAP_SHADE |
					  R128_MISC_SCALE_PIX_REPLICATE |
					  R128_ALPHA_COMB_ADD_CLAMP |
					  R128_FOG_VERTEX |
					  (R128_ALPHA_BLEND_ONE << R128_ALPHA_BLEND_SRC_SHIFT) |
					  (R128_ALPHA_BLEND_ZERO << R128_ALPHA_BLEND_DST_SHIFT) |
					  R128_ALPHA_TEST_ALWAYS);

   rmesa->setup.texture_clr_cmp_clr_c = 0x00000000;
   rmesa->setup.texture_clr_cmp_msk_c = 0xffffffff;

   rmesa->setup.fog_color_c = 0x00000000;

   rmesa->setup.pm4_vc_fpu_setup = (R128_FRONT_DIR_CCW |
				    R128_BACKFACE_SOLID |
				    R128_FRONTFACE_SOLID |
				    R128_FPU_COLOR_GOURAUD |
				    R128_FPU_SUB_PIX_4BITS |
				    R128_FPU_MODE_3D |
				    R128_TRAP_BITS_DISABLE |
				    R128_XFACTOR_2 |
				    R128_YFACTOR_2 |
				    R128_FLAT_SHADE_VERTEX_OGL |
				    R128_FPU_ROUND_TRUNCATE |
				    R128_WM_SEL_8DW);

   rmesa->setup.setup_cntl = (R128_COLOR_GOURAUD |
			      R128_PRIM_TYPE_TRI |
			      R128_TEXTURE_ST_MULT_W |
			      R128_STARTING_VERTEX_1 |
			      R128_ENDING_VERTEX_3 |
			      R128_SU_POLY_LINE_NOT_LAST |
			      R128_SUB_PIX_4BITS);

   rmesa->setup.constant_color_c = 0x00ffffff;

   rmesa->setup.dp_write_mask   = 0xffffffff;
   rmesa->setup.sten_ref_mask_c = 0xffff0000;
   rmesa->setup.plane_3d_mask_c = 0xffffffff;

   rmesa->setup.scale_3d_cntl = (R128_SCALE_DITHER_TABLE |
				 R128_TEX_CACHE_SIZE_FULL |
				 R128_DITHER_INIT_RESET |
				 R128_SCALE_3D_TEXMAP_SHADE |
				 R128_SCALE_PIX_REPLICATE |
				 R128_ALPHA_COMB_ADD_CLAMP |
				 R128_FOG_VERTEX |
				 (R128_ALPHA_BLEND_ONE << R128_ALPHA_BLEND_SRC_SHIFT) |
				 (R128_ALPHA_BLEND_ZERO << R128_ALPHA_BLEND_DST_SHIFT) |
				 R128_ALPHA_TEST_ALWAYS |
				 R128_COMPOSITE_SHADOW_CMP_EQUAL |
				 R128_TEX_MAP_ALPHA_IN_TEXTURE |
				 R128_TEX_CACHE_LINE_SIZE_4QW);

   memset( rmesa->stipple, 0xff, sizeof(rmesa->stipple) );

   rmesa->new_state = R128_NEW_ALL;
   rmesa->dirty = R128_UPLOAD_ALL;
}

/* Initialize the driver's state functions.
 */
void r128DDInitStateFuncs( struct gl_context *ctx )
{
   ctx->Driver.UpdateState		= r128DDInvalidateState;

   ctx->Driver.DrawBuffer		= r128DDDrawBuffer;
   ctx->Driver.ReadBuffer		= r128DDReadBuffer;

   ctx->Driver.ColorMask		= r128DDColorMask;
   ctx->Driver.AlphaFunc		= r128DDAlphaFunc;
   ctx->Driver.BlendEquationSeparate	= r128DDBlendEquationSeparate;
   ctx->Driver.BlendFuncSeparate	= r128DDBlendFuncSeparate;
   ctx->Driver.CullFace			= r128DDCullFace;
   ctx->Driver.FrontFace		= r128DDFrontFace;
   ctx->Driver.DepthFunc		= r128DDDepthFunc;
   ctx->Driver.DepthMask		= r128DDDepthMask;
   ctx->Driver.Enable			= r128DDEnable;
   ctx->Driver.Fogfv			= r128DDFogfv;
   ctx->Driver.LightModelfv		= r128DDLightModelfv;
   ctx->Driver.LogicOpcode		= r128DDLogicOpCode;
   ctx->Driver.PolygonStipple		= r128DDPolygonStipple;
   ctx->Driver.RenderMode		= r128DDRenderMode;
   ctx->Driver.Scissor			= r128DDScissor;
   ctx->Driver.ShadeModel		= r128DDShadeModel;
   ctx->Driver.StencilFuncSeparate	= r128DDStencilFuncSeparate;
   ctx->Driver.StencilMaskSeparate	= r128DDStencilMaskSeparate;
   ctx->Driver.StencilOpSeparate	= r128DDStencilOpSeparate;

   ctx->Driver.DepthRange		= r128DepthRange;
   ctx->Driver.Viewport			= r128Viewport;
}
