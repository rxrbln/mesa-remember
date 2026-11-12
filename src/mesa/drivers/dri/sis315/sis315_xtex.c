/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_xtex.c
 * Stipples and smooth points like the vendor ICD (3D-NOTES "Stipples and
 * smooth points"): a mask texture in the stage after the user textures
 * with s / t added to the vertex, 0x8b04 bit 28 + stage.  Polygon
 * stipple uses window coordinates / 32, line stipple the fragment count
 * along the major axis / (16 * factor), carried across strip segments
 * (the ICD restarts it per segment), smooth points the 16x16 disc over the
 * point quad.  The 330 class draws thin stippled lines with the 0x8b38
 * line pattern like __glSiSSetLinePattern.
 *
 * Without user textures the stipple vertices get rhw 1, so the screen
 * space coordinates interpolate exactly; with a user texture the shared
 * rhw makes them perspective interpolated like the ICD's (sis315_stipple
 * 2: swrast for those primitives when w differs).
 */

#include <math.h>

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "swrast/swrast.h"
#include "tnl/t_context.h"

#include "sis315_context.h"
#include "sis315_ioctl.h"
#include "sis315_xtex.h"
#include "sis315_xtexhw.h"

#define SIS315_XTEX_RING	(32 * 1024)
#define SIS315_XTEX_ALIGN	64

struct sis315_xtex {
   /* Options: 0 swrast, 1 hardware, 2 hardware where exact */
   int stipple;
   int line_pattern;		/* 0 off, 1 330 class (ICD), 2 all chips */
   bool point_smooth;

   /* Hardware paths of the current GL state */
   bool pst, lst, lpat, psm;
   sis315_tri_func sw_tri;
   sis315_line_func sw_line;

   /* Extra texture in the frame state, frame enables without it */
   enum sis315_xtex_kind cur;
   unsigned stage;
   uint32_t en0, en1;
   bool hw_lpat;
   float counter;

   /* Pattern ring and the smooth point disc */
   struct sis315_bo *ring;
   uint32_t ring_used;
   uint32_t pst_offset, lst_offset;
   bool pst_valid, lst_valid;
   GLuint pst_rows[32];
   GLushort lst_pattern;
   struct sis315_bo *psm_bo;
};

bool
sis315XtexInit(struct sis315_context *smesa)
{
   struct sis315_xtex *x = calloc(1, sizeof(*x));

   if (!x)
      return false;
   x->stipple = driQueryOptioni(&smesa->optionCache, "sis315_stipple");
   x->line_pattern = driQueryOptioni(&smesa->optionCache, "sis315_line_pattern");
   x->point_smooth = driQueryOptionb(&smesa->optionCache, "sis315_point_smooth");
   smesa->xtex = x;
   return true;
}

void
sis315XtexDestroy(struct sis315_context *smesa)
{
   struct sis315_xtex *x = smesa->xtex;

   if (!x)
      return;
   sis315_bo_reference(&x->ring, NULL);
   sis315_bo_reference(&x->psm_bo, NULL);
   free(x);
   smesa->xtex = NULL;
}

/* Ring space; a new ring invalidates both patterns */
static bool
xtex_space(struct sis315_context *smesa, uint32_t size, uint32_t *offset)
{
   struct sis315_xtex *x = smesa->xtex;

   if (!x->ring || x->ring_used + size > x->ring->size) {
      if (!x->ring || sis315_cmdbuf_references(&smesa->cmdbuf, x->ring) ||
          sis315_bo_busy(x->ring)) {
         struct sis315_bo *bo = sis315_bo_create(&smesa->screen->bom,
                                                 SIS315_XTEX_RING,
                                                 SIS315_GEM_DOMAIN_VRAM);
         if (!bo)
            return false;
         sis315_bo_reference(&x->ring, NULL);
         x->ring = bo;
      }
      x->ring_used = 0;
      x->pst_valid = x->lst_valid = false;
   }
   *offset = x->ring_used;
   x->ring_used += ALIGN(size, SIS315_XTEX_ALIGN);
   return true;
}

