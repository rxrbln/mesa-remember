/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file lynx3d_state.c
 * GL state to the 3D command sets (CMD0 - CMD2), blending, alpha test,
 * fog and the per submission register block.
 */

#include <math.h>

#include "lynx3d_context.h"
#include "lynx3d_ioctl.h"
#include "lynx3d_state.h"
#include "lynx3d_tex.h"
#include "lynx3d_tris.h"

#include "main/context.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/macros.h"
#include "main/state.h"
#include "main/viewport.h"
#include "util/u_math.h"
#include "swrast/swrast.h"
#include "vbo/vbo.h"
#include "tnl/tnl.h"
#include "tnl/t_pipeline.h"
#include "swrast_setup/swrast_setup.h"

/* Video memory share one submission may reference */
#define LYNX3D_BATCH_VRAM_PERCENT	70

/* Z compare, CMD0 [30:28] */
static uint32_t
lynx3d_zfunc(GLenum func)
{
   switch (func) {
   case GL_NEVER:    return 0;
   case GL_GREATER:  return 1;
   case GL_EQUAL:    return 2;
   case GL_GEQUAL:   return 3;
   case GL_LESS:     return 4;
   case GL_NOTEQUAL: return 5;
   case GL_LEQUAL:   return 6;
   default:          return 7;
   }
}

/* Alpha test, CMD2 [18:16]: 0 always ... 7 never */
static uint32_t
lynx3d_afunc(GLenum func)
{
   switch (func) {
   case GL_NEVER:    return 7;
   case GL_ALWAYS:   return 0;
   default:          return lynx3d_zfunc(func);
   }
}

/* Constant colour factors have no register: ONE or ZERO by the constant */
static GLenum
lynx3d_approx_constant(const struct gl_context *ctx, GLenum f)
{
   const GLfloat *c = ctx->Color.BlendColorUnclamped;
   const bool alpha = f == GL_CONSTANT_ALPHA || f == GL_ONE_MINUS_CONSTANT_ALPHA;
   const float k = alpha ? c[3] : (c[0] + c[1] + c[2]) * (1.0f / 3.0f);
   const bool one = f == GL_CONSTANT_COLOR || f == GL_CONSTANT_ALPHA;

   return (k >= 0.5f) == one ? GL_ONE : GL_ZERO;
}

static uint32_t
lynx3d_src_blend(const struct gl_context *ctx, GLenum f, bool dst_alpha)
{
   switch (f) {
   case GL_ZERO:                 return LYNX3D_BLEND_ZERO;
   case GL_ONE:                  return LYNX3D_BLEND_ONE;
   case GL_DST_COLOR:            return LYNX3D_SBLEND_DST_COLOR;
   case GL_ONE_MINUS_DST_COLOR:  return LYNX3D_SBLEND_INV_DST_COLOR;
   case GL_SRC_ALPHA:            return LYNX3D_BLEND_SRC_ALPHA;
   case GL_ONE_MINUS_SRC_ALPHA:  return LYNX3D_BLEND_INV_SRC_ALPHA;
   case GL_DST_ALPHA:
      return dst_alpha ? LYNX3D_BLEND_DST_ALPHA : LYNX3D_BLEND_ONE;
   case GL_ONE_MINUS_DST_ALPHA:
      return dst_alpha ? LYNX3D_BLEND_INV_DST_ALPHA : LYNX3D_BLEND_ZERO;
   case GL_SRC_ALPHA_SATURATE:
      return dst_alpha ? LYNX3D_SBLEND_SRC_ALPHA_SAT : LYNX3D_BLEND_ZERO;
   case GL_SRC_COLOR:            return LYNX3D_SBLEND_SRC_COLOR;
   case GL_ONE_MINUS_SRC_COLOR:  return LYNX3D_SBLEND_INV_SRC_COLOR;
   default:
      return lynx3d_src_blend(ctx, lynx3d_approx_constant(ctx, f), dst_alpha);
   }
}

