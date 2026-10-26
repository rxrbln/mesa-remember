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
 * \file pm2_state.c
 * GL state to Permedia 2 registers.
 *
 * The register values are derived from the GL state as a whole whenever it
 * changed and emitted per group before the next primitive; every
 * submission starts from the reset state of the kernel, all groups are
 * emitted again then.
 */

#include <math.h>
#include <string.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/macros.h"
#include "main/state.h"
#include "main/stencil.h"
#include "main/enums.h"
#include "main/viewport.h"
#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "vbo/vbo.h"

#include "drm-uapi/glint_drm.h"
#include "pm2_context.h"
#include "pm2_regs.h"

#define PM2_MAX_COORD	2047	/* scissor and screen size range */


static GLuint
pm2_pack_abgr(const GLfloat *c)
{
   GLubyte b[4];

   CLAMPED_FLOAT_TO_UBYTE(b[0], c[0]);
   CLAMPED_FLOAT_TO_UBYTE(b[1], c[1]);
   CLAMPED_FLOAT_TO_UBYTE(b[2], c[2]);
   CLAMPED_FLOAT_TO_UBYTE(b[3], c[3]);
   return ((GLuint) b[3] << 24) | ((GLuint) b[2] << 16) |
          ((GLuint) b[1] << 8) | b[0];
}


/* ================================================================
 * Draw buffer and viewport
 */

void
pm2UpdateViewport(struct gl_context *ctx)
{
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);
   GLfloat *m = pm2->hw_viewport;
   float scale[3], translate[3];

   _mesa_get_viewport_xform(ctx, 0, scale, translate);

   /* window system buffers are stored top to bottom, z is 0 .. 1 */
   m[MAT_SX] = scale[0];
   m[MAT_TX] = translate[0] + PM2_X_OFFSET;
   m[MAT_SY] = -scale[1];
   m[MAT_TY] = pm2->height - translate[1] + PM2_Y_OFFSET;
   m[MAT_SZ] = scale[2];
   m[MAT_TZ] = translate[2];
}

void
pm2UpdateDrawBuffer(struct gl_context *ctx)
{
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct pm2_renderbuffer *rb = NULL, *drb = NULL;
   GLboolean ok = GL_FALSE;

   if (fb && _mesa_is_winsys_fbo(fb) && fb->_NumColorDrawBuffers == 1 &&
       fb->_ColorDrawBuffers[0]) {
      rb = pm2_renderbuffer(fb->_ColorDrawBuffers[0]);
      const GLuint max = pm2->pm3 ? PM3_MAX_COORD : PM2_MAX_COORD;

      ok = rb->bo && rb->hw_pitch && (rb->cpp == 2 || rb->cpp == 4) &&
           fb->Width <= max && fb->Height <= max;
   }

   /* the depth buffer shares the pitch, a software one rules hardware out */
   if (ok && fb->Visual.depthBits) {
      struct gl_renderbuffer *d = fb->Attachment[BUFFER_DEPTH].Renderbuffer;

      drb = d ? pm2_renderbuffer(d) : NULL;
      if (!drb || d->ClassID != rb->base.Base.ClassID || !drb->bo ||
          drb->hw_pitch != rb->hw_pitch)
         ok = GL_FALSE;
   }

   /* the Delta unit resolves 24 bit depth to 2 units (piglit gl-1.4-polygon-offset) */
   if (fb && drb && drb->z24s8)
      fb->_MRD = 2.0f / fb->_DepthMaxF;

   pm2->draw_rb = ok ? rb : NULL;
   pm2->depth_rb = ok ? drb : NULL;
   if (fb) {
      pm2->width = fb->Width;
      pm2->height = fb->Height;
   }
   pm2->dirty |= PM2_UPLOAD_ALL;
   FALLBACK(pm2, PM2_FALLBACK_DRAW_BUFFER, !ok);
   pm2UpdateViewport(ctx);
}


/* ================================================================
 * Frame buffer units: blend, logic op, dither, write masks
 */

/*
 * AlphaBlendMode operation of a blend function, -1 if not available.  The
 * PRM documents Blend, PreMult and Format only (p.172); a TVP4020 ignores
 * the other GLINT factor combinations and writes the source (measured with
 * tools/gl-blend-probe).
 */
static GLint
pm2_blend_op(GLenum src, GLenum dst, GLuint *ramp)
{
   *ramp = 0;
   /* replacing the destination needs no blend unit */
   if (src == GL_ONE && dst == GL_ZERO)
      return 0;
   if (src == GL_SRC_ALPHA && dst == GL_ONE_MINUS_SRC_ALPHA)
      return 84;
   if (src == GL_ONE && dst == GL_ONE_MINUS_SRC_ALPHA) {
      /* PreMult needs BlendType Ramp (PRM p.172), measured */
      *ramp = PM2_ABM_RAMP;
      return 81;
   }
   if (src == GL_ZERO && dst == GL_ONE)
      return 16;
   return -1;
}

/* Permedia 3 source and destination factor codes, -1 if not available */
static GLint
pm3_blend_src(GLenum f)
{
   switch (f) {
   case GL_ZERO:			return 0;
   case GL_ONE:				return 1;
   case GL_DST_COLOR:			return 2;
   case GL_ONE_MINUS_DST_COLOR:		return 3;
   case GL_SRC_ALPHA:			return 4;
   case GL_ONE_MINUS_SRC_ALPHA:		return 5;
   case GL_DST_ALPHA:			return 6;
   case GL_ONE_MINUS_DST_ALPHA:		return 7;
   case GL_SRC_ALPHA_SATURATE:		return 8;
   default:				return -1;
   }
}