/* The texture of kind in video memory */
static bool
xtex_upload(struct sis315_context *smesa, enum sis315_xtex_kind kind)
{
   struct gl_context *ctx = &smesa->glCtx;
   struct sis315_xtex *x = smesa->xtex;
   uint8_t *map;

   switch (kind) {
   case SIS315_XTEX_PSTIPPLE:
      if (x->pst_valid)
         return true;
      if (!xtex_space(smesa, SIS315_XTEX_PST_BYTES, &x->pst_offset) ||
          !(map = sis315_bo_map(x->ring)))
         return false;
      memcpy(x->pst_rows, ctx->PolygonStipple, sizeof(x->pst_rows));
      sis315_xtex_pstipple(map + x->pst_offset, x->pst_rows);
      x->pst_valid = true;
      return true;
   case SIS315_XTEX_LSTIPPLE:
      if (x->lst_valid)
         return true;
      if (!xtex_space(smesa, SIS315_XTEX_LST_BYTES, &x->lst_offset) ||
          !(map = sis315_bo_map(x->ring)))
         return false;
      x->lst_pattern = ctx->Line.StipplePattern;
      sis315_xtex_lstipple(map + x->lst_offset, x->lst_pattern);
      x->lst_valid = true;
      return true;
   case SIS315_XTEX_PSMOOTH:
      if (x->psm_bo)
         return true;
      x->psm_bo = sis315_bo_create(&smesa->screen->bom, 4096,
                                   SIS315_GEM_DOMAIN_VRAM);
      if (!x->psm_bo || !(map = sis315_bo_map(x->psm_bo))) {
         sis315_bo_reference(&x->psm_bo, NULL);
         return false;
      }
      sis315_xtex_psmooth(map);
      return true;
   default:
      return true;
   }
}

/* Puts kind into the frame state; false keeps the previous one */
static bool
xtex_select(struct sis315_context *smesa, enum sis315_xtex_kind kind)
{
   struct sis315_xtex *x = smesa->xtex;
   uint32_t en0, en1;

   if (kind == x->cur)
      return true;
   sis315FlushVertices(smesa);
   if (!xtex_upload(smesa, kind))
      return false;
   /* Without an extra texture the frame holds the plain enables */
   if (x->cur == SIS315_XTEX_NONE) {
      x->en0 = smesa->frame.en0;
      x->en1 = smesa->frame.en1;
   }
   en0 = x->en0;
   en1 = x->en1;
   x->cur = kind;
   x->stage = smesa->nstages;
   sis315_xtex_enables(kind, x->stage, &en0, &en1);
   smesa->frame.en0 = en0;
   smesa->frame.en1 = en1;
   smesa->dirty |= SIS315_UPLOAD_ALL;
   return true;
}

void
sis315XtexValidate(struct gl_context *ctx, GLuint new_state, bool hw_state)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   struct sis315_xtex *x = smesa->xtex;

   if (!x)
      return;
   if (hw_state) {
      x->en0 = smesa->frame.en0;
      x->en1 = smesa->frame.en1;
   } else if (x->cur != SIS315_XTEX_NONE) {
      smesa->frame.en0 = x->en0;
      smesa->frame.en1 = x->en1;
      smesa->dirty |= SIS315_UPLOAD_ALL;
   }
   x->cur = SIS315_XTEX_NONE;

   if ((new_state & _NEW_POLYGONSTIPPLE) &&
       memcmp(x->pst_rows, ctx->PolygonStipple, sizeof(x->pst_rows)))
      x->pst_valid = false;
   if (ctx->Line.StipplePattern != x->lst_pattern)
      x->lst_valid = false;
}

void
sis315XtexNone(struct sis315_context *smesa)
{
   if (smesa->xtex)
      xtex_select(smesa, SIS315_XTEX_NONE);
}

bool
sis315XtexPointSmooth(struct gl_context *ctx)
{
   const struct sis315_context *smesa = SIS315_CONTEXT(ctx);

   return ctx->Point.SmoothFlag && !ctx->Point.PointSprite &&
          smesa->wide_points;
}

unsigned
sis315XtexSets(const struct sis315_context *smesa)
{
   const struct sis315_xtex *x = smesa->xtex;

   return x && x->cur != SIS315_XTEX_NONE && x->cur != SIS315_XTEX_LPATTERN;
}

