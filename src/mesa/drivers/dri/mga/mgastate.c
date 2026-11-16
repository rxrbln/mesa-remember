/*
 * Copyright 2000-2001 VA Linux Systems, Inc.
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
 * VA LINUX SYSTEMS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors:
 *    Keith Whitwell <keith@tungstengraphics.com>
 */


#include "main/mtypes.h"
#include "main/colormac.h"
#include "main/dd.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/state.h"
#include "main/viewport.h"

#include "mgacontext.h"
#include "mgadd.h"
#include "mgastate.h"
#include "mgatex.h"
#include "mgavb.h"
#include "mgatris.h"
#include "mgaioctl.h"
#include "mgaregs.h"
#include "mga_xmesa.h"

#include "swrast/swrast.h"
#include "vbo/vbo.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"
#include "swrast_setup/swrast_setup.h"


#define PACK_COLOR_888(r, g, b) (((r) << 16) | ((g) << 8) | (b))


static void updateSpecularLighting( struct gl_context *ctx );

static const GLuint mgarop_NoBLK[16] = {
   DC_atype_rpl  | 0x00000000, DC_atype_rstr | 0x00080000,
   DC_atype_rstr | 0x00040000, DC_atype_rpl  | 0x000c0000,
   DC_atype_rstr | 0x00020000, DC_atype_rstr | 0x000a0000,
   DC_atype_rstr | 0x00060000, DC_atype_rstr | 0x000e0000,
   DC_atype_rstr | 0x00010000, DC_atype_rstr | 0x00090000,
   DC_atype_rstr | 0x00050000, DC_atype_rstr | 0x000d0000,
   DC_atype_rpl  | 0x00030000, DC_atype_rstr | 0x000b0000,
   DC_atype_rstr | 0x00070000, DC_atype_rpl  | 0x000f0000
};

/* =============================================================
 * Alpha blending
 */

static void mgaDDAlphaFunc(struct gl_context *ctx, GLenum func, GLfloat ref)
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   GLubyte refByte;
   GLuint  a;

   CLAMPED_FLOAT_TO_UBYTE(refByte, ref);

   switch ( func ) {
   case GL_NEVER:
      a = AC_atmode_alt;
      refByte = 0;
      break;
   case GL_LESS:
      a = AC_atmode_alt;
      break;
   case GL_GEQUAL:
      a = AC_atmode_agte;
      break;
   case GL_LEQUAL:
      a = AC_atmode_alte;
      break;
   case GL_GREATER:
      a = AC_atmode_agt;
      break;
   case GL_NOTEQUAL:
      a = AC_atmode_ane;
      break;
   case GL_EQUAL:
      a = AC_atmode_ae;
      break;
   case GL_ALWAYS:
      a = AC_atmode_noacmp;
      break;
   default:
      a = 0;
      break;
   }

   MGA_STATECHANGE( mmesa, MGA_UPLOAD_CONTEXT );
   mmesa->hw.alpha_func = a | MGA_FIELD( AC_atref, refByte );
}

/* The blend unit adds, with one factor pair for color and alpha: no source
 * color as source and no destination color as destination factor
 */
static GLboolean mgaBlendSupported( const struct gl_context *ctx )
{
   const GLboolean alpha = ctx->Visual.alphaBits > 0;
   GLenum src = ctx->Color.Blend[0].SrcRGB;
   GLenum dst = ctx->Color.Blend[0].DstRGB;

   if (ctx->Color.Blend[0].EquationRGB != GL_FUNC_ADD ||
       (alpha && (ctx->Color.Blend[0].EquationA != GL_FUNC_ADD ||
                  ctx->Color.Blend[0].SrcA != src ||
                  ctx->Color.Blend[0].DstA != dst)))
      return GL_FALSE;

   switch (src) {
   case GL_ZERO: case GL_ONE: case GL_SRC_ALPHA: case GL_ONE_MINUS_SRC_ALPHA:
   case GL_DST_COLOR: case GL_ONE_MINUS_DST_COLOR: case GL_DST_ALPHA:
   case GL_ONE_MINUS_DST_ALPHA:
      break;
   case GL_SRC_ALPHA_SATURATE:
      /* saturate with a zero destination factor is no hardware state */
      if (alpha && dst == GL_ZERO)
         return GL_FALSE;
      break;
   default:
      return GL_FALSE;
   }
   switch (dst) {
   case GL_ZERO: case GL_ONE: case GL_SRC_ALPHA: case GL_ONE_MINUS_SRC_ALPHA:
   case GL_SRC_COLOR: case GL_ONE_MINUS_SRC_COLOR: case GL_DST_ALPHA:
   case GL_ONE_MINUS_DST_ALPHA:
      return GL_TRUE;
   default:
      return GL_FALSE;
   }
}

static void updateBlendLogicOp(struct gl_context *ctx)
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   GLboolean logicOp = ctx->Color.ColorLogicOpEnabled;

   MGA_STATECHANGE( mmesa, MGA_UPLOAD_CONTEXT );

   mmesa->hw.logicop = logicOp;
   mmesa->hw.blend_func_enable =
      (ctx->Color.BlendEnabled && !logicOp) ? ~0 : 0;

   FALLBACK( ctx, MGA_FALLBACK_BLEND,
             ctx->Color.BlendEnabled && !logicOp && !mgaBlendSupported( ctx ) );
}

static void mgaDDBlendEquationSeparate(struct gl_context *ctx, 
				       GLenum modeRGB, GLenum modeA)
{
   updateBlendLogicOp( ctx );
}