static GLint
pm3_blend_dst(GLenum f)
{
   switch (f) {
   case GL_ZERO:			return 0;
   case GL_ONE:				return 1;
   case GL_SRC_COLOR:			return 2;
   case GL_ONE_MINUS_SRC_COLOR:		return 3;
   case GL_SRC_ALPHA:			return 4;
   case GL_ONE_MINUS_SRC_ALPHA:		return 5;
   case GL_DST_ALPHA:			return 6;
   case GL_ONE_MINUS_DST_ALPHA:		return 7;
   default:				return -1;
   }
}

static GLint
pm3_blend_eq(GLenum eq)
{
   switch (eq) {
   case GL_FUNC_ADD:			return PM3_BLEND_EQ_ADD;
   case GL_FUNC_SUBTRACT:		return PM3_BLEND_EQ_SUBTRACT;
   case GL_FUNC_REVERSE_SUBTRACT:	return PM3_BLEND_EQ_REVSUBTRACT;
   case GL_MIN:				return PM3_BLEND_EQ_MIN;
   case GL_MAX:				return PM3_BLEND_EQ_MAX;
   default:				return -1;
   }
}

/*
 * Permedia 3 AlphaBlendColorMode and AlphaBlendAlphaMode: separate color
 * and alpha factors and equations.  Returns GL_FALSE where software blends.
 */
static GLboolean
pm3_blend(const struct gl_context *ctx, GLuint fmt, GLboolean dst_alpha,
          GLuint *color, GLuint *alpha)
{
   const __typeof__(ctx->Color.Blend[0]) *b = &ctx->Color.Blend[0];
   const GLint sc = pm3_blend_src(b->SrcRGB), dc = pm3_blend_dst(b->DstRGB);
   const GLint sa = pm3_blend_src(b->SrcA), da = pm3_blend_dst(b->DstA);
   const GLint ec = pm3_blend_eq(b->EquationRGB), ea = pm3_blend_eq(b->EquationA);

   if (sc < 0 || dc < 0 || sa < 0 || da < 0 || ec < 0 || ea < 0)
      return GL_FALSE;
   *color = PM3_ABM_ENABLE | (sc << PM3_ABM_SRC_SHIFT) | (dc << PM3_ABM_DST_SHIFT) |
            (fmt << PM3_ABCM_FORMAT_SHIFT) | PM3_ABCM_RGB |
            (ec << PM3_ABCM_EQ_SHIFT);
   *alpha = PM3_ABM_ENABLE | (sa << PM3_ABM_SRC_SHIFT) | (da << PM3_ABM_DST_SHIFT) |
            (dst_alpha ? 0 : PM3_ABAM_NODSTALPHA) | (ea << PM3_ABAM_EQ_SHIFT);
   return GL_TRUE;
}

static GLboolean
pm2_factor_uses_src_alpha(GLenum f)
{
   return f == GL_SRC_ALPHA || f == GL_ONE_MINUS_SRC_ALPHA ||
          f == GL_SRC_ALPHA_SATURATE;
}

