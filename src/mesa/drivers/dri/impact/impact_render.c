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
 * \file impact_render.c
 * Primitives as GE tokens: Begin/End with per-vertex attribute tokens, as
 * the vendor client expands vertex arrays (3D command reference §4.1, §4.8).
 *
 * Pipeline: the GE stage sends object coordinates when the GE covers the
 * state; otherwise tnl transforms and lights and the passthrough stage
 * sends eye coordinates with lit colours (GE modelview identity, lighting
 * and texgen off).  Feedback, selection and rendering into user framebuffer
 * objects (textures in host memory) run through swsetup/swrast.
 */

#include "main/accum.h"
#include "main/context.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "main/macros.h"
#include "main/state.h"
#include "math/m_matrix.h"
#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"

#include "impact_context.h"

/* Begin / End opcodes for GL_POINTS .. GL_POLYGON [T] */
static const uint8_t prim_begin[GL_POLYGON + 1] = {
   0x16, 0x17, 0x19, 0x18, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f
};
static const uint8_t prim_end[GL_POLYGON + 1] = {
   0x20, 0x21, 0x23, 0x22, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29
};

struct impact_attr {
   const GLfloat *data;
   unsigned stride;	/* bytes, 0: constant */
   unsigned size;
};

/* Material attribute changing per vertex: 0x1118 before the vertex */
struct impact_vmat {
   struct impact_attr attr;
   uint32_t face, pname;
   unsigned n;
   GLfloat last[4];
};

struct impact_vsrc {
   struct impact_attr pos, color, spec, normal, tex;
   struct impact_vmat mat[MAT_ATTRIB_MAX];
   unsigned nmat;
   bool use_color, use_spec, use_normal, use_tex;
   enum impact_replace replace;
   bool eye;		/* positions multiplied by the modelview here */
   const GLfloat *mv;
   GLfloat nscale;	/* RESCALE_NORMAL factor applied before the GE */
   unsigned tex_size;	/* texcoord components the texture target uses */
};

static void
attr_from(struct impact_attr *a, const GLvector4f *v)
{
   a->data = (const GLfloat *) v->data;
   a->stride = v->stride;
   a->size = v->size;
}

static inline const GLfloat *
attr_at(const struct impact_attr *a, GLuint i)
{
   return (const GLfloat *)((const GLubyte *) a->data + i * a->stride);
}

static void
emit_color(struct impact_cmdbuf *cb, const struct impact_vsrc *s, GLuint i)
{
   uint32_t *p = impact_cmd_space(cb, 5);
   const GLfloat *c;

   p[0] = IMP_COLOR4F;
   c = attr_at(&s->color, i);
   if (s->replace == IMPACT_REPLACE_WHITE) {
      p[1] = p[2] = p[3] = p[4] = impact_fui(1.0f);
      return;
   }
   if (s->replace == IMPACT_REPLACE_WHITE_RGB) {
      p[1] = p[2] = p[3] = impact_fui(1.0f);
      p[4] = impact_fui(s->color.size > 3 ? c[3] : 1.0f);
      return;
   }
   if (s->use_spec) {
      /* single colour: lit secondary colour added before texturing */
      const GLfloat *sp = attr_at(&s->spec, i);
      p[1] = impact_fui(MIN2(c[0] + sp[0], 1.0f));
      p[2] = impact_fui(MIN2(c[1] + sp[1], 1.0f));
      p[3] = impact_fui(MIN2(c[2] + sp[2], 1.0f));
   } else {
      p[1] = impact_fui(c[0]);
      p[2] = impact_fui(c[1]);
      p[3] = impact_fui(c[2]);
   }
   p[4] = impact_fui(s->color.size > 3 && s->replace != IMPACT_REPLACE_ALPHA_ONE ?
                     c[3] : 1.0f);
}

static void
emit_normal(struct impact_cmdbuf *cb, const struct impact_vsrc *s, GLuint i)
{
   const GLfloat *n = attr_at(&s->normal, i);
   uint32_t *p = impact_cmd_space(cb, 4);

   p[0] = IMP_NORMAL3F;
   p[1] = impact_fui(n[0] * s->nscale);
   p[2] = impact_fui(n[1] * s->nscale);
   p[3] = impact_fui(n[2] * s->nscale);
}

