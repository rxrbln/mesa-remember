/*
 * Copyright 2026 René Rebe <rene@exactco.de>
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
 * \file impact_state.c
 * GL state to GE tokens.  The GE takes GL-level state (3D command
 * reference §4.2-§4.5): every atom re-emits its group from the Mesa state
 * when the group changed.  Eye-space quantities (light positions, clip and
 * texgen eye planes) are sent with an identity modelview, so the GE holds
 * the values Mesa already transformed; the modelview atom runs last.
 */

#include "main/framebuffer.h"
#include "main/state.h"
#include "main/macros.h"
#include "math/m_matrix.h"
#include "math/m_xform.h"
#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"

#include <strings.h>

#include "impact_context.h"

static void
op_f(struct impact_cmdbuf *cb, unsigned op, float a)
{
   impact_op1(cb, op, impact_fui(a));
}

/* (index, value) floats after an integer first word */
static void
op_if(struct impact_cmdbuf *cb, unsigned op, uint32_t i, unsigned n,
      const float *v)
{
   uint32_t w[5];
   unsigned k;

   w[0] = i;
   for (k = 0; k < n; k++)
      w[1 + k] = impact_fui(v[k]);
   impact_opv(cb, op, n + 1, w);
}

/* Eye-space light, clip and texgen words under an identity GE modelview: the
 * matrix atom (after these atoms) loads the real one again, whatever it sent
 * before (irixemu geom scenes 2/3: a skipped reload drew with identity [T])
 */
static void
load_identity_modelview(struct impact_context *imp)
{
   impact_op1(&imp->cmd, IMP_OP_MATRIX_MODE, GL_MODELVIEW);
   impact_op0(&imp->cmd, IMP_OP_LOAD_IDENTITY);
   imp->mat_mode = GL_MODELVIEW;
   imp->mat_valid[2] = false;
   /* the matrix atom's last words no longer hold on the GE, also when it
    * was dirty before this atom (emit_atom clobbers only newly dirty ones)
    */
   imp->atom_cache[ffs(IMPACT_ST_MATRIX) - 1].ok = false;
   imp->dirty |= IMPACT_ST_MATRIX;
}

/* Viewport 0x3310 x y w h (window coordinates), DepthRange 0x4808 [T] */
static void
emit_viewport(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;
   const struct gl_viewport_attrib *v = &ctx->ViewportArray[0];
   const uint32_t vp[4] = {
      (uint32_t)(int) v->X, (uint32_t)(int) v->Y,
      (uint32_t)(int) v->Width, (uint32_t)(int) v->Height
   };
   const float dr[2] = { v->Near, v->Far };

   impact_opv(&imp->cmd, IMP_OP_VIEWPORT, 4, vp);
   impact_opf(&imp->cmd, IMP_OP_DEPTH_RANGE, 2, dr);
}

/* Scissor 0x3910 x, w-1, y, h-1 and enable 0x6e04 [T]; an empty box as
 * w-1 / h-1 = 0xffffffff: the GE clips CopyPixels by it [T: pgscissor
 * sc-copy-empty]
 */
static void
emit_scissor(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;
   const struct gl_scissor_rect *s = &ctx->Scissor.ScissorArray[0];
   const uint32_t box[4] = {
      s->X, (uint32_t) s->Width - 1, s->Y, (uint32_t) s->Height - 1
   };

   impact_opv(&imp->cmd, IMP_OP_SCISSOR, 4, box);
   impact_op1(&imp->cmd, IMP_OP_SCISSOR_ENABLE, ctx->Scissor.EnableFlags & 1);
}

static void
emit_depth(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;
   const bool has_depth = ctx->DrawBuffer && ctx->DrawBuffer->Visual.depthBits;

   impact_op1(&imp->cmd, IMP_OP_DEPTH_ENABLE, ctx->Depth.Test && has_depth);
   impact_op1(&imp->cmd, IMP_OP_DEPTH_FUNC, ctx->Depth.Func - GL_NEVER);
   impact_op1(&imp->cmd, IMP_OP_DEPTH_MASK, ctx->Depth.Mask);
}

/* StencilOp codes KEEP 0, REPLACE 2, INCR 3 [T]; ZERO 1, DECR 4, INVERT 5
 * [S]; the GL 1.4 wrapping ops (EXT_stencil_wrap, always on in Mesa) have no
 * code (libGLcore: GL_INVALID_ENUM [T]) and go to swrast
 */
static uint32_t
stencil_op(GLenum op)
{
   switch (op) {
   case GL_ZERO: return 1;
   case GL_REPLACE: return 2;
   case GL_INCR:
   case GL_INCR_WRAP: return 3;
   case GL_DECR:
   case GL_DECR_WRAP: return 4;
   case GL_INVERT: return 5;
   default: return 0;
   }
}

static void
emit_stencil(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;
   const bool has_stencil = ctx->DrawBuffer &&
                            ctx->DrawBuffer->Visual.stencilBits;
   const uint32_t func[3] = {
      ctx->Stencil.Function[0] - GL_NEVER,
      (uint32_t) ctx->Stencil.Ref[0], ctx->Stencil.ValueMask[0] & 0xff
   };
   const uint32_t ops[3] = {
      stencil_op(ctx->Stencil.FailFunc[0]),
      stencil_op(ctx->Stencil.ZFailFunc[0]),
      stencil_op(ctx->Stencil.ZPassFunc[0])
   };

   impact_op1(&imp->cmd, IMP_OP_STENCIL_ENABLE,
              ctx->Stencil.Enabled && has_stencil);
   impact_opv(&imp->cmd, IMP_OP_STENCIL_FUNC, 3, func);
   impact_opv(&imp->cmd, IMP_OP_STENCIL_OP, 3, ops);
   /* the raw mask as libGLcore sends it (glStencilMask(~0u): 0xffffffff [T]) */
   impact_op1(&imp->cmd, IMP_OP_STENCIL_MASK, ctx->Stencil.WriteMask[0]);
}

