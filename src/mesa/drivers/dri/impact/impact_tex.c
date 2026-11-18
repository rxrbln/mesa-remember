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
 * \file impact_tex.c
 * Textures: Mesa keeps the images (RGBA unsigned byte), each level goes to
 * texture memory by DMA through the RGBA-ub pixel path of the vendor client
 * (3D command reference §5.3, §6b, §6c) before the first draw that uses it;
 * texture state is the register list of §4.6, sent at the draw.
 *
 * Mesa stores L, LA and RGB images as host bytes, uploaded by the expand
 * path (one source row per GE line, expanded to RGBA and compressed again on
 * the GE), everything else as RGBA bytes by the RGBA-ub path; the register
 * words select the board's texel class per internal format (RGB, RGBA,
 * 4/8/12-bit luminance, luminance-alpha) as the vendor client sends them
 * (sweeps t-fmt-*, t-host-*).  IMPACT_DEBUG=rgbatex keeps every image RGBA.
 */

#include <errno.h>
#include <xf86drm.h>

#include "main/enums.h"
#include "main/errors.h"
#include "main/glformats.h"
#include "main/macros.h"
#include "util/u_memory.h"
#include "main/samplerobj.h"
#include "main/teximage.h"
#include "main/texobj.h"
#include "main/texstore.h"
#include "main/mipmap.h"
#include "swrast/swrast.h"
#include "swrast/s_context.h"
#include "drivers/common/meta.h"

#include "impact_context.h"

/* Texture memory in units of 2048 RGBA texels (8 KiB) with 1 MiB TRAM per
 * RSS, of 4096 (16 KiB) from 2 MiB on [T: 256 units per 4 MiB]; slot words
 * hold the unit index, bit 8 marks odd levels [T]
 */
#define IMPACT_TRAM_MAX_PAGES 256

static unsigned
tram_unit(const struct impact_screen *screen)
{
   return screen->tram_big ? 16384 : 8192;
}

struct impact_tex_level {
   uint32_t slot, w4, w5;
   unsigned w, h;		/* placed size */
};

/* Texel class (3D reference §4.6, §4.6.1): kind (0x111 bits 4:3, 0x1a1 bits
 * 2:1), component storage size 0 4-bit, 1 8-bit, 2 12/16-bit (0x180 bits
 * 3:2, 0x1a1 bits 6:5, 0x111 bits 18:16 4 / 1), TRAM configuration C =
 * 0x111 bits 6:5, 2 with 2 MiB TRAM per RSS and more [S, T]
 */
enum { IMPACT_TEX_L, IMPACT_TEX_LA, IMPACT_TEX_RGB, IMPACT_TEX_RGBA };

struct impact_tex_class {
   uint8_t kind, size;
   bool big;		/* C = 2: 16 KiB units, L/LA channel-placed */
   bool alpha;		/* ALPHA in an L channel: 0x111 bit 9, env field 3 */
   uint32_t r111;	/* 0x111 without env, enable and channel select */
   uint32_t r180;	/* storage size bits of 0x180 */
   uint32_t r1a1;	/* 0x1a1 without channel and mipmap field */
   uint32_t r159;	/* pixel format bits 7:0 of RSS 0x159 */
};

#define TEX_CLASS(big, kind, size) { \
   kind, size, big, false, \
   ((size) < 2 ? 0x40000u : 0x10000u) | ((kind) >= 2 ? 0x800u : 0x400u) | \
      (kind) << 3 | ((big) ? 0x40u : 0), \
   (size) << 2, 0x34000u | (kind) << 1 | (size) << 5, \
   ((kind) == IMPACT_TEX_L ? 0x90u : (kind) == IMPACT_TEX_LA ? 0xa0u : \
    (kind) == IMPACT_TEX_RGB ? 0x70u : 0x80u) | ((size) == 2) }
#define TEX_KIND(big, kind) \
   { TEX_CLASS(big, kind, 0), TEX_CLASS(big, kind, 1), TEX_CLASS(big, kind, 2) }

static const struct impact_tex_class tex_classes[2][4][3] = {
   { TEX_KIND(false, IMPACT_TEX_L), TEX_KIND(false, IMPACT_TEX_LA),
     TEX_KIND(false, IMPACT_TEX_RGB), TEX_KIND(false, IMPACT_TEX_RGBA) },
   { TEX_KIND(true, IMPACT_TEX_L), TEX_KIND(true, IMPACT_TEX_LA),
     TEX_KIND(true, IMPACT_TEX_RGB), TEX_KIND(true, IMPACT_TEX_RGBA) },
};

/* ALPHA with C = 2 as libGLcore: the 8-bit L upload on a placed channel,
 * 0x111 0x40000 | 0x200 (instead of L's 0x400) | 0x40 (irixemu texfmt,
 * 0x111 0x402c7 = this | channel 1 << 7 | env 3 << 1 | enable [T])
 */
static const struct impact_tex_class class_alpha_big = {
   IMPACT_TEX_L, 1, true, true, 0x40000u | 0x200u | 0x40u, 1 << 2,
   0x34000u | 1 << 5, 0x90u
};

#define class_rgba	tex_classes[0][IMPACT_TEX_RGBA][0]
#define class_rgb	tex_classes[0][IMPACT_TEX_RGB][0]
#define class_l8	tex_classes[0][IMPACT_TEX_L][1]
#define class_la8	tex_classes[0][IMPACT_TEX_LA][1]

/* Storage size by internal format [T: rule 5 of §4.6.1, t-fmt-*]: 4-bit
 * L4/LA4/RGB4/RGBA4/RGBA2, 12/16-bit L12..RGBA16, the rest 8-bit; with C =
 * 0 every RGB/RGBA is stored 4-bit and LA12/LA16 8-bit
 */
static unsigned
tex_size(bool big, unsigned kind, GLint ifmt)
{
   switch (ifmt) {
   case GL_LUMINANCE4: case GL_LUMINANCE4_ALPHA4: case GL_RGB4:
   case GL_RGBA4: case GL_RGBA2:
      return 0;
   case GL_LUMINANCE12: case GL_LUMINANCE16:
      return 2;
   case GL_LUMINANCE12_ALPHA12: case GL_LUMINANCE16_ALPHA16:
   case GL_RGB10: case GL_RGB12: case GL_RGB16: case GL_RGB10_A2:
   case GL_RGBA12: case GL_RGBA16:
      return big ? 2 : (kind >= IMPACT_TEX_RGB ? 0 : 1);
   default:
      return big || kind < IMPACT_TEX_RGB ? 1 : 0;
   }
}

/* Class of a texture: L, LA, RGB from the base format; ALPHA with C = 2 in
 * an L channel as libGLcore uploads it (irixemu texfmt [T]), with C = 0 RGBA
 * with white colour [no capture]; INTENSITY (refused by libGLcore as a
 * pixel format [T]) RGBA.  12/16-bit storage (size 2): with C = 2 every
 * kind, levels, chains and 3D textures, with C = 0 one small L level,
 * through the host paths with clamp 65535 and 16-bit packing (irixemu
 * deeptex, deepshape, deeptex2 [T]); nodeep: 8-bit
 */
static const struct impact_tex_class *
tex_class(const struct impact_screen *screen, GLenum base, GLint ifmt,
          bool deep_ok)
{
   const bool big = screen->tram_big;
   unsigned kind, size;

   if (IMPACT_DEBUG & IMPACT_DEBUG_RGBA_TEX)
      return &tex_classes[big][IMPACT_TEX_RGBA][big];
   switch (base) {
   case GL_RGB:
      kind = IMPACT_TEX_RGB;
      break;
   case GL_LUMINANCE:
      kind = IMPACT_TEX_L;
      break;
   case GL_LUMINANCE_ALPHA:
      kind = IMPACT_TEX_LA;
      break;
   case GL_ALPHA:
      if (big)
         return &class_alpha_big;
      kind = IMPACT_TEX_RGBA;
      break;
   default:
      kind = IMPACT_TEX_RGBA;
      break;
   }
   size = kind == IMPACT_TEX_RGBA && base != GL_RGBA ? big :
          tex_size(big, kind, ifmt);
   if (size == 2 && ((IMPACT_DEBUG & IMPACT_DEBUG_NO_DEEP) || !deep_ok ||
                     (!big && kind != IMPACT_TEX_L)))
      size = 1;
   return &tex_classes[big][kind][size];
}

struct impact_tram_block;

struct impact_texobj {
   struct impact_texture_object base;
   const struct impact_tex_class *cls;
   bool resident;		/* holds a channel of a TEX_ALLOC block */
   uint32_t offset;		/* bytes in texture memory */
   struct impact_tram_block *block;
   unsigned unit, npages;	/* units of the block taken */
   unsigned channel;		/* L 0..3, LA pair 0..1, else 0 */
   unsigned nlevels;
   unsigned base_level;		/* BASE_LEVEL of the placed chain */
   bool mip;			/* placed for a mipmap filter (0x1a1 0xe00) */
   bool detail;			/* a detail texture: two copies, units of its own */
   bool shrunk;			/* generic RGB/RGBA stored 4-bit (texture_shrink) */
   uint64_t last_use;
   struct impact_tex_level level[MAX_TEXTURE_LEVELS];
   uint8_t unpack_align[MAX_TEXTURE_LEVELS];	/* GL_UNPACK_ALIGNMENT at the TexImage of a level */
};

/* Channel placement of L/LA textures with C = 2 (§4.6.1 rule 2) [S, T] */
static bool
tex_placed(const struct impact_texobj *t)
{
   return t->cls->big && t->cls->kind <= IMPACT_TEX_LA;
}

/* 0x111 without env and enable: class bits and the select S, the value
 * libGLcore's texture manager last wrote (rules 7-9): S = channel (pair for
 * LA) at the draw of a placed texture, kept at RGB/RGBA draws, flipped by a
 * load into channel S (tex_load_sel); the pre-load 0x111 carries the S from
 * before [S, T: subtex, texfmt, m-l8-mip; that the board ignores S for
 * RGB/RGBA I].  ownsel: the texture's own channel, 0 for RGB/RGBA.
 */
/*
 * SGIS_texture_select (texext): the texel view of the selected group, 0x111
 * bits 4:3 L (DUAL A/L/I, QUAD) or LA (DUAL_LUMINANCE_ALPHA), mapping 11:9
 * 0x200 A / 0x400 L, LA / 0x600 I; the texture colour table's bits 15:12
 * and, with an LA or INTENSITY table, luminance mapping 0 and intensity
 * 0x200 (3D reference §5.14 [S, T: sel-*, tct-*-on-*])
 */
static uint32_t
tex_class_r111(struct impact_context *imp, const struct impact_texobj *t)
{
   struct impact_texsel sel;
   uint32_t w = t->cls->r111, clear, tct;

   if (!imp->tx)
      return w;
   if (impact_texext_select(&t->base.base, &sel))
      w = (w & ~0xe18u) | sel.view << 3 | sel.map;
   tct = impact_texext_tct_bits(imp, (w >> 3) & 3, &clear);
   if (clear && (w & 0xe00) == 0x400 && ((w >> 3) & 3) <= IMPACT_TEX_LA)
      w &= ~0xe00u;
   else if (clear && (w & 0xe00) == 0x600)
      w = (w & ~0xe00u) | 0x200;
   return w | tct;
}

static uint32_t
tex_r111(struct impact_context *imp, const struct impact_texobj *t)
{
   if (IMPACT_DEBUG & IMPACT_DEBUG_OWN_SEL)
      return tex_class_r111(imp, t) | (tex_placed(t) ? t->channel << 7 : 0);
   return tex_class_r111(imp, t) | (imp->tex_sel & 3) << 7;
}

/* mgrTM_DrawSetup's tram_select of a placed texture (rule 7); a select
 * format: channel << 1 | DUAL select when placed, else the DUAL / QUAD
 * select (mgrTM_tram_select [S, T: sel-*])
 */
static void
tex_draw_sel(struct impact_context *imp, const struct impact_texobj *t)
{
   const struct impact_texext_obj *e = &t->base.ext;
   struct impact_texsel sel;

   if (imp->tx && impact_texext_select(&t->base.base, &sel))
      imp->tex_sel = tex_placed(t) ? t->channel << 1 | e->dual_sel :
                     sel.dual ? e->dual_sel : e->quad_sel;
   else if (tex_placed(t))
      imp->tex_sel = t->channel;
}

/* mgrTM_SetLoadBuffer: a placed load into channel S sets S = channel ^ 1,
 * after the load's 0x111, for TexImage levels and TexSubImage alike (rule 8;
 * m-l8-mip levels 1/2, subtex tex2 / tex5 [T])
 */
static void
tex_load_sel(struct impact_context *imp, const struct impact_texobj *t)
{
   if (tex_placed(t) && imp->tex_sel == t->channel)
      imp->tex_sel = t->channel ^ 1;
}

/* 0x1a1 without the mipmap field: channel written by the load (rule 3) */
static uint32_t
tex_r1a1(const struct impact_texobj *t)
{
   return t->cls->r1a1 | t->channel << 3;
}

/* A TEX_ALLOC range.  With C = 2, L/LA textures are placed on channels of
 * its units: a texture of k units takes channel c (pair for LA) of k
 * consecutive units, so four L, L + LA or two LA textures share a unit
 * (§4.6.1 rule 2); RGB/RGBA and C = 0 take a range whole.  Channel ranges
 * stay allocated when emptied (the vendor reuses them: d-new-l8a8) and are
 * returned first when memory runs out; then the least recently used range
 * is evicted with all its textures (residency per range of units).
 */
struct impact_tram_block {
   uint32_t offset;
   unsigned npages;
   bool whole;
   uint64_t last_use;
   uint8_t *chan;			/* channel mask per unit */
   struct impact_texobj **user;
   unsigned nuser, maxuser;
};

static unsigned
chan_mask(const struct impact_texobj *t)
{
   return t->cls->kind == IMPACT_TEX_LA ? 3u << (2 * t->channel) :
                                         1u << t->channel;
}

static void
block_free(struct impact_screen *screen, struct impact_tram_block *b)
{
   struct impact_tram *tram = &screen->tram;
   struct drm_impact_tex_free req;
   unsigned i;

   for (i = 0; i < b->nuser; i++) {
      b->user[i]->block = NULL;
      b->user[i]->resident = false;
   }
   memset(&req, 0, sizeof(req));
   req.offset = b->offset;
   drmIoctl(screen->sPriv->fd, DRM_IOCTL_IMPACT_TEX_FREE, &req);
   for (i = 0; i < tram->nr; i++) {
      if (tram->blocks[i] == b) {
         tram->blocks[i] = tram->blocks[--tram->nr];
         break;
      }
   }
   free(b->chan);
   free(b->user);
   free(b);
}

static void
tram_release(struct impact_screen *screen, struct impact_texobj *t)
{
   struct impact_tram_block *b = t->block;
   unsigned i;

   if (!b)
      return;
   for (i = 0; i < b->nuser; i++) {
      if (b->user[i] == t) {
         b->user[i] = b->user[--b->nuser];
         break;
      }
   }
   for (i = 0; i < t->npages && !b->whole; i++)
      b->chan[t->unit + i] &= ~chan_mask(t);
   t->block = NULL;
   t->resident = false;
   if (b->whole)
      block_free(screen, b);
}

/* Block records left at screen teardown (the kernel frees the ranges) */
void
impact_tram_fini(struct impact_screen *screen)
{
   unsigned i;

   for (i = 0; i < screen->tram.nr; i++) {
      struct impact_tram_block *b = screen->tram.blocks[i];

      free(b->chan);
      free(b->user);
      free(b);
   }
   free(screen->tram.blocks);
   screen->tram.blocks = NULL;
   screen->tram.nr = screen->tram.max = 0;
}

/* Memory for a new range: emptied channel ranges first, then (lru) the
 * least recently used range with its textures, which upload again at their
 * next use
 */