static void
emit_tex(struct impact_cmdbuf *cb, const struct impact_vsrc *s, GLuint i)
{
   const GLfloat *t = attr_at(&s->tex, i);
   uint32_t *p;

   if (s->tex.size < 4 && s->tex_size == 3) {
      p = impact_cmd_space(cb, 4);
      p[0] = IMP_TEXCOORD3F;
      p[1] = impact_fui(t[0]);
      p[2] = impact_fui(s->tex.size > 1 ? t[1] : 0.0f);
      p[3] = impact_fui(s->tex.size > 2 ? t[2] : 0.0f);
   } else if (s->tex.size < 4) {
      p = impact_cmd_space(cb, 3);
      p[0] = IMP_TEXCOORD2F;
      p[1] = impact_fui(t[0]);
      p[2] = impact_fui(s->tex.size > 1 ? t[1] : 0.0f);
   } else {
      p = impact_cmd_space(cb, 5);
      p[0] = IMP_TEXCOORD4F;
      p[1] = impact_fui(t[0]);
      p[2] = impact_fui(t[1]);
      p[3] = impact_fui(t[2]);
      p[4] = impact_fui(t[3]);
   }
}

static void
emit_pos(struct impact_cmdbuf *cb, const struct impact_vsrc *s, GLuint i)
{
   const GLfloat *v = attr_at(&s->pos, i);
   uint32_t *p;

   if (s->eye) {
      const GLfloat *m = s->mv;
      const GLfloat x = v[0], y = s->pos.size > 1 ? v[1] : 0.0f;
      const GLfloat z = s->pos.size > 2 ? v[2] : 0.0f;
      const GLfloat w = s->pos.size > 3 ? v[3] : 1.0f;

      p = impact_cmd_space(cb, 5);
      p[0] = IMP_VERTEX4F;
      p[1] = impact_fui(m[0] * x + m[4] * y + m[8] * z + m[12] * w);
      p[2] = impact_fui(m[1] * x + m[5] * y + m[9] * z + m[13] * w);
      p[3] = impact_fui(m[2] * x + m[6] * y + m[10] * z + m[14] * w);
      p[4] = impact_fui(m[3] * x + m[7] * y + m[11] * z + m[15] * w);
      return;
   }

   switch (s->pos.size) {
   case 2:
      p = impact_cmd_space(cb, 3);
      p[0] = IMP_VERTEX2F;
      p[1] = impact_fui(v[0]);
      p[2] = impact_fui(v[1]);
      break;
   case 3:
      p = impact_cmd_space(cb, 4);
      p[0] = IMP_VERTEX3F;
      p[1] = impact_fui(v[0]);
      p[2] = impact_fui(v[1]);
      p[3] = impact_fui(v[2]);
      break;
   default:
      p = impact_cmd_space(cb, 5);
      p[0] = IMP_VERTEX4F;
      p[1] = impact_fui(v[0]);
      p[2] = impact_fui(v[1]);
      p[3] = impact_fui(v[2]);
      p[4] = impact_fui(v[3]);
      break;
   }
}

/* glMaterial between Begin and End: 0x1118 {face, pname, v0..v3} in the
 * vertex stream without closing the primitive [T: mat-in-begin-*], sent
 * when the value changes
 */
static void
emit_vmat(struct impact_cmdbuf *cb, struct impact_vsrc *s, GLuint i)
{
   unsigned k;

   for (k = 0; k < s->nmat; k++) {
      struct impact_vmat *m = &s->mat[k];
      const GLfloat *v = attr_at(&m->attr, i);
      uint32_t *p;
      unsigned c;

      if (!memcmp(m->last, v, m->n * sizeof(GLfloat)))
         continue;
      memcpy(m->last, v, m->n * sizeof(GLfloat));
      p = impact_cmd_space(cb, 7);
      p[0] = IMP_HDR(IMP_OP_MATERIAL, 24);
      p[1] = m->face;
      p[2] = m->pname;
      for (c = 0; c < 4; c++)
         p[3 + c] = c < m->n ? impact_fui(v[c]) : 0;
   }
}

