/**************************************************************************

Copyright 2000 Silicon Integrated Systems Corp, Inc., HsinChu, Taiwan.
Copyright 2003 Eric Anholt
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
ERIC ANHOLT OR SILICON INTEGRATED SYSTEMS CORP BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *    Sung-Ching Lin <sclin@sis.com.tw>
 *    Eric Anholt <anholt@FreeBSD.org>
 */


#include "sis_context.h"
#include "sis_ioctl.h"
#include "sis_state.h"
#include "sis_tex.h"
#include "sis_tris.h"

#include "main/context.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/macros.h"
#include "main/state.h"
#include "main/stencil.h"
#include "main/viewport.h"
#include "swrast/swrast.h"
#include "vbo/vbo.h"
#include "tnl/tnl.h"
#include "tnl/t_pipeline.h"
#include "swrast_setup/swrast_setup.h"

/* =============================================================
 * Alpha test, blending, logic op
 */

static GLuint
sis_alpha_func( GLenum func )
{
   switch (func) {
   case GL_NEVER:    return SiS_ALPHA_NEVER;
   case GL_LESS:     return SiS_ALPHA_LESS;
   case GL_EQUAL:    return SiS_ALPHA_EQUAL;
   case GL_LEQUAL:   return SiS_ALPHA_LEQUAL;
   case GL_GREATER:  return SiS_ALPHA_GREATER;
   case GL_NOTEQUAL: return SiS_ALPHA_NOTEQUAL;
   case GL_GEQUAL:   return SiS_ALPHA_GEQUAL;
   default:          return SiS_ALPHA_ALWAYS;
   }
}

/* Returns ~0 for factors without hardware support */
static GLuint
sis_blend_dst( GLenum factor )
{
   switch (factor) {
   case GL_ZERO:                return SiS_D_ZERO;
   case GL_ONE:                 return SiS_D_ONE;
   case GL_SRC_COLOR:           return SiS_D_SRC_COLOR;
   case GL_ONE_MINUS_SRC_COLOR: return SiS_D_ONE_MINUS_SRC_COLOR;
   case GL_SRC_ALPHA:           return SiS_D_SRC_ALPHA;
   case GL_ONE_MINUS_SRC_ALPHA: return SiS_D_ONE_MINUS_SRC_ALPHA;
   case GL_DST_COLOR:           return SiS_D_DST_COLOR;
   case GL_ONE_MINUS_DST_COLOR: return SiS_D_ONE_MINUS_DST_COLOR;
   case GL_DST_ALPHA:           return SiS_D_DST_ALPHA;
   case GL_ONE_MINUS_DST_ALPHA: return SiS_D_ONE_MINUS_DST_ALPHA;
   default:                     return ~0u;
   }
}

static GLuint
sis_blend_src( GLenum factor )
{
   switch (factor) {
   case GL_ZERO:                return SiS_S_ZERO;
   case GL_ONE:                 return SiS_S_ONE;
   case GL_SRC_COLOR:           return SiS_S_SRC_COLOR;
   case GL_ONE_MINUS_SRC_COLOR: return SiS_S_ONE_MINUS_SRC_COLOR;
   case GL_SRC_ALPHA:           return SiS_S_SRC_ALPHA;
   case GL_ONE_MINUS_SRC_ALPHA: return SiS_S_ONE_MINUS_SRC_ALPHA;
   case GL_DST_COLOR:           return SiS_S_DST_COLOR;
   case GL_ONE_MINUS_DST_COLOR: return SiS_S_ONE_MINUS_DST_COLOR;
   case GL_DST_ALPHA:           return SiS_S_DST_ALPHA;
   case GL_ONE_MINUS_DST_ALPHA: return SiS_S_ONE_MINUS_DST_ALPHA;
   case GL_SRC_ALPHA_SATURATE:  return SiS_S_SRC_ALPHA_SATURATE;
   default:                     return ~0u;
   }
}