static void mgaDDBlendFuncSeparate( struct gl_context *ctx, GLenum sfactorRGB,
				    GLenum dfactorRGB, GLenum sfactorA,
				    GLenum dfactorA )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   GLuint   src;
   GLuint   dst;

   switch (ctx->Color.Blend[0].SrcRGB) {
   case GL_ZERO:
      src = AC_src_zero; break;
   case GL_SRC_ALPHA:
      src = AC_src_src_alpha; break;
   case GL_ONE:
   default:		/* never happens */
      src = AC_src_one; break;
   case GL_DST_COLOR:
      src = AC_src_dst_color; break;
   case GL_ONE_MINUS_DST_COLOR:
      src = AC_src_om_dst_color; break;
   case GL_ONE_MINUS_SRC_ALPHA:
      src = AC_src_om_src_alpha; break;
   case GL_DST_ALPHA:
      src = (ctx->Visual.alphaBits > 0)
	  ? AC_src_dst_alpha : AC_src_one;
      break;
   case GL_ONE_MINUS_DST_ALPHA:
      src = (ctx->Visual.alphaBits > 0)
	  ? AC_src_om_dst_alpha : AC_src_zero;
      break;
   case GL_SRC_ALPHA_SATURATE:
      src = (ctx->Visual.alphaBits > 0)
	  ? AC_src_src_alpha_sat : AC_src_zero;
      break;
   }

   switch (ctx->Color.Blend[0].DstRGB) {
   case GL_SRC_ALPHA:
      dst = AC_dst_src_alpha; break;
   case GL_ONE_MINUS_SRC_ALPHA:
      dst = AC_dst_om_src_alpha; break;
   default:		/* never happens */
   case GL_ZERO:
      dst = AC_dst_zero; break;
   case GL_ONE:
      dst = AC_dst_one; break;
   case GL_SRC_COLOR:
      dst = AC_dst_src_color; break;
   case GL_ONE_MINUS_SRC_COLOR:
      dst = AC_dst_om_src_color; break;
   case GL_DST_ALPHA:
      dst = (ctx->Visual.alphaBits > 0)
	  ? AC_dst_dst_alpha : AC_dst_one;
      break;
   case GL_ONE_MINUS_DST_ALPHA:
      dst = (ctx->Visual.alphaBits > 0)
	  ? AC_dst_om_dst_alpha : AC_dst_zero;
      break;
   }

   MGA_STATECHANGE( mmesa, MGA_UPLOAD_CONTEXT );
   mmesa->hw.blend_func = (src | dst);

   FALLBACK( ctx, MGA_FALLBACK_BLEND,
             ctx->Color.BlendEnabled && !ctx->Color.ColorLogicOpEnabled &&
             !mgaBlendSupported( ctx ) );
}

/* =============================================================
 * Depth testing
 */

static void mgaDDDepthFunc(struct gl_context *ctx, GLenum func)
{
   mgaContextPtr mmesa = MGA_CONTEXT( ctx );
   int zmode;

   /* GL_NEVER can't be done in h/w, use a s/w fallback */
   FALLBACK (ctx, MGA_FALLBACK_DEPTH, func == GL_NEVER && ctx->Depth.Test);

   switch (func) {
   case GL_NEVER:
   case GL_ALWAYS:
      zmode = DC_zmode_nozcmp; break;
   case GL_LESS:
      zmode = DC_zmode_zlt; break;
   case GL_LEQUAL:
      zmode = DC_zmode_zlte; break;
   case GL_EQUAL:
      zmode = DC_zmode_ze; break;
   case GL_GREATER:
      zmode = DC_zmode_zgt; break;
   case GL_GEQUAL:
      zmode = DC_zmode_zgte; break;
   case GL_NOTEQUAL:
      zmode = DC_zmode_zne; break;
   default:
      zmode = 0; break;
   }

   MGA_STATECHANGE( mmesa, MGA_UPLOAD_CONTEXT );
   mmesa->hw.zmode &= DC_zmode_MASK;
   mmesa->hw.zmode |= zmode;
}

static void mgaDDDepthMask(struct gl_context *ctx, GLboolean flag)
{
   mgaContextPtr mmesa = MGA_CONTEXT( ctx );


   MGA_STATECHANGE( mmesa, MGA_UPLOAD_CONTEXT );
   mmesa->hw.zmode &= DC_atype_MASK;
   mmesa->hw.zmode |= (flag) ? DC_atype_zi : DC_atype_i;
}


/* =============================================================
 * Fog
 */


static void mgaDDFogfv(struct gl_context *ctx, GLenum pname, const GLfloat *param)
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);

   if (pname == GL_FOG_COLOR) {
      GLuint color = PACK_COLOR_888((GLubyte)(ctx->Fog.Color[0]*255.0F), 
				    (GLubyte)(ctx->Fog.Color[1]*255.0F), 
				    (GLubyte)(ctx->Fog.Color[2]*255.0F));

      MGA_STATECHANGE(mmesa, MGA_UPLOAD_CONTEXT);   
      mmesa->setup.fogcolor = color;
   }
}


/* =============================================================
 * Scissoring
 */


/* Clip rectangle in buffer coordinates: the drawable intersected with
 * the scissor rectangle.
 */
void mgaUpdateClipping(const struct gl_context *ctx)
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   const struct gl_framebuffer *fb = ctx->DrawBuffer;
   int x1 = fb->_Xmin;
   int x2 = fb->_Xmax;
   int y1 = fb->_Ymin;
   int y2 = fb->_Ymax;

   if (_mesa_is_winsys_fbo(fb)) {
      y1 = fb->Height - fb->_Ymax;
      y2 = fb->Height - fb->_Ymin;
   }

   mmesa->clip.x1 = MAX2(x1, 0);
   mmesa->clip.y1 = MAX2(y1, 0);
   mmesa->clip.x2 = MAX2(x2, 0);
   mmesa->clip.y2 = MAX2(y2, 0);

   mmesa->dirty |= MGA_UPLOAD_CLIPRECTS;
}


static void mgaDDScissor( struct gl_context *ctx )
{
   if ( ctx->Scissor.EnableFlags ) {
      FLUSH_BATCH( MGA_CONTEXT(ctx) );	/* don't pipeline cliprect changes */
      _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);
      mgaUpdateClipping( ctx );
   }
}


/* =============================================================
 * Culling
 */


