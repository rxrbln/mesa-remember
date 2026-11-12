/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_tris.c
 * Software T&L primitives as pre-transformed vertex bursts.
 *
 * Unclipped strips, fans and line strips go out natively (0x8ae8 [1:0],
 * 3D-NOTES "Native strips and fans") where that saves stream dwords, all
 * else as lists like the vendor ICD.  Faces are culled on the CPU like the
 * ICD does, which also saves bus bandwidth on this PCI board; wide lines
 * and large points are drawn as triangles, the engine draws them one
 * pixel wide.
 */

#include <math.h>

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/colormac.h"
#include "main/macros.h"
#include "main/state.h"
#include "main/viewport.h"
#include "main/fbobject.h"
#include "util/u_endian.h"

#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"
#include "tnl/t_vertex.h"

#include "sis315_context.h"
#include "sis315_ioctl.h"
#include "sis315_ptex.h"
#include "sis315_span.h"
#include "sis315_state.h"
#include "sis315_tnlpack.h"
#include "sis315_tris.h"
#include "sis315_vbuf.h"
#include "sis315_xtex.h"

static void sis315RasterPrimitive(struct gl_context *ctx, enum sis315_prim prim);
static void sis315RenderPrimitive(struct gl_context *ctx, GLenum prim);

/* Primitive class of a GL primitive, wide lines and points as triangles */
static inline enum sis315_prim
sis315_hw_prim(const struct sis315_context *smesa, GLenum prim)
{
   if (prim == GL_POINTS)
      return smesa->wide_points ? SIS315_PRIM_TRIANGLES : SIS315_PRIM_POINTS;
   if (prim <= GL_LINE_STRIP)
      return smesa->wide_lines ? SIS315_PRIM_TRIANGLES : SIS315_PRIM_LINES;
   return SIS315_PRIM_TRIANGLES;
}

/***********************************************************************
 *                    Emit primitives into the burst                   *
 ***********************************************************************/

#define HAVE_QUADS 0
#define HAVE_LINES 1
#define HAVE_POINTS 1
#define CTX_ARG struct sis315_context *smesa
#define GET_VERTEX_DWORDS() smesa->vertex_size
#define ALLOC_VERTS(n, size) sis315AllocVerts(smesa, (n) * (size))
#undef LOCAL_VARS
#define LOCAL_VARS						\
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);		\
   const char *vertptr = (const char *) smesa->verts;
#define VERT(x) (sis315Vertex *)(vertptr + ((x) * vertsize * sizeof(int)))
#define VERTEX sis315Vertex
#undef TAG
#define TAG(x) sis315_##x
#include "tnl_dd/t_dd_triemit.h"
#undef TAG
#undef LOCAL_VARS

/* Signed area in the top-down window: positive is clockwise in GL terms */
static inline bool
sis315_culled_area(const struct sis315_context *smesa, float cc)
{
   unsigned back;

   if (!(cc != 0.0f))
      return true;
   back = (cc > 0.0f) ^ smesa->front_bit;
   return (smesa->cull_mask >> back) & 1;
}

static inline bool
sis315_culled(const struct sis315_context *smesa, const sis315Vertex *v0,
              const sis315Vertex *v1, const sis315Vertex *v2)
{
   const float ex = v0->v.x - v2->v.x, ey = v0->v.y - v2->v.y;
   const float fx = v1->v.x - v2->v.x, fy = v1->v.y - v2->v.y;

   return smesa->cull_mask && sis315_culled_area(smesa, ex * fy - ey * fx);
}

static void
sis315_tri(struct sis315_context *smesa, sis315Vertex *v0, sis315Vertex *v1,
           sis315Vertex *v2)
{
   if (!sis315_culled(smesa, v0, v1, v2))
      sis315_triangle(smesa, v0, v1, v2);
}

/* Facing from the diagonals like t_dd_tritmp.h: quad strips repeat
 * vertices, so one of the two triangles alone can be degenerate
 */
static inline bool
sis315_quad_culled(const struct sis315_context *smesa, const sis315Vertex *v0,
                   const sis315Vertex *v1, const sis315Vertex *v2,
                   const sis315Vertex *v3)
{
   const float ex = v2->v.x - v0->v.x, ey = v2->v.y - v0->v.y;
   const float fx = v3->v.x - v1->v.x, fy = v3->v.y - v1->v.y;

   return smesa->cull_mask && sis315_culled_area(smesa, ex * fy - ey * fx);
}

static void
sis315_quad_cull(struct sis315_context *smesa, sis315Vertex *v0,
                 sis315Vertex *v1, sis315Vertex *v2, sis315Vertex *v3)
{
   if (!sis315_quad_culled(smesa, v0, v1, v2, v3))
      sis315_quad(smesa, v0, v1, v2, v3);
}

/* Copy of v moved by dx, dy */
static inline uint32_t *
sis315_copy_moved(const struct sis315_context *smesa, uint32_t *vb,
                  const sis315Vertex *v, float dx, float dy)
{
   sis315Vertex *o = (sis315Vertex *) vb;

   memcpy(vb, v, smesa->vertex_size * 4);
   o->v.x += dx;
   o->v.y += dy;
   return vb + smesa->vertex_size;
}

/* GL wide lines: x major lines widened in y, y major in x */
static void
sis315_wide_line(struct sis315_context *smesa, sis315Vertex *v0,
                 sis315Vertex *v1)
{
   const float w = smesa->line_width * 0.5f;
   const float dx = v1->v.x - v0->v.x, dy = v1->v.y - v0->v.y;
   const float ox = fabsf(dx) >= fabsf(dy) ? 0.0f : w;
   const float oy = ox ? 0.0f : w;
   uint32_t *vb = sis315AllocVerts(smesa, 6 * smesa->vertex_size);

   /* v1 last in both triangles, the flat shading vertex */
   vb = sis315_copy_moved(smesa, vb, v0, -ox, -oy);
   vb = sis315_copy_moved(smesa, vb, v0, ox, oy);
   vb = sis315_copy_moved(smesa, vb, v1, -ox, -oy);
   vb = sis315_copy_moved(smesa, vb, v0, ox, oy);
   vb = sis315_copy_moved(smesa, vb, v1, ox, oy);
   sis315_copy_moved(smesa, vb, v1, -ox, -oy);
}

static void
sis315_wide_point(struct sis315_context *smesa, sis315Vertex *v0)
{
   const float r = smesa->point_size * 0.5f;
   uint32_t *vb = sis315AllocVerts(smesa, 6 * smesa->vertex_size);

   vb = sis315_copy_moved(smesa, vb, v0, -r, -r);
   vb = sis315_copy_moved(smesa, vb, v0, r, -r);
   vb = sis315_copy_moved(smesa, vb, v0, -r, r);
   vb = sis315_copy_moved(smesa, vb, v0, r, -r);
   vb = sis315_copy_moved(smesa, vb, v0, r, r);
   sis315_copy_moved(smesa, vb, v0, -r, r);
}

