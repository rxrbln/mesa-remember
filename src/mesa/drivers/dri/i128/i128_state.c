/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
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

#include "i128_context.h"
#include "i128_state.h"
#include "i128_ioctl.h"
#include "i128_tris.h"
#include "i128_vb.h"
#include "i128_tex.h"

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


/* GL comparison function as the engine's compare operation */
static GLuint i128CompareOp( GLenum func )
{
   switch ( func ) {
   case GL_NEVER:	return I128_CMP_NEVER;
   case GL_LESS:	return I128_CMP_LESS;
   case GL_LEQUAL:	return I128_CMP_LEQUAL;
   case GL_EQUAL:	return I128_CMP_EQUAL;
   case GL_GEQUAL:	return I128_CMP_GEQUAL;
   case GL_GREATER:	return I128_CMP_GREATER;
   case GL_NOTEQUAL:	return I128_CMP_NOTEQUAL;
   default:		return I128_CMP_ALWAYS;
   }
}

/* Blend factors 0 to 7, ~0 for the ones without hardware */
static GLuint i128BlendFactor( GLenum factor, GLboolean src )
{
   switch ( factor ) {
   case GL_ZERO:			return I128_BLEND_ZERO;
   case GL_ONE:				return I128_BLEND_ONE;
   case GL_SRC_ALPHA:			return I128_BLEND_SRC_ALPHA;
   case GL_ONE_MINUS_SRC_ALPHA:		return I128_BLEND_OM_SRC_ALPHA;
   case GL_DST_ALPHA:			return I128_BLEND_DST_ALPHA;
   case GL_ONE_MINUS_DST_ALPHA:		return I128_BLEND_OM_DST_ALPHA;
   case GL_DST_COLOR:
      return src ? I128_BLEND_OTHER_COLOR : ~0u;
   case GL_ONE_MINUS_DST_COLOR:
      return src ? I128_BLEND_OM_OTHER_COLOR : ~0u;
   case GL_SRC_COLOR:
      return src ? ~0u : I128_BLEND_OTHER_COLOR;
   case GL_ONE_MINUS_SRC_COLOR:
      return src ? ~0u : I128_BLEND_OM_OTHER_COLOR;
   default:
      return ~0u;
   }
}

static void i128SetReg( i128ContextPtr mmesa, GLuint *reg, GLuint val )
{
   if ( *reg != val ) {
      *reg = val;
      mmesa->dirty |= I128_UPLOAD_CONTEXT;
   }
}

/* =============================================================
 * Alpha test, blending, logic op and colour masks
 */

