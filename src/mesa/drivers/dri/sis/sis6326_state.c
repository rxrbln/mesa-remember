/*
 * SiS 6326 3D state: the GL state mapped to the 6326 register layout of
 * the kernel's SIS_PKT_CONTEXT_6326.
 *
 * Copyright 2005 Eric Anholt
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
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
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include "sis_context.h"
#include "sis_state.h"
#include "sis_tris.h"
#include "sis6326_reg.h"

#include "main/macros.h"
#include "main/state.h"
#include "main/stencil.h"

static GLuint
sis6326_depth_func( GLenum func )
{
   switch (func) {
   case GL_NEVER:    return S6326_Z_NEVER;
   case GL_LESS:     return S6326_Z_LESS;
   case GL_EQUAL:    return S6326_Z_EQUAL;
   case GL_LEQUAL:   return S6326_Z_LEQUAL;
   case GL_GREATER:  return S6326_Z_GREATER;
   case GL_NOTEQUAL: return S6326_Z_NOTEQUAL;
   case GL_GEQUAL:   return S6326_Z_GEQUAL;
   default:          return S6326_Z_ALWAYS;
   }
}

static GLuint
sis6326_alpha_func( GLenum func )
{
   switch (func) {
   case GL_NEVER:    return S6326_ALPHA_NEVER;
   case GL_LESS:     return S6326_ALPHA_LESS;
   case GL_EQUAL:    return S6326_ALPHA_EQUAL;
   case GL_LEQUAL:   return S6326_ALPHA_LEQUAL;
   case GL_GREATER:  return S6326_ALPHA_GREATER;
   case GL_NOTEQUAL: return S6326_ALPHA_NOTEQUAL;
   case GL_GEQUAL:   return S6326_ALPHA_GEQUAL;
   default:          return S6326_ALPHA_ALWAYS;
   }
}

/* Returns ~0 for factors without hardware support */
static GLuint
sis6326_blend_dst( GLenum factor )
{
   switch (factor) {
   case GL_ZERO:                return S6326_D_ZERO;
   case GL_ONE:                 return S6326_D_ONE;
   case GL_SRC_COLOR:           return S6326_D_SRC_COLOR;
   case GL_ONE_MINUS_SRC_COLOR: return S6326_D_ONE_MINUS_SRC_COLOR;
   case GL_SRC_ALPHA:           return S6326_D_SRC_ALPHA;
   case GL_ONE_MINUS_SRC_ALPHA: return S6326_D_ONE_MINUS_SRC_ALPHA;
   case GL_DST_ALPHA:           return S6326_D_DST_ALPHA;
   case GL_ONE_MINUS_DST_ALPHA: return S6326_D_ONE_MINUS_DST_ALPHA;
   default:                     return ~0u;
   }
}

static GLuint
sis6326_blend_src( GLenum factor )
{
   switch (factor) {
   case GL_ZERO:                return S6326_S_ZERO;
   case GL_ONE:                 return S6326_S_ONE;
   case GL_SRC_ALPHA:           return S6326_S_SRC_ALPHA;
   case GL_ONE_MINUS_SRC_ALPHA: return S6326_S_ONE_MINUS_SRC_ALPHA;
   case GL_DST_ALPHA:           return S6326_S_DST_ALPHA;
   case GL_ONE_MINUS_DST_ALPHA: return S6326_S_ONE_MINUS_DST_ALPHA;
   case GL_DST_COLOR:           return S6326_S_DST_COLOR;
   case GL_ONE_MINUS_DST_COLOR: return S6326_S_ONE_MINUS_DST_COLOR;
   case GL_SRC_ALPHA_SATURATE:  return S6326_S_SRC_ALPHA_SATURATE;
   default:                     return ~0u;
   }
}

/*
 * The 6326 has no colour or stencil masks, no stencil, no culling and
 * draws fog from per vertex factors computed by TNL; one texture unit,
 * see sisUpdateTextureState.
 */