#define _CULL_DISABLE 0
#define _CULL_NEGATIVE ((1<<11)|(1<<5)|(1<<16))
#define _CULL_POSITIVE (1<<11)

static void mgaDDCullFaceFrontFace(struct gl_context *ctx, GLenum unused)
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);

   MGA_STATECHANGE( mmesa, MGA_UPLOAD_CONTEXT );
   if (ctx->Polygon.CullFlag && 
       ctx->Polygon.CullFaceMode != GL_FRONT_AND_BACK) 
   {
      mmesa->hw.cull = _CULL_NEGATIVE;

      if (ctx->Polygon.CullFaceMode == GL_FRONT)
	 mmesa->hw.cull ^= (_CULL_POSITIVE ^ _CULL_NEGATIVE);

      if (ctx->Polygon.FrontFace != GL_CCW)
	 mmesa->hw.cull ^= (_CULL_POSITIVE ^ _CULL_NEGATIVE);

      mmesa->hw.cull_dualtex = mmesa->hw.cull ^
	  (_CULL_POSITIVE ^ _CULL_NEGATIVE); /* warp bug? */
   }
   else {
      mmesa->hw.cull = _CULL_DISABLE;
      mmesa->hw.cull_dualtex = _CULL_DISABLE;
   }

   /* The hardware culls one orientation only */
   FALLBACK( ctx, MGA_FALLBACK_CULL, ctx->Polygon.CullFlag &&
	     ctx->Polygon.CullFaceMode == GL_FRONT_AND_BACK );
}


/* =============================================================
 * Masks
 */

static GLuint mgaPlaneMask( struct gl_context *ctx, GLuint cpp )
{
   GLuint mask = mgaPackColor(cpp,
			      GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 0) * 0xff,
			      GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 1) * 0xff,
			      GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 2) * 0xff,
			      GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 3) * 0xff);

   if (cpp == 2)
      mask = mask | (mask << 16);

   return mask;
}

static void mgaDDColorMask(struct gl_context *ctx, 
			   GLboolean r, GLboolean g, 
			   GLboolean b, GLboolean a )
{
   mgaContextPtr mmesa = MGA_CONTEXT( ctx );
   GLuint mask;

   if (!mmesa->draw_rb)
      return;

   mask = mgaPlaneMask(ctx, mmesa->draw_rb->cpp);
   if (mmesa->setup.plnwt != mask) {
      MGA_STATECHANGE( mmesa, MGA_UPLOAD_CONTEXT );
      mmesa->setup.plnwt = mask;      
   }
}


/* =============================================================
 * Polygon state
 */

static int mgaStipples[16] = {
   0xffff,
   0xa5a5,
   0x5a5a,
   0xa0a0,
   0x5050,
   0x0a0a,
   0x0505,
   0x8020,
   0x0401,
   0x1040,
   0x0208,
   0x0802,
   0x4010,
   0x0104,
   0x2080,
   0x0000
};

/**
 * The MGA supports a subset of possible 4x4 stipples natively, GL
 * wants 32x32.  Fortunately stipple is usually a repeating pattern.
 *
 * \param ctx GL rendering context to be affected
 * \param mask Pointer to the 32x32 stipple mask
 */

static void mgaDDPolygonStipple( struct gl_context *ctx, const GLubyte *mask )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   const GLubyte *m = mask;
   GLubyte p[4];
   int i,j,k;
   int active = (ctx->Polygon.StippleFlag && 
		 mmesa->raster_primitive == GL_TRIANGLES);
   GLuint stipple;

   FLUSH_BATCH(mmesa);
   mmesa->haveHwStipple = 0;

   if (active) {
      mmesa->dirty |= MGA_UPLOAD_CONTEXT;
      mmesa->setup.dwgctl &= ~(0xf<<20);
   }

   p[0] = mask[0] & 0xf; p[0] |= p[0] << 4;
   p[1] = mask[4] & 0xf; p[1] |= p[1] << 4;
   p[2] = mask[8] & 0xf; p[2] |= p[2] << 4;
   p[3] = mask[12] & 0xf; p[3] |= p[3] << 4;

   for (k = 0 ; k < 8 ; k++)
      for (j = 0 ; j < 4; j++)
	 for (i = 0 ; i < 4 ; i++)
	    if (*m++ != p[j]) {
	       return;
	    }

   stipple = ( ((p[0] & 0xf) << 0) |
	       ((p[1] & 0xf) << 4) |
	       ((p[2] & 0xf) << 8) |
	       ((p[3] & 0xf) << 12) );

   for (i = 0 ; i < 16 ; i++)
      if (mgaStipples[i] == stipple) {
	 mmesa->poly_stipple = i<<20;
	 mmesa->haveHwStipple = 1;
	 break;
      }
   
   if (active) {
      mmesa->setup.dwgctl &= ~(0xf<<20);
      mmesa->setup.dwgctl |= mmesa->poly_stipple;
   }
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
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   unsigned int specen;

   specen = _mesa_need_secondary_color(ctx) ? TMC_specen_enable : 0;

   if ( specen != mmesa->hw.specen ) {
      mmesa->hw.specen = specen;
      mmesa->dirty |= MGA_UPLOAD_TEX0 | MGA_UPLOAD_TEX1;
      /* untextured primitives need the color sum texture, see mga_texstate.c */
      mmesa->NewGLState |= _NEW_TEXTURE;
   }
}


/* =============================================================
 * Materials
 */


static void mgaDDLightModelfv(struct gl_context *ctx, GLenum pname,
			      const GLfloat *param)
{
   if (pname == GL_LIGHT_MODEL_COLOR_CONTROL) {
      FLUSH_BATCH( MGA_CONTEXT(ctx) );
      updateSpecularLighting( ctx );
   }
}


/* =============================================================
 * Stencil
 */