static void i128UpdateAlphaMode( struct gl_context *ctx )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);
   const GLuint mask = GET_COLORMASK(ctx->Color.ColorMask, 0);
   GLuint a = mmesa->setup.acntrl & (I128_AC_ASL | I128_AC_AMD | I128_AC_DAB);
   GLuint alpha = 0;
   GLuint rop = COLOR_LOGICOP_COPY;
   GLboolean fallback = GL_FALSE;

   if ( ctx->Color.AlphaEnabled ) {
      GLubyte ref;

      CLAMPED_FLOAT_TO_UBYTE( ref, ctx->Color.AlphaRef );
      a |= I128_AC_AEN | (i128CompareOp( ctx->Color.AlphaFunc ) <<
			  I128_AC_AOP_SHIFT);
      alpha |= ref << I128_ALPHA_REF_SHIFT;
   }

   /* Without destination alpha it reads as 1.0 */
   if ( mmesa->cpp == 2 ) {
      a |= I128_AC_DRE;
      alpha |= 0xff << I128_ALPHA_DST_SHIFT;
   }

   if ( ctx->Color.ColorLogicOpEnabled ) {
      /* The logic op numbering is the engine's raster operation */
      rop = ctx->Color._LogicOp;
   } else if ( ctx->Color.BlendEnabled ) {
      GLuint src = i128BlendFactor( ctx->Color.Blend[0].SrcRGB, GL_TRUE );
      GLuint dst = i128BlendFactor( ctx->Color.Blend[0].DstRGB, GL_FALSE );

      /* One factor pair for RGB and alpha */
      if ( src == ~0u || dst == ~0u ||
	   ctx->Color.Blend[0].SrcA != ctx->Color.Blend[0].SrcRGB ||
	   ctx->Color.Blend[0].DstA != ctx->Color.Blend[0].DstRGB )
	 fallback = GL_TRUE;
      else
	 a |= I128_AC_BE | (src << I128_AC_SRC_SHIFT) |
	      (dst << I128_AC_DST_SHIFT);
   }

   /* The plane mask has no effect: no channel written keeps the
    * destination with the NOOP raster operation, partial masks are done
    * in software
    */
   if ( mask == 0 ) {
      a &= ~(I128_AC_BE | (0xf << I128_AC_SRC_SHIFT) |
	     (0xf << I128_AC_DST_SHIFT));
      rop = COLOR_LOGICOP_NOOP;
      fallback = GL_FALSE;
   }
   FALLBACK( mmesa, I128_FALLBACK_COLORMASK,
	     mask != 0 && mask != (mmesa->cpp == 2 ? 0x7 : 0xf) &&
	     mask != 0xf );
   FALLBACK( mmesa, I128_FALLBACK_BLEND_FUNC, fallback );

   i128SetReg( mmesa, &mmesa->setup.acntrl, a );
   i128SetReg( mmesa, &mmesa->setup.alpha, alpha );
   i128SetReg( mmesa, &mmesa->setup.rop, rop );
}

static void i128DDAlphaFunc( struct gl_context *ctx, GLenum func, GLfloat ref )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );
   mmesa->new_state |= I128_NEW_ALPHA;
}

static void i128DDBlendEquationSeparate( struct gl_context *ctx,
					 GLenum modeRGB, GLenum modeA )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );

   /* Can only do blend addition, not min, max, subtract, etc. */
   FALLBACK( mmesa, I128_FALLBACK_BLEND_EQ,
	     modeRGB != GL_FUNC_ADD || modeA != GL_FUNC_ADD );

   mmesa->new_state |= I128_NEW_ALPHA;
}

static void i128DDBlendFuncSeparate( struct gl_context *ctx,
				     GLenum sfactorRGB, GLenum dfactorRGB,
				     GLenum sfactorA, GLenum dfactorA )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );
   mmesa->new_state |= I128_NEW_ALPHA;
}

static void i128DDColorMask( struct gl_context *ctx,
			     GLboolean r, GLboolean g,
			     GLboolean b, GLboolean a )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );
   mmesa->new_state |= I128_NEW_ALPHA;
}

static void i128DDLogicOpCode( struct gl_context *ctx,
			       enum gl_logicop_mode opcode )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );
   mmesa->new_state |= I128_NEW_ALPHA;
}

/* =============================================================
 * 3D_CTRL: depth, fog, specular, culling, dither
 */

static void i128UpdateCtrl3D( struct gl_context *ctx )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);
   GLuint c = mmesa->setup.ctrl_3d & I128_TC_RSL;
   GLenum mode = ctx->Polygon.CullFlag ? ctx->Polygon.CullFaceMode : GL_NONE;

   /* Vertex colours always, flat shading copies the provoking colour */
   c |= I128_TC_SH | I128_TC_ZS;

   /* The hither and yon comparators are live with the depth test */
   if ( ctx->Depth.Test ) {
      c |= I128_TC_ZE | (i128CompareOp( ctx->Depth.Func ) << I128_TC_ZOP_SHIFT) |
	   (I128_CMP_ALWAYS << I128_TC_YOP_SHIFT) |
	   (I128_CMP_ALWAYS << I128_TC_HOP_SHIFT);
      if ( !ctx->Depth.Mask )
	 c |= I128_TC_ZRO;
   }

   if ( ctx->Fog.Enabled )
      c |= I128_TC_FEN;

   if ( _mesa_need_secondary_color( ctx ) )
      c |= I128_TC_SPE;

   if ( ctx->Color.DitherFlag && mmesa->cpp == 2 )
      c |= I128_TC_DOP;

   /* BCE alone culls clockwise triangles in window coordinates (y down),
    * with CW the counter-clockwise ones; window y runs opposite to GL
    */
   mmesa->cull_all = mode == GL_FRONT_AND_BACK;
   if ( mode == GL_FRONT || mode == GL_BACK ) {
      GLboolean draw_cw = (ctx->Polygon.FrontFace == GL_CCW) ^ (mode == GL_FRONT);

      c |= I128_TC_BCE;
      if ( draw_cw )
	 c |= I128_TC_CW;
   }

   i128SetReg( mmesa, &mmesa->setup.ctrl_3d, c );
}