void
sis6326UpdateHWState( struct gl_context *ctx )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   __GLSiSHardware *hw = &smesa->hw;
   const GLuint cmask = GET_COLORMASK(ctx->Color.ColorMask, 0);
   GLboolean blend_fallback = GL_FALSE;
   GLubyte refbyte;

   hw->hwCapEnable = S6326_ENABLE_PrimSetup;
   if (ctx->Color.DitherFlag)
      hw->hwCapEnable |= S6326_ENABLE_Dither;

   CLAMPED_FLOAT_TO_UBYTE(refbyte, ctx->Color.AlphaRef);
   hw->hwAlpha = (refbyte << 16) | sis6326_alpha_func(ctx->Color.AlphaFunc);
   if (ctx->Color.AlphaEnabled)
      hw->hwCapEnable |= S6326_ENABLE_AlphaTest;

   if (ctx->Color.BlendEnabled & 1) {
      const GLuint src = sis6326_blend_src(ctx->Color.Blend[0].SrcRGB);
      const GLuint dst = sis6326_blend_dst(ctx->Color.Blend[0].DstRGB);

      if (src == ~0u || dst == ~0u ||
	  ctx->Color.Blend[0].SrcRGB != ctx->Color.Blend[0].SrcA ||
	  ctx->Color.Blend[0].DstRGB != ctx->Color.Blend[0].DstA ||
	  ctx->Color.Blend[0].EquationRGB != GL_FUNC_ADD ||
	  ctx->Color.Blend[0].EquationA != GL_FUNC_ADD)
	 blend_fallback = GL_TRUE;
      else
	 hw->hwDstSrcBlend = src | dst;
      if (!ctx->Color.ColorLogicOpEnabled)
	 hw->hwCapEnable |= S6326_ENABLE_Blend;
   } else {
      hw->hwDstSrcBlend = S6326_S_ONE | S6326_D_ZERO;
   }
   FALLBACK( smesa, SIS_FALLBACK_BLEND, blend_fallback );

   /* Same raster operation codes as the 300 series */
   hw->hwDstSet = ctx->Color.ColorLogicOpEnabled ?
		  sis_rop[ctx->Color._LogicOp & 0xf] : sis_rop[COLOR_LOGICOP_COPY];

   /* The alpha planes have their own write enable, colours have none */
   FALLBACK( smesa, SIS_FALLBACK_WRITEMASK, (cmask & 0x7) != 0x7 );
   if (smesa->draw_rb && smesa->draw_rb->alpha_rb) {
      hw->hwCapEnable |= S6326_ENABLE_AlphaBuffer;
      if (cmask & 0x8)
	 hw->hwCapEnable |= S6326_ENABLE_AlphaWrite;
   }

   /* Raster operations reading the destination lock the engine up with
    * alpha buffer writes, only CLEAR, COPY(_INVERTED) and SET are safe
    */
   FALLBACK( smesa, SIS_FALLBACK_LOGICOP,
	     (hw->hwCapEnable & S6326_ENABLE_AlphaWrite) &&
	     ctx->Color.ColorLogicOpEnabled &&
	     ctx->Color._LogicOp != COLOR_LOGICOP_CLEAR &&
	     ctx->Color._LogicOp != COLOR_LOGICOP_COPY &&
	     ctx->Color._LogicOp != COLOR_LOGICOP_COPY_INVERTED &&
	     ctx->Color._LogicOp != COLOR_LOGICOP_SET );

   /* Bit n culls triangles with (area > 0) == n; like t_dd_tritmp.h the
    * back faces are those with (area > 0) != front bit
    */
   smesa->cull_faces = 0;
   if (ctx->Polygon.CullFlag) {
      const GLuint fb = _mesa_polygon_get_front_bit(ctx);

      smesa->cull_faces = ctx->Polygon.CullFaceMode == GL_FRONT ? 1 << fb :
			  ctx->Polygon.CullFaceMode == GL_BACK ? 1 << !fb : 3;
   }

   hw->hwZ = sis6326_depth_func(ctx->Depth.Func);
   if (ctx->Depth.Test && smesa->depth_rb) {
      hw->hwCapEnable |= S6326_ENABLE_ZTest;
      if (ctx->Depth.Mask)
	 hw->hwCapEnable |= S6326_ENABLE_ZWrite;
   }

   FALLBACK( smesa, SIS_FALLBACK_STENCIL, _mesa_stencil_is_enabled(ctx) );
   /* Vertex fog: the specular alpha weights the fragment against the colour */
   hw->hwFog = S6326_FOG_VERTEX |
	       (FLOAT_TO_UBYTE( ctx->Fog.Color[0] ) << 16) |
	       (FLOAT_TO_UBYTE( ctx->Fog.Color[1] ) << 8) |
	       FLOAT_TO_UBYTE( ctx->Fog.Color[2] );
   if (ctx->Fog.Enabled)
      hw->hwCapEnable |= S6326_ENABLE_Fog;

   if (_mesa_need_secondary_color(ctx))
      hw->hwCapEnable |= S6326_ENABLE_Specular;

   /* The texture cache is cleared by the kernel on every texture packet */
   if (smesa->tex[0].obj)
      hw->hwCapEnable |= S6326_ENABLE_Texture | S6326_ENABLE_TextureCache |
			 S6326_ENABLE_LargeCache |
			 S6326_ENABLE_TexturePerspective;

   smesa->flat_shade = ctx->Light.ShadeModel == GL_FLAT;
   smesa->dirty |= SIS_UPLOAD_CONTEXT;
}

/* Fills a 6326 context packet with the render target and the current state */
void
sis6326SetupContextPacket( sisContextPtr smesa,
			   struct drm_sis_pkt_context_6326 *c )
{
   struct sis_renderbuffer *rb = smesa->draw_rb;
   struct sis_renderbuffer *drb = smesa->depth_rb;
   const __GLSiSHardware *hw = &smesa->hw;

   memset( c, 0, sizeof(*c) );
   c->color_bo = sis_cmdbuf_add_bo( &smesa->cmdbuf, rb->bo,
				    SIS_SUBMIT_BO_WRITE, false );
   c->color_pitch = rb->pitch;
   c->color_format = rb->cpp == 2 ? SIS_COLOR_RGB565 : SIS_COLOR_ARGB8888;
   if (drb) {
      c->depth_bo = sis_cmdbuf_add_bo( &smesa->cmdbuf, drb->bo,
				       SIS_SUBMIT_BO_READ |
				       SIS_SUBMIT_BO_WRITE, false );
      c->depth_pitch = drb->pitch;
      c->depth_format = SIS_DEPTH_Z16;
   } else {
      c->depth_bo = SIS_NO_BO;
      c->depth_format = SIS_DEPTH_NONE;
   }
   if (rb->alpha_rb && rb->alpha_rb->bo) {
      c->alpha_bo = sis_cmdbuf_add_bo( &smesa->cmdbuf, rb->alpha_rb->bo,
				       SIS_SUBMIT_BO_READ |
				       SIS_SUBMIT_BO_WRITE, false );
      c->alpha_pitch = rb->alpha_rb->pitch;
   } else {
      c->alpha_bo = SIS_NO_BO;
   }
   c->width = rb->base.Base.Width;
   c->height = rb->base.Base.Height;
   c->tenable = hw->hwCapEnable;
   c->zset = hw->hwZ;
   c->alphaset = hw->hwAlpha;
   c->dstset = hw->hwDstSet;
   c->fogset = hw->hwFog;
   c->blend = hw->hwDstSrcBlend;
}