static void
pm2_update_fb(pm2ContextPtr pm2, GLboolean *src_alpha)
{
   struct gl_context *ctx = &pm2->glCtx;
   const GLuint cpp = pm2->draw_rb ? pm2->draw_rb->cpp : 2;
   const GLuint fmt = pm2->pm3 ? (cpp == 2 ? PM3_FMT_565 : PM3_FMT_8888) :
                      (cpp == 2 ? PM2_FMT_565 : PM2_FMT_8888);
   const GLboolean dst_alpha = cpp == 4 && ctx->DrawBuffer &&
                               ctx->DrawBuffer->Visual.alphaBits;
   GLuint blend = 0, blend_alpha = 0, logic = 0, mask = 0, ramp = 0;
   GLboolean fallback = GL_FALSE;

   *src_alpha = GL_FALSE;

   /* the logic op replaces blending (GL 1.2 4.1.7) */
   if (ctx->Color.ColorLogicOpEnabled) {
      logic = PM2_LOGICOP_ENABLE | ((GLuint) ctx->Color._LogicOp << PM2_LOGICOP_SHIFT);
   } else if ((ctx->Color.BlendEnabled & 1) && pm2->pm3) {
      const __typeof__(ctx->Color.Blend[0]) *b = &ctx->Color.Blend[0];

      fallback = !pm3_blend(ctx, fmt, dst_alpha, &blend, &blend_alpha);
      if (fallback && (PM2_DEBUG & DEBUG_FALLBACKS) &&
          !(pm2->Fallback & PM2_FALLBACK_BLEND))
         fprintf(stderr, "permedia: blend %s %s, alpha %s %s, equation %s\n",
                 _mesa_enum_to_string(b->SrcRGB), _mesa_enum_to_string(b->DstRGB),
                 _mesa_enum_to_string(b->SrcA), _mesa_enum_to_string(b->DstA),
                 _mesa_enum_to_string(b->EquationRGB));
      *src_alpha = pm2_factor_uses_src_alpha(b->SrcRGB) ||
                   pm2_factor_uses_src_alpha(b->DstRGB);
   } else if (ctx->Color.BlendEnabled & 1) {
      const GLenum srcRGB = ctx->Color.Blend[0].SrcRGB;
      const GLenum dstRGB = ctx->Color.Blend[0].DstRGB;
      GLint op = -1;

      if (ctx->Color.Blend[0].EquationRGB == GL_FUNC_ADD &&
          ctx->Color.Blend[0].EquationA == GL_FUNC_ADD &&
          srcRGB == ctx->Color.Blend[0].SrcA &&
          dstRGB == ctx->Color.Blend[0].DstA)
         op = pm2_blend_op(srcRGB, dstRGB, &ramp);

      if (op < 0) {
         fallback = GL_TRUE;
         if ((PM2_DEBUG & DEBUG_FALLBACKS) && !(pm2->Fallback & PM2_FALLBACK_BLEND))
            fprintf(stderr, "permedia: blend %s %s, alpha %s %s, equation %s\n",
                    _mesa_enum_to_string(srcRGB), _mesa_enum_to_string(dstRGB),
                    _mesa_enum_to_string(ctx->Color.Blend[0].SrcA),
                    _mesa_enum_to_string(ctx->Color.Blend[0].DstA),
                    _mesa_enum_to_string(ctx->Color.Blend[0].EquationRGB));
      }
      else if (!(srcRGB == GL_ONE && dstRGB == GL_ZERO))
         blend = PM2_ABM_ENABLE | ((GLuint) op << PM2_ABM_OP_SHIFT) |
                 PM2_ABM_FORMAT(fmt) | PM2_ABM_RGB | ramp |
                 (dst_alpha ? 0 : PM2_ABM_NOALPHA);
      *src_alpha = pm2_factor_uses_src_alpha(srcRGB) ||
                   pm2_factor_uses_src_alpha(dstRGB);
   }
   FALLBACK(pm2, PM2_FALLBACK_BLEND, fallback);

   if (cpp == 2) {
      if (GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 0))
         mask |= 0xf800;
      if (GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 1))
         mask |= 0x07e0;
      if (GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 2))
         mask |= 0x001f;
      mask |= mask << 16;
   } else {
      if (GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 0))
         mask |= 0x00ff0000;
      if (GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 1))
         mask |= 0x0000ff00;
      if (GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 2))
         mask |= 0x000000ff;
      if (GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 3))
         mask |= 0xff000000;
   }

   pm2->hw.alpha_blend_mode = blend;
   pm2->hw.alpha_blend_alpha_mode = blend_alpha;
   pm2->hw.logical_op_mode = logic;
   pm2->hw.dither_mode = PM2_DITHER_UNIT | PM2_DITHER_RGB |
                         (pm2->pm3 ? PM3_DITHER_FORMAT(fmt) : PM2_DITHER_FORMAT(fmt)) |
                         (ctx->Color.DitherFlag ? PM2_DITHER_ENABLE : 0);
   pm2->hw.fb_hw_write_mask = mask;
   pm2->hw.fb_write_mode = mask ? 1 : 0;
   if (pm2->pm3)
      pm2->hw.fb_read_mode = (blend || logic) ? PM3_FBDRM_READ : 0;
   else
      pm2->hw.fb_read_mode = (blend || logic) ? PM2_FBRM_READDEST : 0;
}


/* ================================================================
 * Local buffer units: depth and 1 bit stencil
 */

static GLuint
pm2_stencil_op(GLenum op)
{
   switch (op) {
   case GL_ZERO:	return PM2_SOP_ZERO;
   case GL_REPLACE:	return PM2_SOP_REPLACE;
   case GL_INCR:	return PM2_SOP_INCR;
   case GL_DECR:	return PM2_SOP_DECR;
   case GL_INVERT:	return PM2_SOP_INVERT;
   /* wrapping a single bit inverts it */
   case GL_INCR_WRAP:
   case GL_DECR_WRAP:	return PM2_SOP_INVERT;
   default:		return PM2_SOP_KEEP;
   }
}