static void i128UpdateFogColor( struct gl_context *ctx )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);
   GLubyte c[3];

   CLAMPED_FLOAT_TO_UBYTE( c[0], ctx->Fog.Color[0] );
   CLAMPED_FLOAT_TO_UBYTE( c[1], ctx->Fog.Color[1] );
   CLAMPED_FLOAT_TO_UBYTE( c[2], ctx->Fog.Color[2] );
   i128SetReg( mmesa, &mmesa->setup.fog_color,
	       (c[0] << 16) | (c[1] << 8) | c[2] );
}

static void i128DDDepthFunc( struct gl_context *ctx, GLenum func )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );
   mmesa->new_state |= I128_NEW_DEPTH;
}

static void i128DDDepthMask( struct gl_context *ctx, GLboolean flag )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );
   mmesa->new_state |= I128_NEW_DEPTH;
}

static void i128DDFogfv( struct gl_context *ctx, GLenum pname, const GLfloat *param )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );
   mmesa->new_state |= I128_NEW_FOG;
}

static void i128DDCullFace( struct gl_context *ctx, GLenum mode )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );
   mmesa->new_state |= I128_NEW_CULL;
}

static void i128DDFrontFace( struct gl_context *ctx, GLenum mode )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );
   mmesa->new_state |= I128_NEW_CULL;
}

static void i128DDLightModelfv( struct gl_context *ctx, GLenum pname,
				const GLfloat *param )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);

   if ( pname == GL_LIGHT_MODEL_COLOR_CONTROL ) {
      FLUSH_BATCH( mmesa );
      mmesa->new_state |= I128_NEW_CONTEXT;
   }
}

/* =============================================================
 * Clipping
 */

/* The scissor in drawable coordinates, the window system buffers are
 * stored top to bottom
 */
static void i128UpdateClipping( struct gl_context *ctx )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);
   const struct gl_framebuffer *fb = ctx->DrawBuffer;
   int x1 = fb->_Xmin;
   int x2 = fb->_Xmax;
   int y1 = fb->Height - fb->_Ymax;
   int y2 = fb->Height - fb->_Ymin;

   mmesa->clip.x1 = MAX2(x1, 0);
   mmesa->clip.y1 = MAX2(y1, 0);
   mmesa->clip.x2 = MAX2(x2, 0);
   mmesa->clip.y2 = MAX2(y2, 0);

   mmesa->dirty |= I128_UPLOAD_CLIPRECTS;
}

static void i128DDScissor( struct gl_context *ctx )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);

   FLUSH_BATCH( mmesa );
   mmesa->new_state |= I128_NEW_CLIP;
}

/* =============================================================
 * Viewport
 */

void i128CalcViewport( struct gl_context *ctx )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);
   float scale[3], translate[3];

   _mesa_get_viewport_xform(ctx, 0, scale, translate);

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      scale[1] = -scale[1];
      translate[1] = ctx->DrawBuffer->Height - translate[1];
   }

   /* The rasterizer samples at the pixel corner, GL at the pixel center */
   translate[0] -= 0.5f;
   translate[1] -= 0.5f;

   /* 3D_CTRL ZS scales Z by 2^n, z = 1.0 would wrap: scale to
    * (2^n - 1) / 2^n like clears and readbacks
    */
   _math_matrix_viewport(&mmesa->ViewportMatrix, scale, translate,
			 ctx->DrawBuffer->_DepthMaxF /
			 (ctx->DrawBuffer->_DepthMaxF + 1.0f));
}