static void
sis315_line_any(struct sis315_context *smesa, sis315Vertex *v0,
                sis315Vertex *v1)
{
   if (smesa->wide_lines)
      sis315_wide_line(smesa, v0, v1);
   else
      sis315_line(smesa, v0, v1);
}

static void
sis315_point_any(struct sis315_context *smesa, sis315Vertex *v0)
{
   if (smesa->wide_points)
      sis315_wide_point(smesa, v0);
   else
      sis315_point(smesa, v0);
}

/* Clipped polygons as fans, the provoking vertex last */
static void
sis315_clipped_poly(struct gl_context *ctx, const GLuint *elts, GLuint n)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   const GLuint stride = smesa->vertex_size * sizeof(int);
   GLubyte *verts = smesa->verts;
   sis315Vertex *start = (sis315Vertex *) (verts + elts[0] * stride);
   GLuint i;

   for (i = 2; i < n; i++)
      sis315_tri(smesa, (sis315Vertex *) (verts + elts[i - 1] * stride),
                 (sis315Vertex *) (verts + elts[i] * stride), start);
}

/***********************************************************************
 *          Macros for t_dd_tritmp.h to draw basic primitives          *
 ***********************************************************************/

#define TRI(a, b, c)				\
do {						\
   if (DO_FALLBACK)				\
      smesa->draw_tri(smesa, a, b, c);		\
   else						\
      sis315_tri(smesa, a, b, c);		\
} while (0)

#define QUAD(a, b, c, d)			\
do {						\
   if (DO_FALLBACK) {				\
      smesa->draw_tri(smesa, a, b, d);		\
      smesa->draw_tri(smesa, b, c, d);		\
   } else					\
      sis315_quad_cull(smesa, a, b, c, d);	\
} while (0)

#define LINE(v0, v1)				\
do {						\
   if (DO_FALLBACK)				\
      smesa->draw_line(smesa, v0, v1);		\
   else						\
      sis315_line_any(smesa, v0, v1);		\
} while (0)

#define POINT(v0)				\
do {						\
   if (DO_FALLBACK)				\
      smesa->draw_point(smesa, v0);		\
   else						\
      sis315_point_any(smesa, v0);		\
} while (0)

/***********************************************************************
 *              Build render functions from dd templates               *
 ***********************************************************************/

#define SIS315_OFFSET_BIT	0x01
#define SIS315_TWOSIDE_BIT	0x02
#define SIS315_UNFILLED_BIT	0x04
#define SIS315_FALLBACK_BIT	0x08
#define SIS315_MAX_TRIFUNC	0x10

static struct {
   tnl_points_func points;
   tnl_line_func line;
   tnl_triangle_func triangle;
   tnl_quad_func quad;
} rast_tab[SIS315_MAX_TRIFUNC];

#define DO_FALLBACK (IND & SIS315_FALLBACK_BIT)
#define DO_OFFSET   (IND & SIS315_OFFSET_BIT)
#define DO_UNFILLED (IND & SIS315_UNFILLED_BIT)
#define DO_TWOSIDE  (IND & SIS315_TWOSIDE_BIT)
#define DO_FLAT      0
#define DO_TRI       1
#define DO_QUAD      1
#define DO_LINE      1
#define DO_POINTS    1
#define DO_FULL_QUAD 1

#define HAVE_SPEC   1
#define HAVE_BACK_COLORS  0
#define HAVE_HW_FLATSHADE 1
#define VERTEX sis315Vertex
#define TAB rast_tab

#define DEPTH_SCALE smesa->depth_scale
#define UNFILLED_TRI unfilled_tri
#define UNFILLED_QUAD unfilled_quad
#define VERT_X(_v) _v->v.x
#define VERT_Y(_v) _v->v.y
#define VERT_Z(_v) _v->v.z
#define AREA_IS_CCW(a) (a > 0)
#define GET_VERTEX(e) (smesa->verts + ((e) * smesa->vertex_size * sizeof(int)))

#define VERT_SET_RGBA(v, c)					\
do {								\
   GLubyte *color = (GLubyte *) &((v)->ui[4]);			\
   UNCLAMPED_FLOAT_TO_UBYTE(color[SIS315_B], (c)[2]);		\
   UNCLAMPED_FLOAT_TO_UBYTE(color[SIS315_G], (c)[1]);		\
   UNCLAMPED_FLOAT_TO_UBYTE(color[SIS315_R], (c)[0]);		\
   UNCLAMPED_FLOAT_TO_UBYTE(color[SIS315_A], (c)[3]);		\
} while (0)

#define VERT_COPY_RGBA(v0, v1) v0->ui[4] = v1->ui[4]

#define VERT_SET_SPEC(v, c)					\
do {								\
   if (specoffset != 0) {					\
      GLubyte *spec = (GLubyte *) &((v)->ui[specoffset]);	\
      UNCLAMPED_FLOAT_TO_UBYTE(spec[SIS315_B], (c)[2]);	\
      UNCLAMPED_FLOAT_TO_UBYTE(spec[SIS315_G], (c)[1]);	\
      UNCLAMPED_FLOAT_TO_UBYTE(spec[SIS315_R], (c)[0]);	\
   }								\
} while (0)
#define VERT_COPY_SPEC(v0, v1)					\
do {								\
   if (specoffset != 0)						\
      v0->ui[specoffset] = (v0->ui[specoffset] & 0xff000000) |	\
                           (v1->ui[specoffset] & 0x00ffffff);	\
} while (0)

#define VERT_SAVE_RGBA(idx)    color[idx] = v[idx]->ui[4]
#define VERT_RESTORE_RGBA(idx) v[idx]->ui[4] = color[idx]
#define VERT_SAVE_SPEC(idx)    if (specoffset != 0) spec[idx] = v[idx]->ui[specoffset]
#define VERT_RESTORE_SPEC(idx) if (specoffset != 0) v[idx]->ui[specoffset] = spec[idx]

#define LOCAL_VARS(n)						\
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);		\
   GLuint color[n] = { 0 };					\
   GLuint spec[n] = { 0 };					\
   GLuint specoffset = smesa->specoffset;			\
   (void) color; (void) spec; (void) specoffset;

/***********************************************************************
 *                Helpers for rendering unfilled primitives            *
 ***********************************************************************/

#define RASTERIZE(x) sis315RasterPrimitive(ctx, sis315_hw_prim(smesa, x))
#define RENDER_PRIMITIVE smesa->render_primitive
#define IND SIS315_FALLBACK_BIT
#define TAG(x) x
#include "tnl_dd/t_dd_unfilled.h"
#undef IND

/***********************************************************************
 *                      Generate GL render functions                   *
 ***********************************************************************/