struct sis315_bo *
sis315XtexBo(const struct sis315_context *smesa)
{
   const struct sis315_xtex *x = smesa->xtex;

   if (!x)
      return NULL;
   if (x->cur == SIS315_XTEX_PSMOOTH)
      return x->psm_bo;
   if (x->cur == SIS315_XTEX_PSTIPPLE || x->cur == SIS315_XTEX_LSTIPPLE)
      return x->ring;
   return NULL;
}

bool
sis315XtexEmit(struct sis315_context *smesa)
{
   struct gl_context *ctx = &smesa->glCtx;
   struct sis315_xtex *x = smesa->xtex;
   struct sis315_stream *s = &smesa->cmdbuf.s;
   const uint32_t base = SIS315_REG_TEX_STAGE(x ? x->stage : 0);
   struct sis315_texunit t;
   uint32_t color, alpha, offset;
   int bo;

   if (!x)
      return true;
   if (x->cur == SIS315_XTEX_LPATTERN) {
      sis315_reg(s, SIS315_REG_8B38,
                 sis315_lpattern_word(ctx->Line.StipplePattern,
                                      ctx->Line.StippleFactor));
      x->hw_lpat = true;
      return !s->oom;
   }
   if (x->hw_lpat) {
      sis315_reg(s, SIS315_REG_8B38, SIS315_LPATTERN_OFF);
      x->hw_lpat = false;
   }
   if (x->cur == SIS315_XTEX_NONE)
      return !s->oom;

   bo = sis315_cmdbuf_add_bo(&smesa->cmdbuf, sis315XtexBo(smesa),
                             SIS315_SUBMIT_BO_READ);
   if (bo < 0)
      return false;
   offset = x->cur == SIS315_XTEX_PSTIPPLE ? x->pst_offset :
            x->cur == SIS315_XTEX_LSTIPPLE ? x->lst_offset : 0;
   sis315_xtex_unit(x->cur, bo, offset, &t);
   sis315_emit_texunit(s, smesa->chip, x->stage, x->stage + 1, &t);
   sis315_reg(s, base + 0x0c, 0x80808080);
   sis315_reg(s, base + 0x10, 0);
   sis315_xtex_comb(x->cur, x->stage, &color, &alpha);
   sis315_reg(s, SIS315_REG_TEXCOMB_COLOR(x->stage), color);
   sis315_reg(s, SIS315_REG_TEXCOMB_ALPHA(x->stage), alpha);
   return !s->oom;
}

void
sis315XtexResetLineStipple(struct gl_context *ctx)
{
   struct sis315_xtex *x = SIS315_CONTEXT(ctx)->xtex;

   if (x)
      x->counter = 0.0f;
   _swrast_ResetLineStipple(ctx);
}

/***********************************************************************
 *                     Primitives with the extra set                   *
 ***********************************************************************/

/* Copy of v moved by dx, dy with sets extra coordinates s, t */
static inline uint32_t *
xtex_vert(const struct sis315_context *smesa, uint32_t *vb, const sis315Vertex *v,
          float dx, float dy, unsigned sets, bool rhw1, float s, float t)
{
   const unsigned vs = smesa->vertex_size;
   float *o = (float *) vb;

   memcpy(vb, v, vs * 4);
   o[0] += dx;
   o[1] += dy;
   if (sets) {
      if (rhw1)
         o[3] = 1.0f;
      o[vs] = s;
      o[vs + 1] = t;
   }
   return vb + vs + sets;
}

static inline bool
xtex_culled(const struct sis315_context *smesa, const sis315Vertex *v0,
            const sis315Vertex *v1, const sis315Vertex *v2)
{
   const float ex = v0->v.x - v2->v.x, ey = v0->v.y - v2->v.y;
   const float fx = v1->v.x - v2->v.x, fy = v1->v.y - v2->v.y;
   const float cc = ex * fy - ey * fx;
   unsigned back;

   if (!smesa->cull_mask)
      return false;
   if (!(cc != 0.0f))
      return true;
   back = (cc > 0.0f) ^ smesa->front_bit;
   return (smesa->cull_mask >> back) & 1;
}