static bool
tram_evict(struct impact_screen *screen, bool lru_ok)
{
   struct impact_tram *tram = &screen->tram;
   struct impact_tram_block *lru = NULL;
   unsigned i;

   for (i = 0; i < tram->nr; i++) {
      struct impact_tram_block *b = tram->blocks[i];

      if (!b->nuser) {
         block_free(screen, b);
         return true;
      }
      if (!lru || b->last_use < lru->last_use)
         lru = b;
   }
   if (!lru || !lru_ok)
      return false;
   block_free(screen, lru);
   return true;
}

static struct impact_tram_block *
block_new(struct impact_screen *screen, unsigned pages, bool whole, bool lru)
{
   struct impact_tram *tram = &screen->tram;
   struct drm_impact_tex_alloc req;
   struct drm_impact_tex_free fr;
   struct impact_tram_block *b;

   for (;;) {
      memset(&req, 0, sizeof(req));
      req.size = pages * tram_unit(screen);
      req.align = tram_unit(screen);
      if (drmIoctl(screen->sPriv->fd, DRM_IOCTL_IMPACT_TEX_ALLOC, &req) == 0)
         break;
      if ((errno != ENOMEM && errno != ENOSPC) || !tram_evict(screen, lru)) {
         if (lru)
            fprintf(stderr, "impact: TEX_ALLOC of %u bytes failed: %s\n",
                    req.size, strerror(errno));
         return NULL;
      }
   }
   b = calloc(1, sizeof(*b));
   if (b)
      b->chan = calloc(pages, 1);
   if (b && tram->nr == tram->max) {
      unsigned max = tram->max ? tram->max * 2 : 32;
      void **r = realloc(tram->blocks, max * sizeof(*r));

      if (r) {
         tram->blocks = r;
         tram->max = max;
      }
   }
   if (!b || !b->chan || tram->nr == tram->max ||
       req.offset / tram_unit(screen) + pages > IMPACT_TRAM_MAX_PAGES) {
      fprintf(stderr, "impact: texture memory at %u not usable\n", req.offset);
      memset(&fr, 0, sizeof(fr));
      fr.offset = req.offset;
      drmIoctl(screen->sPriv->fd, DRM_IOCTL_IMPACT_TEX_FREE, &fr);
      if (b)
         free(b->chan);
      free(b);
      return NULL;
   }
   b->offset = req.offset;
   b->npages = pages;
   b->whole = whole;
   tram->blocks[tram->nr++] = b;
   return b;
}

/* First unit of a channel range of pages units with channel mask m free,
 * lowest in texture memory; -1 when none
 */
static int
chan_find(const struct impact_screen *screen, unsigned pages, unsigned m,
          struct impact_tram_block **found)
{
   const struct impact_tram *tram = &screen->tram;
   int best = -1;
   unsigned i, u, j;

   for (i = 0; i < tram->nr; i++) {
      struct impact_tram_block *b = tram->blocks[i];

      if (b->whole || b->npages < pages)
         continue;
      for (u = 0; u + pages <= b->npages; u++) {
         for (j = 0; j < pages && !(b->chan[u + j] & m); j++)
            ;
         if (j < pages)
            continue;
         if (best < 0 || b->offset / tram_unit(screen) + u <
                         (*found)->offset / tram_unit(screen) + (unsigned) best) {
            best = u;
            *found = b;
         }
         break;
      }
   }
   return best;
}

/* Channel search of the vendor's SearchAllSpaces [S]: an L texture takes
 * channel 1, 3 or 2 of channel units in use, an LA texture pair 1, else a
 * new range on channel / pair 0; IMPACT_DEBUG=tramown gives every L/LA
 * texture a range of its own on channel 0
 */
static bool
tram_place(struct impact_screen *screen, struct impact_texobj *t,
           unsigned pages, bool lru)
{
   static const uint8_t order_l[3] = { 1, 3, 2 }, order_la[1] = { 1 };
   const bool share = tex_placed(t) && !t->detail && !(IMPACT_DEBUG & IMPACT_DEBUG_TRAM_OWN);
   struct impact_tram_block *b = NULL;
   int u = -1;
   unsigned k, i;

   t->channel = 0;
   if (share) {
      const bool la = t->cls->kind == IMPACT_TEX_LA;
      const uint8_t *order = la ? order_la : order_l;

      for (k = 0; k < (la ? 1u : 3u) && u < 0; k++) {
         t->channel = order[k];
         u = chan_find(screen, pages, chan_mask(t), &b);
      }
      if (u < 0)
         t->channel = 0;
   }
   if (u < 0) {
      b = block_new(screen, pages, !share, lru);
      if (!b)
         return false;
      u = 0;
   }
   if (b->nuser == b->maxuser) {
      unsigned max = b->maxuser ? 2 * b->maxuser : 4;
      struct impact_texobj **r = realloc(b->user, max * sizeof(*r));

      if (!r) {
         if (!b->nuser && b->whole)
            block_free(screen, b);
         return false;
      }
      b->user = r;
      b->maxuser = max;
   }
   b->user[b->nuser++] = t;
   for (i = 0; i < pages && share; i++)
      b->chan[u + i] |= chan_mask(t);
   b->last_use = MAX2(b->last_use, t->last_use);
   t->block = b;
   t->unit = u;
   t->npages = pages;
   t->offset = b->offset + u * tram_unit(screen);
   t->resident = true;
   return true;
}

/* tex_load word 5: units of the level, 1 for small levels with a side of
 * 32 or more [I: fits all 20 traced sizes]; L8 takes half the RGBA units
 * from 64x64 up (t-slot-*: 64² 1, 128² 4) [T].  L8 and 16 KiB units: small
 * levels from a width of 32 on (8x32 none, 32x8 one) [T, rule I]
 */
static unsigned
level_w5(const struct impact_tex_class *cls, unsigned w, unsigned h)
{
   const unsigned t = w * h;

   const bool l8 = cls->kind == IMPACT_TEX_L && cls->size == 1;

   /*
    * C = 2 and every 12/16-bit level: 64x64-texel tiles, a 12/16-bit level
    * as an 8-bit one of twice the height; levels below 32 wide and at most
    * 32 (16-bit 16) rows take none (irixemu deepshape: 92 shapes of L8 /
    * RGBA8 / L16 / RGBA16 on both C = 2 boards, deeptex L12 / L16 on 1 MiB;
    * the old rule gave 128x8 one unit, 8x64 none [T])
    */
   if ((cls->big || cls->size == 2) && !(IMPACT_DEBUG & IMPACT_DEBUG_OLD_UNITS)) {
      const unsigned h2 = cls->size == 2 ? 2 * h : h;
      /* C = 2 4-bit levels as 8-bit ones of half the width (irixemu tram4:
       * 99 RGBA4 shapes, RGB4, L4, LA4, 3D slice pairs [T])
       */
      const unsigned w2 = cls->big && !cls->size ? MAX2(w / 2, 1) : w;

      if (w2 < 32 && h2 <= 32)
         return 0;
      return DIV_ROUND_UP(w2, 64) * DIV_ROUND_UP(h2, 64);
   }
   if ((l8 || cls->big) && t >= 4096)
      return t / 4096;
   if (l8 || cls->big)
      return w >= 32 ? 1 : 0;
   if (t >= 2048)
      return t / 2048;
   return MAX2(w, h) >= 32 ? 1 : 0;
}

/* Units of a chain level: w5, one more when w5 > 1 or the next level
 * needs a unit too [I: RGBA 16/64/32x8 and L8 64 chains]
 */
static unsigned
chain_units(const struct impact_texobj *t, unsigned l, unsigned nlevels,
            unsigned w)
{
   const unsigned w5 = t->level[l].w5;
   const unsigned w8 = t->cls->big && !t->cls->size ? w / 2 : w;

   if (!w5)
      return 0;
   /* levels below 64 8-bit texels wide (4-bit: 128 texels) take no extra
    * unit with C = 2 and at 12/16 bits (deepshape 16x64, 32x128 chains;
    * irixemu tram4 RGBA8 32x128 / 32x256, RGBA4 64x128 / 64x256 [T])
    */
   if ((t->cls->size == 2 || t->cls->big) && w8 < 64 &&
       !(IMPACT_DEBUG & IMPACT_DEBUG_OLD_UNITS))
      return w5;
   return w5 + (w5 > 1 || (l + 1 < nlevels && t->level[l + 1].w5));
}

/* 4-bit RGB/RGBA chains with C = 2 end before their 1x1 level: libGLcore
 * neither loads nor draws it (irixemu tram4: 25 chains, 1x1 single levels
 * loaded [T]; chains ending above 1x1 by MAX_LEVEL not traced).  libGLcore
 * loads log2(max(2 w, h)) levels of the 8-bit-equivalent w x h of level 0:
 * also no 1x1 for 8-bit chains higher than wide [T], kept here
 */
static unsigned
class_levels(const struct impact_tex_class *cls, const unsigned *w,
             const unsigned *h, unsigned nlevels)
{
   if (nlevels > 1 && cls->big && !cls->size && cls->kind >= IMPACT_TEX_RGB &&
       w[nlevels - 1] == 1 && h[nlevels - 1] == 1)
      return nlevels - 1;
   return nlevels;
}

/* Slot words from unit start on, returns the units used (mgrTM_DoTexLoad):
 * single levels take max(w5, 1) units, word 4 the unit before; in a chain
 * (also one that class_levels cuts to a level) word 4 is the level's last
 * unit, levels below one unit share one; odd levels sit in the second bank
 * (bit 8) [T values, irixemu tram4 2x2 chain]
 */
static unsigned
layout_slots(struct impact_texobj *t, const unsigned *w, const unsigned *h,
             unsigned levels, unsigned start)
{
   const unsigned nlevels = class_levels(t->cls, w, h, levels);
   unsigned l, cur = start;
   bool small = false;

   for (l = 0; l < nlevels; l++) {
      t->level[l].w5 = level_w5(t->cls, w[l], h[l]);
      t->level[l].w = w[l];
      t->level[l].h = h[l];
   }
   if (levels == 1) {
      t->level[0].slot = start;
      t->level[0].w4 = start - 1;	/* 0xffffffff at unit 0 [T] */
      return MAX2(t->level[0].w5, 1);
   }
   for (l = 0; l < nlevels; l++) {
      const unsigned n = chain_units(t, l, nlevels, w[l]);

      if (n) {
         t->level[l].slot = cur | ((l & 1) ? 0x100 : 0);
         t->level[l].w4 = cur + n - 1;
         cur += n;
      }
   }
   for (l = 0; l < nlevels; l++) {
      if (!t->level[l].w5) {
         t->level[l].slot = cur | ((l & 1) ? 0x100 : 0);
         t->level[l].w4 = cur;
         small = true;
      }
   }
   return cur - start + small;
}

static bool
assign_slots(struct impact_screen *screen, struct impact_texobj *t,
             const unsigned *w, const unsigned *h, unsigned nlevels, bool lru)
{
   if (!tram_place(screen, t, layout_slots(t, w, h, nlevels, 0), lru))
      return false;
   t->nlevels = class_levels(t->cls, w, h, nlevels);
   layout_slots(t, w, h, nlevels, t->offset / tram_unit(screen));
   return true;
}

/* 3D texture words [T: t3-size-* 2x1x1 .. 64x64x4]: 0x18a bits 13:10 log2
 * depth, 9:6 log2 height, 5:2 log2 width, bits 29:26 log2 depth - 1 + log2
 * units per slice pair, 25:23 log2 units (mod 16 / 8) [T values of 1 and 4
 * MiB, rule I: fits all 8 distinct];
 * 0x181 2D dims with log2 width + 1 in the low nibble and log2 depth at
 * 22:19, 0x1a2 likewise; tex_load word 5 = units of a slice pair, at least 1
 * (2D rule on the 2W x H pair [I: fits the 7 sizes])
 */
struct impact_tex3d {
   uint32_t r181, r1a2, r18a, w5;
};

static void
tex3d_words(const struct impact_tex_class *cls, unsigned W, unsigned H,
            unsigned D, struct impact_tex3d *w)
{
   const unsigned lw = util_logbase2(W), lh = util_logbase2(H);
   const unsigned ld = util_logbase2(D);
   unsigned lu;

   w->w5 = MAX2(level_w5(cls, 2 * W, H), 1);
   lu = util_logbase2(w->w5);
   w->r181 = (lh << 12) | (lw << 8) | (lh << 4) | (lw + 1) | (ld << 19);
   w->r1a2 = (lh << 8) | ((lw + 1) << 4);
   w->r18a = ((ld + lu - 1) & 0xf) << 26 | (lu & 7) << 23 | (ld << 10) |
             (lh << 6) | (lw << 2);
}

/* Slices are allocated in pairs: w5 units per pair; slot word with bit 8,
 * word 4 the start unit (depth 1, sent as a 2D level: the unit before)
 * [T: t3-size-*, t3-fmt-*]
 */
static bool
assign_slots_3d(struct impact_screen *screen, struct impact_texobj *t,
                unsigned W, unsigned H, unsigned D)
{
   struct impact_tex3d w;
   unsigned cur;

   tex3d_words(t->cls, W, H, D, &w);
   if (!tram_place(screen, t, w.w5 * MAX2(D / 2, 1), true))
      return false;
   cur = t->offset / tram_unit(screen);
   t->nlevels = 1;
   t->level[0].slot = cur | 0x100;
   t->level[0].w4 = D > 1 ? cur : cur - 1;
   t->level[0].w5 = w.w5;
   return true;
}

/* Packing 0x1ef of RGBA results, LA swaps the halves [T] */
static const uint32_t pack_rgba[8] = {
   0x83800, 0x83000, 0x82800, 0x82000, 0x81800, 0x81000, 0x80800, 0x40080000
};
static const uint32_t pack_la[8] = {
   0x83000, 0x83800, 0x82000, 0x82800, 0x81000, 0x81800, 0x80000, 0x40080800
};

/* Host layout of uploaded texels: RGBA through the RGBA-ub path, L/LA/RGB
 * bytes through the expand path (I2F word 1 and expand word 6 of the
 * microcode set, expand words 5.., compress w5 = stored components)
 * [T: t-host-*]
 */
struct impact_host_fmt {
   unsigned cpp;
   unsigned host;	/* IMPACT_HQ_HOST_* */
   uint32_t expand[4];	/* word 1 from the microcode set */
   unsigned nexpand;
   uint32_t store;
   const uint32_t *pack;
   uint32_t clamp;	/* the clamp stage's limit: 255.0, 65535.0 for 12/16-bit storage */
   bool us;		/* 16-bit host components (UNSIGNED_SHORT) */
};

/*
 * 12/16-bit storage (size 2): the host paths with clamp 65535 and 16-bit
 * packing (irixemu deeptex L / LA / RGB / RGBA from bytes, octane-sit and
 * octane-mxi [T]).  UNSIGNED_SHORT hosts: the same paths with 16-bit
 * components, I2F scale 1/65535 and 0xe43 word 4 = 3, into 8-bit storage
 * with clamp 255 (deeptex, deeptex2 *-us [T])
 */
static const uint32_t pack_16[8] = {
   0x103000, 0x102000, 0x101000, 0x40100000, 0x103000, 0x102000, 0x101000,
   0x40100000
};
static const uint32_t pack_la16[8] = {
   0x102000, 0x103000, 0x100000, 0x40101000, 0x102000, 0x103000, 0x100000,
   0x40101000
};
#define CLAMP_8		0x437f0000	/* 255.0 */
#define CLAMP_16	0x477fff00	/* 65535.0 */
#define I2F_1_255	0x3b808081
#define I2F_1_65535	0x37800080

#define HOST_FMT(kind, us, deep) { \
   ((kind) + 1) * ((us) ? 2 : 1), kind, \
   { (kind) == IMPACT_HQ_HOST_L ? 4 : (kind) == IMPACT_HQ_HOST_LA ? 5 : \
     (kind) == IMPACT_HQ_HOST_RGB ? 6 : 0, 0, \
     (kind) != IMPACT_HQ_HOST_RGBA ? 0x3f800000 : 0, \
     (kind) <= IMPACT_HQ_HOST_LA ? 0x3f800000 : 0 }, \
   (kind) == IMPACT_HQ_HOST_RGB ? 3 : (kind) == IMPACT_HQ_HOST_RGBA ? 0 : 4, \
   (kind) == IMPACT_HQ_HOST_RGB ? 4 : (kind) == IMPACT_HQ_HOST_RGBA ? 0 : (kind) + 1, \
   (kind) == IMPACT_HQ_HOST_LA ? ((deep) ? pack_la16 : pack_la) : \
                                 ((deep) ? pack_16 : pack_rgba), \
   (deep) ? CLAMP_16 : CLAMP_8, us }
