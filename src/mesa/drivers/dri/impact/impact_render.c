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

#include <strings.h>

#include "main/glheader.h"
#include "main/accum.h"
#include "main/context.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "main/macros.h"
#include "main/state.h"
#include "main/viewport.h"
#include "main/dispatch.h"
#include "main/draw.h"
#include "main/arrayobj.h"
#include "main/bufferobj.h"
#include "main/condrender.h"
#include "vbo/vbo.h"
#include "vbo/vbo_private.h"
#include "util/hash_table.h"
#include <xf86drm.h>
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
   bool ub, bgra;	/* direct draws: normalized GLubyte colours (RGBA / BGRA order) */
   const struct gl_buffer_object *bo;	/* direct draws: its buffer object, NULL: memory */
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
   int aa_mode;		/* AA_* of lines (eye path) */
   bool polys_only;	/* the second pass of a polygon offset split */
   const GLfloat *mv;
   GLfloat nscale;	/* RESCALE_NORMAL factor applied before the GE */
   unsigned tex_size;	/* texcoord components the texture target uses */
   /* last per-vertex normal and colour sent in this draw: only changes go */
   const GLfloat *last_n, *last_c;
   bool no_consts;	/* constant attributes sent by the caller (command lists) */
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

/*
 * libGLcore sends a colour or normal only where the application calls
 * glColor / glNormal [T]; the GE keeps the current value, so a value it
 * already holds in this submission is not sent again (Mesa's per-draw
 * current values and per-vertex arrays repeat them; glxgears' culled back
 * teeth and the colour inside its split outward strip hung the GE)
 */
static void
put_current(struct impact_cmdbuf *cb, uint32_t hdr, const uint32_t *v, unsigned n,
            uint32_t *cur, bool *ok)
{
   uint32_t *p;

   if (*ok && !memcmp(cur, v, n * sizeof(*v)))
      return;
   memcpy(cur, v, n * sizeof(*v));
   *ok = true;
   p = impact_cmd_space(cb, n + 1);
   p[0] = hdr;
   memcpy(p + 1, v, n * sizeof(*v));
}

static void emit_color_rgba(const struct impact_vsrc *s, const GLfloat *c, GLuint i,
                            uint32_t *p);

/* cov: coverage multiplied into alpha (AA stipple run ends) */
static void
emit_color_cov(struct impact_cmdbuf *cb, const struct impact_vsrc *s, GLuint i,
               GLfloat cov)
{
   uint32_t w[5], *p = w;
   const GLfloat *c;

   c = attr_at(&s->color, i);
   if (s->replace == IMPACT_REPLACE_WHITE) {
      p[1] = p[2] = p[3] = p[4] = impact_fui(1.0f);
   } else if (s->replace == IMPACT_REPLACE_WHITE_RGB) {
      p[1] = p[2] = p[3] = impact_fui(1.0f);
      p[4] = impact_fui(s->color.size > 3 ? c[3] : 1.0f);
   } else {
      emit_color_rgba(s, c, i, p);
   }
   if (cov < 1.0f) {
      union { uint32_t u; GLfloat f; } alpha = { .u = p[4] };

      p[4] = impact_fui(alpha.f * cov);
   }
   put_current(cb, IMP_COLOR4F, w + 1, 4, cb->cur_color, &cb->cur_color_ok);
}

/* a GLubyte colour as Color4ub {r << 24 | g << 16 | b << 8 | a} (3D reference §4.1 [T]) */
static void
emit_color_ub(struct impact_cmdbuf *cb, const struct impact_vsrc *s, GLuint i)
{
   const GLubyte *c = (const GLubyte *) attr_at(&s->color, i);
   uint32_t r = c[s->color.bgra ? 2 : 0], g = c[1], b = c[s->color.bgra ? 0 : 2];
   uint32_t a = s->color.size > 3 ? c[3] : 255, *p;

   if (s->replace == IMPACT_REPLACE_WHITE)
      r = g = b = a = 255;
   else if (s->replace == IMPACT_REPLACE_WHITE_RGB)
      r = g = b = 255;
   else if (s->replace == IMPACT_REPLACE_ALPHA_ONE)
      a = 255;
   p = impact_cmd_space(cb, 2);
   p[0] = IMP_COLOR4UB;
   p[1] = r << 24 | g << 16 | b << 8 | a;
   cb->cur_color_ok = false;
}

static void
emit_color(struct impact_cmdbuf *cb, const struct impact_vsrc *s, GLuint i)
{
   if (s->color.ub)
      emit_color_ub(cb, s, i);
   else
      emit_color_cov(cb, s, i, 1.0f);
}

