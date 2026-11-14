/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pcx_bitmap.c
 * glBitmap as flat opaque rectangles in the open scene: the set bits as
 * runs per row, runs of equal extent in consecutive rows merged into one
 * rectangle; the rectangle lists cached per bitmap content.  Unusual
 * fragment state goes to swrast.
 */

#include <stdlib.h>
#include <string.h>

#include "main/context.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "main/image.h"
#include "main/macros.h"
#include "main/state.h"
#include "swrast/swrast.h"
#include "util/hash_table.h"

#include "pcx_context.h"
#include "pcx_ioctl.h"
#include "pcx_state.h"
#include "pcx_screen.h"
#include "pcx_tris.h"

/* Cached bitmaps per context before the cache starts over */
#define PCX_BITMAP_CACHE_MAX	4096

struct pcx_bitmap {
   uint32_t hash;
   uint16_t w, h;
   uint8_t *bits;		/* w x h bytes, 0 / 1 */
   int16_t (*rects)[4];		/* x0, y0, x1, y1: exclusive, y up */
   uint32_t nrects;
};

static uint32_t
bitmap_hash(const void *key)
{
   return ((const struct pcx_bitmap *) key)->hash;
}

static bool
bitmap_equal(const void *a, const void *b)
{
   const struct pcx_bitmap *x = a, *y = b;

   return x->w == y->w && x->h == y->h &&
          !memcmp(x->bits, y->bits, (size_t) x->w * x->h);
}

static void
bitmap_free(struct hash_entry *e)
{
   struct pcx_bitmap *b = (struct pcx_bitmap *) e->key;

   free(b->bits);
   free(b->rects);
   free(b);
}

void
pcxBitmapCacheFini(struct pcx_context *pmesa)
{
   if (pmesa->bitmaps)
      _mesa_hash_table_destroy(pmesa->bitmaps, bitmap_free);
   pmesa->bitmaps = NULL;
}

static bool
add_rect(struct pcx_bitmap *b, uint32_t *cap, int x0, int y0, int x1, int y1)
{
   if (b->nrects == *cap) {
      const uint32_t n = *cap ? 2 * *cap : 16;
      int16_t (*r)[4] = realloc(b->rects, n * sizeof(*r));

      if (!r)
         return false;
      b->rects = r;
      *cap = n;
   }
   b->rects[b->nrects][0] = x0;
   b->rects[b->nrects][1] = y0;
   b->rects[b->nrects][2] = x1;
   b->rects[b->nrects][3] = y1;
   b->nrects++;
   return true;
}

/*
 * Rows bottom up: a run continues an open rectangle of the same extent,
 * the rectangles the row does not continue end below it
 */
static bool
build_rects(struct pcx_bitmap *b)
{
   int16_t (*open)[3] = NULL, (*next)[3] = NULL;	/* x0, x1, y0 */
   uint32_t nopen = 0, nnext, cap = 0;
   bool ok = true;
   int x, y;

   open = malloc(((size_t) b->w / 2 + 1) * sizeof(*open));
   next = malloc(((size_t) b->w / 2 + 1) * sizeof(*next));
   if (!open || !next) {
      free(open);
      free(next);
      return false;
   }
   for (y = 0; y <= b->h && ok; y++) {
      const uint8_t *row = b->bits + (size_t) y * b->w;
      uint32_t i = 0;

      nnext = 0;
      for (x = 0; y < b->h && x < b->w;) {
         int x1;

         if (!row[x]) {
            x++;
            continue;
         }
         for (x1 = x + 1; x1 < b->w && row[x1]; x1++)
            ;
         /* open rectangles left of this run end here */
         while (i < nopen && open[i][0] < x) {
            ok &= add_rect(b, &cap, open[i][0], open[i][2], open[i][1], y);
            i++;
         }
         if (i < nopen && open[i][0] == x && open[i][1] == x1) {
            memcpy(next[nnext++], open[i], sizeof(*open));
            i++;
         } else {
            next[nnext][0] = x;
            next[nnext][1] = x1;
            next[nnext][2] = y;
            nnext++;
         }
         x = x1;
      }
      for (; i < nopen; i++)
         ok &= add_rect(b, &cap, open[i][0], open[i][2], open[i][1], y);
      {
         int16_t (*t)[3] = open;

         open = next;
         next = t;
         nopen = nnext;
      }
   }
   free(open);
   free(next);
   return ok;
}