#define HOST_KINDS(us, deep) { \
   HOST_FMT(IMPACT_HQ_HOST_L, us, deep), HOST_FMT(IMPACT_HQ_HOST_LA, us, deep), \
   HOST_FMT(IMPACT_HQ_HOST_RGB, us, deep), HOST_FMT(IMPACT_HQ_HOST_RGBA, us, deep) }

/* [UNSIGNED_SHORT host][12/16-bit storage][IMPACT_HQ_HOST_*] */
static const struct impact_host_fmt host_fmts[2][2][IMPACT_HQ_HOST_NUM] = {
   { HOST_KINDS(false, false), HOST_KINDS(false, true) },
   { HOST_KINDS(true, false), HOST_KINDS(true, true) },
};
#define host_rgba	host_fmts[0][0][IMPACT_HQ_HOST_RGBA]
#define host_rgb	host_fmts[0][0][IMPACT_HQ_HOST_RGB]
#define host_la		host_fmts[0][0][IMPACT_HQ_HOST_LA]
#define host_l		host_fmts[0][0][IMPACT_HQ_HOST_L]

static const struct impact_host_fmt *
host_fmt(mesa_format f)
{
   switch (f) {
   case MESA_FORMAT_L_UNORM8:
      return &host_l;
   case MESA_FORMAT_LA_UNORM8:
      return &host_la;
   case MESA_FORMAT_RGB_UNORM8:
      return &host_rgb;
   case MESA_FORMAT_A_UNORM8:
      /* ALPHA texels go up as L bytes (libGLcore 0x159 0xc00090 [T]) */
      return &host_l;
   case MESA_FORMAT_L_UNORM16:
      return &host_fmts[1][0][IMPACT_HQ_HOST_L];
   case MESA_FORMAT_LA_UNORM16:
      return &host_fmts[1][0][IMPACT_HQ_HOST_LA];
   case MESA_FORMAT_RGBX_UNORM16:
      return &host_fmts[1][0][IMPACT_HQ_HOST_RGB];
   case MESA_FORMAT_RGBA_UNORM16:
      return &host_fmts[1][0][IMPACT_HQ_HOST_RGBA];
   default:
      return &host_rgba;
   }
}

/* The host path of a stored format into 12/16-bit texels */
static const struct impact_host_fmt *
host_fmt16(mesa_format f)
{
   const struct impact_host_fmt *h = host_fmt(f);

   return &host_fmts[h->us][1][h->host];
}

/* RGBA host rows by the RGBA path, the others by the expand path */
static bool
host_is_rgba(const struct impact_host_fmt *f)
{
   return f->host == IMPACT_HQ_HOST_RGBA;
}

/* 16-bit host components (UNSIGNED_SHORT path) or bytes per component */
static unsigned
host_comps(const struct impact_host_fmt *f, unsigned bytes)
{
   return f->us ? bytes / 2 : bytes;
}

/* Expand-path stages for n texels per GE line (one source row): I2F of
 * the host components, expand to RGBA (w3/w4 RGBA components div 24 and
 * remainder in texels), colour matrix, clamp, compress to the stored
 * components (texels div/mod 8) [T: t-host-*, 1x16 .. 128x128]
 */
static void pp_block(struct impact_cmdbuf *cb, bool cram, uint32_t addr,
                     const uint32_t *a, const uint32_t *b, unsigned n,
                     uint32_t zmask, bool idle);

/* Expand-path stage words of one GE line of n texels */
struct expand_words {
   uint32_t i2f[6], expand[9], cmat[5], clamp[17], compress[6], cleanup[7];
};

static void
expand_words(const struct impact_hq *hq, const struct impact_host_fmt *f,
             unsigned n, struct expand_words *s)
{
   const uint32_t pw = hq->pp_word;
   const unsigned wpl = DIV_ROUND_UP(n * f->cpp, 4);
   const unsigned comps = host_comps(f, n * f->cpp);
   const unsigned rgba = 4 * n;
   unsigned i;

   s->i2f[0] = 4 * (wpl | 1);
   s->i2f[1] = hq->i2f_host[f->host];
   s->i2f[2] = pw;
   s->i2f[3] = comps / 24;
   s->i2f[4] = comps % 24;
   s->i2f[5] = f->us ? I2F_1_65535 : I2F_1_255;
   memset(s->expand, 0, sizeof(s->expand));
   s->expand[0] = pw;
   s->expand[2] = pw;
   s->expand[3] = rgba / 24;
   s->expand[4] = (rgba % 24) / 4;
   memcpy(s->expand + 5, f->expand, 4 * f->nexpand);
   s->expand[6] = hq->expand_host[f->host];
   s->cmat[0] = rgba / 8;
   s->cmat[1] = rgba % 8;
   s->cmat[2] = 0;
   s->cmat[3] = s->cmat[4] = pw;
   s->clamp[0] = pw;
   s->clamp[1] = 0;
   s->clamp[2] = pw;
   s->clamp[3] = rgba / 24;
   s->clamp[4] = rgba % 24;
   for (i = 5; i < 17; i++)
      s->clamp[i] = f->clamp;
   s->compress[0] = 0x1a000;
   s->compress[1] = s->compress[2] = pw;
   s->compress[3] = n / 8;
   s->compress[4] = n % 8;
   s->compress[5] = f->store;
   /* 12/16-bit storage: the remainder of the 16-bit components (deeptex [T]) */
   s->cleanup[0] = ((f->clamp == CLAMP_16 ? 2 * comps : comps) % 8) ? 0x42000000 : 0;
   s->cleanup[1] = 0x42010000;
   s->cleanup[2] = 4 * (wpl | 1);
   s->cleanup[3] = 1;
   s->cleanup[4] = 0x34000;
   s->cleanup[5] = 0;
   s->cleanup[6] = 1;
}

/* Expand path of GE lines of n texels, nb on the second GE (0: as the first) */
static void
emit_expand_path(struct impact_context *imp, const struct impact_host_fmt *f,
                 unsigned n, unsigned nb, bool idle)
{
   struct impact_cmdbuf *cb = &imp->cmd;
   const struct impact_hq *hq = imp->hq;
   const uint32_t s19b[1] = { hq->ent234 };
   const unsigned start = cb->used;
   struct expand_words a, b;

   expand_words(hq, f, n, &a);
   expand_words(hq, f, nb ? nb : n, &b);
   pp_block(cb, false, hq->pp_i2f, a.i2f, b.i2f, 6, IMP_PPZ_I2F, idle);
   pp_block(cb, true, hq->pp_expand, a.expand, b.expand, 5 + f->nexpand,
            IMP_PPZ_I2F, idle);
   pp_block(cb, true, hq->pp_cmat, a.cmat, b.cmat, 5, IMP_PPZ_CMAT, idle);
   pp_block(cb, false, hq->pp_clamp, a.clamp, b.clamp, 17, IMP_PPZ_I2F, idle);
   pp_block(cb, true, hq->pp_compress, a.compress, b.compress, 6,
            IMP_PPZ_COMPRESS, idle);
   pp_block(cb, true, hq->pp_cleanup, a.cleanup, b.cleanup, 7, IMP_PPZ_CLEANUP, idle);
   impact_gemem(cb, true, hq->pp_store, s19b, 1, NULL, 0);
   impact_gemem(cb, true, hq->pp_pack, f->pack, 8, NULL, 0);
   impact_pp_end(cb, IMPACT_PP_STAGES, start);
}

/* The pixel-path program, pairs (GE entry, stage parameters), in both
 * lists, and the cleared chain end word [T]; cached like the stage block
 */
void
impact_emit_chain(struct impact_context *imp, const uint32_t *chain,
                  unsigned n)
{
   static const uint32_t zero1[1] = { 0 };
   const unsigned start = imp->cmd.used;

   impact_gemem(&imp->cmd, true, imp->hq->pp_chain, chain, n, chain, n);
   impact_gemem(&imp->cmd, true, imp->hq->pp_chain_end, zero1, 1, NULL, 0);
   impact_pp_end(&imp->cmd, IMPACT_PP_CHAIN, start);
}

/* chain of a texture upload [T: t-base-16, t-host-*]; libGLcore sends it
 * again for another texture class or host format with the same words
 * (texfmt: A after L; subtex: RGB after LA, TexImage and TexSubImage [T])
 */
static void
emit_tex_chain(struct impact_context *imp, const struct impact_tex_class *cls,
               const struct impact_host_fmt *f)
{
   const struct impact_hq *hq = imp->hq;

   /* again for another class, and after a DrawPixels / CopyPixels / ReadPixels
    * (subtex2 s2-after-* [T]; glBitmap does not)
    */
   if (imp->tex_chain_fmt != f || imp->tex_chain_cls != cls || !imp->tx_valid)
      imp->cmd.pp[IMPACT_PP_CHAIN].len = 0;
   imp->tex_chain_fmt = f;
   imp->tex_chain_cls = cls;

   if (host_is_rgba(f)) {
      const uint32_t c[8] = {
         hq->ent229, 0, hq->ent223, hq->pp_i2f, hq->ent222, hq->pp_cmat,
         hq->ent234, hq->pp_clamp
      };

      impact_emit_chain(imp, c, 8);
   } else {
      const uint32_t c[12] = {
         hq->ent229, 0, hq->ent226, hq->pp_i2f, hq->ent223, hq->pp_expand,
         hq->ent222, hq->pp_cmat, hq->ent237, hq->pp_clamp, hq->ent234,
         hq->pp_compress
      };

      impact_emit_chain(imp, c, 12);
   }
}

/* RGBA-ub pixel-path stages for wpl words per GE line (3D §6b, §6c):
 * I2F {4 (wpl | 1), i2f_host RGBA (0x4064), pp_word, comps / 24,
 * comps % 24, 1/255},
 * colour matrix {comps / 8, comps % 8}, clamp, cleanup with w0 32.0 for
 * lines that are no multiple of 8 bytes [T]; UNSIGNED_SHORT: the components
 * are half the bytes, I2F 1/65535 (deeptex2 rgba16-*-us [T])
 */
struct rgba_ub_words {
   uint32_t i2f[6], cmat[5], clamp[17], cleanup[7];
};

static void
rgba_ub_words(const struct impact_hq *hq, const struct impact_host_fmt *f,
              unsigned wpl, uint32_t cleanup_w6, struct rgba_ub_words *s)
{
   const uint32_t pw = hq->pp_word;
   const unsigned comps = host_comps(f, 4 * wpl);
   unsigned i;

   s->i2f[0] = 4 * (wpl | 1);
   s->i2f[1] = hq->i2f_host[IMPACT_HQ_HOST_RGBA];
   s->i2f[2] = pw;
   s->i2f[3] = comps / 24;
   s->i2f[4] = comps % 24;
   s->i2f[5] = f->us ? I2F_1_65535 : I2F_1_255;
   s->cmat[0] = comps / 8;
   s->cmat[1] = comps % 8;
   s->cmat[2] = 0;
   s->cmat[3] = s->cmat[4] = pw;
   s->clamp[0] = pw;
   s->clamp[1] = 0x1a000;
   s->clamp[2] = pw;
   s->clamp[3] = comps / 24;
   s->clamp[4] = comps % 24;
   for (i = 5; i < 17; i++)
      s->clamp[i] = f->clamp;
   s->cleanup[0] = ((f->clamp == CLAMP_16 ? 2 * comps : comps) % 8) ? 0x42000000 : 0;
   s->cleanup[1] = 0x42010000;
   s->cleanup[2] = 4 * (wpl | 1);
   s->cleanup[3] = 1;
   s->cleanup[4] = 0x34000;
   s->cleanup[5] = 0;
   s->cleanup[6] = cleanup_w6;
}

/* A stage block, the second GE's own list when its line differs */
static void
pp_block(struct impact_cmdbuf *cb, bool cram, uint32_t addr, const uint32_t *a,
         const uint32_t *b, unsigned n, uint32_t zmask, bool idle)
{
   if (b && memcmp(a, b, 4 * n))
      impact_gemem(cb, cram, addr, a, n, b, n);
   else
      impact_gemem_pp(cb, cram, addr, a, n, zmask, idle);
}

/* RGBA-ub path of GE lines of wpl words, wpl_b on the second GE (0: as the first) */
static void
rgba_ub_path(struct impact_context *imp, const struct impact_host_fmt *f,
             unsigned wpl, unsigned wpl_b, uint32_t cleanup_w6, bool idle)
{
   struct impact_cmdbuf *cb = &imp->cmd;
   const struct impact_hq *hq = imp->hq;
   const uint32_t s19b[1] = { hq->ent234 };
   const unsigned start = imp->cmd.used;
   struct rgba_ub_words a, b;

   rgba_ub_words(hq, f, wpl, cleanup_w6, &a);
   rgba_ub_words(hq, f, wpl_b ? wpl_b : wpl, cleanup_w6, &b);
   pp_block(cb, false, hq->pp_i2f, a.i2f, b.i2f, 6, IMP_PPZ_I2F, idle);
   pp_block(cb, true, hq->pp_cmat, a.cmat, b.cmat, 5, IMP_PPZ_CMAT, idle);
   pp_block(cb, false, hq->pp_clamp, a.clamp, b.clamp, 17, IMP_PPZ_I2F, idle);
   pp_block(cb, true, hq->pp_cleanup, a.cleanup, b.cleanup, 7, IMP_PPZ_CLEANUP, idle);
   impact_gemem(cb, true, hq->pp_store, s19b, 1, NULL, 0);
   impact_gemem(cb, true, hq->pp_pack, f->pack, 8, NULL, 0);
   impact_pp_end(&imp->cmd, IMPACT_PP_STAGES, start);
}

void
impact_emit_rgba_ub_path(struct impact_context *imp, unsigned wpl,
                         uint32_t cleanup_w6, bool idle)
{
   rgba_ub_path(imp, &host_rgba, wpl, 0, cleanup_w6, idle);
}

/* 0x8d20 {words per line of GE 0, of GE 1, 0, lines % 3, lines / 3, depth,
 * entry, flags} (__glMgrSendPixels div 3 [S]); flags from words 0..2 and 5:
 * bit 0 w0 + w2 odd, 1 w1 + w2 odd, 2 w0 = 0, 3 w2 = 0, 4 w1 = 0, 7 DMA
 * through the RSS store (not PIO, not the Y-zoom store), 8 depth >= 2
 * [S, T values; w1 T: 2 GE]
 */
static void
xfer_words(uint32_t x[8], unsigned wpl, unsigned wpl_b, unsigned lines,
           unsigned depth, uint32_t entry, bool dma_store)
{
   uint32_t f = 0x08;	/* word 2 is 0 */

   if (wpl & 1)
      f |= 0x01;
   if (wpl_b & 1)
      f |= 0x02;
   if (!wpl)
      f |= 0x04;
   if (!wpl_b)
      f |= 0x10;
   if (dma_store)
      f |= 0x80;
   if (depth >= 2)
      f |= 0x100;
   x[0] = wpl;
   x[1] = wpl_b;
   x[2] = 0;
   x[3] = lines % 3;
   x[4] = lines / 3;
   x[5] = depth;
   x[6] = entry;
   x[7] = f;
}

void
impact_emit_xfer(struct impact_context *imp, unsigned wpl, unsigned wpl_b,
                 unsigned lines, unsigned depth, uint32_t entry,
                 bool dma_store)
{
   uint32_t x[8];

   xfer_words(x, wpl, wpl_b, lines, depth, entry, dma_store);
   impact_opv(&imp->cmd, IMP_OP_PIXEL_XFER, 8, x);
   imp->tx_valid = false;
}