const GLuint sis_rop[16] = {
   [COLOR_LOGICOP_CLEAR]         = LOP_CLEAR,
   [COLOR_LOGICOP_AND]           = LOP_AND,
   [COLOR_LOGICOP_AND_REVERSE]   = LOP_AND_REVERSE,
   [COLOR_LOGICOP_COPY]          = LOP_COPY,
   [COLOR_LOGICOP_AND_INVERTED]  = LOP_AND_INVERTED,
   [COLOR_LOGICOP_NOOP]          = LOP_NOOP,
   [COLOR_LOGICOP_XOR]           = LOP_XOR,
   [COLOR_LOGICOP_OR]            = LOP_OR,
   [COLOR_LOGICOP_NOR]           = LOP_NOR,
   [COLOR_LOGICOP_EQUIV]         = LOP_EQUIV,
   [COLOR_LOGICOP_INVERT]        = LOP_INVERT,
   [COLOR_LOGICOP_OR_REVERSE]    = LOP_OR_REVERSE,
   [COLOR_LOGICOP_COPY_INVERTED] = LOP_COPY_INVERTED,
   [COLOR_LOGICOP_OR_INVERTED]   = LOP_OR_INVERTED,
   [COLOR_LOGICOP_NAND]          = LOP_NAND,
   [COLOR_LOGICOP_SET]           = LOP_SET,
};

static GLuint
sis_depth_func( GLenum func )
{
   switch (func) {
   case GL_LESS:     return SiS_Z_COMP_S_LT_B;
   case GL_GEQUAL:   return SiS_Z_COMP_S_GE_B;
   case GL_LEQUAL:   return SiS_Z_COMP_S_LE_B;
   case GL_GREATER:  return SiS_Z_COMP_S_GT_B;
   case GL_NOTEQUAL: return SiS_Z_COMP_S_NE_B;
   case GL_EQUAL:    return SiS_Z_COMP_S_EQ_B;
   case GL_NEVER:    return SiS_Z_COMP_NEVER;
   default:          return SiS_Z_COMP_ALWAYS;
   }
}

/* Z and stencil share the write enable and the ZStWriteMask register */
void
sisUpdateDepthMask( struct gl_context *ctx )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   __GLSiSHardware *hw = &smesa->hw;
   GLboolean flag = ctx->Depth.Test && ctx->Depth.Mask && smesa->depth_rb;
   GLuint swmask = 0;

   hw->hwCapEnable &= ~MASK_ZWriteEnable;
   hw->hwCapEnable2 &= ~MASK_ZMaskWriteEnable;

   if (smesa->zFormat == SIS_DEPTH_S8Z24 && _mesa_stencil_is_enabled(ctx))
      swmask = ctx->Stencil.WriteMask[0] & 0xff;

   /* Depth writes keep the interleaved stencil unless it is written */
   if (flag || swmask) {
      hw->hwCapEnable |= MASK_ZWriteEnable;
      if (smesa->zFormat == SIS_DEPTH_S8Z24 && (!flag || swmask != 0xff)) {
	 hw->hwCapEnable2 |= MASK_ZMaskWriteEnable;
	 hw->hwZMask = (swmask << 24) | (flag ? 0x00ffffff : 0);
      }
   }
}

/* =============================================================
 * Clipping and viewport
 */

/* Clip rectangle in buffer coordinates: the drawable intersected with
 * the scissor rectangle.
 */
void
sisUpdateClipping( struct gl_context *ctx )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   const struct gl_framebuffer *fb = ctx->DrawBuffer;
   int x1 = fb->_Xmin;
   int x2 = fb->_Xmax;
   int y1 = fb->_Ymin;
   int y2 = fb->_Ymax;

   if (_mesa_is_winsys_fbo(fb)) {
      y1 = fb->Height - fb->_Ymax;
      y2 = fb->Height - fb->_Ymin;
   }

   smesa->clip.x1 = MAX2(x1, 0);
   smesa->clip.y1 = MAX2(y1, 0);
   smesa->clip.x2 = MAX2(x2, 0);
   smesa->clip.y2 = MAX2(y2, 0);

   smesa->dirty |= SIS_UPLOAD_CLIP;
}