/* Permedia 3: 16 bit depth or 24 bit depth with 8 bit stencil */
static void
pm3_update_lb(pm2ContextPtr pm2)
{
   struct gl_context *ctx = &pm2->glCtx;
   const struct pm2_renderbuffer *drb = pm2->depth_rb;
   GLboolean depth_test, stencil_test, depth_writes, stencil_writes;

   pm2->hw.lb_read_mode = 0;
   pm2->hw.lb_format = PM2_LBF_DEPTH16;
   pm2->hw.lb_write_mode = 0;
   pm2->hw.window = 0;
   pm2->hw.depth_mode = 0;
   pm2->hw.stencil_mode = 0;
   pm2->hw.stencil_data = 0;
   pm2->depth_enabled = GL_FALSE;
   FALLBACK(pm2, PM2_FALLBACK_STENCIL, GL_FALSE);

   if (!drb)
      return;

   depth_test = ctx->Depth.Test;
   stencil_test = _mesa_stencil_is_enabled(ctx) && drb->z24s8;
   depth_writes = depth_test && ctx->Depth.Mask;
   stencil_writes = stencil_test && (ctx->Stencil.WriteMask[0] & 0xff);

   if (drb->z24s8)
      pm2->hw.lb_format = PM3_LBF_DEPTH24 | PM3_LBF_STENCIL8;

   if (depth_test)
      pm2->hw.depth_mode = PM2_DM_ENABLE | (ctx->Depth.Mask ? PM2_DM_WRITE : 0) |
                           ((ctx->Depth.Func - GL_NEVER) << PM2_DM_FUNC_SHIFT);

   /* the wrapping operations have no known Permedia 3 encoding */
   FALLBACK(pm2, PM2_FALLBACK_STENCIL, stencil_test &&
            (ctx->Stencil.ZPassFunc[0] == GL_INCR_WRAP ||
             ctx->Stencil.ZPassFunc[0] == GL_DECR_WRAP ||
             ctx->Stencil.ZFailFunc[0] == GL_INCR_WRAP ||
             ctx->Stencil.ZFailFunc[0] == GL_DECR_WRAP ||
             ctx->Stencil.FailFunc[0] == GL_INCR_WRAP ||
             ctx->Stencil.FailFunc[0] == GL_DECR_WRAP));

   if (stencil_test) {
      pm2->hw.stencil_mode = 1 | PM3_SM_WIDTH8 |
         (pm2_stencil_op(ctx->Stencil.ZPassFunc[0]) << PM2_SM_DPPASS_SHIFT) |
         (pm2_stencil_op(ctx->Stencil.ZFailFunc[0]) << PM2_SM_DPFAIL_SHIFT) |
         (pm2_stencil_op(ctx->Stencil.FailFunc[0]) << PM2_SM_SFAIL_SHIFT) |
         ((ctx->Stencil.Function[0] - GL_NEVER) << PM2_SM_FUNC_SHIFT);
      pm2->hw.stencil_data = (_mesa_get_stencil_ref(ctx, 0) & 0xff) |
                             ((ctx->Stencil.ValueMask[0] & 0xff) << 8) |
                             ((ctx->Stencil.WriteMask[0] & 0xff) << 16);
   } else if (drb->z24s8 && depth_writes) {
      /* depth writes keep the stencil byte through a keep test */
      pm2->hw.stencil_mode = 1 | PM3_SM_WIDTH8 | (7 << PM2_SM_FUNC_SHIFT);
   }

   pm2->hw.lb_read_mode = (depth_test || stencil_test) ? 1 : 0;
   pm2->hw.lb_write_mode = (depth_writes || stencil_writes) ?
                           1 | PM3_LBWM_BYTEENABLES : 0;
   pm2->depth_enabled = depth_test;
}

static void
pm2_update_lb(pm2ContextPtr pm2)
{
   struct gl_context *ctx = &pm2->glCtx;
   const struct pm2_renderbuffer *drb = pm2->depth_rb;
   GLboolean depth_test, stencil_test, depth_writes, stencil_writes;

   if (pm2->pm3) {
      pm3_update_lb(pm2);
      return;
   }

   pm2->hw.lb_read_mode = 0;
   pm2->hw.lb_format = PM2_LBF_DEPTH16;
   pm2->hw.lb_write_mode = 0;
   pm2->hw.window = PM2_WINDOW_DISABLELBUPDATE;
   pm2->hw.depth_mode = 0;
   pm2->hw.stencil_mode = 0;
   pm2->hw.stencil_data = 0;
   pm2->depth_enabled = GL_FALSE;

   if (!drb)
      return;

   depth_test = ctx->Depth.Test;
   stencil_test = _mesa_stencil_is_enabled(ctx) && drb->stencil;
   depth_writes = depth_test && ctx->Depth.Mask;
   stencil_writes = stencil_test && (ctx->Stencil.WriteMask[0] & 1);

   if (drb->stencil)
      pm2->hw.lb_format = PM2_LBF_DEPTH15 | PM2_LBF_STENCIL1;

   if (depth_test)
      pm2->hw.depth_mode = PM2_DM_ENABLE | (ctx->Depth.Mask ? PM2_DM_WRITE : 0) |
                           ((ctx->Depth.Func - GL_NEVER) << PM2_DM_FUNC_SHIFT);

   if (stencil_test) {
      pm2->hw.stencil_mode = 1 |
         (pm2_stencil_op(ctx->Stencil.ZPassFunc[0]) << PM2_SM_DPPASS_SHIFT) |
         (pm2_stencil_op(ctx->Stencil.ZFailFunc[0]) << PM2_SM_DPFAIL_SHIFT) |
         (pm2_stencil_op(ctx->Stencil.FailFunc[0]) << PM2_SM_SFAIL_SHIFT) |
         ((ctx->Stencil.Function[0] - GL_NEVER) << PM2_SM_FUNC_SHIFT);
      pm2->hw.stencil_data = (_mesa_get_stencil_ref(ctx, 0) & 1) |
                             ((ctx->Stencil.ValueMask[0] & 1) << 8) |
                             ((ctx->Stencil.WriteMask[0] & 1) << 16);
   } else if (drb->stencil && depth_writes) {
      /* needs hw test: depth writes keep the stencil bit through a keep test */
      pm2->hw.stencil_mode = 1 | (7 << PM2_SM_FUNC_SHIFT);
   }

   pm2->hw.lb_read_mode = (depth_test || stencil_test) ? PM2_LBRM_READDEST : 0;
   pm2->hw.lb_write_mode = (depth_writes || stencil_writes) ? 1 : 0;
   pm2->hw.window = pm2->hw.lb_write_mode ? 0 : PM2_WINDOW_DISABLELBUPDATE;
   pm2->depth_enabled = depth_test;
}