#define IND (0)
#define TAG(x) x
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS315_OFFSET_BIT)
#define TAG(x) x##_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS315_TWOSIDE_BIT)
#define TAG(x) x##_twoside
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS315_TWOSIDE_BIT|SIS315_OFFSET_BIT)
#define TAG(x) x##_twoside_offset
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS315_UNFILLED_BIT)
#define TAG(x) x##_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS315_OFFSET_BIT|SIS315_UNFILLED_BIT)
#define TAG(x) x##_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS315_TWOSIDE_BIT|SIS315_UNFILLED_BIT)
#define TAG(x) x##_twoside_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS315_TWOSIDE_BIT|SIS315_OFFSET_BIT|SIS315_UNFILLED_BIT)
#define TAG(x) x##_twoside_offset_unfilled
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS315_FALLBACK_BIT)
#define TAG(x) x##_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS315_OFFSET_BIT|SIS315_FALLBACK_BIT)
#define TAG(x) x##_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS315_TWOSIDE_BIT|SIS315_FALLBACK_BIT)
#define TAG(x) x##_twoside_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS315_TWOSIDE_BIT|SIS315_OFFSET_BIT|SIS315_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS315_UNFILLED_BIT|SIS315_FALLBACK_BIT)
#define TAG(x) x##_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS315_OFFSET_BIT|SIS315_UNFILLED_BIT|SIS315_FALLBACK_BIT)
#define TAG(x) x##_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS315_TWOSIDE_BIT|SIS315_UNFILLED_BIT|SIS315_FALLBACK_BIT)
#define TAG(x) x##_twoside_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

#define IND (SIS315_TWOSIDE_BIT|SIS315_OFFSET_BIT|SIS315_UNFILLED_BIT| \
             SIS315_FALLBACK_BIT)
#define TAG(x) x##_twoside_offset_unfilled_fallback
#include "tnl_dd/t_dd_tritmp.h"

static void
init_rast_tab(void)
{
   init();
   init_offset();
   init_twoside();
   init_twoside_offset();
   init_unfilled();
   init_offset_unfilled();
   init_twoside_unfilled();
   init_twoside_offset_unfilled();
   init_fallback();
   init_offset_fallback();
   init_twoside_fallback();
   init_twoside_offset_fallback();
   init_unfilled_fallback();
   init_offset_unfilled_fallback();
   init_twoside_unfilled_fallback();
   init_twoside_offset_unfilled_fallback();
}

/***********************************************************************
 *                    Rasterization fallback helpers                   *
 ***********************************************************************/

/* Software primitive bounds from its top-down window vertices */
static void
sis315_sw_bounds(struct sis315_context *smesa, const sis315Vertex **v,
                 unsigned n)
{
   const float h = smesa->glCtx.DrawBuffer->Height;
   const float m = MAX2(smesa->line_width, smesa->point_size) * 0.5f + 2.0f;
   float x0 = v[0]->v.x, x1 = x0, y0 = v[0]->v.y, y1 = y0;
   unsigned i;
   int gx0, gy0;

   for (i = 1; i < n; i++) {
      x0 = MIN2(x0, v[i]->v.x);
      x1 = MAX2(x1, v[i]->v.x);
      y0 = MIN2(y0, v[i]->v.y);
      y1 = MAX2(y1, v[i]->v.y);
   }
   gx0 = (int) floorf(x0 - m);
   gy0 = (int) floorf(h - y1 - m);
   sis315SpanAddBounds(smesa, gx0, gy0, (int) ceilf(x1 + m) - gx0,
                       (int) ceilf(h - y0 + m) - gy0, false);
}

static void
sis315_fallback_tri(struct sis315_context *smesa, sis315Vertex *v0,
                    sis315Vertex *v1, sis315Vertex *v2)
{
   const sis315Vertex *bv[3] = { v0, v1, v2 };
   struct gl_context *ctx = &smesa->glCtx;
   SWvertex v[3];

   sis315FlushVertices(smesa);
   _swsetup_Translate(ctx, v0, &v[0]);
   _swsetup_Translate(ctx, v1, &v[1]);
   _swsetup_Translate(ctx, v2, &v[2]);
   sis315_sw_bounds(smesa, bv, 3);
   _swrast_render_start(ctx);
   _swrast_Triangle(ctx, &v[0], &v[1], &v[2]);
   _swrast_render_finish(ctx);
   sis315SpanClearBounds(smesa);
}

static void
sis315_fallback_line(struct sis315_context *smesa, sis315Vertex *v0,
                     sis315Vertex *v1)
{
   const sis315Vertex *bv[2] = { v0, v1 };
   struct gl_context *ctx = &smesa->glCtx;
   SWvertex v[2];

   sis315FlushVertices(smesa);
   _swsetup_Translate(ctx, v0, &v[0]);
   _swsetup_Translate(ctx, v1, &v[1]);
   sis315_sw_bounds(smesa, bv, 2);
   _swrast_render_start(ctx);
   _swrast_Line(ctx, &v[0], &v[1]);
   _swrast_render_finish(ctx);
   sis315SpanClearBounds(smesa);
}

/**********************************************************************/
/*               Render unclipped begin/end objects                   */
/**********************************************************************/

#define IND 0
#define V(x) (sis315Vertex *)(vertptr + ((x) * vertsize * sizeof(int)))
#define RENDER_POINTS(start, count)		\
   for ( ; start < count ; start++)		\
      POINT(V(ELT(start)))
#define RENDER_LINE(v0, v1)         LINE(V(v0), V(v1))
#define RENDER_TRI(v0, v1, v2)      TRI(V(v0), V(v1), V(v2))
#define RENDER_QUAD(v0, v1, v2, v3) QUAD(V(v0), V(v1), V(v2), V(v3))
#define INIT(x) sis315RenderPrimitive(ctx, x)
#undef LOCAL_VARS
#define LOCAL_VARS						\
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);		\
   const GLuint vertsize = smesa->vertex_size;			\
   const char *vertptr = (char *) smesa->verts;			\
   const GLuint * const elt = TNL_CONTEXT(ctx)->vb.Elts;	\
   (void) elt;
#define RESET_STIPPLE
#define RESET_OCCLUSION
#define PRESERVE_VB_DEFS
#define ELT(x) (x)
#define TAG(x) sis315_##x##_verts
#include "tnl/t_vb_rendertmp.h"
#undef ELT
#undef TAG
#define TAG(x) sis315_##x##_elts
#define ELT(x) elt[x]
#include "tnl/t_vb_rendertmp.h"

/**********************************************************************/
/*       Native strips and fans (3D-NOTES "Native strips and fans")   */
/**********************************************************************/

/* Vertex k of an unclipped GL primitive, loops close on vertex 0 */
struct sis315_seq {
   const GLubyte *verts;
   GLuint stride;
   const GLuint *elt;
   GLuint start, count;
};

static inline sis315Vertex *
seq_vert(const struct sis315_seq *q, GLuint k)
{
   const GLuint i = q->start + (k < q->count ? k : 0);

   return (sis315Vertex *) (q->verts + (q->elt ? q->elt[i] : i) * q->stride);
}

