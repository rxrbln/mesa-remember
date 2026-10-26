/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright 2026 René Rebe <rene@exactco.de>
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
 * GARETH HUGHES BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *	Leif Delgass <ldelgass@retinalburn.net>
 *	José Fonseca <j_r_fonseca@yahoo.co.uk>
 */

#include "verite_context.h"
#include "verite_state.h"
#include "verite_ioctl.h"
#include "verite_tris.h"
#include "verite_vb.h"
#include "verite_tex.h"

#include "main/enums.h"
#include "main/colormac.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/state.h"
#include "main/viewport.h"
#include "math/m_matrix.h"
#include "swrast/swrast.h"
#include "vbo/vbo.h"
#include "tnl/tnl.h"
#include "swrast_setup/swrast_setup.h"


/* GL depth function as ZBufMode */
static GLuint veriteDepthMode( GLenum func )
{
   switch ( func ) {
   case GL_NEVER:	return VERITE_Z_NEVER;
   case GL_LESS:	return VERITE_Z_LESS;
   case GL_LEQUAL:	return VERITE_Z_LEQUAL;
   case GL_EQUAL:	return VERITE_Z_EQUAL;
   case GL_GEQUAL:	return VERITE_Z_GEQUAL;
   case GL_GREATER:	return VERITE_Z_GREATER;
   case GL_NOTEQUAL:	return VERITE_Z_NOTEQUAL;
   default:		return VERITE_Z_ALWAYS;
   }
}

/* Source blend factor, ~0 without hardware; without destination alpha it
 * reads as one
 */
static GLuint veriteBlendSrc( GLenum factor, GLboolean dst_alpha )
{
   switch ( factor ) {
   case GL_ZERO:			return VERITE_BSRC_ZERO;
   case GL_ONE:				return VERITE_BSRC_ONE;
   case GL_SRC_COLOR:			return VERITE_BSRC_SRC_COLOR;
   case GL_ONE_MINUS_SRC_COLOR:		return VERITE_BSRC_OM_SRC_COLOR;
   case GL_DST_COLOR:			return VERITE_BSRC_DST_COLOR;
   case GL_ONE_MINUS_DST_COLOR:		return VERITE_BSRC_OM_DST_COLOR;
   case GL_SRC_ALPHA:			return VERITE_BSRC_SRC_ALPHA;
   case GL_ONE_MINUS_SRC_ALPHA:		return VERITE_BSRC_OM_SRC_ALPHA;
   case GL_DST_ALPHA:
      return dst_alpha ? VERITE_BSRC_DST_ALPHA : VERITE_BSRC_ONE;
   case GL_ONE_MINUS_DST_ALPHA:
      return dst_alpha ? VERITE_BSRC_OM_DST_ALPHA : VERITE_BSRC_ZERO;
   case GL_SRC_ALPHA_SATURATE:
      return dst_alpha ? VERITE_BSRC_SRC_ALPHA_SAT : VERITE_BSRC_ZERO;
   default:
      return ~0u;
   }
}

static GLuint veriteBlendDst( GLenum factor, GLboolean dst_alpha )
{
   switch ( factor ) {
   case GL_ZERO:			return VERITE_BDST_ZERO;
   case GL_ONE:				return VERITE_BDST_ONE;
   case GL_SRC_COLOR:			return VERITE_BDST_SRC_COLOR;
   case GL_ONE_MINUS_SRC_COLOR:		return VERITE_BDST_OM_SRC_COLOR;
   case GL_DST_COLOR:			return VERITE_BDST_DST_COLOR;
   case GL_ONE_MINUS_DST_COLOR:		return VERITE_BDST_OM_DST_COLOR;
   case GL_SRC_ALPHA:			return VERITE_BDST_SRC_ALPHA;
   case GL_ONE_MINUS_SRC_ALPHA:		return VERITE_BDST_OM_SRC_ALPHA;
   case GL_DST_ALPHA:
      return dst_alpha ? VERITE_BDST_DST_ALPHA : VERITE_BDST_ONE;
   case GL_ONE_MINUS_DST_ALPHA:
      return dst_alpha ? VERITE_BDST_OM_DST_ALPHA : VERITE_BDST_ZERO;
   case GL_SRC_ALPHA_SATURATE:
      return dst_alpha ? VERITE_BDST_SRC_ALPHA_SAT : VERITE_BDST_ZERO;
   default:
      return ~0u;
   }
}