static void
mgaDDStencilFuncSeparate(struct gl_context *ctx, GLenum face, GLenum func, GLint ref,
                         GLuint mask)
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   GLuint  stencil;
   GLuint  stencilctl;

   stencil = MGA_FIELD( S_sref, ref ) | MGA_FIELD( S_smsk, mask );
   switch (func)
   {
   case GL_NEVER:
      stencilctl = SC_smode_snever;
      break;
   case GL_LESS:
      stencilctl = SC_smode_slt;
      break;
   case GL_LEQUAL:
      stencilctl = SC_smode_slte;
      break;
   case GL_GREATER:
      stencilctl = SC_smode_sgt;
      break;
   case GL_GEQUAL:
      stencilctl = SC_smode_sgte;
      break;
   case GL_NOTEQUAL:
      stencilctl = SC_smode_sne;
      break;
   case GL_EQUAL:
      stencilctl = SC_smode_se;
      break;
   case GL_ALWAYS:
   default:
      stencilctl = SC_smode_salways;
      break;
   }

   MGA_STATECHANGE( mmesa, MGA_UPLOAD_CONTEXT );
   mmesa->hw.stencil &= (S_sref_MASK & S_smsk_MASK);
   mmesa->hw.stencil |= stencil;
   mmesa->hw.stencilctl &= SC_smode_MASK;
   mmesa->hw.stencilctl |= stencilctl;
}

static void
mgaDDStencilMaskSeparate(struct gl_context *ctx, GLenum face, GLuint mask)
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);

   MGA_STATECHANGE( mmesa, MGA_UPLOAD_CONTEXT );
   mmesa->hw.stencil &= S_swtmsk_MASK;
   mmesa->hw.stencil |= MGA_FIELD( S_swtmsk, mask );
}

static void
mgaDDStencilOpSeparate(struct gl_context *ctx, GLenum face, GLenum fail, GLenum zfail,
                       GLenum zpass)
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   GLuint  stencilctl;

   stencilctl = 0;
   switch (ctx->Stencil.FailFunc[0])
   {
   case GL_KEEP:
      stencilctl |= SC_sfailop_keep;
      break;
   case GL_ZERO:
      stencilctl |= SC_sfailop_zero;
      break;
   case GL_REPLACE:
      stencilctl |= SC_sfailop_replace;
      break;
   case GL_INCR:
      stencilctl |= SC_sfailop_incrsat;
      break;
   case GL_DECR:
      stencilctl |= SC_sfailop_decrsat;
      break;
   case GL_INCR_WRAP:
      stencilctl |= SC_sfailop_incr;
      break;
   case GL_DECR_WRAP:
      stencilctl |= SC_sfailop_decr;
      break;
   case GL_INVERT:
      stencilctl |= SC_sfailop_invert;
      break;
   default:
      break;
   }

   switch (ctx->Stencil.ZFailFunc[0])
   {
   case GL_KEEP:
      stencilctl |= SC_szfailop_keep;
      break;
   case GL_ZERO:
      stencilctl |= SC_szfailop_zero;
      break;
   case GL_REPLACE:
      stencilctl |= SC_szfailop_replace;
      break;
   case GL_INCR:
      stencilctl |= SC_szfailop_incrsat;
      break;
   case GL_DECR:
      stencilctl |= SC_szfailop_decrsat;
      break;
   case GL_INCR_WRAP:
      stencilctl |= SC_szfailop_incr;
      break;
   case GL_DECR_WRAP:
      stencilctl |= SC_szfailop_decr;
      break;
   case GL_INVERT:
      stencilctl |= SC_szfailop_invert;
      break;
   default:
      break;
   }

   switch (ctx->Stencil.ZPassFunc[0])
   {
   case GL_KEEP:
      stencilctl |= SC_szpassop_keep;
      break;
   case GL_ZERO:
      stencilctl |= SC_szpassop_zero;
      break;
   case GL_REPLACE:
      stencilctl |= SC_szpassop_replace;
      break;
   case GL_INCR:
      stencilctl |= SC_szpassop_incrsat;
      break;
   case GL_DECR:
      stencilctl |= SC_szpassop_decrsat;
      break;
   case GL_INCR_WRAP:
      stencilctl |= SC_szpassop_incr;
      break;
   case GL_DECR_WRAP:
      stencilctl |= SC_szpassop_decr;
      break;
   case GL_INVERT:
      stencilctl |= SC_szpassop_invert;
      break;
   default:
      break;
   }

   MGA_STATECHANGE( mmesa, MGA_UPLOAD_CONTEXT );
   mmesa->hw.stencilctl &= (SC_sfailop_MASK & SC_szfailop_MASK 
			    & SC_szpassop_MASK);
   mmesa->hw.stencilctl |= stencilctl;
}


/* =============================================================
 * Window position and viewport transformation
 */

void mgaCalcViewport( struct gl_context *ctx )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   float scale[3], translate[3];

   _mesa_get_viewport_xform(ctx, 0, scale, translate);

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      scale[1] = -scale[1];
      translate[1] = ctx->DrawBuffer->Height - translate[1];
   }

   /* See also SUBPIXEL_X/Y, the WARP expects depth in [0, 1].
    */
   translate[0] += SUBPIXEL_X;
   translate[1] += SUBPIXEL_Y;

   /* The hardware stores z * 2^n, scale to z * (2^n - 1) like clears and
    * readbacks so equal depths compare equal
    */
   _math_matrix_viewport(&mmesa->ViewportMatrix, scale, translate,
			 ctx->DrawBuffer->_DepthMaxF /
			 (ctx->DrawBuffer->_DepthMaxF + 1.0f));
}

static void mgaViewport( struct gl_context *ctx )
{
   mgaCalcViewport( ctx );
}

static void mgaDepthRange( struct gl_context *ctx )
{
   mgaCalcViewport( ctx );
}


/* =============================================================
 * Miscellaneous
 */

/* Fallback to swrast for select and feedback.
 */
static void mgaRenderMode( struct gl_context *ctx, GLenum mode )
{
   FALLBACK( ctx, MGA_FALLBACK_RENDERMODE, (mode != GL_RENDER) );
}