/* Alpha test, blend (raw enums), logic op, dither (enable value 3), mask */
static void
emit_color(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;
   const uint32_t alpha[2] = {
      ctx->Color.AlphaFunc - GL_NEVER,
      (uint32_t) lroundf(CLAMP(ctx->Color.AlphaRef, 0.0f, 1.0f) * 4095.0f)
   };
   const uint32_t blend[2] = {
      ctx->Color.Blend[0].SrcRGB, ctx->Color.Blend[0].DstRGB
   };

   impact_op1(&imp->cmd, IMP_OP_ALPHA_ENABLE, ctx->Color.AlphaEnabled);
   impact_opv(&imp->cmd, IMP_OP_ALPHA_FUNC, 2, alpha);
   impact_op1(&imp->cmd, IMP_OP_BLEND_ENABLE, ctx->Color.BlendEnabled & 1);
   impact_opv(&imp->cmd, IMP_OP_BLEND_FUNC, 2, blend);
   impact_op1(&imp->cmd, IMP_OP_BLEND_EQUATION,
              ctx->Color.Blend[0].EquationRGB);
   impact_opf(&imp->cmd, IMP_OP_BLEND_COLOR, 4, ctx->Color.BlendColor);
   impact_op1(&imp->cmd, IMP_OP_LOGIC_OP_ENABLE, ctx->Color.ColorLogicOpEnabled);
   impact_op1(&imp->cmd, IMP_OP_LOGIC_OP, ctx->Color.LogicOp - GL_CLEAR);
   impact_op1(&imp->cmd, IMP_OP_DITHER_ENABLE, ctx->Color.DitherFlag ? 3 : 0);
   impact_op1(&imp->cmd, IMP_OP_COLOR_MASK,
              GET_COLORMASK(ctx->Color.ColorMask, 0));
}

static void
emit_fog(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;
   struct impact_cmdbuf *cb = &imp->cmd;

   impact_op1(cb, IMP_OP_FOG_MODE, ctx->Fog.Mode);
   op_f(cb, IMP_OP_FOG_DENSITY, ctx->Fog.Density);
   op_f(cb, IMP_OP_FOG_START, ctx->Fog.Start);
   op_f(cb, IMP_OP_FOG_END, ctx->Fog.End);
   impact_opf(cb, IMP_OP_FOG_COLOR, 4, ctx->Fog.Color);
   impact_op1(cb, IMP_OP_FOG_ENABLE, ctx->Fog.Enabled);
}

/* Lights, light model, colour material, shade model (§4.4) */
/* ShadeModel 0x4704 alone, as libGLcore: glxgears switches it inside each gear */
static void
emit_shade(struct impact_context *imp)
{
   impact_op1(&imp->cmd, IMP_OP_SHADE_MODEL, imp->glCtx.Light.ShadeModel);
}

static void
emit_light(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;
   struct impact_cmdbuf *cb = &imp->cmd;
   const bool hw = imp->tcl_mode == IMPACT_TCL_HW;
   unsigned i;

   if (!hw || !ctx->Light.Enabled || imp->tex_replace_white) {
      impact_op0(cb, IMP_OP_LIGHTING_OFF);
      return;
   }

   load_identity_modelview(imp);
   for (i = 0; i < ctx->Const.MaxLights; i++) {
      const struct gl_light_uniforms *l = &ctx->Light.LightSource[i];
      const float att[5] = {
         l->SpotExponent, l->SpotCutoff, l->ConstantAttenuation,
         l->LinearAttenuation, l->QuadraticAttenuation
      };
      unsigned k;

      if (!ctx->Light.Light[i].Enabled) {
         impact_op1(cb, IMP_OP_LIGHT_DISABLE, i);
         continue;
      }
      impact_op1(cb, IMP_OP_LIGHT_ENABLE, i);
      op_if(cb, IMP_OP_LIGHT_AMBIENT, i, 4, l->Ambient);
      op_if(cb, IMP_OP_LIGHT_DIFFUSE, i, 4, l->Diffuse);
      op_if(cb, IMP_OP_LIGHT_SPECULAR, i, 4, l->Specular);
      op_if(cb, IMP_OP_LIGHT_POSITION, i, 4, l->EyePosition);
      op_if(cb, IMP_OP_LIGHT_SPOT_DIR, i, 3, l->SpotDirection);
      for (k = 0; k < 5; k++)
         op_if(cb, IMP_OP_LIGHT_SPOT_EXP + k, i, 1, &att[k]);
   }
   imp->dirty |= IMPACT_ST_MATRIX;

   impact_opf(cb, IMP_OP_LIGHT_MODEL_AMBIENT, 3, ctx->Light.Model.Ambient);
   impact_op1(cb, IMP_OP_LIGHT_MODEL_LOCAL, ctx->Light.Model.LocalViewer);
   impact_op1(cb, IMP_OP_LIGHT_MODEL_TWO_SIDE, ctx->Light.Model.TwoSide);

   switch (ctx->Light.ColorMaterialFace) {
   case GL_FRONT:
      impact_op1(cb, IMP_OP_COLOR_MATERIAL_FRONT, ctx->Light.ColorMaterialMode);
      break;
   case GL_BACK:
      impact_op1(cb, IMP_OP_COLOR_MATERIAL_BACK, ctx->Light.ColorMaterialMode);
      break;
   default:
      impact_op1(cb, IMP_OP_COLOR_MATERIAL_BOTH, ctx->Light.ColorMaterialMode);
      break;
   }
   impact_op0(cb, ctx->Light.ColorMaterialEnabled ? IMP_OP_COLOR_MATERIAL_ON :
                                                    IMP_OP_COLOR_MATERIAL_OFF);
   impact_op0(cb, IMP_OP_LIGHTING_ON);
   imp->dirty |= IMPACT_ST_MATERIAL;
}