static GLboolean veriteBlendReadsSrcAlpha( GLenum factor )
{
   return factor == GL_SRC_ALPHA || factor == GL_ONE_MINUS_SRC_ALPHA ||
	  factor == GL_SRC_ALPHA_SATURATE;
}

/* ALUMode of the GL logic op, the codes are the truth table of f(S, D) */
static const GLubyte veriteAluMode[16] = {
   0x0,	/* CLEAR */
   0x8,	/* AND */
   0x4,	/* AND_REVERSE */
   0xc,	/* COPY */
   0x2,	/* AND_INVERTED */
   0xa,	/* NOOP */
   0x6,	/* XOR */
   0xe,	/* OR */
   0x1,	/* NOR */
   0x9,	/* EQUIV */
   0x5,	/* INVERT */
   0xd,	/* OR_REVERSE */
   0x3,	/* COPY_INVERTED */
   0xb,	/* OR_INVERTED */
   0x7,	/* NAND */
   0xf,	/* SET */
};

static void veriteSetReg( veriteContextPtr vmesa, GLuint *reg, GLuint val )
{
   if ( *reg != val ) {
      *reg = val;
      vmesa->dirty |= VERITE_UPLOAD_CONTEXT;
   }
}

/* =============================================================
 * Pixel engine: logic op, blending, alpha test, masks, depth, fog
 */

static void veriteUpdatePixelState( struct gl_context *ctx )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   const GLuint cpp = vmesa->draw_rb ? vmesa->draw_rb->cpp : vmesa->cpp;
   const GLboolean dst_alpha = cpp == 4;
   const struct gl_framebuffer *fb = ctx->DrawBuffer;
   GLuint mode = 0, thres = 0;
   GLboolean blend_fallback = GL_FALSE, alpha_fallback = GL_FALSE;
   GLboolean need_alpha = dst_alpha && fb->Visual.alphaBits > 0;

   if ( ctx->Color.ColorLogicOpEnabled ) {
      mode |= veriteAluMode[ctx->Color._LogicOp & 0xf] << VERITE_DST_ALU_SHIFT;
   } else {
      mode |= VERITE_ALU_COPY << VERITE_DST_ALU_SHIFT;

      if ( ctx->Color.BlendEnabled & 1 ) {
	 const __typeof__(ctx->Color.Blend[0]) *b = &ctx->Color.Blend[0];
	 const GLuint src = veriteBlendSrc( b->SrcRGB, dst_alpha );
	 const GLuint dst = veriteBlendDst( b->DstRGB, dst_alpha );

	 /* One factor pair and the add equation for RGB and alpha; alpha
	  * only matters with destination alpha
	  */
	 if ( src == ~0u || dst == ~0u || b->EquationRGB != GL_FUNC_ADD ||
	      (dst_alpha && (b->SrcA != b->SrcRGB || b->DstA != b->DstRGB ||
			     b->EquationA != GL_FUNC_ADD)) )
	    blend_fallback = GL_TRUE;
	 else
	    mode |= VERITE_DST_BLEND_EN |
		    src << VERITE_DST_BLEND_SRC_SHIFT |
		    dst << VERITE_DST_BLEND_DST_SHIFT;

	 if ( veriteBlendReadsSrcAlpha( b->SrcRGB ) ||
	      veriteBlendReadsSrcAlpha( b->DstRGB ) )
	    need_alpha = GL_TRUE;
      }
   }

   /* TranspReject drops fragments with alpha <= threshold */
   if ( ctx->Color.AlphaEnabled ) {
      GLubyte ref;

      CLAMPED_FLOAT_TO_UBYTE( ref, ctx->Color.AlphaRef );
      need_alpha = GL_TRUE;
      switch ( ctx->Color.AlphaFunc ) {
      case GL_ALWAYS:
	 break;
      case GL_GREATER:
	 mode |= VERITE_DST_TRANSP_REJECT;
	 thres = ref;
	 break;
      case GL_GEQUAL:
	 if ( ref ) {
	    mode |= VERITE_DST_TRANSP_REJECT;
	    thres = ref - 1;
	 }
	 break;
      default:
	 alpha_fallback = GL_TRUE;
	 break;
      }
   }

   /* No depth test means no depth writes either */
   if ( ctx->Depth.Test && vmesa->depth_rb ) {
      mode |= veriteDepthMode( ctx->Depth.Func ) << VERITE_DST_ZMODE_SHIFT;
      if ( ctx->Depth.Mask )
	 mode |= VERITE_DST_ZWRITE;
   }

   if ( ctx->Color.DitherFlag && cpp == 2 )
      mode |= VERITE_DST_DITHER;

   if ( ctx->Fog.Enabled )
      mode |= VERITE_DST_FOG;

   FALLBACK( vmesa, VERITE_FALLBACK_BLEND_FUNC, blend_fallback );
   FALLBACK( vmesa, VERITE_FALLBACK_ALPHA_TEST, alpha_fallback );

   if ( vmesa->need_alpha != need_alpha ) {
      vmesa->need_alpha = need_alpha;
      FLUSH_BATCH( vmesa );
   }

   veriteSetReg( vmesa, &vmesa->setup.dst_mode, mode );
   veriteSetReg( vmesa, &vmesa->setup.alpha_thres, thres );
   veriteSetReg( vmesa, &vmesa->setup.pmask,
		 veriteColorPlaneMask( cpp, GET_COLORMASK(ctx->Color.ColorMask, 0) ) );
}