static void mgaDDLogicOp( struct gl_context *ctx, enum gl_logicop_mode opcode )
{
   mgaContextPtr mmesa = MGA_CONTEXT( ctx );

   MGA_STATECHANGE( mmesa, MGA_UPLOAD_CONTEXT );
   mmesa->hw.rop = mgarop_NoBLK[ opcode & 0x0f ];
}


/* Select the render target, falling back to software for buffers the
 * hardware can not render to.
 */
void mgaUpdateDrawBuffer( struct gl_context *ctx )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct mga_renderbuffer *rb = NULL;
   struct mga_renderbuffer *drb = NULL;
   GLboolean fallback = GL_FALSE;

   FLUSH_BATCH( mmesa );

   if (!_mesa_is_winsys_fbo(fb) || fb->_NumColorDrawBuffers != 1) {
      /* GL_NONE or GL_FRONT_AND_BACK or user framebuffer objects */
      fallback = GL_TRUE;
   } else {
      switch ( fb->_ColorDrawBufferIndexes[0] ) {
      case BUFFER_FRONT_LEFT:
      case BUFFER_BACK_LEFT:
	 rb = mga_renderbuffer(fb->_ColorDrawBuffers[0]);
	 break;
      default:
	 fallback = GL_TRUE;
	 break;
      }
   }

   /* The PITCH register is shared by color and depth buffer */
   if (rb && (!rb->bo || (rb->cpp != 2 && rb->cpp != 4) ||
	      (rb->pitch / rb->cpp) % 32 || rb->pitch / rb->cpp >= 4096 ||
	      rb->base.Base.Width > rb->pitch / rb->cpp ||
	      rb->base.Base.Height > 4096))
      fallback = GL_TRUE;

   if (rb && !fallback && fb->Visual.depthBits) {
      drb = ((struct mga_framebuffer *) fb)->depth_rb;
      if (!drb || !drb->bo ||
	  drb->pitch / drb->cpp != rb->pitch / rb->cpp)
	 fallback = GL_TRUE;
   }

   if (fallback) {
      rb = NULL;
      drb = NULL;
   }

   if (rb != mmesa->draw_rb || drb != mmesa->depth_rb)
      mmesa->dirty |= MGA_UPLOAD_CONTEXT | MGA_UPLOAD_CLIPRECTS;

   mmesa->draw_rb = rb;
   mmesa->depth_rb = drb;

   if (rb) {
      mmesa->setup.maccess &= MA_pwidth_MASK;
      mmesa->setup.maccess |= (rb->cpp == 2) ? MA_pwidth_16 : MA_pwidth_32;
      mmesa->setup.plnwt = mgaPlaneMask(ctx, rb->cpp);
   }

   /* Without depth buffer zwidth must not exceed the color cpp */
   mmesa->setup.maccess &= MA_zwidth_MASK;
   if (drb)
      mmesa->setup.maccess |= (drb->cpp == 2) ? MA_zwidth_16 :
                              MGA_IS_G200(mmesa) ? MA_zwidth_32 : MA_zwidth_24;

   mgaUpdateClipping( ctx );
   mgaCalcViewport( ctx );

   FALLBACK( ctx, MGA_FALLBACK_DRAW_BUFFER, fallback );
}


/* Window front buffers are only requested from the loader while used */
static void mgaDDDrawBuffer(struct gl_context *ctx )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   __DRIcontext *driContext = mmesa->driContext;

   if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer) &&
       driContext->driDrawablePriv)
      mga_update_renderbuffers( driContext, driContext->driDrawablePriv );

   mgaUpdateDrawBuffer( ctx );
}


static void mgaDDReadBuffer(struct gl_context *ctx, GLenum mode )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   __DRIcontext *driContext = mmesa->driContext;

   if (_mesa_is_front_buffer_reading(ctx->ReadBuffer) &&
       driContext->driReadablePriv)
      mga_update_renderbuffers( driContext, driContext->driReadablePriv );
}


/* =============================================================
 * State enable/disable
 */


static void mgaDDEnable(struct gl_context *ctx, GLenum cap, GLboolean state)
{
   mgaContextPtr mmesa = MGA_CONTEXT( ctx );

   switch(cap) {
   case GL_DITHER:
      MGA_STATECHANGE( mmesa, MGA_UPLOAD_CONTEXT );
      if (!ctx->Color.DitherFlag)
	 mmesa->setup.maccess |= MA_nodither_enable;
      else
	 mmesa->setup.maccess &= ~MA_nodither_enable;
      break;
   case GL_LIGHTING:
   case GL_COLOR_SUM_EXT:
      FLUSH_BATCH( mmesa );
      updateSpecularLighting( ctx );
      break;
   case GL_ALPHA_TEST:
      MGA_STATECHANGE( mmesa, MGA_UPLOAD_CONTEXT );
      mmesa->hw.alpha_func_enable = (state) ? ~0 : 0;
      break;
   case GL_DEPTH_TEST:
      MGA_STATECHANGE( mmesa, MGA_UPLOAD_CONTEXT );
      mmesa->hw.depth_test = state;
      FALLBACK (ctx, MGA_FALLBACK_DEPTH,
		ctx->Depth.Func == GL_NEVER && ctx->Depth.Test);
      break;

   case GL_SCISSOR_TEST:
      FLUSH_BATCH( mmesa );
      _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);
      mgaUpdateClipping( ctx );
      break;

   case GL_FOG:
      MGA_STATECHANGE( mmesa, MGA_UPLOAD_CONTEXT );
      if (ctx->Fog.Enabled) 
	 mmesa->setup.maccess |= MA_fogen_enable;
      else
	 mmesa->setup.maccess &= ~MA_fogen_enable;
      break;
   case GL_CULL_FACE:
      mgaDDCullFaceFrontFace( ctx, 0 );
      break;
   case GL_TEXTURE_1D:
   case GL_TEXTURE_2D:
   case GL_TEXTURE_3D:
      break;
   case GL_POLYGON_STIPPLE:
      if (mmesa->haveHwStipple && mmesa->raster_primitive == GL_TRIANGLES) {
	 MGA_STATECHANGE( mmesa, MGA_UPLOAD_CONTEXT );
	 mmesa->setup.dwgctl &= ~(0xf<<20);
	 if (state)
	    mmesa->setup.dwgctl |= mmesa->poly_stipple;
      }
      break;

   case GL_BLEND:
   case GL_COLOR_LOGIC_OP:
      updateBlendLogicOp( ctx );
      break;

   case GL_STENCIL_TEST:
      MGA_STATECHANGE( mmesa, MGA_UPLOAD_CONTEXT );
      if (mmesa->hw_stencil) {
	 mmesa->hw.stencil_enable = ( state ) ? ~0 : 0;
      }
      else {
	 FALLBACK( ctx, MGA_FALLBACK_STENCIL, state );
      }
      break;
   default:
      break;
   }
}