/* Material 0x1118 face pname v0..v3 (scalar: v,0,0,0) [T]; equal front and
 * back values go as FRONT_AND_BACK (traced), different ones per face
 */
static void
emit_material(struct impact_context *imp)
{
   static const struct { GLenum pname; unsigned attr, n; } mats[] = {
      { GL_AMBIENT, MAT_ATTRIB_FRONT_AMBIENT, 4 },
      { GL_DIFFUSE, MAT_ATTRIB_FRONT_DIFFUSE, 4 },
      { GL_SPECULAR, MAT_ATTRIB_FRONT_SPECULAR, 4 },
      { GL_EMISSION, MAT_ATTRIB_FRONT_EMISSION, 4 },
      { GL_SHININESS, MAT_ATTRIB_FRONT_SHININESS, 1 },
   };
   struct gl_context *ctx = &imp->glCtx;
   GLfloat (*m)[4] = ctx->Light.Material.Attrib;
   const bool all = !imp->atom_cache[ffs(IMPACT_ST_MATERIAL) - 1].ok;
   unsigned i;

   if (imp->tcl_mode != IMPACT_TCL_HW || !ctx->Light.Enabled ||
       imp->tex_replace_white)
      return;

   /* AMBIENT and DIFFUSE equal on a face: one AMBIENT_AND_DIFFUSE packet [T: libGLcore's
    * glMaterialfv(FRONT, AMBIENT_AND_DIFFUSE) packet] */
   for (i = 0; i < 2; i++) {
      const GLfloat *amb = m[MAT_ATTRIB_FRONT_AMBIENT + i], *dif = m[MAT_ATTRIB_FRONT_DIFFUSE + i];
      const bool na = all || memcmp(imp->matl_sent[i][0], amb, 4 * sizeof(GLfloat));
      const bool nd = all || memcmp(imp->matl_sent[i][1], dif, 4 * sizeof(GLfloat));
      const GLfloat *oamb = m[MAT_ATTRIB_FRONT_AMBIENT + !i], *odif = m[MAT_ATTRIB_FRONT_DIFFUSE + !i];
      uint32_t w[6] = { i ? GL_BACK : GL_FRONT, GL_AMBIENT_AND_DIFFUSE, 0, 0, 0, 0 };
      unsigned k;

      if ((!na && !nd) || memcmp(amb, dif, 4 * sizeof(GLfloat)))
         continue;
      /* both faces equal and both new: one FRONT_AND_BACK packet, the back face then done */
      if (!i && !memcmp(amb, oamb, 4 * sizeof(GLfloat)) && !memcmp(oamb, odif, 4 * sizeof(GLfloat)) &&
          (all || memcmp(imp->matl_sent[1][0], oamb, 4 * sizeof(GLfloat)) ||
           memcmp(imp->matl_sent[1][1], odif, 4 * sizeof(GLfloat)))) {
         w[0] = GL_FRONT_AND_BACK;
         memcpy(imp->matl_sent[1][0], oamb, 4 * sizeof(GLfloat));
         memcpy(imp->matl_sent[1][1], odif, 4 * sizeof(GLfloat));
      }
      for (k = 0; k < 4; k++)
         w[2 + k] = impact_fui(amb[k]);
      impact_opv(&imp->cmd, IMP_OP_MATERIAL, 6, w);
      memcpy(imp->matl_sent[i][0], amb, 4 * sizeof(GLfloat));
      memcpy(imp->matl_sent[i][1], dif, 4 * sizeof(GLfloat));
   }

   /* the faces' values the GE does not hold yet, one packet when equal */
   for (i = 0; i < ARRAY_SIZE(mats); i++) {
      const unsigned f = mats[i].attr, b = f + 1, sz = mats[i].n * sizeof(GLfloat);
      const bool nf = all || memcmp(imp->matl_sent[0][i], m[f], sz);
      const bool nb = all || memcmp(imp->matl_sent[1][i], m[b], sz);
      uint32_t w[6] = { GL_FRONT_AND_BACK, mats[i].pname, 0, 0, 0, 0 };
      unsigned k;

      memcpy(imp->matl_sent[0][i], m[f], sz);
      memcpy(imp->matl_sent[1][i], m[b], sz);
      if (!nf && !nb)
         continue;
      for (k = 0; k < mats[i].n; k++)
         w[2 + k] = impact_fui(m[f][k]);
      if (memcmp(m[f], m[b], sz) == 0) {
         impact_opv(&imp->cmd, IMP_OP_MATERIAL, 6, w);
         continue;
      }
      w[0] = GL_FRONT;
      if (nf)
         impact_opv(&imp->cmd, IMP_OP_MATERIAL, 6, w);
      w[0] = GL_BACK;
      for (k = 0; k < mats[i].n; k++)
         w[2 + k] = impact_fui(m[b][k]);
      if (nb)
         impact_opv(&imp->cmd, IMP_OP_MATERIAL, 6, w);
   }
}

/* Normalize 0xa304, user clip planes 0xa514/0xa604/0xa704 (eye space) */
static void
emit_transform(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;
   struct impact_cmdbuf *cb = &imp->cmd;
   unsigned i;

   impact_op1(cb, IMP_OP_NORMALIZE,
              imp->tcl_mode == IMPACT_TCL_HW && ctx->Transform.Normalize);

   load_identity_modelview(imp);
   for (i = 0; i < ctx->Const.MaxClipPlanes; i++) {
      if (ctx->Transform.ClipPlanesEnabled & (1 << i)) {
         op_if(cb, IMP_OP_CLIP_PLANE, 0x3000 + i, 4,
               ctx->Transform.EyeUserPlane[i]);
         impact_op1(cb, IMP_OP_CLIP_ENABLE, 0x3000 + i);
      } else {
         impact_op1(cb, IMP_OP_CLIP_DISABLE, 0x3000 + i);
      }
   }
   imp->dirty |= IMPACT_ST_MATRIX;
}

