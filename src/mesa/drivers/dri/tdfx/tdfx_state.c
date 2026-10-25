/* -*- mode: c; c-basic-offset: 3 -*-
 *
 * Copyright 2000 VA Linux Systems Inc., Fremont, California.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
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
 * VA LINUX SYSTEMS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF
 * OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/*
 * New fixes:
 *	Daniel Borca <dborca@users.sourceforge.net>, 19 Jul 2004
 *
 * Original rewrite:
 *	Gareth Hughes <gareth@valinux.com>, 29 Sep - 1 Oct 2000
 *
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *	Brian Paul <brianp@valinux.com>
 *      Keith Whitwell <keith@tungstengraphics.com> (port to 3.5)
 *
 */

#include <math.h>

#include "main/mtypes.h"
#include "main/colormac.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/stencil.h"
#include "main/viewport.h"

#include "swrast/swrast.h"
#include "vbo/vbo.h"
#include "tnl/tnl.h"
#include "tnl/t_pipeline.h"
#include "swrast_setup/swrast_setup.h"

#include "tdfx_context.h"
#include "tdfx_regs.h"
#include "tdfx_state.h"
#include "tdfx_tex.h"
#include "tdfx_texman.h"
#include "tdfx_texstate.h"
#include "tdfx_render.h"
#include "tdfx_tris.h"
#include "tdfx_vb.h"


/* GL comparison functions map onto the 3 bit function fields directly */
#define TDFX_CMP(func)	((func) - GL_NEVER)

static GLboolean tdfxDstAlpha( const tdfxContextPtr fxMesa )
{
   return fxMesa->haveHwAlpha;
}

/* =============================================================
 * Alpha test and blending, alphaMode (spec 8.22)
 */

/* Blend factor code for the color channels, -1 if not provided */
static int blendFactorRGB( GLenum factor, GLboolean src, GLboolean napalm,
                           GLboolean dstAlpha )
{
   switch (factor) {
   case GL_ZERO:
      return SST_A_ZERO;
   case GL_ONE:
      return SST_A_ONE;
   case GL_SRC_ALPHA:
      return SST_A_SRC_ALPHA;
   case GL_ONE_MINUS_SRC_ALPHA:
      return SST_A_OMSRC_ALPHA;
   case GL_DST_ALPHA:
      return dstAlpha ? SST_A_DST_ALPHA : SST_A_ONE;
   case GL_ONE_MINUS_DST_ALPHA:
      return dstAlpha ? SST_A_OMDST_ALPHA : SST_A_ZERO;
   case GL_DST_COLOR:
      return src ? SST_A_COLOR : napalm ? SST_A_SAME_COLOR : -1;
   case GL_ONE_MINUS_DST_COLOR:
      return src ? SST_A_OM_COLOR : napalm ? SST_A_OM_SAME_COLOR : -1;
   case GL_SRC_COLOR:
      return !src ? SST_A_COLOR : napalm ? SST_A_SAME_COLOR : -1;
   case GL_ONE_MINUS_SRC_COLOR:
      return !src ? SST_A_OM_COLOR : napalm ? SST_A_OM_SAME_COLOR : -1;
   case GL_SRC_ALPHA_SATURATE:
      /* min(As, 1 - Ad) is zero without destination alpha */
      return !src ? -1 : dstAlpha ? SST_A_SATURATE : SST_A_ZERO;
   default:
      return -1;
   }
}

/* Blend factor code for the alpha channel, colors use their alpha */
static int blendFactorA( GLenum factor, GLboolean src, GLboolean dstAlpha )
{
   switch (factor) {
   case GL_ZERO:
      return SST_A_ZERO;
   case GL_ONE:
      return SST_A_ONE;
   case GL_SRC_COLOR:
   case GL_SRC_ALPHA:
      return SST_A_SRC_ALPHA;
   case GL_ONE_MINUS_SRC_COLOR:
   case GL_ONE_MINUS_SRC_ALPHA:
      return SST_A_OMSRC_ALPHA;
   case GL_DST_COLOR:
   case GL_DST_ALPHA:
      return dstAlpha ? SST_A_DST_ALPHA : SST_A_ONE;
   case GL_ONE_MINUS_DST_COLOR:
   case GL_ONE_MINUS_DST_ALPHA:
      return dstAlpha ? SST_A_OMDST_ALPHA : SST_A_ZERO;
   case GL_SRC_ALPHA_SATURATE:
      return src ? SST_A_ONE : -1;
   default:
      return -1;
   }
}

/* VSA-100 blend equation bits of fogMode (Glide3 h5), -1 if not provided */
static int blendEquation( GLenum eq, GLboolean napalm, GLuint sub,
                          GLuint reverse )
{
   switch (eq) {
   case GL_FUNC_ADD:
      return 0;
   case GL_FUNC_SUBTRACT:
      return napalm ? (int) sub : -1;
   case GL_FUNC_REVERSE_SUBTRACT:
      return napalm ? (int) (sub | reverse) : -1;
   default:
      return -1;
   }
}

/*
 * The alpha test rejects fragments a blend leaves unchanged anyway, to
 * save memory bandwidth: a zero source alpha with a destination factor
 * of one minus source alpha, or one.
 */
static GLboolean tdfxBlendSkipsTransparent( struct gl_context *ctx,
                                            GLboolean dstAlpha )
{
   const GLenum srcRGB = ctx->Color.Blend[0].SrcRGB;
   const GLenum dstRGB = ctx->Color.Blend[0].DstRGB;
   const GLenum dstA = ctx->Color.Blend[0].DstA;

   if ((srcRGB != GL_SRC_ALPHA && srcRGB != GL_ZERO) ||
       (dstRGB != GL_ONE_MINUS_SRC_ALPHA && dstRGB != GL_ONE) ||
       ctx->Color.Blend[0].EquationRGB != GL_FUNC_ADD)
      return GL_FALSE;
   if (dstAlpha && GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 3) &&
       ((dstA != GL_ONE_MINUS_SRC_ALPHA && dstA != GL_ONE &&
         dstA != GL_ONE_MINUS_SRC_COLOR) ||
        ctx->Color.Blend[0].EquationA != GL_FUNC_ADD))
      return GL_FALSE;
   if (ctx->Depth.Test && ctx->Depth.Mask)
      return GL_FALSE;
   return !_mesa_stencil_is_write_enabled(ctx, false);
}