/* Flat shading inputs: colour and specular RGB (fog stays per vertex) */
static inline bool
seq_alike(const struct sis315_context *smesa, const sis315Vertex *a,
          const sis315Vertex *b)
{
   const unsigned so = smesa->specoffset;

   return a->ui[4] == b->ui[4] &&
          (!so || !((a->ui[so] ^ b->ui[so]) & 0x00ffffff));
}

static bool
seq_flat_ok(const struct sis315_context *smesa, const struct sis315_seq *q,
            enum sis315_flat_need need)
{
   GLuint k;

   if (need == SIS315_FLAT_PAIRS) {
      for (k = 3; k < q->count; k += 2)
         if (!seq_alike(smesa, seq_vert(q, k - 1), seq_vert(q, k)))
            return false;
   } else if (need == SIS315_FLAT_UNIFORM) {
      for (k = 1; k < q->count; k++)
         if (!seq_alike(smesa, seq_vert(q, 0), seq_vert(q, k)))
            return false;
   }
   return true;
}

/* m native vertices from seq vertex a on (fans: the centre is vertex 0) */
static void
seq_emit(struct sis315_context *smesa, enum sis315_topo topo, bool line,
         const struct sis315_seq *q, GLuint a, GLuint m)
{
   const GLuint vs = smesa->vertex_size;
   const bool fan = topo == SIS315_TOPO_FAN;
   unsigned pos = 0, first, n, j;
   GLuint i;

   while (sis315_native_next(topo, line, m, &pos, &first, &n)) {
      GLuint *vb = sis315AllocNative(smesa, topo, (n + fan) * vs);

      if (fan)
         COPY_DWORDS(i, vb, vs, seq_vert(q, 0));
      for (j = first; j < first + n; j++)
         COPY_DWORDS(i, vb, vs, seq_vert(q, a + j));
   }
}

/* Triangle t of a strip, fan or polygon in the order of t_vb_rendertmp.h */
static inline void
seq_tri(const struct sis315_seq *q, GLenum mode, GLuint t, sis315Vertex **v)
{
   const GLuint p = t & 1;

   if (mode == GL_TRIANGLE_STRIP) {
      v[0] = seq_vert(q, t + p);
      v[1] = seq_vert(q, t + 1 - p);
      v[2] = seq_vert(q, t + 2);
   } else if (mode == GL_TRIANGLE_FAN) {
      v[0] = seq_vert(q, 0);
      v[1] = seq_vert(q, t + 1);
      v[2] = seq_vert(q, t + 2);
   } else {
      v[0] = seq_vert(q, t + 1);
      v[1] = seq_vert(q, t + 2);
      v[2] = seq_vert(q, 0);
   }
}

/* Quad k of a quad strip in the order of t_vb_rendertmp.h */
static inline void
seq_quad(const struct sis315_seq *q, GLuint k, sis315Vertex **v)
{
   v[0] = seq_vert(q, 2 * k + 2);
   v[1] = seq_vert(q, 2 * k);
   v[2] = seq_vert(q, 2 * k + 1);
   v[3] = seq_vert(q, 2 * k + 3);
}

/*
 * CPU culling like the lists: runs of visible triangles (quads) go out
 * natively, strips start on an even triangle as the engine counts the
 * parity from the burst start, short runs as lists.
 */
static void
seq_emit_culled(struct sis315_context *smesa, GLenum mode,
                const struct sis315_seq *q)
{
   const enum sis315_topo topo = sis315_native_topo(mode);
   const bool quads = mode == GL_QUAD_STRIP;
   const GLuint nprim = quads ? (q->count - 2) / 2 : q->count - 2;
   sis315Vertex *v[4];
   GLuint t = 0, a, k;

   while (t < nprim) {
      for (a = t; t < nprim; t++) {
         if (quads) {
            seq_quad(q, t, v);
            if (sis315_quad_culled(smesa, v[0], v[1], v[2], v[3]))
               break;
         } else {
            seq_tri(q, mode, t, v);
            if (sis315_culled(smesa, v[0], v[1], v[2]))
               break;
         }
      }
      if (!quads && topo == SIS315_TOPO_STRIP && (a & 1) && a < t) {
         seq_tri(q, mode, a, v);
         sis315_triangle(smesa, v[0], v[1], v[2]);
         a++;
      }
      if (a < t) {
         /* Run vertices: strips from a, fans after the centre, quads 2a */
         const GLuint m = quads ? 2 * (t - a) + 2 : t - a + 2;

         if (sis315_native_worth(mode, m, smesa->vertex_size,
                                 sis315NativeOverhead(smesa))) {
            seq_emit(smesa, topo, false, q, quads ? 2 * a : a, m);
         } else {
            for (k = a; k < t; k++) {
               if (quads) {
                  seq_quad(q, k, v);
                  sis315_quad(smesa, v[0], v[1], v[2], v[3]);
               } else {
                  seq_tri(q, mode, k, v);
                  sis315_triangle(smesa, v[0], v[1], v[2]);
               }
            }
         }
      }
      t++;
   }
}

/* An unclipped strip, fan or line strip natively, false for the lists */
static bool
sis315_render_native(struct gl_context *ctx, GLenum mode, const GLuint *elt,
                     GLuint start, GLuint count, GLuint flags)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   const bool line = mode == GL_LINE_STRIP || mode == GL_LINE_LOOP;
   struct sis315_seq q;

   if (!smesa->strips || count <= start || (line && smesa->wide_lines) ||
       (mode == GL_LINE_LOOP &&
        (flags & (PRIM_BEGIN | PRIM_END)) != (PRIM_BEGIN | PRIM_END)) ||
       !sis315_native_worth(mode, count - start, smesa->vertex_size,
                            sis315NativeOverhead(smesa)))
      return false;

   q.verts = smesa->verts;
   q.stride = smesa->vertex_size * sizeof(GLuint);
   q.elt = elt;
   q.start = start;
   q.count = count - start;
   if (smesa->flat_shade &&
       (ctx->Light.ProvokingVertex != GL_LAST_VERTEX_CONVENTION_EXT ||
        !seq_flat_ok(smesa, &q, sis315_native_flat_need(mode, smesa->strips))))
      return false;

   sis315RenderPrimitive(ctx, mode);
   if (line || !smesa->cull_mask)
      seq_emit(smesa, sis315_native_topo(mode), line, &q, 0,
               sis315_native_vertices(mode, q.count));
   else
      seq_emit_culled(smesa, mode, &q);
   return true;
}

#define NATIVE(name, mode)						\
static void								\
sis315_native_##name##_verts(struct gl_context *ctx, GLuint start,	\
                             GLuint count, GLuint flags)		\
{									\
   if (!sis315_render_native(ctx, mode, NULL, start, count, flags))	\
      sis315_render_##name##_verts(ctx, start, count, flags);		\
}									\
static void								\
sis315_native_##name##_elts(struct gl_context *ctx, GLuint start,	\
                            GLuint count, GLuint flags)		\
{									\
   if (!sis315_render_native(ctx, mode, TNL_CONTEXT(ctx)->vb.Elts,	\
                             start, count, flags))			\
      sis315_render_##name##_elts(ctx, start, count, flags);		\
}