/* Host->board DMA of rows from a listed host object, then start [T] */
void
impact_dma_setup(struct impact_cmdbuf *cb, uint32_t pitch, uint32_t offset,
                 uint32_t rows, uint32_t bytes)
{
   impact_unit1(cb, IMP_DMA_MODE, 0x80000000);
   impact_unit1(cb, IMP_DMA_PITCH, pitch);
   impact_unit1(cb, IMP_DMA_05, 0);
   impact_unit1(cb, IMP_DMA_OFFSET, offset);
   impact_unit1(cb, IMP_DMA_ROWS, rows);
   impact_unit1(cb, IMP_DMA_BYTES, bytes);
}

/* Contiguous rows as the vendor client sends them: one row below 1 MiB,
 * else the row doubled and the rows halved while below 512 KiB
 * (__glMgr_WriteDMAHQSetup / ReadDMAHQSetup loop [S, T one-row cases])
 */
void
impact_dma_coalesce(uint32_t *rows, uint32_t *bytes)
{
   if ((uint64_t) *rows * *bytes < (1u << 20)) {
      *bytes *= *rows;
      *rows = 1;
      return;
   }
   while (*bytes < (512u << 10) && !(*rows & 1)) {
      *bytes *= 2;
      *rows /= 2;
   }
}

void
impact_emit_dma_write(struct impact_context *imp, int sel, uint32_t pitch,
                      uint32_t offset, uint32_t rows, uint32_t bytes)
{
   struct impact_cmdbuf *cb = &imp->cmd;

   impact_dma_setup(cb, pitch, offset, rows, bytes);
   impact_unit1(cb, IMP_DMA_CTRL, IMP_DMA_CTRL_TEX(sel));
   impact_out(cb, IMP_DMA_START);
}

/* Host->board DMA of rows rows of rowbytes contiguous bytes from offset */
void
impact_emit_dma_rows(struct impact_context *imp, int sel, uint32_t offset,
                     uint32_t rows, uint32_t rowbytes)
{
   uint32_t r = rows, b = rowbytes;

   impact_dma_coalesce(&r, &b);
   impact_emit_dma_write(imp, sel, b, offset, r, b);
}

static uint32_t
ilog2(unsigned v)
{
   return util_logbase2(MAX2(v, 1));
}

/* 0x181 of a level: log2 height, log2 width twice [T] */
static uint32_t
tex_dims(unsigned w, unsigned h)
{
   return (ilog2(h) << 12) | (ilog2(w) << 8) | (ilog2(h) << 4) | ilog2(w);
}

/* Texels per strip of a wide level: 64, 128 on two GEs [T: 128, 256] */
static unsigned
strip_texels(const struct impact_context *imp)
{
   return imp->cmd.num_ge > 1 ? 128 : 64;
}

/*
 * Two GEs share a strip row of n texels from 32 words on (expand formats
 * also above 64 texels): the first GE takes half the row's words rounded
 * down to whole 8-byte texel groups (u words: 2, RGB 6), the second the
 * rest; a strip that is the whole source row gives the second at most 64
 * texels (irixemu subtex2 / subtex3 1 and 2 GE: RGBA 63 30+33, 62 30+32,
 * 127 64+63 whole but 62+65 as the first strip of a wider row; RGB 59 24+35
 * texels, L 123 64+59, L 87 40+47 [T]).  Texels of the first GE, 0: one GE.
 */
static unsigned
ge_split(bool two_ge, unsigned n, unsigned cpp, bool contig)
{
   const unsigned words = DIV_ROUND_UP(n * cpp, 4);
   const unsigned u = cpp % 3 ? 2 : 6, tu = 4 * u / cpp;
   unsigned a;

   if (!two_ge || (words < 32 && (cpp >= 4 || n <= 64)))
      return 0;
   a = words / 2 / u * u * 4 / cpp;
   if (contig && n - a > 64)
      a = ALIGN(n - 64, tu);
   return a;
}

/*
 * GE lines of an RGBA strip of tw texels by H rows (libGLcore TexImage and
 * TexSubImage loads, irixemu subtex/subtex2/subtex3 1 and 2 GE, t-size-*,
 * t-host-* [T]): each GE takes its part of a row (ge_split), a line d rows,
 * d the largest divisor of H whose d rows stay within 64 words on either
 * GE; rows merge only when the strip is the whole source row and its
 * stored row a multiple of 8 bytes (RGBA8 odd and one texel wide rows keep
 * theirs, RGBA16 ones merge: deepshape 1x4 [T]).  UNSIGNED_SHORT rows (cpp 8):
 * the same texels per line, twice the words (deeptex2 rgba16-*-us [T]).
 * Cleanup word 6: d, else H for rows of exactly one line (tw = 64 G), else 1.
 */
static bool
rgba_lines(bool two_ge, unsigned tw, unsigned H, unsigned cpp, bool contig,
           bool deep, unsigned *wpl, unsigned *wpl_b, unsigned *lines,
           unsigned *w6)
{
   const unsigned a = ge_split(two_ge, tw, cpp, contig);
   const unsigned g = a ? 2 : 1;
   const unsigned ra = a ? a : tw, rb = a ? tw - a : 0;
   unsigned d = 1, k;

   if (contig && !((deep ? 8 : 4) * tw % 8))
      for (k = 2; k <= H && k * MAX2(ra, rb) <= 64; k++)
         if (!(H % k))
            d = k;
   *wpl = d * ra * cpp / 4;
   *wpl_b = d * rb * cpp / 4;
   *lines = H / d;
   *w6 = d > 1 ? d : (contig && tw == 64 * g ? H : 1);
   return true;
}

/* One transfer of a strip: source columns x0..x0+tw-1 of a W x H (x D)
 * host image, to level texels (dx + x0, dy).  RGBA lines by rgba_lines;
 * expand path: one source row per GE line, unused bytes of the last word in
 * 0x159 bits 15:14 [T: t-host-*].  The pixel-path stages go with every
 * strip, the stage cache drops repeats: libGLcore sends them again for a
 * strip of another width (subtex 96+128 [T]).  The DMA coalesces whole-width
 * rows of 8-byte multiples into one row [T].  Two GEs share strip rows of
 * 32 words and more [T: t-size-*, t-slot-*, t-host-*-128, subtex]
 */
static unsigned tex_pitch(unsigned W, const struct impact_host_fmt *f);

static void
upload_strip(struct impact_context *imp, const struct impact_tex_class *cls,
             const struct impact_host_fmt *f, int sel, unsigned W,
             unsigned H, unsigned D, unsigned x0, unsigned tw, unsigned dx,
             unsigned dy, unsigned spitch, unsigned soff)
{
   const unsigned rowbytes = tw * f->cpp;
   const unsigned row_words = DIV_ROUND_UP(rowbytes, 4);
   const bool dma_coalesce = tw == W && !(rowbytes % 8) && spitch == rowbytes;
   const bool two_ge = imp->cmd.num_ge > 1;
   const bool rgba = host_is_rgba(f);
   /* texels of the first GE when two share the rows, 0 for one GE */
   const unsigned ta = ge_split(two_ge, tw, f->cpp, tw == W);
   const bool split = ta != 0;
   unsigned wpl, wpl_b, lines, gebytes;
   uint32_t r159v;
   const uint32_t e34[5] = { dx + x0, dy, tw, H, (H << 16) | tw };
   /* word 4: host component type, 1 bytes, 3 UNSIGNED_SHORT [T] */
   const uint32_t e43[6] = { 0, 0, 0, 0, f->us ? 3 : 1, 0 };
   static const uint32_t r156[1][2] = { { 0x156, 0xffffffff } };

   uint32_t xw[8], pitch = spitch, crows = H * D, cbytes = rowbytes, dma[3];
   unsigned w6 = 1;

   if (rgba) {
      rgba_lines(two_ge, tw, H, f->cpp, tw == W, f->clamp == CLAMP_16, &wpl, &wpl_b,
                 &lines, &w6);
      gebytes = 4 * (wpl_b ? wpl_b : wpl);
   } else if (split) {
      /* 0x159 carries the second GE's line: the first's is whole words */
      wpl = ta * f->cpp / 4;
      wpl_b = DIV_ROUND_UP((tw - ta) * f->cpp, 4);
      gebytes = (tw - ta) * f->cpp;
      lines = H;
   } else {
      wpl = row_words;
      wpl_b = 0;
      gebytes = rowbytes;
      lines = H;
   }
   if (dma_coalesce) {
      impact_dma_coalesce(&crows, &cbytes);
      pitch = cbytes;
   }
   dma[0] = pitch;
   dma[1] = crows;
   dma[2] = cbytes;
   /*
    * libGLcore keeps the stage blocks over TexSubImage loads: they go again
    * when they differ from the last ones sent, or this strip's 0x8d20 words
    * or DMA pitch, rows and bytes from the last texture strip's, or another
    * pixel transfer ran between; loads of a whole level send them
    * (irixemu subtex/subtex2/subtex3 1/2 GE, scenes, reload: 902 strips [T])
    */
   xfer_words(xw, wpl, wpl_b, lines, D, imp->hq->xfer_tex, true);
   if (!imp->tx_valid || memcmp(imp->tx_dma, dma, sizeof(dma)) ||
       memcmp(imp->tx_xfer, xw, sizeof(xw)))
      impact_pp_stages_reset(&imp->cmd);
   if (rgba)
      rgba_ub_path(imp, f, wpl, wpl_b, w6, two_ge && !split);
   else
      emit_expand_path(imp, f, split ? ta : tw, split ? tw - ta : 0, two_ge && !split);
   /* 0x159: word parity and unused bytes of the (second GE's) line in its
    * stored components, 16-bit with 12/16-bit storage (deeptex small levels,
    * deeptex2 *-us [T])
    */
   {
      const unsigned comps = host_comps(f, gebytes);
      const unsigned gb = f->clamp == CLAMP_16 ? 2 * comps : comps;
      const unsigned ow = DIV_ROUND_UP(gb, 4);

      r159v = 0x00c00000 | cls->r159 | ((ow & 1) << 16);
      if (!rgba)
         r159v |= (4 * ow - gb) << 14;
   }
   {
      const uint32_t r159[1][2] = { { 0x159, r159v } };

      impact_reglist_b(&imp->cmd, r159, 1);
   }
   impact_gemem(&imp->cmd, false, imp->hq->pp_rect, e34, 5, NULL, 0);
   impact_gemem(&imp->cmd, false, imp->hq->pp_send, e43, 6, NULL, 0);
   /* 3D: one DMA of the volume, lines per slice, word 5 = depth [T] */
   impact_opv(&imp->cmd, IMP_OP_PIXEL_XFER, 8, xw);
   memcpy(imp->tx_xfer, xw, sizeof(xw));
   memcpy(imp->tx_dma, dma, sizeof(dma));
   imp->tx_valid = true;
   if (dma_coalesce)
      impact_emit_dma_rows(imp, sel, soff, H * D, rowbytes);
   else
      impact_emit_dma_write(imp, sel, spitch, soff + x0 * f->cpp, H * D, rowbytes);
   impact_reglist_b(&imp->cmd, r156, 1);
}

/* TexImage sequence of mgrTM_SendTexmode1 / mgrTM_DoTexLoad for one level
 * of W x H RGBA-ub texels at offset 0 of the host object on selector sel [T]
 */
/* 0x111 env bits 2:1: DECAL 1, BLEND 2, MODULATE and REPLACE 0 [T] */
static uint32_t
env_bits(GLenum mode)
{
   switch (mode) {
   case GL_DECAL:
      return 1 << 1;
   case GL_BLEND:
      return 2 << 1;
   default:
      return 0;
   }
}

/* The env field of 0x111: ALPHA in an L channel sends 3 for every mode
 * (irixemu texfmt REPLACE / MODULATE / BLEND [T])
 */
static uint32_t
tex_env(struct impact_context *imp, const struct impact_texobj *t, GLenum mode)
{
   struct impact_texsel sel;

   if (imp->tx && impact_texext_select(&t->base.base, &sel))
      return sel.alpha ? 3 << 1 : env_bits(mode);
   return t->cls->alpha ? 3 << 1 : env_bits(mode);
}

/* Rule 12: 12/16-bit RGB/RGBA with C = 2: 0x1a1 = 0 at the end of each
 * load, TexImage levels, TexSubImage and 3D (deeptex, deeptex2 chains, s-*,
 * t3-rgba16 [T]); a 3D draw sends it again (tex_rule12)
 */
static bool
tex_rule12(const struct impact_tex_class *cls)
{
   return cls->big && cls->size == 2 && cls->kind >= IMPACT_TEX_RGB;
}

static void
tex_load_end_1a1(struct impact_context *imp, const struct impact_texobj *t)
{
   if (!tex_rule12(t->cls))
      return;
   impact_reg1(&imp->cmd, 0x1a1, 0, imp->hq->tag_1a1);
   imp->ld_r1a1 = 0;
}

static void
emit_level_upload(struct impact_context *imp, const struct impact_texobj *t,
                  const struct impact_host_fmt *f, int sel, unsigned W,
                  unsigned H, unsigned hwlevel, uint32_t r1a2, bool mip,
                  uint32_t env, unsigned pitch, unsigned soff)
{
   struct impact_cmdbuf *cb = &imp->cmd;
   const struct impact_hq *hq = imp->hq;
   const uint32_t pre[3][3] = {
      { 0x1a0, 0, hq->tag_1a0 }, { 0x18b, 0, hq->tag_18b },
      { 0x111, tex_r111(imp, t) | env, hq->tag_111 }
   };
   const uint32_t e3d[6] = {
      W, 0, hwlevel, t->level[hwlevel].slot, t->level[hwlevel].w4,
      t->level[hwlevel].w5
   };
   static const uint32_t e31e[1] = { 0x152 };
   static const uint32_t save_rss[5] = { 0xffffffff, 0x01400000, 0, 0, 3 };
   unsigned x, tw;

   /* TexDisable, 0x1a0/0x18b/0x111, 0x5f04, then the fence (irixemu texstrip [T]) */
   impact_pp_stages_reset(cb);
   impact_op0(cb, IMP_OP_TEX_DISABLE);
   impact_reglist(cb, pre, 3);
   tex_load_sel(imp, t);
   impact_op1(cb, IMP_OP_TEX_DRAW_5F, 0);
   /* a detail texture: 0x192 = its unit [T: dt-detail] */
   if (t->detail)
      impact_reg1(cb, 0x192, t->level[0].slot & 0xff, imp->screen->ge_sym[69]);
   impact_ge_fence(cb);
   impact_reg1(cb, 0x1a1, tex_r1a1(t) | (mip ? 0xe00 : 0), hq->tag_1a1);
   impact_reg1(cb, 0x1a2, r1a2, hq->tag_1a2);
   imp->ld_r1a1 = tex_r1a1(t) | (mip ? 0xe00 : 0);
   imp->ld_r1a2 = r1a2;
   imp->ld_valid = true;
   impact_opv(cb, IMP_OP_RSS_SAVE, 5, save_rss);
   impact_gemem(cb, false, hq->tex_load, e3d, 6, NULL, 0);
   impact_op0(cb, IMP_OP_TEXLOAD_BEGIN);
   emit_tex_chain(imp, t->cls, f);
   impact_gemem(cb, false, hq->pix_mode, e31e, 1, NULL, 0);

   tw = MIN2(W, strip_texels(imp));
   for (x = 0; x < W; x += tw)
      upload_strip(imp, t->cls, f, sel, W, H, 1, x, tw, 0, 0, pitch, soff);
   impact_op0(cb, IMP_OP_TEXLOAD_END);

   /* the detail texture's second copy: the strips again, no tex_load words [T: dt-*] */
   if (t->detail) {
      impact_op0(cb, IMP_OP_TEXLOAD_BEGIN);
      impact_gemem(cb, false, hq->pix_mode, e31e, 1, NULL, 0);
      for (x = 0; x < W; x += tw)
         upload_strip(imp, t->cls, f, sel, W, H, 1, x, tw, 0, 0, pitch, soff);
      impact_op0(cb, IMP_OP_TEXLOAD_END);
   }
   impact_op0(cb, IMP_OP_RSS_RESTORE);
   impact_reg1(cb, 0x181, 0, hq->tag_181);
   imp->r181 = 0;
   imp->r181_valid = true;
   tex_load_end_1a1(imp, t);
}

