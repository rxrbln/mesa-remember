/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_state.c
 * GL state to the frame state block of the 310 family.
 */

#include "sis315_context.h"
#include "sis315_glenc.h"
#include "sis315_ioctl.h"
#include "sis315_state.h"
#include "sis315_tex.h"
#include "sis315_tnl.h"
#include "sis315_tris.h"
#include "sis315_xtex.h"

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

/* Window coordinates are top-down, pixel centres at integers - 0.5 */
#define SUBPIXEL_X	(-0.5F)
#define SUBPIXEL_Y	(-0.5F)

/* Clip rectangle in top-down buffer coordinates, inclusive */
static void
sis315UpdateClipping(struct gl_context *ctx)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   const struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct sis315_frame *f = &smesa->frame;
   int x1 = fb->_Xmin, x2 = fb->_Xmax, y1 = fb->_Ymin, y2 = fb->_Ymax;

   if (_mesa_is_winsys_fbo(fb)) {
      y1 = fb->Height - fb->_Ymax;
      y2 = fb->Height - fb->_Ymin;
   }
   if (smesa->draw_rb) {
      x2 = MIN2(x2, (int) smesa->draw_rb->base.Base.Width);
      y2 = MIN2(y2, (int) smesa->draw_rb->base.Base.Height);
   }
   x1 = MAX2(x1, 0);
   y1 = MAX2(y1, 0);

   smesa->clip_empty = x1 >= x2 || y1 >= y2;
   f->clip_x0 = x1;
   f->clip_y0 = y1;
   f->clip_x1 = smesa->clip_empty ? x1 : x2 - 1;
   f->clip_y1 = smesa->clip_empty ? y1 : y2 - 1;
   smesa->dirty |= SIS315_UPLOAD_FRAME;
}

static void
sis315CalcViewport(struct gl_context *ctx)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   float scale[3], translate[3];

   _mesa_get_viewport_xform(ctx, 0, scale, translate);

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      scale[1] = -scale[1];
      translate[1] = ctx->DrawBuffer->Height - translate[1];
   }
   translate[0] += SUBPIXEL_X;
   translate[1] += SUBPIXEL_Y;

   /* Vertex Z in [0, 1] (TRACE-NOTES "Vertex data") */
   _math_matrix_viewport(&smesa->ViewportMatrix, scale, translate, 1.0);
}

static bool
sis315_rt_ok(const struct sis315_renderbuffer *rb)
{
   return rb->bo && (rb->cpp == 2 || rb->cpp == 4) && rb->pitch % 4 == 0 &&
          rb->pitch <= 0xfff * 4 &&
          rb->base.Base.Width * rb->cpp <= rb->pitch &&
          rb->base.Base.Width <= 4096 && rb->base.Base.Height <= 4096;
}

/* Hardware render target, swrast for buffers the engine can not draw to */
void
sis315UpdateDrawBuffer(struct gl_context *ctx)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct sis315_renderbuffer *rb = NULL, *drb = NULL;
   bool fallback = false;

   sis315FlushVertices(smesa);

   if (!_mesa_is_winsys_fbo(fb) || fb->_NumColorDrawBuffers != 1) {
      fallback = true;
   } else {
      switch (fb->_ColorDrawBufferIndexes[0]) {
      case BUFFER_FRONT_LEFT:
      case BUFFER_BACK_LEFT:
         rb = sis315_renderbuffer(fb->_ColorDrawBuffers[0]);
         break;
      default:
         fallback = true;
         break;
      }
   }

   if (rb && !sis315_rt_ok(rb))
      fallback = true;

   if (rb && !fallback && fb->Visual.depthBits) {
      drb = ((struct sis315_framebuffer *) fb)->depth_rb;
      if (!drb || !drb->bo || drb->pitch % 16 || drb->pitch > 0xfff * 4 ||
          (uint64_t) drb->pitch * rb->base.Base.Height > drb->bo->size)
         fallback = true;
   }

   if (fallback) {
      rb = NULL;
      drb = NULL;
   }

   smesa->draw_rb = rb;
   smesa->depth_rb = drb;
   smesa->dirty |= SIS315_UPLOAD_ALL;
   smesa->NewGLState |= _NEW_DEPTH | _NEW_COLOR;

   sis315UpdateClipping(ctx);
   sis315CalcViewport(ctx);

   FALLBACK(smesa, SIS315_FALLBACK_DRAW_BUFFER, fallback);
}