void
sisCalcViewport( struct gl_context *ctx )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   float scale[3], translate[3];

   _mesa_get_viewport_xform(ctx, 0, scale, translate);

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      scale[1] = -scale[1];
      translate[1] = ctx->DrawBuffer->Height - translate[1];
   }

   translate[0] += SUBPIXEL_X;
   translate[1] += SUBPIXEL_Y;

   /* The engine takes depth in [0, 1] like the DRI1 driver passed it, the
    * 6326 stores it times 32768
    */
   _math_matrix_viewport(&smesa->ViewportMatrix, scale, translate,
			 smesa->z_scale);
}

/* =============================================================
 * Render target
 */

static GLboolean
sis_rt_ok( const struct sis_renderbuffer *rb )
{
   return rb->bo && (rb->cpp == 2 || rb->cpp == 4) && rb->pitch % 4 == 0 &&
	  rb->pitch <= MASK_DstBufferPitch * 4 &&
	  rb->base.Base.Width * rb->cpp <= rb->pitch &&
	  rb->base.Base.Width <= 4096 && rb->base.Base.Height <= 4096;
}

/* Select the render target, falling back to software for buffers the
 * hardware can not render to.
 */
void
sisUpdateDrawBuffer( struct gl_context *ctx )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct sis_renderbuffer *rb = NULL;
   struct sis_renderbuffer *drb = NULL;
   GLboolean fallback = GL_FALSE;

   FLUSH_BATCH( smesa );

   if (!_mesa_is_winsys_fbo(fb) || fb->_NumColorDrawBuffers != 1) {
      /* GL_NONE or GL_FRONT_AND_BACK or user framebuffer objects */
      fallback = GL_TRUE;
   } else {
      switch ( fb->_ColorDrawBufferIndexes[0] ) {
      case BUFFER_FRONT_LEFT:
      case BUFFER_BACK_LEFT:
	 rb = sis_renderbuffer(fb->_ColorDrawBuffers[0]);
	 break;
      default:
	 fallback = GL_TRUE;
	 break;
      }
   }

   if (rb && !sis_rt_ok(rb))
      fallback = GL_TRUE;

   if (rb && !fallback && fb->Visual.depthBits) {
      drb = ((struct sis_framebuffer *) fb)->depth_rb;
      if (!drb || !drb->bo || drb->pitch % 4 ||
	  drb->pitch > MASK_ZBufferPitch * 4 ||
	  rb->base.Base.Width * drb->cpp > drb->pitch ||
	  (uint64_t) drb->pitch * rb->base.Base.Height > drb->bo->size)
	 fallback = GL_TRUE;
   }

   if (fallback) {
      rb = NULL;
      drb = NULL;
   }

   if (rb != smesa->draw_rb || drb != smesa->depth_rb)
      smesa->dirty |= SIS_UPLOAD_CONTEXT | SIS_UPLOAD_CLIP;

   smesa->draw_rb = rb;
   smesa->depth_rb = drb;

   /* Depth writes and tests depend on the depth buffer */
   smesa->NewGLState |= _NEW_DEPTH;

   sisUpdateClipping( ctx );
   sisCalcViewport( ctx );

   FALLBACK( smesa, SIS_FALLBACK_DRAW_BUFFER, fallback );
}

/* Window front buffers are only requested from the loader while used */
static void
sisDDDrawBuffer( struct gl_context *ctx )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   __DRIcontext *driContext = smesa->driContext;

   if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer) &&
       driContext->driDrawablePriv)
      sis_update_renderbuffers( driContext, driContext->driDrawablePriv );

   sisUpdateDrawBuffer( ctx );
}