static void i128Viewport( struct gl_context *ctx )
{
   i128CalcViewport( ctx );
}

static void i128DepthRange( struct gl_context *ctx )
{
   i128CalcViewport( ctx );
}

/* =============================================================
 * Render target
 */

/* Select the render target, falling back to software for buffers the
 * hardware can not render to.
 */
void i128UpdateDrawBuffer( struct gl_context *ctx )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct i128_renderbuffer *rb = NULL;
   struct i128_renderbuffer *drb = NULL;
   GLboolean fallback = GL_FALSE;

   FLUSH_BATCH( mmesa );

   if (!_mesa_is_winsys_fbo(fb) || fb->_NumColorDrawBuffers != 1) {
      /* GL_NONE or GL_FRONT_AND_BACK or user framebuffer objects */
      fallback = GL_TRUE;
   } else {
      switch ( fb->_ColorDrawBufferIndexes[0] ) {
      case BUFFER_FRONT_LEFT:
      case BUFFER_BACK_LEFT:
	 rb = i128_renderbuffer(fb->_ColorDrawBuffers[0]);
	 break;
      default:
	 fallback = GL_TRUE;
	 break;
      }
   }

   /* Render target limits of the kernel, see drm_i128_pkt_context */
   if (rb && (!rb->bo || (rb->cpp != 2 && rb->cpp != 4) ||
	      rb->pitch % 16 || rb->pitch > 4096 * rb->cpp ||
	      rb->base.Base.Width > rb->pitch / rb->cpp ||
	      rb->base.Base.Width > 2048 || rb->base.Base.Height > 2048))
      fallback = GL_TRUE;

   if (rb && !fallback && fb->Visual.depthBits) {
      drb = ((struct i128_framebuffer *) fb)->depth_rb;
      if (!drb || !drb->bo || drb->cpp != rb->cpp ||
	  rb->base.Base.Width > drb->pitch / drb->cpp)
	 fallback = GL_TRUE;
   }

   if (fallback) {
      rb = NULL;
      drb = NULL;
   }

   if (rb != mmesa->draw_rb || drb != mmesa->depth_rb)
      mmesa->dirty |= I128_UPLOAD_ALL;

   mmesa->draw_rb = rb;
   mmesa->depth_rb = drb;

   i128UpdateClipping( ctx );
   i128CalcViewport( ctx );

   FALLBACK( mmesa, I128_FALLBACK_DRAW_BUFFER, fallback );
}

/* The front buffer is fetched from the window system on first use */
static void i128DDDrawBuffer( struct gl_context *ctx )
{
   __DRIcontext *driContext = I128_CONTEXT(ctx)->driContext;

   if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer) &&
       driContext->driDrawablePriv)
      i128_update_renderbuffers( driContext, driContext->driDrawablePriv );

   i128UpdateDrawBuffer( ctx );
}

static void i128DDReadBuffer( struct gl_context *ctx, GLenum mode )
{
   __DRIcontext *driContext = I128_CONTEXT(ctx)->driContext;

   if (_mesa_is_front_buffer_reading(ctx->ReadBuffer) &&
       driContext->driReadablePriv)
      i128_update_renderbuffers( driContext, driContext->driReadablePriv );
}

/* =============================================================
 * State enable/disable
 */