NATIVE(line_strip, GL_LINE_STRIP)
NATIVE(line_loop, GL_LINE_LOOP)
NATIVE(tri_strip, GL_TRIANGLE_STRIP)
NATIVE(tri_fan, GL_TRIANGLE_FAN)
NATIVE(quad_strip, GL_QUAD_STRIP)
NATIVE(poly, GL_POLYGON)

#define NATIVE_TAB(name, mode, kind) \
   sis315_render_tab_##kind[mode] = sis315_native_##name##_##kind

static void
init_native_tab(void)
{
   NATIVE_TAB(line_strip, GL_LINE_STRIP, verts);
   NATIVE_TAB(line_loop, GL_LINE_LOOP, verts);
   NATIVE_TAB(tri_strip, GL_TRIANGLE_STRIP, verts);
   NATIVE_TAB(tri_fan, GL_TRIANGLE_FAN, verts);
   NATIVE_TAB(quad_strip, GL_QUAD_STRIP, verts);
   NATIVE_TAB(poly, GL_POLYGON, verts);
   NATIVE_TAB(line_strip, GL_LINE_STRIP, elts);
   NATIVE_TAB(line_loop, GL_LINE_LOOP, elts);
   NATIVE_TAB(tri_strip, GL_TRIANGLE_STRIP, elts);
   NATIVE_TAB(tri_fan, GL_TRIANGLE_FAN, elts);
   NATIVE_TAB(quad_strip, GL_QUAD_STRIP, elts);
   NATIVE_TAB(poly, GL_POLYGON, elts);
}

/**********************************************************************/
/*  Indexed buffer mode (3D-NOTES "Vertex buffer and indexed buffer   */
/*  mode"): the vertex buffer once in video memory, triangle indices  */
/**********************************************************************/

/* Indexed when the triangle primitives of the vertex buffer save bytes */
static bool
sis315_vb_decide(struct gl_context *ctx)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   const struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
   unsigned inl = 0, nidx = 0, i;
   void *map;

   if (!smesa->vbuf.mode)
      return false;
   for (i = 0; i < VB->PrimitiveCount; i++) {
      const struct _mesa_prim *pr = &VB->Primitive[i];

      if (pr->mode < GL_TRIANGLES || !pr->count)
         continue;
      nidx += sis315_vbuf_tri_indices(pr->mode, pr->count);
      inl += sis315_vbuf_inline_vertices(pr->mode, pr->count, smesa->strips);
   }
   if (!nidx || !sis315_vbuf_worth(VB->Count, nidx, inl, smesa->vertex_size))
      return false;
   map = sis315VbufVertices(smesa, VB->Count, smesa->vertex_size);
   if (!map)
      return false;
   memcpy(map, smesa->verts, VB->Count * smesa->vertex_size * 4);
   sis315VbufDone(smesa);
   return true;
}

static bool
sis315_vb_indexed(struct gl_context *ctx)
{
   struct sis315_vbuf *vb = &SIS315_CONTEXT(ctx)->vbuf;

   if (vb->vb == SIS315_VBUF_UNDECIDED)
      vb->vb = sis315_vb_decide(ctx) ? SIS315_VBUF_USE : SIS315_VBUF_INLINE;
   return vb->vb == SIS315_VBUF_USE;
}

/* Triangles of the lists as indices, faces culled like the lists */
static inline void
sis315_idx_tri(struct sis315_context *smesa, const char *vertptr,
               GLuint vertsize, GLuint a, GLuint b, GLuint c)
{
   if (sis315_culled(smesa, V(a), V(b), V(c)) || !sis315AllocIdx(smesa, 3))
      return;
   sis315PutIdx(smesa, a);
   sis315PutIdx(smesa, b);
   sis315PutIdx(smesa, c);
}

/* Split like t_dd_triemit.h: v0 v1 v3, v1 v2 v3 */
static inline void
sis315_idx_quad(struct sis315_context *smesa, const char *vertptr,
                GLuint vertsize, GLuint a, GLuint b, GLuint c, GLuint d)
{
   if (sis315_quad_culled(smesa, V(a), V(b), V(c), V(d)) ||
       !sis315AllocIdx(smesa, 6))
      return;
   sis315PutIdx(smesa, a);
   sis315PutIdx(smesa, b);
   sis315PutIdx(smesa, d);
   sis315PutIdx(smesa, b);
   sis315PutIdx(smesa, c);
   sis315PutIdx(smesa, d);
}

#define RENDER_POINTS(start, count)		\
   for ( ; start < count ; start++)		\
      POINT(V(ELT(start)))
#define RENDER_LINE(v0, v1)         LINE(V(v0), V(v1))
#define RENDER_TRI(v0, v1, v2)      sis315_idx_tri(smesa, vertptr, vertsize, v0, v1, v2)
#define RENDER_QUAD(v0, v1, v2, v3) \
   sis315_idx_quad(smesa, vertptr, vertsize, v0, v1, v2, v3)
#define INIT(x) sis315RenderPrimitive(ctx, x)
#define LOCAL_VARS						\
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);		\
   const GLuint vertsize = smesa->vertex_size;			\
   const char *vertptr = (char *) smesa->verts;			\
   const GLuint * const elt = TNL_CONTEXT(ctx)->vb.Elts;	\
   (void) elt;
#define RESET_STIPPLE
#define RESET_OCCLUSION
#define PRESERVE_VB_DEFS
#define ELT(x) (x)
#define TAG(x) sis315_##x##_iverts
#include "tnl/t_vb_rendertmp.h"
#undef ELT
#undef TAG
#define TAG(x) sis315_##x##_ielts
#define ELT(x) elt[x]
#include "tnl/t_vb_rendertmp.h"

/* The render tabs before the indexed mode, the choice per vertex buffer */
static tnl_render_func sis315_inline_tab_verts[GL_POLYGON + 2];
static tnl_render_func sis315_inline_tab_elts[GL_POLYGON + 2];

#define VBUF(name, mode, kind)						\
static void								\
sis315_vbuf_##name##_##kind(struct gl_context *ctx, GLuint start,	\
                            GLuint count, GLuint flags)		\
{									\
   if (sis315_vb_indexed(ctx))						\
      sis315_render_tab_i##kind[mode](ctx, start, count, flags);	\
   else									\
      sis315_inline_tab_##kind[mode](ctx, start, count, flags);	\
}
#define VBUF_BOTH(name, mode) VBUF(name, mode, verts) VBUF(name, mode, elts)

VBUF_BOTH(triangles, GL_TRIANGLES)
VBUF_BOTH(tri_strip, GL_TRIANGLE_STRIP)
VBUF_BOTH(tri_fan, GL_TRIANGLE_FAN)
VBUF_BOTH(quads, GL_QUADS)
VBUF_BOTH(quad_strip, GL_QUAD_STRIP)
VBUF_BOTH(poly, GL_POLYGON)