static void tdfxUpdateFogModeReg( tdfxContextPtr fxMesa )
{
   tdfx_hw_set(&fxMesa->hw, TDFX_R_FOGMODE,
               fxMesa->fogBits | fxMesa->blendEquationBits);
}

static void tdfxUpdateAlphaMode( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   const GLboolean napalm = TDFX_IS_NAPALM(fxMesa);
   const GLboolean dstAlpha = tdfxDstAlpha(fxMesa);
   GLuint alphaMode = 0, eqBits = 0;
   GLboolean fallback = GL_FALSE;
   GLubyte ref;

   if ( TDFX_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "%s()\n", __func__ );
   }

   CLAMPED_FLOAT_TO_UBYTE(ref, ctx->Color.AlphaRef);

   if (ctx->Color.BlendEnabled & 1) {
      const GLenum glSrcA = ctx->Color.Blend[0].SrcA;
      const GLenum glDstA = ctx->Color.Blend[0].DstA;
      int srcRGB = blendFactorRGB(ctx->Color.Blend[0].SrcRGB, GL_TRUE, napalm,
                                  dstAlpha);
      int dstRGB = blendFactorRGB(ctx->Color.Blend[0].DstRGB, GL_FALSE, napalm,
                                  dstAlpha);
      int srcA = SST_A_ONE, dstA = SST_A_ZERO;
      int eqRGB = blendEquation(ctx->Color.Blend[0].EquationRGB, napalm,
                                SST_RGB_BLEND_SUB, SST_RGB_BLEND_REVERSE);
      int eqA = 0;

      /* the alpha channel only matters with destination alpha */
      if (dstAlpha) {
         srcA = blendFactorA(glSrcA, GL_TRUE, dstAlpha);
         dstA = blendFactorA(glDstA, GL_FALSE, dstAlpha);
         eqA = blendEquation(ctx->Color.Blend[0].EquationA, napalm,
                             SST_A_BLEND_SUB, SST_A_BLEND_REVERSE);
      }

      fallback = srcRGB < 0 || dstRGB < 0 || srcA < 0 || dstA < 0 ||
                 eqRGB < 0 || eqA < 0;
      if (!fallback) {
         if (srcRGB != SST_A_ONE || dstRGB != SST_A_ZERO ||
             srcA != SST_A_ONE || dstA != SST_A_ZERO || eqRGB || eqA)
            alphaMode |= SST_ENALPHABLEND;
         alphaMode |= (srcRGB << SST_RGBSRCFACT_SHIFT) |
                      (dstRGB << SST_RGBDSTFACT_SHIFT) |
                      (srcA << SST_ASRCFACT_SHIFT) |
                      (dstA << SST_ADSTFACT_SHIFT);
         eqBits = eqRGB | eqA;
      }
   }
   FALLBACK(fxMesa, TDFX_FALLBACK_BLEND, fallback);

   if (ctx->Color.AlphaEnabled) {
      alphaMode |= SST_ENALPHAFUNC |
                   (TDFX_CMP(ctx->Color.AlphaFunc) << SST_ALPHAFUNC_SHIFT) |
                   ((GLuint) ref << SST_ALPHAREF_SHIFT);
   } else if ((alphaMode & SST_ENALPHABLEND) &&
              tdfxBlendSkipsTransparent(ctx, dstAlpha)) {
      alphaMode |= SST_ENALPHAFUNC | SST_ALPHAFUNC_GT;
   }

   tdfx_hw_set(&fxMesa->hw, TDFX_R_ALPHAMODE, alphaMode);
   fxMesa->blendEquationBits = eqBits;
   tdfxUpdateFogModeReg(fxMesa);
}

static void tdfxDDAlphaFunc( struct gl_context *ctx, GLenum func, GLfloat ref )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT( ctx );

   FLUSH_BATCH( fxMesa );
   fxMesa->new_state |= TDFX_NEW_ALPHA;
}

static void tdfxDDBlendEquationSeparate( struct gl_context *ctx,
					 GLenum modeRGB, GLenum modeA )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT( ctx );

   FLUSH_BATCH( fxMesa );
   fxMesa->new_state |= TDFX_NEW_ALPHA;
}

static void tdfxDDBlendFuncSeparate( struct gl_context *ctx,
				     GLenum sfactorRGB, GLenum dfactorRGB,
				     GLenum sfactorA, GLenum dfactorA )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT( ctx );

   FLUSH_BATCH( fxMesa );
   fxMesa->new_state |= TDFX_NEW_ALPHA;
}


/* =============================================================
 * Depth, stencil, dither, stipple and write masks, fbzMode (spec 8.24)
 */