static void veriteUpdateFogColor( struct gl_context *ctx )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   GLubyte c[3];

   CLAMPED_FLOAT_TO_UBYTE( c[0], ctx->Fog.Color[0] );
   CLAMPED_FLOAT_TO_UBYTE( c[1], ctx->Fog.Color[1] );
   CLAMPED_FLOAT_TO_UBYTE( c[2], ctx->Fog.Color[2] );
   veriteSetReg( vmesa, &vmesa->setup.fog_color,
		 (c[0] << 16) | (c[1] << 8) | c[2] );
}

/* The microcode draws every triangle, culling is done on the host */
static void veriteUpdateCull( struct gl_context *ctx )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   GLuint mask = 0;

   if ( ctx->Polygon.CullFlag ) {
      switch ( ctx->Polygon.CullFaceMode ) {
      case GL_FRONT:		mask = 0x1; break;
      case GL_BACK:		mask = 0x2; break;
      case GL_FRONT_AND_BACK:	mask = 0x3; break;
      default:			break;
      }
   }
   if ( vmesa->cull_mask != mask ) {
      vmesa->cull_mask = mask;
      vmesa->NewGLState |= _NEW_POLYGON;
   }
}

/* Separate specular colour is added on the host, which is exact without
 * texturing only; programs run in software
 */
static void veriteUpdateColorSum( struct gl_context *ctx )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   const GLboolean spec = _mesa_need_secondary_color( ctx );

   FALLBACK( vmesa, VERITE_FALLBACK_SPECULAR,
	     spec && ctx->Texture._MaxEnabledTexImageUnit != -1 );
   FALLBACK( vmesa, VERITE_FALLBACK_PROGRAM,
	     ctx->FragmentProgram._Current != NULL &&
	     !ctx->FragmentProgram._UsesTexEnvProgram );
}

static void veriteDDStateChanged( struct gl_context *ctx, GLuint flags )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);

   FLUSH_BATCH( vmesa );
   vmesa->new_state |= flags;
}