/* TexGen 0x5a0c {coord, TEXTURE_GEN_MODE, mode}, planes 0x5b08 + 0x5c10,
 * enable 0x7504/0x7604 TEXTURE_GEN_S + i [T]
 */
static void
emit_texgen(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;
   const struct gl_fixedfunc_texture_unit *u = &ctx->Texture.FixedFuncUnit[0];
   const struct gl_texgen *gen[4] = { &u->GenS, &u->GenT, &u->GenR, &u->GenQ };
   struct impact_cmdbuf *cb = &imp->cmd;
   bool ge_mv = false;
   unsigned i;

   load_identity_modelview(imp);
   for (i = 0; i < 4; i++) {
      const bool on = imp->tcl_mode == IMPACT_TCL_HW &&
                      (u->TexGenEnabled & (1 << i));
      const uint32_t mode[3] = { GL_S + i, GL_TEXTURE_GEN_MODE, gen[i]->Mode };

      if (!on) {
         impact_op1(cb, IMP_OP_TEXGEN_OFF, GL_TEXTURE_GEN_S + i);
         continue;
      }
      impact_opv(cb, IMP_OP_TEXGEN_MODE, 3, mode);
      if (gen[i]->Mode == GL_OBJECT_LINEAR) {
         const uint32_t sel[2] = { GL_S + i, GL_OBJECT_PLANE };

         impact_opv(cb, IMP_OP_TEXGEN_PLANE_SEL, 2, sel);
         impact_opf(cb, IMP_OP_TEXGEN_PLANE, 4, u->ObjectPlane[i]);
      } else if (gen[i]->Mode == GL_EYE_LINEAR) {
         const uint32_t sel[2] = { GL_S + i, GL_EYE_PLANE };
         GLfloat plane[4];

         /* The vendor sends the plane as given after the modelview [T
          * tg-eye-*]; whether the GE transforms it is open: by default the
          * plane Mesa transformed goes with an identity modelview (exact
          * either way), geeyeplane sends p_eye * M after M [I]
          */
         if (IMPACT_DEBUG & IMPACT_DEBUG_GE_EYEPLANE) {
            const GLmatrix *mv = ctx->ModelviewMatrixStack.Top;

            if (!ge_mv) {
               impact_op1(cb, IMP_OP_MATRIX_MODE, GL_MODELVIEW);
               impact_opf(cb, IMP_OP_LOAD_MATRIX, 16, mv->m);
               ge_mv = true;
            }
            _mesa_transform_vector(plane, u->EyePlane[i], mv->m);
         } else {
            COPY_4V(plane, u->EyePlane[i]);
         }
         impact_opv(cb, IMP_OP_TEXGEN_PLANE_SEL, 2, sel);
         impact_opf(cb, IMP_OP_TEXGEN_PLANE, 4, plane);
      }
      impact_op1(cb, IMP_OP_TEXGEN_ON, GL_TEXTURE_GEN_S + i);
   }
   imp->dirty |= IMPACT_ST_MATRIX;
}

/* the mode of the face that is not FILL, GL_FILL when both are */
static GLenum
other_mode(const struct gl_context *ctx)
{
   return ctx->Polygon.FrontMode != GL_FILL ? ctx->Polygon.FrontMode : ctx->Polygon.BackMode;
}

/*
 * The GE gives LINE and POINT mode polygons the FILL offset too [T: board
 * gl-offset-mode-probe, a LINE polygon under the FILL enable alone moved by
 * its units]: with one face FILL, the other LINE / POINT without its own
 * enable and no culling, the draw goes in two passes (the FILL faces with the
 * offset, then the others with the FILL bit off, each pass culling the other
 * kind)
 */
bool
impact_offset_face_split(const struct gl_context *ctx)
{
   const GLenum m = other_mode(ctx);

   return ctx->Polygon.OffsetFill && !ctx->Polygon.CullFlag &&
          ctx->Polygon.FrontMode != ctx->Polygon.BackMode &&
          (ctx->Polygon.FrontMode == GL_FILL || ctx->Polygon.BackMode == GL_FILL) &&
          !(m == GL_LINE ? ctx->Polygon.OffsetLine : ctx->Polygon.OffsetPoint);
}

/* a face drawn in FILL mode (not culled) */
static bool
fills(const struct gl_context *ctx)
{
   const GLenum c = ctx->Polygon.CullFlag ? ctx->Polygon.CullFaceMode : GL_NONE;

   return (ctx->Polygon.FrontMode == GL_FILL && c != GL_FRONT && c != GL_FRONT_AND_BACK) ||
          (ctx->Polygon.BackMode == GL_FILL && c != GL_BACK && c != GL_FRONT_AND_BACK);
}

/* PolygonMode 0xa808, cull, front face, offset 0xe70c f u 1.1: the third
 * float is the constant 0x3f8ccccd for every factor/units pair [T: po-*];
 * the enable mask without FILL where no face fills (impact_offset_face_split)
 */