static uint32_t
lynx3d_dst_blend(const struct gl_context *ctx, GLenum f, bool dst_alpha)
{
   switch (f) {
   case GL_ZERO:                 return LYNX3D_BLEND_ZERO;
   case GL_ONE:                  return LYNX3D_BLEND_ONE;
   case GL_SRC_COLOR:            return LYNX3D_DBLEND_SRC_COLOR;
   case GL_ONE_MINUS_SRC_COLOR:  return LYNX3D_DBLEND_INV_SRC_COLOR;
   case GL_SRC_ALPHA:            return LYNX3D_BLEND_SRC_ALPHA;
   case GL_ONE_MINUS_SRC_ALPHA:  return LYNX3D_BLEND_INV_SRC_ALPHA;
   case GL_DST_ALPHA:
      return dst_alpha ? LYNX3D_BLEND_DST_ALPHA : LYNX3D_BLEND_ONE;
   case GL_ONE_MINUS_DST_ALPHA:
      return dst_alpha ? LYNX3D_BLEND_INV_DST_ALPHA : LYNX3D_BLEND_ZERO;
   case GL_DST_COLOR:            return LYNX3D_DBLEND_DST_COLOR;
   case GL_ONE_MINUS_DST_COLOR:  return LYNX3D_DBLEND_INV_DST_COLOR;
   default:
      return lynx3d_dst_blend(ctx, lynx3d_approx_constant(ctx, f), dst_alpha);
   }
}

/* Rows the engine may draw: one line plus 2 KB of the bo stay unused */
static unsigned
lynx3d_rows(const struct lynx3d_renderbuffer *rb)
{
   const uint64_t size = rb->bo->size;

   return size > LYNX3D_DRAW_SLACK + 2 * (uint64_t) rb->pitch ?
          (size - LYNX3D_DRAW_SLACK) / rb->pitch - 1 : 0;
}

/*
 * Clip rectangle in engine coordinates (top-down, D3D pixel centres): the
 * render target and the scissor; triangles are clipped on the CPU only
 * where the viewport reaches beyond it.
 */
static void
lynx3dUpdateClipping(struct gl_context *ctx)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);
   const struct gl_framebuffer *fb = ctx->DrawBuffer;
   const struct lynx3d_renderbuffer *rb = lmesa->draw_rb;
   const struct gl_viewport_attrib *vp = &ctx->ViewportArray[0];
   const float h = fb->Height;
   float x0, x1, y0, y1;

   lmesa->clip_empty = true;
   lmesa->clip_tris = false;
   if (!rb || !rb->bo)
      return;

   x0 = MAX2(fb->_Xmin, 0);
   x1 = MIN2(fb->_Xmax, (int) rb->base.Base.Width);
   y0 = h - MIN2(fb->_Ymax, (int) rb->base.Base.Height);
   y1 = h - MAX2(fb->_Ymin, 0);
   lmesa->clip_empty = x0 >= x1 || y0 >= y1;

   lmesa->clip_x0 = x0 + LYNX3D_SUBPIXEL_X;
   lmesa->clip_x1 = x1 + LYNX3D_SUBPIXEL_X;
   lmesa->clip_y0 = y0 + LYNX3D_SUBPIXEL_Y;
   lmesa->clip_y1 = y1 + LYNX3D_SUBPIXEL_Y;
   lmesa->clip_tris = vp->X < x0 || vp->X + vp->Width > x1 ||
                      h - (vp->Y + vp->Height) < y0 || h - vp->Y > y1;

   /* The validator's [0, stride) x [0, rows) of the buffer objects */
   lmesa->xmax = (float) (rb->pitch / rb->cpp) - 0.0625f;
   lmesa->ymax = (float) lynx3d_rows(rb) - 0.0625f;
   if (lmesa->depth_rb) {
      const struct lynx3d_renderbuffer *drb = lmesa->depth_rb;

      lmesa->xmax = MIN2(lmesa->xmax, (float) (drb->pitch / 2) - 0.0625f);
      lmesa->ymax = MIN2(lmesa->ymax, (float) lynx3d_rows(drb) - 0.0625f);
   }
   lmesa->xmax_bits = fui(lmesa->xmax);
   lmesa->ymax_bits = fui(lmesa->ymax);
   lmesa->ymin_bits = fui(LYNX3D_Y_MIN);
   lmesa->zmax_bits = fui(LYNX3D_Z_MAX);
}