/* TexImage3DEXT of the vendor client: 2D setup with the 3D 0x1a2, chain
 * and tex_load without the 0x9b/0x9c brackets, the volume in one DMA (0x8d20
 * word 5 = depth); the 0x111 written first is 0x40400 in all but the
 * 2x2x2 case (stale register value [T]).  Depth 1 goes up as a 2D level
 * (t3-size-2x1x1) [T]
 */
static void
emit_upload_3d(struct impact_context *imp, const struct impact_texobj *t,
               const struct impact_host_fmt *f, int sel, unsigned W,
               unsigned H, unsigned D)
{
   struct impact_cmdbuf *cb = &imp->cmd;
   const struct impact_hq *hq = imp->hq;
   const uint32_t pre[3][3] = {
      { 0x1a0, 0, hq->tag_1a0 }, { 0x18b, 0, hq->tag_18b },
      /* stale class word [T], C bits with 2/4 MiB TRAM */
      { 0x111, 0x40400 | (t->cls->big ? 0x40 : 0), hq->tag_111 }
   };
   static const uint32_t e31e[1] = { 0x152 };
   static const uint32_t save_rss[5] = { 0xffffffff, 0x01400000, 0, 0, 3 };
   const uint32_t e3d[6] = {
      W, 0, 0, t->level[0].slot, t->level[0].w4, t->level[0].w5
   };
   struct impact_tex3d w;

   tex3d_words(t->cls, W, H, D, &w);
   if (D == 1) {
      emit_level_upload(imp, t, f, sel, W, H, 0, w.r1a2, false,
                        tex_env(imp, t, impact_env_mode(&imp->glCtx)), tex_pitch(W, f), 0);
      return;
   }
   /* TexDisable, 0x1a0/0x18b/0x111, 0x5f04, then the fence (irixemu texstrip [T]) */
   impact_pp_stages_reset(cb);
   impact_op0(cb, IMP_OP_TEX_DISABLE);
   impact_reglist(cb, pre, 3);
   /* rule 10: 3D loads follow the 2D select rules [T: 3-*] */
   tex_load_sel(imp, t);
   impact_op1(cb, IMP_OP_TEX_DRAW_5F, 0);
   impact_ge_fence(cb);
   impact_reg1(cb, 0x1a1, tex_r1a1(t), hq->tag_1a1);
   impact_reg1(cb, 0x1a2, w.r1a2, hq->tag_1a2);
   imp->ld_r1a1 = tex_r1a1(t);
   imp->ld_r1a2 = w.r1a2;
   imp->ld_valid = true;
   impact_opv(cb, IMP_OP_RSS_SAVE, 5, save_rss);
   emit_tex_chain(imp, t->cls, f);
   impact_gemem(cb, false, hq->tex_load, e3d, 6, NULL, 0);
   impact_gemem(cb, false, hq->pix_mode, e31e, 1, NULL, 0);
   upload_strip(imp, t->cls, f, sel, W, H, D, 0, W, 0, 0, tex_pitch(W, f), 0);
   impact_op0(cb, IMP_OP_RSS_RESTORE);
   tex_load_end_1a1(imp, t);
}

/* Host layout an image goes up in: L/LA/RGB storage by the expand path,
 * except non-power-of-two images (traced only as INVALID_VALUE) [T];
 * 16-bit images by the UNSIGNED_SHORT paths
 */
static const struct impact_host_fmt *
upload_fmt(const struct impact_texobj *t, const struct gl_texture_image *img)
{
   if (t->cls->size == 2)
      return host_fmt16(img->TexFormat);
   if (!util_is_power_of_two_nonzero(img->Width) ||
       !util_is_power_of_two_nonzero(img->Height))
      return &host_rgba;
   return host_fmt(img->TexFormat);
}

/* Host rows padded to 4 bytes: libGLcore DMAs the application's rows at
 * the default UNPACK_ALIGNMENT (irixemu texstrip: pitch 8 for the 2x2 and 4
 * for the 1x1 RGB level, where packed rows put row 1 of 2x2 at byte 6 [T])
 */
static unsigned
tex_pitch(unsigned W, const struct impact_host_fmt *f)
{
   return ALIGN(W * f->cpp, 4);
}

/* One row of W stored texels (src layout, sbytes each) in the host layout
 * f: L, LA, RGB storage as RGBA for the RGBA path, RGBX16 as RGB16 rows
 */
static void
convert_row(GLubyte *dst, const GLubyte *s, unsigned W,
            const struct impact_host_fmt *src, unsigned sbytes,
            const struct impact_host_fmt *f)
{
   const unsigned sn = src->host + 1, dn = f->host + 1;
   const unsigned one = f->us ? 0xffff : 0xff;
   unsigned x, c;

   for (x = 0; x < W; x++, s += sbytes) {
      unsigned v[4];

      for (c = 0; c < sn; c++) {
         v[c] = src->us ? ((const uint16_t *) s)[c] : s[c];
         if (src->us != f->us)
            v[c] = f->us ? v[c] * 257 : (v[c] * 255 + 32767) / 65535;
      }
      if (sn <= 2) {
         v[3] = sn == 2 ? v[1] : one;
         v[1] = v[2] = v[0];
      } else if (sn == 3) {
         v[3] = one;
      }
      for (c = 0; c < dn; c++) {
         const unsigned k = dn == 2 && c == 1 ? 3 : c;

         if (f->us)
            ((uint16_t *) dst)[dn * x + c] = v[k];
         else
            dst[dn * x + c] = v[k];
      }
   }
}

/* A W x H rectangle at x0, y0 of an image slice as rows of the host
 * layout f at tex_pitch(W)
 */
static bool
copy_rect(struct gl_context *ctx, struct gl_texture_image *img,
          unsigned slice, unsigned x0, unsigned y0, unsigned W, unsigned H,
          const struct impact_host_fmt *f, unsigned pitch, GLubyte *dst)
{
   const struct impact_host_fmt *src = host_fmt(img->TexFormat);
   const unsigned sbytes = _mesa_get_format_bytes(img->TexFormat);
   GLubyte *map;
   GLint stride;
   unsigned x, y;

   ctx->Driver.MapTextureImage(ctx, img, slice, x0, y0, W, H, GL_MAP_READ_BIT,
                               &map, &stride);
   if (!map)
      return false;
   for (y = 0; y < H; y++, dst += pitch) {
      const GLubyte *s = map + y * stride;

      if (sbytes == f->cpp && src->host == f->host)
         memcpy(dst, s, W * f->cpp);
      else
         convert_row(dst, s, W, src, sbytes, f);
      /* ALPHA images are stored with zero colour, the board sees RGBA */
      if (f == &host_rgba && img->_BaseFormat == GL_ALPHA &&
          img->TexFormat != MESA_FORMAT_A_UNORM8)
         for (x = 0; x < W; x++)
            dst[4 * x + 0] = dst[4 * x + 1] = dst[4 * x + 2] = 0xff;
   }
   ctx->Driver.UnmapTextureImage(ctx, img, slice);
   return true;
}

/* The stored texels are the host layout f byte for byte */
static bool
host_rows_same(const struct gl_texture_image *img,
               const struct impact_host_fmt *f)
{
   const struct impact_host_fmt *src = host_fmt(img->TexFormat);

   return _mesa_get_format_bytes(img->TexFormat) == f->cpp &&
          src->host == f->host && src->us == f->us &&
          !(f == &host_rgba && img->_BaseFormat == GL_ALPHA &&
            img->TexFormat != MESA_FORMAT_A_UNORM8);
}

/* One slice of an image as rows of the host layout f at tex_pitch */
static bool
copy_slice(struct gl_context *ctx, struct gl_texture_image *img,
           unsigned slice, const struct impact_host_fmt *f, unsigned pitch,
           GLubyte *dst)
{
   return copy_rect(ctx, img, slice, 0, 0, img->Width, img->Height, f, pitch, dst);
}

static bool
upload_3d(struct impact_context *imp, struct impact_texobj *t,
          struct gl_texture_image *img)
{
   struct gl_context *ctx = &imp->glCtx;
   const unsigned W = img->Width, H = img->Height, D = img->Depth;
   struct impact_bo *bo;
   unsigned z;
   int sel;

   const struct impact_host_fmt *f = upload_fmt(t, img);

   bo = impact_staging_get(imp, (uint64_t) tex_pitch(W, f) * H * D);
   if (!bo)
      return false;
   for (z = 0; z < D; z++) {
      if (!copy_slice(ctx, img, z, f, tex_pitch(W, f),
                      (GLubyte *) bo->map + (size_t) z * tex_pitch(W, f) * H)) {
         impact_staging_put(imp, bo);
         return false;
      }
   }

   sel = impact_dma_bo(imp, bo, IMPACT_SUBMIT_BO_READ);
   if (sel >= 0)
      emit_upload_3d(imp, t, f, sel, W, H, D);
   impact_staging_put(imp, bo);
   return sel >= 0;
}

/* Large 2D images keep their texels in a host object, which the level
 * load DMAs from (libGLcore DMAs from the application's memory:
 * mgrasFillTxTbl curproc_vtopv [T]); smaller ones stay in malloc memory
 */
#define IMPACT_TEXBO_MIN (64 * 1024)

struct impact_teximage {
   struct swrast_texture_image sw;
   struct impact_bo *bo;
};

static struct impact_teximage *
impact_teximage(struct gl_texture_image *img)
{
   return (struct impact_teximage *) img;
}

static struct gl_texture_image *
impactNewTextureImage(struct gl_context *ctx)
{
   struct impact_teximage *ti = CALLOC_STRUCT(impact_teximage);

   return ti ? &ti->sw.Base : NULL;
}

static GLboolean
impactAllocTextureImageBuffer(struct gl_context *ctx,
                              struct gl_texture_image *img)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   struct impact_teximage *ti = impact_teximage(img);
   const GLuint bytes = _mesa_format_image_size(img->TexFormat, img->Width,
                                                img->Height, 1);

   if (img->TexObject->Target != GL_TEXTURE_2D || bytes < IMPACT_TEXBO_MIN)
      return _swrast_alloc_texture_image_buffer(ctx, img);
   if (!_swrast_init_texture_image(img))
      return GL_FALSE;
   ti->bo = impact_staging_get(imp, bytes);
   if (!ti->bo) {
      free(ti->sw.ImageSlices);
      ti->sw.ImageSlices = NULL;
      return GL_FALSE;
   }
   ti->sw.Buffer = ti->bo->map;
   ti->sw.RowStride = _mesa_format_row_stride(img->TexFormat, img->Width);
   ti->sw.ImageSlices[0] = ti->sw.Buffer;
   return GL_TRUE;
}

static void
impactFreeTextureImageBuffer(struct gl_context *ctx,
                             struct gl_texture_image *img)
{
   struct impact_teximage *ti = impact_teximage(img);

   if (!ti->bo) {
      _swrast_free_texture_image_buffer(ctx, img);
      return;
   }
   /* reused once idle (impact_staging_get) */
   impact_staging_put(IMPACT_CONTEXT(ctx), ti->bo);
   ti->bo = NULL;
   ti->sw.Buffer = NULL;
   free(ti->sw.ImageSlices);
   ti->sw.ImageSlices = NULL;
}

/* Listed in the unsent stream or its submission not retired */
static bool
tex_bo_busy(struct impact_context *imp, struct impact_bo *bo)
{
   unsigned i;

   for (i = 0; i < imp->cmd.nr_bos; i++)
      if (imp->cmd.bo_refs[i] == bo)
         return true;
   return impact_cmd_wait_seq(&imp->cmd, bo->last_seq, true) == -EBUSY;
}

/* CPU writes wait for the loads that read the object */
static void
impactMapTextureImage(struct gl_context *ctx, struct gl_texture_image *img,
                      GLuint slice, GLuint x, GLuint y, GLuint w, GLuint h,
                      GLbitfield mode, GLubyte **map, GLint *stride)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   struct impact_teximage *ti = impact_teximage(img);

   if (ti->bo && (mode & GL_MAP_WRITE_BIT) && tex_bo_busy(imp, ti->bo)) {
      impact_flush_cmds(imp);
      impact_cmd_wait_seq(&imp->cmd, ti->bo->last_seq, false);
   }
   _swrast_map_teximage(ctx, img, slice, x, y, w, h, mode, map, stride);
}

static bool
upload_level(struct impact_context *imp, struct impact_texobj *t,
             struct gl_texture_image *img, unsigned hwlevel, unsigned last,
             unsigned lastw, unsigned lasth, bool mip)
{
   struct gl_context *ctx = &imp->glCtx;
   const struct impact_host_fmt *f = upload_fmt(t, img);
   const unsigned W = img->Width, H = img->Height;
   /* rows of the unpack alignment at the TexImage, as libGLcore DMAs the
    * client's rows (deeptex 1 and 2 texel wide levels [T]; I when the host
    * path differs from the client's format)
    */
   const unsigned pitch = ALIGN(W * f->cpp, t->unpack_align[img->Level] ?
                                            t->unpack_align[img->Level] : 4);
   struct impact_bo *bo, *own = impact_teximage(img)->bo;
   unsigned soff = 0;
   bool stream = false;
   int sel;

   /* the image's own rows when they are the DMA's */
   if (own && host_rows_same(img, f) &&
       (GLuint) impact_teximage(img)->sw.RowStride == pitch) {
      bo = own;
   } else {
      bo = (IMPACT_DEBUG & IMPACT_DEBUG_SUB_STAGING) ? NULL :
           impact_stream_get(imp, (uint64_t) pitch * H, &soff);
      stream = bo != NULL;
      if (!bo)
         bo = impact_staging_get(imp, (uint64_t) pitch * H);
      if (!bo)
         return false;
      if (!copy_slice(ctx, img, 0, f, pitch, (GLubyte *) bo->map + soff)) {
         if (!stream)
            impact_staging_put(imp, bo);
         return false;
      }
   }

   sel = impact_dma_bo(imp, bo, IMPACT_SUBMIT_BO_READ);
   if (sel >= 0)
      /* 0x1a2: the loaded level's log2 height, log2 width and index (t-mip-* [T]:
       * 0x221 for level 1 of an 8x8 chain); the chain's last level made the GE
       * expect a smaller level than the DMA delivered and hung it
       */
      /* a detail texture: the width of both copies (128² 0x780 [T: dt-detail]) */
      emit_level_upload(imp, t, f, sel, W, H, hwlevel,
                        (ilog2(H) << 8) | ((ilog2(W) + t->detail) << 4) | hwlevel, mip,
                        tex_env(imp, t, impact_env_mode(ctx)), pitch, soff);
   if (bo != own && !stream)
      impact_staging_put(imp, bo);
   return sel >= 0;
}

static bool is_mipmap_filter(GLenum f);
static bool deep_source(GLenum type);

/* 3D textures on the board as the vendor takes them: one level, width
 * >= 2, power-of-two sides, depth <= 16 (0x18a table), MIN NEAREST or
 * LINEAR, WRAP_R REPEAT/CLAMP/CLAMP_TO_BORDER [T: t3-*]; mipmap filters
 * and CLAMP_TO_EDGE on R (vendor: INVALID_ENUM) and the rest draw in swrast
 */
static bool
tex3d_hw(struct gl_context *ctx, const struct gl_texture_object *t)
{
   const struct gl_texture_image *img = t->Image[0][t->Attrib.BaseLevel];
   const struct gl_sampler_object *samp = _mesa_get_samplerobj(ctx, 0);

   if ((IMPACT_DEBUG & IMPACT_DEBUG_NO_TEX3D) || !img)
      return false;
   return img->Width >= 2 && img->Depth <= 16 &&
          util_is_power_of_two_nonzero(img->Width) &&
          util_is_power_of_two_nonzero(img->Height) &&
          util_is_power_of_two_nonzero(img->Depth) &&
          !is_mipmap_filter(samp->Attrib.MinFilter) &&
          samp->Attrib.WrapR != GL_CLAMP_TO_EDGE;
}

static bool
src_texture(GLenum s)
{
   return s == GL_TEXTURE || s == GL_TEXTURE0;
}

static bool
src_fragment(GLenum s)
{
   return s == GL_PREVIOUS || s == GL_PRIMARY_COLOR;
}