#define VBUF_TAB(name, mode) do {					\
   sis315_render_tab_verts[mode] = sis315_vbuf_##name##_verts;		\
   sis315_render_tab_elts[mode] = sis315_vbuf_##name##_elts;		\
} while (0)

static void
init_vbuf_tab(void)
{
   memcpy(sis315_inline_tab_verts, sis315_render_tab_verts,
          sizeof(sis315_inline_tab_verts));
   memcpy(sis315_inline_tab_elts, sis315_render_tab_elts,
          sizeof(sis315_inline_tab_elts));
   VBUF_TAB(triangles, GL_TRIANGLES);
   VBUF_TAB(tri_strip, GL_TRIANGLE_STRIP);
   VBUF_TAB(tri_fan, GL_TRIANGLE_FAN);
   VBUF_TAB(quads, GL_QUADS);
   VBUF_TAB(quad_strip, GL_QUAD_STRIP);
   VBUF_TAB(poly, GL_POLYGON);
}

/**********************************************************************/
/*                    Choose render functions                         */
/**********************************************************************/

#define DD_TRI_LIGHT_TWOSIDE (1 << 1)
#define DD_TRI_UNFILLED      (1 << 2)
#define DD_TRI_STIPPLE       (1 << 4)
#define DD_TRI_OFFSET        (1 << 5)
#define DD_LINE_STIPPLE      (1 << 7)
#define DD_POINT_SMOOTH      (1 << 8)

/* Stipples and smooth points: the ICD's textures (sis315_xtex.c) or swrast */
#define LINE_FALLBACK (DD_LINE_STIPPLE)
#define TRI_FALLBACK (DD_TRI_STIPPLE)
#define ANY_FALLBACK_FLAGS (LINE_FALLBACK | TRI_FALLBACK | DD_POINT_SMOOTH)
#define ANY_RASTER_FLAGS (DD_TRI_LIGHT_TWOSIDE | DD_TRI_OFFSET | DD_TRI_UNFILLED)

void
sis315ChooseRenderState(struct gl_context *ctx)
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   const GLuint flags =
      ((ctx->Light.Enabled && ctx->Light.Model.TwoSide) ?
       DD_TRI_LIGHT_TWOSIDE : 0) |
      ((ctx->Polygon.FrontMode != GL_FILL ||
        ctx->Polygon.BackMode != GL_FILL) ? DD_TRI_UNFILLED : 0) |
      (ctx->Polygon.StippleFlag ? DD_TRI_STIPPLE : 0) |
      ((ctx->Polygon.OffsetPoint || ctx->Polygon.OffsetLine ||
        ctx->Polygon.OffsetFill) ? DD_TRI_OFFSET : 0) |
      (ctx->Line.StippleFlag ? DD_LINE_STIPPLE : 0) |
      (sis315XtexPointSmooth(ctx) ? DD_POINT_SMOOTH : 0);
   GLuint index = 0;

   if (smesa->Fallback)
      return;

   if (flags & (ANY_RASTER_FLAGS | ANY_FALLBACK_FLAGS)) {
      if (flags & DD_TRI_LIGHT_TWOSIDE)
         index |= SIS315_TWOSIDE_BIT;
      if (flags & DD_TRI_OFFSET)
         index |= SIS315_OFFSET_BIT;
      if (flags & DD_TRI_UNFILLED)
         index |= SIS315_UNFILLED_BIT;

      smesa->draw_point = sis315_point_any;
      smesa->draw_line = sis315_line_any;
      smesa->draw_tri = sis315_tri;
      if (flags & ANY_FALLBACK_FLAGS) {
         if (flags & LINE_FALLBACK)
            smesa->draw_line = sis315_fallback_line;
         if (flags & TRI_FALLBACK)
            smesa->draw_tri = sis315_fallback_tri;
         sis315XtexChooseRender(smesa, sis315_fallback_tri, sis315_fallback_line);
         index |= SIS315_FALLBACK_BIT;
      }
   }

   if (index != smesa->RenderIndex) {
      smesa->RenderIndex = index;

      tnl->Driver.Render.Points = rast_tab[index].points;
      tnl->Driver.Render.Line = rast_tab[index].line;
      tnl->Driver.Render.ClippedLine = rast_tab[index].line;
      tnl->Driver.Render.Triangle = rast_tab[index].triangle;
      tnl->Driver.Render.Quad = rast_tab[index].quad;

      if (index == 0) {
         tnl->Driver.Render.PrimTabVerts = sis315_render_tab_verts;
         tnl->Driver.Render.PrimTabElts = sis315_render_tab_elts;
      } else {
         tnl->Driver.Render.PrimTabVerts = _tnl_render_tab_verts;
         tnl->Driver.Render.PrimTabElts = _tnl_render_tab_elts;
         tnl->Driver.Render.ClippedPolygon = _tnl_RenderClippedPolygon;
      }
   }

   /* Clipped polygons need the face test only with culling */
   if (index == 0)
      tnl->Driver.Render.ClippedPolygon = smesa->cull_mask ?
         sis315_clipped_poly : sis315_fast_clipped_poly;
}

/**********************************************************************/
/*                 High level hooks for t_vb_render.c                 */
/**********************************************************************/

static void
sis315RasterPrimitive(struct gl_context *ctx, enum sis315_prim prim)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);

   if (smesa->hw_prim != prim) {
      sis315FlushVertices(smesa);
      smesa->hw_prim = prim;
   }
}

static void
sis315RenderPrimitive(struct gl_context *ctx, GLenum prim)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);

   smesa->render_primitive = prim;

   if (prim >= GL_TRIANGLES && (ctx->Polygon.FrontMode != GL_FILL ||
                                ctx->Polygon.BackMode != GL_FILL))
      return;
   sis315RasterPrimitive(ctx, sis315_hw_prim(smesa, prim));
}

#define EMIT_ATTR(ATTR, STYLE)						\
do {									\
   smesa->vertex_attrs[smesa->vertex_attr_count].attrib = (ATTR);	\
   smesa->vertex_attrs[smesa->vertex_attr_count].format = (STYLE);	\
   smesa->vertex_attr_count++;						\
} while (0)

#define EMIT_PAD(N)							\
do {									\
   smesa->vertex_attrs[smesa->vertex_attr_count].attrib = 0;		\
   smesa->vertex_attrs[smesa->vertex_attr_count].format = EMIT_PAD;	\
   smesa->vertex_attrs[smesa->vertex_attr_count].offset = (N);		\
   smesa->vertex_attr_count++;						\
} while (0)

/**********************************************************************/
/*          Projective texture coordinates (T1P / T2P vertices)       */
/**********************************************************************/

/* q of a coordinate array at vertex i, 1 without a q component */
static inline GLfloat
sis315_vb_q(const GLvector4f *v, GLuint i)
{
   if (!v || v->size < 4)
      return 1.0f;
   return ((const GLfloat *) ((const GLubyte *) v->data + i * v->stride))[3];
}