static void
lynx3dCalcViewport(struct gl_context *ctx)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);
   float scale[3], translate[3];

   _mesa_get_viewport_xform(ctx, 0, scale, translate);

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      scale[1] = -scale[1];
      translate[1] = ctx->DrawBuffer->Height - translate[1];
   }
   translate[0] += LYNX3D_SUBPIXEL_X;
   translate[1] += LYNX3D_SUBPIXEL_Y;

   _math_matrix_viewport(&lmesa->ViewportMatrix, scale, translate, LYNX3D_Z_MAX);
}

/* 16 bit targets only, like the D3D HAL; bos of the DDX without the padding lose rows */
static bool
lynx3d_rt_ok(const struct lynx3d_renderbuffer *rb)
{
   return rb->bo && rb->cpp == 2 && rb->pitch % 2 == 0 &&
          rb->pitch / 2 <= LYNX3D_MAX_STRIDE &&
          rb->base.Base.Width * rb->cpp <= rb->pitch && lynx3d_rows(rb) >= 1;
}

/* Hardware render target, swrast for buffers the engine can not draw to */
void
lynx3dUpdateDrawBuffer(struct gl_context *ctx)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct lynx3d_renderbuffer *rb = NULL, *drb = NULL;
   bool fallback = false;

   if (!_mesa_is_winsys_fbo(fb) || fb->_NumColorDrawBuffers != 1) {
      fallback = true;
   } else {
      switch (fb->_ColorDrawBufferIndexes[0]) {
      case BUFFER_FRONT_LEFT:
      case BUFFER_BACK_LEFT:
         rb = lynx3d_renderbuffer(fb->_ColorDrawBuffers[0]);
         break;
      default:
         fallback = true;
         break;
      }
   }

   if (rb && !lynx3d_rt_ok(rb))
      fallback = true;

   if (rb && !fallback && fb->Visual.depthBits) {
      drb = ((struct lynx3d_framebuffer *) fb)->depth_rb;
      if (!drb || !drb->bo || drb->pitch / 2 > LYNX3D_MAX_STRIDE ||
          lynx3d_rows(drb) < rb->base.Base.Height)
         fallback = true;
   }

   if (fallback) {
      rb = NULL;
      drb = NULL;
   }

   lmesa->draw_rb = rb;
   lmesa->depth_rb = drb;
   lmesa->dirty |= LYNX3D_UPLOAD_ALL;
   lmesa->NewGLState |= _NEW_DEPTH | _NEW_COLOR;

   lynx3dUpdateClipping(ctx);
   lynx3dCalcViewport(ctx);

   FALLBACK(lmesa, LYNX3D_FALLBACK_DRAW_BUFFER, fallback);
}

static void
lynx3dDDDrawBuffer(struct gl_context *ctx)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);
   __DRIcontext *driContext = lmesa->driContext;

   if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer) &&
       driContext->driDrawablePriv)
      lynx3d_update_renderbuffers(driContext, driContext->driDrawablePriv);

   lynx3dUpdateDrawBuffer(ctx);
}

static void
lynx3dDDReadBuffer(struct gl_context *ctx, GLenum mode)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);
   __DRIcontext *driContext = lmesa->driContext;

   if (_mesa_is_front_buffer_reading(ctx->ReadBuffer) &&
       driContext->driReadablePriv)
      lynx3d_update_renderbuffers(driContext, driContext->driReadablePriv);
}

static void
lynx3dDDRenderMode(struct gl_context *ctx, GLenum mode)
{
   FALLBACK(LYNX3D_CONTEXT(ctx), LYNX3D_FALLBACK_RENDERMODE, mode != GL_RENDER);
}