static void
emit_polygon(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;
   struct impact_cmdbuf *cb = &imp->cmd;
   const uint32_t offset[3] = {
      impact_fui(ctx->Polygon.OffsetFactor),
      impact_fui(ctx->Polygon.OffsetUnits), 0x3f8ccccd
   };
   const GLenum fill = ctx->Polygon.FrontMode == GL_FILL ? GL_FRONT : GL_BACK;
   GLenum cull = ctx->Polygon.CullFaceMode;
   bool cull_on = ctx->Polygon.CullFlag, ofill = ctx->Polygon.OffsetFill;

   if (ctx->Polygon.FrontMode == ctx->Polygon.BackMode) {
      const uint32_t m[2] = { GL_FRONT_AND_BACK, ctx->Polygon.FrontMode };
      impact_opv(cb, IMP_OP_POLYGON_MODE, 2, m);
   } else {
      const uint32_t f[2] = { GL_FRONT, ctx->Polygon.FrontMode };
      const uint32_t b[2] = { GL_BACK, ctx->Polygon.BackMode };
      impact_opv(cb, IMP_OP_POLYGON_MODE, 2, f);
      impact_opv(cb, IMP_OP_POLYGON_MODE, 2, b);
   }
   if (imp->face_pass) {
      cull_on = true;
      cull = imp->face_pass == IMPACT_FACES_FILL ? (fill == GL_FRONT ? GL_BACK : GL_FRONT) : fill;
      ofill = imp->face_pass == IMPACT_FACES_FILL;
   } else if (!fills(ctx)) {
      ofill = false;
   }
   impact_op1(cb, IMP_OP_CULL_FACE, cull);
   impact_op1(cb, IMP_OP_FRONT_FACE, ctx->Polygon.FrontFace);
   impact_op0(cb, cull_on ? IMP_OP_CULL_ON : IMP_OP_CULL_OFF);
   impact_opv(cb, IMP_OP_POLY_OFFSET, 3, offset);
   /* enable mask 0xe804: bit 0 FILL, 1 LINE, 2 POINT [T: po-*] */
   impact_op1(cb, IMP_OP_POLY_OFFSET_ENABLE, ofill |
              ctx->Polygon.OffsetLine << 1 | ctx->Polygon.OffsetPoint << 2);
}

/* Polygon stipple: rows MSB first as the client bytes, enable resends [T] */
static void
emit_stipple(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;

   impact_op1(&imp->cmd, IMP_OP_POLY_STIPPLE_ENABLE, ctx->Polygon.StippleFlag);
   impact_opv(&imp->cmd, IMP_OP_POLY_STIPPLE, 32, ctx->PolygonStipple);
}

/* LineStipple 0x4608 factor-1, bit-reversed pattern [T] */
static void
emit_line(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;
   const uint32_t stipple[2] = {
      ctx->Line.StippleFactor - 1,
      util_bitreverse(ctx->Line.StipplePattern) >> 16
   };

   op_f(&imp->cmd, IMP_OP_LINE_WIDTH, ctx->Line.Width);
   impact_opv(&imp->cmd, IMP_OP_LINE_STIPPLE, 2, stipple);
   impact_op1(&imp->cmd, IMP_OP_LINE_STIPPLE_ENABLE, ctx->Line.StippleFlag);
   impact_op1(&imp->cmd, IMP_OP_LINE_SMOOTH, ctx->Line.SmoothFlag);
}

static void
emit_point(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;

   op_f(&imp->cmd, IMP_OP_POINT_SIZE, ctx->Point.Size);
   impact_op1(&imp->cmd, IMP_OP_POINT_SMOOTH, ctx->Point.SmoothFlag);
}

/* Matrix stack tops by LoadMatrix; Mesa keeps the stacks.  The software
 * path sends eye coordinates: identity modelview, texture matrix applied.
 */
static void
emit_matrix(struct impact_context *imp)
{
   static const GLfloat identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
   static const GLenum mode[3] = { GL_PROJECTION, GL_TEXTURE, GL_MODELVIEW };
   struct gl_context *ctx = &imp->glCtx;
   const bool hw = imp->tcl_mode == IMPACT_TCL_HW;
   const bool all = !imp->atom_cache[ffs(IMPACT_ST_MATRIX) - 1].ok;
   GLenum cur = all ? GL_NONE : imp->mat_mode;
   const GLmatrix *m[3] = {
      ctx->ProjectionMatrixStack.Top,
      hw ? ctx->TextureMatrixStack[0].Top : NULL,
      hw ? ctx->ModelviewMatrixStack.Top : NULL,
   };
   unsigned i;

   /* libGLcore sends the matrix the application changed [T]: unchanged
    * ones stay, the light position's identity modelview resends all */
   for (i = 0; i < 3; i++) {
      const GLfloat *v = m[i] ? m[i]->m : identity;

      if (!all && imp->mat_valid[i] && !memcmp(imp->mat_sent[i], v, sizeof(imp->mat_sent[i])))
         continue;
      memcpy(imp->mat_sent[i], v, sizeof(imp->mat_sent[i]));
      imp->mat_valid[i] = true;
      /* the mode only when the GE is in another one (libGLcore: per glMatrixMode) */
      if (mode[i] != cur)
         impact_op1(&imp->cmd, IMP_OP_MATRIX_MODE, mode[i]);
      cur = mode[i];
      if (m[i])
         impact_opf(&imp->cmd, IMP_OP_LOAD_MATRIX, 16, m[i]->m);
      else
         impact_op0(&imp->cmd, IMP_OP_LOAD_IDENTITY);
   }
   imp->mat_mode = cur;
}

/*
 * Buffer code of the back buffer: 4 for the 24-bit visuals' second bank
 * (DB32), 2 for the 12/16-bit visuals' second half of the pixel, 0 single
 * buffered [T: irixemu octane-mxi 0x200013 / 0x20000b, octane-si
 * 0x200009 / 0x20000b / 0x20000d]
 */
unsigned
impact_back_code(const struct gl_config *vis)
{
   if (!vis->doubleBufferMode)
      return 0;
   return vis->redBits > 5 ? 4 : 2;
}

/* 0x490c {drawn, the others (all when none), both drawn}: DB32 front {1, 4,
 * 0}, back {4, 1, 0}, both {5, 5, 1}; single front and both {1, 1, 0} [T]
 */