static inline void
emit_vertex(struct impact_cmdbuf *cb, struct impact_vsrc *s, GLuint i)
{
   if (s->nmat)
      emit_vmat(cb, s, i);
   if (s->use_color && (s->color.stride || s->use_spec))
      emit_color(cb, s, i);
   if (s->use_normal && s->normal.stride)
      emit_normal(cb, s, i);
   if (s->use_tex && s->tex.stride)
      emit_tex(cb, s, i);
   emit_pos(cb, s, i);
}

static inline GLuint
vidx(const struct vertex_buffer *VB, GLuint j)
{
   return VB->Elts ? VB->Elts[j] : j;
}

static void
emit_prims(struct impact_context *imp, struct vertex_buffer *VB,
           struct impact_vsrc *s)
{
   struct impact_cmdbuf *cb = &imp->cmd;
   GLuint i, j;

   /* constant attributes go once as current values [T, feedback restore] */
   if (s->use_color && !s->color.stride && !s->use_spec)
      emit_color(cb, s, 0);
   if (s->use_normal && !s->normal.stride)
      emit_normal(cb, s, 0);
   if (s->use_tex && !s->tex.stride)
      emit_tex(cb, s, 0);

   for (i = 0; i < VB->PrimitiveCount; i++) {
      const struct _mesa_prim *prim = &VB->Primitive[i];
      GLuint start = prim->start, count = prim->count;
      GLenum mode = prim->mode;
      bool close = false;

      if (!count || mode > GL_POLYGON)
         continue;

      /* a split line loop: strip, closed by tnl's copy of the first vertex */
      if (mode == GL_LINE_LOOP && !(prim->begin && prim->end)) {
         mode = GL_LINE_STRIP;
         close = prim->end;
         if (!prim->begin) {
            start++;
            count--;
         }
      }

      impact_op0(cb, prim_begin[mode]);
      for (j = start; j < start + count; j++)
         emit_vertex(cb, s, vidx(VB, j));
      if (close)
         emit_vertex(cb, s, vidx(VB, prim->start));
      impact_op0(cb, prim_end[mode]);

      if (cb->used > IMPACT_FLUSH_WORDS)
         impact_flush_cmds(imp);
   }
}

/* Per-vertex materials for the GE: front/back AMBIENT, DIFFUSE, SPECULAR,
 * EMISSION, SHININESS (the current values were sent with the material
 * state, so the first vertex sends only what differs)
 */
static void
setup_vmat(struct gl_context *ctx, const struct vertex_buffer *VB,
           struct impact_vsrc *s)
{
   static const GLenum pname[] = {
      GL_AMBIENT, GL_DIFFUSE, GL_SPECULAR, GL_EMISSION, GL_SHININESS
   };
   unsigned a;

   s->nmat = 0;
   for (a = 0; a < MAT_ATTRIB_FRONT_INDEXES; a++) {
      const GLvector4f *v = VB->AttribPtr[_TNL_FIRST_MAT + a];
      struct impact_vmat *m;

      if (!v || !v->stride)
         continue;
      m = &s->mat[s->nmat++];
      attr_from(&m->attr, v);
      m->face = (a & 1) ? GL_BACK : GL_FRONT;
      m->pname = pname[a / 2];
      m->n = pname[a / 2] == GL_SHININESS ? 1 : 4;
      memcpy(m->last, ctx->Light.Material.Attrib[a], sizeof(m->last));
   }
}

static bool
scissor_empty(struct gl_context *ctx)
{
   return (ctx->Scissor.EnableFlags & 1) &&
          (ctx->Scissor.ScissorArray[0].Width <= 0 ||
           ctx->Scissor.ScissorArray[0].Height <= 0);
}

/* REPLACE has the MODULATE word in register 0x111 [T]: modulate a fragment
 * colour that passes what REPLACE keeps of the texture (GL 1.1 table 3.16)
 */
static enum impact_replace
replace_mode(struct gl_context *ctx)
{
   const struct gl_texture_object *t = ctx->Texture.Unit[0]._Current;
   const struct gl_texture_image *img;

   if (!impact_texture_enabled(ctx) || impact_env_mode(ctx) != GL_REPLACE)
      return IMPACT_REPLACE_NONE;
   img = t->Image[0][t->Attrib.BaseLevel];
   if ((IMPACT_DEBUG & IMPACT_DEBUG_WHITE_REPLACE) || !img)
      return IMPACT_REPLACE_WHITE;
   switch (img->_BaseFormat) {
   case GL_RGB:
   case GL_LUMINANCE:
      return IMPACT_REPLACE_WHITE_RGB;
   case GL_ALPHA:
      return IMPACT_REPLACE_ALPHA_ONE;
   default:
      return IMPACT_REPLACE_WHITE;
   }
}