/*
 * Blending of an alpha test the 0820 lacks (no CMD2): SRCALPHA /
 * INVSRCALPHA like the vendor's game patches; with blending on the test
 * is dropped
 */
static bool
lynx3d_alpha_blend_test(const struct lynx3d_context *lmesa)
{
   const struct gl_context *ctx = &lmesa->glCtx;

   return !lmesa->screen->q.cmd2 && ctx->Color.AlphaEnabled &&
          !(ctx->Color.BlendEnabled & 1) && ctx->Color.AlphaFunc != GL_ALWAYS;
}

/* Recomputes the command sets from the GL state */
static void
lynx3dUpdateHWState(struct gl_context *ctx)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);
   const struct lynx3d_quirks *q = &lmesa->screen->q;
   const bool dst_alpha = false;
   const unsigned cmask = GET_COLORMASK(ctx->Color.ColorMask, 0) | 0x8;
   uint32_t cmd0, cmd1, cmd2;
   GLubyte c[4];

   /* Z; Caps3D bit 13 drops it, bit 23 forces the update */
   cmd0 = lmesa->tex_cmd0;
   if (ctx->Depth.Test && lmesa->depth_rb && q->z &&
       lmesa->depth_rb->base.Base.Width < q->z_max_width) {
      cmd0 |= LYNX3D_CMD0_ZENABLE | LYNX3D_CMD0_ZFUNC(lynx3d_zfunc(ctx->Depth.Func));
      if (ctx->Depth.Mask)
         cmd0 |= LYNX3D_CMD0_ZWRITE;
   } else {
      cmd0 |= LYNX3D_CMD0_ZFUNC(LYNX3D_ZFUNC_ALWAYS);
   }
   if (q->force_zupdate)
      cmd0 |= LYNX3D_CMD0_ZWRITE;

   cmd1 = LYNX3D_CMD1_DRAW(LYNX3D_DRAW_TRIANGLE) | LYNX3D_CMD1_FBFMT(LYNX3D_FBFMT_565);
   if (ctx->Color.DitherFlag)
      cmd1 |= LYNX3D_CMD1_DITHER;
   if (_mesa_need_secondary_color(ctx))
      cmd1 |= LYNX3D_CMD1_SPECULAR;
   /* Caps3D bit 25 (rev >= 0xb1): point sample round up with nearest filtering */
   cmd2 = lmesa->tex_cmd2;
   if (q->psr) {
      cmd2 |= LYNX3D_CMD2_PSR;
      if (lmesa->tex && !(lmesa->tex_cmd0 & LYNX3D_CMD0_FILTER(1)))
         cmd1 |= LYNX3D_CMD1_PSR;
   }

   /*
    * Blending; the alpha mask is ignored (16 bit targets), all channels
    * off keeps the target.  Caps3D bit 14 drops blending: the alpha test
    * at 0.5 keeps the opaque half (0720).
    */
   FALLBACK(lmesa, LYNX3D_FALLBACK_COLORMASK,
            (cmask & 0x7) != 0x7 && (cmask & 0x7) != 0);
   FALLBACK(lmesa, LYNX3D_FALLBACK_LOGICOP,
            ctx->Color.ColorLogicOpEnabled && ctx->Color.LogicOp != GL_COPY);
   FALLBACK(lmesa, LYNX3D_FALLBACK_BLEND,
            (ctx->Color.BlendEnabled & 1) &&
            ctx->Color.Blend[0].EquationRGB != GL_FUNC_ADD);
   lmesa->alpha_blend_test = lynx3d_alpha_blend_test(lmesa);
   if ((cmask & 0x7) == 0) {
      cmd1 |= LYNX3D_CMD1_BLEND | LYNX3D_CMD1_SRC_BLEND(LYNX3D_BLEND_ZERO) |
              LYNX3D_CMD1_DST_BLEND(LYNX3D_BLEND_ONE);
   } else if ((ctx->Color.BlendEnabled & 1) && q->blend) {
      cmd1 |= LYNX3D_CMD1_BLEND |
              LYNX3D_CMD1_SRC_BLEND(lynx3d_src_blend(ctx, ctx->Color.Blend[0].SrcRGB,
                                                     dst_alpha)) |
              LYNX3D_CMD1_DST_BLEND(lynx3d_dst_blend(ctx, ctx->Color.Blend[0].DstRGB,
                                                     dst_alpha));
   } else if (lmesa->alpha_blend_test && q->blend) {
      cmd1 |= LYNX3D_CMD1_BLEND | LYNX3D_CMD1_SRC_BLEND(LYNX3D_BLEND_SRC_ALPHA) |
              LYNX3D_CMD1_DST_BLEND(LYNX3D_BLEND_INV_SRC_ALPHA);
   }

   /* Fog: per vertex factors in the specular alpha (the HAL has no table fog) */
   if (ctx->Fog.Enabled)
      cmd1 |= LYNX3D_CMD1_FOG(LYNX3D_FOG_LOCAL);
   UNCLAMPED_FLOAT_TO_UBYTE(c[0], ctx->Fog.Color[0]);
   UNCLAMPED_FLOAT_TO_UBYTE(c[1], ctx->Fog.Color[1]);
   UNCLAMPED_FLOAT_TO_UBYTE(c[2], ctx->Fog.Color[2]);
   lmesa->fog_color = LYNX3D_PACK8888(0, c[0], c[1], c[2]);

   /* Alpha test (0720), reference in DPR9C [15:8] beside the morph alpha */
   if (q->cmd2 && ctx->Color.AlphaEnabled)
      cmd2 |= LYNX3D_CMD2_ALPHA(lynx3d_afunc(ctx->Color.AlphaFunc));
   else if (q->cmd2 && (ctx->Color.BlendEnabled & 1) && !q->blend)
      cmd2 |= LYNX3D_CMD2_ALPHA(lynx3d_afunc(GL_GEQUAL));
   UNCLAMPED_FLOAT_TO_UBYTE(c[3], ctx->Color.AlphaEnabled ? ctx->Color.AlphaRef : 0.5f);
   lmesa->alpha_ref = ((uint32_t) c[3] << 8) | lmesa->morph;

   lmesa->cmd0 = cmd0;
   lmesa->cmd1 = cmd1;
   lmesa->cmd2 = cmd2;

   /* Culled on the CPU: by the sign of the y down window area */
   lmesa->cull_pos = lmesa->cull_neg = false;
   if (ctx->Polygon.CullFlag) {
      const bool front_cw = _mesa_polygon_get_front_bit(ctx);
      const bool cull_front = ctx->Polygon.CullFaceMode != GL_BACK;
      const bool cull_back = ctx->Polygon.CullFaceMode != GL_FRONT;

      /* area > 0 is clockwise in GL's y up window space */
      lmesa->cull_pos = front_cw ? cull_front : cull_back;
      lmesa->cull_neg = front_cw ? cull_back : cull_front;
   }
   lmesa->line_width = CLAMP(ctx->Line.Width, ctx->Const.MinLineWidth,
                             ctx->Const.MaxLineWidth);
   lmesa->point_size = CLAMP(ctx->Point.Size, ctx->Const.MinPointSize,
                             ctx->Const.MaxPointSize);

   lmesa->dirty |= LYNX3D_UPLOAD_ALL;
}