static void
sisDDReadBuffer( struct gl_context *ctx, GLenum mode )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   __DRIcontext *driContext = smesa->driContext;

   if (_mesa_is_front_buffer_reading(ctx->ReadBuffer) &&
       driContext->driReadablePriv)
      sis_update_renderbuffers( driContext, driContext->driReadablePriv );
}

/* Fallback to swrast for select and feedback.
 */
static void
sisDDRenderMode( struct gl_context *ctx, GLenum mode )
{
   FALLBACK( SIS_CONTEXT(ctx), SIS_FALLBACK_RENDERMODE, (mode != GL_RENDER) );
}

/* =============================================================
 * Hardware state
 */

/* Recomputes the 3D engine registers from the GL state */
static void
sisUpdateHWState( struct gl_context *ctx, GLuint new_state )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   __GLSiSHardware *hw = &smesa->hw;
   const struct gl_framebuffer *fb = ctx->DrawBuffer;
   const GLuint cmask = GET_COLORMASK(ctx->Color.ColorMask, 0);
   GLboolean blend_fallback = GL_FALSE;
   GLubyte refbyte;

   if (smesa->is6326) {
      sis6326UpdateHWState( ctx );
      return;
   }

   hw->hwCapEnable &= MASK_TextureEnable | MASK_TextureNumUsed;
   hw->hwCapEnable |= MASK_FogPerspectiveEnable | MASK_TextureCacheEnable |
		      MASK_TexturePerspectiveEnable;
   hw->hwCapEnable2 = MASK_TextureMipmapBiasEnable;

   if (ctx->Color.DitherFlag)
      hw->hwCapEnable |= MASK_DitherEnable;

   /* Alpha test */
   CLAMPED_FLOAT_TO_UBYTE(refbyte, ctx->Color.AlphaRef);
   hw->hwAlpha = (refbyte << 16) | sis_alpha_func(ctx->Color.AlphaFunc);
   if (ctx->Color.AlphaEnabled)
      hw->hwCapEnable |= MASK_AlphaTestEnable;

   /* Blending, separate alpha factors and other equations are not known */
   if (ctx->Color.BlendEnabled & 1) {
      const GLuint src = sis_blend_src(ctx->Color.Blend[0].SrcRGB);
      const GLuint dst = sis_blend_dst(ctx->Color.Blend[0].DstRGB);

      if (src == ~0u || dst == ~0u ||
	  ctx->Color.Blend[0].SrcRGB != ctx->Color.Blend[0].SrcA ||
	  ctx->Color.Blend[0].DstRGB != ctx->Color.Blend[0].DstA ||
	  ctx->Color.Blend[0].EquationRGB != GL_FUNC_ADD ||
	  ctx->Color.Blend[0].EquationA != GL_FUNC_ADD)
	 blend_fallback = GL_TRUE;
      else
	 hw->hwDstSrcBlend = src | dst;
      if (!ctx->Color.ColorLogicOpEnabled)
	 hw->hwCapEnable |= MASK_BlendEnable;
   } else {
      hw->hwDstSrcBlend = SiS_S_ONE | SiS_D_ZERO;
   }
   FALLBACK( smesa, SIS_FALLBACK_BLEND, blend_fallback );

   /* Logic op */
   hw->hwDstSet = ctx->Color.ColorLogicOpEnabled ?
		  sis_rop[ctx->Color._LogicOp & 0xf] : LOP_COPY;

   /* Color mask */
   if ((cmask & 0x7) != 0x7 || (fb->Visual.alphaBits && !(cmask & 0x8))) {
      hw->hwCapEnable2 |= MASK_AlphaMaskWriteEnable | MASK_ColorMaskWriteEnable;
      hw->hwDstMask = ((cmask & 0x1) ? smesa->redMask : 0) |
		      ((cmask & 0x2) ? smesa->greenMask : 0) |
		      ((cmask & 0x4) ? smesa->blueMask : 0) |
		      ((cmask & 0x8) ? smesa->alphaMask : 0);
   } else {
      hw->hwDstMask = 0xffffffff;
   }

   /* Culling, both faces culled draw nothing */
   smesa->cull_ccw = (ctx->Polygon.CullFaceMode == GL_FRONT &&
		      ctx->Polygon.FrontFace == GL_CCW) ||
		     (ctx->Polygon.CullFaceMode == GL_BACK &&
		      ctx->Polygon.FrontFace == GL_CW);
   if (ctx->Polygon.CullFlag)
      hw->hwCapEnable |= MASK_CullEnable;
   FALLBACK( smesa, SIS_FALLBACK_CULL, ctx->Polygon.CullFlag &&
	     ctx->Polygon.CullFaceMode == GL_FRONT_AND_BACK );

   /* Depth */
   hw->hwZ = sis_depth_func(ctx->Depth.Func);
   switch (smesa->zFormat) {
   case SIS_DEPTH_Z32:
      hw->hwZ |= SiS_ZFORMAT_Z32;
      break;
   case SIS_DEPTH_S8Z24:
      hw->hwZ |= SiS_ZFORMAT_S8Z24;
      break;
   default:
      hw->hwZ |= SiS_ZFORMAT_Z16;
      break;
   }
   hw->hwZMask = 0xffffffff;
   if (ctx->Depth.Test && smesa->depth_rb)
      hw->hwCapEnable |= MASK_ZTestEnable;

   /* Stencil, interleaved with 24 bit depth only */
   if (_mesa_stencil_is_enabled(ctx)) {
      if (smesa->zFormat != SIS_DEPTH_S8Z24 || !smesa->depth_rb) {
	 FALLBACK( smesa, SIS_FALLBACK_STENCIL, GL_TRUE );
      } else {
	 FALLBACK( smesa, SIS_FALLBACK_STENCIL, GL_FALSE );
	 hw->hwCapEnable |= MASK_StencilBufferEnable |
			    MASK_StencilTestEnable | MASK_StencilWriteEnable;
      }
   } else {
      FALLBACK( smesa, SIS_FALLBACK_STENCIL, GL_FALSE );
   }
   sisUpdateStencil( ctx );
   sisUpdateDepthMask( ctx );

   /* Fog and specular color */
   if (ctx->Fog.Enabled)
      hw->hwCapEnable |= MASK_FogEnable;
   sisUpdateFog( ctx );
   if (_mesa_need_secondary_color(ctx))
      hw->hwCapEnable |= MASK_SpecularEnable;

   smesa->flat_shade = ctx->Light.ShadeModel == GL_FLAT;

   (void) new_state;
   smesa->dirty |= SIS_UPLOAD_CONTEXT;
}