/* Textured primitive whose shared rhw would bend the stipple */
static inline bool
xtex_inexact(const struct sis315_context *smesa, const sis315Vertex *v0,
             const sis315Vertex *v1, const sis315Vertex *v2)
{
   return smesa->xtex->stipple == 2 && smesa->ntex &&
          (v0->v.w != v1->v.w || (v2 && v0->v.w != v2->v.w));
}

static void
xtex_tri(struct sis315_context *smesa, sis315Vertex *v0, sis315Vertex *v1,
         sis315Vertex *v2)
{
   struct gl_context *ctx = &smesa->glCtx;
   struct sis315_xtex *x = smesa->xtex;
   const float h = ctx->DrawBuffer->Height;
   const bool flip = _mesa_is_winsys_fbo(ctx->DrawBuffer);
   const sis315Vertex *v[3] = { v0, v1, v2 };
   unsigned sets, i;
   uint32_t *vb;

   if (xtex_culled(smesa, v0, v1, v2))
      return;
   if (x->pst && xtex_inexact(smesa, v0, v1, v2)) {
      x->sw_tri(smesa, v0, v1, v2);
      return;
   }
   if (!xtex_select(smesa, x->pst ? SIS315_XTEX_PSTIPPLE : SIS315_XTEX_NONE)) {
      x->sw_tri(smesa, v0, v1, v2);
      return;
   }
   sets = sis315XtexSets(smesa);
   vb = sis315AllocVerts(smesa, 3 * (smesa->vertex_size + 2 * sets));
   for (i = 0; i < 3; i++) {
      float s, t;

      sis315_xtex_pst_coord(v[i]->v.x, v[i]->v.y, h, flip, &s, &t);
      vb = xtex_vert(smesa, vb, v[i], 0.0f, 0.0f, 2 * sets, !smesa->ntex, s, t);
   }
}

/* Primitive class of the open burst, the way sis315RasterPrimitive sets it */
static inline void
xtex_class(struct sis315_context *smesa, enum sis315_prim prim)
{
   if (smesa->hw_prim != prim) {
      sis315FlushVertices(smesa);
      smesa->hw_prim = prim;
   }
}

static void
xtex_line(struct sis315_context *smesa, sis315Vertex *v0, sis315Vertex *v1)
{
   struct gl_context *ctx = &smesa->glCtx;
   struct sis315_xtex *x = smesa->xtex;
   const float len = sis315_xtex_line_len(v0->v.x, v0->v.y, v1->v.x, v1->v.y);
   const float period = 16.0f * ctx->Line.StippleFactor;
   const float s0 = x->counter / period, s1 = (x->counter + len) / period;
   enum sis315_xtex_kind kind = SIS315_XTEX_NONE;
   unsigned sets;
   bool quad;
   uint32_t *vb;

   if (x->lpat && !smesa->wide_lines)
      kind = SIS315_XTEX_LPATTERN;
   else if (x->lst)
      kind = SIS315_XTEX_LSTIPPLE;
   if (ctx->Line.StippleFlag)
      x->counter = fmodf(x->counter + len, period);

   if ((ctx->Line.StippleFlag && kind == SIS315_XTEX_NONE) ||
       (kind == SIS315_XTEX_LSTIPPLE && xtex_inexact(smesa, v0, v1, NULL)) ||
       !xtex_select(smesa, kind)) {
      x->sw_line(smesa, v0, v1);
      return;
   }
   /* The line class misses the mask behind a user texture (board): quads */
   quad = smesa->wide_lines || (kind == SIS315_XTEX_LSTIPPLE && smesa->ntex);
   xtex_class(smesa, quad ? SIS315_PRIM_TRIANGLES : SIS315_PRIM_LINES);
   sets = 2 * sis315XtexSets(smesa);
   vb = sis315AllocVerts(smesa, (quad ? 6 : 2) * (smesa->vertex_size + sets));
   if (quad) {
      /* sis315_wide_line: x major widened in y, v1 last in both */
      const float w = smesa->wide_lines ? smesa->line_width * 0.5f : 0.5f;
      const float ox = fabsf(v1->v.x - v0->v.x) >= fabsf(v1->v.y - v0->v.y) ?
                       0.0f : w;
      const float oy = ox ? 0.0f : w;
      const bool r = !smesa->ntex;

      vb = xtex_vert(smesa, vb, v0, -ox, -oy, sets, r, s0, 0.0f);
      vb = xtex_vert(smesa, vb, v0, ox, oy, sets, r, s0, 0.0f);
      vb = xtex_vert(smesa, vb, v1, -ox, -oy, sets, r, s1, 0.0f);
      vb = xtex_vert(smesa, vb, v0, ox, oy, sets, r, s0, 0.0f);
      vb = xtex_vert(smesa, vb, v1, ox, oy, sets, r, s1, 0.0f);
      xtex_vert(smesa, vb, v1, -ox, -oy, sets, r, s1, 0.0f);
   } else {
      vb = xtex_vert(smesa, vb, v0, 0.0f, 0.0f, sets, !smesa->ntex, s0, 0.0f);
      xtex_vert(smesa, vb, v1, 0.0f, 0.0f, sets, !smesa->ntex, s1, 0.0f);
   }
}