/*
 * The register block of the next primitives in the vendor flush order
 * (D3D-NOTES section 2): 0720 DPR94, DPR9C, DPRA8 - DPRB0, DPRC8 -
 * DPREC; the 0820 has no DPR9C, DPRC8 and CMD2.  The texture cache is
 * flushed at every state write like the HAL does.
 */
bool
lynx3dEmitState(struct lynx3d_context *lmesa)
{
   struct lynx3d_cmdbuf *cb = &lmesa->cmdbuf;
   struct lynx3d_renderbuffer *rb = lmesa->draw_rb;
   struct lynx3d_renderbuffer *drb = lmesa->depth_rb;
   struct lynx3d_tex_obj *t = lmesa->tex;
   const bool c0720 = lmesa->screen->q.cmd2;
   const uint64_t limit = lmesa->screen->vram_avail *
                          LYNX3D_BATCH_VRAM_PERCENT / 100;
   const unsigned w = rb->base.Base.Width, h = rb->base.Base.Height;
   struct lynx3d_bo *bos[3];
   int fb, z = (int) LYNX3D_NO_BO, tex = (int) LYNX3D_NO_BO;
   unsigned n = 0;

   if (t && !lynx3dUploadTexImages(lmesa, t))
      return false;

   bos[n++] = rb->bo;
   if (drb)
      bos[n++] = drb->bo;
   if (t)
      bos[n++] = t->bo;
   if (cb->bo_size + lynx3d_cmdbuf_extra_size(cb, bos, n) > limit) {
      lynx3dFlushCmdBuf(lmesa);
      if (lynx3d_cmdbuf_extra_size(cb, bos, n) > limit) {
         fprintf(stderr, "lynx3d: render target and texture exceed video memory\n");
         return false;
      }
   }

   fb = lynx3d_cmdbuf_add_bo(cb, rb->bo, LYNX3D_SUBMIT_BO_READ | LYNX3D_SUBMIT_BO_WRITE);
   if (fb < 0)
      return false;
   if (drb && (z = lynx3d_cmdbuf_add_bo(cb, drb->bo, LYNX3D_SUBMIT_BO_READ |
                                                     LYNX3D_SUBMIT_BO_WRITE)) < 0)
      return false;
   if (t && (tex = lynx3d_cmdbuf_add_bo(cb, t->bo, LYNX3D_SUBMIT_BO_READ)) < 0)
      return false;
   /* Draws on a zero cycle cleared Z: its memory content is OPEN from here */
   if (drb && (lmesa->cmd0 & LYNX3D_CMD0_ZENABLE))
      drb->iz_pending = false;

   if (lmesa->dirty & LYNX3D_UPLOAD_REGS) {
      const uint32_t strides = (rb->pitch / 2) << 16 |
                               (drb ? drb->pitch / 2 : rb->pitch / 2);

      if (!lynx3d_cmdbuf_reserve(cb, 32))
         return false;
      if (c0720) {
         lynx3d_reg(cb, LYNX3D_REG_Z_INIT, lmesa->z_init);
         lynx3d_reg(cb, LYNX3D_REG_ALPHA_REF, lmesa->alpha_ref);
         lynx3d_regs(cb, LYNX3D_REG_CKEY_MASK, 3);
         lynx3d_out(cb, lmesa->ckey_mask);
         lynx3d_out(cb, 0);
         lynx3d_out(cb, (h - 1) << 16 | (w - 1));
         lynx3d_regs(cb, LYNX3D_REG_TEX1_BLEND, 10);
         lynx3d_out(cb, lmesa->tex_blend);
         lynx3d_cmdbuf_reloc(cb, tex, 0, LYNX3D_TEX_FLUSH);
         lynx3d_cmdbuf_reloc(cb, z, 0, 0);
         lynx3d_cmdbuf_reloc(cb, fb, 0, 0);
         lynx3d_out(cb, strides);
         lynx3d_out(cb, lmesa->cmd0);
         lynx3d_out(cb, lmesa->cmd1);
         lynx3d_out(cb, lmesa->cmd2);
         lynx3d_out(cb, 0);
         lynx3d_out(cb, lmesa->fog_color);
      } else {
         /* 0820 (sub_baa0bdd0): DC, E0, CC, EC, E8, D0, D4, D8, AC, B0 */
         lynx3d_regs(cb, LYNX3D_REG_CMD0, 2);
         lynx3d_out(cb, lmesa->cmd0);
         lynx3d_out(cb, lmesa->cmd1);
         lynx3d_regs(cb, LYNX3D_REG_TEX1_BASE, 1);
         lynx3d_cmdbuf_reloc(cb, tex, 0, LYNX3D_TEX_FLUSH);
         lynx3d_reg(cb, LYNX3D_REG_FOG_COLOR, lmesa->fog_color);
         lynx3d_reg(cb, LYNX3D_REG_CMD0 + 0xc, 0);
         lynx3d_regs(cb, LYNX3D_REG_Z_BASE, 3);
         lynx3d_cmdbuf_reloc(cb, z, 0, 0);
         lynx3d_cmdbuf_reloc(cb, fb, 0, 0);
         lynx3d_out(cb, strides);
         lynx3d_regs(cb, LYNX3D_REG_CLIP0, 2);
         lynx3d_out(cb, 0);
         lynx3d_out(cb, (h - 1) << 16 | (w - 1));
      }
   }
   if ((lmesa->dirty & LYNX3D_UPLOAD_PALETTE) && lmesa->palette_on) {
      if (!lynx3d_cmdbuf_reserve(cb, 1 + LYNX3D_PALETTE_DWORDS))
         return false;
      lynx3d_regs(cb, LYNX3D_REG_FOG_LUT, LYNX3D_PALETTE_DWORDS);
      memcpy(cb->buf + cb->used, lmesa->palette, sizeof(lmesa->palette));
      cb->used += LYNX3D_PALETTE_DWORDS;
   }

   lmesa->dirty = 0;
   return !cb->oom;
}