/* Fills a context packet with the render target and the current state */
void
sisSetupContextPacket( sisContextPtr smesa, struct drm_sis_pkt_context *c )
{
   struct sis_renderbuffer *rb = smesa->draw_rb;
   struct sis_renderbuffer *drb = smesa->depth_rb;
   const __GLSiSHardware *hw = &smesa->hw;

   c->color_bo = sis_cmdbuf_add_bo( &smesa->cmdbuf, rb->bo,
				    SIS_SUBMIT_BO_WRITE, false );
   c->color_offset = 0;
   c->color_pitch = rb->pitch;
   c->color_format = rb->cpp == 2 ? SIS_COLOR_RGB565 : SIS_COLOR_ARGB8888;
   if (drb) {
      c->depth_bo = sis_cmdbuf_add_bo( &smesa->cmdbuf, drb->bo,
				       SIS_SUBMIT_BO_READ |
				       SIS_SUBMIT_BO_WRITE, false );
      c->depth_offset = 0;
      c->depth_pitch = drb->pitch;
      c->depth_format = smesa->zFormat;
   } else {
      c->depth_bo = SIS_NO_BO;
      c->depth_offset = 0;
      c->depth_pitch = 0;
      c->depth_format = SIS_DEPTH_NONE;
   }
   c->width = rb->base.Base.Width;
   c->height = rb->base.Base.Height;
   c->tenable = hw->hwCapEnable;
   c->tenable2 = hw->hwCapEnable2;
   c->zset = hw->hwZ;
   c->zbias = hw->hwZBias;
   c->zmask = hw->hwZMask;
   c->alphaset = hw->hwAlpha;
   c->dstset = hw->hwDstSet;
   c->dstmask = hw->hwDstMask;
   c->fogset = hw->hwFog;
   c->fogfar = hw->hwFogFar;
   c->foginv = hw->hwFogInverse;
   c->fogdensity = hw->hwFogDensity;
   c->stencilset = hw->hwStSetting;
   c->stencilset2 = hw->hwStSetting2;
   c->blend = hw->hwDstSrcBlend;
   c->texblend_factor = hw->hwTexEnvColor;
   c->texblend_color0 = hw->hwTexBlendColor0;
   c->texblend_color1 = hw->hwTexBlendColor1;
   c->texblend_alpha0 = hw->hwTexBlendAlpha0;
   c->texblend_alpha1 = hw->hwTexBlendAlpha1;
}