static void veriteDDAlphaFunc( struct gl_context *ctx, GLenum func, GLfloat ref )
{
   veriteDDStateChanged( ctx, VERITE_NEW_ALPHA );
}

/* Equations other than add fall back while blending is enabled */
static void veriteDDBlendEquationSeparate( struct gl_context *ctx,
					   GLenum modeRGB, GLenum modeA )
{
   veriteDDStateChanged( ctx, VERITE_NEW_ALPHA );
}

static void veriteDDBlendFuncSeparate( struct gl_context *ctx,
				       GLenum sfactorRGB, GLenum dfactorRGB,
				       GLenum sfactorA, GLenum dfactorA )
{
   veriteDDStateChanged( ctx, VERITE_NEW_ALPHA );
}

static void veriteDDColorMask( struct gl_context *ctx,
			       GLboolean r, GLboolean g,
			       GLboolean b, GLboolean a )
{
   veriteDDStateChanged( ctx, VERITE_NEW_ALPHA );
}

static void veriteDDLogicOpCode( struct gl_context *ctx,
				 enum gl_logicop_mode opcode )
{
   veriteDDStateChanged( ctx, VERITE_NEW_ALPHA );
}

static void veriteDDDepthFunc( struct gl_context *ctx, GLenum func )
{
   veriteDDStateChanged( ctx, VERITE_NEW_DEPTH );
}

static void veriteDDDepthMask( struct gl_context *ctx, GLboolean flag )
{
   veriteDDStateChanged( ctx, VERITE_NEW_DEPTH );
}

static void veriteDDFogfv( struct gl_context *ctx, GLenum pname, const GLfloat *param )
{
   veriteDDStateChanged( ctx, VERITE_NEW_FOG );
}

static void veriteDDCullFace( struct gl_context *ctx, GLenum mode )
{
   veriteDDStateChanged( ctx, VERITE_NEW_CULL );
}

static void veriteDDFrontFace( struct gl_context *ctx, GLenum mode )
{
   veriteDDStateChanged( ctx, VERITE_NEW_CULL );
}

static void veriteDDLightModelfv( struct gl_context *ctx, GLenum pname,
				  const GLfloat *param )
{
   if ( pname == GL_LIGHT_MODEL_COLOR_CONTROL )
      veriteDDStateChanged( ctx, VERITE_NEW_CONTEXT );
}

/* =============================================================
 * Clipping
 */

/* The scissor in target coordinates, the window system buffers are
 * stored top to bottom
 */
static void veriteUpdateClipping( struct gl_context *ctx )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   const struct gl_framebuffer *fb = ctx->DrawBuffer;
   int x1 = fb->_Xmin;
   int x2 = fb->_Xmax;
   int y1 = (int) fb->Height - fb->_Ymax;
   int y2 = (int) fb->Height - fb->_Ymin;

   vmesa->scissor.x1 = MAX2(x1, 0);
   vmesa->scissor.y1 = MAX2(y1, 0);
   vmesa->scissor.x2 = MAX2(x2, 0);
   vmesa->scissor.y2 = MAX2(y2, 0);

   vmesa->dirty |= VERITE_UPLOAD_SCISSOR;
}

static void veriteDDScissor( struct gl_context *ctx )
{
   veriteDDStateChanged( ctx, VERITE_NEW_CLIP );
}

/* =============================================================
 * Viewport
 */

void veriteCalcViewport( struct gl_context *ctx )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   float scale[3], translate[3];

   _mesa_get_viewport_xform(ctx, 0, scale, translate);

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      scale[1] = -scale[1];
      translate[1] = ctx->DrawBuffer->Height - translate[1];
   }

   /* The engine samples at integer coordinates, GL at pixel centres */
   translate[0] -= 0.5f;
   translate[1] -= 0.5f;

   /* Z stays in [0, 1] here, the packet vertex scales it to 0 ... 65535 */
   _math_matrix_viewport(&vmesa->ViewportMatrix, scale, translate, 1.0);
}