/* =============================================================
 */

static void mgaDDPrintDirty( const char *msg, GLuint state )
{
   fprintf(stderr, "%s (0x%03x): %s%s%s%s%s\n",
	   msg,
	   (unsigned int) state,
	   (state & MGA_UPLOAD_CONTEXT)    ? "upload-ctx " : "",
	   (state & MGA_UPLOAD_TEX0)       ? "upload-tex0 " : "",
	   (state & MGA_UPLOAD_TEX1)       ? "upload-tex1 " : "",
	   (state & MGA_UPLOAD_PIPE)       ? "upload-pipe " : "",
	   (state & MGA_UPLOAD_CLIPRECTS)  ? "upload-clip " : ""
      );
}

static void mgaEmitTexture( mgaContextPtr mmesa, int unit )
{
   mgaTextureObject_t *t = mmesa->CurrentTexObj[unit];
   struct drm_mga_pkt_texture *tex;

   tex = (struct drm_mga_pkt_texture *)
      mga_cmdbuf_packet( &mmesa->cmdbuf, MGA_PKT_TEXTURE, sizeof(*tex) / 4 );
   if (!tex)
      return;

   tex->unit = unit;
   tex->bo = mga_cmdbuf_add_bo( &mmesa->cmdbuf, t->bo, MGA_SUBMIT_BO_READ,
				 true );
   tex->texorg[0] = t->setup.texorg;
   tex->texorg[1] = t->setup.texorg1;
   tex->texorg[2] = t->setup.texorg2;
   tex->texorg[3] = t->setup.texorg3;
   tex->texorg[4] = t->setup.texorg4;
   tex->reloc_mask = t->reloc_mask;
   tex->texctl = t->setup.texctl;
   tex->texctl2 = (t->setup.texctl2 & ~TMC_specen_enable) | mmesa->hw.specen;
   tex->texfilter = t->setup.texfilter;
   tex->texbordercol = t->setup.texbordercol;
   tex->texwidth = t->setup.texwidth;
   tex->texheight = t->setup.texheight;
}

/* Emit the dirty state ahead of ndw dwords of vertex data.
 */