static struct pcx_bitmap *
lookup(struct pcx_context *pmesa, GLsizei w, GLsizei h,
       const struct gl_pixelstore_attrib *unpack, const GLubyte *bitmap)
{
   struct pcx_bitmap key, *b;
   struct hash_entry *e;
   uint32_t hash = 2166136261u;
   size_t i, n = (size_t) w * h;

   if (w > UINT16_MAX || h > UINT16_MAX)
      return NULL;
   key.bits = calloc(n, 1);
   if (!key.bits)
      return NULL;
   _mesa_expand_bitmap(w, h, unpack, bitmap, key.bits, w, 1);
   for (i = 0; i < n; i++)
      hash = (hash ^ key.bits[i]) * 16777619u;
   key.hash = hash ^ ((uint32_t) w << 16) ^ (uint32_t) h;
   key.w = w;
   key.h = h;

   if (!pmesa->bitmaps) {
      pmesa->bitmaps = _mesa_hash_table_create(NULL, bitmap_hash, bitmap_equal);
      if (!pmesa->bitmaps) {
         free(key.bits);
         return NULL;
      }
   }
   e = _mesa_hash_table_search_pre_hashed(pmesa->bitmaps, key.hash, &key);
   if (e) {
      free(key.bits);
      return (struct pcx_bitmap *) e->key;
   }
   if (_mesa_hash_table_num_entries(pmesa->bitmaps) >= PCX_BITMAP_CACHE_MAX)
      _mesa_hash_table_clear(pmesa->bitmaps, bitmap_free);
   b = malloc(sizeof(*b));
   if (!b) {
      free(key.bits);
      return NULL;
   }
   *b = key;
   b->rects = NULL;
   b->nrects = 0;
   if (!build_rects(b)) {
      free(b->bits);
      free(b->rects);
      free(b);
      return NULL;
   }
   _mesa_hash_table_insert_pre_hashed(pmesa->bitmaps, b->hash, b, b);
   return b;
}

static bool
alpha_passes(const struct gl_context *ctx, float a)
{
   const float ref = ctx->Color.AlphaRefUnclamped;

   if (!ctx->Color.AlphaEnabled)
      return true;
   a = CLAMP(a, 0.0f, 1.0f);
   switch (ctx->Color.AlphaFunc) {
   case GL_NEVER: return false;
   case GL_LESS: return a < ref;
   case GL_EQUAL: return a == ref;
   case GL_LEQUAL: return a <= ref;
   case GL_GREATER: return a > ref;
   case GL_NOTEQUAL: return a != ref;
   case GL_GEQUAL: return a >= ref;
   default: return true;
   }
}

/* Fragment state the rectangles reproduce exactly */
static bool
hw_bitmap(struct gl_context *ctx, struct pcx_context *pmesa)
{
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   const unsigned cmask = GET_COLORMASK(ctx->Color.ColorMask, 0) & 0x7;

   return !pmesa->Fallback && pmesa->vmode == PCX_VMODE_NONE &&
          _mesa_is_winsys_fbo(fb) && pmesa->draw_rb && pmesa->draw_rb->bo &&
          fb->_NumColorDrawBuffers == 1 && fb->_ColorDrawBuffers[0] &&
          pcx_renderbuffer(fb->_ColorDrawBuffers[0]) == pmesa->draw_rb &&
          !ctx->Unpack.BufferObj && (cmask == 0x7 || !cmask) &&
          !ctx->Color.BlendEnabled && !ctx->Color.ColorLogicOpEnabled &&
          !ctx->Stencil.Enabled && !ctx->Fog.Enabled &&
          !ctx->Texture._EnabledCoordUnits && !_mesa_need_secondary_color(ctx) &&
          !_mesa_arb_fragment_program_enabled(ctx) &&
          !_mesa_ati_fragment_shader_enabled(ctx) &&
          !(ctx->Depth.Test && pmesa->st.wscale != 0.0f);
}