static void veriteViewport( struct gl_context *ctx )
{
   veriteCalcViewport( ctx );
}

static void veriteDepthRange( struct gl_context *ctx )
{
   veriteCalcViewport( ctx );
}

/* =============================================================
 * Render target
 */

/* Select the render target, falling back to software for buffers the
 * hardware can not render to.
 */
void veriteUpdateDrawBuffer( struct gl_context *ctx )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct verite_renderbuffer *rb = NULL;
   struct verite_renderbuffer *drb = NULL;
   GLboolean fallback = GL_FALSE;

   FLUSH_BATCH( vmesa );

   if (!_mesa_is_winsys_fbo(fb) || fb->_NumColorDrawBuffers != 1) {
      /* GL_NONE or GL_FRONT_AND_BACK or user framebuffer objects */
      fallback = GL_TRUE;
   } else {
      switch ( fb->_ColorDrawBufferIndexes[0] ) {
      case BUFFER_FRONT_LEFT:
      case BUFFER_BACK_LEFT:
	 rb = verite_renderbuffer(fb->_ColorDrawBuffers[0]);
	 break;
      default:
	 fallback = GL_TRUE;
	 break;
      }
   }

   /* Render target limits of the kernel, see drm_verite_pkt_context */
   if (rb && (rb->base.Base.ClassID != VERITE_RB_CLASS ||
	      !veriteSurfaceOk(rb) ||
	      rb->base.Base.Width == 0 || rb->base.Base.Height == 0))
      fallback = GL_TRUE;

   if (rb && !fallback && fb->Visual.depthBits) {
      drb = ((struct verite_framebuffer *) fb)->depth_rb;
      if (!drb || !drb->bo || !verite_pitch_ok(drb->pitch) ||
	  rb->base.Base.Width * 2 > drb->pitch ||
	  (uint64_t) drb->pitch * rb->base.Base.Height > drb->bo->size)
	 fallback = GL_TRUE;
   }

   if (fallback) {
      rb = NULL;
      drb = NULL;
   }

   if (rb != vmesa->draw_rb || drb != vmesa->depth_rb) {
      vmesa->dirty |= VERITE_UPLOAD_ALL;
      vmesa->new_state |= VERITE_NEW_ALPHA | VERITE_NEW_DEPTH;
   }

   vmesa->draw_rb = rb;
   vmesa->depth_rb = drb;

   veriteUpdateClipping( ctx );
   veriteCalcViewport( ctx );

   FALLBACK( vmesa, VERITE_FALLBACK_DRAW_BUFFER, fallback );
}

/* The front buffer is fetched from the window system on first use */
static void veriteDDDrawBuffer( struct gl_context *ctx )
{
   __DRIcontext *driContext = VERITE_CONTEXT(ctx)->driContext;

   if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer) &&
       driContext->driDrawablePriv)
      verite_update_renderbuffers( driContext, driContext->driDrawablePriv );

   veriteUpdateDrawBuffer( ctx );
}

static void veriteDDReadBuffer( struct gl_context *ctx, GLenum mode )
{
   __DRIcontext *driContext = VERITE_CONTEXT(ctx)->driContext;

   if (_mesa_is_front_buffer_reading(ctx->ReadBuffer) &&
       driContext->driReadablePriv)
      verite_update_renderbuffers( driContext, driContext->driReadablePriv );
}

/* =============================================================
 * State enable/disable
 */