static void i128DDEnable( struct gl_context *ctx, GLenum cap, GLboolean state )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);

   if ( I128_DEBUG & DEBUG_VERBOSE_API ) {
      fprintf( stderr, "%s( %s = %s )\n",
	       __func__, _mesa_enum_to_string( cap ),
	       state ? "GL_TRUE" : "GL_FALSE" );
   }

   switch ( cap ) {
   case GL_ALPHA_TEST:
   case GL_BLEND:
   case GL_INDEX_LOGIC_OP:
   case GL_COLOR_LOGIC_OP:
      FLUSH_BATCH( mmesa );
      mmesa->new_state |= I128_NEW_ALPHA;
      break;

   case GL_CULL_FACE:
      FLUSH_BATCH( mmesa );
      mmesa->new_state |= I128_NEW_CULL;
      break;

   case GL_DEPTH_TEST:
   case GL_DITHER:
      FLUSH_BATCH( mmesa );
      mmesa->new_state |= I128_NEW_DEPTH;
      break;

   case GL_FOG:
      FLUSH_BATCH( mmesa );
      mmesa->new_state |= I128_NEW_FOG;
      break;

   case GL_LIGHTING:
   case GL_COLOR_SUM_EXT:
      FLUSH_BATCH( mmesa );
      mmesa->new_state |= I128_NEW_CONTEXT;
      break;

   case GL_SCISSOR_TEST:
      FLUSH_BATCH( mmesa );
      mmesa->new_state |= I128_NEW_CLIP;
      break;

   case GL_STENCIL_TEST:
      FLUSH_BATCH( mmesa );
      FALLBACK( mmesa, I128_FALLBACK_STENCIL, state );
      break;

   case GL_TEXTURE_1D:
   case GL_TEXTURE_2D:
   case GL_TEXTURE_3D:
      FLUSH_BATCH( mmesa );
      mmesa->new_state |= I128_NEW_TEXTURE;
      break;

   default:
      return;
   }
}

/* =============================================================
 * Render mode
 */

static void i128DDRenderMode( struct gl_context *ctx, GLenum mode )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);
   FALLBACK( mmesa, I128_FALLBACK_RENDER_MODE, (mode != GL_RENDER) );
}

/* =============================================================
 * State emission
 */

/*
 * Emit the dirty state ahead of ndw dwords of triangle data.  A context
 * packet resets the texture and clip state in the kernel, so they are
 * emitted with it.
 */