/* ================================================================
 * Scissor and shading
 */

static void
pm2_update_scissor(pm2ContextPtr pm2)
{
   struct gl_context *ctx = &pm2->glCtx;

   pm2->hw.scissor_mode = 0;
   pm2->hw.scissor_min = 0;
   pm2->hw.scissor_max = 0;

   /* exclusive maximum (PRM p.237), origin at the top left */
   if (ctx->Scissor.EnableFlags & 1) {
      const struct gl_scissor_rect *r = &ctx->Scissor.ScissorArray[0];
      const GLint max = pm2->pm3 ? PM3_MAX_COORD : PM2_MAX_COORD;
      const GLint x0 = CLAMP(r->X, 0, max);
      const GLint x1 = CLAMP(r->X + r->Width, 0, max);
      const GLint y0 = CLAMP(pm2->height - (r->Y + r->Height), 0, max);
      const GLint y1 = CLAMP(pm2->height - r->Y, 0, max);

      pm2->hw.scissor_mode = PM2_SCISSOR_USER;
      pm2->hw.scissor_min = (y0 << 16) | x0;
      pm2->hw.scissor_max = (y1 << 16) | x1;
   }
}

static void
pm2_update_shade(pm2ContextPtr pm2)
{
   struct gl_context *ctx = &pm2->glCtx;
   const GLboolean fog = ctx->Fog.Enabled;
   const GLboolean stencil = pm2->depth_rb && pm2->depth_rb->stencil;

   /* flat shading copies the provoking color (t_dd_tritmp.h DO_FLAT) */
   pm2->hw.color_dda_mode = PM2_CDDA_ENABLE | PM2_CDDA_GOURAUD;
   const GLuint depth_format = pm2->depth_rb && pm2->depth_rb->z24s8 ?
                               PM3_DELTA_DEPTH24 :
                               stencil ? PM2_DELTA_DEPTH15 : PM2_DELTA_DEPTH16;

   /* Permedia 3: s, t in map units without normalization (Windows driver) */
   pm2->hw.delta_mode = depth_format |
                        (pm2->depth_enabled ? PM2_DELTA_DEPTH : 0) |
                        PM2_DELTA_SMOOTH | PM2_DELTA_SUBPIXEL |
                        PM2_DELTA_DIAMONDEXIT | PM2_DELTA_CLAMP |
                        (pm2->tex_enabled ? PM2_DELTA_TEXTURE |
                                            (pm2->pm3 ? 0 : PM2_DELTA_TEX_NORMALIZE) : 0) |
                        (pm2->tex1_enabled ? PM3_DELTA_TEXTURE1 : 0) |
                        (pm2->tex_3d ? PM3_DELTA_TEXTURE1 | PM3_DELTA_3D : 0) |
                        (fog ? PM2_DELTA_FOG : 0);
   pm2->hw.fog_mode = fog ? 1 : 0;
   pm2->hw.fog_color = pm2_pack_abgr(ctx->Fog.Color);

   pm2->fog_enabled = fog;
   pm2->draw_cmd = PM2_RENDER_TRAPEZOID | PM2_RENDER_SUBPIXEL |
                   (pm2->tex_enabled ? PM2_RENDER_TEXTURE : 0) |
                   (fog ? PM2_RENDER_FOG : 0);

   pm2->cull = 0;
   if (ctx->Polygon.CullFlag) {
      switch (ctx->Polygon.CullFaceMode) {
      case GL_BACK:		pm2->cull = 1; break;
      case GL_FRONT:		pm2->cull = 2; break;
      default:			pm2->cull = 3; break;
      }
   }
   pm2->front_ccw = ctx->Polygon.FrontFace == GL_CCW;
}


/* ================================================================
 * Alpha test
 *
 * There is no alpha test unit (PRM table E3).  Where the fragment alpha
 * is the vertex alpha, constant over the primitive, the test is decided per
 * primitive on the CPU.  Where it is the texel alpha (times a constant
 * vertex alpha) the chroma test of the YUV unit rejects the fragments
 * whose Texel0 alpha lies outside the passing range (PRM p.96-97).
 */