/* COMBINE expressed by the board: MODULATE of texture and fragment colour,
 * unscaled, except ALPHA textures (stored with white colour)
 */
static bool
combine_is_modulate(const struct gl_tex_env_combine_state *c, GLenum base)
{
   return base != GL_ALPHA &&
          c->ModeRGB == GL_MODULATE && c->ModeA == GL_MODULATE &&
          !c->ScaleShiftRGB && !c->ScaleShiftA &&
          ((src_texture(c->SourceRGB[0]) && src_fragment(c->SourceRGB[1])) ||
           (src_fragment(c->SourceRGB[0]) && src_texture(c->SourceRGB[1]))) &&
          ((src_texture(c->SourceA[0]) && src_fragment(c->SourceA[1])) ||
           (src_fragment(c->SourceA[0]) && src_texture(c->SourceA[1]))) &&
          c->OperandRGB[0] == GL_SRC_COLOR && c->OperandRGB[1] == GL_SRC_COLOR &&
          c->OperandA[0] == GL_SRC_ALPHA && c->OperandA[1] == GL_SRC_ALPHA;
}

/* The GL 1.1 env mode the board runs, GL_NONE without a board path; 0x111
 * env field: MODULATE/REPLACE 0, DECAL 1, BLEND 2, no ADD [T]
 */
GLenum
impact_env_mode(struct gl_context *ctx)
{
   const struct gl_fixedfunc_texture_unit *u = &ctx->Texture.FixedFuncUnit[0];
   const struct gl_texture_object *t = ctx->Texture.Unit[0]._Current;
   const struct gl_texture_image *img = t ? t->Image[0][t->Attrib.BaseLevel] : NULL;

   switch (u->EnvMode) {
   case GL_MODULATE:
   case GL_REPLACE:
   case GL_DECAL:
   case GL_BLEND:
      return u->EnvMode;
   case GL_COMBINE:
      if (img && combine_is_modulate(&u->Combine, img->_BaseFormat))
         return GL_MODULATE;
      return GL_NONE;
   default:
      return GL_NONE;
   }
}

static bool
mirrored(GLenum wrap)
{
   return wrap == GL_MIRRORED_REPEAT;
}

static bool tex_make_resident(struct impact_context *imp,
                              struct gl_texture_object *tobj);

/*
 * A detail texture (texext): its level 0 in a range of twice its units of
 * its own on channel 0, slot word 4 the unit before, word 5 both copies
 * (libGLcore's detail TexImage2D: e3d {W, 0, 0, unit, unit - 1, 2 x units},
 * 128² RGBA8 8 units, 256² 32 [T: dt-*]; L8 on channel 0 [T: dt-fmt-l8])
 */
static bool
detail_make_resident(struct impact_context *imp, struct impact_texobj *t)
{
   struct gl_texture_image *img = t->base.base.Image[0][0];
   const struct impact_tex_class *cls;
   unsigned w5, unit;

   if (!img)
      return false;
   t->last_use = ++imp->screen->tram.clock;
   if (t->block)
      t->block->last_use = t->last_use;
   if (!t->base.dirty && t->resident)
      return true;
   cls = tex_class(imp->screen, img->_BaseFormat, img->InternalFormat, true);
   t->detail = true;
   if (t->cls != cls) {
      t->cls = cls;
      tram_release(imp->screen, t);
   }
   w5 = MAX2(level_w5(cls, img->Width, img->Height), 1);
   if (!t->resident && !tram_place(imp->screen, t, 2 * w5, true))
      return false;
   unit = t->offset / tram_unit(imp->screen);
   t->nlevels = 1;
   t->base_level = 0;
   t->mip = false;
   t->level[0].slot = unit;
   t->level[0].w4 = unit - 1;
   t->level[0].w5 = 2 * w5;
   t->level[0].w = img->Width;
   t->level[0].h = img->Height;
   if (!upload_level(imp, t, img, 0, 0, img->Width, img->Height, false)) {
      tram_release(imp->screen, t);
      return false;
   }
   t->base.dirty = false;
   imp->tex_on = false;
   impact_state_clobber(imp, IMPACT_ST_TEXTURE);
   return true;
}

/* Texture state without a board path: the draw goes to swrast */
GLbitfield
impact_tex_fallback(struct gl_context *ctx)
{
   const struct gl_texture_object *t = ctx->Texture.Unit[0]._Current;
   const struct gl_sampler_object *samp;
   GLbitfield fb = 0;

   if (!(ctx->Texture._EnabledCoordUnits & 1) || !t)
      return 0;
   if (t->Target == GL_TEXTURE_3D && !tex3d_hw(ctx, t))
      fb |= IMPACT_FALLBACK_TEX3D;
   else if (impact_texture_enabled(ctx) &&
            !tex_make_resident(IMPACT_CONTEXT(ctx),
                               (struct gl_texture_object *) t))
      fb |= IMPACT_FALLBACK_NOTRAM;
   else if (IMPACT_CONTEXT(ctx)->tx) {
      unsigned code;
      struct gl_texture_object *d = impact_texext_detail(IMPACT_CONTEXT(ctx), t, &code);

      /* without memory for it the draw samples LINEAR */
      if (d)
         detail_make_resident(IMPACT_CONTEXT(ctx), (struct impact_texobj *) d);
   }
   if (impact_env_mode(ctx) == GL_NONE)
      fb |= IMPACT_FALLBACK_TEXENV;
   samp = _mesa_get_samplerobj(ctx, 0);
   if (mirrored(samp->Attrib.WrapS) || mirrored(samp->Attrib.WrapT) ||
       (t->Target == GL_TEXTURE_3D && mirrored(samp->Attrib.WrapR)))
      fb |= IMPACT_FALLBACK_MIRROR;
   return fb;
}

bool
impact_texture_enabled(struct gl_context *ctx)
{
   const struct gl_texture_object *t = ctx->Texture.Unit[0]._Current;

   if (!(ctx->Texture._EnabledCoordUnits & 1) || !t)
      return false;
   if (t->Target == GL_TEXTURE_3D)
      return tex3d_hw(ctx, t);
   return t->Target == GL_TEXTURE_2D || t->Target == GL_TEXTURE_1D;
}

static bool
is_mipmap_filter(GLenum f)
{
   return f != GL_NEAREST && f != GL_LINEAR;
}

/* Wrap bits of 0x180: S CLAMP 11+14, T CLAMP 12+14, CLAMP_TO_BORDER both
 * 11+12 [T]; one axis to border 11 or 12 alone, CLAMP_TO_EDGE (vendor:
 * REPEAT's word) as CLAMP [I]; MIRRORED_REPEAT draws in swrast
 */
static uint32_t
wrap_bits(GLenum wrap, uint32_t axis)
{
   switch (wrap) {
   case GL_CLAMP_TO_BORDER:
      if (!(IMPACT_DEBUG & IMPACT_DEBUG_NO_BORDER))
         return axis;
      /* fallthrough */
   case GL_CLAMP:
   case GL_CLAMP_TO_EDGE:
      return axis | 0x4000;
   default:
      return 0;
   }
}

/* Register 0x180: bit 16 always, 5 mipmap + 19, 6 linear between levels,
 * 7 MAG linear, 8 MIN linear, wrap bits 11/12/14 [T]
 */
uint32_t impact_tex_filter_word(GLenum min, GLenum mag, GLenum wrap_s,
                                GLenum wrap_t);

uint32_t
impact_tex_filter_word(GLenum min, GLenum mag, GLenum wrap_s, GLenum wrap_t)
{
   uint32_t w = 0x10000;

   if (is_mipmap_filter(min))
      w |= 0x20 | 0x80000;
   if (min == GL_NEAREST_MIPMAP_LINEAR || min == GL_LINEAR_MIPMAP_LINEAR)
      w |= 0x40;
   if (min == GL_LINEAR || min == GL_LINEAR_MIPMAP_NEAREST ||
       min == GL_LINEAR_MIPMAP_LINEAR)
      w |= 0x100;
   if (mag == GL_LINEAR)
      w |= 0x80;
   return w | wrap_bits(wrap_s, 0x800) | wrap_bits(wrap_t, 0x1000);
}

/* Colours in 12-bit fractions, truncated: env colour 0x142 = G<<12 | R,
 * 0x143 = B; border colour 0x184 = G<<12 | R, 0x185 = A<<12 | B [T:
 * texenv-color, t-border-color]
 */
uint32_t impact_color12(float c);

/* libGLcore: trunc(c * 4096) (irixemu texfmt env colour 0.9 -> 3686 [T]),
 * 1.0 held at the 12-bit maximum [I]
 */
uint32_t
impact_color12(float c)
{
   return MIN2((uint32_t)(CLAMP(c, 0.0f, 1.0f) * 4096.0f), 4095u);
}

static uint32_t
border_word(const struct gl_sampler_object *samp, unsigned c)
{
   const float *bc = samp->Attrib.state.border_color.f;

   if (IMPACT_DEBUG & IMPACT_DEBUG_NO_BORDER)
      return 0;
   return impact_color12(bc[c + 1]) << 12 | impact_color12(bc[c]);
}

/* Draw setup of a 3D texture [T: t3-*]: 0x18a, 0x180 with bit 23, MIN
 * LINEAR bits 8 and 6, WRAP_R CLAMP bits 13 + 14, CLAMP_TO_BORDER 13
 */
static void
emit_texture_state_3d(struct impact_context *imp, struct impact_texobj *t,
                      const struct gl_sampler_object *samp)
{
   struct gl_context *ctx = &imp->glCtx;
   struct impact_cmdbuf *cb = &imp->cmd;
   const struct impact_hq *hq = imp->hq;
   struct gl_texture_object *tobj = &t->base.base;
   struct gl_texture_image *img = tobj->Image[0][tobj->Attrib.BaseLevel];
   const GLenum min = samp->Attrib.MinFilter;
   const unsigned W = img->Width, H = img->Height, D = img->Depth;
   struct impact_tex3d w;
   uint32_t wrap_r = 0;

   switch (samp->Attrib.WrapR) {
   case GL_CLAMP_TO_BORDER:
      wrap_r = (IMPACT_DEBUG & IMPACT_DEBUG_NO_BORDER) ? 0x6000 : 0x2000;
      break;
   case GL_CLAMP:
      wrap_r = 0x6000;
      break;
   }
   tex3d_words(t->cls, W, H, D, &w);
   imp->tex_on = true;
   tex_draw_sel(imp, t);
   {
      /* rule 12 at every 3D draw: 0x1a1 = 0 between 0x18a and 0x180
       * (mgrTM_DrawSetup 0x0d99fb68 [S], deeptex2 t3-rgba16, redraw [T])
       */
      const bool r12 = tex_rule12(t->cls);
      uint32_t setup[3][3] = {
         { 0x18a, w.r18a, hq->tag_18a },
         { 0x1a1, 0, hq->tag_1a1 },
         { 0x180, 0x800000 | t->cls->r180 | wrap_r |
                  (min == GL_LINEAR ? 0x40 : 0) |
                  impact_tex_filter_word(min, samp->Attrib.MagFilter,
                                         samp->Attrib.WrapS, samp->Attrib.WrapT),
           hq->tag_180 },
      };
      const uint32_t r111[3] = {
         0x111, tex_r111(imp, t) | tex_env(imp, t, impact_env_mode(ctx)) | 1,
         hq->tag_111
      };
      const uint32_t r184[3][3] = {
         { 0x184, border_word(samp, 0), hq->tag_184 },
         { 0x185, border_word(samp, 2), hq->tag_185 },
         { 0x190, 0, hq->tag_190 }
      };
      const uint32_t slot[4] = {
         hq->slot_sel, hq->slot_level, 0x191, t->level[0].slot
      };
      const uint32_t dims[3][3] = {
         { 0x181, w.r181, hq->tag_181 },
         { 0x183, 1, hq->tag_183 },
         { 0x18c, (W << 13) | H, hq->tag_18c },
      };

      if (r12)
         imp->ld_r1a1 = 0;
      else
         memcpy(setup[1], setup[2], sizeof(setup[1]));
      impact_reglist(cb, (const uint32_t (*)[3]) setup, r12 ? 3 : 2);
      impact_op0(cb, IMP_OP_TEX_ENABLE);
      impact_reglist(cb, &r111, 1);
      impact_op1(cb, IMP_OP_TEX_DRAW_5F, 0);
      impact_reglist(cb, r184, 3);
      impact_opv(cb, IMP_OP_TEX_SLOT, 4, slot);
      impact_reglist(cb, dims, 3);
      imp->r181 = w.r181;
      imp->r181_valid = true;
   }
}

/* Levels the draw samples from the base level on, with their sizes */
static unsigned
tex_levels(const struct gl_texture_object *tobj,
           const struct gl_sampler_object *samp, unsigned *w, unsigned *h)
{
   const unsigned base = tobj->Attrib.BaseLevel;
   unsigned nlevels, l;

   nlevels = is_mipmap_filter(samp->Attrib.MinFilter) ?
             tobj->_MaxLevel - base + 1 : 1;
   nlevels = MIN2(nlevels, MAX_TEXTURE_LEVELS - base);
   for (l = 0; l < nlevels; l++) {
      const struct gl_texture_image *img = tobj->Image[0][base + l];
      w[l] = img ? img->Width : 1;
      h[l] = img ? img->Height : 1;
   }
   return nlevels;
}

/* texture_shrink: a generic RGB/RGBA format with C = 2, whose precision
 * the application left to the GL (libGLcore stores every RGB/RGBA 4-bit
 * on small-TRAM boards, rule 5 [T]); explicit sized formats keep theirs
 */
static bool
shrink_ok(const struct impact_context *imp, const struct impact_tex_class *cls,
          GLint ifmt)
{
   return imp->tex_shrink && cls->big && cls->size == 1 &&
          cls->kind >= IMPACT_TEX_RGB &&
          (ifmt == GL_RGB || ifmt == GL_RGBA || ifmt == 3 || ifmt == 4);
}

/* internal format of a report: 1..4 as the component count */
static const char *
ifmt_name(GLint ifmt)
{
   static const char *const n[4] = { "1", "2", "3", "4" };

   return ifmt >= 1 && ifmt <= 4 ? n[ifmt - 1] : _mesa_enum_to_string(ifmt);
}

/*
 * Placement of a texture's levels; a generic RGB/RGBA texture that fits in
 * fewer units 4-bit first takes free texture memory only, without it the
 * 4-bit class and stays there (shrunk) instead of evicting textures that
 * load again at their next bind
 */
static bool
place_levels(struct impact_context *imp, struct impact_texobj *t,
             const struct gl_texture_image *img0, const unsigned *w,
             const unsigned *h, unsigned nlevels, bool shrink)
{
   static unsigned reported;
   const struct impact_tex_class *cls = t->cls, *small;
   unsigned n8, n4;

   if (!shrink || t->shrunk)
      return assign_slots(imp->screen, t, w, h, nlevels, true);
   small = &tex_classes[cls->big][cls->kind][0];
   n8 = layout_slots(t, w, h, nlevels, 0);
   t->cls = small;
   n4 = layout_slots(t, w, h, nlevels, 0);
   t->cls = cls;
   if (n4 >= n8)
      return assign_slots(imp->screen, t, w, h, nlevels, true);
   if (assign_slots(imp->screen, t, w, h, nlevels, false))
      return true;
   t->cls = small;
   t->shrunk = true;
   if (reported++ < 8)
      fprintf(stderr, "impact: texture %ux%u, %u levels, %s: no texture memory for %u units, "
              "stored 4-bit in %u units\n", w[0], h[0], nlevels, ifmt_name(img0->InternalFormat),
              n8, n4);
   return assign_slots(imp->screen, t, w, h, nlevels, true);
}

/* Texture memory for the bound texture and its upload when changed; false
 * without texture memory or when it cannot be made resident: that draw
 * goes to swrast instead of going out untextured
 */