static void
sis315DDDrawBuffer(struct gl_context *ctx)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   __DRIcontext *driContext = smesa->driContext;

   if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer) &&
       driContext->driDrawablePriv)
      sis315_update_renderbuffers(driContext, driContext->driDrawablePriv);

   sis315UpdateDrawBuffer(ctx);
}

static void
sis315DDReadBuffer(struct gl_context *ctx, GLenum mode)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   __DRIcontext *driContext = smesa->driContext;

   if (_mesa_is_front_buffer_reading(ctx->ReadBuffer) &&
       driContext->driReadablePriv)
      sis315_update_renderbuffers(driContext, driContext->driReadablePriv);
}

static void
sis315DDRenderMode(struct gl_context *ctx, GLenum mode)
{
   FALLBACK(SIS315_CONTEXT(ctx), SIS315_FALLBACK_RENDERMODE, mode != GL_RENDER);
}

/* Colour write mask in frame buffer format (TRACE-NOTES 0x8b24) */
static uint32_t
sis315_cmask(const struct sis315_context *smesa, unsigned mask, bool alpha)
{
   const bool c565 = smesa->draw_rb && smesa->draw_rb->cpp == 2;

   if (!alpha)
      mask |= 0x8;
   if ((mask & 0xf) == 0xf)
      return 0xffffffff;
   if (c565)
      return ((mask & 1) ? 0xf800 : 0) | ((mask & 2) ? 0x07e0 : 0) |
             ((mask & 4) ? 0x001f : 0);
   return ((mask & 1) ? 0x00ff0000 : 0) | ((mask & 2) ? 0x0000ff00 : 0) |
          ((mask & 4) ? 0x000000ff : 0) | ((mask & 8) ? 0xff000000 : 0);
}