void
pm2UpdateAlphaTest(pm2ContextPtr pm2)
{
   struct gl_context *ctx = &pm2->glCtx;
   const GLuint tcm = pm2->hw.texture_color_mode;
   GLfloat r;
   GLint lo = 0, hi = 255;
   GLuint yuv = PM2_YUV_TEST_ACCEPT;
   GLubyte ref;

   pm2->alpha_test = PM2_ALPHA_OFF;
   pm2->alpha_modulate = GL_FALSE;
   pm2->hw.yuv_mode = 0;
   pm2->hw.alpha_test_mode = 0;
   pm2->hw.chroma_lower = 0;
   pm2->hw.chroma_upper = 0xffffffff;

   if (!ctx->Color.AlphaEnabled || ctx->Color.AlphaFunc == GL_ALWAYS)
      return;

   CLAMPED_FLOAT_TO_UBYTE(ref, ctx->Color.AlphaRef);

   /* needs hw test: Permedia 3 alpha test unit, GLINT field layout */
   if (pm2->pm3) {
      pm2->hw.alpha_test_mode = 1 |
         ((ctx->Color.AlphaFunc - GL_NEVER) << PM3_ATM_FUNC_SHIFT) |
         ((GLuint) ref << PM3_ATM_REF_SHIFT);
      return;
   }

   pm2->alpha_func = ctx->Color.AlphaFunc;
   pm2->alpha_ref = ref;

   if (!pm2->tex_enabled || pm2->alpha_func == GL_NEVER ||
       (tcm & 0xe) == PM2_TCM_DECAL ||
       ((tcm & 0xe) == PM2_TCM_MODULATE && pm2->tex && pm2->tex->no_alpha)) {
      pm2->alpha_test = PM2_ALPHA_CPU;
      return;
   }

   /* needs hw test: chroma bounds inclusive, on the filtered texel */
   pm2->alpha_test = PM2_ALPHA_CHROMA;
   pm2->alpha_modulate = (tcm & 0xe) == PM2_TCM_MODULATE;
   r = ref;
   if (pm2->alpha_modulate && pm2->alpha_scaled)
      r = ref * 255.0f / pm2->alpha_scaled;

   switch (pm2->alpha_func) {
   case GL_LESS:     hi = (GLint) ceilf(r) - 1; break;
   case GL_LEQUAL:   hi = (GLint) floorf(r); break;
   case GL_GREATER:  lo = (GLint) floorf(r) + 1; break;
   case GL_GEQUAL:   lo = (GLint) ceilf(r); break;
   case GL_EQUAL:    lo = hi = (GLint) (r + 0.5f); break;
   case GL_NOTEQUAL:
      lo = hi = (GLint) (r + 0.5f);
      yuv = PM2_YUV_TEST_REJECT;
      break;
   }

   /* an empty range fails every texel */
   if (lo > 255 || hi < 0 || lo > hi) {
      lo = 255;
      hi = 0;
   }
   lo = CLAMP(lo, 0, 255);
   hi = CLAMP(hi, 0, 255);
   pm2->hw.yuv_mode = yuv;
   pm2->hw.chroma_lower = (GLuint) lo << 24;
   pm2->hw.chroma_upper = ((GLuint) hi << 24) | 0x00ffffff;
}


/* ================================================================
 * State update and emission
 */

#define PM2_HW_GROUP_CHANGED(o, n, first, last)				\
   memcmp(&(o).first, &(n).first,					\
          offsetof(struct pm2_hw_state, last) -				\
          offsetof(struct pm2_hw_state, first) + sizeof((n).last))

void
pm2UpdateHwState(struct gl_context *ctx)
{
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);
   const GLuint new_state = pm2->new_gl_state;
   const struct pm2_hw_state old = pm2->hw;
   GLboolean src_alpha, vertex_alpha;

   if (!new_state)
      return;
   pm2->new_gl_state = 0;

   if (new_state & _NEW_BUFFERS)
      pm2UpdateDrawBuffer(ctx);
   else if (new_state & _NEW_VIEWPORT)
      pm2UpdateViewport(ctx);

   pm2_update_fb(pm2, &src_alpha);
   pm2_update_lb(pm2);
   pm2_update_scissor(pm2);
   FALLBACK(pm2, PM2_FALLBACK_TEXTURE, !pm2UpdateTexture(pm2));
   pm2_update_shade(pm2);
   pm2UpdateAlphaTest(pm2);

   FALLBACK(pm2, PM2_FALLBACK_SPECULAR, _mesa_need_secondary_color(ctx));
   FALLBACK(pm2, PM2_FALLBACK_RENDER_MODE, ctx->RenderMode != GL_RENDER);

   /* alpha is not interpolated (PRM p.115): where varying vertex alpha
    * changes the result, such primitives are rasterized in software
    */
   /* needs hw test: the Permedia 3 color DDA interpolates alpha */
   vertex_alpha = !pm2->pm3 &&
                  !(pm2->tex_enabled &&
                    (pm2->hw.texture_color_mode & 0xe) == PM2_TCM_COPY);
   pm2->alpha_varies = vertex_alpha &&
                       ctx->Light.ShadeModel == GL_SMOOTH &&
                       (src_alpha || pm2->alpha_test != PM2_ALPHA_OFF ||
                        (pm2->draw_rb && pm2->draw_rb->cpp == 4 &&
                         ctx->DrawBuffer->Visual.alphaBits &&
                         GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 3)));

   if (PM2_HW_GROUP_CHANGED(old, pm2->hw, fb_read_mode, logical_op_mode))
      pm2->dirty |= PM2_UPLOAD_FB;
   if (PM2_HW_GROUP_CHANGED(old, pm2->hw, lb_read_mode, stencil_data))
      pm2->dirty |= PM2_UPLOAD_LB;
   if (PM2_HW_GROUP_CHANGED(old, pm2->hw, scissor_mode, scissor_max))
      pm2->dirty |= PM2_UPLOAD_SCISSOR;
   if (PM2_HW_GROUP_CHANGED(old, pm2->hw, color_dda_mode, fog_color))
      pm2->dirty |= PM2_UPLOAD_SHADE;
   if (PM2_HW_GROUP_CHANGED(old, pm2->hw, texture_address_mode,
                            texture_data_format))
      pm2->dirty |= PM2_UPLOAD_TEX;
   if (PM2_HW_GROUP_CHANGED(old, pm2->hw, yuv_mode, chroma_upper))
      pm2->dirty |= PM2_UPLOAD_ALPHA;
}