GLboolean mgaEmitHwState( mgaContextPtr mmesa, unsigned ndw )
{
   struct mga_renderbuffer *rb = mmesa->draw_rb;
   struct mga_renderbuffer *drb = mmesa->depth_rb;
   struct mga_bo *bos[4];
   bool tex[4];
   unsigned nr_bos = 0, extra, i;

   tex[nr_bos] = false;
   bos[nr_bos++] = rb->bo;
   if (drb) {
      tex[nr_bos] = false;
      bos[nr_bos++] = drb->bo;
   }
   for (i = 0; i < 2; i++) {
      if (mmesa->CurrentTexObj[i]) {
	 tex[nr_bos] = true;
	 bos[nr_bos++] = mmesa->CurrentTexObj[i]->bo;
      }
   }

   extra = (1 + sizeof(struct drm_mga_pkt_context) / 4) +
	   2 * (1 + sizeof(struct drm_mga_pkt_texture) / 4) +
	   (1 + sizeof(struct drm_mga_pkt_pipe) / 4) +
	   (1 + sizeof(struct drm_mga_pkt_clip) / 4);

   if (!mgaReserveBatch( mmesa, bos, tex, nr_bos, extra + ndw )) {
      fprintf(stderr, "mga: render target and textures exceed video memory\n");
      return GL_FALSE;
   }

   if (MGA_DEBUG & DEBUG_VERBOSE_MSG)
      mgaDDPrintDirty( __func__, mmesa->dirty );

   if (mmesa->dirty & MGA_UPLOAD_CONTEXT) {
      struct drm_mga_pkt_context *c;

      mmesa->setup.wflag = _CULL_DISABLE;
      if (mmesa->raster_primitive == GL_TRIANGLES) {
	 if (mmesa->hw.dualtex) {
	    mmesa->setup.wflag = mmesa->hw.cull_dualtex;
	 }
	 else {
	    mmesa->setup.wflag = mmesa->hw.cull;
	 }
      }

      mmesa->setup.stencil = mmesa->hw.stencil 
	  & mmesa->hw.stencil_enable;
      mmesa->setup.stencilctl = mmesa->hw.stencilctl
	  & mmesa->hw.stencil_enable;

      /* If depth testing is not enabled, then use the no Z-compare / no
       * Z-write mode.  Otherwise, use whatever is set in hw.zmode.
       */
      mmesa->setup.dwgctl &= (DC_zmode_MASK & DC_atype_MASK);
      mmesa->setup.dwgctl |= (mmesa->hw.depth_test && drb)
	  ? mmesa->hw.zmode : (DC_zmode_nozcmp | DC_atype_i);

      mmesa->setup.dwgctl &= DC_bop_MASK;
      mmesa->setup.dwgctl |= mmesa->hw.logicop
	  ? mmesa->hw.rop : mgarop_NoBLK[ GL_COPY & 0x0f ];

      mmesa->setup.alphactrl &= AC_src_MASK & AC_dst_MASK & AC_atmode_MASK
	 & AC_atref_MASK & AC_alphasel_MASK;
      mmesa->setup.alphactrl |= 
	 (mmesa->hw.alpha_func & mmesa->hw.alpha_func_enable) |
	 (mmesa->hw.blend_func & mmesa->hw.blend_func_enable) |
	 ((AC_src_one | AC_dst_zero) & ~mmesa->hw.blend_func_enable) |
	 mmesa->hw.alpha_sel;

      c = (struct drm_mga_pkt_context *)
	 mga_cmdbuf_packet( &mmesa->cmdbuf, MGA_PKT_CONTEXT, sizeof(*c) / 4 );
      if (!c)
	 return GL_FALSE;

      c->color_bo = mga_cmdbuf_add_bo( &mmesa->cmdbuf, rb->bo,
				       MGA_SUBMIT_BO_WRITE, false );
      c->color_offset = 0;
      if (drb) {
	 c->depth_bo = mga_cmdbuf_add_bo( &mmesa->cmdbuf, drb->bo,
					  MGA_SUBMIT_BO_READ |
					  MGA_SUBMIT_BO_WRITE, false );
	 c->depth_offset = 0;
      } else {
	 c->depth_bo = MGA_NO_BO;
	 c->depth_offset = 0;
      }
      c->pitch = rb->pitch / rb->cpp;
      c->width = rb->base.Base.Width;
      c->height = rb->base.Base.Height;
      c->maccess = mmesa->setup.maccess;
      c->plnwt = mmesa->setup.plnwt;
      c->dwgctl = mmesa->setup.dwgctl;
      c->alphactrl = mmesa->setup.alphactrl;
      c->fogcolor = mmesa->setup.fogcolor;
      c->wflag = mmesa->setup.wflag;
      c->tdualstage0 = mmesa->setup.tdualstage0;
      c->tdualstage1 = mmesa->setup.tdualstage1;
      c->fcol = mmesa->setup.fcol;
      c->stencil = mmesa->setup.stencil;
      c->stencilctl = mmesa->setup.stencilctl;

      mmesa->dirty |= MGA_UPLOAD_CLIPRECTS;
   }

   if ((mmesa->dirty & MGA_UPLOAD_TEX0) && mmesa->CurrentTexObj[0])
      mgaEmitTexture( mmesa, 0 );

   if ((mmesa->dirty & MGA_UPLOAD_TEX1) && mmesa->CurrentTexObj[1] &&
       MGA_IS_G400(mmesa))
      mgaEmitTexture( mmesa, 1 );

   if (mmesa->dirty & MGA_UPLOAD_PIPE) {
      struct drm_mga_pkt_pipe *pipe = (struct drm_mga_pkt_pipe *)
	 mga_cmdbuf_packet( &mmesa->cmdbuf, MGA_PKT_PIPE, sizeof(*pipe) / 4 );
      if (!pipe)
	 return GL_FALSE;
      pipe->pipe = mmesa->vertex_format;
   }

   if (mmesa->dirty & MGA_UPLOAD_CLIPRECTS) {
      const GLuint x1 = MIN2(mmesa->clip.x1, rb->base.Base.Width);
      const GLuint y1 = MIN2(mmesa->clip.y1, rb->base.Base.Height);
      const GLuint x2 = MIN2(mmesa->clip.x2, rb->base.Base.Width);
      const GLuint y2 = MIN2(mmesa->clip.y2, rb->base.Base.Height);
      struct drm_mga_pkt_clip *clip;

      /* An empty scissor draws nothing, the vertices are dropped */
      if (x1 >= x2 || y1 >= y2) {
	 mmesa->dirty = MGA_UPLOAD_CLIPRECTS;
	 return GL_FALSE;
      }

      clip = (struct drm_mga_pkt_clip *)
	 mga_cmdbuf_packet( &mmesa->cmdbuf, MGA_PKT_CLIP, sizeof(*clip) / 4 );
      if (!clip)
	 return GL_FALSE;
      clip->x1 = x1;
      clip->y1 = y1;
      clip->x2 = x2;
      clip->y2 = y2;
   }

   mmesa->dirty = 0;

   if (rb->base.Base.Name == 0 &&
       mmesa->glCtx.DrawBuffer->_ColorDrawBufferIndexes[0] == BUFFER_FRONT_LEFT)
      mmesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

/* =============================================================
 */


/* The state validated below; other changes (e.g. pixel store) keep the batch */
#define MGA_VALIDATED_STATE (_NEW_BUFFERS | _NEW_SCISSOR | _NEW_VIEWPORT |	\
			     _NEW_TEXTURE | _MGA_NEW_RASTERSETUP |		\
			     _MGA_NEW_RENDERSTATE)

void mgaDDValidateState( struct gl_context *ctx )
{
   mgaContextPtr mmesa = MGA_CONTEXT( ctx );

   if (!(mmesa->NewGLState & MGA_VALIDATED_STATE)) {
      mmesa->NewGLState = 0;
      return;
   }

   FLUSH_BATCH( mmesa );

   if (mmesa->NewGLState & _NEW_BUFFERS) {
      mgaUpdateDrawBuffer(ctx);
   }

   if (mmesa->NewGLState & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT)) {
      mgaUpdateClipping(ctx);
      mgaCalcViewport(ctx);
   }

   if (mmesa->NewGLState & _NEW_TEXTURE) {
      mgaUpdateTextureState(ctx);
      if (mmesa->hw.dualtex != (ctx->Texture._EnabledCoordUnits == 0x3)) {
	 mmesa->hw.dualtex = !mmesa->hw.dualtex;
	 mmesa->dirty |= MGA_UPLOAD_CONTEXT;
      }
   }

   if (!mmesa->Fallback) {
      if (mmesa->NewGLState & _MGA_NEW_RASTERSETUP) {
         mgaChooseVertexState( ctx );
      }

      if (mmesa->NewGLState & _MGA_NEW_RENDERSTATE) {
         mgaChooseRenderState( ctx );
      }
   }

   mmesa->NewGLState = 0;
}