static GLboolean
sis6326EmitTexture( sisContextPtr smesa )
{
   const struct sis_tex_unit *tu = &smesa->tex[0];
   const sisTexObjPtr t = tu->obj;
   struct drm_sis_pkt_texture_6326 *pkt;
   GLint i, n = t->lastLevel - t->firstLevel + 1;

   pkt = (struct drm_sis_pkt_texture_6326 *)
      sis_cmdbuf_packet( &smesa->cmdbuf, SIS_PKT_TEXTURE_6326,
			 sizeof(*pkt) / 4 );
   if (!pkt)
      return GL_FALSE;

   memset( pkt, 0, sizeof(*pkt) );
   pkt->bo = sis_cmdbuf_add_bo( &smesa->cmdbuf, t->bo, SIS_SUBMIT_BO_READ,
				true );
   pkt->set = tu->set;
   pkt->blend = tu->blend;
   pkt->size = tu->size;
   pkt->lum_color = tu->lum;
   pkt->border = tu->border;
   for (i = 0; i < n; i++) {
      pkt->offset[i] = t->offsets[i];
      pkt->pitch[i] = t->pitches[i];
   }
   return GL_TRUE;
}

static GLboolean
sisEmitTexture( sisContextPtr smesa, int unit )
{
   const struct sis_tex_unit *tu = &smesa->tex[unit];
   const sisTexObjPtr t = tu->obj;
   struct drm_sis_pkt_texture *pkt;
   GLint i, n = t->lastLevel - t->firstLevel + 1;

   pkt = (struct drm_sis_pkt_texture *)
      sis_cmdbuf_packet( &smesa->cmdbuf, SIS_PKT_TEXTURE, sizeof(*pkt) / 4 );
   if (!pkt)
      return GL_FALSE;

   memset( pkt, 0, sizeof(*pkt) );
   pkt->unit = unit;
   pkt->bo = sis_cmdbuf_add_bo( &smesa->cmdbuf, t->bo, SIS_SUBMIT_BO_READ,
				true );
   pkt->set = tu->set;
   pkt->mip = tu->mip;
   pkt->border = tu->border;
   for (i = 0; i < n; i++) {
      pkt->offset[i] = t->offsets[i];
      pkt->pitch[i] = t->pitches[i];
   }
   return GL_TRUE;
}

/**
 * Queue the state for the next vertex packet of ndw dwords, the batch is
 * submitted first if the buffers or the commands would not fit.
 */