/* Bytes of the buffers the next primitives reference, not yet listed */
static uint64_t
pm2_state_bo_size(pm2ContextPtr pm2)
{
   struct pm2_bo *bos[3] = {
      pm2->draw_rb ? pm2->draw_rb->bo : NULL,
      pm2->depth_rb ? pm2->depth_rb->bo : NULL,
      pm2->tex_enabled && pm2->tex ? pm2->tex->bo : NULL,
   };
   uint64_t size = 0;
   GLuint i;

   for (i = 0; i < 3; i++)
      if (bos[i] && !pm2_cmdbuf_references(&pm2->cmdbuf, bos[i]))
         size += bos[i]->size;
   return size;
}

/* Permedia 3 render target packet, color buffer ci and depth buffer di (or -1) */
void
pm3_emit_target(pm2ContextPtr pm2, int ci, uint32_t offset, int di, GLuint dcpp,
                GLuint pitch, GLuint width, GLuint height, GLuint cpp)
{
   struct drm_glint_pkt_pm3_target *t;

   t = (struct drm_glint_pkt_pm3_target *)
       pm2_cmdbuf_packet(&pm2->cmdbuf, GLINT_PKT_PM3_TARGET, sizeof(*t) / 4);
   if (!t || ci < 0)
      return;
   memset(t, 0, sizeof(*t));
   t->color_bo = ci;
   t->color_offset = offset;
   t->depth_bo = di >= 0 ? (uint32_t) di : GLINT_NO_BO;
   t->depth_cpp = di >= 0 ? dcpp : 0;
   t->pitch = pitch;
   t->width = width;
   t->height = height;
   t->cpp = cpp;
}

void
pm2EmitState(pm2ContextPtr pm2)
{
   struct pm2_hw_state *hw = &pm2->hw;
   GLuint dirty;
   uint32_t *p;

   /* a submission does not reference more than the free video memory */
   if (pm2->cmdbuf.used &&
       pm2->cmdbuf.fb_size + pm2_state_bo_size(pm2) > pm2->screen->vram_size / 2)
      pm2FlushCmdBuf(pm2);

   dirty = pm2->dirty;
   pm2->dirty = 0;

   if ((dirty & PM2_UPLOAD_TARGET) && pm2->draw_rb) {
      struct pm2_renderbuffer *rb = pm2->draw_rb;
      struct pm2_renderbuffer *drb = pm2->depth_rb;
      struct drm_glint_pkt_target *t;
      int ci, di = -1;

      ci = pm2_cmdbuf_add_bo(&pm2->cmdbuf, rb->bo,
                             GLINT_SUBMIT_BO_READ | GLINT_SUBMIT_BO_WRITE);
      if (drb)
         di = pm2_cmdbuf_add_bo(&pm2->cmdbuf, drb->bo,
                                GLINT_SUBMIT_BO_READ | GLINT_SUBMIT_BO_WRITE);
      if (pm2->pm3) {
         pm3_emit_target(pm2, ci, 0, di, drb ? drb->cpp : 0, rb->hw_pitch,
                         pm2->width, pm2->height, rb->cpp);
      } else {
         t = (struct drm_glint_pkt_target *)
             pm2_cmdbuf_packet(&pm2->cmdbuf, GLINT_PKT_TARGET, sizeof(*t) / 4);
         if (t && ci >= 0) {
            memset(t, 0, sizeof(*t));
            t->color_bo = ci;
            t->depth_bo = di >= 0 ? (uint32_t) di : GLINT_NO_BO;
            t->pitch = rb->hw_pitch;
            t->width = pm2->width;
            t->height = pm2->height;
            t->cpp = rb->cpp;
         }
      }
      /* the kernel reset the frame and local buffer modes */
      dirty |= PM2_UPLOAD_FB | PM2_UPLOAD_LB | PM2_UPLOAD_SCISSOR;
   }

   p = pm2_cmdbuf_regs_begin(&pm2->cmdbuf, 2 * 34);
   if (!p)
      return;

   if (dirty & PM2_UPLOAD_FB) {
      p = pm2_out(p, pm2->pm3 ? PM3_FBDESTREADMODE : PM2_FBREADMODE,
                  hw->fb_read_mode);
      p = pm2_out(p, PM2_FBWRITEMODE, hw->fb_write_mode);
      p = pm2_out(p, PM2_FBHARDWAREWRITEMASK, hw->fb_hw_write_mask);
      p = pm2_out(p, PM2_FBSOFTWAREWRITEMASK, 0xffffffff);
      p = pm2_out(p, PM2_DITHERMODE, hw->dither_mode);
      if (pm2->pm3) {
         p = pm2_out(p, PM3_ALPHABLENDCOLORMODE, hw->alpha_blend_mode);
         p = pm2_out(p, PM3_ALPHABLENDALPHAMODE, hw->alpha_blend_alpha_mode);
      } else {
         p = pm2_out(p, PM2_ALPHABLENDMODE, hw->alpha_blend_mode);
      }
      p = pm2_out(p, PM2_LOGICALOPMODE, hw->logical_op_mode);
   }
   if (dirty & PM2_UPLOAD_LB) {
      p = pm2_out(p, PM2_LBREADFORMAT, hw->lb_format);
      p = pm2_out(p, PM2_LBWRITEFORMAT, hw->lb_format);
      p = pm2_out(p, pm2->pm3 ? PM3_LBDESTREADMODE : PM2_LBREADMODE,
                  hw->lb_read_mode);
      p = pm2_out(p, PM2_LBWRITEMODE, hw->lb_write_mode);
      p = pm2_out(p, PM2_WINDOW, hw->window);
      p = pm2_out(p, PM2_DEPTHMODE, hw->depth_mode);
      p = pm2_out(p, PM2_STENCILMODE, hw->stencil_mode);
      p = pm2_out(p, PM2_STENCILDATA, hw->stencil_data);
   }
   if (dirty & PM2_UPLOAD_SCISSOR) {
      p = pm2_out(p, PM2_SCISSORMODE, hw->scissor_mode);
      p = pm2_out(p, PM2_SCISSORMINXY, hw->scissor_min);
      p = pm2_out(p, PM2_SCISSORMAXXY, hw->scissor_max);
   }
   if (dirty & PM2_UPLOAD_SHADE) {
      p = pm2_out(p, PM2_RASTERIZERMODE, 0);
      p = pm2_out(p, PM2_COLORDDAMODE, hw->color_dda_mode);
      p = pm2_out(p, PM2_DELTAMODE, hw->delta_mode);
      p = pm2_out(p, PM2_FOGMODE, hw->fog_mode);
      p = pm2_out(p, PM2_FOGCOLOR, hw->fog_color);
   }
   /* Permedia 3: the texture after the packet below, the alpha test unit */
   if (pm2->pm3 && (dirty & PM2_UPLOAD_ALPHA))
      p = pm2_out(p, PM3_ALPHATESTMODE, hw->alpha_test_mode);
   if ((dirty & PM2_UPLOAD_TEX) && !pm2->pm3) {
      p = pm2_out(p, PM2_TEXTUREADDRESSMODE, hw->texture_address_mode);
      p = pm2_out(p, PM2_TEXTURECOLORMODE, hw->texture_color_mode);
      p = pm2_out(p, PM2_TEXTUREDATAFORMAT, hw->texture_data_format);
      p = pm2_out(p, PM2_TEXELLUTMODE, 0);
   }
   if ((dirty & PM2_UPLOAD_ALPHA) && !pm2->pm3) {
      p = pm2_out(p, PM2_YUVMODE, hw->yuv_mode);
      p = pm2_out(p, PM2_CHROMALOWERBOUND, hw->chroma_lower);
      p = pm2_out(p, PM2_CHROMAUPPERBOUND, hw->chroma_upper);
   }
   /* reads enabled after writes without them need a WaitForCompletion (PRM p.211, p.226) */
   if (((dirty & PM2_UPLOAD_FB) && hw->fb_read_mode) ||
       ((dirty & PM2_UPLOAD_LB) && hw->lb_read_mode))
      p = pm2_out(p, PM2_WAITFORCOMPLETION, 0);
   pm2_cmdbuf_regs_end(&pm2->cmdbuf, p);

   if (dirty & PM2_UPLOAD_TEX) {
      pm2->tex_level = -1;
      if (pm2->pm3)
         pm3EmitTexture(pm2);
      else
         pm2EmitTexture(pm2);
   }
}