void tdfxUpdateFbzMode( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   const struct tdfx_renderbuffer *crb = fxMesa->draw_rb;
   const GLboolean cpp4 = crb && crb->cpp == 4;
   const GLboolean stencil = fxMesa->haveHwStencil &&
                             _mesa_stencil_is_enabled(ctx);
   GLuint fbzMode = SST_ENRECTCLIP;
   GLuint i;

   if (fxMesa->depth_rb) {
      if (ctx->Depth.Test) {
         fbzMode |= SST_ENDEPTHBUFFER |
                    (TDFX_CMP(ctx->Depth.Func) << SST_ZFUNC_SHIFT);
         if (ctx->Depth.Mask)
            fbzMode |= SST_ZAWRMASK;
      } else if (stencil) {
         /* the stencil test reads the aux buffer with depth buffering */
         fbzMode |= SST_ENDEPTHBUFFER |
                    (TDFX_CMP(GL_ALWAYS) << SST_ZFUNC_SHIFT);
      }
   }

   if (ctx->Color.DitherFlag && !cpp4)
      fbzMode |= SST_ENDITHER | SST_DITHER2x2 | SST_ENDITHERSUBTRACT;

   /* polygon stipple applies to filled polygons only */
   if (ctx->Polygon.StippleFlag && fxMesa->haveHwStipple &&
       fxMesa->stippleNeeded && fxMesa->raster_primitive == GL_TRIANGLES)
      fbzMode |= SST_ENSTIPPLE | SST_ENSTIPPLEPATTERN;

   /* VSA-100 32 bpp masks the channels in renderMode */
   for (i = 0; i < (cpp4 ? 4u : 3u); i++)
      if (GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, i))
         fbzMode |= SST_RGBWRMASK;

   tdfx_hw_set(&fxMesa->hw, TDFX_R_FBZMODE, fbzMode);
}

/* VSA-100 frame buffer depth and channel write masks */
static void tdfxUpdateRenderMode( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   GLuint renderMode, i;

   if (!TDFX_IS_NAPALM(fxMesa))
      return;

   renderMode = (fxMesa->draw_rb && fxMesa->draw_rb->cpp == 4) ?
                SST_RM_32BPP : SST_RM_16BPP;
   for (i = 0; i < 4; i++)
      if (GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, i))
         renderMode |= SST_RM_RED_WMASK << i;
   tdfx_hw_set(&fxMesa->hw, TDFX_R_RENDERMODE, renderMode);
}

static void tdfxDDDepthFunc( struct gl_context *ctx, GLenum func )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT( ctx );

   FLUSH_BATCH( fxMesa );
   fxMesa->new_state |= TDFX_NEW_DEPTH;
}

static void tdfxDDDepthMask( struct gl_context *ctx, GLboolean flag )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT( ctx );

   FLUSH_BATCH( fxMesa );
   fxMesa->new_state |= TDFX_NEW_DEPTH;
}


/* =============================================================
 * VSA-100 stencil, stencilMode and stencilOp (Glide3 h5)
 */

static GLuint convertGLStencilOp( GLenum op )
{
   switch ( op ) {
   case GL_ZERO:
      return SST_STENCILOP_ZERO;
   case GL_REPLACE:
      return SST_STENCILOP_REPLACE;
   case GL_INCR:
      return SST_STENCILOP_INCR_CLAMP;
   case GL_DECR:
      return SST_STENCILOP_DECR_CLAMP;
   case GL_INVERT:
      return SST_STENCILOP_INVERT;
   case GL_INCR_WRAP:
      return SST_STENCILOP_INCR_WRAP;
   case GL_DECR_WRAP:
      return SST_STENCILOP_DECR_WRAP;
   default:
      return SST_STENCILOP_KEEP;
   }
}

static void tdfxUpdateStencil( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   GLuint mode = 0;

   if ( TDFX_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "%s()\n", __func__ );
   }

   if (!fxMesa->haveHwStencil)
      return;

   /* disabled, no stencil value is written */
   if (_mesa_stencil_is_enabled(ctx))
      mode = SST_STENCIL_ENABLE |
             (TDFX_CMP(ctx->Stencil.Function[0]) << SST_STENCIL_FUNC_SHIFT) |
             ((ctx->Stencil.Ref[0] & 0xff) << SST_STENCIL_REF_SHIFT) |
             ((ctx->Stencil.ValueMask[0] & 0xff) << SST_STENCIL_MASK_SHIFT) |
             ((ctx->Stencil.WriteMask[0] & 0xff) << SST_STENCIL_WMASK_SHIFT);

   tdfx_hw_set(&fxMesa->hw, TDFX_R_STENCILMODE, mode);
   tdfx_hw_set(&fxMesa->hw, TDFX_R_STENCILOP,
               (convertGLStencilOp(ctx->Stencil.FailFunc[0]) <<
                SST_STENCIL_SFAIL_OP_SHIFT) |
               (convertGLStencilOp(ctx->Stencil.ZFailFunc[0]) <<
                SST_STENCIL_ZFAIL_OP_SHIFT) |
               (convertGLStencilOp(ctx->Stencil.ZPassFunc[0]) <<
                SST_STENCIL_ZPASS_OP_SHIFT));
}


static void
tdfxDDStencilFuncSeparate( struct gl_context *ctx, GLenum face, GLenum func,
                           GLint ref, GLuint mask )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);

   FLUSH_BATCH( fxMesa );
   fxMesa->new_state |= TDFX_NEW_STENCIL;
}

static void
tdfxDDStencilMaskSeparate( struct gl_context *ctx, GLenum face, GLuint mask )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);

   FLUSH_BATCH( fxMesa );
   fxMesa->new_state |= TDFX_NEW_STENCIL;
}

static void
tdfxDDStencilOpSeparate( struct gl_context *ctx, GLenum face, GLenum sfail,
                         GLenum zfail, GLenum zpass )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);

   FLUSH_BATCH( fxMesa );
   fxMesa->new_state |= TDFX_NEW_STENCIL;
}


/* =============================================================
 * Fog, fogMode, fogColor and fogTable (spec 8.21, 8.28, 8.38)
 */

/* w of fog table entry i, the table is indexed by the exponent and the
 * two upper mantissa bits of the iterated w
 */
static GLfloat fogIndexToW( int i )
{
   return ldexpf(1.0f, 3 + (i >> 2)) / (8 - (i & 3));
}