/*
 * The T1P vertex of the ICD (TRACE-NOTES "Projective texture
 * coordinates"): one rhw for all sets, so the sets' q must keep a fixed
 * ratio over the vertex buffer.  Sets *ref to the first set with q != 1;
 * returns 0 for affine, 1 for representable and -1 for unrelated q.
 */
static int
sis315_ptex_check(struct sis315_context *smesa, const struct vertex_buffer *VB,
                  GLbitfield64 inputs, unsigned *ref)
{
   const GLvector4f *tc[SIS315_MAX_TEXTURES];
   const GLuint n = VB->Count;
   GLfloat q0[SIS315_MAX_TEXTURES];
   GLuint i, k, r = ~0u;

   for (k = 0; k < smesa->nstages; k++) {
      const GLuint attr = _TNL_ATTRIB_TEX(smesa->tmu_source[k]);

      tc[k] = (inputs & BITFIELD64_BIT(attr)) ? VB->AttribPtr[attr] : NULL;
      if (r != ~0u || !tc[k] || tc[k]->size < 4)
         continue;
      for (i = 0; i < n; i++)
         if (sis315_vb_q(tc[k], i) != 1.0f)
            break;
      if (i < n)
         r = k;
   }
   if (r == ~0u)
      return 0;
   *ref = r;

   /* q_k * q_ref(0) == q_k(0) * q_ref within float rounding */
   for (k = 0; k < smesa->nstages; k++)
      q0[k] = sis315_vb_q(tc[k], 0);
   for (k = 0; k < smesa->nstages; k++) {
      if (k == r)
         continue;
      for (i = 1; i < n; i++) {
         const GLfloat x = sis315_vb_q(tc[k], i) * q0[r];
         const GLfloat y = q0[k] * sis315_vb_q(tc[r], i);

         if (fabsf(x - y) > (fabsf(x) + fabsf(y)) * (1.0f / 65536.0f))
            return -1;
      }
   }
   return 1;
}

/* Dword of coordinate set 0 in the vertex */
static inline unsigned
sis315_tex_dword(const struct sis315_context *smesa)
{
   return smesa->spec ? 6 : 5;
}

static void
sis315BuildVerticesPtex(struct gl_context *ctx, GLuint start, GLuint end,
                        GLuint newinputs)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
   const GLuint stride = smesa->vertex_size * 4;
   const GLvector4f *tc[SIS315_MAX_TEXTURES];
   GLfloat q[SIS315_MAX_TEXTURES];
   GLuint i, k;

   for (k = 0; k < SIS315_MAX_TEXTURES; k++)
      tc[k] = k < smesa->ntex ?
              VB->AttribPtr[_TNL_ATTRIB_TEX(smesa->tmu_source[k])] : NULL;
   _tnl_build_vertices(ctx, start, end, newinputs);
   for (i = start; i < end; i++) {
      for (k = 0; k < SIS315_MAX_TEXTURES; k++)
         q[k] = sis315_vb_q(tc[k], i);
      sis315_ptex_vertex((float *) (smesa->verts + i * stride),
                         sis315_tex_dword(smesa), smesa->ntex,
                         smesa->ptex_ref, q);
   }
}

static void
sis315InterpPtex(struct gl_context *ctx, GLfloat t, GLuint edst, GLuint eout,
                 GLuint ein, GLboolean force_boundary)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   const GLfloat (*clip)[4] = (const GLfloat (*)[4]) TNL_CONTEXT(ctx)->vb.ClipPtr->data;
   const GLuint stride = smesa->vertex_size * 4;

   _tnl_interp(ctx, t, edst, eout, ein, force_boundary);
   sis315_ptex_interp((float *) (smesa->verts + edst * stride),
                      (const float *) (smesa->verts + eout * stride),
                      (const float *) (smesa->verts + ein * stride),
                      clip[eout][3], clip[ein][3], t, sis315_tex_dword(smesa),
                      smesa->ntex);
}

/*
 * The vertex of _pSiS325RdrTriangleState: x y z rhw diffuse [specular
 * with the fog factor in alpha] [s0 t0] [s1 t1], host endian dwords.
 * Returns false for vertices the engine can not take.
 */
static bool
sis315SetVertexFormat(struct gl_context *ctx)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct vertex_buffer *VB = &tnl->vb;
   const GLbitfield64 index_bitset = tnl->render_inputs_bitset;
   const bool spec = (index_bitset & (BITFIELD64_BIT(_TNL_ATTRIB_COLOR1) |
                                      BITFIELD64_BIT(_TNL_ATTRIB_FOG))) != 0;
   unsigned i;
   int ptex;

   VB->AttribPtr[VERT_ATTRIB_POS] = VB->NdcPtr;
   smesa->vertex_attr_count = 0;

   EMIT_ATTR(_TNL_ATTRIB_POS, EMIT_4F_VIEWPORT);
#if UTIL_ARCH_LITTLE_ENDIAN
   EMIT_ATTR(_TNL_ATTRIB_COLOR0, EMIT_4UB_4F_BGRA);
#else
   EMIT_ATTR(_TNL_ATTRIB_COLOR0, EMIT_4UB_4F_ARGB);
#endif

   smesa->specoffset = 0;
   if (spec) {
      smesa->specoffset = 5;
#if UTIL_ARCH_LITTLE_ENDIAN
      if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_COLOR1))
         EMIT_ATTR(_TNL_ATTRIB_COLOR1, EMIT_3UB_3F_BGR);
      else
         EMIT_PAD(3);
      if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_FOG))
         EMIT_ATTR(_TNL_ATTRIB_FOG, EMIT_1UB_1F);
      else
         EMIT_PAD(1);
#else
      if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_FOG))
         EMIT_ATTR(_TNL_ATTRIB_FOG, EMIT_1UB_1F);
      else
         EMIT_PAD(1);
      if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_COLOR1))
         EMIT_ATTR(_TNL_ATTRIB_COLOR1, EMIT_3UB_3F_RGB);
      else
         EMIT_PAD(3);
#endif
   }

   for (i = 0; i < smesa->nstages; i++) {
      const GLuint attr = _TNL_ATTRIB_TEX(smesa->tmu_source[i]);

      if (index_bitset & BITFIELD64_BIT(attr))
         EMIT_ATTR(attr, EMIT_2F);
      else
         EMIT_PAD(2 * sizeof(GLfloat));
   }

   /* Projective sets as the T1P vertex, unrelated q per set in software */
   ptex = sis315_ptex_check(smesa, VB, index_bitset, &smesa->ptex_ref);
   if (ptex < 0)
      return false;
   smesa->ptex = ptex > 0;
   tnl->Driver.Render.BuildVertices = smesa->ptex ? sis315BuildVerticesPtex :
                                                    _tnl_build_vertices;
   tnl->Driver.Render.Interp = smesa->ptex ? sis315InterpPtex : _tnl_interp;

   if (spec != smesa->spec || smesa->ntex != smesa->nstages)
      sis315FlushVertices(smesa);
   smesa->spec = spec;
   smesa->ntex = smesa->nstages;

   smesa->vertex_size = _tnl_install_attrs(ctx, smesa->vertex_attrs,
                                           smesa->vertex_attr_count,
                                           smesa->ViewportMatrix.m, 0) / 4;
   smesa->verts = (GLubyte *) tnl->clipspace.vertex_buf;
   return true;
}