static void veriteDDEnable( struct gl_context *ctx, GLenum cap, GLboolean state )
{
   if ( VERITE_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "%s( %s = %s )\n",
	       __func__, _mesa_enum_to_string( cap ),
	       state ? "GL_TRUE" : "GL_FALSE" );
   }

   switch ( cap ) {
   case GL_ALPHA_TEST:
   case GL_BLEND:
   case GL_COLOR_LOGIC_OP:
   case GL_DITHER:
      veriteDDStateChanged( ctx, VERITE_NEW_ALPHA );
      break;

   case GL_CULL_FACE:
      veriteDDStateChanged( ctx, VERITE_NEW_CULL );
      break;

   case GL_DEPTH_TEST:
      veriteDDStateChanged( ctx, VERITE_NEW_DEPTH );
      break;

   case GL_FOG:
      veriteDDStateChanged( ctx, VERITE_NEW_FOG );
      break;

   case GL_LIGHTING:
   case GL_COLOR_SUM_EXT:
      veriteDDStateChanged( ctx, VERITE_NEW_CONTEXT );
      break;

   case GL_SCISSOR_TEST:
      veriteDDStateChanged( ctx, VERITE_NEW_CLIP );
      break;

   case GL_TEXTURE_1D:
   case GL_TEXTURE_2D:
   case GL_TEXTURE_3D:
   case GL_TEXTURE_CUBE_MAP:
   case GL_TEXTURE_RECTANGLE_NV:
      veriteDDStateChanged( ctx, VERITE_NEW_TEXTURE );
      break;

   default:
      return;
   }
}

/* =============================================================
 * Render mode
 */

static void veriteDDRenderMode( struct gl_context *ctx, GLenum mode )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   FALLBACK( vmesa, VERITE_FALLBACK_RENDER_MODE, (mode != GL_RENDER) );
}

/* =============================================================
 * State emission
 */

/*
 * Emit the dirty state ahead of ndw dwords of primitives.  A context
 * packet resets the texture and the scissor in the kernel, so they are
 * emitted with it.  Returns GL_FALSE if nothing can be drawn.
 */