/* Recomputes the frame state block from the GL state */
static void
sis315UpdateHWState(struct gl_context *ctx)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   const struct sis315_chip *chip = smesa->chip;
   struct sis315_frame *f = &smesa->frame;
   const unsigned cpp = smesa->draw_rb ? smesa->draw_rb->cpp : 2;
   const bool z24 = smesa->zfmt == SIS315_Z24S8 && smesa->depth_rb;
   const bool stencil = z24 && _mesa_stencil_is_enabled(ctx);
   const bool depth = ctx->Depth.Test && smesa->depth_rb;
   const bool zwrite = depth && ctx->Depth.Mask;
   bool blend_fallback = false;
   uint32_t en0, en1;
   GLubyte c[3];

   en0 = sis315_en0_base(chip, cpp, ctx->Color.DitherFlag);
   en1 = sis315_en1_base(chip);

   /* Alpha test, the reference truncated like the ICD */
   f->alpha_test = ctx->Color.AlphaEnabled;
   f->alpha = (sis315_func(ctx->Color.AlphaFunc) << 24) |
              ((uint32_t) (CLAMP(ctx->Color.AlphaRef, 0.0f, 1.0f) * 255.0f) << 16);
   if (f->alpha_test)
      en0 |= SIS315_EN0_ALPHA_TEST;

   /* Blending, logic op overrides it */
   f->blend_en = false;
   f->rop = SIS315_ROP_COPY;
   if (ctx->Color.ColorLogicOpEnabled) {
      f->rop = sis315_rop(ctx->Color.LogicOp);
   } else if (ctx->Color.BlendEnabled & 1) {
      const uint32_t src = sis315_blend_src(ctx->Color.Blend[0].SrcRGB);
      const uint32_t dst = sis315_blend_dst(ctx->Color.Blend[0].DstRGB);
      const uint32_t eq = sis315_blend_eq(chip, ctx->Color.Blend[0].EquationRGB);
      /* No blend constant register is proven (3D-NOTES "Blend constant") */
      const bool constant = sis315_blend_constant(ctx->Color.Blend[0].SrcRGB) ||
                            sis315_blend_constant(ctx->Color.Blend[0].DstRGB);
      GLubyte bc[4];

      if (src == ~0u || dst == ~0u || eq == ~0u ||
          (constant && !(SIS315_DEBUG & DEBUG_BLEND_COLOR)) ||
          ctx->Color.Blend[0].SrcRGB != ctx->Color.Blend[0].SrcA ||
          ctx->Color.Blend[0].DstRGB != ctx->Color.Blend[0].DstA ||
          ctx->Color.Blend[0].EquationRGB != ctx->Color.Blend[0].EquationA) {
         blend_fallback = true;
      } else {
         f->blend = sis315_blend_word(eq, src, dst);
         f->blend_color = 0;
         if (constant) {
            UNCLAMPED_FLOAT_TO_UBYTE(bc[0], ctx->Color.BlendColor[0]);
            UNCLAMPED_FLOAT_TO_UBYTE(bc[1], ctx->Color.BlendColor[1]);
            UNCLAMPED_FLOAT_TO_UBYTE(bc[2], ctx->Color.BlendColor[2]);
            UNCLAMPED_FLOAT_TO_UBYTE(bc[3], ctx->Color.BlendColor[3]);
            f->blend_color = sis315_blend_color_word(bc);
         }
         f->blend_en = true;
         en0 |= SIS315_EN0_BLEND;
      }
   }
   FALLBACK(smesa, SIS315_FALLBACK_BLEND, blend_fallback);

   f->cmask = sis315_cmask(smesa, GET_COLORMASK(ctx->Color.ColorMask, 0),
                           ctx->DrawBuffer->Visual.alphaBits);
   if (f->cmask != 0xffffffff)
      en1 |= SIS315_EN1_CMASK;

   /* Depth: test off keeps func 3 (TRACED) */
   f->zset = 0xf0000000 | ((depth ? sis315_func(ctx->Depth.Func) : 3) << 16) |
             sis315_zset_format(chip, smesa->zfmt);
   if (depth)
      en0 |= SIS315_EN0_Z_TEST;
   if (zwrite || stencil)
      en0 |= SIS315_EN0_Z_WRITE;

   /* Depth writes keep the interleaved stencil like the ICD's Z clear */
   f->cz_zwrite = zwrite;
   f->zmask = 0xffffffff;
   f->stencil_en = stencil;
   if (stencil) {
      const unsigned wm = ctx->Stencil.WriteMask[0] & 0xff;

      f->zmask = (zwrite ? 0x00ffffff : 0) | (wm << 24);
      f->stencil = sis315_stencil_word(ctx->Stencil.Function[0],
                                       _mesa_get_stencil_ref(ctx, 0),
                                       ctx->Stencil.ValueMask[0]);
      f->stencil_op = sis315_stencil_op_word(ctx->Stencil.FailFunc[0],
                                             ctx->Stencil.ZFailFunc[0],
                                             ctx->Stencil.ZPassFunc[0], wm);
      en0 |= SIS315_EN0_STENCIL;
      en1 |= SIS315_EN1_ZMASK;
   } else if (z24 && zwrite) {
      f->zmask = 0x00ffffff;
      en1 |= SIS315_EN1_ZMASK;
   }
   FALLBACK(smesa, SIS315_FALLBACK_STENCIL,
            _mesa_stencil_is_enabled(ctx) && !stencil);

   /* Fog factors per vertex, colour in 0x8b3c (TRACED mode 4) */
   f->fog_en = ctx->Fog.Enabled;
   UNCLAMPED_FLOAT_TO_UBYTE(c[0], ctx->Fog.Color[0]);
   UNCLAMPED_FLOAT_TO_UBYTE(c[1], ctx->Fog.Color[1]);
   UNCLAMPED_FLOAT_TO_UBYTE(c[2], ctx->Fog.Color[2]);
   f->fog = (SIS315_FOG_VERTEX << 24) | (c[0] << 16) | (c[1] << 8) | c[2];
   f->fog_p0 = 0;
   f->fog_p1 = 0;
   f->fog_density = 0;
   if (f->fog_en)
      en0 |= SIS315_EN0_FOG;

   if (_mesa_need_secondary_color(ctx))
      en1 |= SIS315_EN1_SPECULAR;

   /* Texture stages from sis315UpdateTextureState */
   if (smesa->nstages) {
      en0 |= SIS315_EN0_TEX_A | SIS315_EN0_TEX_B |
             SIS315_EN0_STAGES(smesa->nstages);
      en1 |= SIS315_EN1_TEXTURE;
   }

   f->en0 = en0;
   f->en1 = en1;

   /* Culled on the CPU, the hardware bits stay off (see sis315_tris.c) */
   smesa->flat_shade = ctx->Light.ShadeModel == GL_FLAT;
   smesa->cull_bit = false;
   smesa->cull_mask = 0;
   if (ctx->Polygon.CullFlag)
      smesa->cull_mask = ctx->Polygon.CullFaceMode == GL_FRONT ? 1 :
                         ctx->Polygon.CullFaceMode == GL_BACK ? 2 : 3;
   smesa->front_bit = _mesa_polygon_get_front_bit(ctx);
   smesa->line_width = CLAMP(ctx->Line.Width, ctx->Const.MinLineWidth,
                             ctx->Const.MaxLineWidth);
   smesa->point_size = CLAMP(ctx->Point.Size, ctx->Const.MinPointSize,
                             ctx->Const.MaxPointSize);
   smesa->wide_lines = smesa->line_width != 1.0F;
   smesa->wide_points = smesa->point_size != 1.0F;

   smesa->dirty |= SIS315_UPLOAD_FRAME;
}