static void tdfxBuildFogTable( struct gl_context *ctx )
{
   GLubyte alpha[SST_FOG_TABLE_ENTRIES];
   GLuint i;

   for (i = 0; i < SST_FOG_TABLE_ENTRIES; i++) {
      const GLfloat w = fogIndexToW(i);
      GLfloat f;

      if (ctx->Fog.FogCoordinateSource == GL_FOG_COORDINATE) {
         /* the vertex fog factor f is iterated as 1/w */
         f = 1.0f / w;
      } else {
         switch (ctx->Fog.Mode) {
         case GL_EXP:
            f = expf(-ctx->Fog.Density * w);
            break;
         case GL_EXP2:
            f = expf(-(ctx->Fog.Density * w) * (ctx->Fog.Density * w));
            break;
         default:
            if (ctx->Fog.End != ctx->Fog.Start)
               f = (ctx->Fog.End - w) / (ctx->Fog.End - ctx->Fog.Start);
            else
               f = w < ctx->Fog.End ? 1.0f : 0.0f;
            break;
         }
      }
      /* the table holds the fog color share */
      CLAMPED_FLOAT_TO_UBYTE(alpha[i], 1.0f - CLAMP(f, 0.0f, 1.0f));
   }
   tdfx_hw_set_fog_table(&TDFX_CONTEXT(ctx)->hw, alpha);
}

static void tdfxUpdateFog( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   struct tdfx_fog_key *key = &fxMesa->fogKey;
   GLubyte c[3];

   if ( TDFX_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "%s()\n", __func__ );
   }

   fxMesa->fogBits = SST_FOG_DITHER | SST_FOG_ZONES;
   if (ctx->Fog.Enabled) {
      fxMesa->fogBits |= SST_ENFOGGING;
      if (!key->valid || key->mode != ctx->Fog.Mode ||
          key->source != ctx->Fog.FogCoordinateSource ||
          key->density != ctx->Fog.Density ||
          key->start != ctx->Fog.Start || key->end != ctx->Fog.End) {
         tdfxBuildFogTable(ctx);
         key->valid = GL_TRUE;
         key->mode = ctx->Fog.Mode;
         key->source = ctx->Fog.FogCoordinateSource;
         key->density = ctx->Fog.Density;
         key->start = ctx->Fog.Start;
         key->end = ctx->Fog.End;
      }
   }
   tdfxUpdateFogModeReg(fxMesa);

   CLAMPED_FLOAT_TO_UBYTE(c[0], ctx->Fog.Color[0]);
   CLAMPED_FLOAT_TO_UBYTE(c[1], ctx->Fog.Color[1]);
   CLAMPED_FLOAT_TO_UBYTE(c[2], ctx->Fog.Color[2]);
   tdfx_hw_set(&fxMesa->hw, TDFX_R_FOGCOLOR,
               TDFX_PACK_ARGB(c[0], c[1], c[2], 0));
}

static void tdfxDDFogfv( struct gl_context *ctx, GLenum pname, const GLfloat *param )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);

   FLUSH_BATCH( fxMesa );
   fxMesa->new_state |= TDFX_NEW_FOG;

   switch (pname) {
      case GL_FOG_COORDINATE_SOURCE_EXT: {
         GLenum p = (GLenum)*param;
         if (p == GL_FOG_COORDINATE_EXT) {
            _swrast_allow_vertex_fog(ctx, GL_TRUE);
            _swrast_allow_pixel_fog(ctx, GL_FALSE);
            _tnl_allow_vertex_fog( ctx, GL_TRUE);
            _tnl_allow_pixel_fog( ctx, GL_FALSE);
         } else {
            _swrast_allow_vertex_fog(ctx, GL_FALSE);
            _swrast_allow_pixel_fog(ctx, GL_TRUE);
            _tnl_allow_vertex_fog( ctx, GL_FALSE);
            _tnl_allow_pixel_fog( ctx, GL_TRUE);
         }
         break;
      }
      default:
         ;
   }
}


/* =============================================================
 * Clipping, clipLeftRight and clipLowYHighY (spec 8.37)
 */

/*
 * The hardware clip window is the scissor box intersected with the draw
 * buffer, in the top to bottom coordinates of the window system buffers;
 * right and high y are exclusive.
 */
void tdfxUpdateClipping( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   int width = fb ? fb->Width : 0, height = fb ? fb->Height : 0;
   int x1 = 0, y1 = 0, x2 = 0, y2 = 0;

   if ( TDFX_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "%s()\n", __func__ );
   }

   if ( fxMesa->width != width || fxMesa->height != height ) {
      fxMesa->width = width;
      fxMesa->height = height;
      tdfxUpdateViewport( ctx );
      tdfxUpdateStipple( ctx );
   }

   if (fb) {
      x1 = CLAMP(fb->_Xmin, 0, width);
      x2 = CLAMP(fb->_Xmax, x1, width);
      y1 = CLAMP(height - fb->_Ymax, 0, height);
      y2 = CLAMP(height - fb->_Ymin, y1, height);
   }

   tdfx_hw_set(&fxMesa->hw, TDFX_R_CLIPLEFTRIGHT,
               ((GLuint) x1 << SST_CLIPLEFT_SHIFT) | (GLuint) x2);
   tdfx_hw_set(&fxMesa->hw, TDFX_R_CLIPBOTTOMTOP,
               ((GLuint) y1 << SST_CLIPBOTTOM_SHIFT) | (GLuint) y2);
}



/* =============================================================
 * Culling, by the triangle setup unit and on the host
 */

void tdfxUpdateCull( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   enum tdfx_cull cull = TDFX_CULL_NONE;

   /* buffers are stored top to bottom, the y flip reverses windings */
   if ( ctx->Polygon.CullFlag ) {
      switch ( ctx->Polygon.CullFaceMode ) {
      case GL_FRONT:
	 cull = ctx->Polygon.FrontFace == GL_CCW ? TDFX_CULL_NEGATIVE :
						   TDFX_CULL_POSITIVE;
	 break;
      case GL_BACK:
	 cull = ctx->Polygon.FrontFace == GL_CCW ? TDFX_CULL_POSITIVE :
						   TDFX_CULL_NEGATIVE;
	 break;
      default:
	 /* GL_FRONT_AND_BACK is handled as a fallback on triangles */
	 break;
      }
   }

   fxMesa->hw.cull = cull;
}