static void
update_replace(struct impact_context *imp)
{
   const enum impact_replace m = replace_mode(&imp->glCtx);
   const bool nolight = m != IMPACT_REPLACE_NONE &&
                        (IMPACT_DEBUG & IMPACT_DEBUG_WHITE_REPLACE);

   imp->tex_replace = m;
   if (nolight != imp->tex_replace_white) {
      imp->tex_replace_white = nolight;
      imp->dirty |= IMPACT_ST_LIGHT | IMPACT_ST_MATERIAL;
   }
}

/* GL rescale factor of the eye normal; the GE transform is linear, so the
 * object normal is scaled by it before the GE
 */
static GLfloat
rescale_factor(struct gl_context *ctx)
{
   const GLmatrix *mv = ctx->ModelviewMatrixStack.Top;
   const GLfloat *m = mv->inv;
   GLfloat f;

   if (!ctx->Transform.RescaleNormals || ctx->Transform.Normalize ||
       _math_matrix_is_length_preserving(mv))
      return 1.0f;
   f = m[2] * m[2] + m[6] * m[6] + m[10] * m[10];
   return f < 1e-12f ? 1.0f : 1.0f / sqrtf(f);
}

static unsigned
tex_coord_size(struct gl_context *ctx)
{
   const struct gl_texture_object *t = ctx->Texture.Unit[0]._Current;

   return t && t->Target == GL_TEXTURE_3D ? 3 : 2;
}

static GLboolean
impact_run_hwtcl(struct gl_context *ctx, struct tnl_pipeline_stage *stage)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
   struct impact_vsrc s;
   bool texgen_normals;

   /* feedback, selection, user framebuffers and fallbacks: tnl + swrast */
   if (ctx->RenderMode != GL_RENDER || !_mesa_is_winsys_fbo(ctx->DrawBuffer) ||
       impact_check_fallback(imp))
      return GL_TRUE;
   if (!impact_hw_tcl_possible(ctx)) {
      impact_set_tcl_mode(imp, IMPACT_TCL_SW);
      return GL_TRUE;
   }
   if (!VB->Count || scissor_empty(ctx))
      return GL_FALSE;

   impact_set_tcl_mode(imp, IMPACT_TCL_HW);
   update_replace(imp);
   impact_validate_state(imp);

   memset(&s, 0, sizeof(s));
   attr_from(&s.pos, VB->AttribPtr[_TNL_ATTRIB_POS]);
   attr_from(&s.color, VB->AttribPtr[_TNL_ATTRIB_COLOR0]);
   attr_from(&s.normal, VB->AttribPtr[_TNL_ATTRIB_NORMAL]);
   attr_from(&s.tex, VB->AttribPtr[_TNL_ATTRIB_TEX0]);
   texgen_normals = (ctx->Texture.FixedFuncUnit[0].TexGenEnabled &&
                     (ctx->Texture.FixedFuncUnit[0]._GenFlags & TEXGEN_SPHERE_MAP));
   s.use_color = true;
   s.replace = imp->tex_replace;
   s.use_normal = ctx->Light.Enabled || texgen_normals;
   s.use_tex = impact_texture_enabled(ctx);
   s.nscale = s.use_normal ? rescale_factor(ctx) : 1.0f;
   s.tex_size = tex_coord_size(ctx);
   if (ctx->Light.Enabled && !imp->tex_replace_white)
      setup_vmat(ctx, VB, &s);

   emit_prims(imp, VB, &s);
   return GL_FALSE;
}