#define _LYNX3D_NEW_HWSTATE (_NEW_COLOR | _NEW_DEPTH | _NEW_FOG | _NEW_LIGHT | \
                             _NEW_POLYGON | _NEW_LINE | _NEW_POINT | \
                             _NEW_BUFFERS | _NEW_TEXTURE | _NEW_PROJECTION | \
                             _NEW_VIEWPORT)

void
lynx3dValidateState(struct gl_context *ctx)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);
   const GLuint new_state = lmesa->NewGLState;

   if (new_state & _NEW_BUFFERS)
      lynx3dUpdateDrawBuffer(ctx);

   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT)) {
      lynx3dUpdateClipping(ctx);
      lynx3dCalcViewport(ctx);
   }

   if (new_state & (_NEW_TEXTURE | _NEW_BUFFERS))
      lynx3dUpdateTextureState(ctx);

   if (lmesa->NewGLState & _LYNX3D_NEW_HWSTATE)
      lynx3dUpdateHWState(ctx);

   if (!lmesa->Fallback)
      lynx3dChooseRenderState(ctx);

   lmesa->NewGLState = 0;
}

static void
lynx3dDDInvalidateState(struct gl_context *ctx)
{
   GLuint new_state = ctx->NewState;

   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);

   _swrast_InvalidateState(ctx, new_state);
   _swsetup_InvalidateState(ctx, new_state);
   _tnl_InvalidateState(ctx, new_state);
   LYNX3D_CONTEXT(ctx)->NewGLState |= new_state;
}

static void
lynx3dRunPipeline(struct gl_context *ctx)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);

   lynx3dPrepareRender(lmesa);
   if (lmesa->NewGLState)
      lynx3dValidateState(ctx);
   _tnl_run_pipeline(ctx);
}

void
lynx3dDDInitState(struct lynx3d_context *lmesa)
{
   lmesa->dirty = LYNX3D_UPLOAD_ALL;
   lmesa->NewGLState = ~0;
   lmesa->z_init = 0xffff;
}

void
lynx3dDDInitStateFuncs(struct gl_context *ctx)
{
   ctx->Driver.UpdateState = lynx3dDDInvalidateState;
   ctx->Driver.DrawBuffer = lynx3dDDDrawBuffer;
   ctx->Driver.ReadBuffer = lynx3dDDReadBuffer;
   ctx->Driver.RenderMode = lynx3dDDRenderMode;

   TNL_CONTEXT(ctx)->Driver.RunPipeline = lynx3dRunPipeline;
}