static bool
same_placement(const struct impact_texobj *t, const struct impact_tex_class *cls,
               const unsigned *w, const unsigned *h, unsigned nlevels,
               unsigned base, bool mip)
{
   unsigned l;

   if (!t->resident || t->cls != cls || t->nlevels != nlevels ||
       t->base_level != base || t->mip != mip)
      return false;
   for (l = 0; l < nlevels; l++)
      if (t->level[l].w != w[l] || t->level[l].h != h[l])
         return false;
   return true;
}

static bool
tex_make_resident(struct impact_context *imp, struct gl_texture_object *tobj)
{
   struct gl_context *ctx = &imp->glCtx;
   struct impact_texobj *t = (struct impact_texobj *) tobj;
   const struct gl_sampler_object *samp = _mesa_get_samplerobj(ctx, 0);
   const unsigned base = tobj->Attrib.BaseLevel;
   struct gl_texture_image *img0 = tobj->Image[0][base];
   unsigned w[MAX_TEXTURE_LEVELS], h[MAX_TEXTURE_LEVELS];
   unsigned nlevels, l;

   if (!imp->screen->tex_mem || !img0)
      return false;
   t->last_use = ++imp->screen->tram.clock;
   if (t->block)
      t->block->last_use = t->last_use;

   if (tobj->Target == GL_TEXTURE_3D) {
      if (!t->base.dirty && t->resident)
         return true;
      t->cls = tex_class(imp->screen, img0->_BaseFormat,
                         img0->InternalFormat, imp->screen->tram_big);
      tram_release(imp->screen, t);
      if (!assign_slots_3d(imp->screen, t, img0->Width, img0->Height,
                           img0->Depth) || !upload_3d(imp, t, img0)) {
         tram_release(imp->screen, t);
         return false;
      }
   } else {
      const bool mip = is_mipmap_filter(samp->Attrib.MinFilter);
      const struct impact_tex_class *cls;
      unsigned nl;
      bool shrink;

      nlevels = tex_levels(tobj, samp, w, h);
      /* a detail draw lists level 1 of a non-mipmapped base too, loaded
       * with the MIN filter's 0x1a1 field (0x34026 [T: chk-dt-white])
       */
      if (!mip && imp->tx) {
         unsigned code;

         if (impact_texext_detail(imp, tobj, &code) && code) {
            w[1] = tobj->Image[0][1]->Width;
            h[1] = tobj->Image[0][1]->Height;
            nlevels = 2;
         }
      }
      if (!t->base.dirty && t->resident &&
          t->nlevels == class_levels(t->cls, w, h, nlevels) && t->base_level == base)
         return true;
      /* 12/16-bit storage for 2D levels and chains with C = 2 (deeptex,
       * deepshape [T]); with C = 0 one small L level (libGLcore takes every
       * L level there too, deeptex 1ge: not compared in the harness yet)
       */
      cls = tex_class(imp->screen, img0->_BaseFormat, img0->InternalFormat,
                      imp->screen->tram_big ||
                      (nlevels == 1 && !level_w5(&tex_classes[0][IMPACT_TEX_L][1], w[0], h[0])));
      shrink = shrink_ok(imp, cls, img0->InternalFormat);
      if (shrink && t->shrunk)
         cls = &tex_classes[cls->big][cls->kind][0];
      nl = class_levels(cls, w, h, nlevels);
      /* a re-specified texture of the same class and sizes loads into its
       * placement (libGLcore: texfmt, reload, subtex init [T])
       */
      if (!same_placement(t, cls, w, h, nl, base, mip)) {
         t->cls = cls;
         tram_release(imp->screen, t);
      }
      if (!t->resident && !place_levels(imp, t, img0, w, h, nlevels, shrink)) {
         static unsigned reported;

         /* which texture does not fit: the first few per process */
         if (reported++ < 8)
            fprintf(stderr, "impact: texture %ux%u, %u levels, %s (base %s) kind %u size %u: no texture memory\n",
                    w[0], h[0], nlevels, ifmt_name(img0->InternalFormat),
                    _mesa_enum_to_string(img0->_BaseFormat), t->cls->kind, t->cls->size);
         return false;
      }
      nl = t->nlevels;
      for (l = 0; l < nl; l++) {
         if (!upload_level(imp, t, tobj->Image[0][base + l], l, nl - 1,
                           w[nl - 1], h[nl - 1], mip)) {
            tram_release(imp->screen, t);
            return false;
         }
      }
   }
   t->base.dirty = false;
   t->base_level = base;
   t->mip = tobj->Target != GL_TEXTURE_3D &&
            is_mipmap_filter(samp->Attrib.MinFilter);
   /* the upload left texturing off in the GE */
   imp->tex_on = false;
   impact_state_clobber(imp, IMPACT_ST_TEXTURE);
   return true;
}

/*
 * Sampled levels of a mipmapped draw as libGLcore (irixemu lodsweep,
 * lodsweep2 [T]), levels absolute: MIN_LOD / MAX_LOD relative to the base
 * level, the first level floor(base + MIN_LOD) and the last base +
 * ceil(MAX_LOD), both within the chain; a MAX_LOD below the clamped MIN_LOD
 * keeps the whole chain.  0x183 = trunc(minimum LOD * 64) << 16 | last
 * (at least 1); no MAX_LOD fraction: rounded up to a level.
 */
static uint32_t
tex_lod_range(const struct gl_sampler_object *samp, unsigned base,
              unsigned nlevels, unsigned *first, unsigned *last)
{
   const float top = nlevels - 1;
   const float lo = CLAMP(samp->Attrib.MinLod, 0.0f, top);
   const float hi = samp->Attrib.MaxLod;

   *first = base + (unsigned) lo;
   if (hi < lo || hi >= top)
      *last = base + nlevels - 1;
   else
      *last = base + (unsigned) ceilf(hi);
   return (uint32_t) ((base + lo) * 64.0f) << 16 | MAX2(*last, 1);
}

/*
 * Draw words of a detail texture (texext): 0x192 = the detail's unit
 * (libGLcore at the detail TexImage2D and MAG_FILTER LINEAR_DETAIL [T]),
 * the LOD function as 0x190 = 0 and 32 x 0xec10 {0xc52, 0xc78, 0x194,
 * entry} when the board holds another one (libGLcore at glDetailTexFuncSGIS
 * [T: dt-func-*]); here at the draw [I]
 */
static void
emit_detail(struct impact_context *imp, struct gl_texture_object *tobj,
            struct gl_texture_object *detail)
{
   struct impact_cmdbuf *cb = &imp->cmd;
   const struct impact_hq *hq = imp->hq;
   const struct impact_texobj *d = (const struct impact_texobj *) detail;
   uint32_t tab[IMPACT_DETAIL_ENTRIES];
   unsigned k;

   impact_reg1(cb, 0x192, d->level[0].slot & 0xff, imp->screen->ge_sym[69]);
   impact_texext_detail_table(tobj, tab);
   if (!impact_texext_dtab_send(imp, tab))
      return;
   impact_reg1(cb, 0x190, 0, hq->tag_190);
   for (k = 0; k < IMPACT_DETAIL_ENTRIES; k++) {
      const uint32_t s4[4] = { hq->slot_sel, imp->screen->ge_sym[71], 0x194, tab[k] };

      impact_opv(cb, IMP_OP_TEX_SLOT, 4, s4);
   }
}

void
impact_emit_texture_state(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;
   struct impact_cmdbuf *cb = &imp->cmd;
   const struct impact_hq *hq = imp->hq;
   struct gl_texture_object *tobj = ctx->Texture.Unit[0]._Current;
   const struct gl_fixedfunc_texture_unit *u = &ctx->Texture.FixedFuncUnit[0];
   struct impact_texobj *t;
   const struct gl_sampler_object *samp;
   unsigned w[MAX_TEXTURE_LEVELS], h[MAX_TEXTURE_LEVELS];
   unsigned nlevels, l, first, last, base, dcode = 0;
   uint32_t env, r180, r183, dw, dh;
   struct gl_texture_object *detail = NULL;
   bool mip;

   if (!impact_texture_enabled(ctx)) {
      /* __glMgrSaveTexmode / mgrTM_DrawSetup with texturing off [T] */
      static const uint32_t off[4] = { 1, 0, 0, 0 };

      if (!imp->tex_on)
         return;
      imp->tex_on = false;
      impact_opv(cb, IMP_OP_TEXMODE_SAVE, 4, off);
      impact_op1(cb, IMP_OP_TEX_DRAW_5F, 0);
      impact_op0(cb, IMP_OP_TEX_DISABLE);
      return;
   }

   t = (struct impact_texobj *) tobj;
   samp = _mesa_get_samplerobj(ctx, 0);
   /* impact_tex_fallback made it resident or took swrast */
   if (!t->resident)
      return;
   if (tobj->Target == GL_TEXTURE_3D) {
      emit_texture_state_3d(imp, t, samp);
      return;
   }
   nlevels = class_levels(t->cls, w, h, tex_levels(tobj, samp, w, h));
   base = tobj->Attrib.BaseLevel;
   mip = is_mipmap_filter(samp->Attrib.MinFilter);
   r180 = t->cls->r180 | impact_tex_filter_word(samp->Attrib.MinFilter,
                                                 samp->Attrib.MagFilter,
                                                 samp->Attrib.WrapS,
                                                 samp->Attrib.WrapT);
   if (mip) {
      /* the hardware's level k: 0x181 / 0x18c sizes >> k, so the sizes are
       * the first level's << first (ls2-big-* [T]); last level 0 drops the
       * mipmap bits 5 and 19 (lsw-maxlod-0, lsw-maxlevel-0 [T])
       */
      r183 = tex_lod_range(samp, base, nlevels, &first, &last);
      dw = w[first - base] << first;
      dh = h[first - base] << first;
      if (!last)
         r180 &= ~(0x20 | 0x80000);
   } else {
      /* the base level as level 0 (libGLcore: level 0 whatever the base
       * level, ls2-lin-base2 [T]; GL samples the base level)
       */
      first = last = base = 0;
      r183 = 1;
      dw = w[0];
      dh = h[0];
   }

   /* detail texture (texext): 0x181 bits 18:16 = level code */
   if (imp->tx) {
      detail = impact_texext_detail(imp, tobj, &dcode);
      if (!detail || !dcode || !((struct impact_texobj *) detail)->resident ||
          ((struct impact_texobj *) detail)->base.dirty || t->nlevels < 2) {
         detail = NULL;
         dcode = 0;
      }
   }
   /* libGLcore's detail draw (mgrTM_DrawSetup 0x0d99f704, 0x0d99f9ec..0x0d99fa80
    * [S, T: dtl-*, dt-mip-nearest]): levels to at least 1, 0x180
    * bits 19, 10 (128² detail), 9, 6, 5, 0x183 bits 15:10 of the function
    */
   if (detail) {
      r180 |= 0x80000 | 0x200 | 0x40 | 0x20 |
              (detail->Image[0][0]->Width == 128 ? 0x400 : 0);
      last = MAX2(last, 1);
      r183 |= impact_texext_detail_r183(tobj);
   }

   /* register 0x111: class word, env bits, bit 0 enabled [T] */
   tex_draw_sel(imp, t);
   env = tex_r111(imp, t) | tex_env(imp, t, impact_env_mode(ctx));

   if (u->EnvMode == GL_BLEND) {
      const uint32_t ec[2][3] = {
         { 0x142, impact_color12(u->EnvColor[1]) << 12 |
                  impact_color12(u->EnvColor[0]), hq->tag_142 },
         { 0x143, impact_color12(u->EnvColor[2]), hq->tag_143 }
      };
      impact_reglist(cb, ec, 2);
   }

   /* draw setup at glBegin (t-base-16, t-mip-64-lml) [T] */
   imp->tex_on = true;
   {
      const uint32_t r111[3] = { 0x111, env | 1, hq->tag_111 };
      /* 0x190: the first level of the slot lists [T: lsw-minlod-*] */
      const uint32_t r184[3][3] = {
         { 0x184, border_word(samp, 0), hq->tag_184 },
         { 0x185, border_word(samp, 2), hq->tag_185 },
         { 0x190, first, hq->tag_190 }
      };
      const uint32_t dims[3][3] = {
         { 0x181, tex_dims(dw, dh) | dcode << 16, hq->tag_181 },
         { 0x183, r183, hq->tag_183 },
         /* width at bit 13 [T: t-size-*, t-host-1x16 0x2010, t3 4x8 0x8008] */
         { 0x18c, (dw << 13) | dh, hq->tag_18c },
      };

      if (detail)
         emit_detail(imp, tobj, detail);
      impact_reg1(cb, 0x180, r180, hq->tag_180);
      impact_op0(cb, IMP_OP_TEX_ENABLE);
      impact_reglist(cb, &r111, 1);
      impact_op1(cb, IMP_OP_TEX_DRAW_5F, 0);
      impact_reglist(cb, r184, 3);
      for (l = first; l <= last; l++) {
         const uint32_t s[4] = {
            hq->slot_sel, hq->slot_level, 0x191, t->level[l - base].slot
         };

         impact_opv(cb, IMP_OP_TEX_SLOT, 4, s);
      }
      /* with every mipmap filter, also of one level (lsw-maxlod-0 [T]) */
      if (mip) {
         impact_reg1(cb, 0x190, first, hq->tag_190);
         for (l = first; l <= last; l++) {
            const uint32_t s[4] = {
               hq->slot_sel, hq->slot_mip, 0x193, t->level[l - base].w4
            };

            impact_opv(cb, IMP_OP_TEX_SLOT, 4, s);
         }
      }
      impact_reglist(cb, dims, 3);
      imp->r181 = dims[0][1];
      imp->r181_valid = true;
   }
}

/* Source types with more than 8 bits per component */
static bool
deep_source(GLenum type)
{
   switch (type) {
   case GL_UNSIGNED_SHORT:
   case GL_SHORT:
   case GL_UNSIGNED_INT:
   case GL_INT:
   case GL_FLOAT:
   case GL_HALF_FLOAT:
   case GL_UNSIGNED_INT_10_10_10_2:
   case GL_UNSIGNED_INT_2_10_10_10_REV:
      return true;
   default:
      return false;
   }
}

/*
 * 16-bit images of 1D/2D textures whose class stores 8 or 12/16 bits, for
 * the UNSIGNED_SHORT host path from wider sources (libGLcore: deeptex,
 * deeptex2 *-us, 8-bit l8-64-us / rgba8-32-us [T]; other wide types go up
 * the same way: I).  Generic RGB/RGBA (texture_shrink may store them 4-bit,
 * no traced 16-bit host load) and the 4-bit formats keep 8-bit images.
 */
static mesa_format
image16_format(struct gl_context *ctx, GLenum target, GLint ifmt)
{
   const GLenum base = _mesa_base_tex_format(ctx, ifmt);
   const unsigned kind = base == GL_LUMINANCE ? IMPACT_TEX_L :
                         base == GL_LUMINANCE_ALPHA ? IMPACT_TEX_LA :
                         base == GL_RGB ? IMPACT_TEX_RGB : IMPACT_TEX_RGBA;
   unsigned size;

   if (!IMPACT_CONTEXT(ctx)->screen->tram_big ||
       (IMPACT_DEBUG & (IMPACT_DEBUG_RGBA_TEX | IMPACT_DEBUG_NO_DEEP)) ||
       (target != GL_TEXTURE_2D && target != GL_PROXY_TEXTURE_2D &&
        target != GL_TEXTURE_1D && target != GL_PROXY_TEXTURE_1D) ||
       _mesa_is_compressed_format(ctx, ifmt) ||
       ifmt == GL_RGB || ifmt == GL_RGBA || ifmt == 3 || ifmt == 4)
      return MESA_FORMAT_NONE;
   size = tex_size(true, kind, ifmt);
   if (!size)
      return MESA_FORMAT_NONE;
   switch (base) {
   case GL_LUMINANCE:
      return MESA_FORMAT_L_UNORM16;
   case GL_LUMINANCE_ALPHA:
      return MESA_FORMAT_LA_UNORM16;
   case GL_RGB:
      return MESA_FORMAT_RGBX_UNORM16;
   case GL_RGBA:
      return MESA_FORMAT_RGBA_UNORM16;
   default:
      return MESA_FORMAT_NONE;
   }
}