GLboolean veriteEmitHwState( veriteContextPtr vmesa, unsigned ndw )
{
   struct verite_renderbuffer *rb = vmesa->draw_rb;
   struct verite_renderbuffer *drb = vmesa->depth_rb;
   veriteTexObjPtr t = vmesa->CurrentTexObj;
   struct verite_cmdbuf *cb = &vmesa->cmdbuf;
   struct verite_bo *bos[3];
   const GLuint width = rb->base.Base.Width;
   const GLuint height = rb->base.Base.Height;
   unsigned nr_bos = 0, extra;

   bos[nr_bos++] = rb->bo;
   if (drb)
      bos[nr_bos++] = drb->bo;
   if (t && t->bo)
      bos[nr_bos++] = t->bo;

   extra = (1 + sizeof(struct drm_verite_pkt_context) / 4) +
	   (1 + sizeof(struct drm_verite_pkt_texture) / 4) +
	   (1 + sizeof(struct drm_verite_pkt_scissor) / 4);

   if (!veriteReserveBatch( vmesa, bos, nr_bos, extra + ndw )) {
      fprintf(stderr, "verite: render target and texture exceed video memory\n");
      return GL_FALSE;
   }

   /* The kernel starts every submission without state */
   if (cb->used == 0)
      vmesa->dirty |= VERITE_UPLOAD_ALL;
   if (vmesa->dirty & VERITE_UPLOAD_CONTEXT)
      vmesa->dirty |= VERITE_UPLOAD_TEXTURE | VERITE_UPLOAD_SCISSOR;

   {
      const GLuint x1 = MIN2(vmesa->scissor.x1, width);
      const GLuint y1 = MIN2(vmesa->scissor.y1, height);
      const GLuint x2 = MIN2(vmesa->scissor.x2, width);
      const GLuint y2 = MIN2(vmesa->scissor.y2, height);

      /* An empty scissor draws nothing, the vertices are dropped */
      if (x1 >= x2 || y1 >= y2)
	 return GL_FALSE;
   }

   if (vmesa->dirty & VERITE_UPLOAD_CONTEXT) {
      struct drm_verite_pkt_context *c;

      c = (struct drm_verite_pkt_context *)
	 verite_cmdbuf_packet( cb, VERITE_PKT_CONTEXT, sizeof(*c) / 4 );
      if (!c)
	 return GL_FALSE;

      memset( c, 0, sizeof(*c) );
      c->color_bo = verite_cmdbuf_add_bo( cb, rb->bo, VERITE_SUBMIT_BO_READ |
					  VERITE_SUBMIT_BO_WRITE );
      c->color_offset = rb->offset;
      c->color_pitch = rb->pitch;
      c->color_format = veriteRenderFormat( rb->cpp );
      if (drb) {
	 c->depth_bo = verite_cmdbuf_add_bo( cb, drb->bo, VERITE_SUBMIT_BO_READ |
					     VERITE_SUBMIT_BO_WRITE );
	 c->depth_offset = drb->offset;
	 c->depth_pitch = drb->pitch;
      } else {
	 c->depth_bo = VERITE_NO_BO;
      }
      c->width = width;
      c->height = height;
      c->dst_mode = vmesa->setup.dst_mode;
      c->pmask = vmesa->setup.pmask;
      c->fog_color = vmesa->setup.fog_color;
      c->alpha_thres = vmesa->setup.alpha_thres;
      c->fg_color = vmesa->setup.fg_color;
   }

   if (vmesa->dirty & VERITE_UPLOAD_TEXTURE) {
      struct drm_verite_pkt_texture *p;

      p = (struct drm_verite_pkt_texture *)
	 verite_cmdbuf_packet( cb, VERITE_PKT_TEXTURE, sizeof(*p) / 4 );
      if (!p)
	 return GL_FALSE;

      memset( p, 0, sizeof(*p) );
      if (t && t->bo) {
	 const struct gl_texture_image *image = t->base.Image[0][t->level];

	 p->bo = verite_cmdbuf_add_bo( cb, t->bo, VERITE_SUBMIT_BO_READ );
	 p->offset = t->levelOffset[t->level];
	 p->pitch = t->levelPitch[t->level];
	 p->format = t->hwFormat;
	 p->log2_width = image->WidthLog2;
	 p->log2_height = image->HeightLog2;
	 p->src_mode = vmesa->src_mode;
      } else {
	 p->bo = VERITE_NO_BO;
      }
   }

   if (vmesa->dirty & VERITE_UPLOAD_SCISSOR) {
      struct drm_verite_pkt_scissor *sc;

      sc = (struct drm_verite_pkt_scissor *)
	 verite_cmdbuf_packet( cb, VERITE_PKT_SCISSOR, sizeof(*sc) / 4 );
      if (!sc)
	 return GL_FALSE;
      sc->x1 = MIN2(vmesa->scissor.x1, width);
      sc->y1 = MIN2(vmesa->scissor.y1, height);
      sc->x2 = MIN2(vmesa->scissor.x2, width);
      sc->y2 = MIN2(vmesa->scissor.y2, height);
   }

   vmesa->dirty = 0;

   if (vmesa->glCtx.DrawBuffer->_ColorDrawBufferIndexes[0] == BUFFER_FRONT_LEFT)
      vmesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

/* Update the hardware state */
void veriteDDUpdateHWState( struct gl_context *ctx )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   int new_state = vmesa->new_state;

   if ( !new_state )
      return;

   FLUSH_BATCH( vmesa );
   vmesa->new_state = 0;

   if ( new_state & VERITE_NEW_TEXTURE )
      veriteUpdateTextureState( ctx );

   if ( new_state & (VERITE_NEW_ALPHA | VERITE_NEW_DEPTH | VERITE_NEW_FOG) )
      veriteUpdatePixelState( ctx );

   if ( new_state & VERITE_NEW_FOG )
      veriteUpdateFogColor( ctx );

   if ( new_state & VERITE_NEW_CULL )
      veriteUpdateCull( ctx );

   if ( new_state & (VERITE_NEW_CONTEXT | VERITE_NEW_TEXTURE) )
      veriteUpdateColorSum( ctx );

   if ( new_state & VERITE_NEW_CLIP )
      veriteUpdateClipping( ctx );

   if ( new_state & VERITE_NEW_WINDOW )
      veriteCalcViewport( ctx );
}