static void mgaDDInvalidateState( struct gl_context *ctx )
{
   GLuint new_state = ctx->NewState;

   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);

   _swrast_InvalidateState( ctx, new_state );
   _swsetup_InvalidateState( ctx, new_state );
   _tnl_InvalidateState( ctx, new_state );
   MGA_CONTEXT(ctx)->NewGLState |= new_state;
}


static void mgaRunPipeline( struct gl_context *ctx )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);

   mgaPrepareRender( mmesa );

   if (mmesa->NewGLState) {
      mgaDDValidateState( ctx );
   }

   _tnl_run_pipeline( ctx );
}


void mgaInitState( mgaContextPtr mmesa )
{
   struct gl_context *ctx = &mmesa->glCtx;

   mmesa->setup.maccess = (MA_memreset_disable |
			   MA_fogen_disable |
			   MA_tlutload_disable |
			   MA_nodither_disable |
			   MA_dit555_disable);
   if (driQueryOptioni (&mmesa->optionCache, "color_reduction") !=
       DRI_CONF_COLOR_REDUCTION_DITHER)
      mmesa->setup.maccess |= MA_nodither_enable;

   mmesa->hw.blend_func = AC_src_one | AC_dst_zero;
   mmesa->hw.blend_func_enable = 0;
   mmesa->hw.alpha_func = AC_atmode_noacmp | MGA_FIELD( AC_atref, 0x00 );
   mmesa->hw.alpha_func_enable = 0;
   mmesa->hw.rop = mgarop_NoBLK[ GL_COPY & 0x0f ];
   mmesa->hw.zmode = DC_zmode_zlt | DC_atype_zi;
   mmesa->hw.stencil = MGA_FIELD( S_sref, 0x00) | MGA_FIELD( S_smsk, 0xff ) |
      MGA_FIELD( S_swtmsk, 0xff );
   mmesa->hw.stencilctl = SC_smode_salways | SC_sfailop_keep 
      | SC_szfailop_keep | SC_szpassop_keep;
   mmesa->hw.stencil_enable = 0;
   mmesa->hw.cull = _CULL_DISABLE;
   mmesa->hw.cull_dualtex = _CULL_DISABLE;
   mmesa->hw.specen = 0;
   mmesa->hw.depth_test = ctx->Depth.Test;
   mmesa->hw.logicop = ctx->Color.ColorLogicOpEnabled;
   mmesa->hw.dualtex = GL_FALSE;
   mmesa->hw.alpha_sel = AC_alphasel_diffused;

   mmesa->setup.dwgctl = (DC_opcod_trap |
			  DC_linear_xy |
			  DC_solid_disable |
			  DC_arzero_disable |
			  DC_sgnzero_disable |
			  DC_shftzero_enable |
			  MGA_FIELD( DC_bop, 0xC ) |
			  MGA_FIELD( DC_trans, 0x0 ) |
			  DC_bltmod_bmonolef |
			  DC_pattern_disable |
			  DC_transc_disable |
			  DC_clipdis_disable);

   mmesa->setup.plnwt = ~0;
   mmesa->setup.alphactrl = (AC_amode_alpha_channel |
			     AC_astipple_disable |
			     AC_aten_disable);

   mmesa->setup.fogcolor = PACK_COLOR_888((GLubyte)(ctx->Fog.Color[0]*255.0F),
					  (GLubyte)(ctx->Fog.Color[1]*255.0F),
					  (GLubyte)(ctx->Fog.Color[2]*255.0F));

   mmesa->setup.wflag = 0;
   mmesa->setup.tdualstage0 = 0;
   mmesa->setup.tdualstage1 = 0;
   mmesa->setup.fcol = 0;
   mmesa->dirty |= MGA_UPLOAD_ALL;

   mmesa->envcolor[0] = 0;
   mmesa->envcolor[1] = 0;
}


void mgaDDInitStateFuncs( struct gl_context *ctx )
{
   ctx->Driver.UpdateState = mgaDDInvalidateState;
   ctx->Driver.Enable = mgaDDEnable;
   ctx->Driver.LightModelfv = mgaDDLightModelfv;
   ctx->Driver.AlphaFunc = mgaDDAlphaFunc;
   ctx->Driver.BlendEquationSeparate = mgaDDBlendEquationSeparate;
   ctx->Driver.BlendFuncSeparate = mgaDDBlendFuncSeparate;
   ctx->Driver.DepthFunc = mgaDDDepthFunc;
   ctx->Driver.DepthMask = mgaDDDepthMask;
   ctx->Driver.Fogfv = mgaDDFogfv;
   ctx->Driver.Scissor = mgaDDScissor;
   ctx->Driver.CullFace = mgaDDCullFaceFrontFace;
   ctx->Driver.FrontFace = mgaDDCullFaceFrontFace;
   ctx->Driver.ColorMask = mgaDDColorMask;

   ctx->Driver.DrawBuffer = mgaDDDrawBuffer;
   ctx->Driver.ReadBuffer = mgaDDReadBuffer;
   ctx->Driver.LogicOpcode = mgaDDLogicOp;

   ctx->Driver.PolygonStipple = mgaDDPolygonStipple;

   ctx->Driver.StencilFuncSeparate = mgaDDStencilFuncSeparate;
   ctx->Driver.StencilMaskSeparate = mgaDDStencilMaskSeparate;
   ctx->Driver.StencilOpSeparate = mgaDDStencilOpSeparate;

   ctx->Driver.DepthRange = mgaDepthRange;
   ctx->Driver.Viewport = mgaViewport;
   ctx->Driver.RenderMode = mgaRenderMode;

   TNL_CONTEXT(ctx)->Driver.RunPipeline = mgaRunPipeline;
}