static mesa_format
impactChooseTextureFormat(struct gl_context *ctx, GLenum target,
                          GLint internalFormat, GLenum format, GLenum type)
{
   /* L/LA/RGB go up as host bytes through the expand path; rgbatex keeps
    * the RGBA images of the earlier path
    */
   if (!(IMPACT_DEBUG & IMPACT_DEBUG_RGBA_TEX)) {
      const mesa_format f16 = deep_source(type) ?
         image16_format(ctx, target, internalFormat) : MESA_FORMAT_NONE;

      if (f16 != MESA_FORMAT_NONE)
         return f16;
      switch (_mesa_base_tex_format(ctx, internalFormat)) {
      case GL_LUMINANCE:
         return MESA_FORMAT_L_UNORM8;
      case GL_LUMINANCE_ALPHA:
         return MESA_FORMAT_LA_UNORM8;
      case GL_RGB:
         /* without texture memory the host samples: 4-byte texels, one load */
         if (!IMPACT_CONTEXT(ctx)->screen->tex_mem)
#if UTIL_ARCH_LITTLE_ENDIAN
            return MESA_FORMAT_R8G8B8X8_UNORM;
#else
            return MESA_FORMAT_X8B8G8R8_UNORM;
#endif
         return MESA_FORMAT_RGB_UNORM8;
      case GL_ALPHA:
         /* C = 2: an L channel (tex_class) */
         if (IMPACT_CONTEXT(ctx)->screen->tram_big)
            return MESA_FORMAT_A_UNORM8;
         break;
      }
   }
   return MESA_FORMAT_RGBA_UNORM8;
}

static struct gl_texture_object *
impactNewTextureObject(struct gl_context *ctx, GLuint name, GLenum target)
{
   struct impact_texobj *t = CALLOC_STRUCT(impact_texobj);

   if (!t)
      return NULL;
   _mesa_initialize_texture_object(ctx, &t->base.base, name, target);
   t->base.slot = IMPACT_SLOT_NONE;
   t->base.dirty = true;
   t->base.ext.detail_level = -4;
   t->cls = &class_rgba;
   return &t->base.base;
}

static void
impactDeleteTexture(struct gl_context *ctx, struct gl_texture_object *tobj)
{
   tram_release(IMPACT_CONTEXT(ctx)->screen, (struct impact_texobj *) tobj);
   impact_texext_obj_free(tobj);
   _mesa_delete_texture_object(ctx, tobj);
}

static void
mark_dirty(struct gl_context *ctx, struct gl_texture_object *tobj)
{
   impact_texture_object(tobj)->dirty = true;
   IMPACT_CONTEXT(ctx)->dirty |= IMPACT_ST_TEXTURE;
}

static void
impactTexImage(struct gl_context *ctx, GLuint dims,
               struct gl_texture_image *texImage, GLenum format, GLenum type,
               const GLvoid *pixels, const struct gl_pixelstore_attrib *packing)
{
   _mesa_store_teximage(ctx, dims, texImage, format, type, pixels, packing);
   if (texImage->Level < MAX_TEXTURE_LEVELS)
      ((struct impact_texobj *) texImage->TexObject)->unpack_align[texImage->Level] =
         packing->Alignment;
   mark_dirty(ctx, texImage->TexObject);
}

/*
 * Strips of a sub-load from level texel x: up to strip_texels() each, the
 * first one shorter by x % 16 (subtex on the Octane SI+T and MXI: 28+100
 * -> 52+48, 60+196 -> 116+80, 8+88 -> 56+32 [T]; libGLcore of IP30 with a
 * class-0 board model cuts at x % 32 instead)
 */
static unsigned
sub_strip(const struct impact_context *imp, unsigned x, unsigned left)
{
   return MIN2(left, strip_texels(imp) - x % 16);
}

/*
 * libGLcore's TexSubImage2D of a placed level (irixemu subtex, both GE
 * counts [T]): the call loads at once: GE fence, 0x1a1 / 0x1a2 when they
 * differ from the last load's, RSSSave, the level's 0xe3d words,
 * TexLoadBegin, chain, 0x31e, the strips with the sub-rectangle in 0xe34,
 * TexLoadEnd, RSSRestore putting 0x181 back; no TexDisable/0x111 bracket,
 * the draw state stays.  A rectangle libGLcore takes: (x + w) % 32 == 0 or
 * x + w == W, and w >= 32 or w == W (its check at 0x0d9793bc, else
 * INVALID_VALUE [T dis]).  Rows over two GEs split as ge_split (subtex2,
 * subtex3 [T]).  12/16-bit levels the same way, RGB/RGBA ones ending with
 * 0x1a1 = 0, the host path the call's type (deeptex2 s-* [T]).  Other
 * rectangles, formats without a traced sub-load (ALPHA, INTENSITY) and 3D
 * reload the level, as on boards other than HQ4 (Indigo2: other libGLcore,
 * not traced).
 */
static bool
sub_load(struct gl_context *ctx, struct gl_texture_image *img, unsigned x,
         unsigned y, unsigned w, unsigned h, GLenum type)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   struct gl_texture_object *tobj = img->TexObject;
   struct impact_texobj *t = (struct impact_texobj *) tobj;
   struct impact_cmdbuf *cb = &imp->cmd;
   const struct impact_hq *hq = imp->hq;
   const unsigned W = img->Width, H = img->Height;
   const unsigned l = img->Level - tobj->Attrib.BaseLevel;
   const struct impact_host_fmt *f;
   static const uint32_t e31e[1] = { 0x152 };
   static const uint32_t save_rss[5] = { 0xffffffff, 0x01400000, 0, 0, 3 };
   uint32_t r1a1, r1a2;
   struct impact_bo *bo, *own;
   unsigned o, tw, lead, pitch, soff = 0;
   bool stream = false;
   int sel;

   /* the 1x1 level a placed 4-bit chain leaves out (class_levels) */
   if (tobj->Target == GL_TEXTURE_2D && t->resident && !t->base.dirty && t->mip &&
       img->Level >= tobj->Attrib.BaseLevel && l == t->nlevels && W == 1 && H == 1 &&
       t->cls->big && !t->cls->size && t->cls->kind >= IMPACT_TEX_RGB)
      return true;
   if ((IMPACT_DEBUG & IMPACT_DEBUG_NO_SUBLOAD) || imp->screen->chip != IMPACT_CHIP_HQ4 ||
       tobj->Target != GL_TEXTURE_2D ||
       !t->resident || t->base.dirty || img->Level < tobj->Attrib.BaseLevel ||
       l >= t->nlevels || img->Border || !imp->r181_valid ||
       !util_is_power_of_two_nonzero(W) || !util_is_power_of_two_nonzero(H))
      return false;
   if (((x + w) % 32 && x + w != W) || (w < 32 && w != W))
      return false;
   if (t->cls->alpha || img->_BaseFormat == GL_ALPHA || img->_BaseFormat == GL_INTENSITY)
      return false;
   f = upload_fmt(t, img);
   /* a byte source into a 16-bit image: the byte path, its texels exact */
   if (f->us && !deep_source(type))
      f = &host_fmts[0][f->clamp == CLAMP_16][f->host];

   own = impact_teximage(img)->bo;
   if (own && !(IMPACT_DEBUG & IMPACT_DEBUG_SUB_STAGING) && host_rows_same(img, f)) {
      /* the image's own rows: no copy, the rectangle at its offset and row pitch */
      bo = own;
      pitch = impact_teximage(img)->sw.RowStride;
      soff = y * pitch + x * f->cpp;
   } else {
      /* the DMA reads the client's rows as libGLcore: rows of the unpack
       * alignment (subtex2/subtex3 alignment 1: L 61, RGB 177 [T]; others I)
       */
      pitch = ALIGN(w * f->cpp, MAX2(ctx->Unpack.Alignment, 1));
      bo = (IMPACT_DEBUG & IMPACT_DEBUG_SUB_STAGING) ? NULL :
           impact_stream_get(imp, (uint64_t) pitch * h, &soff);
      stream = bo != NULL;
      if (!bo)
         bo = impact_staging_get(imp, (uint64_t) pitch * h);
      if (!bo)
         return false;
      if (!copy_rect(ctx, img, 0, x, y, w, h, f, pitch, (GLubyte *) bo->map + soff)) {
         if (!stream)
            impact_staging_put(imp, bo);
         return false;
      }
   }
   sel = impact_dma_bo(imp, bo, IMPACT_SUBMIT_BO_READ);
   if (sel < 0) {
      if (bo != own && !stream)
         impact_staging_put(imp, bo);
      return false;
   }

   r1a1 = tex_r1a1(t) | (t->mip ? 0xe00 : 0);
   r1a2 = (ilog2(H) << 8) | (ilog2(W) << 4) | l;
   /* a leading strip off the 128-texel grid, also on one GE (subtex2 SIT
    * 64+128: 64 S, 64 S [T])
    */
   lead = x % 128 ? sub_strip(imp, x, w) : 0;
   impact_prim_close(imp);
   impact_ge_fence(cb);
   if (!imp->ld_valid || imp->ld_r1a1 != r1a1 || imp->ld_r1a2 != r1a2) {
      impact_reg1(cb, 0x1a1, r1a1, hq->tag_1a1);
      impact_reg1(cb, 0x1a2, r1a2, hq->tag_1a2);
      imp->ld_r1a1 = r1a1;
      imp->ld_r1a2 = r1a2;
      imp->ld_valid = true;
   }
   if ((IMPACT_DEBUG & IMPACT_DEBUG_SUB_STAGES) || (!x && !y && w == W && h == H))
      impact_pp_stages_reset(cb);
   impact_opv(cb, IMP_OP_RSS_SAVE, 5, save_rss);
   {
      const uint32_t e3d[6] = {
         W, 0, l, t->level[l].slot, t->level[l].w4, t->level[l].w5
      };

      impact_gemem(cb, false, hq->tex_load, e3d, 6, NULL, 0);
   }
   impact_op0(cb, IMP_OP_TEXLOAD_BEGIN);
   emit_tex_chain(imp, t->cls, f);
   impact_gemem(cb, false, hq->pix_mode, e31e, 1, NULL, 0);
   for (o = 0; o < w; o += tw) {
      /* the full strips after a leading one off the strip grid start with
       * the stages again, equal or not (subtex 1 GE 40+216: 56 S, 64 S, 64,
       * 32 S; 96+160: 64 S, 64 S, 32 S [T])
       */
      if (o && o == lead)
         impact_pp_stages_reset(cb);
      tw = sub_strip(imp, x + o, w - o);
      upload_strip(imp, t->cls, f, sel, w, h, 1, o, tw, x, y, pitch, soff);
   }
   impact_op0(cb, IMP_OP_TEXLOAD_END);
   impact_op0(cb, IMP_OP_RSS_RESTORE);
   impact_reg1(cb, 0x181, imp->r181, hq->tag_181);
   tex_load_end_1a1(imp, t);
   tex_load_sel(imp, t);
   if (bo != own && !stream)
      impact_staging_put(imp, bo);
   return true;
}

/*
 * An 8-bit 2D image as the 16-bit format f16 (texels x 257): a wider
 * TexSubImage source into an image stored from bytes, which libGLcore
 * loads by the UNSIGNED_SHORT path (deeptex2 s-*-sub with US [T])
 */
static bool
widen_image(struct gl_context *ctx, struct gl_texture_image *img,
            mesa_format f16)
{
   const struct impact_host_fmt *src = host_fmt(img->TexFormat);
   const unsigned sbytes = _mesa_get_format_bytes(img->TexFormat);
   const unsigned dbytes = _mesa_get_format_bytes(f16);
   const unsigned sn = src->host + 1, dn = dbytes / 2;
   const unsigned W = img->Width, H = img->Height;
   uint16_t *tmp = malloc((size_t) W * H * dbytes), *d = tmp;
   GLubyte *map;
   GLint stride;
   unsigned x, y, c;

   if (!tmp)
      return false;
   ctx->Driver.MapTextureImage(ctx, img, 0, 0, 0, W, H, GL_MAP_READ_BIT,
                               &map, &stride);
   if (!map) {
      free(tmp);
      return false;
   }
   for (y = 0; y < H; y++) {
      const GLubyte *s = map + y * stride;

      for (x = 0; x < W; x++, s += sbytes)
         for (c = 0; c < dn; c++)
            *d++ = c < sn ? s[c] * 257 : 0xffff;
   }
   ctx->Driver.UnmapTextureImage(ctx, img, 0);
   ctx->Driver.FreeTextureImageBuffer(ctx, img);
   img->TexFormat = f16;
   if (!ctx->Driver.AllocTextureImageBuffer(ctx, img)) {
      free(tmp);
      return false;
   }
   ctx->Driver.MapTextureImage(ctx, img, 0, 0, 0, W, H, GL_MAP_WRITE_BIT,
                               &map, &stride);
   if (map) {
      for (y = 0; y < H; y++)
         memcpy(map + y * stride, tmp + (size_t) y * W * dn, (size_t) W * dbytes);
      ctx->Driver.UnmapTextureImage(ctx, img, 0);
   }
   free(tmp);
   /* swrast's texel fetch of the new format; the board state is unchanged */
   _swrast_InvalidateState(ctx, _NEW_TEXTURE_OBJECT);
   return map != NULL;
}

static void
impactTexSubImage(struct gl_context *ctx, GLuint dims,
                  struct gl_texture_image *texImage,
                  GLint xoffset, GLint yoffset, GLint zoffset,
                  GLsizei width, GLsizei height, GLsizei depth,
                  GLenum format, GLenum type, const GLvoid *pixels,
                  const struct gl_pixelstore_attrib *packing)
{
   if (dims == 2 && deep_source(type) && !host_fmt(texImage->TexFormat)->us) {
      const mesa_format f16 = image16_format(ctx, texImage->TexObject->Target,
                                             texImage->InternalFormat);

      if (f16 != MESA_FORMAT_NONE && !widen_image(ctx, texImage, f16)) {
         _mesa_error(ctx, GL_OUT_OF_MEMORY, "glTexSubImage2D");
         return;
      }
   }
   _mesa_store_texsubimage(ctx, dims, texImage, xoffset, yoffset, zoffset,
                           width, height, depth, format, type, pixels, packing);
   if (!width || !height || !depth)
      return;
   if (dims != 2 || !sub_load(ctx, texImage, xoffset, yoffset, width, height, type))
      mark_dirty(ctx, texImage->TexObject);
}

static void
impactCopyTexSubImage(struct gl_context *ctx, GLuint dims,
                      struct gl_texture_image *texImage,
                      GLint xoffset, GLint yoffset, GLint slice,
                      struct gl_renderbuffer *rb, GLint x, GLint y,
                      GLsizei width, GLsizei height)
{
   _mesa_meta_CopyTexSubImage(ctx, dims, texImage, xoffset, yoffset, slice,
                              rb, x, y, width, height);
   mark_dirty(ctx, texImage->TexObject);
}

static void
impactGenerateMipmap(struct gl_context *ctx, GLenum target,
                     struct gl_texture_object *tobj)
{
   _mesa_generate_mipmap(ctx, target, tobj);
   mark_dirty(ctx, tobj);
}

/* swrast rendered into the image: upload it again */
static void
impactFinishRenderTexture(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
   _swrast_finish_render_texture(ctx, rb);
   if (rb->TexImage)
      mark_dirty(ctx, rb->TexImage->TexObject);
}

void
impactInitTextureFuncs(struct dd_function_table *functions)
{
   functions->FinishRenderTexture = impactFinishRenderTexture;
   functions->NewTextureImage = impactNewTextureImage;
   functions->AllocTextureImageBuffer = impactAllocTextureImageBuffer;
   functions->FreeTextureImageBuffer = impactFreeTextureImageBuffer;
   functions->MapTextureImage = impactMapTextureImage;
   functions->ChooseTextureFormat = impactChooseTextureFormat;
   functions->NewTextureObject = impactNewTextureObject;
   functions->DeleteTexture = impactDeleteTexture;
   functions->TexImage = impactTexImage;
   functions->TexSubImage = impactTexSubImage;
   functions->CopyTexSubImage = impactCopyTexSubImage;
   functions->GenerateMipmap = impactGenerateMipmap;
}