static void tdfxDDCullFace( struct gl_context *ctx, GLenum mode )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT( ctx );

   FLUSH_BATCH( fxMesa );
   fxMesa->new_state |= TDFX_NEW_CULL;
}

static void tdfxDDFrontFace( struct gl_context *ctx, GLenum mode )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT( ctx );

   FLUSH_BATCH( fxMesa );
   fxMesa->new_state |= TDFX_NEW_CULL;
}


/* =============================================================
 * Line drawing.
 */

static void tdfxDDLineWidth( struct gl_context *ctx, GLfloat width )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT( ctx );
   FLUSH_BATCH( fxMesa );
}


/* =============================================================
 * Color Attributes
 */

static void tdfxDDColorMask( struct gl_context *ctx,
			     GLboolean r, GLboolean g,
			     GLboolean b, GLboolean a )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);

   FLUSH_BATCH( fxMesa );
   fxMesa->new_state |= TDFX_NEW_COLOR | TDFX_NEW_ALPHA;

   /* RGB masks are all or nothing in 16 bpp, there is no alpha */
   if (ctx->Visual.redBits < 8)
      FALLBACK( fxMesa, TDFX_FALLBACK_COLORMASK, (r != g || g != b) );
}


/* =============================================================
 * Light Model
 */

static void tdfxDDLightModelfv( struct gl_context *ctx, GLenum pname,
				const GLfloat *param )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);

   if ( pname == GL_LIGHT_MODEL_COLOR_CONTROL ) {
      FALLBACK( fxMesa, TDFX_FALLBACK_SPECULAR,
		(ctx->Light.Enabled &&
		 ctx->Light.Model.ColorControl == GL_SEPARATE_SPECULAR_COLOR ));
   }
}

static void tdfxDDShadeModel( struct gl_context *ctx, GLenum mode )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);

   /* FIXME: Can we implement native flat shading? */
   FLUSH_BATCH( fxMesa );
   fxMesa->new_state |= TDFX_NEW_TEXTURE;
}


/* =============================================================
 * Scissor
 */

static void
tdfxDDScissor(struct gl_context * ctx)
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   FLUSH_BATCH( fxMesa );
   fxMesa->new_state |= TDFX_NEW_CLIP;
}

/* =============================================================
 * Viewport
 */

void tdfxUpdateViewport( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   const GLfloat depthMax = ctx->DrawBuffer ? ctx->DrawBuffer->_DepthMaxF : 1.0f;
   GLfloat *m = fxMesa->hw_viewport;
   float scale[3], translate[3];

   _mesa_get_viewport_xform(ctx, 0, scale, translate);

   /* window system buffers are stored top to bottom */
   m[MAT_SX] = scale[0];
   m[MAT_TX] = translate[0] + TRI_X_OFFSET;
   m[MAT_SY] = -scale[1];
   m[MAT_TY] = fxMesa->height - translate[1] + TRI_Y_OFFSET;
   m[MAT_SZ] = scale[2] * depthMax;
   m[MAT_TZ] = translate[2] * depthMax;

   fxMesa->SetupNewInputs |= VERT_BIT_POS;
}


static void tdfxDDViewport( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   FLUSH_BATCH( fxMesa );
   fxMesa->new_state |= TDFX_NEW_VIEWPORT;
}


static void tdfxDDDepthRange( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   FLUSH_BATCH( fxMesa );
   fxMesa->new_state |= TDFX_NEW_VIEWPORT;
}


/* =============================================================
 * State enable/disable
 */

static void tdfxDDEnable( struct gl_context *ctx, GLenum cap, GLboolean state )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT( ctx );

   switch ( cap ) {
   case GL_ALPHA_TEST:
      FLUSH_BATCH( fxMesa );
      fxMesa->new_state |= TDFX_NEW_ALPHA;
      break;

   case GL_BLEND:
      FLUSH_BATCH( fxMesa );
      fxMesa->new_state |= TDFX_NEW_ALPHA;
      FALLBACK( fxMesa, TDFX_FALLBACK_LOGICOP,
		(ctx->Color.ColorLogicOpEnabled &&
		 ctx->Color.LogicOp != GL_COPY));
      break;

   case GL_CULL_FACE:
      FLUSH_BATCH( fxMesa );
      fxMesa->new_state |= TDFX_NEW_CULL;
      break;

   case GL_DEPTH_TEST:
      FLUSH_BATCH( fxMesa );
      fxMesa->new_state |= TDFX_NEW_DEPTH;
      break;

   case GL_DITHER:
      FLUSH_BATCH( fxMesa );
      fxMesa->new_state |= TDFX_NEW_COLOR;
      break;

   case GL_FOG:
      FLUSH_BATCH( fxMesa );
      fxMesa->new_state |= TDFX_NEW_FOG;
      break;

   case GL_COLOR_LOGIC_OP:
      FALLBACK( fxMesa, TDFX_FALLBACK_LOGICOP,
		(ctx->Color.ColorLogicOpEnabled &&
		 ctx->Color.LogicOp != GL_COPY));
      break;

   case GL_LIGHTING:
      FALLBACK( fxMesa, TDFX_FALLBACK_SPECULAR,
		(ctx->Light.Enabled &&
		 ctx->Light.Model.ColorControl == GL_SEPARATE_SPECULAR_COLOR ));
      break;

   case GL_LINE_STIPPLE:
      FALLBACK(fxMesa, TDFX_FALLBACK_LINE_STIPPLE, state);
      break;

   case GL_POLYGON_STIPPLE:
      FLUSH_BATCH(fxMesa);
      fxMesa->new_state |= TDFX_NEW_STIPPLE;
      break;

   case GL_SCISSOR_TEST:
      FLUSH_BATCH( fxMesa );
      fxMesa->new_state |= TDFX_NEW_CLIP;
      break;

   case GL_STENCIL_TEST:
      FLUSH_BATCH( fxMesa );
      FALLBACK( fxMesa, TDFX_FALLBACK_STENCIL, state && !fxMesa->haveHwStencil);
      fxMesa->new_state |= TDFX_NEW_STENCIL;
      break;

   case GL_TEXTURE_3D:
      FLUSH_BATCH( fxMesa );
      FALLBACK( fxMesa, TDFX_FALLBACK_TEXTURE_MAP, state); /* wrong */
      fxMesa->new_state |= TDFX_NEW_TEXTURE;
      break;

   case GL_TEXTURE_1D:
   case GL_TEXTURE_2D:
      FLUSH_BATCH( fxMesa );
      fxMesa->new_state |= TDFX_NEW_TEXTURE;
      break;

   default:
      return;
   }
}