GLboolean i128EmitHwState( i128ContextPtr mmesa, unsigned ndw )
{
   struct i128_renderbuffer *rb = mmesa->draw_rb;
   struct i128_renderbuffer *drb = mmesa->depth_rb;
   i128TexObjPtr t = mmesa->CurrentTexObj;
   struct i128_bo *bos[3];
   unsigned nr_bos = 0, extra, i;

   bos[nr_bos++] = rb->bo;
   if (drb)
      bos[nr_bos++] = drb->bo;
   if (t && t->bo)
      bos[nr_bos++] = t->bo;

   extra = (1 + sizeof(struct drm_i128_pkt_context) / 4) +
	   (1 + sizeof(struct drm_i128_pkt_texture) / 4) +
	   (1 + sizeof(struct drm_i128_pkt_clip) / 4);

   if (!i128ReserveBatch( mmesa, bos, nr_bos, extra + ndw )) {
      fprintf(stderr, "i128: render target and textures exceed video memory\n");
      return GL_FALSE;
   }

   if (mmesa->dirty & I128_UPLOAD_CONTEXT)
      mmesa->dirty |= I128_UPLOAD_TEXTURE | I128_UPLOAD_CLIPRECTS;

   if (mmesa->dirty & I128_UPLOAD_CONTEXT) {
      struct drm_i128_pkt_context *c;

      c = (struct drm_i128_pkt_context *)
	 i128_cmdbuf_packet( &mmesa->cmdbuf, I128_PKT_CONTEXT, sizeof(*c) / 4 );
      if (!c)
	 return GL_FALSE;

      memset( c, 0, sizeof(*c) );
      c->color_bo = i128_cmdbuf_add_bo( &mmesa->cmdbuf, rb->bo,
					I128_SUBMIT_BO_READ |
					I128_SUBMIT_BO_WRITE, false );
      c->color_offset = rb->offset;
      c->color_pitch = rb->pitch;
      c->color_format = i128RenderFormat( rb->cpp );
      if (drb) {
	 c->depth_bo = i128_cmdbuf_add_bo( &mmesa->cmdbuf, drb->bo,
					   I128_SUBMIT_BO_READ |
					   I128_SUBMIT_BO_WRITE, false );
	 c->depth_offset = drb->offset;
	 c->depth_pitch = drb->pitch;
      } else {
	 c->depth_bo = I128_NO_BO;
      }
      c->width = rb->base.Base.Width;
      c->height = rb->base.Base.Height;
      c->ctrl_3d = mmesa->setup.ctrl_3d;
      c->acntrl = mmesa->setup.acntrl;
      c->alpha = mmesa->setup.alpha;
      c->fog_color = mmesa->setup.fog_color;
      c->rop = mmesa->setup.rop;
   }

   if (mmesa->dirty & I128_UPLOAD_TEXTURE) {
      struct drm_i128_pkt_texture *p;

      p = (struct drm_i128_pkt_texture *)
	 i128_cmdbuf_packet( &mmesa->cmdbuf, I128_PKT_TEXTURE, sizeof(*p) / 4 );
      if (!p)
	 return GL_FALSE;

      memset( p, 0, sizeof(*p) );
      if (t && t->bo) {
	 p->bo = i128_cmdbuf_add_bo( &mmesa->cmdbuf, t->bo,
				     I128_SUBMIT_BO_READ, true );
	 p->format = t->textureFormat;
	 p->log2_width = t->widthLog2;
	 p->log2_height = t->heightLog2;
	 p->pitch = t->pitch;
	 p->levels = t->levels;
	 p->tex_cntl = mmesa->tex_cntl;
	 /* The kernel's second trilinear pass adds with blending and takes
	  * FEN as the composite mode, else the nearest level is used
	  */
	 if (t->MipLinear && t->levels > 1 &&
	     !(mmesa->setup.acntrl & (I128_AC_BE | I128_AC_AEN)) &&
	     !(mmesa->setup.ctrl_3d & I128_TC_FEN))
	    p->tex_cntl |= I128_TX_MLM;
	 p->border = t->border;
	 for (i = 0; i < t->levels; i++)
	    p->level_offset[i] = t->levelOffset[i];
      } else {
	 p->bo = I128_NO_BO;
      }
   }

   if (mmesa->dirty & I128_UPLOAD_CLIPRECTS) {
      const GLuint x1 = MIN2(mmesa->clip.x1, rb->base.Base.Width);
      const GLuint y1 = MIN2(mmesa->clip.y1, rb->base.Base.Height);
      const GLuint x2 = MIN2(mmesa->clip.x2, rb->base.Base.Width);
      const GLuint y2 = MIN2(mmesa->clip.y2, rb->base.Base.Height);
      struct drm_i128_pkt_clip *clip;

      /* An empty scissor draws nothing, the vertices are dropped */
      if (x1 >= x2 || y1 >= y2) {
	 mmesa->dirty = I128_UPLOAD_CLIPRECTS;
	 return GL_FALSE;
      }

      clip = (struct drm_i128_pkt_clip *)
	 i128_cmdbuf_packet( &mmesa->cmdbuf, I128_PKT_CLIP, sizeof(*clip) / 4 );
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

/* Update the hardware state */
void i128DDUpdateHWState( struct gl_context *ctx )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);
   int new_state = mmesa->new_state;

   if ( !new_state )
      return;

   FLUSH_BATCH( mmesa );
   mmesa->new_state = 0;

   /* The texture environment sets RSL and the ASL/AMD/DAB alpha bits */
   if ( new_state & I128_NEW_TEXTURE )
      i128UpdateTextureState( ctx );

   if ( new_state & (I128_NEW_ALPHA | I128_NEW_TEXTURE) )
      i128UpdateAlphaMode( ctx );

   if ( new_state & (I128_NEW_DEPTH | I128_NEW_FOG | I128_NEW_CULL |
		     I128_NEW_CONTEXT | I128_NEW_TEXTURE) )
      i128UpdateCtrl3D( ctx );

   if ( new_state & I128_NEW_FOG )
      i128UpdateFogColor( ctx );

   if ( new_state & I128_NEW_CLIP )
      i128UpdateClipping( ctx );

   if ( new_state & I128_NEW_WINDOW )
      i128CalcViewport( ctx );
}