static GLboolean
impact_run_swtcl(struct gl_context *ctx, struct tnl_pipeline_stage *stage)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
   struct impact_vsrc s;

   if (ctx->RenderMode != GL_RENDER || !_mesa_is_winsys_fbo(ctx->DrawBuffer) ||
       imp->fallback)
      return GL_TRUE;
   if (!VB->Count || scissor_empty(ctx))
      return GL_FALSE;

   impact_set_tcl_mode(imp, IMPACT_TCL_SW);
   update_replace(imp);
   impact_validate_state(imp);

   memset(&s, 0, sizeof(s));
   attr_from(&s.pos, VB->AttribPtr[_TNL_ATTRIB_POS]);
   attr_from(&s.color, VB->AttribPtr[_TNL_ATTRIB_COLOR0]);
   attr_from(&s.spec, VB->AttribPtr[_TNL_ATTRIB_COLOR1]);
   attr_from(&s.tex, VB->AttribPtr[_TNL_ATTRIB_TEX0]);
   s.use_color = true;
   s.replace = imp->tex_replace;
   s.use_spec = _mesa_need_secondary_color(ctx);
   s.use_tex = impact_texture_enabled(ctx);
   s.nscale = 1.0f;
   s.tex_size = tex_coord_size(ctx);
   s.eye = true;
   s.mv = ctx->ModelviewMatrixStack.Top->m;

   emit_prims(imp, VB, &s);
   return GL_FALSE;
}

static const struct tnl_pipeline_stage impact_hwtcl_stage = {
   "impact GE T&L", NULL, NULL, NULL, NULL, impact_run_hwtcl
};

static const struct tnl_pipeline_stage impact_swtcl_stage = {
   "impact eye-space passthrough", NULL, NULL, NULL, NULL, impact_run_swtcl
};

static const struct tnl_pipeline_stage *impact_pipeline[] = {
   &impact_hwtcl_stage,
   &_tnl_vertex_transform_stage,
   &_tnl_normal_transform_stage,
   &_tnl_lighting_stage,
   &_tnl_fog_coordinate_stage,
   &_tnl_texgen_stage,
   &_tnl_texture_transform_stage,
   &impact_swtcl_stage,
   &_tnl_render_stage,		/* feedback, selection, FBOs, fallbacks */
   NULL,
};

static void
impact_run_pipeline(struct gl_context *ctx)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);

   impact_prepare_render(imp);
   _tnl_run_pipeline(ctx);
}

void
impact_init_pipeline(struct gl_context *ctx)
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);

   _tnl_destroy_pipeline(ctx);
   _tnl_install_pipeline(ctx, impact_pipeline);
   tnl->Driver.RunPipeline = impact_run_pipeline;
}

/* Clear values 0xba10 / 0xbc04 trunc(d * 0xffffff) / 0xbe04, then the
 * buffers in the order colour, stencil, depth [T]; masks, scissor and the
 * draw buffer selection are GE state
 */
static void
impactClear(struct gl_context *ctx, GLbitfield mask)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   struct impact_cmdbuf *cb = &imp->cmd;
   struct gl_framebuffer *fb = ctx->DrawBuffer;

   FLUSH_VERTICES(ctx, 0, 0);
   impact_prepare_render(imp);
   if (ctx->NewState)
      _mesa_update_state(ctx);

   if (mask & BUFFER_BIT_ACCUM) {
      _mesa_clear_accum_buffer(ctx);
      mask &= ~BUFFER_BIT_ACCUM;
   }
   if (!_mesa_is_winsys_fbo(fb)) {
      _swrast_Clear(ctx, mask);
      return;
   }
   if (scissor_empty(ctx))
      return;

   impact_validate_state(imp);
   impact_opf(cb, IMP_OP_CLEAR_COLOR, 4, ctx->Color.ClearColor.f);
   impact_op1(cb, IMP_OP_CLEAR_DEPTH,
              (uint32_t)(CLAMP(ctx->Depth.Clear, 0.0, 1.0) * 0xffffff));
   impact_op1(cb, IMP_OP_CLEAR_STENCIL, ctx->Stencil.Clear & 0xff);

   if (mask & BUFFER_BITS_COLOR)
      impact_op0(cb, IMP_OP_CLEAR_COLOR_BUF);
   if ((mask & BUFFER_BIT_STENCIL) && fb->Visual.stencilBits)
      impact_op0(cb, IMP_OP_CLEAR_STENCIL_BUF);
   if ((mask & BUFFER_BIT_DEPTH) && fb->Visual.depthBits)
      impact_op0(cb, IMP_OP_CLEAR_DEPTH_BUF);
}

void
impactInitRenderFuncs(struct dd_function_table *functions)
{
   functions->Clear = impactClear;
}