/* Render target and depth buffer of the frame block in this submission */
bool
sis315SetupTargets(struct sis315_context *smesa, struct sis315_frame *f)
{
   struct sis315_cmdbuf *cb = &smesa->cmdbuf;
   struct sis315_renderbuffer *rb = smesa->draw_rb;
   struct sis315_renderbuffer *drb = smesa->depth_rb;
   int bo;

   bo = sis315_cmdbuf_add_bo(cb, rb->bo, SIS315_SUBMIT_BO_READ |
                             SIS315_SUBMIT_BO_WRITE);
   if (bo < 0)
      return false;
   memset(&f->color, 0, sizeof(f->color));
   f->color.bo = bo;
   f->color.pitch = rb->pitch;
   f->color.width = rb->base.Base.Width;
   f->color.height = rb->base.Base.Height;
   f->color.cpp = rb->cpp;

   f->has_depth = drb != NULL;
   f->zfmt = drb ? smesa->zfmt : SIS315_Z_NONE;
   f->z_swizzle = drb ? smesa->z_swizzle : 0;
   memset(&f->depth, 0, sizeof(f->depth));
   if (drb) {
      bo = sis315_cmdbuf_add_bo(cb, drb->bo, SIS315_SUBMIT_BO_READ |
                                SIS315_SUBMIT_BO_WRITE);
      if (bo < 0)
         return false;
      f->depth.bo = bo;
      f->depth.pitch = drb->pitch;
      f->depth.width = rb->base.Base.Width;
      f->depth.height = rb->base.Base.Height;
      f->depth.cpp = drb->cpp;
   }

   f->cz = drb && smesa->coarse_z && drb->cz_bo &&
           drb->cz_state == SIS315_CZ_VALID;
   if (f->cz) {
      bo = sis315_cmdbuf_add_bo(cb, drb->cz_bo, SIS315_SUBMIT_BO_READ |
                                SIS315_SUBMIT_BO_WRITE);
      if (bo < 0)
         return false;
      f->cz_bo = bo;
      f->cz_pitch = drb->cz_pitch;
      f->cz_grid = drb->cz_clear << 16 | drb->cz_grid;
      f->cz_zword = drb->cz_zword;
   }
   return true;
}

/* Texture stages in use, the others at the scratch page for the kernel */
static bool
sis315EmitTextures(struct sis315_context *smesa)
{
   struct sis315_stream *s = &smesa->cmdbuf.s;
   unsigned i;

   for (i = 0; i < smesa->nstages; i++) {
      struct sis315_texunit *t = &smesa->texunit[i];
      int bo = sis315_cmdbuf_add_bo(&smesa->cmdbuf, smesa->tex[i]->bo,
                                    SIS315_SUBMIT_BO_READ);

      if (bo < 0)
         return false;
      t->bo = bo;
      sis315_emit_texunit(s, smesa->chip, i, smesa->nstages, t);
   }
   for (; i < SIS315_TEX_STAGES; i++) {
      sis315_reg(s, SIS315_REG_TEX_STAGE(i) + SIS315_TEX_CTL, 0x00030000);
      sis315_reg(s, SIS315_REG_TEX_STAGE(i) + SIS315_TEX_SIZE, 0);
      sis315_emit_texunit_unused(s, i);
   }
   sis315_emit_texenv(s, smesa->chip, smesa->nstages, smesa->env_color,
                      smesa->comb_color, smesa->comb_alpha);
   return true;
}

/*
 * State for the next primitive of ndw dwords: the batch is submitted
 * first when the buffers or the stream would not fit.  Returns false when
 * nothing can be drawn (empty scissor, buffers beyond video memory).
 */