/* ================================================================
 * State callbacks
 */

static void
pm2DDInvalidateState(struct gl_context *ctx)
{
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);
   const GLuint new_state = ctx->NewState;

   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);

   _swrast_InvalidateState(ctx, new_state);
   _swsetup_InvalidateState(ctx, new_state);
   _tnl_InvalidateState(ctx, new_state);
   pm2->new_gl_state |= new_state;
   pm2->new_render_state |= new_state;
}

/* The front buffer is fetched from the window system on first use */
static void
pm2DDDrawBuffer(struct gl_context *ctx)
{
   __DRIcontext *driContext = PM2_CONTEXT(ctx)->driContext;

   if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer) &&
       driContext->driDrawablePriv)
      pm2_update_renderbuffers(driContext, driContext->driDrawablePriv);
}

static void
pm2DDReadBuffer(struct gl_context *ctx, GLenum mode)
{
   __DRIcontext *driContext = PM2_CONTEXT(ctx)->driContext;

   if (_mesa_is_front_buffer_reading(ctx->ReadBuffer) &&
       driContext->driReadablePriv)
      pm2_update_renderbuffers(driContext, driContext->driReadablePriv);
}

void
pm2DDInitStateFuncs(struct gl_context *ctx)
{
   ctx->Driver.UpdateState = pm2DDInvalidateState;
   ctx->Driver.DrawBuffer = pm2DDDrawBuffer;
   ctx->Driver.ReadBuffer = pm2DDReadBuffer;
}

void
pm2InitState(pm2ContextPtr pm2)
{
   memset(&pm2->hw, 0, sizeof(pm2->hw));
   pm2->new_gl_state = ~0;
   pm2->dirty = PM2_UPLOAD_ALL;
   pm2->tex_level = -1;
   pm2->tex_want_level = 0;
   pm2->alpha_scaled = 255;
   pm2->tex_scale_s = pm2->tex_scale_t = 1.0f;
   pm2->tex_k = pm2->tex1_k = 1.0f;
}