static void
pcxBitmap(struct gl_context *ctx, GLint px, GLint py, GLsizei width,
          GLsizei height, const struct gl_pixelstore_attrib *unpack,
          const GLubyte *bitmap)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   const GLfloat *c = ctx->Current.RasterColor;
   struct pcx_bitmap *b;
   struct pcx_state st;
   struct pcx_vert v[4];
   const struct pcx_vert *vp[4] = { &v[0], &v[1], &v[2], &v[3] };
   GLubyte ub[4];
   uint32_t i;
   float d;

   pcxPrepareRender(pmesa);
   if (pmesa->NewGLState)
      pcxValidateState(ctx);
   pmesa->perf.bitmaps++;
   if (!hw_bitmap(ctx, pmesa)) {
      pmesa->perf.bitmap_sw++;
      _swrast_Bitmap(ctx, px, py, width, height, unpack, bitmap);
      return;
   }
   if (pmesa->skip || !alpha_passes(ctx, c[3]))
      return;
   b = lookup(pmesa, width, height, unpack, bitmap);
   if (!b) {
      pmesa->perf.bitmap_sw++;
      _swrast_Bitmap(ctx, px, py, width, height, unpack, bitmap);
      return;
   }
   if (!b->nrects || !pcx_scene_ready(pmesa))
      return;

   /* the triangles' depth state: test against the raster depth or painter */
   memset(&st, 0, sizeof(st));
   st.kind = PCX_K_FLAT;
   st.pass = PCX_PASS_OPAQUE;
   st.ctrl = PCX_TSP_DISABLE_FOG;
   st.depth = pmesa->st.depth;
   st.tie_first = pmesa->st.tie_first;
   st.smooth = PCX_SMOOTH_FLAT;
   st.us = st.vs = 1.0f;
   st.tex_size = 32.0f;
   if (st.depth == PCX_DEPTH_TEST && pmesa->scene_polarity != pmesa->polarity)
      pcx_scene_depth_start(pmesa);
   d = ctx->Current.RasterPos[2];
   d = pmesa->polarity == 2 ? PCX_DEPTH_SCALE * d : PCX_DEPTH_SCALE * (1.0f - d);
   for (i = 0; i < 4; i++)
      UNCLAMPED_FLOAT_TO_UBYTE(ub[i], c[i]);
   memset(v, 0, sizeof(v));
   for (i = 0; i < 4; i++) {
      v[i].z = d;
      v[i].rhw = 1.0f;
      v[i].color = ((uint32_t) ub[3] << 24) | ((uint32_t) ub[0] << 16) |
                   ((uint32_t) ub[1] << 8) | ub[2];
      v[i].spec = 0xff000000u;
      v[i].q = 1.0f;
   }

   for (i = 0; i < b->nrects; i++) {
      /* scissor and buffer bounds, y down */
      const int x0 = MAX2(px + b->rects[i][0], fb->_Xmin);
      const int x1 = MIN2(px + b->rects[i][2], fb->_Xmax);
      const int y0 = MAX2(py + b->rects[i][1], fb->_Ymin);
      const int y1 = MIN2(py + b->rects[i][3], fb->_Ymax);

      if (x0 >= x1 || y0 >= y1)
         continue;
      v[0].x = v[3].x = x0;
      v[1].x = v[2].x = x1;
      v[0].y = v[1].y = (float) fb->Height - y0;
      v[2].y = v[3].y = (float) fb->Height - y1;
      pmesa->perf.bitmap_rects++;
      if (!pcx_poly(&pmesa->scene, &st, vp, 4, &v[0]) && pcxSceneFull(pmesa))
         pcx_poly(&pmesa->scene, &st, vp, 4, &v[0]);
   }
   if (_mesa_is_front_buffer_drawing(fb))
      pmesa->front_buffer_dirty = true;
}

void
pcxInitBitmapFuncs(struct dd_function_table *functions)
{
   functions->Bitmap = pcxBitmap;
}