GLboolean
sisEmitHwState( sisContextPtr smesa, unsigned ndw )
{
   struct sis_renderbuffer *rb = smesa->draw_rb;
   struct sis_renderbuffer *drb = smesa->depth_rb;
   struct sis_bo *bos[3 + SIS_MAX_TEXTURES];
   bool tex[3 + SIS_MAX_TEXTURES];
   unsigned nr_bos = 0, extra, i;

   tex[nr_bos] = false;
   bos[nr_bos++] = rb->bo;
   if (drb) {
      tex[nr_bos] = false;
      bos[nr_bos++] = drb->bo;
   }
   if (rb->alpha_rb && rb->alpha_rb->bo) {
      tex[nr_bos] = false;
      bos[nr_bos++] = rb->alpha_rb->bo;
   }
   for (i = 0; i < SIS_MAX_TEXTURES; i++) {
      if (smesa->tex[i].obj) {
	 tex[nr_bos] = true;
	 bos[nr_bos++] = smesa->tex[i].obj->bo;
      }
   }

   extra = (1 + sizeof(struct drm_sis_pkt_context) / 4) +
	   2 * (1 + sizeof(struct drm_sis_pkt_texture) / 4) +
	   (1 + sizeof(struct drm_sis_pkt_clip) / 4);

   if (!sisReserveBatch( smesa, bos, tex, nr_bos, extra + ndw )) {
      fprintf(stderr, "sis: render target and textures exceed video memory\n");
      return GL_FALSE;
   }

   if ((smesa->dirty & SIS_UPLOAD_CONTEXT) && smesa->is6326) {
      struct drm_sis_pkt_context_6326 *c;

      c = (struct drm_sis_pkt_context_6326 *)
	 sis_cmdbuf_packet( &smesa->cmdbuf, SIS_PKT_CONTEXT_6326,
			    sizeof(*c) / 4 );
      if (!c)
	 return GL_FALSE;
      sis6326SetupContextPacket( smesa, c );
      smesa->dirty |= SIS_UPLOAD_CLIP;
   } else if (smesa->dirty & SIS_UPLOAD_CONTEXT) {
      struct drm_sis_pkt_context *c;

      c = (struct drm_sis_pkt_context *)
	 sis_cmdbuf_packet( &smesa->cmdbuf, SIS_PKT_CONTEXT, sizeof(*c) / 4 );
      if (!c)
	 return GL_FALSE;
      sisSetupContextPacket( smesa, c );

      /* The kernel drops the texture state with a new context */
      smesa->dirty |= SIS_UPLOAD_CLIP | SIS_UPLOAD_TEX0 | SIS_UPLOAD_TEX1;
   }

   if (smesa->is6326) {
      if ((smesa->dirty & SIS_UPLOAD_TEX0) && smesa->tex[0].obj &&
	  !sis6326EmitTexture( smesa ))
	 return GL_FALSE;
   } else {
      for (i = 0; i < SIS_MAX_TEXTURES; i++) {
	 if ((smesa->dirty & (SIS_UPLOAD_TEX0 << i)) && smesa->tex[i].obj &&
	     !sisEmitTexture( smesa, i ))
	    return GL_FALSE;
      }
   }

   if (smesa->dirty & SIS_UPLOAD_CLIP) {
      const GLuint x1 = MIN2(smesa->clip.x1, rb->base.Base.Width);
      const GLuint y1 = MIN2(smesa->clip.y1, rb->base.Base.Height);
      const GLuint x2 = MIN2(smesa->clip.x2, rb->base.Base.Width);
      const GLuint y2 = MIN2(smesa->clip.y2, rb->base.Base.Height);
      struct drm_sis_pkt_clip *clip;

      /* An empty scissor draws nothing, the vertices are dropped */
      if (x1 >= x2 || y1 >= y2) {
	 smesa->dirty = SIS_UPLOAD_CLIP;
	 return GL_FALSE;
      }

      clip = (struct drm_sis_pkt_clip *)
	 sis_cmdbuf_packet( &smesa->cmdbuf, SIS_PKT_CLIP, sizeof(*clip) / 4 );
      if (!clip)
	 return GL_FALSE;
      clip->x1 = x1;
      clip->y1 = y1;
      clip->x2 = x2;
      clip->y2 = y2;
   }

   smesa->dirty = 0;

   if (smesa->glCtx.DrawBuffer->_ColorDrawBufferIndexes[0] == BUFFER_FRONT_LEFT)
      smesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

/* =============================================================
 * State validation
 */

#define _SIS_NEW_HWSTATE (_NEW_COLOR | _NEW_DEPTH | _NEW_STENCIL |	\
			  _NEW_FOG | _NEW_LIGHT | _NEW_POLYGON |	\
			  _NEW_BUFFERS | _NEW_TEXTURE)