void
impact_draw_buffer_words(unsigned back, GLenum draw, uint32_t dw[3])
{
   const unsigned all = 1 | back;
   unsigned m;

   switch (draw) {
   case GL_FRONT:
   case GL_FRONT_LEFT:
      m = 1;
      break;
   case GL_BACK:
   case GL_BACK_LEFT:
      m = back;
      break;
   case GL_FRONT_AND_BACK:
   case GL_LEFT:
      m = all;
      break;
   default:
      m = 0;
      break;
   }
   dw[0] = m;
   dw[1] = m ? ((all & ~m) ? all & ~m : all) : 0;
   dw[2] = back && m == all;
}

/* 0x440c {back read, front read, enum}: the read code is half the draw code [T] */
void
impact_read_buffer_words(unsigned back, GLenum read, uint32_t rw[3])
{
   rw[0] = read == GL_BACK ? back / 2 : 0;
   rw[1] = read == GL_BACK ? 0 : back / 2;
   rw[2] = read;
}

/* DrawBuffer / ReadBuffer: 0xed08 {draw_sel / read_sel, the application's
 * enum} + 0x490c by the buffers it names (LEFT as FRONT_AND_BACK, *_LEFT as
 * FRONT / BACK) / 0x440c {.., FRONT or BACK} [T: piglit drawbuffer-modes]
 */
static void
emit_buffers(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;
   struct impact_cmdbuf *cb = &imp->cmd;
   struct gl_framebuffer *dfb = ctx->DrawBuffer, *rfb = ctx->ReadBuffer;
   GLenum draw = dfb ? dfb->ColorDrawBuffer[0] : GL_NONE;
   const GLenum read_enum = rfb ? rfb->ColorReadBuffer : GL_NONE;
   const GLenum read = read_enum == GL_BACK_LEFT || read_enum == GL_BACK ? GL_BACK : GL_FRONT;
   const unsigned back = impact_back_code(&ctx->Visual);
   uint32_t sel[2], dw[3], rw[3];

   impact_draw_buffer_words(back, draw, dw);
   if (!dw[0])
      draw = GL_NONE;
   sel[0] = imp->hq->draw_sel;
   sel[1] = draw;
   impact_opv(cb, IMP_OP_BUFFER_SEL, 2, sel);
   impact_opv(cb, IMP_OP_DRAW_BUFFER, 3, dw);

   impact_read_buffer_words(back, read, rw);
   sel[0] = imp->hq->read_sel;
   sel[1] = read_enum == GL_NONE ? read : read_enum;
   impact_opv(cb, IMP_OP_BUFFER_SEL, 2, sel);
   impact_opv(cb, IMP_OP_READ_BUFFER, 3, rw);
}

static void
emit_texture(struct impact_context *imp)
{
   impact_emit_texture_state(imp);
}

/* Emission order: eye-space groups before the matrices */
static const struct {
   GLbitfield atom;
   void (*emit)(struct impact_context *imp);
} atoms[] = {
   { IMPACT_ST_BUFFERS, emit_buffers },
   { IMPACT_ST_VIEWPORT, emit_viewport },
   { IMPACT_ST_SCISSOR, emit_scissor },
   { IMPACT_ST_DEPTH, emit_depth },
   { IMPACT_ST_STENCIL, emit_stencil },
   { IMPACT_ST_COLOR, emit_color },
   { IMPACT_ST_FOG, emit_fog },
   { IMPACT_ST_POLYGON, emit_polygon },
   { IMPACT_ST_STIPPLE, emit_stipple },
   { IMPACT_ST_LINE, emit_line },
   { IMPACT_ST_POINT, emit_point },
   { IMPACT_ST_LIGHT, emit_light },
   { IMPACT_ST_MATERIAL, emit_material },
   { IMPACT_ST_SHADE, emit_shade },
   { IMPACT_ST_TRANSFORM, emit_transform },
   { IMPACT_ST_TEXGEN, emit_texgen },
   { IMPACT_ST_TEXTURE, emit_texture },
   { IMPACT_ST_MATRIX, emit_matrix },
};

/* GE state changed by other words: these atoms go again even when unchanged */
void
impact_state_clobber(struct impact_context *imp, GLbitfield bits)
{
   unsigned i;

   imp->dirty |= bits;
   if (bits == IMPACT_ST_ALL) {
      imp->ld_valid = imp->r181_valid = false;
      impact_texext_clobber(imp);
   }
   for (i = 0; i < IMPACT_ST_NUM; i++)
      if (bits & (1u << i))
         imp->atom_cache[i].ok = false;
}

/*
 * libGLcore sends a state word when the application changes it [T]: an
 * atom whose words equal the ones it sent last is taken out again (Mesa
 * marks whole groups dirty, e.g. all lights for glShadeModel).  The texture
 * and buffer atoms list objects and start uploads: always sent.  The atoms
 * another one marks dirty by its words (the light position's identity
 * modelview, ...) go again.
 */
static void
emit_atom(struct impact_context *imp, unsigned i)
{
   struct impact_cmdbuf *cb = &imp->cmd;
   const GLbitfield atom = atoms[i].atom, before = imp->dirty;
   const unsigned bit = ffs(atom) - 1, start = cb->used;
   struct impact_atom_cache *c = &imp->atom_cache[bit];
   struct impact_atom_cache *mc = &imp->atom_cache[ffs(IMPACT_ST_MATRIX) - 1];
   const GLenum mode = imp->mat_mode;
   const bool mv_valid = imp->mat_valid[2], mc_ok = mc->ok;
   unsigned n;

   atoms[i].emit(imp);
   if (atom & (IMPACT_ST_TEXTURE | IMPACT_ST_BUFFERS))
      return;
   n = cb->used - start;
   if (c->ok && c->len == n && (!n || !memcmp(c->words, cb->words + start, 4 * n))) {
      /* words not sent: no identity modelview on the GE, no reload after
       * (libGLcore: ShadeModel alone between glxgears' strips [T]) */
      cb->used = start;
      imp->mat_mode = mode;
      imp->mat_valid[2] = mv_valid;
      mc->ok = mc_ok;
      imp->dirty = before;
      return;
   }
   if (n > c->max) {
      uint32_t *w = realloc(c->words, 4 * n);

      if (!w) {
         c->ok = false;
         impact_state_clobber(imp, imp->dirty & ~before);
         return;
      }
      c->words = w;
      c->max = n;
   }
   if (n)
      memcpy(c->words, cb->words + start, 4 * n);
   c->len = n;
   c->ok = true;
   impact_state_clobber(imp, imp->dirty & ~before);
}