/*
 * Select the window system buffers rendered to, other framebuffers are
 * rendered by swrast.
 */
void tdfxUpdateDrawBuffer( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   struct tdfx_hw_state *hw = &fxMesa->hw;
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct tdfx_renderbuffer *rb = NULL;
   struct tdfx_renderbuffer *drb = NULL;
   GLboolean fallback = GL_FALSE;

   FLUSH_BATCH( fxMesa );

   if (!fb || !_mesa_is_winsys_fbo(fb) || fb->_NumColorDrawBuffers != 1) {
      /* GL_NONE or GL_FRONT_AND_BACK or user framebuffer objects */
      fallback = GL_TRUE;
   } else {
      switch ( fb->_ColorDrawBufferIndexes[0] ) {
      case BUFFER_FRONT_LEFT:
      case BUFFER_BACK_LEFT:
	 rb = tdfx_renderbuffer(fb->_ColorDrawBuffers[0]);
	 break;
      default:
	 fallback = GL_TRUE;
	 break;
      }
   }

   /* 3D rendering is limited to 2048 pixels and the clip window fields */
   if (rb && (!rb->bo || (rb->cpp != 2 && rb->cpp != 4) ||
	      (rb->cpp == 4 && !TDFX_IS_NAPALM(fxMesa)) ||
	      rb->base.Base.Width > 2048 || rb->base.Base.Height > 2048 ||
	      rb->pitch % 16))
      fallback = GL_TRUE;

   if (rb && !fallback && fb->Visual.depthBits) {
      drb = ((struct tdfx_framebuffer *) fb)->depth_rb;
      if (!drb || !drb->bo || drb->cpp != rb->cpp)
	 fallback = GL_TRUE;
   }

   if (fallback) {
      rb = NULL;
      drb = NULL;
   }

   fxMesa->draw_rb = rb;
   fxMesa->depth_rb = drb;

   /* buffers stay unwritten while rendering falls back to swrast */
   tdfx_hw_set_bo(hw, TDFX_R_COLBUFFERADDR, rb ? rb->bo : NULL, 0);
   tdfx_hw_set(hw, TDFX_R_COLBUFFERSTRIDE, rb ? rb->pitch : 0);
   tdfx_hw_set_bo(hw, TDFX_R_AUXBUFFERADDR, drb ? drb->bo : NULL, 0);
   tdfx_hw_set(hw, TDFX_R_AUXBUFFERSTRIDE, drb ? drb->pitch : 0);

   fxMesa->new_state |= TDFX_NEW_DEPTH | TDFX_NEW_COLOR | TDFX_NEW_ALPHA;
   tdfxUpdateClipping( ctx );
   tdfxUpdateViewport( ctx );

   FALLBACK( fxMesa, TDFX_FALLBACK_DRAW_BUFFER, fallback );
}

static void tdfxDDDrawBuffer( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   __DRIcontext *driContext = fxMesa->driContext;

   if ( TDFX_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "%s()\n", __func__ );
   }

   if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer) &&
       driContext->driDrawablePriv)
      tdfx_update_renderbuffers( driContext, driContext->driDrawablePriv );

   tdfxUpdateDrawBuffer( ctx );
}


static void tdfxDDReadBuffer( struct gl_context *ctx, GLenum mode )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   __DRIcontext *driContext = fxMesa->driContext;

   if (_mesa_is_front_buffer_reading(ctx->ReadBuffer) &&
       driContext->driReadablePriv)
      tdfx_update_renderbuffers( driContext, driContext->driReadablePriv );
}


/* =============================================================
 * Polygon stipple, stipple register in pattern mode (spec 8.24, 8.25)
 */

/*
 * The hardware repeats a pattern of 8x4 pixels: GL patterns repeating
 * every 8 bits in a row and every 4 rows are rendered with it.  A byte per
 * row selects pixels from the left with its most significant bit, rows
 * are counted from the top of the buffer.
 */
void tdfxUpdateStipple( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   const GLuint *pat = ctx->PolygonStipple;
   GLuint stipple = 0, r;

   fxMesa->haveHwStipple = GL_TRUE;
   for (r = 0; r < 32; r++) {
      if (pat[r] != pat[r & 3] || pat[r] != (pat[r] >> 24) * 0x01010101u) {
	 fxMesa->haveHwStipple = GL_FALSE;
	 break;
      }
   }
   fxMesa->stippleNeeded = pat[0] != ~0u || pat[1] != ~0u ||
			   pat[2] != ~0u || pat[3] != ~0u;

   /* GL rows run bottom up from the window origin */
   for (r = 0; r < 4; r++)
      stipple |= (pat[(fxMesa->height - 1 - r) & 3] >> 24) << (8 * r);

   tdfx_hw_set(&fxMesa->hw, TDFX_R_STIPPLE, stipple);
}

static void tdfxDDPolygonStipple( struct gl_context *ctx, const GLubyte *mask )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);

   FLUSH_BATCH(fxMesa);
   fxMesa->new_state |= TDFX_NEW_STIPPLE;
}