/* Driver state derived from the core state, the per state hooks above
 * cover the same state but are not the only way it changes
 */
static void i128DDInvalidateState( struct gl_context *ctx )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);
   GLuint new_state = ctx->NewState;

   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);

   _swrast_InvalidateState( ctx, new_state );
   _swsetup_InvalidateState( ctx, new_state );
   _tnl_InvalidateState( ctx, new_state );
   mmesa->NewGLState |= new_state;

   if (new_state & _NEW_COLOR)
      mmesa->new_state |= I128_NEW_ALPHA | I128_NEW_DEPTH;
   if (new_state & _NEW_DEPTH)
      mmesa->new_state |= I128_NEW_DEPTH;
   if (new_state & _NEW_FOG)
      mmesa->new_state |= I128_NEW_FOG;
   if (new_state & _NEW_POLYGON)
      mmesa->new_state |= I128_NEW_CULL;
   if (new_state & (_NEW_LIGHT | _NEW_PROGRAM))
      mmesa->new_state |= I128_NEW_CONTEXT;
   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      mmesa->new_state |= I128_NEW_CLIP | I128_NEW_WINDOW;
   if (new_state & (_NEW_TEXTURE_OBJECT | _NEW_TEXTURE_STATE))
      mmesa->new_state |= I128_NEW_TEXTURE;
}

/* Validate the derived state ahead of rendering */
void i128DDValidateState( struct gl_context *ctx )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);

   if (mmesa->NewGLState & _NEW_BUFFERS)
      i128UpdateDrawBuffer( ctx );

   if (mmesa->new_state)
      i128DDUpdateHWState( ctx );
}


/* Initialize the context's hardware state */
void i128DDInitState( i128ContextPtr mmesa )
{
   mmesa->Fallback = 0;

   mmesa->setup.ctrl_3d = I128_TC_SH | I128_TC_ZS;
   mmesa->setup.acntrl = 0;
   mmesa->setup.alpha = 0;
   mmesa->setup.fog_color = 0;
   mmesa->setup.rop = COLOR_LOGICOP_COPY;
   mmesa->tex_cntl = 0;
   mmesa->tri_hdr = ~0u;

   mmesa->new_state = I128_NEW_ALL;
   mmesa->dirty = I128_UPLOAD_ALL;
}

/* Initialize the driver's state functions.
  */
void i128DDInitStateFuncs( struct gl_context *ctx )
{
   ctx->Driver.UpdateState		= i128DDInvalidateState;

   ctx->Driver.DrawBuffer		= i128DDDrawBuffer;
   ctx->Driver.ReadBuffer		= i128DDReadBuffer;

   ctx->Driver.ColorMask		= i128DDColorMask;
   ctx->Driver.AlphaFunc		= i128DDAlphaFunc;
   ctx->Driver.BlendEquationSeparate	= i128DDBlendEquationSeparate;
   ctx->Driver.BlendFuncSeparate	= i128DDBlendFuncSeparate;
   ctx->Driver.CullFace			= i128DDCullFace;
   ctx->Driver.FrontFace		= i128DDFrontFace;
   ctx->Driver.DepthFunc		= i128DDDepthFunc;
   ctx->Driver.DepthMask		= i128DDDepthMask;
   ctx->Driver.Enable			= i128DDEnable;
   ctx->Driver.Fogfv			= i128DDFogfv;
   ctx->Driver.LightModelfv		= i128DDLightModelfv;
   ctx->Driver.LogicOpcode		= i128DDLogicOpCode;
   ctx->Driver.RenderMode		= i128DDRenderMode;
   ctx->Driver.Scissor			= i128DDScissor;

   ctx->Driver.DepthRange		= i128DepthRange;
   ctx->Driver.Viewport			= i128Viewport;
}