bool
sis315EmitState(struct sis315_context *smesa, unsigned ndw)
{
   struct sis315_bo *bos[4 + SIS315_MAX_TEXTURES], *xbo;
   unsigned nr_bos = 0, i;

   if (smesa->clip_empty)
      return false;

   /* A bitmap left its stage 0 and enables in the engine */
   if (smesa->bitmap_regs) {
      smesa->dirty |= SIS315_UPLOAD_ALL;
      smesa->bitmap_regs = false;
   }

   bos[nr_bos++] = smesa->draw_rb->bo;
   if (smesa->depth_rb)
      bos[nr_bos++] = smesa->depth_rb->bo;
   if (smesa->depth_rb && smesa->depth_rb->cz_bo)
      bos[nr_bos++] = smesa->depth_rb->cz_bo;
   for (i = 0; i < smesa->nstages; i++)
      bos[nr_bos++] = smesa->tex[i]->bo;
   if ((xbo = sis315XtexBo(smesa)))
      bos[nr_bos++] = xbo;

   if (!sis315BeginBatch(smesa, bos, nr_bos, 400 + ndw)) {
      fprintf(stderr, "sis315: render target and textures exceed video memory\n");
      return false;
   }

   if (smesa->dirty & SIS315_UPLOAD_FRAME) {
      if (!sis315SetupTargets(smesa, &smesa->frame))
         return false;
      sis315_emit_frame(&smesa->cmdbuf.s, smesa->chip, &smesa->frame);
      smesa->frame_emits++;
      if (smesa->frame.stencil_en)
         smesa->depth_rb->stencil_uniform = false;
   }
   if ((smesa->dirty & SIS315_UPLOAD_TEX) && smesa->nstages &&
       !sis315EmitTextures(smesa))
      return false;
   if ((smesa->dirty & SIS315_UPLOAD_TEX) && !sis315XtexEmit(smesa))
      return false;

   smesa->dirty = 0;
   return !smesa->cmdbuf.s.oom;
}

#define _SIS315_NEW_HWSTATE (_NEW_COLOR | _NEW_DEPTH | _NEW_STENCIL | \
                             _NEW_FOG | _NEW_LIGHT | _NEW_POLYGON | \
                             _NEW_LINE | _NEW_POINT | _NEW_BUFFERS | \
                             _NEW_TEXTURE)

void
sis315ValidateState(struct gl_context *ctx)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   const GLuint new_state = smesa->NewGLState;

   sis315FlushVertices(smesa);

   if (new_state & _NEW_BUFFERS)
      sis315UpdateDrawBuffer(ctx);

   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT)) {
      sis315UpdateClipping(ctx);
      sis315CalcViewport(ctx);
   }

   if (new_state & _NEW_TEXTURE)
      sis315UpdateTextureState(ctx);

   if (smesa->NewGLState & _SIS315_NEW_HWSTATE)
      sis315UpdateHWState(ctx);
   sis315XtexValidate(ctx, smesa->NewGLState,
                      smesa->NewGLState & _SIS315_NEW_HWSTATE);

   if (!smesa->Fallback)
      sis315ChooseRenderState(ctx);

   sis315TnlValidate(ctx, smesa->NewGLState);
   smesa->NewGLState = 0;
}

static void
sis315DDInvalidateState(struct gl_context *ctx)
{
   GLuint new_state = ctx->NewState;

   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);

   _swrast_InvalidateState(ctx, new_state);
   _swsetup_InvalidateState(ctx, new_state);
   _tnl_InvalidateState(ctx, new_state);
   /* Current values are no register state, except for T&L colour material */
   if (!ctx->Light.Enabled || !ctx->Light.ColorMaterialEnabled)
      new_state &= ~_NEW_CURRENT_ATTRIB;
   SIS315_CONTEXT(ctx)->NewGLState |= new_state;
}

static void
sis315RunPipeline(struct gl_context *ctx)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);

   sis315PrepareRender(smesa);
   if (smesa->NewGLState)
      sis315ValidateState(ctx);
   _tnl_run_pipeline(ctx);
}

void
sis315DDInitState(struct sis315_context *smesa)
{
   struct gl_context *ctx = &smesa->glCtx;

   /* Polygon offset units: E7 M17 float Z resolves 2^-18 below 1.0 */
   smesa->zfmt = ctx->Visual.depthBits == 24 ? SIS315_Z24S8 :
                 ctx->Visual.depthBits == 16 ? SIS315_Z16 : SIS315_Z_NONE;
   smesa->depth_scale = smesa->zfmt == SIS315_Z24S8 ? 64.0f : 1.0f;

   smesa->tmu_source[0] = 0;
   smesa->tmu_source[1] = 1;
   smesa->hw_prim = SIS315_PRIM_TRIANGLES;
   smesa->dirty = SIS315_UPLOAD_ALL;
   smesa->NewGLState = ~0;
}

void
sis315DDInitStateFuncs(struct gl_context *ctx)
{
   ctx->Driver.UpdateState = sis315DDInvalidateState;
   ctx->Driver.DrawBuffer = sis315DDDrawBuffer;
   ctx->Driver.ReadBuffer = sis315DDReadBuffer;
   ctx->Driver.RenderMode = sis315DDRenderMode;

   TNL_CONTEXT(ctx)->Driver.RunPipeline = sis315RunPipeline;
}