static void tdfxDDRenderMode( struct gl_context *ctx, GLenum mode )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   FALLBACK( fxMesa, TDFX_FALLBACK_RENDER_MODE, (mode != GL_RENDER) );
}



static void tdfxDDPrintState( const char *msg, GLuint flags )
{
   fprintf( stderr,
	    "%s: (0x%x) %s%s%s%s%s%s%s%s%s%s%s%s\n",
	    msg,
	    flags,
	    (flags & TDFX_NEW_COLOR) ? "color, " : "",
	    (flags & TDFX_NEW_ALPHA) ? "alpha, " : "",
	    (flags & TDFX_NEW_DEPTH) ? "depth, " : "",
	    (flags & TDFX_NEW_RENDER) ? "render, " : "",
	    (flags & TDFX_NEW_FOG) ? "fog, " : "",
	    (flags & TDFX_NEW_STENCIL) ? "stencil, " : "",
	    (flags & TDFX_NEW_STIPPLE) ? "stipple, " : "",
	    (flags & TDFX_NEW_CLIP) ? "clip, " : "",
	    (flags & TDFX_NEW_VIEWPORT) ? "viewport, " : "",
	    (flags & TDFX_NEW_CULL) ? "cull, " : "",
	    (flags & TDFX_NEW_TEXTURE) ? "texture, " : "",
	    (flags & TDFX_NEW_CONTEXT) ? "context, " : "");
}



void tdfxDDUpdateHwState( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   GLuint new_state = fxMesa->new_state;

   if ( TDFX_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "%s()\n", __func__ );
   }

   if ( new_state )
   {
      FLUSH_BATCH( fxMesa );

      if ( 0 )
	 tdfxDDPrintState( "tdfxUpdateHwState", new_state );

      /* the draw buffer selects the state below depends on */
      if ( new_state & TDFX_NEW_RENDER )
	 tdfxUpdateDrawBuffer( ctx );

      new_state = fxMesa->new_state;
      fxMesa->new_state = 0;

      if ( new_state & TDFX_NEW_CLIP )
	 tdfxUpdateClipping( ctx );

      if ( new_state & TDFX_NEW_STIPPLE )
	 tdfxUpdateStipple( ctx );

      if ( new_state & TDFX_NEW_ALPHA )
	 tdfxUpdateAlphaMode( ctx );

      if ( new_state & (TDFX_NEW_DEPTH | TDFX_NEW_STENCIL | TDFX_NEW_COLOR |
			TDFX_NEW_STIPPLE) )
	 tdfxUpdateFbzMode( ctx );

      if ( new_state & TDFX_NEW_COLOR )
	 tdfxUpdateRenderMode( ctx );

      if ( new_state & TDFX_NEW_FOG )
	 tdfxUpdateFog( ctx );

      if ( new_state & TDFX_NEW_CULL )
	 tdfxUpdateCull( ctx );

      if ( new_state & TDFX_NEW_VIEWPORT )
	 tdfxUpdateViewport( ctx );

      if ( new_state & TDFX_NEW_STENCIL )
         tdfxUpdateStencil( ctx );

      if ( new_state & (TDFX_NEW_TEXTURE | TDFX_NEW_TEXTURE_BIND) ) {
	 tdfxUpdateTextureState( ctx );
	 fxMesa->dirty |= TDFX_UPLOAD_TEXTURE_IMAGES;
      }
   }

   if ( fxMesa->dirty ) {
      tdfxEmitHwStateLocked( fxMesa );
   }
}


static void tdfxDDInvalidateState( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   GLuint new_state = ctx->NewState;

   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);

   _swrast_InvalidateState( ctx, new_state );
   _swsetup_InvalidateState( ctx, new_state );
   _tnl_InvalidateState( ctx, new_state );
   fxMesa->new_gl_state |= new_state;

   /* not every state change calls a driver hook */
   if (new_state & _NEW_COLOR)
      fxMesa->new_state |= TDFX_NEW_ALPHA | TDFX_NEW_COLOR;
   if (new_state & (_NEW_DEPTH | _NEW_POLYGON))
      fxMesa->new_state |= TDFX_NEW_DEPTH | TDFX_NEW_ALPHA;
   if (new_state & _NEW_FOG)
      fxMesa->new_state |= TDFX_NEW_FOG;
   if (new_state & _NEW_STENCIL)
      fxMesa->new_state |= TDFX_NEW_STENCIL | TDFX_NEW_ALPHA;
   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      fxMesa->new_state |= TDFX_NEW_CLIP | TDFX_NEW_VIEWPORT;
   if (new_state & _NEW_BUFFERS)
      fxMesa->new_state |= TDFX_NEW_RENDER;
   if (new_state & _NEW_POLYGON)
      fxMesa->new_state |= TDFX_NEW_CULL;
   if (new_state & (_NEW_POLYGON | _NEW_POLYGONSTIPPLE))
      fxMesa->new_state |= TDFX_NEW_STIPPLE;
   if (new_state & _NEW_TEXTURE)
      fxMesa->new_state |= TDFX_NEW_TEXTURE;
}