void
impact_validate_state(struct impact_context *imp)
{
   unsigned i;

   /* a board operation: host copies of the buffers it uses written back */
   impact_sw_release_for_draw(imp);
   /* state words only outside a primitive */
   if (imp->dirty)
      impact_prim_close(imp);

   for (i = 0; i < ARRAY_SIZE(atoms); i++) {
      if (imp->dirty & atoms[i].atom) {
         imp->dirty &= ~atoms[i].atom;
         emit_atom(imp, i);
      }
   }
}

void
impact_set_tcl_mode(struct impact_context *imp, enum impact_tcl_mode mode)
{
   if (imp->tcl_mode == mode)
      return;
   if ((IMPACT_DEBUG & IMPACT_DEBUG_FALLBACK))
      fprintf(stderr, "impact: %s T&L\n",
              mode == IMPACT_TCL_HW ? "GE" : "software");
   imp->tcl_mode = mode;
   impact_state_clobber(imp, IMPACT_ST_MATRIX | IMPACT_ST_LIGHT | IMPACT_ST_MATERIAL |
                        IMPACT_ST_TEXGEN | IMPACT_ST_TRANSFORM);
}

/* State the traced GE path covers; the rest is transformed and lit by tnl */
bool
impact_hw_tcl_possible(struct gl_context *ctx)
{
   const struct gl_fixedfunc_texture_unit *u = &ctx->Texture.FixedFuncUnit[0];
   const struct gl_texgen *gen[4] = { &u->GenS, &u->GenT, &u->GenR, &u->GenQ };
   unsigned i;

   /* no GE token for the colour sum (libGLcore: COLOR_CONTROL is GL_INVALID_ENUM [T]);
    * untextured the GE's specular in the colour is the same sum */
   if (_mesa_need_secondary_color(ctx) &&
       (impact_texture_enabled(ctx) || ctx->Fog.ColorSumEnabled || !ctx->Light.Enabled))
      return false;
   if (ctx->Transform.RescaleNormals &&
       (IMPACT_DEBUG & IMPACT_DEBUG_SW_RESCALE))
      return false;
   /* the GE's infinite-light path leaves the spot out: libGLcore's words drew
    * piglit infinite-spot-light at 1.0 for 0.5 on the board; tnl lights it */
   if (ctx->Light.Enabled) {
      GLbitfield m = ctx->Light._EnabledLights;

      while (m) {
         const unsigned l = u_bit_scan(&m);

         if ((ctx->Light.Light[l]._Flags & (LIGHT_SPOT | LIGHT_POSITIONAL)) == LIGHT_SPOT)
            return false;
      }
   }
   /* REPLACE takes the lit alpha (or colour for ALPHA textures) */
   if (ctx->Light.Enabled && impact_texture_enabled(ctx) &&
       impact_env_mode(ctx) == GL_REPLACE &&
       !(IMPACT_DEBUG & IMPACT_DEBUG_WHITE_REPLACE))
      return false;
   for (i = 0; i < 4; i++) {
      if ((u->TexGenEnabled & (1 << i)) &&
          gen[i]->Mode != GL_OBJECT_LINEAR && gen[i]->Mode != GL_EYE_LINEAR &&
          gen[i]->Mode != GL_SPHERE_MAP)
         return false;
   }
   return true;
}

static const char *const fallback_names[] = {
   "texture env", "MIRRORED_REPEAT", "fog coordinate", "3D texture outside the board rules", "texture not in texture memory",
   "SRC_COLOR / DST_COLOR blend factors", "wrapping stencil ops", "two-sided software lighting",
};

static bool
blend_square(GLenum src, GLenum dst)
{
   return src == GL_SRC_COLOR || src == GL_ONE_MINUS_SRC_COLOR ||
          dst == GL_DST_COLOR || dst == GL_ONE_MINUS_DST_COLOR;
}

static bool
stencil_wrap(const struct gl_context *ctx, unsigned face)
{
   const GLenum op[3] = {
      ctx->Stencil.FailFunc[face], ctx->Stencil.ZFailFunc[face], ctx->Stencil.ZPassFunc[face]
   };
   unsigned i;

   for (i = 0; i < 3; i++)
      if (op[i] == GL_INCR_WRAP || op[i] == GL_DECR_WRAP)
         return true;
   return false;
}

/* GL state without a board path: swrast draws into the DMA-mapped window
 * buffers (colour written back, depth/stencil writes lost [I])
 */
bool
impact_check_fallback(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;
   GLbitfield fb = impact_tex_fallback(ctx);
   unsigned i;

   if (ctx->Fog.Enabled && ctx->Fog.FogCoordinateSource == GL_FOG_COORDINATE)
      fb |= IMPACT_FALLBACK_FOGCOORD;
   /* NV_blend_square / EXT_stencil_wrap (always on in Mesa): libGLcore answers
    * GL_INVALID_ENUM, the board drew the factors black and saturated [T] */
   if (ctx->Color.BlendEnabled & 1 &&
       (blend_square(ctx->Color.Blend[0].SrcRGB, ctx->Color.Blend[0].DstRGB) ||
        blend_square(ctx->Color.Blend[0].SrcA, ctx->Color.Blend[0].DstA)))
      fb |= IMPACT_FALLBACK_BLEND_SQUARE;
   if (ctx->Stencil.Enabled && ctx->DrawBuffer && ctx->DrawBuffer->Visual.stencilBits &&
       (stencil_wrap(ctx, 0) || (ctx->Stencil.TestTwoSide && stencil_wrap(ctx, ctx->Stencil._BackFace))))
      fb |= IMPACT_FALLBACK_STENCIL_WRAP;
   /* the software T&L path sends one colour per vertex: tnl's back colours
    * need swsetup's facing */
   if (ctx->Light.Enabled && ctx->Light.Model.TwoSide && !impact_hw_tcl_possible(ctx))
      fb |= IMPACT_FALLBACK_TWOSIDE_SW;

   if (fb != imp->fallback && (IMPACT_DEBUG & IMPACT_DEBUG_FALLBACK))
      for (i = 0; i < ARRAY_SIZE(fallback_names); i++)
         if ((fb ^ imp->fallback) & (1 << i))
            fprintf(stderr, "impact: %s fallback for %s\n",
                    fb & (1 << i) ? "swrast" : "end of swrast", fallback_names[i]);
   imp->fallback = fb;
   return fb != 0;
}