static void
xtex_point(struct sis315_context *smesa, sis315Vertex *v0)
{
   struct sis315_xtex *x = smesa->xtex;
   const float r = smesa->point_size * 0.5f;
   const bool smooth = x->psm && smesa->wide_points;
   unsigned sets;
   uint32_t *vb;

   if (!xtex_select(smesa, smooth ? SIS315_XTEX_PSMOOTH : SIS315_XTEX_NONE) &&
       !xtex_select(smesa, SIS315_XTEX_NONE))
      return;
   sets = 2 * sis315XtexSets(smesa);
   if (!smesa->wide_points) {
      vb = sis315AllocVerts(smesa, smesa->vertex_size);
      xtex_vert(smesa, vb, v0, 0.0f, 0.0f, 0, false, 0.0f, 0.0f);
      return;
   }
   /* sis315_wide_point, the disc over the quad */
   vb = sis315AllocVerts(smesa, 6 * (smesa->vertex_size + sets));
   vb = xtex_vert(smesa, vb, v0, -r, -r, sets, false, 0.0f, 0.0f);
   vb = xtex_vert(smesa, vb, v0, r, -r, sets, false, 1.0f, 0.0f);
   vb = xtex_vert(smesa, vb, v0, -r, r, sets, false, 0.0f, 1.0f);
   vb = xtex_vert(smesa, vb, v0, r, -r, sets, false, 1.0f, 0.0f);
   vb = xtex_vert(smesa, vb, v0, r, r, sets, false, 1.0f, 1.0f);
   xtex_vert(smesa, vb, v0, -r, r, sets, false, 0.0f, 1.0f);
}

bool
sis315XtexChooseRender(struct sis315_context *smesa, sis315_tri_func sw_tri,
                       sis315_line_func sw_line)
{
   struct gl_context *ctx = &smesa->glCtx;
   struct sis315_xtex *x = smesa->xtex;
   const bool is330 = sis315_is_330(smesa->chip);
   /* A free stage and coordinate slot: the 315 class with one user texture */
   const bool stage_ok = !is330 ? smesa->nstages < 2 : !smesa->nstages;

   if (!x)
      return false;
   x->sw_tri = sw_tri;
   x->sw_line = sw_line;
   x->pst = ctx->Polygon.StippleFlag && x->stipple && !is330 && stage_ok;
   x->lpat = ctx->Line.StippleFlag && x->stipple &&
             (x->line_pattern == 2 || (x->line_pattern == 1 && is330));
   x->lst = ctx->Line.StippleFlag && x->stipple && !is330 && stage_ok;
   x->psm = sis315XtexPointSmooth(ctx) && x->point_smooth && !is330 && stage_ok;
   if (!x->pst && !x->lst && !x->lpat && !x->psm)
      return false;

   smesa->draw_tri = !ctx->Polygon.StippleFlag || x->pst ? xtex_tri : sw_tri;
   smesa->draw_line = !ctx->Line.StippleFlag || x->lst || x->lpat ?
                      xtex_line : sw_line;
   smesa->draw_point = xtex_point;
   return true;
}