/* Initialize the combine and texture state mirror */
void tdfxInitState( tdfxContextPtr fxMesa )
{
   GLint i;

   fxMesa->ColorCombine.Function	= GR_COMBINE_FUNCTION_LOCAL;
   fxMesa->ColorCombine.Factor		= GR_COMBINE_FACTOR_NONE;
   fxMesa->ColorCombine.Local		= GR_COMBINE_LOCAL_ITERATED;
   fxMesa->ColorCombine.Other		= GR_COMBINE_OTHER_NONE;
   fxMesa->ColorCombine.Invert		= FXFALSE;
   fxMesa->AlphaCombine.Function	= GR_COMBINE_FUNCTION_LOCAL;
   fxMesa->AlphaCombine.Factor		= GR_COMBINE_FACTOR_NONE;
   fxMesa->AlphaCombine.Local		= GR_COMBINE_LOCAL_ITERATED;
   fxMesa->AlphaCombine.Other		= GR_COMBINE_OTHER_NONE;
   fxMesa->AlphaCombine.Invert		= FXFALSE;

   fxMesa->ColorCombineExt.SourceA	= GR_CMBX_ITRGB;
   fxMesa->ColorCombineExt.ModeA	= GR_FUNC_MODE_X;
   fxMesa->ColorCombineExt.SourceB	= GR_CMBX_ZERO;
   fxMesa->ColorCombineExt.ModeB	= GR_FUNC_MODE_ZERO;
   fxMesa->ColorCombineExt.SourceC	= GR_CMBX_ZERO;
   fxMesa->ColorCombineExt.InvertC	= FXTRUE;
   fxMesa->ColorCombineExt.SourceD	= GR_CMBX_ZERO;
   fxMesa->ColorCombineExt.InvertD	= FXFALSE;
   fxMesa->ColorCombineExt.Shift	= 0;
   fxMesa->ColorCombineExt.Invert	= FXFALSE;
   fxMesa->AlphaCombineExt.SourceA	= GR_CMBX_ITALPHA;
   fxMesa->AlphaCombineExt.ModeA	= GR_FUNC_MODE_X;
   fxMesa->AlphaCombineExt.SourceB	= GR_CMBX_ZERO;
   fxMesa->AlphaCombineExt.ModeB	= GR_FUNC_MODE_ZERO;
   fxMesa->AlphaCombineExt.SourceC	= GR_CMBX_ZERO;
   fxMesa->AlphaCombineExt.InvertC	= FXTRUE;
   fxMesa->AlphaCombineExt.SourceD	= GR_CMBX_ZERO;
   fxMesa->AlphaCombineExt.InvertD	= FXFALSE;
   fxMesa->AlphaCombineExt.Shift	= 0;
   fxMesa->AlphaCombineExt.Invert	= FXFALSE;

   fxMesa->sScale0 = fxMesa->tScale0 = 1.0;
   fxMesa->sScale1 = fxMesa->tScale1 = 1.0;

   for ( i = 0 ; i < TDFX_NUM_TMU ; i++ ) {
      fxMesa->TexSource[i].bo		= NULL;
      fxMesa->TexSource[i].Base		= 0;
      fxMesa->TexSource[i].EvenOdd	= GR_MIPMAPLEVELMASK_EVEN;
      fxMesa->TexSource[i].Info		= NULL;

      fxMesa->TexCombine[i].FunctionRGB		= 0;
      fxMesa->TexCombine[i].FactorRGB		= 0;
      fxMesa->TexCombine[i].FunctionAlpha	= 0;
      fxMesa->TexCombine[i].FactorAlpha		= 0;
      fxMesa->TexCombine[i].InvertRGB		= FXFALSE;
      fxMesa->TexCombine[i].InvertAlpha		= FXFALSE;

      fxMesa->TexCombineExt[i].Alpha.SourceA	= 0;
      /* XXX more state to init here */
      fxMesa->TexCombineExt[i].Color.SourceA	= 0;
      fxMesa->TexCombineExt[i].EnvColor        = 0x0;

      fxMesa->TexParams[i].sClamp 	= GR_TEXTURECLAMP_WRAP;
      fxMesa->TexParams[i].tClamp	= GR_TEXTURECLAMP_WRAP;
      fxMesa->TexParams[i].minFilt	= GR_TEXTUREFILTER_POINT_SAMPLED;
      fxMesa->TexParams[i].magFilt	= GR_TEXTUREFILTER_BILINEAR;
      fxMesa->TexParams[i].mmMode	= GR_MIPMAP_DISABLE;
      fxMesa->TexParams[i].LODblend	= FXFALSE;
      fxMesa->TexParams[i].LodBias	= 0.0;

   }

   fxMesa->Color.MonoColor		= 0xffffffff;
   fxMesa->raster_primitive		= GL_TRIANGLES;
}



void tdfxDDInitStateFuncs( struct gl_context *ctx )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);

   ctx->Driver.UpdateState		= tdfxDDInvalidateState;

   ctx->Driver.DrawBuffer		= tdfxDDDrawBuffer;
   ctx->Driver.ReadBuffer		= tdfxDDReadBuffer;

   ctx->Driver.AlphaFunc		= tdfxDDAlphaFunc;
   ctx->Driver.BlendEquationSeparate	= tdfxDDBlendEquationSeparate;
   ctx->Driver.BlendFuncSeparate	= tdfxDDBlendFuncSeparate;
   ctx->Driver.ColorMask		= tdfxDDColorMask;
   ctx->Driver.CullFace			= tdfxDDCullFace;
   ctx->Driver.FrontFace		= tdfxDDFrontFace;
   ctx->Driver.DepthFunc		= tdfxDDDepthFunc;
   ctx->Driver.DepthMask		= tdfxDDDepthMask;
   ctx->Driver.DepthRange		= tdfxDDDepthRange;
   ctx->Driver.Enable			= tdfxDDEnable;
   ctx->Driver.Fogfv			= tdfxDDFogfv;
   ctx->Driver.LightModelfv		= tdfxDDLightModelfv;
   ctx->Driver.LineWidth		= tdfxDDLineWidth;
   ctx->Driver.PolygonStipple		= tdfxDDPolygonStipple;
   ctx->Driver.RenderMode               = tdfxDDRenderMode;
   ctx->Driver.Scissor			= tdfxDDScissor;
   ctx->Driver.ShadeModel		= tdfxDDShadeModel;

   if ( fxMesa->haveHwStencil ) {
      ctx->Driver.StencilFuncSeparate	= tdfxDDStencilFuncSeparate;
      ctx->Driver.StencilMaskSeparate	= tdfxDDStencilMaskSeparate;
      ctx->Driver.StencilOpSeparate	= tdfxDDStencilOpSeparate;
   }

   ctx->Driver.Viewport			= tdfxDDViewport;
}