static void
emit_color_rgba(const struct impact_vsrc *s, const GLfloat *c, GLuint i, uint32_t *p)
{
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
   const uint32_t w[3] = {
      impact_fui(n[0] * s->nscale), impact_fui(n[1] * s->nscale),
      impact_fui(n[2] * s->nscale)
   };

   put_current(cb, IMP_NORMAL3F, w, 3, cb->cur_normal, &cb->cur_normal_ok);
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

/*
 * libGLcore sends a normal or colour where the application calls glNormal /
 * glColor [T], the GE keeps it for the next vertices; the per-vertex arrays
 * of a Mesa vertex buffer repeat it per vertex: an unchanged value is not
 * sent again (glxgears' culled back teeth quads carried 80 equal normals
 * and hung the GE next to the outward strip)
 */
static inline bool
attr_changed(const struct impact_attr *a, GLuint i, const GLfloat **last)
{
   const GLfloat *v = attr_at(a, i);

   if (*last && !memcmp(*last, v, a->ub ? 4 : a->size * sizeof(GLfloat)))
      return false;
   *last = v;
   return true;
}

static inline void
emit_vertex(struct impact_cmdbuf *cb, struct impact_vsrc *s, GLuint i)
{
   if (s->nmat)
      emit_vmat(cb, s, i);
   if (s->use_color && (s->use_spec || (s->color.stride &&
                                        attr_changed(&s->color, i, &s->last_c))))
      emit_color(cb, s, i);
   if (s->use_normal && s->normal.stride && attr_changed(&s->normal, i, &s->last_n))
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

/* Vertices of a primitive the GE can take: a buffer split leaves fragments
 * such as a 2-vertex quad strip, which GL drops and which hung the GE
 * (glxgears: culled teeth quads, then the split outward strip)
 */
static GLuint
trim_count(GLenum mode, GLuint n)
{
   switch (mode) {
   case GL_POINTS:
      return n;
   case GL_LINES:
      return n & ~1u;
   case GL_LINE_LOOP:
   case GL_LINE_STRIP:
      return n >= 2 ? n : 0;
   case GL_TRIANGLES:
      return n - n % 3;
   case GL_QUADS:
      return n & ~3u;
   case GL_QUAD_STRIP:
      return n >= 4 ? n & ~1u : 0;
   default:
      return n >= 3 ? n : 0;
   }
}

/* Vertices of the smallest complete primitive */
static GLuint
min_count(GLenum mode)
{
   switch (mode) {
   case GL_POINTS:
      return 1;
   case GL_LINES:
   case GL_LINE_LOOP:
   case GL_LINE_STRIP:
      return 2;
   case GL_QUADS:
   case GL_QUAD_STRIP:
      return 4;
   default:
      return 3;
   }
}

/* Vertices vbo_copy_vertices copied from a split part of n vertices into
 * the next part: sent already when the primitive stays open (a triangle
 * strip part was cut to an even count, its odd vertex is new)
 */
static GLuint
copied_count(GLenum mode, GLuint n)
{
   switch (mode) {
   case GL_LINES:
      return n % 2;
   case GL_TRIANGLES:
      return n % 3;
   case GL_QUADS:
      return n % 4;
   case GL_LINE_STRIP:
      return MIN2(n, 1);
   case GL_TRIANGLE_STRIP:
      return MIN2(n, 2);
   case GL_QUAD_STRIP:
      return n <= 1 ? n : 2 + n % 2;
   case GL_TRIANGLE_FAN:
   case GL_POLYGON:
      return MIN2(n, 2);
   default:
      return 0;
   }
}

/* The open primitive's End; below its minimum it is taken out again */
void
impact_prim_close(struct impact_context *imp)
{
   struct impact_cmdbuf *cb = &imp->cmd;

   if (imp->prim_mode < 0)
      return;
   if (!trim_count(imp->prim_mode, imp->prim_total) && imp->prim_begin_pos < cb->used)
      cb->used = imp->prim_begin_pos;
   else
      impact_op0(cb, prim_end[imp->prim_mode]);
   imp->prim_mode = -1;
}

/*
 * Antialiased lines.  libGLcore sends LINE_SMOOTH (0x6904) and the GE's
 * stipple as for any line [T]; on the board the GE's AA lines carry no
 * coverage (gl-aaline-probe 2026-11-10: alpha 0 below width 1.5, 1 above,
 * the same in every row; ends truncated to whole columns), so thin AA lines
 * vanish under SRC_ALPHA blends and stipple run ends fall on whole columns.
 * aa_line_coverage (driconf, default): each line goes as aliased width-1
 * lines along its rows (x-major) or columns, the box coverage of GL's AA
 * rectangle (GL 1.2 §3.4.4) per row in alpha, linear between the points
 * where the rectangle's edges cross a row edge, the end columns by the
 * covered fraction, the stipple by unit lengths.  Off: the GE's AA lines,
 * stippled ones split into the pattern's runs.
 */
enum { AA_NONE, AA_STIPPLE_RUNS, AA_COVERAGE };

static int
aa_line_mode(const struct gl_context *ctx)
{
   const struct impact_context *imp = IMPACT_CONTEXT((struct gl_context *) ctx);

   if (!ctx->Line.SmoothFlag)
      return AA_NONE;
   if (imp->aa_line_coverage)
      return AA_COVERAGE;
   return ctx->Line.StippleFlag && !(IMPACT_DEBUG & IMPACT_DEBUG_HW_AA_STIPPLE) ?
          AA_STIPPLE_RUNS : AA_NONE;
}

static bool
is_line_mode(GLenum mode)
{
   return mode == GL_LINES || mode == GL_LINE_LOOP || mode == GL_LINE_STRIP;
}

static bool
vb_has_lines(const struct vertex_buffer *VB)
{
   GLuint i;

   for (i = 0; i < VB->PrimitiveCount; i++)
      if (VB->Primitive[i].count && is_line_mode(VB->Primitive[i].mode))
         return true;
   return false;
}

struct aa_seg {
   GLuint a, b;			/* vertex indices */
   GLfloat c0[4], c1[4];	/* their clip coordinates */
   GLfloat sa, sb;		/* visible part as clip-space parameters */
   GLfloat wa, wb;		/* its end points' clip w */
   GLfloat ma, mb;		/* their window major axis coordinates */
   GLfloat na, nb;		/* and minor axis coordinates */
   GLfloat h;			/* half the rectangle's extent along the minor axis */
   unsigned axis;		/* major axis: 0 x, 1 y */
   bool cover;			/* AA_COVERAGE pieces */
   GLfloat scale[3], tr[3];	/* viewport */
   const GLfloat *inv;		/* inverse of the modelview-projection */
   GLfloat col_t;		/* colour parameter of flat shading, < 0 smooth */
};

static void
lerp_attr(GLfloat *d, const struct impact_attr *a, GLuint i0, GLuint i1, GLfloat t)
{
   const GLfloat *p0 = attr_at(a, i0), *p1 = attr_at(a, i1);
   unsigned c;

   for (c = 0; c < a->size; c++)
      d[c] = p0[c] + t * (p1[c] - p0[c]);
}

/* clip-space parameter of window parameter t of the visible part */
static GLfloat
aa_clip_param(const struct aa_seg *g, GLfloat t)
{
   const GLfloat den = t * g->wa + (1.0f - t) * g->wb;

   return g->sa + (den > 0.0f ? t * g->wa / den : t) * (g->sb - g->sa);
}

/* the point at window parameter t (a column edge may lie past the line's
 * ends), on the line or with coverage pieces at minor window coordinate
 * minor; attributes perspective-correct as GL's line attributes, alpha
 * times cov
 */
static void
emit_aa_point(struct impact_cmdbuf *cb, struct impact_vsrc *s, const struct aa_seg *g,
              GLfloat t, GLfloat minor, GLfloat cov)
{
   const GLfloat u = aa_clip_param(g, t);
   const GLfloat au = aa_clip_param(g, CLAMP(t, 0.0f, 1.0f));
   const GLfloat cu = g->col_t >= 0.0f ? g->col_t : au;
   struct impact_vsrc v = *s;
   GLfloat pos[4], col[4], spec[4], tex[4];
   unsigned c;

   if (g->cover) {
      GLfloat clip[4], win[2];

      for (c = 0; c < 4; c++)
         clip[c] = g->c0[c] + u * (g->c1[c] - g->c0[c]);
      win[g->axis] = g->ma + t * (g->mb - g->ma);
      win[!g->axis] = minor;
      for (c = 0; c < 2; c++)
         clip[c] = (win[c] - g->tr[c]) / g->scale[c] * clip[3];
      for (c = 0; c < 4; c++)
         pos[c] = g->inv[c] * clip[0] + g->inv[4 + c] * clip[1] +
                  g->inv[8 + c] * clip[2] + g->inv[12 + c] * clip[3];
   } else {
      const GLfloat *p0 = attr_at(&s->pos, g->a), *p1 = attr_at(&s->pos, g->b);
      static const GLfloat def[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

      for (c = 0; c < 4; c++) {
         const GLfloat x0 = c < s->pos.size ? p0[c] : def[c];
         const GLfloat x1 = c < s->pos.size ? p1[c] : def[c];

         pos[c] = x0 + u * (x1 - x0);
      }
   }
   v.pos.data = pos;
   v.pos.size = 4;
   if (s->color.stride) {
      lerp_attr(col, &s->color, g->a, g->b, cu);
      v.color.data = col;
   }
   if (s->use_spec && s->spec.stride) {
      lerp_attr(spec, &s->spec, g->a, g->b, cu);
      v.spec.data = spec;
   }
   if (s->use_tex && s->tex.stride) {
      lerp_attr(tex, &s->tex, g->a, g->b, au);
      v.tex.data = tex;
   }
   if (s->use_color)
      emit_color_cov(cb, &v, 0, MIN2(cov, 1.0f));
   if (s->use_tex && s->tex.stride)
      emit_tex(cb, &v, 0);
   emit_pos(cb, &v, 0);
}

/* the box coverage of row r by the rectangle's minor extent around y */
static GLfloat
row_cover(GLfloat r, GLfloat y, GLfloat h)
{
   return CLAMP(MIN2(r + 1.0f, y + h) - MAX2(r, y - h), 0.0f, 1.0f);
}

/* the minor rows of window parameters t0..t1 (no rectangle edge crossing a
 * row edge between): aliased lines through the row centres, alpha cov times
 * the row's coverage at both ends
 */
static GLuint
emit_cover_rows(struct impact_cmdbuf *cb, struct impact_vsrc *s, const struct aa_seg *g,
                GLfloat t0, GLfloat t1, GLfloat cov)
{
   const GLfloat y0 = g->na + t0 * (g->nb - g->na), y1 = g->na + t1 * (g->nb - g->na);
   const GLfloat lo = floorf(MIN2(y0, y1) - g->h), hi = floorf(MAX2(y0, y1) + g->h);
   GLuint n = 0;
   GLfloat r;

   for (r = lo; r <= hi; r += 1.0f) {
      const GLfloat k0 = row_cover(r, y0, g->h), k1 = row_cover(r, y1, g->h);

      if (k0 * cov < 1e-6f && k1 * cov < 1e-6f)
         continue;
      emit_aa_point(cb, s, g, t0, r + 0.5f, k0 * cov);
      emit_aa_point(cb, s, g, t1, r + 0.5f, k1 * cov);
      n += 2;
   }
   return n;
}

/* the rectangle from window parameter t0 to t1 as row pieces, split where
 * its minor edges (centre +- h) cross a row edge
 */
static GLuint
emit_cover_span(struct impact_cmdbuf *cb, struct impact_vsrc *s, const struct aa_seg *g,
                GLfloat t0, GLfloat t1, GLfloat cov)
{
   const GLfloat dn = g->nb - g->na;
   GLfloat y = g->na + t0 * dn, t = t0;
   const GLfloat yend = g->na + t1 * dn;
   const GLfloat dir = (t1 > t0) == (dn > 0.0f) ? 1.0f : -1.0f;
   GLuint n = 0;

   if (fabsf(dn) < 1e-6f)
      return emit_cover_rows(cb, s, g, t0, t1, cov);
   while ((yend - y) * dir > 1e-5f) {
      GLfloat e1, e2, ny, nt;

      if (dir > 0.0f) {
         e1 = floorf(y - g->h + 1e-5f) + 1.0f + g->h;
         e2 = floorf(y + g->h + 1e-5f) + 1.0f - g->h;
         ny = MIN3(e1, e2, yend);
      } else {
         e1 = ceilf(y - g->h - 1e-5f) - 1.0f + g->h;
         e2 = ceilf(y + g->h - 1e-5f) - 1.0f - g->h;
         ny = MAX3(e1, e2, yend);
      }
      nt = (ny - g->na) / dn;
      n += emit_cover_rows(cb, s, g, t, nt, cov);
      y = ny;
      t = nt;
   }
   return n;
}

/* window position of x in run direction coordinates: a column edge a
 * quarter into the next column, the same columns by the centre and the
 * truncating end rule, whichever rounding the transform adds
 */
static GLfloat
aa_window_major(GLfloat sgn, GLfloat x)
{
   return sgn * x + (x == floorf(x) ? 0.25f : 0.0f);
}

/* a piece from x0 to x1 in run direction coordinates (sgn * major axis) */
static GLuint
emit_aa_piece(struct impact_cmdbuf *cb, struct impact_vsrc *s, const struct aa_seg *g,
              GLfloat sgn, GLfloat x0, GLfloat x1, GLfloat cov)
{
   const GLfloat dm = g->mb - g->ma;
   const GLfloat t0 = (aa_window_major(sgn, x0) - g->ma) / dm;
   const GLfloat t1 = (aa_window_major(sgn, x1) - g->ma) / dm;

   if (cov < 1e-6f || x1 <= x0)
      return 0;
   if (g->cover)
      return emit_cover_span(cb, s, g, t0, t1, cov);
   emit_aa_point(cb, s, g, t0, 0.0f, cov);
   emit_aa_point(cb, s, g, t1, 0.0f, cov);
   return 2;
}

/*
 * A run from window parameter t0 to t1.  A major-axis column belongs to a
 * line piece by the GE's rule (AA lines: columns floor(x0) .. floor(x1) - 1
 * on the board), so contiguous lines and strip joins take each column once;
 * at a pattern transition (cap0 / cap1) the partly covered column goes as a
 * piece of its own from column edge to edge with the covered fraction in
 * alpha.  Line ends keep the GE's rule: the board's blend truncates each
 * piece's contribution (line-smooth-coverage's four quarter pieces of 31.875
 * read 124 for 128), whole-column ownership sums exactly.  A transition in
 * the column of an uncapped end is left to the rule as well (the next line
 * of a strip may own that column).
 */
static GLuint
emit_aa_run(struct impact_cmdbuf *cb, struct impact_vsrc *s, const struct aa_seg *g,
            GLfloat t0, GLfloat t1, bool cap0, bool cap1)
{
   const GLfloat dm = g->mb - g->ma, sgn = dm >= 0.0f ? 1.0f : -1.0f;
   const GLfloat x0 = sgn * (g->ma + t0 * dm), x1 = sgn * (g->ma + t1 * dm);
   const GLfloat c0 = floorf(x0), c1 = floorf(x1);
   GLfloat a = x0, b = x1;
   GLuint n = 0;

   if (c0 == c1) {
      if (cap0 && cap1)
         return emit_aa_piece(cb, s, g, sgn, c0, c0 + 1.0f, x1 - x0);
      cap0 = cap1 = false;
   }
   if (cap0) {
      n += emit_aa_piece(cb, s, g, sgn, c0, c0 + 1.0f, c0 + 1.0f - x0);
      a = c0 + 1.0f;
   }
   if (cap1) {
      n += emit_aa_piece(cb, s, g, sgn, c1, c1 + 1.0f, x1 - c1);
      b = c1;
   }
   return n + emit_aa_piece(cb, s, g, sgn, a, b, 1.0f);
}

/* One line from vertex a to b, stippled in on runs of the pattern (the
 * distance goes on in imp->line_stip_dist).  Returns the vertices sent.
 */
static GLuint
emit_aa_line(struct impact_context *imp, struct vertex_buffer *VB,
             struct impact_vsrc *s, GLuint a, GLuint b)
{
   struct gl_context *ctx = &imp->glCtx;
   struct impact_cmdbuf *cb = &imp->cmd;
   const GLvector4f *clip = VB->ClipPtr;
   const GLfloat *c0 = (const GLfloat *)((const GLubyte *) clip->data + a * clip->stride);
   const GLfloat *c1 = (const GLfloat *)((const GLubyte *) clip->data + b * clip->stride);
   const GLfloat n0 = c0[2] + c0[3], n1 = c1[2] + c1[3];
   const bool stipple = ctx->Line.StippleFlag;
   const GLuint factor = ctx->Line.StippleFactor;
   const GLushort pattern = stipple ? ctx->Line.StipplePattern : 0xffff;
   const bool cover = s->aa_mode == AA_COVERAGE;
   struct aa_seg g;
   GLfloat ca[4], cb_[4], wa[2], wb[2], dx, dy, len, d, d0, end, run0 = 0.0f;
   GLuint sent = 0;
   bool on = false;
   unsigned k;

   memset(&g, 0, sizeof(g));
   g.a = a;
   g.b = b;
   memcpy(g.c0, c0, sizeof(g.c0));
   memcpy(g.c1, c1, sizeof(g.c1));
   g.sb = 1.0f;
   g.col_t = -1.0f;
   if (ctx->Light.ShadeModel == GL_FLAT)
      g.col_t = ctx->Light.ProvokingVertex == GL_FIRST_VERTEX_CONVENTION ? 0.0f : 1.0f;

   /* the near plane first: the stipple counts from the visible start */
   if (n0 < 0.0f && n1 < 0.0f)
      return 0;
   if (n0 < 0.0f)
      g.sa = n0 / (n0 - n1);
   else if (n1 < 0.0f)
      g.sb = n0 / (n0 - n1);
   for (k = 0; k < 4; k++) {
      ca[k] = c0[k] + g.sa * (c1[k] - c0[k]);
      cb_[k] = c0[k] + g.sb * (c1[k] - c0[k]);
   }
   g.wa = ca[3];
   g.wb = cb_[3];
   if (g.wa <= 0.0f || g.wb <= 0.0f) {
      /* no window length: the visible part as one line */
      emit_aa_point(cb, s, &g, 0.0f, 0.0f, 1.0f);
      emit_aa_point(cb, s, &g, 1.0f, 0.0f, 1.0f);
      return 2;
   }
   _mesa_get_viewport_xform(ctx, 0, g.scale, g.tr);
   for (k = 0; k < 2; k++) {
      wa[k] = ca[k] / g.wa * g.scale[k] + g.tr[k];
      wb[k] = cb_[k] / g.wb * g.scale[k] + g.tr[k];
   }
   dx = wb[0] - wa[0];
   dy = wb[1] - wa[1];
   len = sqrtf(dx * dx + dy * dy);
   if (len <= 0.0f)
      return 0;
   g.axis = fabsf(dx) >= fabsf(dy) ? 0 : 1;
   g.ma = wa[g.axis];
   g.mb = wb[g.axis];
   g.na = wa[!g.axis];
   g.nb = wb[!g.axis];
   g.cover = cover && g.scale[0] != 0.0f && g.scale[1] != 0.0f;
   g.h = CLAMP(ctx->Line.Width, ctx->Const.MinLineWidthAA, ctx->Const.MaxLineWidthAA) *
         0.5f * len / fabsf(g.mb - g.ma);
   g.inv = ctx->_ModelProjectMatrix.inv;

   /* a distance carried a rounding step below a unit end starts no run */
   d = stipple ? imp->line_stip_dist : 0.0f;
   if (fabsf(d - roundf(d)) < 1e-4f)
      d = roundf(d);
   d0 = d;
   end = d + len;
   while (d < end) {
      const GLuint bit = stipple ? (GLuint) d / factor : 0;
      const GLfloat next = stipple ? MIN2((GLfloat)((bit + 1) * factor), end) : end;

      if (pattern >> (bit & 15) & 1) {
         if (!on)
            run0 = d;
         on = true;
      } else if (on) {
         sent += emit_aa_run(cb, s, &g, (run0 - d0) / len, (d - d0) / len, run0 > d0, true);
         on = false;
      }
      d = next;
   }
   if (on)
      sent += emit_aa_run(cb, s, &g, (run0 - d0) / len, 1.0f, run0 > d0, false);
   if (stipple)
      imp->line_stip_dist = fmodf(end, 16.0f * factor);
   return sent;
}

/* A line primitive (part) as independent lines, the GE's stipple (and with
 * coverage its AA and width) off around them; strips and loops carry the
 * stipple distance, GL_LINES and glBegin restart it (tnl t_vb_rendertmp.h)
 */
static void
emit_aa_prim(struct impact_context *imp, struct vertex_buffer *VB,
             struct impact_vsrc *s, const struct _mesa_prim *prim)
{
   struct gl_context *ctx = &imp->glCtx;
   struct impact_cmdbuf *cb = &imp->cmd;
   GLuint start = prim->start, count = prim->count, j, begin_pos, n = 0;
   const GLenum mode = prim->mode;
   bool close = false;

   if (mode == GL_LINE_LOOP && !(prim->begin && prim->end)) {
      close = prim->end;
      if (!prim->begin) {
         start++;
         count = count ? count - 1 : 0;
      }
   } else if (mode == GL_LINE_LOOP) {
      close = count > 2;
   }
   if (count < 2)
      return;
   if (prim->begin)
      imp->line_stip_dist = 0.0f;

   impact_op1(cb, IMP_OP_LINE_STIPPLE_ENABLE, 0);
   if (s->aa_mode == AA_COVERAGE) {
      impact_op1(cb, IMP_OP_LINE_SMOOTH, 0);
      impact_op1(cb, IMP_OP_LINE_WIDTH, impact_fui(1.0f));
   }
   impact_op0(cb, prim_begin[GL_LINES]);
   begin_pos = cb->used - 1;
   for (j = start + 1; j < start + count; j += mode == GL_LINES ? 2 : 1) {
      const bool strip = mode != GL_LINES;

      if (!strip)
         imp->line_stip_dist = 0.0f;
      n += emit_aa_line(imp, VB, s, vidx(VB, j - 1), vidx(VB, j));
      if (cb->used > IMPACT_FLUSH_WORDS) {
         if (n)
            impact_op0(cb, prim_end[GL_LINES]);
         else
            cb->used = begin_pos;
         impact_flush_cmds(imp);
         impact_op0(cb, prim_begin[GL_LINES]);
         begin_pos = cb->used - 1;
         n = 0;
      }
   }
   if (close)
      n += emit_aa_line(imp, VB, s, vidx(VB, start + count - 1), vidx(VB, prim->start));
   if (n)
      impact_op0(cb, prim_end[GL_LINES]);
   else
      cb->used = begin_pos;
   if (s->aa_mode == AA_COVERAGE) {
      impact_op1(cb, IMP_OP_LINE_WIDTH, impact_fui(ctx->Line.Width));
      impact_op1(cb, IMP_OP_LINE_SMOOTH, 1);
   }
   impact_op1(cb, IMP_OP_LINE_STIPPLE_ENABLE, ctx->Line.StippleFlag);
   /* the GE's current colour is the last piece's now */
   s->last_c = NULL;
   if (s->use_color && !s->color.stride && !s->use_spec)
      emit_color(cb, s, 0);
}

/* constant attributes go once as current values [T, feedback restore] */
static void
emit_consts(struct impact_cmdbuf *cb, struct impact_vsrc *s)
{
   if (s->use_color && !s->color.stride && !s->use_spec)
      emit_color(cb, s, 0);
   if (s->use_normal && !s->normal.stride)
      emit_normal(cb, s, 0);
   if (s->use_tex && !s->tex.stride)
      emit_tex(cb, s, 0);
}

/* a primitive's vertex count n at which it can end and start again with
 * the vertices overlap() names, equal to the unsplit primitive (strips
 * after an even number of triangles keep their facing, as vbo's splits)
 */
static bool
split_point(GLenum mode, GLuint n)
{
   switch (mode) {
   case GL_POINTS:
      return true;
   case GL_LINES:
      return !(n % 2);
   case GL_TRIANGLES:
      return !(n % 3);
   case GL_QUADS:
      return !(n % 4);
   case GL_LINE_STRIP:
      return n >= 2;
   case GL_TRIANGLE_STRIP:
   case GL_QUAD_STRIP:
      return n >= 4 && !(n % 2);
   case GL_TRIANGLE_FAN:
      return n >= 3;
   default:
      return false;		/* polygons: edges of a split outline differ */
   }
}

/*
 * Vertices start .. start + count of an open primitive; above the
 * submission size it ends at the next split point, the submission goes
 * out and the primitive begins again with its last vertices (a fan with
 * its centre, the part's first vertex: vbo copies it there)
 */
static void
emit_run(struct impact_context *imp, struct vertex_buffer *VB, struct impact_vsrc *s,
         GLenum mode, GLuint first, GLuint start, GLuint count)
{
   struct impact_cmdbuf *cb = &imp->cmd;
   GLuint j;

   for (j = start; j < start + count; j++) {
      if (cb->used > IMPACT_FLUSH_WORDS && !imp->dl_capture && j >= start + 2 &&
          split_point(mode, imp->prim_total)) {
         impact_op0(cb, prim_end[mode]);
         impact_flush_cmds(imp);
         impact_op0(cb, prim_begin[mode]);
         imp->prim_begin_pos = cb->used - 1;
         imp->prim_total = 0;
         switch (mode) {
         case GL_LINE_STRIP:
            emit_vertex(cb, s, vidx(VB, j - 1));
            imp->prim_total = 1;
            break;
         case GL_TRIANGLE_STRIP:
         case GL_QUAD_STRIP:
            emit_vertex(cb, s, vidx(VB, j - 2));
            emit_vertex(cb, s, vidx(VB, j - 1));
            imp->prim_total = 2;
            break;
         case GL_TRIANGLE_FAN:
            emit_vertex(cb, s, vidx(VB, first));
            emit_vertex(cb, s, vidx(VB, j - 1));
            imp->prim_total = 2;
            break;
         default:
            break;
         }
      }
      emit_vertex(cb, s, vidx(VB, j));
      imp->prim_total++;
   }
}

static void
emit_prims(struct impact_context *imp, struct vertex_buffer *VB,
           struct impact_vsrc *s)
{
   struct impact_cmdbuf *cb = &imp->cmd;
   GLuint i, j;

   if (!s->no_consts)
      emit_consts(cb, s);

   for (i = 0; i < VB->PrimitiveCount; i++) {
      const struct _mesa_prim *prim = &VB->Primitive[i];
      GLuint start = prim->start, count = prim->count;
      GLenum mode = prim->mode;
      bool close = false, cont;

      if (!count || mode > GL_POLYGON || (s->polys_only && mode < GL_TRIANGLES))
         continue;
      if (s->aa_mode != AA_NONE && is_line_mode(mode)) {
         impact_prim_close(imp);
         emit_aa_prim(imp, VB, s, prim);
         if (cb->used > IMPACT_FLUSH_WORDS)
            impact_flush_cmds(imp);
         continue;
      }

      /*
       * libGLcore sends one Begin/End per glBegin/glEnd [T]: a part Mesa's
       * vertex buffer split leaves open stays open, its continuation goes
       * on after the vertices copied into it, without a new Begin
       */
      if (mode != GL_LINE_LOOP) {
         cont = !prim->begin && imp->prim_mode == (int) mode;
         /* at the submission size the primitive ends and starts again with
          * the vertices vbo copied into this part (kernel limit 1 Mi words)
          */
         if (cont && cb->used > IMPACT_FLUSH_WORDS && !imp->dl_capture) {
            impact_prim_close(imp);
            impact_flush_cmds(imp);
            cont = false;
         }
         if (!cont)
            impact_prim_close(imp);
         /*
          * display lists pad a part below the minimum to it with its last
          * index (vbo_save "Duplicate the last vertex for incomplete
          * primitives"): taken off again, the part then trims to nothing
          */
         if (VB->Elts && count <= min_count(mode))
            while (count > 1 && VB->Elts[start + count - 1] == VB->Elts[start + count - 2])
               count--;
         if (cont) {
            GLuint skip = MIN2(copied_count(mode, imp->prim_part), count);

            imp->prim_part = count;
            start += skip;
            count -= skip;
         } else {
            if (prim->end || imp->face_pass) {
               count = trim_count(mode, count);
               if (!count)
                  continue;
            }
            imp->prim_part = count;
            impact_op0(cb, prim_begin[mode]);
            imp->prim_begin_pos = cb->used - 1;
            imp->prim_total = 0;
         }
         emit_run(imp, VB, s, mode, prim->start, start, count);
         if (prim->end) {
            impact_op0(cb, prim_end[mode]);
            imp->prim_mode = -1;
         } else {
            imp->prim_mode = mode;
         }
         if (imp->prim_mode < 0 && cb->used > IMPACT_FLUSH_WORDS && !imp->dl_capture)
            impact_flush_cmds(imp);
         continue;
      }
      impact_prim_close(imp);

      /* a split line loop: strip, closed by tnl's copy of the first vertex */
      if (mode == GL_LINE_LOOP && !(prim->begin && prim->end)) {
         mode = GL_LINE_STRIP;
         close = prim->end;
         if (!prim->begin) {
            start++;
            count--;
         }
      }
      count = trim_count(mode, count);
      if (!count)
         continue;

      impact_op0(cb, prim_begin[mode]);
      for (j = start; j < start + count; j++)
         emit_vertex(cb, s, vidx(VB, j));
      if (close)
         emit_vertex(cb, s, vidx(VB, prim->start));
      impact_op0(cb, prim_end[mode]);

      if (cb->used > IMPACT_FLUSH_WORDS && !imp->dl_capture)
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
      impact_state_clobber(imp, IMPACT_ST_LIGHT | IMPACT_ST_MATERIAL);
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

/*
 * Bring-up A/B against the vendor stream: IMPACT_REPLAY=<file of hex words>
 * sends the file's GE words in place of every hardware T&L draw (e.g.
 * libGLcore's words for the same primitives from an irixemu capture)
 */
static bool
replay_words(struct impact_context *imp)
{
   static uint32_t *w;
   static unsigned n, loaded;

   if (!loaded) {
      const char *path = getenv("IMPACT_REPLAY");
      FILE *f = path ? fopen(path, "r") : NULL;
      unsigned v, max = 0;

      loaded = 1;
      while (f && fscanf(f, "%x", &v) == 1) {
         if (n == max) {
            uint32_t *nw = realloc(w, (max = max ? 2 * max : 1024) * sizeof(*w));

            if (!nw)
               break;
            w = nw;
         }
         w[n++] = v;
      }
      if (f)
         fclose(f);
      if (path)
         fprintf(stderr, "impact: replaying %u words from %s per draw\n", n, path);
   }
   if (!n)
      return false;
   memcpy(impact_cmd_space(&imp->cmd, n), w, n * sizeof(*w));
   return true;
}

static bool
vb_has_polys(const struct vertex_buffer *VB)
{
   GLuint i;

   for (i = 0; i < VB->PrimitiveCount; i++)
      if (VB->Primitive[i].count && VB->Primitive[i].mode >= GL_TRIANGLES &&
          VB->Primitive[i].mode <= GL_POLYGON)
         return true;
   return false;
}

/* a polygon offset split (impact_offset_face_split): the FILL faces, then the
 * others; each pass ends its primitives, a split part starts anew with tnl's
 * copied vertices
 */
static void
emit_draw(struct impact_context *imp, struct vertex_buffer *VB, struct impact_vsrc *s)
{
   unsigned pass;

   if (!impact_offset_face_split(&imp->glCtx) || !vb_has_polys(VB)) {
      emit_prims(imp, VB, s);
      return;
   }
   impact_prim_close(imp);
   for (pass = IMPACT_FACES_FILL; pass <= IMPACT_FACES_OTHER; pass++) {
      imp->face_pass = pass;
      imp->dirty |= IMPACT_ST_POLYGON;
      impact_validate_state(imp);
      s->polys_only = pass == IMPACT_FACES_OTHER;
      emit_prims(imp, VB, s);
      impact_prim_close(imp);
   }
   imp->face_pass = 0;
   s->polys_only = false;
   imp->dirty |= IMPACT_ST_POLYGON;
}

static GLboolean
impact_run_hwtcl(struct gl_context *ctx, struct tnl_pipeline_stage *stage)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
   struct impact_vsrc s;
   bool texgen_normals;
   /* GE selection: positions and clipping only, every draw on the GE T&L path */
   const bool sel = impact_select_on(imp);

   /* feedback, software selection, user framebuffers and fallbacks: tnl + swrast */
   if (!sel && (ctx->RenderMode != GL_RENDER || !_mesa_is_winsys_fbo(ctx->DrawBuffer) ||
                impact_check_fallback(imp))) {
      impact_prim_close(imp);
      return GL_TRUE;
   }
   /* AA lines are drawn from window positions: tnl's clip coordinates */
   if (!sel && (!impact_hw_tcl_possible(ctx) ||
                (aa_line_mode(ctx) != AA_NONE && vb_has_lines(VB)))) {
      impact_prim_close(imp);
      impact_set_tcl_mode(imp, IMPACT_TCL_SW);
      return GL_TRUE;
   }
   if (!VB->Count || (!sel && scissor_empty(ctx)))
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

   if (replay_words(imp))
      return GL_FALSE;
   emit_draw(imp, VB, &s);
   return GL_FALSE;
}

/* a draw array (or vbo's current value) as GE source; false: not GLfloat */
static bool
direct_attr(struct gl_context *ctx, gl_vert_attrib attr, struct impact_attr *a,
            struct gl_buffer_object **bo, unsigned *nbo)
{
   bool ub;
   const struct gl_vertex_array_object *vao = ctx->Array._DrawVAO;
   const struct gl_array_attributes *at;
   const struct gl_vertex_buffer_binding *b;
   const GLubyte *ptr;

   if (ctx->Array._DrawVAOEnabledAttribs & VERT_BIT(attr)) {
      at = _mesa_draw_array_attrib(vao, attr);
      b = &vao->BufferBinding[at->BufferBindingIndex];
   } else {
      at = _vbo_current_attrib(ctx, attr);
      b = _vbo_current_binding(ctx);
   }
   /* colours also as normalized GLubyte, 3 or 4 components */
   ub = attr == VERT_ATTRIB_COLOR0 && at->Format.Type == GL_UNSIGNED_BYTE &&
        at->Format.Normalized && at->Format.Size >= 3;
   if ((at->Format.Type != GL_FLOAT && !ub) || at->Format.Doubles || at->Format.Integer)
      return false;
   if (b->BufferObj) {
      /* mapped as tnl's bind_inputs does, unmapped after the draw */
      if (!b->BufferObj->Mappings[MAP_INTERNAL].Pointer) {
         ctx->Driver.MapBufferRange(ctx, 0, b->BufferObj->Size, GL_MAP_READ_BIT,
                                    b->BufferObj, MAP_INTERNAL);
         bo[(*nbo)++] = b->BufferObj;
      }
      ptr = (const GLubyte *) b->BufferObj->Mappings[MAP_INTERNAL].Pointer +
            b->Offset + at->RelativeOffset;
   } else {
      ptr = at->Ptr;
   }
   a->data = (const GLfloat *) ptr;
   a->stride = b->Stride;
   a->size = at->Format.Size;
   a->ub = ub;
   a->bgra = ub && at->Format.Format == GL_BGRA;
   a->bo = b->BufferObj;
   return true;
}

/* the draw's indices as 32-bit, each prim's basevertex added; NULL: tnl takes it */
static const GLuint *
direct_elts(struct impact_context *imp, const struct _mesa_prim *prim, unsigned nr_prims,
            const struct _mesa_index_buffer *ib, unsigned end, struct gl_buffer_object **bo,
            unsigned *nbo)
{
   struct gl_context *ctx = &imp->glCtx;
   const GLubyte *ptr;
   bool rebase = false;
   unsigned i, j;

   if (ib->obj) {
      if (!_mesa_bufferobj_mapped(ib->obj, MAP_INTERNAL)) {
         ptr = ctx->Driver.MapBufferRange(ctx, (GLsizeiptr) ib->ptr, end << ib->index_size_shift,
                                          GL_MAP_READ_BIT, ib->obj, MAP_INTERNAL);
         bo[(*nbo)++] = ib->obj;
      } else {
         ptr = ADD_POINTERS(ib->obj->Mappings[MAP_INTERNAL].Pointer, ib->ptr);
      }
   } else {
      ptr = ib->ptr;
   }
   if (!ptr)
      return NULL;
   for (i = 0; i < nr_prims; i++)
      rebase |= prim[i].basevertex != 0;
   if (ib->index_size_shift == 2 && !rebase)
      return (const GLuint *) ptr;

   if (end > imp->elts_size) {
      GLuint *e = realloc(imp->elts, end * sizeof(GLuint));

      if (!e)
         return NULL;
      imp->elts = e;
      imp->elts_size = end;
   }
   for (i = 0; i < nr_prims; i++) {
      const int bv = prim[i].basevertex;

      for (j = prim[i].start; j < prim[i].start + prim[i].count; j++)
         imp->elts[j] = (ib->index_size_shift == 2 ? ((const GLuint *) ptr)[j] :
                         ib->index_size_shift == 1 ? ((const GLushort *) ptr)[j] :
                         ptr[j]) + bv;
   }
   return imp->elts;
}

/*
 * Display-list draws as kernel command lists (LIST_CREATE): the words of a
 * draw of closed primitives from one buffer object, kept by the kernel and
 * run by one exec packet 0x00080c08 {handle, 0}, as libGLcore's CallList DMA
 * (3D reference §5.11).  Keyed by the buffer objects (held: never reused
 * while cached), the primitives and the state the words depend on.
 */
#define IMPACT_DL_MAX_PRIMS	64
#define IMPACT_DL_MAX		256

struct impact_dl {
   struct gl_buffer_object *vbo, *ibo;
   const void *ib_ptr;
   const void *data[4];		/* pos, colour, normal, tex arrays in the list's buffer */
   unsigned nr_prims, ib_shift, flags;
   GLfloat nscale;
   uint32_t handle;		/* 0: the kernel took no list */
   struct _mesa_prim prims[];
};

static uint32_t
dl_hash(const void *key)
{
   const struct impact_dl *d = key;
   uint32_t h = _mesa_hash_data(&d->vbo, sizeof(d->vbo));
   unsigned i;

   h = _mesa_hash_data_with_seed(&d->ibo, sizeof(d->ibo), h);
   h = _mesa_hash_data_with_seed(&d->ib_ptr, sizeof(d->ib_ptr), h);
   h = _mesa_hash_data_with_seed(d->data, sizeof(d->data), h);
   h = _mesa_hash_data_with_seed(&d->flags, sizeof(d->flags), h);
   for (i = 0; i < d->nr_prims; i++) {
      h = _mesa_hash_data_with_seed(&d->prims[i].start, sizeof(GLuint), h);
      h = _mesa_hash_data_with_seed(&d->prims[i].count, sizeof(GLuint), h);
   }
   return h;
}

static bool
dl_equal(const void *a, const void *b)
{
   const struct impact_dl *x = a, *y = b;
   unsigned i;

   if (x->vbo != y->vbo || x->ibo != y->ibo || x->ib_ptr != y->ib_ptr ||
       memcmp(x->data, y->data, sizeof(x->data)) ||
       x->nr_prims != y->nr_prims || x->ib_shift != y->ib_shift ||
       x->flags != y->flags || x->nscale != y->nscale)
      return false;
   for (i = 0; i < x->nr_prims; i++)
      if (x->prims[i].mode != y->prims[i].mode || x->prims[i].start != y->prims[i].start ||
          x->prims[i].count != y->prims[i].count ||
          x->prims[i].basevertex != y->prims[i].basevertex)
         return false;
   return true;
}

static void
dl_free_entry(struct hash_entry *he)
{
   struct impact_dl *d = (struct impact_dl *) he->key;
   struct impact_context *imp = he->data;
   struct drm_impact_list_destroy req = { .handle = d->handle };

   if (d->handle)
      drmIoctl(imp->cmd.fd, DRM_IOCTL_IMPACT_LIST_DESTROY, &req);
   _mesa_reference_buffer_object(&imp->glCtx, &d->vbo, NULL);
   _mesa_reference_buffer_object(&imp->glCtx, &d->ibo, NULL);
   free(d);
}

void
impact_dl_flush(struct impact_context *imp)
{
   if (!imp->dl_cache)
      return;
   _mesa_hash_table_clear(imp->dl_cache, dl_free_entry);
}

void
impact_dl_fini(struct impact_context *imp)
{
   if (!imp->dl_cache)
      return;
   _mesa_hash_table_destroy(imp->dl_cache, dl_free_entry);
   imp->dl_cache = NULL;
}

static uint32_t
dl_flags(const struct impact_vsrc *s)
{
   return s->use_color | s->use_normal << 1 | s->use_tex << 2 | s->replace << 3 |
          s->tex_size << 6 | s->color.ub << 9 | s->color.bgra << 10 |
          !s->color.stride << 11 | !s->normal.stride << 12 | !s->tex.stride << 13 |
          s->pos.size << 14 | s->color.size << 17 | s->tex.size << 20 | s->normal.size << 23;
}

/*
 * A display list's draw: vbo_save binds the list's own VAO (name ~0, as
 * vbo's immediate-mode VAO and the empty VAO, which are not lists).  Its
 * buffer is not written after the compile; any other buffer may be
 * (ListState.CallDepth is 1 outside lists too).
 */
static bool
dl_playback(struct gl_context *ctx)
{
   const struct gl_vertex_array_object *vao = ctx->Array._DrawVAO;

   return vao && vao->Name == ~0u && vao != vbo_context(ctx)->VAO &&
          vao != ctx->Array._EmptyVAO;
}

static const void *
dl_array(const struct impact_attr *a, bool used)
{
   return used && a->stride ? a->data : NULL;
}

/* the attribute from the draw's buffer object or constant */
static bool
dl_attr_ok(const struct impact_attr *a, bool used, const struct gl_buffer_object *vbo)
{
   return !used || !a->stride || a->bo == vbo;
}

static bool
dl_draw(struct impact_context *imp, const struct _mesa_prim *prim, unsigned nr_prims,
        const struct _mesa_index_buffer *ib, struct vertex_buffer *vb, struct impact_vsrc *s)
{
   struct gl_context *ctx = &imp->glCtx;
   struct impact_cmdbuf *cb = &imp->cmd;
   struct gl_buffer_object *vbo = (struct gl_buffer_object *) s->pos.bo;
   union {
      struct impact_dl d;
      char space[sizeof(struct impact_dl) + IMPACT_DL_MAX_PRIMS * sizeof(struct _mesa_prim)];
   } k;
   struct drm_impact_list_create req;
   struct hash_entry *he;
   struct impact_dl *d;
   unsigned i, start;
   uint32_t *p;

   if (!imp->screen->cmd_lists || (IMPACT_DEBUG & IMPACT_DEBUG_NO_LISTS) ||
       !dl_playback(ctx) || !vbo || nr_prims > IMPACT_DL_MAX_PRIMS ||
       (ib && !ib->obj) || impact_offset_face_split(ctx) ||
       !dl_attr_ok(&s->color, s->use_color, vbo) || !dl_attr_ok(&s->normal, s->use_normal, vbo) ||
       !dl_attr_ok(&s->tex, s->use_tex, vbo))
      return false;
   for (i = 0; i < nr_prims; i++)
      if (!prim[i].begin || !prim[i].end)
         return false;

   memset(&k.d, 0, sizeof(k.d));
   k.d.vbo = vbo;
   k.d.ibo = ib ? ib->obj : NULL;
   k.d.ib_ptr = ib ? ib->ptr : NULL;
   k.d.ib_shift = ib ? ib->index_size_shift : 0;
   k.d.data[0] = dl_array(&s->pos, true);
   k.d.data[1] = dl_array(&s->color, s->use_color);
   k.d.data[2] = dl_array(&s->normal, s->use_normal);
   k.d.data[3] = dl_array(&s->tex, s->use_tex);
   k.d.nr_prims = nr_prims;
   k.d.flags = dl_flags(s);
   k.d.nscale = s->nscale;
   memcpy(k.d.prims, prim, nr_prims * sizeof(*prim));

   if (!imp->dl_cache) {
      imp->dl_cache = _mesa_hash_table_create(NULL, dl_hash, dl_equal);
      if (!imp->dl_cache)
         return false;
   }
   he = _mesa_hash_table_search(imp->dl_cache, &k.d);
   impact_prim_close(imp);
   emit_consts(cb, s);
   cb->cur_color_ok = cb->cur_normal_ok = false;
   if (he) {
      d = (struct impact_dl *) he->key;
      if (!d->handle) {
         s->no_consts = true;
         emit_prims(imp, vb, s);
         return true;
      }
      p = impact_cmd_space(cb, 3);
      p[0] = IMP_HQ_DL_EXEC;
      p[1] = d->handle;
      p[2] = 0;
      imp->prim_mode = -1;
      return true;
   }

   /* first run: the words go out as usual and become the list */
   start = cb->used;
   imp->dl_capture = true;
   s->no_consts = true;
   emit_prims(imp, vb, s);
   imp->dl_capture = false;
   cb->cur_color_ok = cb->cur_normal_ok = false;

   if (_mesa_hash_table_num_entries(imp->dl_cache) >= IMPACT_DL_MAX)
      impact_dl_flush(imp);
   d = malloc(sizeof(*d) + nr_prims * sizeof(*prim));
   if (!d)
      return true;
   memcpy(d, &k.d, sizeof(*d) + nr_prims * sizeof(*prim));
   d->vbo = d->ibo = NULL;
   _mesa_reference_buffer_object(ctx, &d->vbo, k.d.vbo);
   _mesa_reference_buffer_object(ctx, &d->ibo, k.d.ibo);
   memset(&req, 0, sizeof(req));
   req.words = (uintptr_t) (cb->words + start);
   req.ndw = cb->used - start;
   d->handle = req.ndw && !drmIoctl(cb->fd, DRM_IOCTL_IMPACT_LIST_CREATE, &req) ? req.handle : 0;
   _mesa_hash_table_insert(imp->dl_cache, d, imp);
   return true;
}

/*
 * GE T&L draws straight from the draw's arrays (and indices), as
 * impact_run_hwtcl takes them from tnl's vertex buffer: tnl's per-draw import
 * of every attribute (bind_inputs, 5 % of Q2) left out.  Per-vertex materials,
 * vertex programs, instanced draws, primitive restart and prims whose index
 * ranges overlap with different base vertices go through tnl.
 */
static bool
impact_draw_direct(struct gl_context *ctx, const struct _mesa_prim *prim,
                   unsigned nr_prims, const struct _mesa_index_buffer *ib,
                   bool primitive_restart, unsigned num_instances, unsigned base_instance)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   struct gl_buffer_object *bo[5];
   struct vertex_buffer vb;
   struct impact_vsrc s;
   unsigned nbo = 0, i, end = 0;
   bool lines = false, texgen_normals, ok = true;
   const bool sel = impact_select_on(imp);

   if ((IMPACT_DEBUG & IMPACT_DEBUG_TNL_DRAW) || num_instances != 1 || base_instance ||
       primitive_restart || (!sel && (ctx->RenderMode != GL_RENDER ||
                                      !_mesa_is_winsys_fbo(ctx->DrawBuffer))) ||
       ctx->VertexProgram._VPMode != VP_MODE_FF ||
       (ctx->Array._DrawVAOEnabledAttribs & VERT_BIT_MAT_ALL))
      return false;
   for (i = 0; i < nr_prims; i++) {
      if (!ib && prim[i].basevertex)
         return false;
      /* one index array for all prims: their basevertex must agree */
      if (ib && i && prim[i].basevertex != prim[0].basevertex)
         return false;
      lines |= prim[i].count && is_line_mode(prim[i].mode);
      end = MAX2(end, prim[i].start + prim[i].count);
   }
   if (!_mesa_check_conditional_render(ctx))
      return true;

   impact_prepare_render(imp);
   if (!sel && (impact_check_fallback(imp) || !impact_hw_tcl_possible(ctx) ||
                (lines && aa_line_mode(ctx) != AA_NONE)))
      return false;

   texgen_normals = ctx->Texture.FixedFuncUnit[0].TexGenEnabled &&
                    (ctx->Texture.FixedFuncUnit[0]._GenFlags & TEXGEN_SPHERE_MAP);
   memset(&s, 0, sizeof(s));
   s.use_normal = ctx->Light.Enabled || texgen_normals;
   memset(&vb, 0, sizeof(vb));
   if (!direct_attr(ctx, VERT_ATTRIB_POS, &s.pos, bo, &nbo) ||
       !direct_attr(ctx, VERT_ATTRIB_COLOR0, &s.color, bo, &nbo) ||
       !direct_attr(ctx, VERT_ATTRIB_TEX0, &s.tex, bo, &nbo) ||
       (s.use_normal && !direct_attr(ctx, VERT_ATTRIB_NORMAL, &s.normal, bo, &nbo)) ||
       (ib && end && !(vb.Elts = (GLuint *) direct_elts(imp, prim, nr_prims, ib, end, bo, &nbo))))
      ok = false;

   if (ok && end && (sel || !scissor_empty(ctx))) {
      impact_set_tcl_mode(imp, IMPACT_TCL_HW);
      update_replace(imp);
      impact_validate_state(imp);

      s.use_color = true;
      s.replace = imp->tex_replace;
      s.use_tex = impact_texture_enabled(ctx);
      s.nscale = s.use_normal ? rescale_factor(ctx) : 1.0f;
      s.tex_size = tex_coord_size(ctx);
      vb.Primitive = (struct _mesa_prim *) prim;
      vb.PrimitiveCount = nr_prims;
      vb.Count = end;
      if (!replay_words(imp) && !dl_draw(imp, prim, nr_prims, ib, &vb, &s))
         emit_draw(imp, &vb, &s);
   }
   for (i = 0; i < nbo; i++)
      ctx->Driver.UnmapBuffer(ctx, bo[i], MAP_INTERNAL);
   return ok;
}

void
impact_draw(struct gl_context *ctx, const struct _mesa_prim *prim, unsigned nr_prims,
            const struct _mesa_index_buffer *ib, bool index_bounds_valid,
            bool primitive_restart, unsigned restart_index, unsigned min_index,
            unsigned max_index, unsigned num_instances, unsigned base_instance)
{
   if (!impact_draw_direct(ctx, prim, nr_prims, ib, primitive_restart, num_instances,
                           base_instance))
      _tnl_draw(ctx, prim, nr_prims, ib, index_bounds_valid, primitive_restart,
                restart_index, min_index, max_index, num_instances, base_instance);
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
   s.aa_mode = aa_line_mode(ctx);

   emit_draw(imp, VB, &s);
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

/* Evaluators on the GE (3D reference §4.9, §5.10 item 6) [T]: map
 * descriptors 0xb030 (1D) / 0xb144 (2D, word 0 AUTO_NORMAL) with {order(s),
 * dim, bytes} for vertex, texcoord, colour, normal; per enabled map the
 * parameters 0xb218 / 0xb324 {map * 4, u1, u2, 1/(u2-u1), ...} (map 0
 * vertex, 1 colour, 2 normal, 3 texcoord) and the control points as a raw
 * block, component-planar with u running fastest; grids 0xae10 / 0xaf20,
 * meshes 0xa90c / 0xaa18.  VERTEX_4 overrides VERTEX_3, the largest
 * texcoord map wins, index maps send nothing.  Everything is sent at each
 * mesh (cached), so AUTO_NORMAL changes reach the board, which IRIX's lazy
 * descriptor does not do.  EvalCoord/EvalPoint inside Begin/End are
 * evaluated by vbo; IMPACT_DEBUG=sweval takes vbo for the meshes too.
 */
struct impact_emap {
   unsigned index, dim;
   const struct gl_1d_map *m1;
   const struct gl_2d_map *m2;
};

static unsigned
eval_maps(const struct gl_context *ctx, bool two_d, struct impact_emap e[4])
{
   const struct gl_eval_attrib *a = &ctx->Eval;
   const struct gl_evaluators *m = &ctx->EvalMap;
   unsigned n = 0;

#define MAP(on1, on2, map1, map2, idx, d) \
   if (two_d ? a->on2 : a->on1) { \
      e[n].index = idx; e[n].dim = d; \
      e[n].m1 = &m->map1; e[n].m2 = &m->map2; n++; }

   if (two_d ? a->Map2Vertex4 : a->Map1Vertex4) {
      MAP(Map1Vertex4, Map2Vertex4, Map1Vertex4, Map2Vertex4, 0, 4)
   } else {
      MAP(Map1Vertex3, Map2Vertex3, Map1Vertex3, Map2Vertex3, 0, 3)
   }
   MAP(Map1Color4, Map2Color4, Map1Color4, Map2Color4, 1, 4)
   MAP(Map1Normal, Map2Normal, Map1Normal, Map2Normal, 2, 3)
   if (two_d ? a->Map2TextureCoord4 : a->Map1TextureCoord4) {
      MAP(Map1TextureCoord4, Map2TextureCoord4, Map1Texture4, Map2Texture4, 3, 4)
   } else if (two_d ? a->Map2TextureCoord3 : a->Map1TextureCoord3) {
      MAP(Map1TextureCoord3, Map2TextureCoord3, Map1Texture3, Map2Texture3, 3, 3)
   } else if (two_d ? a->Map2TextureCoord2 : a->Map1TextureCoord2) {
      MAP(Map1TextureCoord2, Map2TextureCoord2, Map1Texture2, Map2Texture2, 3, 2)
   } else {
      MAP(Map1TextureCoord1, Map2TextureCoord1, Map1Texture1, Map2Texture1, 3, 1)
   }
#undef MAP
   return n;
}

/* descriptor slot of a map: vertex 0, texcoord 1, colour 2, normal 3 */
static unsigned
desc_slot(unsigned index)
{
   static const unsigned slot[4] = { 0, 2, 3, 1 };

   return slot[index];
}

static void
emit_eval_state(struct impact_context *imp, bool two_d)
{
   struct gl_context *ctx = &imp->glCtx;
   struct impact_cmdbuf *cb = &imp->cmd;
   struct impact_emap e[4];
   const unsigned n = eval_maps(ctx, two_d, e);
   uint32_t desc[17];
   unsigned k, i, j, c;

   memset(desc, 0, sizeof(desc));
   if (two_d)
      desc[0] = ctx->Eval.AutoNormal;
   for (k = 0; k < n; k++) {
      uint32_t *d = two_d ? desc + 1 + 4 * desc_slot(e[k].index) :
                            desc + 3 * desc_slot(e[k].index);

      if (two_d) {
         d[0] = e[k].m2->Uorder;
         d[1] = e[k].m2->Vorder;
         d[2] = e[k].dim;
         d[3] = 4 * e[k].m2->Uorder * e[k].m2->Vorder * e[k].dim;
      } else {
         d[0] = e[k].m1->Order;
         d[1] = e[k].dim;
         d[2] = 4 * e[k].m1->Order * e[k].dim;
      }
   }
   impact_opv(cb, two_d ? 0xb1 : 0xb0, two_d ? 17 : 12, desc);

   for (k = 0; k < n; k++) {
      const unsigned dim = e[k].dim;
      uint32_t *p;

      if (two_d) {
         const struct gl_2d_map *m = e[k].m2;
         const unsigned uo = m->Uorder, vo = m->Vorder, np = uo * vo * dim;
         const float prm[9] = {
            0, m->u1, m->u2, m->du, m->v1, m->v2, m->dv, 0, 0
         };
         uint32_t w[9];

         memcpy(w, prm, sizeof(w));
         w[0] = 4 * e[k].index;
         w[7] = w[8] = np;
         impact_opv(cb, 0xb3, 9, w);
         p = impact_raw(cb, np);
         for (c = 0; c < dim; c++)
            for (j = 0; j < vo; j++)
               for (i = 0; i < uo; i++)
                  *p++ = impact_fui(m->Points[(i * vo + j) * dim + c]);
      } else {
         const struct gl_1d_map *m = e[k].m1;
         const unsigned np = m->Order * dim;
         const float prm[6] = { 0, m->u1, m->u2, m->du, 0, 0 };
         uint32_t w[6];

         memcpy(w, prm, sizeof(w));
         w[0] = 4 * e[k].index;
         w[4] = w[5] = np;
         impact_opv(cb, 0xb2, 6, w);
         p = impact_raw(cb, np);
         for (c = 0; c < dim; c++)
            for (i = 0; i < m->Order; i++)
               *p++ = impact_fui(m->Points[i * dim + c]);
      }
   }
}

/* GE evaluation needs the GE vertex path with a vertex map of the traced
 * orders (up to 8) and no CPU-side colour or normal adjustments
 */
static bool
eval_on_ge(struct gl_context *ctx, bool two_d)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   struct impact_emap e[4];
   unsigned n, k;

   if (IMPACT_DEBUG & IMPACT_DEBUG_SW_EVAL)
      return false;
   FLUSH_VERTICES(ctx, 0, 0);
   impact_prim_close(imp);
   impact_prepare_render(imp);
   if (ctx->NewState)
      _mesa_update_state(ctx);
   if ((impact_select_on(imp) ? false :
        ctx->RenderMode != GL_RENDER || !_mesa_is_winsys_fbo(ctx->DrawBuffer) ||
        impact_check_fallback(imp) || !impact_hw_tcl_possible(ctx) ||
        replace_mode(ctx) != IMPACT_REPLACE_NONE || scissor_empty(ctx)) ||
       rescale_factor(ctx) != 1.0f)
      return false;
   n = eval_maps(ctx, two_d, e);
   if (!n || e[0].index)
      return false;
   for (k = 0; k < n; k++)
      if ((two_d ? MAX2(e[k].m2->Uorder, e[k].m2->Vorder) : e[k].m1->Order) > 8)
         return false;

   impact_set_tcl_mode(imp, IMPACT_TCL_HW);
   update_replace(imp);
   impact_validate_state(imp);
   return true;
}

/* current colour, normal and texcoord: the GE takes them where no map is */
static void
emit_eval_current(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;
   const GLfloat *c = ctx->Current.Attrib[VERT_ATTRIB_COLOR0];
   const GLfloat *nrm = ctx->Current.Attrib[VERT_ATTRIB_NORMAL];
   const GLfloat *t = ctx->Current.Attrib[VERT_ATTRIB_TEX0];
   uint32_t *p = impact_cmd_space(&imp->cmd, 14);

   imp->cmd.cur_color_ok = imp->cmd.cur_normal_ok = false;
   p[0] = IMP_COLOR4F;
   p[1] = impact_fui(c[0]);
   p[2] = impact_fui(c[1]);
   p[3] = impact_fui(c[2]);
   p[4] = impact_fui(c[3]);
   p[5] = IMP_NORMAL3F;
   p[6] = impact_fui(nrm[0]);
   p[7] = impact_fui(nrm[1]);
   p[8] = impact_fui(nrm[2]);
   p[9] = IMP_TEXCOORD4F;
   p[10] = impact_fui(t[0]);
   p[11] = impact_fui(t[1]);
   p[12] = impact_fui(t[2]);
   p[13] = impact_fui(t[3]);
}

static void
emit_eval_mesh(struct impact_context *imp, bool two_d, const uint32_t *w,
               unsigned n)
{
   const unsigned start = imp->cmd.used;

   emit_eval_state(imp, two_d);
   impact_pp_end(&imp->cmd, IMPACT_PP_EVAL, start);
   emit_eval_current(imp);
   impact_opv(&imp->cmd, two_d ? 0xaa : 0xa9, n, w);
   if (imp->cmd.used > IMPACT_FLUSH_WORDS)
      impact_flush_cmds(imp);
}

static void GLAPIENTRY
impact_EvalMesh1(GLenum mode, GLint i1, GLint i2)
{
   GET_CURRENT_CONTEXT(ctx);

   if ((mode != GL_POINT && mode != GL_LINE) || !eval_on_ge(ctx, false)) {
      _mesa_EvalMesh1(mode, i1, i2);
      return;
   }
   if (i2 < i1)
      return;
   {
      const float g[4] = {
         0, ctx->Eval.MapGrid1u1, ctx->Eval.MapGrid1u2,
         (ctx->Eval.MapGrid1u2 - ctx->Eval.MapGrid1u1) / ctx->Eval.MapGrid1un
      };
      uint32_t gw[4];
      const uint32_t m[3] = { mode - GL_POINT, (uint32_t) i1, (uint32_t) (i2 - i1 + 1) };

      memcpy(gw, g, sizeof(gw));
      gw[0] = ctx->Eval.MapGrid1un;
      impact_opv(&IMPACT_CONTEXT(ctx)->cmd, 0xae, 4, gw);
      emit_eval_mesh(IMPACT_CONTEXT(ctx), false, m, 3);
   }
}

static void GLAPIENTRY
impact_EvalMesh2(GLenum mode, GLint i1, GLint i2, GLint j1, GLint j2)
{
   GET_CURRENT_CONTEXT(ctx);

   if ((mode != GL_POINT && mode != GL_LINE && mode != GL_FILL) ||
       !eval_on_ge(ctx, true)) {
      _mesa_EvalMesh2(mode, i1, i2, j1, j2);
      return;
   }
   if (i2 < i1 || j2 < j1)
      return;
   {
      const struct gl_eval_attrib *a = &ctx->Eval;
      const float g[8] = {
         0, a->MapGrid2u1, a->MapGrid2u2, (a->MapGrid2u2 - a->MapGrid2u1) / a->MapGrid2un,
         0, a->MapGrid2v1, a->MapGrid2v2, (a->MapGrid2v2 - a->MapGrid2v1) / a->MapGrid2vn
      };
      uint32_t gw[8];
      /* word 1 the constant 0x13 [T, meaning open] */
      const uint32_t m[6] = {
         mode - GL_POINT, 0x13, (uint32_t) i1, (uint32_t) (i2 - i1 + 1),
         (uint32_t) j1, (uint32_t) (j2 - j1 + 1)
      };

      memcpy(gw, g, sizeof(gw));
      gw[0] = a->MapGrid2un;
      gw[4] = a->MapGrid2vn;
      impact_opv(&IMPACT_CONTEXT(ctx)->cmd, 0xaf, 8, gw);
      emit_eval_mesh(IMPACT_CONTEXT(ctx), true, m, 6);
   }
}

/*
 * Clear values as libGLcore [T: irixemu clear set, octane-mxi-hw and
 * octane-sit]: each glClearColor / glClearDepth / glClearStencil call sends
 * its word, unchanged values too; colour clamped to [0, 1], stencil & 0xff.
 * Depth: libGLcore sends trunc(d * 0xffffff), but the GE rasterizes depth d
 * as d * 2^24 (board: clear 0.75 stored 0xbfffff, a quad at 0.75 drawn
 * 0xc00000), so depth EQUAL / LEQUAL against a clear failed (piglit
 * fbo-depthstencil clear); the word is the GE's d * 2^24, 1.0 as 0xffffff
 * [T 0.75, I rounding].  clear_sent[6] holds which of the three words the
 * GE has since the last clobber of the CLEARVAL atom.
 */
#define CLEAR_SENT_COLOR	1
#define CLEAR_SENT_DEPTH	2
#define CLEAR_SENT_STENCIL	4

static void (GLAPIENTRYP orig_ClearColor)(GLclampf, GLclampf, GLclampf, GLclampf);
static void (GLAPIENTRYP orig_ClearDepth)(GLclampd);
static void (GLAPIENTRYP orig_ClearStencil)(GLint);

static unsigned
clear_valid(struct impact_context *imp)
{
   return imp->atom_cache[ffs(IMPACT_ST_CLEARVAL) - 1].ok ? imp->clear_sent[6] : 0;
}

static void
clear_words(struct gl_context *ctx, uint32_t v[6])
{
   unsigned k;

   for (k = 0; k < 4; k++)
      v[k] = impact_fui(CLAMP(ctx->Color.ClearColor.f[k], 0.0f, 1.0f));
   v[4] = MIN2((uint32_t)(CLAMP(ctx->Depth.Clear, 0.0, 1.0) * 16777216.0), 0xffffff);
   v[5] = ctx->Stencil.Clear & 0xff;
}

static void
clear_send(struct impact_context *imp, unsigned what)
{
   struct impact_cmdbuf *cb = &imp->cmd;
   uint32_t v[6];

   impact_prim_close(imp);
   clear_words(&imp->glCtx, v);
   if (what & CLEAR_SENT_COLOR) {
      memcpy(imp->clear_sent, v, 4 * sizeof(v[0]));
      impact_opv(cb, IMP_OP_CLEAR_COLOR, 4, v);
   }
   if (what & CLEAR_SENT_DEPTH) {
      imp->clear_sent[4] = v[4];
      impact_op1(cb, IMP_OP_CLEAR_DEPTH, v[4]);
   }
   if (what & CLEAR_SENT_STENCIL) {
      imp->clear_sent[5] = v[5];
      impact_op1(cb, IMP_OP_CLEAR_STENCIL, v[5]);
   }
   imp->clear_sent[6] = clear_valid(imp) | what;
   imp->atom_cache[ffs(IMPACT_ST_CLEARVAL) - 1].ok = true;
}

static void GLAPIENTRY
impact_ClearColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a)
{
   GET_CURRENT_CONTEXT(ctx);

   FLUSH_VERTICES(ctx, 0, 0);
   orig_ClearColor(r, g, b, a);
   if (!_mesa_inside_begin_end(ctx))
      clear_send(IMPACT_CONTEXT(ctx), CLEAR_SENT_COLOR);
}

static void GLAPIENTRY
impact_ClearDepth(GLclampd d)
{
   GET_CURRENT_CONTEXT(ctx);

   FLUSH_VERTICES(ctx, 0, 0);
   orig_ClearDepth(d);
   if (!_mesa_inside_begin_end(ctx))
      clear_send(IMPACT_CONTEXT(ctx), CLEAR_SENT_DEPTH);
}

static void GLAPIENTRY
impact_ClearStencil(GLint st)
{
   GET_CURRENT_CONTEXT(ctx);

   FLUSH_VERTICES(ctx, 0, 0);
   orig_ClearStencil(st);
   if (!_mesa_inside_begin_end(ctx))
      clear_send(IMPACT_CONTEXT(ctx), CLEAR_SENT_STENCIL);
}

void
impact_init_eval(struct gl_context *ctx)
{
   SET_EvalMesh1(ctx->Exec, impact_EvalMesh1);
   SET_EvalMesh2(ctx->Exec, impact_EvalMesh2);
   orig_ClearColor = GET_ClearColor(ctx->Exec);
   orig_ClearDepth = GET_ClearDepth(ctx->Exec);
   orig_ClearStencil = GET_ClearStencil(ctx->Exec);
   SET_ClearColor(ctx->Exec, impact_ClearColor);
   SET_ClearDepth(ctx->Exec, impact_ClearDepth);
   SET_ClearStencil(ctx->Exec, impact_ClearStencil);
}

/* The buffers in the order colour, stencil, depth [T]; masks, scissor and the
 * draw buffer selection are GE state, libGLcore leaves blend, tests, logic
 * op, fog and stipple on (the GE's clear ignores them [T])
 */
static void
impactClear(struct gl_context *ctx, GLbitfield mask)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   struct impact_cmdbuf *cb = &imp->cmd;
   struct gl_framebuffer *fb = ctx->DrawBuffer;

   FLUSH_VERTICES(ctx, 0, 0);
   impact_prim_close(imp);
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

   /* buffers held on the host are cleared there and stay there; a host copy
    * of a full clear's buffer needs no readback first (span rendering
    * follows, it was in use)
    */
   impact_sw_adopt_cleared(imp, mask);
   {
      const GLbitfield host = mask & impact_sw_owned(imp);

      if (host) {
         _swrast_Clear(ctx, host);
         impact_sw_mark_dirty(imp, host);
         mask &= ~host;
         if (!mask)
            return;
      }
   }
   imp->sw_quiet = true;
   impact_validate_state(imp);
   imp->sw_quiet = false;
   /*
    * a value the GE lost with a clobber (context switch, new board objects)
    * or Mesa changed without the dispatch (glPopAttrib) before its buffer [I]
    */
   {
      const bool st = (mask & BUFFER_BIT_STENCIL) && fb->Visual.stencilBits;
      const bool dp = (mask & BUFFER_BIT_DEPTH) && fb->Visual.depthBits;
      const unsigned ok = clear_valid(imp);
      unsigned need = 0;
      uint32_t v[6];

      clear_words(ctx, v);
      if ((mask & BUFFER_BITS_COLOR) &&
          (!(ok & CLEAR_SENT_COLOR) || memcmp(v, imp->clear_sent, 4 * sizeof(v[0]))))
         need |= CLEAR_SENT_COLOR;
      if (dp && (!(ok & CLEAR_SENT_DEPTH) || v[4] != imp->clear_sent[4]))
         need |= CLEAR_SENT_DEPTH;
      if (st && (!(ok & CLEAR_SENT_STENCIL) || v[5] != imp->clear_sent[5]))
         need |= CLEAR_SENT_STENCIL;
      if (need)
         clear_send(imp, need);
   }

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