static void
sis315RenderStart(struct gl_context *ctx)
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);

   SIS315_CONTEXT(ctx)->vbuf.vb = SIS315_VBUF_UNDECIDED;
   if (!sis315SetVertexFormat(ctx)) {
      sis315Fallback(ctx, SIS315_FALLBACK_PTEX, GL_TRUE);
      tnl->Driver.Render.Start(ctx);
   }
}

static void
sis315RenderFinish(struct gl_context *ctx)
{
   if (SIS315_CONTEXT(ctx)->RenderIndex & SIS315_FALLBACK_BIT)
      _swrast_flush(ctx);
}

/**********************************************************************/
/*           Transition to/from hardware rasterization.               */
/**********************************************************************/

static const char * const fallbackStrings[] = {
   "Texture mode",
   "Draw buffer",
   "Stencil without Z24S8 buffer",
   "glRenderMode(selection or feedback)",
   "Blend function or equation",
   "no_rast",
   "Projective coordinates with unrelated q",
};

static const char *
getFallbackString(GLuint bit)
{
   int i = 0;

   while (bit > 1) {
      i++;
      bit >>= 1;
   }
   return fallbackStrings[i];
}

/*
 * Full software rasterization: the vertices of the pipeline run (the
 * viewport when clipped) bound the pixels swrast converts.
 */
static void
sis315SwRenderStart(struct gl_context *ctx)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
   const float m = MAX2(smesa->line_width, smesa->point_size) * 0.5f + 2.0f;
   float scale[3], translate[3], x0, y0, x1, y1;
   GLuint i;
   int gx0, gy0;

   if (_mesa_is_winsys_fbo(ctx->DrawBuffer) && VB->Count) {
      _mesa_get_viewport_xform(ctx, 0, scale, translate);
      x0 = translate[0] - fabsf(scale[0]);
      x1 = translate[0] + fabsf(scale[0]);
      y0 = translate[1] - fabsf(scale[1]);
      y1 = translate[1] + fabsf(scale[1]);
      if (!VB->ClipOrMask && VB->NdcPtr && VB->NdcPtr->size >= 2) {
         const GLubyte *p = (const GLubyte *) VB->NdcPtr->data;

         x0 = y0 = INFINITY;
         x1 = y1 = -INFINITY;
         for (i = 0; i < VB->Count; i++, p += VB->NdcPtr->stride) {
            const GLfloat *ndc = (const GLfloat *) p;
            const float x = ndc[0] * scale[0] + translate[0];
            const float y = ndc[1] * scale[1] + translate[1];

            x0 = MIN2(x0, x);
            x1 = MAX2(x1, x);
            y0 = MIN2(y0, y);
            y1 = MAX2(y1, y);
         }
      }
      gx0 = (int) floorf(x0 - m);
      gy0 = (int) floorf(y0 - m);
      sis315SpanAddBounds(smesa, gx0, gy0, (int) ceilf(x1 + m) - gx0,
                          (int) ceilf(y1 + m) - gy0, false);
   }
   smesa->sw_render_start(ctx);
}

static void
sis315SwRenderFinish(struct gl_context *ctx)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);

   smesa->sw_render_finish(ctx);
   sis315SpanClearBounds(smesa);
   /* The next vertex buffer chooses again */
   if (smesa->Fallback & SIS315_FALLBACK_PTEX)
      sis315Fallback(ctx, SIS315_FALLBACK_PTEX, GL_FALSE);
}

void
sis315Fallback(struct gl_context *ctx, GLuint bit, GLboolean mode)
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   const GLuint oldfallback = smesa->Fallback;

   if (mode) {
      smesa->Fallback |= bit;
      if (oldfallback == 0) {
         sis315FlushVertices(smesa);
         _swsetup_Wakeup(ctx);
         smesa->sw_render_start = tnl->Driver.Render.Start;
         smesa->sw_render_finish = tnl->Driver.Render.Finish;
         tnl->Driver.Render.Start = sis315SwRenderStart;
         tnl->Driver.Render.Finish = sis315SwRenderFinish;
         smesa->RenderIndex = ~0;
         if (SIS315_DEBUG & DEBUG_FALLBACKS)
            fprintf(stderr, "sis315: begin fallback 0x%x %s\n", bit,
                    getFallbackString(bit));
      }
   } else {
      smesa->Fallback &= ~bit;
      if (oldfallback == bit) {
         _swrast_flush(ctx);
         tnl->Driver.Render.Start = sis315RenderStart;
         tnl->Driver.Render.PrimitiveNotify = sis315RenderPrimitive;
         tnl->Driver.Render.Finish = sis315RenderFinish;

         tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
         tnl->Driver.Render.CopyPV = _tnl_copy_pv;
         tnl->Driver.Render.Interp = _tnl_interp;

         _tnl_invalidate_vertex_state(ctx, ~0);
         _tnl_invalidate_vertices(ctx, ~0);
         smesa->vertex_size = 0;
         smesa->NewGLState |= _NEW_POLYGON | _NEW_LINE | _NEW_POINT;
         if (SIS315_DEBUG & DEBUG_FALLBACKS)
            fprintf(stderr, "sis315: end fallback 0x%x %s\n", bit,
                    getFallbackString(bit));
      }
   }
}

/**********************************************************************/
/*                            Initialization.                         */
/**********************************************************************/

#define SIS315_MAX_VERTEX_SIZE	(10 * sizeof(GLfloat))

void
sis315InitTriFuncs(struct gl_context *ctx)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   static int firsttime = 1;

   if (firsttime) {
      init_rast_tab();
      init_native_tab();
      init_vbuf_tab();
      firsttime = 0;
   }

   smesa->RenderIndex = ~0;

   tnl->Driver.Render.Start = sis315RenderStart;
   tnl->Driver.Render.Finish = sis315RenderFinish;
   tnl->Driver.Render.PrimitiveNotify = sis315RenderPrimitive;
   tnl->Driver.Render.ResetLineStipple = sis315XtexResetLineStipple;

   tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
   tnl->Driver.Render.CopyPV = _tnl_copy_pv;
   tnl->Driver.Render.Interp = _tnl_interp;

   _tnl_init_vertices(ctx, ctx->Const.MaxArrayLockSize + 12,
                      SIS315_MAX_VERTEX_SIZE);

   smesa->verts = (GLubyte *) tnl->clipspace.vertex_buf;
}