/* Raw pixel writes (renderbuffer write-back): every fragment operation off
 * but the plane written: colour all channels; depth with the test at
 * ALWAYS and writes on (GL updates depth only with the test enabled),
 * colour masked; stencil with writes on, colour masked.  The GL groups are
 * re-sent at the next validation
 */
void
impact_emit_passthrough_fragment(struct impact_context *imp, unsigned plane)
{
   struct impact_cmdbuf *cb = &imp->cmd;

   impact_op1(cb, IMP_OP_DEPTH_ENABLE, plane == IMPACT_PLANE_DEPTH);
   if (plane == IMPACT_PLANE_DEPTH) {
      impact_op1(cb, IMP_OP_DEPTH_FUNC, GL_ALWAYS - GL_NEVER);
      impact_op1(cb, IMP_OP_DEPTH_MASK, 1);
   }
   impact_op1(cb, IMP_OP_STENCIL_ENABLE, 0);
   if (plane == IMPACT_PLANE_STENCIL)
      impact_op1(cb, IMP_OP_STENCIL_MASK, 0xff);
   impact_op1(cb, IMP_OP_ALPHA_ENABLE, 0);
   impact_op1(cb, IMP_OP_BLEND_ENABLE, 0);
   impact_op1(cb, IMP_OP_LOGIC_OP_ENABLE, 0);
   impact_op1(cb, IMP_OP_DITHER_ENABLE, 0);
   impact_op1(cb, IMP_OP_FOG_ENABLE, 0);
   impact_op1(cb, IMP_OP_SCISSOR_ENABLE, 0);
   impact_op1(cb, IMP_OP_COLOR_MASK, plane == IMPACT_PLANE_RGBA ? 0xf : 0);
   impact_op0(cb, IMP_OP_TEX_DISABLE);
   imp->tex_on = false;
   impact_state_clobber(imp, IMPACT_ST_DEPTH | IMPACT_ST_STENCIL | IMPACT_ST_COLOR |
                        IMPACT_ST_FOG | IMPACT_ST_SCISSOR | IMPACT_ST_TEXTURE);
}

static void
impact_invalidate_state(struct gl_context *ctx)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   const GLbitfield s = ctx->NewState;

   if (s & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);

   _swrast_InvalidateState(ctx, s);
   _swsetup_InvalidateState(ctx, s);
   _tnl_InvalidateState(ctx, s);

   imp->new_gl_state |= s;
   if (s & _NEW_BUFFERS)
      imp->dirty |= IMPACT_ST_BUFFERS | IMPACT_ST_DEPTH | IMPACT_ST_STENCIL;
   if (s & _NEW_VIEWPORT)
      imp->dirty |= IMPACT_ST_VIEWPORT;
   if (s & _NEW_SCISSOR)
      imp->dirty |= IMPACT_ST_SCISSOR;
   if (s & _NEW_DEPTH)
      imp->dirty |= IMPACT_ST_DEPTH;
   if (s & _NEW_STENCIL)
      imp->dirty |= IMPACT_ST_STENCIL;
   if (s & _NEW_COLOR)
      imp->dirty |= IMPACT_ST_COLOR;
   if (s & _NEW_FOG)
      imp->dirty |= IMPACT_ST_FOG;
   if (s & (_NEW_LIGHT_CONSTANTS | _NEW_LIGHT_STATE))
      imp->dirty |= IMPACT_ST_SHADE | IMPACT_ST_LIGHT | IMPACT_ST_MATERIAL;
   /* glMaterial outside Begin/End reaches Light.Material at vbo's copy to
    * current (glBegin, flush): only _NEW_MATERIAL tells */
   if (s & (_NEW_CURRENT_ATTRIB | _NEW_MATERIAL))
      imp->dirty |= IMPACT_ST_MATERIAL;
   if (s & _NEW_TRANSFORM)
      imp->dirty |= IMPACT_ST_TRANSFORM;
   if (s & (_NEW_TEXTURE_STATE | _NEW_TEXTURE_OBJECT))
      imp->dirty |= IMPACT_ST_TEXGEN | IMPACT_ST_TEXTURE;
   if (s & _NEW_POLYGON)
      imp->dirty |= IMPACT_ST_POLYGON | IMPACT_ST_STIPPLE;
   if (s & _NEW_POLYGONSTIPPLE)
      imp->dirty |= IMPACT_ST_STIPPLE;
   if (s & _NEW_LINE)
      imp->dirty |= IMPACT_ST_LINE;
   if (s & _NEW_POINT)
      imp->dirty |= IMPACT_ST_POINT;
   if (s & (_NEW_MODELVIEW | _NEW_PROJECTION | _NEW_TEXTURE_MATRIX))
      imp->dirty |= IMPACT_ST_MATRIX;
}

void
impactInitStateFuncs(struct dd_function_table *functions)
{
   functions->UpdateState = impact_invalidate_state;
}