/* Driver state derived from the core state, the per state hooks above
 * cover the same state but are not the only way it changes
 */
static void veriteDDInvalidateState( struct gl_context *ctx )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);
   GLuint new_state = ctx->NewState;

   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);

   _swrast_InvalidateState( ctx, new_state );
   _swsetup_InvalidateState( ctx, new_state );
   _tnl_InvalidateState( ctx, new_state );
   vmesa->NewGLState |= new_state;

   if (new_state & _NEW_COLOR)
      vmesa->new_state |= VERITE_NEW_ALPHA;
   if (new_state & _NEW_DEPTH)
      vmesa->new_state |= VERITE_NEW_DEPTH;
   if (new_state & _NEW_FOG)
      vmesa->new_state |= VERITE_NEW_FOG;
   if (new_state & _NEW_POLYGON)
      vmesa->new_state |= VERITE_NEW_CULL;
   if (new_state & (_NEW_LIGHT | _NEW_PROGRAM | _NEW_FOG))
      vmesa->new_state |= VERITE_NEW_CONTEXT;
   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      vmesa->new_state |= VERITE_NEW_CLIP | VERITE_NEW_WINDOW;
   if (new_state & (_NEW_TEXTURE_OBJECT | _NEW_TEXTURE_STATE))
      vmesa->new_state |= VERITE_NEW_TEXTURE;
}

/* Validate the derived state ahead of rendering */
void veriteDDValidateState( struct gl_context *ctx )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);

   if (vmesa->NewGLState & _NEW_BUFFERS)
      veriteUpdateDrawBuffer( ctx );

   if (vmesa->new_state)
      veriteDDUpdateHWState( ctx );
}


/* Initialize the context's hardware state */
void veriteDDInitState( veriteContextPtr vmesa )
{
   vmesa->Fallback = 0;

   vmesa->setup.dst_mode = VERITE_ALU_COPY << VERITE_DST_ALU_SHIFT;
   vmesa->setup.pmask = 0xffffffff;
   vmesa->setup.fog_color = 0;
   vmesa->setup.alpha_thres = 0;
   vmesa->setup.fg_color = 0xffffffff;
   vmesa->src_mode = 0;
   vmesa->prim_hdr = ~0u;

   vmesa->new_state = VERITE_NEW_ALL;
   vmesa->dirty = VERITE_UPLOAD_ALL;
}

/* Initialize the driver's state functions.
  */
void veriteDDInitStateFuncs( struct gl_context *ctx )
{
   ctx->Driver.UpdateState		= veriteDDInvalidateState;

   ctx->Driver.DrawBuffer		= veriteDDDrawBuffer;
   ctx->Driver.ReadBuffer		= veriteDDReadBuffer;

   ctx->Driver.ColorMask		= veriteDDColorMask;
   ctx->Driver.AlphaFunc		= veriteDDAlphaFunc;
   ctx->Driver.BlendEquationSeparate	= veriteDDBlendEquationSeparate;
   ctx->Driver.BlendFuncSeparate	= veriteDDBlendFuncSeparate;
   ctx->Driver.CullFace			= veriteDDCullFace;
   ctx->Driver.FrontFace		= veriteDDFrontFace;
   ctx->Driver.DepthFunc		= veriteDDDepthFunc;
   ctx->Driver.DepthMask		= veriteDDDepthMask;
   ctx->Driver.Enable			= veriteDDEnable;
   ctx->Driver.Fogfv			= veriteDDFogfv;
   ctx->Driver.LightModelfv		= veriteDDLightModelfv;
   ctx->Driver.LogicOpcode		= veriteDDLogicOpCode;
   ctx->Driver.RenderMode		= veriteDDRenderMode;
   ctx->Driver.Scissor			= veriteDDScissor;

   ctx->Driver.DepthRange		= veriteDepthRange;
   ctx->Driver.Viewport			= veriteViewport;
}