void
sisValidateState( struct gl_context *ctx )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   GLuint new_state = smesa->NewGLState;

   FLUSH_BATCH( smesa );

   if (new_state & _NEW_BUFFERS)
      sisUpdateDrawBuffer( ctx );

   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT)) {
      sisUpdateClipping( ctx );
      sisCalcViewport( ctx );
   }

   if (new_state & _NEW_TEXTURE)
      sisUpdateTextureState( ctx );

   if (smesa->NewGLState & _SIS_NEW_HWSTATE)
      sisUpdateHWState( ctx, smesa->NewGLState );

   if (!smesa->Fallback)
      sisChooseRenderState( ctx );

   smesa->NewGLState = 0;
}

static void
sisDDInvalidateState( struct gl_context *ctx )
{
   GLuint new_state = ctx->NewState;

   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);

   _swrast_InvalidateState( ctx, new_state );
   _swsetup_InvalidateState( ctx, new_state );
   _tnl_InvalidateState( ctx, new_state );
   SIS_CONTEXT(ctx)->NewGLState |= new_state;
}

static void
sisRunPipeline( struct gl_context *ctx )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);

   sisPrepareRender( smesa );

   if (smesa->NewGLState)
      sisValidateState( ctx );

   _tnl_run_pipeline( ctx );
}

/* Initialize the context's hardware state.
 */
void
sisDDInitState( sisContextPtr smesa )
{
   struct gl_context *ctx = &smesa->glCtx;
   __GLSiSHardware *hw = &smesa->hw;

   memset( hw, 0, sizeof(*hw) );

   /* Texture Blending setting -- use fragment color/alpha*/
   hw->hwTexBlendColor0 = STAGE0_C_CF;
   hw->hwTexBlendColor1 = STAGE1_C_CF;
   hw->hwTexBlendAlpha0 = STAGE0_A_AF;
   hw->hwTexBlendAlpha1 = STAGE1_A_AF;

   /* Polygon offset units in the [0, 1] depth of the vertices */
   switch (ctx->Visual.depthBits) {
   case 32:
      smesa->zFormat = SIS_DEPTH_Z32;
      smesa->depth_scale = 1.0 / (GLfloat)0xffffffff;
      break;
   case 24:
      smesa->zFormat = SIS_DEPTH_S8Z24;
      smesa->depth_scale = 1.0 / (GLfloat)0xffffff;
      break;
   case 16:
      smesa->zFormat = SIS_DEPTH_Z16;
      smesa->depth_scale = 1.0 / (GLfloat)0xffff;
      break;
   default:
      smesa->zFormat = SIS_DEPTH_NONE;
      smesa->depth_scale = 1.0 / (GLfloat)0xffff;
      break;
   }

   smesa->tmu_source[0] = 0;
   smesa->tmu_source[1] = 1;
   smesa->hw_primitive = SIS_PRIM_TRIANGLES;
   smesa->dirty = SIS_UPLOAD_ALL;
   smesa->NewGLState = ~0;
}

/* Initialize the driver's state functions.
 */
void
sisDDInitStateFuncs( struct gl_context *ctx )
{
   ctx->Driver.UpdateState	 = sisDDInvalidateState;
   ctx->Driver.DrawBuffer	 = sisDDDrawBuffer;
   ctx->Driver.ReadBuffer	 = sisDDReadBuffer;
   ctx->Driver.RenderMode	 = sisDDRenderMode;

   TNL_CONTEXT(ctx)->Driver.RunPipeline = sisRunPipeline;
}
