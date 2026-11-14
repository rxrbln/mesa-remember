/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 *
 * Plane setup, support objects and the per tile pass order follow
 * Source/disp.c, Source/pkisp.c and Source/dregion.c:
 * Copyright 1995-2022 Imagination Technologies, MIT license.
 */

/**
 * \file pcx_scene.c
 * Triangles and convex polygons as ISP objects (a depth plane, one
 * perpendicular plane per edge, scissor planes, duplicated depth planes
 * for extra passes), binned per 32 x 32 tile, and the region stream with
 * the background, padding and flush objects and the translucent passes.
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "pcx_scene.h"

#define MINI(a, b)	((a) < (b) ? (a) : (b))
#define MAXI(a, b)	((a) > (b) ? (a) : (b))

/* Per tile plane budget kept free for padding, flushes and pass starts */
#define PCX_TILE_RESERVE	64
/* Region stream words reserved per tile (header, padding, flushes) */
#define PCX_REGION_TILE_WORDS	48

/* Fixed TSP blocks at the start of every scene, DWORD offsets */
#define TSP_CLEAR	(PCX_TSP_FIRST_DWORD)
#define TSP_FLUSH	(TSP_CLEAR + 2)
#define TSP_TRANS	(TSP_FLUSH + 2)
#define TSP_RECT	(TSP_TRANS + 8)
#define TSP_FIXED_END	(TSP_RECT)

static inline uint32_t
le(uint32_t v)
{
   return pcx_le32(v);
}

/* PackTo20Bit (Source/pto20b.h): 4 bit exponent, sign magnitude 15 bit mantissa */
int32_t
pcx_pack_20bit(float v)
{
   const uint32_t iv = pcx_fui(v);
   const int exp = (int) ((iv >> 23) & 0xff) - 102;
   int32_t m = (int32_t) ((iv & 0x7fffff) | 0x800000);

   if (exp >= 0) {
      if (exp > 14)
         return (14 << 16) | 0x7fff | ((iv >> 16) & 0x8000);
      m >>= 9;
      m |= (iv >> 16) & 0x8000;
      return (exp << 16) | m;
   }
   if (exp < -15)
      return 0;
   m >>= -exp;
   m += 1 << 8;
   m >>= 9;
   m |= (iv >> 16) & 0x8000;
   return m;
}

static inline bool
is_perp(uint32_t instr)
{
   return instr == PCX_ISP_FORW_PERP;
}

/* One plane in the chip's format, little-endian */
static inline void
wplane(const struct pcx_scene *s, uint32_t *p, float a, float b, float c,
       uint32_t instr, uint32_t tag)
{
   if (s->caps->ieee) {
      const uint32_t ci = pcx_fui(c);

      p[0] = le(pcx_fui(a));
      p[1] = le(pcx_fui(b));
      /* |c| <= 2^-29 as integers: no x87 compare (NaN stays above) */
      p[2] = (s->caps->float_fix && (ci & 0x7fffffffu) <= PCX_MAGIC_FLOAT_FIX_BITS) ?
             0 : le(ci);
      p[3] = le(instr | (tag << 4));
      return;
   }

   /* PCX1: the driver normalises perpendicular planes (hwsabren.c) */
   if (is_perp(instr) && s->caps->sw_edge_scale) {
      const float sc = 1.0f / (fabsf(c) + 2.0f * PCX_MAX_CENTRE *
                               (fabsf(a) + fabsf(b)));

      a *= sc;
      b *= sc;
      c *= sc;
   }
   p[0] = le((instr << PCX1_ISP_INSTR_SHIFT) | ((tag & PCX1_TAG_UPPER6) << 8) |
             ((uint32_t) pcx_pack_20bit(a) & 0xfffff));
   p[1] = le((tag << 20) | ((uint32_t) pcx_pack_20bit(b) & 0xfffff));
   p[2] = le((uint32_t) (int32_t) (c * 2147483648.0f));
}

static inline uint32_t *
isp_at(struct pcx_scene *s, uint32_t pos)
{
   return s->buf.isp + pos;
}

/* A flat plane: background, flush and dummy objects (PackBackgroundPlane) */
static void
wflat(struct pcx_scene *s, uint32_t pos, float c, uint32_t instr, uint32_t tag)
{
   wplane(s, isp_at(s, pos), 0.0f, 0.0f, c, instr, tag);
}

static inline uint32_t
tag_of(const struct pcx_scene *s, uint32_t tsp_dword)
{
   return s->buf.tsp_tag_base + (tsp_dword >> 1);
}

/* Objects must not cross a TLB slot (GetStartOfObject, Source/parmbuff.h) */
static uint32_t
isp_alloc(struct pcx_scene *s, unsigned planes)
{
   const uint32_t n = planes * s->caps->words_per_plane;
   uint32_t pos = s->isp_pos;

   if (s->buf.slot_dwords && pos / s->buf.slot_dwords !=
                             (pos + n - 1) / s->buf.slot_dwords)
      pos = (pos / s->buf.slot_dwords + 1) * s->buf.slot_dwords;
   if (pos + n > PCX_ISP_MAX_DWORDS || pos + n > s->buf.isp_dwords ||
       s->region_est > s->buf.region_dwords) {
      s->full = s->region_est > s->buf.region_dwords ? PCX_FULL_REGION : PCX_FULL_PLANES;
      return ~0u;
   }
   s->isp_pos = pos + n;
   return pos;
}

/* TSP blocks start at even DWORDs */
static uint32_t
tsp_alloc(struct pcx_scene *s, unsigned dwords)
{
   const uint32_t pos = s->tsp_pos;

   dwords = (dwords + 1) & ~1u;
   if (pos + dwords > s->buf.tsp_dwords ||
       tag_of(s, pos + dwords) >= (1u << 18)) {
      s->full = PCX_FULL_TSP;
      return ~0u;
   }
   s->tsp_pos = pos + dwords;
   return pos;
}

static void
tsp_flat(struct pcx_scene *s, uint32_t pos, uint32_t ctrl, uint32_t rgb)
{
   s->tsp_flushed = MINI(s->tsp_flushed, pos);
   s->buf.tsp[pos] = le(ctrl | ((rgb >> 16) & 0xff));
   s->buf.tsp[pos + 1] = le(rgb << 16);
}

/* The 2 x 2 white texel at global translucency 15 (PackTexasTransparent) */
static void
tsp_transparent(struct pcx_scene *s, uint32_t pos)
{
   uint32_t *t = s->buf.tsp + pos;

   s->tsp_flushed = MINI(s->tsp_flushed, pos);

   t[0] = le(PCX_TSP_TEXTURE | PCX_TSP_TRANS | PCX_TSP_DISABLE_FOG |
             (0xfu << PCX_TSP_GTRANS_SHIFT));
   t[1] = 0;
   t[2] = le(1);
   t[3] = 0;
   t[4] = le(s->tex.white << 16);
   t[5] = 0;
   t[6] = le(s->tex.white & 0xffff0000u);
   t[7] = 0;
}

static bool
grow(void **p, uint32_t *cap, uint32_t need, size_t elem)
{
   uint32_t n = *cap ? *cap : 256;
   void *q;

   if (need <= *cap)
      return true;
   while (n < need)
      n *= 2;
   q = realloc(*p, (size_t) n * elem);
   if (!q)
      return false;
   *p = q;
   *cap = n;
   return true;
}

bool
pcx_scene_init(struct pcx_scene *s, const struct pcx_caps *caps,
               const struct pcx_support_tex *tex)
{
   memset(s, 0, sizeof(*s));
   s->caps = caps;
   s->tex = *tex;
   s->tile_planes = calloc(PCX_MAX_X_TILES * PCX_MAX_X_TILES, sizeof(uint32_t));
   s->tile_start = calloc(PCX_MAX_X_TILES * PCX_MAX_X_TILES + 1, sizeof(uint32_t));
   s->tile_count = calloc(PCX_MAX_X_TILES * PCX_MAX_X_TILES, sizeof(uint32_t));
   s->tile_depth = calloc(PCX_MAX_X_TILES * PCX_MAX_X_TILES, sizeof(float));
   return s->tile_planes && s->tile_start && s->tile_count && s->tile_depth;
}

void
pcx_scene_fini(struct pcx_scene *s)
{
   free(s->tile_planes);
   free(s->tile_start);
   free(s->tile_count);
   free(s->tile_depth);
   free(s->bins);
   free(s->tobjs);
   free(s->sorted);
   free(s->region);
   free(s->pass_of);
   free(s->pass_box);
   free(s->pass_mask);
   free(s->pass_flags);
   free(s->omask);
   free(s->omask_ok);
   free(s->tedges);
   free(s->rec_ops);
   free(s->rec_verts);
   free(s->rec_states);
   free(s->rec_faces);
   free(s->rec_ptrs);
   free(s->keep_word);
   free(s->order);
   free(s->order_tmp);
   free(s->vset_light);
   free(s->pass_vset);
   free(s->edges);
   free(s->kedges);
   free(s->dreg);
   free(s->dreg_tmp);
   free(s->vf_tmp);
   memset(s, 0, sizeof(*s));
}

/*
 * Support objects (AddDummyPlanesL, Source/pkisp.c; pcx2-validate.c):
 * background C = 0, flush C = -1, translucent flush, begin translucent
 * (begin_trans + rev_invis), the 8 and 32 plane padding dummies
 */
static void
support_objects(struct pcx_scene *s)
{
   const unsigned wpp = s->caps->words_per_plane;
   const uint32_t clear = tag_of(s, TSP_CLEAR), flush = tag_of(s, TSP_FLUSH);
   const uint32_t trans = tag_of(s, TSP_TRANS);
   uint32_t pos = 0, i;

   s->bg_clear = (1u << PCX_OBJ_PCOUNT_SHIFT) | pos;
   wflat(s, pos, s->bg_depth, PCX_ISP_FORW_VISIB_FP, clear);
   pos += wpp;
   s->bg_keep = (1u << PCX_OBJ_PCOUNT_SHIFT) | pos;
   wflat(s, pos, s->bg_depth, PCX_ISP_FORW_VISIB_FP, trans);
   pos += wpp;
   s->flush_ptr = (1u << PCX_OBJ_PCOUNT_SHIFT) | pos;
   wflat(s, pos, -1.0f, PCX_ISP_FORW_VISIB_FP, flush);
   pos += wpp;
   s->tflush_ptr = (1u << PCX_OBJ_PCOUNT_SHIFT) | pos;
   wflat(s, pos, -1.0f, PCX_ISP_FORW_VISIB_FP, trans);
   pos += wpp;
   s->trans_ptr = ((uint32_t) PCX_TRANS_START_PLANES << PCX_OBJ_PCOUNT_SHIFT) | pos;
   wflat(s, pos, -1.0f, PCX_ISP_BEGIN_TRANS, trans);
   wflat(s, pos + wpp, -1.0f, PCX_ISP_REV_INVIS, trans);
   pos += PCX_TRANS_START_PLANES * wpp;
   s->dummy_ptr = ((uint32_t) PCX_DUMMY_PLANES << PCX_OBJ_PCOUNT_SHIFT) | pos;
   wflat(s, pos, -1.0f, PCX_ISP_FORW_VISIB_FP, flush);
   for (i = 1; i < PCX_DUMMY_PLANES; i++)
      wflat(s, pos + i * wpp, -1.0f, PCX_ISP_REV_INVIS, flush);
   pos += PCX_DUMMY_PLANES * wpp;
   s->dummy_large_ptr = ((uint32_t) PCX_DUMMY_PLANES_LARGE << PCX_OBJ_PCOUNT_SHIFT) | pos;
   wflat(s, pos, -1.0f, PCX_ISP_FORW_VISIB_FP, flush);
   for (i = 1; i < PCX_DUMMY_PLANES_LARGE; i++)
      wflat(s, pos + i * wpp, -1.0f, PCX_ISP_REV_INVIS, flush);
   pos += PCX_DUMMY_PLANES_LARGE * wpp;
   /* complete shadow (PackCompleteShadow): everything in shadow before light volumes */
   s->cshadow_ptr = (2u << PCX_OBJ_PCOUNT_SHIFT) | pos;
   wflat(s, pos, PCX_DEPTH_NEAR, PCX_ISP_TEST_SHAD_FORW_FP, 0);
   wflat(s, pos + wpp, 0.0f, PCX_ISP_TEST_SHADOW_REV, 0);
   pos += 2 * wpp;
   s->isp_pos = pos;

   memset(s->buf.tsp, 0, TSP_FIXED_END * sizeof(uint32_t));
   s->tsp_flushed = 0;
   tsp_flat(s, TSP_CLEAR, PCX_TSP_DISABLE_FOG, s->clear_color);
   tsp_flat(s, TSP_FLUSH, PCX_TSP_DISABLE_FOG, 0);
   tsp_transparent(s, TSP_TRANS);
   s->tsp_pos = TSP_FIXED_END;
}

static void
reset_geometry(struct pcx_scene *s)
{
   if (s->keep_word)
      memset(s->keep_word, 0, s->keep_cap * sizeof(*s->keep_word));
   s->layer_off = s->layer_dc = 0.0f;
   s->layer_clip = false;
   s->layers = 0;
   s->layer_top = 0.0f;
   s->ndreg = 0;
   s->nbins = 0;
   s->ntobjs = 0;
   s->ntedges = 0;
   s->has_geometry = false;
   s->full = PCX_FULL_NONE;
   s->tiles_used = 0;
   s->nvsets = 0;
   s->region_est = s->xtiles * s->ytiles * PCX_REGION_TILE_WORDS + 4;
   memset(s->tile_planes, 0, s->xtiles * s->ytiles * sizeof(uint32_t));
   for (unsigned i = 0; i < s->xtiles * s->ytiles; i++)
      s->tile_depth[i] = s->bg_depth;
   support_objects(s);
}

void
pcx_scene_set_bg_depth(struct pcx_scene *s, float d)
{
   const unsigned wpp = s->caps->words_per_plane;
   unsigned i;

   if (d == s->bg_depth)
      return;
   s->bg_depth = d;
   wflat(s, 0, d, PCX_ISP_FORW_VISIB_FP, tag_of(s, TSP_CLEAR));
   wflat(s, wpp, d, PCX_ISP_FORW_VISIB_FP, tag_of(s, TSP_TRANS));
   for (i = 0; i < s->xtiles * s->ytiles; i++)
      s->tile_depth[i] = pcx_maxf(s->tile_depth[i], d);
}

void
pcx_scene_reset(struct pcx_scene *s)
{
   reset_geometry(s);
   pcx_scene_rec_reset(s);
}

bool
pcx_scene_begin(struct pcx_scene *s, const struct pcx_buffers *buf,
                unsigned w, unsigned h)
{
   if (!w || !h || w > PCX_MAX_DIM || h > PCX_MAX_DIM)
      return false;
   s->buf = *buf;
   if (s->buf.tsp_dwords < TSP_FIXED_END + 64 || s->buf.isp_dwords < 4096 ||
       s->buf.region_dwords < 4096)
      return false;
   s->width = w;
   s->height = h;
   s->xtiles = (w + PCX_TILE - 1) >> PCX_TILE_SHIFT;
   s->ytiles = (h + PCX_TILE - 1) >> PCX_TILE_SHIFT;
   s->clear = false;
   s->fog = false;
   s->bg_depth = 0.0f;
   s->band_ty0 = 0;
   s->band_ty1 = s->ytiles;
   pcx_scene_reset(s);
   return true;
}

void
pcx_scene_set_clear(struct pcx_scene *s, bool clear, uint32_t rgb)
{
   s->clear = clear;
   s->clear_color = rgb & 0xffffff;
   tsp_flat(s, TSP_CLEAR, PCX_TSP_DISABLE_FOG, s->clear_color);
}

void
pcx_scene_set_fog(struct pcx_scene *s, uint32_t fogamount, uint32_t rgb)
{
   s->fog = true;
   s->fogamount = fogamount;
   s->fogcol = PCX_FOGCOL_BIT24 | (rgb & 0xffffff);
}

/* Pixel box of the planes' integer sample points, clipped; false: empty */
struct pcx_box {
   int x0, y0, x1, y1;		/* inclusive */
   bool clipped;		/* smaller than the vertices' bounds */
};

static bool
clip_box(const struct pcx_scene *s, const struct pcx_state *st,
         float minx, float miny, float maxx, float maxy, struct pcx_box *b,
         unsigned *sc_planes, uint8_t *sc_mask)
{
   /* clipped geometry: well inside the 2^30 range of the fast rounding */
   int x0 = pcx_ceili(pcx_maxf(minx, -65536.0f)), y0 = pcx_ceili(pcx_maxf(miny, -65536.0f));
   int x1 = pcx_floori(pcx_minf(maxx, 65536.0f)), y1 = pcx_floori(pcx_minf(maxy, 65536.0f));
   int cx0 = 0, cy0 = s->band_ty0 << PCX_TILE_SHIFT, cx1 = s->width - 1;
   int cy1 = MINI((int) (s->band_ty1 << PCX_TILE_SHIFT), (int) s->height) - 1;
   uint8_t m = 0;

   if (st->scissor) {
      if (x0 < st->sx0 && (st->sx0 & (PCX_TILE - 1)))
         m |= 1;
      if (x1 >= st->sx1 && (st->sx1 & (PCX_TILE - 1)) && st->sx1 < (int) s->width)
         m |= 2;
      if (y0 < st->sy0 && (st->sy0 & (PCX_TILE - 1)))
         m |= 4;
      if (y1 >= st->sy1 && (st->sy1 & (PCX_TILE - 1)) && st->sy1 < (int) s->height)
         m |= 8;
      cx0 = st->sx0 > cx0 ? st->sx0 : cx0;
      cy0 = st->sy0 > cy0 ? st->sy0 : cy0;
      cx1 = st->sx1 - 1 < cx1 ? st->sx1 - 1 : cx1;
      cy1 = st->sy1 - 1 < cy1 ? st->sy1 - 1 : cy1;
   }
   b->x0 = x0 > cx0 ? x0 : cx0;
   b->y0 = y0 > cy0 ? y0 : cy0;
   b->x1 = x1 < cx1 ? x1 : cx1;
   b->y1 = y1 < cy1 ? y1 : cy1;
   if (b->x0 > b->x1 || b->y0 > b->y1)
      return false;
   b->clipped = b->x0 != x0 || b->y0 != y0 || b->x1 != x1 || b->y1 != y1;
   *sc_mask = m;
   *sc_planes = __builtin_popcount(m);
   return true;
}

/* Scissor edges as perpendicular planes, inside >= 0 at integer samples */
static uint32_t
scissor_planes(struct pcx_scene *s, const struct pcx_state *st,
               uint32_t pos, uint8_t m)
{
   const unsigned wpp = s->caps->words_per_plane;

   if (m & 1) {
      wplane(s, isp_at(s, pos), 1.0f, 0.0f, 0.5f - st->sx0, PCX_ISP_FORW_PERP, 0);
      pos += wpp;
   }
   if (m & 2) {
      wplane(s, isp_at(s, pos), -1.0f, 0.0f, st->sx1 - 0.5f, PCX_ISP_FORW_PERP, 0);
      pos += wpp;
   }
   if (m & 4) {
      wplane(s, isp_at(s, pos), 0.0f, 1.0f, 0.5f - st->sy0, PCX_ISP_FORW_PERP, 0);
      pos += wpp;
   }
   if (m & 8) {
      wplane(s, isp_at(s, pos), 0.0f, -1.0f, st->sy1 - 0.5f, PCX_ISP_FORW_PERP, 0);
      pos += wpp;
   }
   return pos;
}

/* Tiles of the box the edge planes do not exclude */
struct pcx_edges {
   unsigned n;
   const float (*e)[3];		/* a, b, c: inside >= 0 */
};

static inline bool
tile_outside(const struct pcx_edges *ed, int tx0, int ty0, int tx1, int ty1)
{
   unsigned i;

   for (i = 0; i < ed->n; i++) {
      const float a = ed->e[i][0], b = ed->e[i][1];
      const float x = a > 0.0f ? tx1 : tx0, y = b > 0.0f ? ty1 : ty0;

      if (a * x + b * y + ed->e[i][2] < 0.0f)
         return true;
   }
   return false;
}

static bool
budget(struct pcx_scene *s, const struct pcx_box *b, unsigned planes)
{
   const uint32_t lim = s->caps->plane_lim - PCX_TILE_RESERVE -
                        (s->caps->vignette_fix ? PCX_PLANE_CACHE : 0);
   const int tx0 = b->x0 >> PCX_TILE_SHIFT, tx1 = b->x1 >> PCX_TILE_SHIFT;
   const int ty0 = b->y0 >> PCX_TILE_SHIFT, ty1 = b->y1 >> PCX_TILE_SHIFT;
   int tx, ty;

   for (ty = ty0; ty <= ty1; ty++)
      for (tx = tx0; tx <= tx1; tx++)
         if (s->tile_planes[ty * s->xtiles + tx] + planes > lim) {
            s->full = PCX_FULL_TILE;
            return false;
         }
   return true;
}

static bool
add_bin(struct pcx_scene *s, unsigned tile, unsigned list, uint32_t word,
        uint32_t tobj)
{
   struct pcx_bin *bn;

   if (!grow((void **) &s->bins, &s->bins_cap, s->nbins + 1, sizeof(*s->bins))) {
      s->full = PCX_FULL_HOST;
      return false;
   }
   bn = &s->bins[s->nbins++];
   bn->word = word;
   bn->tile = tile;
   bn->list = list;
   bn->pad = s->bin_tie;
   bn->tobj = list == PCX_LIST_OPAQUE ? s->bin_vset : tobj;
   return true;
}

/*
 * One object into the tiles of its box; extras of opaque objects into the
 * highlight and fog lists; tile plane counts and the stream estimate
 */
static bool
bin_object(struct pcx_scene *s, const struct pcx_state *st,
           const struct pcx_box *b, const struct pcx_edges *ed,
           uint32_t word, unsigned planes, uint32_t hl_word, uint32_t fog_word,
           uint32_t tobj)
{
   const int tx0 = b->x0 >> PCX_TILE_SHIFT, tx1 = b->x1 >> PCX_TILE_SHIFT;
   const int ty0 = b->y0 >> PCX_TILE_SHIFT, ty1 = b->y1 >> PCX_TILE_SHIFT;
   const bool test = ed && (tx1 - tx0 > 1 || ty1 - ty0 > 1);
   const unsigned list = st->pass == PCX_PASS_OPAQUE ? PCX_LIST_OPAQUE :
                         st->pass == PCX_PASS_OTRANS ? PCX_LIST_OTRANS :
                         PCX_LIST_TRANS;
   const unsigned cost = planes + (list == PCX_LIST_TRANS ?
                                   PCX_TRANS_START_PLANES + 1 : 0);
   unsigned words = list == PCX_LIST_TRANS ? 3 : 1;
   int tx, ty;

   if (list != PCX_LIST_TRANS)
      words += !!hl_word + !!fog_word;
   s->bin_tie = st->tie_first;
   s->bin_vset = st->vset;
   for (ty = ty0; ty <= ty1; ty++) {
      for (tx = tx0; tx <= tx1; tx++) {
         const unsigned tile = ty * s->xtiles + tx;

         if (test && tile_outside(ed, tx << PCX_TILE_SHIFT, ty << PCX_TILE_SHIFT,
                                  (tx << PCX_TILE_SHIFT) + PCX_TILE - 1,
                                  (ty << PCX_TILE_SHIFT) + PCX_TILE - 1))
            continue;
         if (!add_bin(s, tile, list, word, tobj))
            return false;
         if (list != PCX_LIST_TRANS) {
            if (hl_word && !add_bin(s, tile, list + 1, hl_word, 0))
               return false;
            if (fog_word && !add_bin(s, tile, list + 2, fog_word, 0))
               return false;
         }
         s->tile_planes[tile] += cost + (hl_word ? 4 : 0) + (fog_word ? 4 : 0);
         s->region_est += words;
      }
   }
   s->has_geometry = true;
   return true;
}

/*
 * Z_BUFFER_SIM (Source/d3dcore.h): painter objects in front of all
 * before in their tiles (nearest depth so far per tile), so later depth
 * tested geometry nearer than the earlier geometry of those tiles still
 * covers them, as GL writes no depth without the test
 */
static float
painter_depth(const struct pcx_scene *s, const struct pcx_box *b)
{
   const int tx0 = b->x0 >> PCX_TILE_SHIFT, tx1 = b->x1 >> PCX_TILE_SHIFT;
   const int ty0 = b->y0 >> PCX_TILE_SHIFT, ty1 = b->y1 >> PCX_TILE_SHIFT;
   float m = 0.0f, f;
   int tx, ty;

   for (ty = ty0; ty <= ty1; ty++)
      for (tx = tx0; tx <= tx1; tx++)
         m = pcx_maxf(m, s->tile_depth[ty * s->xtiles + tx]);
   f = m + (1.0f / 2147483648.0f);
   return f > m ? f : nextafterf(m, 1.0f);
}

static inline float
depth_of(const struct pcx_scene *s, const struct pcx_state *st, const struct pcx_vert *v,
         float painter)
{
   if (st->depth == PCX_DEPTH_PAINTER)
      return painter;
   return st->wscale != 0.0f ? v->rhw * st->wscale + v->z : v->z;
}

/* Nearest depth of the depth plane a x + b y + c per tile of the box */
static void
track_depth(struct pcx_scene *s, const struct pcx_box *b, float a, float bb, float c)
{
   const int tx0 = b->x0 >> PCX_TILE_SHIFT, tx1 = b->x1 >> PCX_TILE_SHIFT;
   const int ty0 = b->y0 >> PCX_TILE_SHIFT, ty1 = b->y1 >> PCX_TILE_SHIFT;
   int tx, ty;

   for (ty = ty0; ty <= ty1; ty++) {
      const int ty0p = ty << PCX_TILE_SHIFT, ty1p = ty0p + PCX_TILE - 1;
      const float y0 = b->y0 > ty0p ? b->y0 : ty0p, y1 = b->y1 < ty1p ? b->y1 : ty1p;
      const float dy = pcx_maxf(bb * y0, bb * y1);

      for (tx = tx0; tx <= tx1; tx++) {
         const int tx0p = tx << PCX_TILE_SHIFT, tx1p = tx0p + PCX_TILE - 1;
         const float x0 = b->x0 > tx0p ? b->x0 : tx0p, x1 = b->x1 < tx1p ? b->x1 : tx1p;
         const float d = c + dy + pcx_maxf(a * x0, a * x1);
         float *td = &s->tile_depth[ty * s->xtiles + tx];

         *td = pcx_maxf(*td, d);
      }
   }
}

/* Depth plane over a setup (PackISPCore), flat when the 20 bit A / B overflow */
static void
depth_plane(const struct pcx_setup *t, const float z[3], float bias,
            float *pa, float *pb, float *pc, struct pcx_stats *stats)
{
   const float z0 = (z[0] - z[2]) * t->inv_det, z1 = (z[1] - z[2]) * t->inv_det;
   const float a = z0 * t->adj[0][0] + z1 * t->adj[0][1];
   const float b = z0 * t->adj[1][0] + z1 * t->adj[1][1];
   const float c = z0 * t->adj[2][0] + z1 * t->adj[2][1] + z[2] + bias;

   if (fabsf(a + b + c * (1.0f / PCX_PLANE_MAGIC)) + fabsf(a) + fabsf(b) >
       1.0f / PCX_PLANE_MAGIC) {
      *pa = *pb = 0.0f;
      *pc = z[2] + bias;
      stats->flat_planes++;
      return;
   }
   *pa = a;
   *pb = b;
   *pc = c;
}

/*
 * The depth plane of a polygon from its positions only: the largest fan
 * triangle in submission order, z before the layer offset; false for the
 * painter's depth or a degenerate polygon
 */
static bool
poly_zplane(const struct pcx_scene *s, const struct pcx_state *st,
            const struct pcx_vert *const *v, unsigned n, float out[3])
{
   struct pcx_stats stats;
   struct pcx_setup t;
   float best = 0.0f, det, z[3];
   unsigned k, bk = 0, i;

   if (st->depth == PCX_DEPTH_PAINTER || n < 3)
      return false;
   for (k = 1; k + 1 < n; k++) {
      const float d = fabsf((v[k]->x - v[0]->x) * (v[k + 1]->y - v[0]->y) -
                            (v[k + 1]->x - v[0]->x) * (v[k]->y - v[0]->y));

      if (d > best) {
         best = d;
         bk = k;
      }
   }
   if (!bk)
      return false;
   t.v[0] = v[0];
   t.v[1] = v[bk];
   t.v[2] = v[bk + 1];
   for (i = 0; i < 3; i++) {
      t.x[i] = t.v[i]->x - 0.5f;
      t.y[i] = t.v[i]->y - 0.5f;
      z[i] = st->wscale != 0.0f ? t.v[i]->rhw * st->wscale + t.v[i]->z : t.v[i]->z;
   }
   t.adj[0][0] = t.y[1] - t.y[2];
   t.adj[0][1] = t.y[2] - t.y[0];
   t.adj[1][0] = t.x[2] - t.x[1];
   t.adj[1][1] = t.x[0] - t.x[2];
   t.adj[2][0] = t.x[1] * t.y[2] - t.x[2] * t.y[1];
   t.adj[2][1] = t.x[2] * t.y[0] - t.x[0] * t.y[2];
   det = t.adj[2][0] + t.adj[2][1] + t.x[0] * t.y[1] - t.x[1] * t.y[0];
   if (!(fabsf(det) > 1.0e-6f))
      return false;
   t.inv_det = 1.0f / det;
   memset(&stats, 0, sizeof(stats));
   depth_plane(&t, z, st->depth_bias, &out[0], &out[1], &out[2], &stats);
   return true;
}

static void
fog_factors(const struct pcx_setup *t, float k[3])
{
   unsigned i;

   for (i = 0; i < 3; i++)
      k[i] = 1.0f - (t->v[i]->spec >> 24) * (1.0f / 255.0f);
}

static uint32_t
highlight_color(const struct pcx_setup *t, float k[3])
{
   unsigned r = 0, g = 0, b = 0, m, i;

   for (i = 0; i < 3; i++) {
      const uint32_t c = t->v[i]->spec;
      const unsigned cr = (c >> 16) & 0xff, cg = (c >> 8) & 0xff, cb = c & 0xff;
      const unsigned cm = cr > cg ? (cr > cb ? cr : cb) : (cg > cb ? cg : cb);

      r += cr;
      g += cg;
      b += cb;
      k[i] = cm * (1.0f / 255.0f);
   }
   m = r > g ? (r > b ? r : b) : (g > b ? g : b);
   if (!m)
      return 0;
   return ((r * 255 / m) << 16) | ((g * 255 / m) << 8) | (b * 255 / m);
}

/*
 * The object behind a setup: planes [depth, edges.., scissor.., highlight
 * extra, fog extra], the TSP block and its extras, the bins
 */
/*
 * Edges that hold over every sample the object can reach (its box, out to
 * the tile edges where no scissor plane bounds it) need no plane; false:
 * one excludes all of them
 */
static bool
edges_needed(struct pcx_scene *s, const float (**edges)[3], unsigned *nedges,
             const struct pcx_box *b, uint8_t sc_mask)
{
   const float x0 = (sc_mask & 1) ? b->x0 : b->x0 & ~(PCX_TILE - 1);
   const float x1 = (sc_mask & 2) ? b->x1 : b->x1 | (PCX_TILE - 1);
   const float y0 = (sc_mask & 4) ? b->y0 : b->y0 & ~(PCX_TILE - 1);
   const float y1 = (sc_mask & 8) ? b->y1 : b->y1 | (PCX_TILE - 1);
   const float (*e)[3] = *edges;
   unsigned i, n = 0;

   /* every edge passes through a vertex inside an unclipped box */
   if (!b->clipped)
      return true;
   for (i = 0; i < *nedges; i++) {
      const float a = e[i][0], bb = e[i][1], c = e[i][2];
      const float lo = c + a * (a > 0.0f ? x0 : x1) + bb * (bb > 0.0f ? y0 : y1);
      const float hi = c + a * (a > 0.0f ? x1 : x0) + bb * (bb > 0.0f ? y1 : y0);
      /* 1/32 pixel off the edge: the hardware's plane precision decides nothing */
      const float m = (fabsf(a) + fabsf(bb)) * (1.0f / 32.0f);

      if (hi < -m)
         return false;
      if (lo < m)
         n++;
   }
   if (n == *nedges)
      return true;
   if (!grow((void **) &s->kedges, &s->kedges_cap, n, sizeof(*s->kedges)))
      return true;
   for (i = 0, n = 0; i < *nedges; i++) {
      const float a = e[i][0], bb = e[i][1], c = e[i][2];
      const float lo = c + a * (a > 0.0f ? x0 : x1) + bb * (bb > 0.0f ? y0 : y1);

      if (lo < (fabsf(a) + fabsf(bb)) * (1.0f / 32.0f))
         memcpy(s->kedges[n++], e[i], sizeof(e[i]));
   }
   *edges = (const float (*)[3]) s->kedges;
   *nedges = n;
   return true;
}

static bool
emit_object_planes(struct pcx_scene *s, const struct pcx_state *st,
                   const struct pcx_setup *t, const float z[3],
                   const float (*edges)[3], unsigned nedges, const struct pcx_box *b,
                   unsigned nsc, uint8_t sc_mask)
{
   const unsigned wpp = s->caps->words_per_plane;
   const bool clip = s->layer_clip && st->depth == PCX_DEPTH_TEST;
   const unsigned base = 1 + nedges + clip + nsc;
   /* the highlight pass only where one flat highlight word cannot serve */
   const bool hl = st->hl_pass && !(st->highlight && pcx_spec_const(t)), fg = st->fog_pass;
   const unsigned planes = base + hl + fg;
   const unsigned tdw = (pcx_tsp_dwords(st) + 1) & ~1u;
   const uint32_t isp_save = s->isp_pos, tsp_save = s->tsp_pos;
   const uint32_t nbins_save = s->nbins, est_save = s->region_est;
   struct pcx_edges ed = { nedges, edges };
   uint32_t pos, tpos, tag, word, hl_word = 0, fog_word = 0, tobj = 0, p;
   float a, bb, c;
   unsigned i;

   if (!budget(s, b, planes + 8))
      return false;
   pos = isp_alloc(s, planes);
   if (pos == ~0u)
      return false;
   tpos = tsp_alloc(s, tdw + (hl ? 8 : 0) + (fg ? 8 : 0));
   if (tpos == ~0u) {
      s->isp_pos = isp_save;
      return false;
   }
   tag = tag_of(s, tpos);

   if (s->zp_valid) {
      a = s->zp_a;
      bb = s->zp_b;
      c = s->zp_c + s->layer_off;
   } else {
      depth_plane(t, z, st->depth_bias, &a, &bb, &c, &s->stats);
      if (st->depth != PCX_DEPTH_PAINTER)
         c += s->layer_off;
   }
   wplane(s, isp_at(s, pos), a, bb, c, PCX_ISP_FORW_VISIB_FP, tag);
   p = pos + wpp;
   for (i = 0; i < nedges; i++, p += wpp)
      wplane(s, isp_at(s, p), edges[i][0], edges[i][1], edges[i][2],
             PCX_ISP_FORW_PERP, 0);
   if (clip) {
      /*
       * nearer than the layer's cleared depth: D - (off + dc) >= 0 scaled to
       * pixel units (small perpendicular plane values are lost in the model)
       */
      const float c1 = c - (s->layer_off + s->layer_dc);
      const float k = fabsf(a) + fabsf(bb) > 0.0f ? 1.0f / (fabsf(a) + fabsf(bb)) :
                      1.0f / pcx_maxf(fabsf(c1), 1e-30f);

      wplane(s, isp_at(s, p), a * k, bb * k, c1 * k, PCX_ISP_FORW_PERP, 0);
      p += wpp;
   }
   p = scissor_planes(s, st, p, sc_mask);

   pcx_tsp_pack(st, t, s->buf.tsp + tpos);
   tpos += tdw;
   if (hl) {
      float k[3];
      const uint32_t rgb = highlight_color(t, k);

      pcx_tsp_pack_extra(st, t, s->tex.ramp, rgb, k, s->buf.tsp + tpos);
      wplane(s, isp_at(s, p), a, bb, c, PCX_ISP_FORW_VISIB, tag_of(s, tpos));
      p += wpp;
      tpos += 8;
      hl_word = ((uint32_t) (base + 1) << PCX_OBJ_PCOUNT_SHIFT) | pos;
   }
   if (fg) {
      float k[3];

      fog_factors(t, k);
      pcx_tsp_pack_extra(st, t, s->tex.ramp, st->fog_color, k, s->buf.tsp + tpos);
      wplane(s, isp_at(s, p), a, bb, c, PCX_ISP_FORW_VISIB, tag_of(s, tpos));
      fog_word = ((uint32_t) (planes) << PCX_OBJ_PCOUNT_SHIFT) | pos;
   }
   word = ((uint32_t) base << PCX_OBJ_PCOUNT_SHIFT) | pos;

   if (st->pass == PCX_PASS_TRANS) {
      struct pcx_tobj *o;

      if (!grow((void **) &s->tobjs, &s->tobjs_cap, s->ntobjs + 1,
                sizeof(*s->tobjs)) ||
          !grow((void **) &s->tedges, &s->tedges_cap, s->ntedges + nedges,
                sizeof(*s->tedges)))
         goto fail;
      tobj = s->ntobjs++;
      o = &s->tobjs[tobj];
      o->edge0 = s->ntedges;
      o->nedge = nedges;
      memcpy(s->tedges + s->ntedges, edges, nedges * sizeof(*edges));
      s->ntedges += nedges;
      o->x0 = b->x0;
      o->y0 = b->y0;
      o->x1 = b->x1;
      o->y1 = b->y1;
      o->key = (z[0] + z[1] + z[2]) * (1.0f / 3.0f);
      o->hl_word = hl_word;
      o->fog_word = fog_word;
      o->vset = st->vset;
      o->sortable = st->sortable;
      o->anchored = s->next_anchored;
   }
   if (!bin_object(s, st, b, &ed, word, planes, hl_word, fog_word, tobj))
      goto fail;
   track_depth(s, b, a, bb, c);
   return true;

fail:
   s->isp_pos = isp_save;
   s->tsp_pos = tsp_save;
   s->nbins = nbins_save;
   s->region_est = est_save;
   return false;
}

static bool
emit_object(struct pcx_scene *s, const struct pcx_state *st,
            const struct pcx_setup *t, const float z[3],
            const float (*edges)[3], unsigned nedges, const struct pcx_box *b,
            unsigned nsc, uint8_t sc_mask)
{
   if (!edges_needed(s, &edges, &nedges, b, sc_mask)) {
      s->stats.culled++;
      return true;
   }
   return emit_object_planes(s, st, t, z, edges, nedges, b, nsc, sc_mask);
}

/* Scene positions an object restores when it does not fit */
struct pcx_mark {
   uint32_t isp_pos, tsp_pos, nbins, ntobjs, ntedges, region_est;
   bool has_geometry;
};

static inline void
mark(const struct pcx_scene *s, struct pcx_mark *m)
{
   m->isp_pos = s->isp_pos;
   m->tsp_pos = s->tsp_pos;
   m->nbins = s->nbins;
   m->ntobjs = s->ntobjs;
   m->ntedges = s->ntedges;
   m->region_est = s->region_est;
   m->has_geometry = s->has_geometry;
}

static inline void
restore(struct pcx_scene *s, const struct pcx_mark *m)
{
   s->isp_pos = m->isp_pos;
   s->tsp_pos = m->tsp_pos;
   s->nbins = m->nbins;
   s->ntobjs = m->ntobjs;
   s->ntedges = m->ntedges;
   s->region_est = m->region_est;
   s->has_geometry = m->has_geometry;
}

/* Smallest triangle (2 x area in pixels) worth splitting for its hues */
#define PCX_SPLIT_MIN_DET	64.0f
#define PCX_SPLIT_DEPTH		2

/* The depth plane tri_core() gives this triangle (same setup arithmetic) */
static bool
tri_plane(const struct pcx_state *st, const struct pcx_vert *v0,
          const struct pcx_vert *v1, const struct pcx_vert *v2, float *out,
          struct pcx_stats *stats)
{
   struct pcx_setup t;
   float x0 = v0->x - 0.5f, y0 = v0->y - 0.5f;
   float x1 = v1->x - 0.5f, y1 = v1->y - 0.5f;
   float x2 = v2->x - 0.5f, y2 = v2->y - 0.5f;
   float a20 = x1 * y2 - x2 * y1, a21 = x2 * y0 - x0 * y2, a22 = x0 * y1 - x1 * y0;
   float det = a20 + a21 + a22, z[3];

   if (fabsf(det) < 0.0625f || !(det == det))
      return false;
   if (det < 0.0f) {
      const struct pcx_vert *v = v0;
      float f;

      v0 = v2;
      v2 = v;
      f = x0; x0 = x2; x2 = f;
      f = y0; y0 = y2; y2 = f;
      a20 = x1 * y2 - x2 * y1;
      a21 = x2 * y0 - x0 * y2;
      a22 = x0 * y1 - x1 * y0;
      det = a20 + a21 + a22;
   }
   t.adj[0][0] = y1 - y2;
   t.adj[0][1] = y2 - y0;
   t.adj[1][0] = x2 - x1;
   t.adj[1][1] = x0 - x2;
   t.adj[2][0] = a20;
   t.adj[2][1] = a21;
   t.inv_det = 1.0f / det;
   z[0] = st->wscale != 0.0f ? v0->rhw * st->wscale + v0->z : v0->z;
   z[1] = st->wscale != 0.0f ? v1->rhw * st->wscale + v1->z : v1->z;
   z[2] = st->wscale != 0.0f ? v2->rhw * st->wscale + v2->z : v2->z;
   depth_plane(&t, z, st->depth_bias, &out[0], &out[1], &out[2], stats);
   return true;
}

static bool
tri_core(struct pcx_scene *s, const struct pcx_state *st,
         const struct pcx_vert *v0, const struct pcx_vert *v1,
         const struct pcx_vert *v2, const struct pcx_vert *pv)
{
   struct pcx_setup t;
   float x0 = v0->x - 0.5f, y0 = v0->y - 0.5f;
   float x1 = v1->x - 0.5f, y1 = v1->y - 0.5f;
   float x2 = v2->x - 0.5f, y2 = v2->y - 0.5f;
   float a20 = x1 * y2 - x2 * y1, a21 = x2 * y0 - x0 * y2, a22 = x0 * y1 - x1 * y0;
   float det = a20 + a21 + a22, e[3][3], z[3], pz;
   struct pcx_box b;
   unsigned nsc;
   uint8_t sc;

   if ((det > 0.0f ? st->cull & PCX_CULL_POS : st->cull & PCX_CULL_NEG) ||
       fabsf(det) < 0.0625f || !(det == det)) {
      s->stats.culled++;
      return true;
   }
   if (det < 0.0f) {
      const struct pcx_vert *v = v0;
      float f;

      v0 = v2;
      v2 = v;
      f = x0; x0 = x2; x2 = f;
      f = y0; y0 = y2; y2 = f;
      a20 = x1 * y2 - x2 * y1;
      a21 = x2 * y0 - x0 * y2;
      a22 = x0 * y1 - x1 * y0;
      det = a20 + a21 + a22;
   }

   if (!clip_box(s, st, pcx_minf(x0, pcx_minf(x1, x2)), pcx_minf(y0, pcx_minf(y1, y2)),
                 pcx_maxf(x0, pcx_maxf(x1, x2)), pcx_maxf(y0, pcx_maxf(y1, y2)), &b, &nsc, &sc)) {
      s->stats.culled++;
      return true;
   }

   t.v[0] = v0;
   t.v[1] = v1;
   t.v[2] = v2;
   t.x[0] = x0; t.x[1] = x1; t.x[2] = x2;
   t.y[0] = y0; t.y[1] = y1; t.y[2] = y2;
   t.adj[0][0] = y1 - y2;
   t.adj[0][1] = y2 - y0;
   t.adj[0][2] = y0 - y1;
   t.adj[1][0] = x2 - x1;
   t.adj[1][1] = x0 - x2;
   t.adj[1][2] = x1 - x0;
   t.adj[2][0] = a20;
   t.adj[2][1] = a21;
   t.adj[2][2] = a22;
   t.inv_det = 1.0f / det;
   t.color = pv->color;
   t.spec = pv->spec;

   /* edge planes in the order of PackISPCore: columns 2, 0, 1 */
   e[0][0] = t.adj[0][2]; e[0][1] = t.adj[1][2]; e[0][2] = t.adj[2][2];
   e[1][0] = t.adj[0][0]; e[1][1] = t.adj[1][0]; e[1][2] = t.adj[2][0];
   e[2][0] = t.adj[0][1]; e[2][1] = t.adj[1][1]; e[2][2] = t.adj[2][1];
   pz = st->depth == PCX_DEPTH_PAINTER ? painter_depth(s, &b) : 0.0f;
   z[0] = depth_of(s, st, v0, pz);
   z[1] = depth_of(s, st, v1, pz);
   z[2] = depth_of(s, st, v2, pz);

   s->stats.tris++;
   return emit_object(s, st, &t, z, (const float (*)[3]) e, 3, &b, nsc, sc);
}

static inline uint32_t
avg_color(uint32_t a, uint32_t b)
{
   return ((a >> 1) & 0x7f7f7f7fu) + ((b >> 1) & 0x7f7f7f7fu) + (a & b & 0x01010101u);
}

/* Screen space midpoint, texture coordinates perspective correct */
static void
midpoint(struct pcx_vert *m, const struct pcx_vert *a, const struct pcx_vert *b)
{
   const float wa = a->rhw, wb = b->rhw, iw = 1.0f / (wa + wb);

   m->x = 0.5f * (a->x + b->x);
   m->y = 0.5f * (a->y + b->y);
   m->z = 0.5f * (a->z + b->z);
   m->rhw = 0.5f * (wa + wb);
   m->color = avg_color(a->color, b->color);
   m->spec = avg_color(a->spec, b->spec);
   m->s = (a->s * wa + b->s * wb) * iw;
   m->t = (a->t * wa + b->t * wb) * iw;
   m->q = (a->q * wa + b->q * wb) * iw;
}

static bool
tri_split(struct pcx_scene *s, const struct pcx_state *st,
          const struct pcx_vert *v0, const struct pcx_vert *v1,
          const struct pcx_vert *v2, unsigned level)
{
   const float det = (v1->x - v0->x) * (v2->y - v0->y) -
                     (v2->x - v0->x) * (v1->y - v0->y);
   struct pcx_vert m[3];

   if (!level || fabsf(det) < PCX_SPLIT_MIN_DET ||
       !pcx_hue_differs(v0->color, v1->color, v2->color))
      return tri_core(s, st, v0, v1, v2, v2);

   s->stats.splits++;
   midpoint(&m[0], v0, v1);
   midpoint(&m[1], v1, v2);
   midpoint(&m[2], v2, v0);
   return tri_split(s, st, v0, &m[0], &m[2], level - 1) &&
          tri_split(s, st, &m[0], v1, &m[1], level - 1) &&
          tri_split(s, st, &m[2], &m[1], v2, level - 1) &&
          tri_split(s, st, &m[0], &m[1], &m[2], level - 1);
}

static bool
tri_emit(struct pcx_scene *s, const struct pcx_state *st,
        const struct pcx_vert *v0, const struct pcx_vert *v1,
        const struct pcx_vert *v2)
{
   struct pcx_mark m;

   if (st->smooth != PCX_SMOOTH_SPLIT ||
       (st->kind != PCX_K_SMOOTH && st->kind != PCX_K_TEX_SMOOTH))
      return tri_core(s, st, v0, v1, v2, v2);

   {
      /* the sub-triangles on the plane tri_core gives the whole triangle */
      float p[3];
      const bool own = !s->zp_valid && st->depth != PCX_DEPTH_PAINTER &&
                       tri_plane(st, v0, v1, v2, p, &s->stats);
      bool ok;

      if (own) {
         s->zp_a = p[0];
         s->zp_b = p[1];
         s->zp_c = p[2];
         s->zp_valid = true;
      }
      mark(s, &m);
      ok = tri_split(s, st, v0, v1, v2, PCX_SPLIT_DEPTH);
      if (!ok)
         restore(s, &m);
      if (own)
         s->zp_valid = false;
      return ok;
   }
}

/*
 * Convex polygon as one object (PackISPPolygon): a depth plane and TSP
 * block from its largest fan triangle, one edge plane per edge
 */
static bool
poly_emit(struct pcx_scene *s, const struct pcx_state *st,
         const struct pcx_vert **v, unsigned n, const struct pcx_vert *pv)
{
   float area = 0.0f, best = 0.0f, minx, miny, maxx, maxy, z[3];
   unsigned i, k, ne = 0, bk = 1;
   struct pcx_setup t;
   struct pcx_box b;
   bool rev;
   unsigned nsc;
   uint8_t sc;

   if (n < 3)
      return true;
   if (n == 3)
      return st->kind == PCX_K_SMOOTH || st->kind == PCX_K_TEX_SMOOTH ?
             tri_emit(s, st, v[0], v[1], v[2]) : tri_core(s, st, v[0], v[1], v[2], pv);
   if (st->smooth == PCX_SMOOTH_SPLIT &&
       (st->kind == PCX_K_SMOOTH || st->kind == PCX_K_TEX_SMOOTH)) {
      struct pcx_mark m;

      for (i = 2; i < n; i++)
         if (pcx_hue_differs(v[0]->color, v[i - 1]->color, v[i]->color))
            break;
      if (i < n) {
         mark(s, &m);
         for (i = 2; i < n; i++)
            if (!tri_emit(s, st, v[i - 1], v[i], v[0])) {
               restore(s, &m);
               return false;
            }
         return true;
      }
   }
   if (n > PCX_OBJ_PCOUNT_MAX - 8)
      return false;

   for (i = 0; i < n; i++) {
      const struct pcx_vert *p = v[i], *q = v[i + 1 < n ? i + 1 : 0];

      area += p->x * q->y - q->x * p->y;
   }
   if ((area > 0.0f ? st->cull & PCX_CULL_POS : st->cull & PCX_CULL_NEG) ||
       fabsf(area) < 0.0625f || !(area == area)) {
      s->stats.culled++;
      return true;
   }
   rev = area < 0.0f;
   if (!grow((void **) &s->edges, &s->edges_cap, n, sizeof(*s->edges)))
      return false;

   minx = miny = HUGE_VALF;
   maxx = maxy = -HUGE_VALF;
   for (i = 0; i < n; i++) {
      const struct pcx_vert *p = v[rev ? n - 1 - i : i];
      const struct pcx_vert *q = v[rev ? (i + 1 < n ? n - 2 - i : n - 1) : (i + 1 < n ? i + 1 : 0)];
      const float px = p->x - 0.5f, py = p->y - 0.5f;
      const float qx = q->x - 0.5f, qy = q->y - 0.5f;
      const float ea = py - qy, eb = qx - px;

      minx = pcx_minf(minx, px);
      miny = pcx_minf(miny, py);
      maxx = pcx_maxf(maxx, px);
      maxy = pcx_maxf(maxy, py);
      if (fabsf(ea) + fabsf(eb) < 1.0e-6f)
         continue;
      s->edges[ne][0] = ea;
      s->edges[ne][1] = eb;
      s->edges[ne][2] = px * qy - qx * py;
      ne++;
   }
   if (ne < 3 || !clip_box(s, st, minx, miny, maxx, maxy, &b, &nsc, &sc)) {
      s->stats.culled++;
      return true;
   }

   /* largest fan triangle 0, k, k + 1 for the depth plane and the TSP forms */
   for (k = 1; k + 1 < n; k++) {
      const struct pcx_vert *a = v[0], *p = v[k], *q = v[k + 1];
      const float d = fabsf((p->x - a->x) * (q->y - a->y) -
                            (q->x - a->x) * (p->y - a->y));

      if (d > best) {
         best = d;
         bk = k;
      }
   }
   {
      const struct pcx_vert *v0 = v[0], *v1 = v[bk], *v2 = v[bk + 1];
      float x0, y0, x1, y1, x2, y2;

      if (rev) {
         const struct pcx_vert *tv = v0;

         v0 = v2;
         v2 = tv;
      }
      x0 = v0->x - 0.5f; y0 = v0->y - 0.5f;
      x1 = v1->x - 0.5f; y1 = v1->y - 0.5f;
      x2 = v2->x - 0.5f; y2 = v2->y - 0.5f;
      t.v[0] = v0;
      t.v[1] = v1;
      t.v[2] = v2;
      t.x[0] = x0; t.x[1] = x1; t.x[2] = x2;
      t.y[0] = y0; t.y[1] = y1; t.y[2] = y2;
      t.adj[0][0] = y1 - y2;
      t.adj[0][1] = y2 - y0;
      t.adj[0][2] = y0 - y1;
      t.adj[1][0] = x2 - x1;
      t.adj[1][1] = x0 - x2;
      t.adj[1][2] = x1 - x0;
      t.adj[2][0] = x1 * y2 - x2 * y1;
      t.adj[2][1] = x2 * y0 - x0 * y2;
      t.adj[2][2] = x0 * y1 - x1 * y0;
      t.inv_det = t.adj[2][0] + t.adj[2][1] + t.adj[2][2];
      if (!(t.inv_det > 1.0e-6f)) {
         s->stats.culled++;
         return true;
      }
      t.inv_det = 1.0f / t.inv_det;
      t.color = pv->color;
      t.spec = pv->spec;
      const float pz = st->depth == PCX_DEPTH_PAINTER ? painter_depth(s, &b) : 0.0f;

      z[0] = depth_of(s, st, v0, pz);
      z[1] = depth_of(s, st, v1, pz);
      z[2] = depth_of(s, st, v2, pz);
   }

   s->stats.polys++;
   return emit_object(s, st, &t, z, (const float (*)[3]) s->edges, ne, &b, nsc, sc);
}

static bool
rect_emit(struct pcx_scene *s, int x0, int y0, int x1, int y1, float z,
         uint32_t rgb)
{
   const unsigned wpp = s->caps->words_per_plane;
   struct pcx_state st;
   struct pcx_box b;
   uint32_t pos, tpos, tag;

   x0 = x0 < 0 ? 0 : x0;
   y0 = MAXI(y0, (int) (s->band_ty0 << PCX_TILE_SHIFT));
   x1 = x1 > (int) s->width ? (int) s->width : x1;
   y1 = MINI(y1, MINI((int) s->height, (int) (s->band_ty1 << PCX_TILE_SHIFT)));
   if (x0 >= x1 || y0 >= y1)
      return true;
   b.x0 = x0;
   b.y0 = y0;
   b.x1 = x1 - 1;
   b.y1 = y1 - 1;
   memset(&st, 0, sizeof(st));
   st.vset = 0;
   st.kind = PCX_K_FLAT;
   st.pass = PCX_PASS_OPAQUE;
   st.depth = PCX_DEPTH_TEST;
   st.sx0 = x0;
   st.sy0 = y0;
   st.sx1 = x1;
   st.sy1 = y1;

   if (!budget(s, &b, 5 + 8))
      return false;
   pos = isp_alloc(s, 5);
   if (pos == ~0u)
      return false;
   tpos = tsp_alloc(s, 2);
   if (tpos == ~0u) {
      s->isp_pos = pos;
      return false;
   }
   tag = tag_of(s, tpos);
   tsp_flat(s, tpos, PCX_TSP_DISABLE_FOG, rgb);
   wflat(s, pos, z + s->layer_off, PCX_ISP_FORW_VISIB_FP, tag);
   scissor_planes(s, &st, pos + wpp, 0xf);
   return bin_object(s, &st, &b, NULL,
                     (5u << PCX_OBJ_PCOUNT_SHIFT) | pos, 5, 0, 0, 0);
}

static uint16_t
vset_new(struct pcx_scene *s, bool light)
{
   if (s->nvsets + 1 >= 0xffff ||
       !grow((void **) &s->vset_light, &s->vsets_cap, s->nvsets + 2, 1))
      return 0;
   s->nvsets++;
   s->vset_light[s->nvsets] = light;
   return s->nvsets;
}

/*
 * PackLightShadVolParams (Source/pkisp.c): forward planes (first _fp, the
 * last the shadow test when there are no perpendiculars), perpendicular
 * planes (the last the test), reverse planes (the last test_shadow_rev /
 * test_light_rev); a dummy forward plane at the near end and a dummy
 * reverse plane at the far end where a side has none
 */
static bool
volume_emit(struct pcx_scene *s, const struct pcx_vface *f, unsigned n,
           int x0, int y0, int x1, int y1, uint16_t set)
{
   const unsigned wpp = s->caps->words_per_plane;
   const bool light = set && s->vset_light[set];
   unsigned nf = 0, np = 0, nr = 0, i, k, planes;
   struct pcx_box b;
   struct pcx_state st;
   uint32_t pos, p;

   for (i = 0; i < n; i++) {
      nf += f[i].kind == PCX_VF_FWD;
      np += f[i].kind == PCX_VF_PERP;
      nr += f[i].kind == PCX_VF_REV;
   }
   planes = (nf ? nf : 1) + np + (nr ? nr : 1);
   if (planes > PCX_OBJ_PCOUNT_MAX)
      return true;
   b.x0 = x0 > 0 ? x0 : 0;
   b.y0 = MAXI(y0, (int) (s->band_ty0 << PCX_TILE_SHIFT));
   b.x1 = x1 < (int) s->width - 1 ? x1 : (int) s->width - 1;
   b.y1 = MINI(y1, MINI((int) s->height, (int) (s->band_ty1 << PCX_TILE_SHIFT)) - 1);
   if (b.x0 > b.x1 || b.y0 > b.y1)
      return true;
   /* counted twice: the opaque pass and a translucent pass */
   if (!budget(s, &b, 2 * planes + 8))
      return false;
   pos = isp_alloc(s, planes);
   if (pos == ~0u)
      return false;

   p = pos;
   if (!nf) {
      wflat(s, p, PCX_DEPTH_NEAR, np ? PCX_ISP_FORW_VISIB_FP : PCX_ISP_TEST_SHAD_FORW_FP, 0);
      p += wpp;
   }
   for (i = 0, k = 0; i < n; i++) {
      uint32_t op;

      if (f[i].kind != PCX_VF_FWD)
         continue;
      k++;
      if (k == 1)
         op = nf == 1 && !np ? PCX_ISP_TEST_SHAD_FORW_FP : PCX_ISP_FORW_VISIB_FP;
      else
         op = k == nf && !np ? PCX_ISP_TEST_SHAD_FORW : PCX_ISP_FORW_VISIB;
      wplane(s, isp_at(s, p), f[i].a, f[i].b, f[i].c + s->layer_off, op, 0);
      p += wpp;
   }
   for (i = 0, k = 0; i < n; i++) {
      if (f[i].kind != PCX_VF_PERP)
         continue;
      k++;
      wplane(s, isp_at(s, p), f[i].a, f[i].b, f[i].c,
             k == np ? PCX_ISP_TEST_SHAD_PERP : PCX_ISP_FORW_PERP, 0);
      p += wpp;
   }
   if (!nr) {
      wflat(s, p, 0.0f, light ? PCX_ISP_TEST_LIGHT_REV : PCX_ISP_TEST_SHADOW_REV, 0);
      p += wpp;
   }
   for (i = 0, k = 0; i < n; i++) {
      if (f[i].kind != PCX_VF_REV)
         continue;
      k++;
      wplane(s, isp_at(s, p), f[i].a, f[i].b, f[i].c + s->layer_off,
             k < nr ? PCX_ISP_REV_VISIB :
             light ? PCX_ISP_TEST_LIGHT_REV : PCX_ISP_TEST_SHADOW_REV, 0);
      p += wpp;
   }

   memset(&st, 0, sizeof(st));
   s->bin_tie = 0;
   s->bin_vset = 0;
   {
      const int tx0 = b.x0 >> PCX_TILE_SHIFT, tx1 = b.x1 >> PCX_TILE_SHIFT;
      const int ty0 = b.y0 >> PCX_TILE_SHIFT, ty1 = b.y1 >> PCX_TILE_SHIFT;
      int tx, ty;

      for (ty = ty0; ty <= ty1; ty++)
         for (tx = tx0; tx <= tx1; tx++) {
            const unsigned tile = ty * s->xtiles + tx;

            if (!add_bin(s, tile, PCX_LIST_VOLUME,
                         ((uint32_t) planes << PCX_OBJ_PCOUNT_SHIFT) | pos, set))
               return false;
            s->tile_planes[tile] += 2 * planes;
            s->region_est += 2;
         }
   }
   s->has_geometry = true;
   return true;
}

/* Region stream writer with a bound */
struct pcx_rs {
   uint32_t *p;
   uint32_t n, cap;
   uint32_t planes;
   unsigned passes;		/* translucent passes of the tile */
   bool overflow;
};

static inline void
rs_put(struct pcx_rs *r, uint32_t w)
{
   if (r->n >= r->cap) {
      r->overflow = true;
      return;
   }
   r->p[r->n++] = w;
}

static inline unsigned
pcount(uint32_t w)
{
   return (w >> PCX_OBJ_PCOUNT_SHIFT) & PCX_OBJ_PCOUNT_MAX;
}

static inline void
rs_obj(struct pcx_rs *r, uint32_t w)
{
   rs_put(r, w);
   r->planes += pcount(w);
}

/* OutputFlushingPlanes: a flush at 512 / 513 planes is lost, flush thrice */
static void
rs_flush(struct pcx_rs *r, uint32_t w)
{
   rs_obj(r, w);
   if (r->planes == 0x200 || r->planes == 0x201) {
      rs_obj(r, w);
      rs_obj(r, w);
   }
}

static inline bool
key_less(const struct pcx_scene *s, uint32_t a, uint32_t b)
{
   return s->tobjs[s->sorted[a].tobj].key < s->tobjs[s->sorted[b].tobj].key;
}

/* Stable sort of n bin indices by depth key, farthest first */
static void
sort_run(struct pcx_scene *s, uint32_t *o, unsigned n)
{
   uint32_t *src = o, *dst;
   unsigned i, j, w;

   if (n < 2)
      return;
   if (n <= 16) {
      for (i = 1; i < n; i++) {
         const uint32_t x = o[i];

         for (j = i; j > 0 && key_less(s, x, o[j - 1]); j--)
            o[j] = o[j - 1];
         o[j] = x;
      }
      return;
   }
   if (!grow((void **) &s->order_tmp, &s->order_tmp_cap, n, sizeof(*o)))
      return;
   dst = s->order_tmp;
   for (w = 1; w < n; w *= 2) {
      for (i = 0; i < n; i += 2 * w) {
         unsigned a = i, am = i + w < n ? i + w : n, b = am;
         const unsigned bm = i + 2 * w < n ? i + 2 * w : n;
         unsigned k = i;

         while (a < am && b < bm)
            dst[k++] = key_less(s, src[b], src[a]) ? src[b++] : src[a++];
         while (a < am)
            dst[k++] = src[a++];
         while (b < bm)
            dst[k++] = src[b++];
      }
      uint32_t *t = src;
      src = dst;
      dst = t;
   }
   if (src != o)
      memcpy(o, src, n * sizeof(*o));
}

static inline bool
box_overlap(const int16_t *a, const int16_t *b)
{
   return a[0] <= b[2] && b[0] <= a[2] && a[1] <= b[3] && b[1] <= a[3];
}

/*
 * Pixels of a translucent object in its tile box bx (rows by - bx[1]):
 * centres inside every edge plane, edges widened by 1/64 pixel so pixels
 * on a shared edge count for both objects
 */
static void
obj_mask(const struct pcx_scene *s, const struct pcx_tobj *o, const int16_t *bx,
         int tx0, int ty0, uint32_t m[32])
{
   const float (*e)[3] = (const float (*)[3]) s->tedges + o->edge0;
   int64_t x[PCX_OBJ_PCOUNT_MAX], dx[PCX_OBJ_PCOUNT_MAX];
   uint16_t zi[PCX_OBJ_PCOUNT_MAX];
   uint8_t left[PCX_OBJ_PCOUNT_MAX];
   const int64_t lo = (int64_t) bx[0] << 16, hi = (int64_t) bx[2] << 16;
   unsigned i, n = 0, nz = 0;
   int y;

   memset(m, 0, 32 * sizeof(*m));
   /*
    * x crossing of each edge per row in 16.16 fixed point, stepped by an
    * add per row (no float compare, division or rounding per row); edges
    * with a == 0 test rows
    */
   for (i = 0; i < o->nedge; i++) {
      const float a = e[i][0], b = e[i][1];
      const float c = e[i][2] + (1.0f / 64.0f) * (fabsf(a) + fabsf(b));

      if (a == 0.0f) {
         zi[nz++] = i;
         continue;
      }
      /* x = -(b y + c) / a, outward rounded at the first row */
      {
         const double x0 = -((double) b * bx[1] + c) / a, d = -(double) b / a;

         left[n] = a > 0.0f;
         x[n] = left[n] ? pcx_floorll(x0 * 65536.0) : pcx_ceilll(x0 * 65536.0);
         dx[n] = pcx_truncll(d * 65536.0);
         n++;
      }
   }
   for (y = bx[1]; y <= bx[3]; y++) {
      int64_t xl = lo, xr = hi;
      unsigned k;
      bool in = true;

      for (k = 0; k < nz && in; k++)
         in = e[zi[k]][1] * y + e[zi[k]][2] +
              (1.0f / 64.0f) * fabsf(e[zi[k]][1]) >= 0.0f;
      for (k = 0; k < n; k++) {
         if (left[k])
            xl = x[k] > xl ? x[k] : xl;
         else
            xr = x[k] < xr ? x[k] : xr;
         x[k] += dx[k];
      }
      if (in && xl <= xr) {
         /* the pixel centres in [xl, xr] */
         int l = (int) ((xl + 0xffff) >> 16), r = (int) (xr >> 16);

         if (l <= r) {
            l -= tx0;
            r -= tx0;
            m[y - ty0] = (r >= 31 ? ~0u : (1u << (r + 1)) - 1) & ~((1u << l) - 1);
         }
      }
   }
}

#define PASS_ANCHORED	0x1	/* every member anchored */
#define PASS_MASK_OK	0x2	/* pass_mask built */

static inline void
obj_box(const struct pcx_tobj *o, int tx0, int ty0, int16_t *bx)
{
   bx[0] = o->x0 > tx0 ? o->x0 : tx0;
   bx[1] = o->y0 > ty0 ? o->y0 : ty0;
   bx[2] = o->x1 < tx0 + PCX_TILE - 1 ? o->x1 : tx0 + PCX_TILE - 1;
   bx[3] = o->y1 < ty0 + PCX_TILE - 1 ? o->y1 : ty0 + PCX_TILE - 1;
}

/* Pass p's mask from its members among the first n objects */
static void
pass_mask_build(struct pcx_scene *s, int p, unsigned n, int tx0, int ty0)
{
   unsigned j;
   int y;

   memset(s->pass_mask[p], 0, sizeof(s->pass_mask[p]));
   for (j = 0; j < n; j++) {
      const struct pcx_tobj *o;
      int16_t bx[4];

      if (s->pass_of[j] != (uint32_t) p)
         continue;
      o = &s->tobjs[s->sorted[s->order[j]].tobj];
      obj_box(o, tx0, ty0, bx);
      if (!s->omask_ok[j]) {
         obj_mask(s, o, bx, tx0, ty0, s->omask[j]);
         s->omask_ok[j] = 1;
      }
      for (y = bx[1] - ty0; y <= bx[3] - ty0; y++)
         s->pass_mask[p][y] |= s->omask[j][y];
   }
   s->pass_flags[p] |= PASS_MASK_OK;
}

static inline bool
mask_overlap(const uint32_t *a, const uint32_t *b, int y0, int y1)
{
   int y;

   for (y = y0; y <= y1; y++)
      if (a[y] & b[y])
         return true;
   return false;
}

/*
 * Translucent passes of one tile: objects in submission order, runs of
 * objects without depth writes back to front; each object one pass above
 * the highest pass it overlaps, so overlapping objects keep their order
 * and objects of one pass never overlap; returns the pass count
 */
static unsigned
assign_passes(struct pcx_scene *s, uint32_t first, uint32_t count,
              int tx0, int ty0, unsigned *nobj)
{
   unsigned i, j, n = 0, npass = 0;

   for (i = 0; i < count; i++)
      if (s->sorted[first + i].list == PCX_LIST_TRANS)
         n++;
   *nobj = n;
   if (!n)
      return 0;
   if (!grow((void **) &s->order, &s->order_cap, n, sizeof(*s->order)) ||
       !grow((void **) &s->pass_of, &s->pass_cap, n, sizeof(*s->pass_of)) ||
       !grow((void **) &s->pass_box, &s->pass_box_cap, n, sizeof(*s->pass_box)) ||
       !grow((void **) &s->pass_mask, &s->pass_mask_cap, n, sizeof(*s->pass_mask)) ||
       !grow((void **) &s->pass_vset, &s->pass_vset_cap, n, sizeof(*s->pass_vset)))
      return 0;
   for (i = 0, j = 0; i < count; i++)
      if (s->sorted[first + i].list == PCX_LIST_TRANS)
         s->order[j++] = first + i;

   for (i = 0; i < n;) {
      if (!s->tobjs[s->sorted[s->order[i]].tobj].sortable) {
         i++;
         continue;
      }
      for (j = i; j < n && s->tobjs[s->sorted[s->order[j]].tobj].sortable; j++)
         ;
      sort_run(s, s->order + i, j - i);
      i = j;
   }

   /*
    * Objects anchored to a coplanar opaque surface (only one of them can
    * pass the depth test per pixel) share passes regardless of overlap;
    * masks only where a test needs them, a pass's mask built from its
    * members on first use
    */
   if (!grow((void **) &s->omask, &s->omask_cap, n, sizeof(*s->omask)) ||
       !grow((void **) &s->omask_ok, &s->omask_ok_cap, n, sizeof(*s->omask_ok)) ||
       !grow((void **) &s->pass_flags, &s->pass_flags_cap, n, sizeof(*s->pass_flags)))
      return 0;
   memset(s->omask_ok, 0, n);
   for (i = 0; i < n; i++) {
      const struct pcx_tobj *o = &s->tobjs[s->sorted[s->order[i]].tobj];
      bool have = false;
      int16_t bx[4];
      int p, y;

      obj_box(o, tx0, ty0, bx);
      for (p = (int) npass - 1; p >= 0; p--) {
         if (!box_overlap(bx, s->pass_box[p]))
            continue;
         if (o->anchored && (s->pass_flags[p] & PASS_ANCHORED))
            continue;
         if (!have) {
            obj_mask(s, o, bx, tx0, ty0, s->omask[i]);
            s->omask_ok[i] = 1;
            have = true;
         }
         if (!(s->pass_flags[p] & PASS_MASK_OK))
            pass_mask_build(s, p, i, tx0, ty0);
         if (mask_overlap(s->omask[i], s->pass_mask[p], bx[1] - ty0, bx[3] - ty0))
            break;
      }
      p++;
      /* one volume set per pass */
      while (o->vset && p < (int) npass && s->pass_vset[p] && s->pass_vset[p] != o->vset)
         p++;
      if (p == (int) npass) {
         memcpy(s->pass_box[npass], bx, sizeof(bx));
         s->pass_flags[npass] = o->anchored ? PASS_ANCHORED : 0;
         s->pass_vset[npass] = o->vset;
         npass++;
      } else {
         if (o->vset)
            s->pass_vset[p] = o->vset;
         if (!o->anchored)
            s->pass_flags[p] &= ~PASS_ANCHORED;
         int16_t *u = s->pass_box[p];

         u[0] = bx[0] < u[0] ? bx[0] : u[0];
         u[1] = bx[1] < u[1] ? bx[1] : u[1];
         u[2] = bx[2] > u[2] ? bx[2] : u[2];
         u[3] = bx[3] > u[3] ? bx[3] : u[3];
      }
      s->pass_of[i] = p;
      if (s->pass_flags[p] & PASS_MASK_OK) {
         if (!have) {
            obj_mask(s, o, bx, tx0, ty0, s->omask[i]);
            s->omask_ok[i] = 1;
         }
         for (y = bx[1] - ty0; y <= bx[3] - ty0; y++)
            s->pass_mask[p][y] |= s->omask[i][y];
      }
   }
   return npass;
}

/*
 * The tile's volumes of a set after a pass's objects (GenerateOpaquePtr /
 * GenerateTransPtr: light volumes after the complete shadow), skipped where
 * they would pass the tile's plane limit; the next plane (padding, flush)
 * accumulates the last volume's test
 */
static void
rs_volumes(struct pcx_scene *s, struct pcx_rs *r, uint32_t first, uint32_t count,
           uint16_t set)
{
   const uint32_t lim = s->caps->plane_lim - PCX_TILE_RESERVE;
   unsigned i, planes = 2;

   if (!set)
      return;
   for (i = 0; i < count; i++)
      if (s->sorted[first + i].list == PCX_LIST_VOLUME && s->sorted[first + i].tobj == set)
         planes += pcount(s->sorted[first + i].word);
   if (r->planes + planes > lim)
      return;
   if (s->vset_light[set])
      rs_obj(r, s->cshadow_ptr);
   for (i = 0; i < count; i++)
      if (s->sorted[first + i].list == PCX_LIST_VOLUME && s->sorted[first + i].tobj == set)
         rs_obj(r, s->sorted[first + i].word);
}

/* One extra or opaque translucent list of a tile as a translucent pass */
static void
rs_list_pass(struct pcx_scene *s, struct pcx_rs *r, uint32_t first,
             uint32_t count, unsigned list)
{
   bool open = false;
   uint32_t i;

   for (i = 0; i < count; i++) {
      const struct pcx_bin *bn = &s->sorted[first + i];

      if (bn->list != list)
         continue;
      if (!open) {
         rs_obj(r, s->trans_ptr);
         r->passes++;
         open = true;
      }
      rs_obj(r, bn->word);
   }
   if (open)
      rs_flush(r, s->tflush_ptr);
}

static unsigned
list_planes(const struct pcx_scene *s, uint32_t first, uint32_t count,
            unsigned list)
{
   unsigned i, p = 0;

   for (i = 0; i < count; i++)
      if (s->sorted[first + i].list == list)
         p += pcount(s->sorted[first + i].word);
   return p ? p + PCX_TRANS_START_PLANES + 1 : 0;
}

/* Per tile (GenerateObjectPtrLite, Source/dregion.c) */
static void
emit_tile(struct pcx_scene *s, struct pcx_rs *r, unsigned tx, unsigned ty,
          uint32_t first, uint32_t count, struct pcx_render_info *info)
{
   const unsigned y = ty << PCX_TILE_SHIFT;
   const unsigned h = s->height - y < PCX_TILE ? s->height - y : PCX_TILE;
   unsigned i, p, nobj, npass, trans_planes = 0;

   if (!count && !s->clear)
      return;

   rs_put(r, PCX_REG_COMPULSARY | (y << PCX_REG_YPOS_SHIFT) |
             (tx << PCX_REG_XPOS_SHIFT) | ((h - 1) << PCX_REG_YSIZE_SHIFT));
   r->planes = 0;
   r->passes = 0;
   rs_obj(r, s->clear ? s->bg_clear :
             s->keep_word && s->keep_word[ty * s->xtiles + tx] ? s->keep_word[ty * s->xtiles + tx] :
             s->bg_keep);
   /* equal depths: the later object in the list wins, so GL_LESS objects go in reverse */
   for (i = count; i-- > 0;)
      if (s->sorted[first + i].list == PCX_LIST_OPAQUE && s->sorted[first + i].pad)
         rs_obj(r, s->sorted[first + i].word);
   for (i = 0; i < count; i++)
      if (s->sorted[first + i].list == PCX_LIST_OPAQUE && !s->sorted[first + i].pad)
         rs_obj(r, s->sorted[first + i].word);
   {
      uint16_t set = 0;

      for (i = 0; i < count; i++)
         if (s->sorted[first + i].list == PCX_LIST_OPAQUE && s->sorted[first + i].tobj)
            set = s->sorted[first + i].tobj;
      rs_volumes(s, r, first, count, set);
   }
   while (r->planes < s->caps->plane_min)
      rs_obj(r, s->dummy_ptr);

   npass = assign_passes(s, first, count, tx << PCX_TILE_SHIFT, y, &nobj);
   if (s->caps->vignette_fix && r->planes < PCX_PLANE_CACHE) {
      for (i = PCX_LIST_OPAQUE_HL; i <= PCX_LIST_OTRANS_FOG; i++)
         trans_planes += list_planes(s, first, count, i);
      for (i = 0; i < nobj; i++) {
         const struct pcx_bin *bn = &s->sorted[s->order[i]];
         const struct pcx_tobj *o = &s->tobjs[bn->tobj];

         trans_planes += pcount(bn->word) + (o->hl_word ? pcount(o->hl_word) : 0) +
                         (o->fog_word ? pcount(o->fog_word) : 0);
      }
      trans_planes += npass * 3 * (PCX_TRANS_START_PLANES + 1);
      /* a translucent pass crossing the plane cache boundary vignettes */
      if (r->planes + trans_planes > PCX_PLANE_CACHE)
         while (r->planes < PCX_PLANE_CACHE)
            rs_obj(r, s->dummy_large_ptr);
   }
   rs_flush(r, s->flush_ptr);

   for (i = PCX_LIST_OPAQUE_HL; i <= PCX_LIST_OTRANS_FOG; i++)
      rs_list_pass(s, r, first, count, i);

   for (p = 0; p < npass; p++) {
      bool hl = false, fog = false;

      rs_obj(r, s->trans_ptr);
      r->passes++;
      for (i = 0; i < nobj; i++) {
         if (s->pass_of[i] != p)
            continue;
         const struct pcx_bin *bn = &s->sorted[s->order[i]];
         const struct pcx_tobj *o = &s->tobjs[bn->tobj];

         rs_obj(r, bn->word);
         hl |= o->hl_word != 0;
         fog |= o->fog_word != 0;
      }
      rs_volumes(s, r, first, count, s->pass_vset[p]);
      rs_flush(r, s->tflush_ptr);
      /* the pass's highlight and fog extras right after it */
      for (unsigned e = 0; e < 2; e++) {
         if (!(e ? fog : hl))
            continue;
         rs_obj(r, s->trans_ptr);
         r->passes++;
         for (i = 0; i < nobj; i++) {
            const struct pcx_tobj *o = &s->tobjs[s->sorted[s->order[i]].tobj];
            const uint32_t w = e ? o->fog_word : o->hl_word;

            if (s->pass_of[i] == p && w)
               rs_obj(r, w);
         }
         rs_flush(r, s->tflush_ptr);
      }
   }
   info->passes += npass;
   info->tiles++;
   info->objects += count;
   if (count) {
      unsigned b = 0;

      if (r->passes)
         for (b = 1; b < PCX_PASS_HIST - 1 && (1u << (b - 1)) < r->passes; b++)
            ;
      info->pass_hist[b]++;
      if (r->passes > info->pass_max)
         info->pass_max = r->passes;
   }
}

bool
pcx_scene_finish(struct pcx_scene *s, struct pcx_render_info *info)
{
   const unsigned ntiles = s->xtiles * s->ytiles;
   struct pcx_rs r;
   uint32_t i, pos;
   unsigned tx, ty;


   memset(info, 0, sizeof(*info));
   if (!grow((void **) &s->sorted, &s->sorted_cap, s->nbins + 1, sizeof(*s->sorted)))
      return false;

   /* stable counting sort of the bins by tile */
   memset(s->tile_count, 0, ntiles * sizeof(uint32_t));
   for (i = 0; i < s->nbins; i++)
      s->tile_count[s->bins[i].tile]++;
   for (i = 0, pos = 0; i < ntiles; i++) {
      s->tile_start[i] = pos;
      pos += s->tile_count[i];
   }
   for (i = 0; i < s->nbins; i++)
      s->sorted[s->tile_start[s->bins[i].tile]++] = s->bins[i];
   for (i = 0; i < ntiles; i++)
      s->tile_start[i] -= s->tile_count[i];

   if (!grow((void **) &s->region, &s->region_cap, s->buf.region_dwords,
             sizeof(*s->region)))
      return false;
   r.p = s->region;
   r.n = 0;
   r.cap = s->buf.region_dwords;
   r.overflow = false;
   for (ty = s->band_ty0; ty < s->band_ty1; ty++)
      for (tx = 0; tx < s->xtiles; tx++) {
         const unsigned t = ty * s->xtiles + tx;

         emit_tile(s, &r, tx, ty, s->tile_start[t], s->tile_count[t], info);
      }
   if (r.overflow || !r.n)
      return false;
   r.p[r.n - 1] |= PCX_OBJ_VERY_LAST;

   info->region = s->region;
   info->region_dwords = r.n;
   info->isp_used = s->isp_pos;
   info->tsp_used = s->tsp_pos;
   info->fogamount = s->fog ? s->fogamount : 0;
   info->fogcol = s->fog ? s->fogcol : PCX_FOGCOL_BIT24;
   info->clip_x1 = s->width;
   info->camera = PCX_CAMERA_SCALE;
   info->width = s->width;
   info->height = s->height;
   s->stats.renders++;
   return true;
}

/*
 * Recording: every primitive of the frame (states deduplicated), so an
 * overflowing frame renders by tile bands with all its geometry and depth
 * stays right; a primitive that does not fit is taken back, the caller
 * renders or defers and records it again
 */
struct rec_mark {
   uint32_t ops, verts, states, faces;
};

static inline void
rec_mark(const struct pcx_scene *s, struct rec_mark *m)
{
   m->ops = s->nrec_ops;
   m->verts = s->nrec_verts;
   m->states = s->nrec_states;
   m->faces = s->nrec_faces;
}

static inline void
rec_undo(struct pcx_scene *s, const struct rec_mark *m)
{
   s->nrec_ops = m->ops;
   s->nrec_verts = m->verts;
   s->nrec_states = m->states;
   s->nrec_faces = m->faces;
}

static struct pcx_rec_op *
rec_op(struct pcx_scene *s, uint8_t type)
{
   struct pcx_rec_op *op;

   if (!grow((void **) &s->rec_ops, &s->rec_ops_cap, s->nrec_ops + 1, sizeof(*s->rec_ops)))
      return NULL;
   op = &s->rec_ops[s->nrec_ops++];
   memset(op, 0, sizeof(*op));
   op->type = type;
   return op;
}

/*
 * Depth regions: a primitive goes to each region its box reaches, in the
 * region's layer and scissored to it
 */
struct dreg_iter {
   uint32_t i;
   float off, dc;
   bool clip;
};

static inline void
dreg_begin(const struct pcx_scene *s, struct dreg_iter *it)
{
   it->i = 0;
   it->off = s->layer_off;
   it->dc = s->layer_dc;
   it->clip = s->layer_clip;
}

static inline void
dreg_end(struct pcx_scene *s, const struct dreg_iter *it)
{
   s->layer_off = it->off;
   s->layer_dc = it->dc;
   s->layer_clip = it->clip;
}

/* The next region meeting the box (and the scissor): its layer, its rectangle */
static bool
dreg_next(struct pcx_scene *s, struct dreg_iter *it, const struct pcx_state *st,
          float minx, float miny, float maxx, float maxy, int r[4])
{
   while (it->i < s->ndreg) {
      const struct pcx_dreg *d = &s->dreg[it->i++];
      int x0 = d->x0, y0 = d->y0, x1 = d->x1, y1 = d->y1;

      if (st && st->scissor) {
         x0 = MAXI(x0, st->sx0);
         y0 = MAXI(y0, st->sy0);
         x1 = MINI(x1, st->sx1);
         y1 = MINI(y1, st->sy1);
      }
      if (x0 >= x1 || y0 >= y1 || maxx < x0 || minx > x1 || maxy < y0 || miny > y1)
         continue;
      r[0] = x0;
      r[1] = y0;
      r[2] = x1;
      r[3] = y1;
      s->layer_off = d->off;
      s->layer_dc = d->dc;
      s->layer_clip = d->clip;
      return true;
   }
   dreg_end(s, it);
   return false;
}

static inline void
dreg_state(const struct pcx_scene *s, const struct pcx_state *st, const int r[4],
           struct pcx_state *rst)
{
   *rst = *st;
   rst->sx0 = r[0];
   rst->sy0 = r[1];
   rst->sx1 = r[2];
   rst->sy1 = r[3];
   rst->scissor = r[0] > 0 || r[1] > 0 || r[2] < (int) s->width || r[3] < (int) s->height;
}

static void
vert_box(const struct pcx_vert *const *v, unsigned n, float b[4])
{
   unsigned i;

   b[0] = b[2] = v[0]->x;
   b[1] = b[3] = v[0]->y;
   for (i = 1; i < n; i++) {
      b[0] = pcx_minf(b[0], v[i]->x);
      b[1] = pcx_minf(b[1], v[i]->y);
      b[2] = pcx_maxf(b[2], v[i]->x);
      b[3] = pcx_maxf(b[3], v[i]->y);
   }
}

static bool
tri_regions(struct pcx_scene *s, const struct pcx_state *st,
            const struct pcx_vert *v0, const struct pcx_vert *v1,
            const struct pcx_vert *v2)
{
   const struct pcx_vert *v[3] = { v0, v1, v2 };
   struct pcx_state rst;
   struct dreg_iter it;
   struct pcx_mark m;
   float b[4];
   int r[4];

   if (!s->ndreg)
      return tri_emit(s, st, v0, v1, v2);
   vert_box(v, 3, b);
   mark(s, &m);
   dreg_begin(s, &it);
   while (dreg_next(s, &it, st, b[0], b[1], b[2], b[3], r)) {
      dreg_state(s, st, r, &rst);
      if (!tri_emit(s, &rst, v0, v1, v2)) {
         dreg_end(s, &it);
         restore(s, &m);
         return false;
      }
   }
   return true;
}

static bool
poly_regions(struct pcx_scene *s, const struct pcx_state *st,
             const struct pcx_vert **v, unsigned n, const struct pcx_vert *pv)
{
   struct pcx_state rst;
   struct dreg_iter it;
   struct pcx_mark m;
   float b[4];
   int r[4];

   if (!s->ndreg || n < 3)
      return poly_emit(s, st, v, n, pv);
   vert_box(v, n, b);
   mark(s, &m);
   dreg_begin(s, &it);
   while (dreg_next(s, &it, st, b[0], b[1], b[2], b[3], r)) {
      dreg_state(s, st, r, &rst);
      if (!poly_emit(s, &rst, v, n, pv)) {
         dreg_end(s, &it);
         restore(s, &m);
         return false;
      }
   }
   return true;
}

/* a polygon without an enclosing depth plane: its own for all its pieces */
static bool
tri_dreg(struct pcx_scene *s, const struct pcx_state *st,
         const struct pcx_vert *v0, const struct pcx_vert *v1,
         const struct pcx_vert *v2)
{
   return tri_regions(s, st, v0, v1, v2);
}

static bool
poly_dreg(struct pcx_scene *s, const struct pcx_state *st,
          const struct pcx_vert **v, unsigned n, const struct pcx_vert *pv)
{
   float p[3];
   bool ok;

   if (s->zp_valid || !poly_zplane(s, st, v, n, p))
      return poly_regions(s, st, v, n, pv);
   s->zp_a = p[0];
   s->zp_b = p[1];
   s->zp_c = p[2];
   s->zp_valid = true;
   ok = poly_regions(s, st, v, n, pv);
   s->zp_valid = false;
   return ok;
}

static bool
rect_dreg(struct pcx_scene *s, int x0, int y0, int x1, int y1, float z, uint32_t rgb)
{
   struct dreg_iter it;
   struct pcx_mark m;
   int r[4];

   if (!s->ndreg)
      return rect_emit(s, x0, y0, x1, y1, z, rgb);
   mark(s, &m);
   dreg_begin(s, &it);
   while (dreg_next(s, &it, NULL, x0, y0, x1 - 1, y1 - 1, r)) {
      if (!rect_emit(s, MAXI(x0, r[0]), MAXI(y0, r[1]), MINI(x1, r[2]), MINI(y1, r[3]),
                     z, rgb)) {
         dreg_end(s, &it);
         restore(s, &m);
         return false;
      }
   }
   return true;
}

/* Volumes: the region's edges as further perpendicular faces */
static bool
volume_dreg(struct pcx_scene *s, const struct pcx_vface *f, unsigned n,
            int x0, int y0, int x1, int y1, uint16_t set)
{
   struct dreg_iter it;
   struct pcx_mark m;
   int r[4];

   if (!s->ndreg)
      return volume_emit(s, f, n, x0, y0, x1, y1, set);
   if (!grow((void **) &s->vf_tmp, &s->vf_tmp_cap, n + 4, sizeof(*s->vf_tmp)))
      return false;
   mark(s, &m);
   dreg_begin(s, &it);
   while (dreg_next(s, &it, NULL, x0, y0, x1, y1, r)) {
      struct pcx_vface *t = s->vf_tmp;
      unsigned k = n;

      memcpy(t, f, n * sizeof(*f));
      if (r[0] > 0 && x0 < r[0])
         t[k++] = (struct pcx_vface) { 1.0f, 0.0f, 0.5f - r[0], PCX_VF_PERP };
      if (r[2] < (int) s->width && x1 >= r[2])
         t[k++] = (struct pcx_vface) { -1.0f, 0.0f, r[2] - 0.5f, PCX_VF_PERP };
      if (r[1] > 0 && y0 < r[1])
         t[k++] = (struct pcx_vface) { 0.0f, 1.0f, 0.5f - r[1], PCX_VF_PERP };
      if (r[3] < (int) s->height && y1 >= r[3])
         t[k++] = (struct pcx_vface) { 0.0f, -1.0f, r[3] - 0.5f, PCX_VF_PERP };
      if (!volume_emit(s, t, k, MAXI(x0, r[0]), MAXI(y0, r[1]), MINI(x1, r[2] - 1),
                       MINI(y1, r[3] - 1), set)) {
         dreg_end(s, &it);
         restore(s, &m);
         return false;
      }
   }
   return true;
}

static bool
rec_prim(struct pcx_scene *s, uint8_t type, const struct pcx_state *st,
         const struct pcx_vert **v, unsigned n, const struct pcx_vert *pv)
{
   struct pcx_rec_op *op;
   unsigned i;

   if (!s->nrec_states || memcmp(&s->rec_states[s->nrec_states - 1], st, sizeof(*st))) {
      if (!grow((void **) &s->rec_states, &s->rec_states_cap, s->nrec_states + 1,
                sizeof(*s->rec_states)))
         return false;
      s->rec_states[s->nrec_states++] = *st;
   }
   if (!grow((void **) &s->rec_verts, &s->rec_verts_cap, s->nrec_verts + n,
             sizeof(*s->rec_verts)) || !(op = rec_op(s, type)))
      return false;
   op->state = s->nrec_states - 1;
   op->first = s->nrec_verts;
   op->n = n;
   op->pv = n - 1;
   for (i = 0; i < n; i++) {
      s->rec_verts[s->nrec_verts + i] = *v[i];
      if (v[i] == pv)
         op->pv = i;
   }
   s->nrec_verts += n;
   return true;
}

/* Host memory for the record ran out */
static inline bool
rec_fail(struct pcx_scene *s, const struct rec_mark *m)
{
   rec_undo(s, m);
   s->full = PCX_FULL_HOST;
   return false;
}

static inline bool
rec_end(struct pcx_scene *s, const struct rec_mark *m, bool emitted)
{
   if (!emitted)
      rec_undo(s, m);
   return emitted;
}

bool
pcx_tri(struct pcx_scene *s, const struct pcx_state *st,
        const struct pcx_vert *v0, const struct pcx_vert *v1,
        const struct pcx_vert *v2)
{
   const struct pcx_vert *v[3] = { v0, v1, v2 };
   struct rec_mark m;

   rec_mark(s, &m);
   if (s->rec && !rec_prim(s, PCX_REC_TRI, st, v, 3, v2))
      return rec_fail(s, &m);
   if (s->deferred) {
      s->has_geometry = true;
      return true;
   }
   return rec_end(s, &m, tri_dreg(s, st, v0, v1, v2));
}

bool
pcx_poly(struct pcx_scene *s, const struct pcx_state *st,
         const struct pcx_vert **v, unsigned n, const struct pcx_vert *pv)
{
   struct rec_mark m;

   rec_mark(s, &m);
   if (s->rec && !rec_prim(s, PCX_REC_POLY, st, v, n, pv))
      return rec_fail(s, &m);
   if (s->deferred) {
      s->has_geometry = true;
      return true;
   }
   return rec_end(s, &m, poly_dreg(s, st, v, n, pv));
}

bool
pcx_rect(struct pcx_scene *s, int x0, int y0, int x1, int y1, float z,
         uint32_t rgb)
{
   struct pcx_rec_op *op;
   struct rec_mark m;

   rec_mark(s, &m);
   if (s->rec) {
      if (!(op = rec_op(s, PCX_REC_RECT)))
         return rec_fail(s, &m);
      op->x0 = x0;
      op->y0 = y0;
      op->x1 = x1;
      op->y1 = y1;
      op->z = z;
      op->rgb = rgb;
   }
   if (s->deferred) {
      s->has_geometry = true;
      return true;
   }
   return rec_end(s, &m, rect_dreg(s, x0, y0, x1, y1, z, rgb));
}

uint16_t
pcx_scene_new_vset(struct pcx_scene *s, bool light)
{
   struct pcx_rec_op *op;
   uint16_t set;

   if (s->rec) {
      if (!(op = rec_op(s, PCX_REC_VSET)))
         return 0;
      op->light = light;
   }
   set = vset_new(s, light);
   if (!set && s->rec)
      s->nrec_ops--;
   return set;
}

bool
pcx_volume(struct pcx_scene *s, const struct pcx_vface *f, unsigned n,
           int x0, int y0, int x1, int y1, uint16_t set)
{
   struct pcx_rec_op *op;
   struct rec_mark m;

   rec_mark(s, &m);
   if (s->rec) {
      if (!grow((void **) &s->rec_faces, &s->rec_faces_cap, s->nrec_faces + n,
                sizeof(*s->rec_faces)) || !(op = rec_op(s, PCX_REC_VOLUME)))
         return rec_fail(s, &m);
      op->first = s->nrec_faces;
      op->n = n;
      op->set = set;
      op->x0 = x0;
      op->y0 = y0;
      op->x1 = x1;
      op->y1 = y1;
      memcpy(s->rec_faces + s->nrec_faces, f, n * sizeof(*f));
      s->nrec_faces += n;
   }
   if (s->deferred) {
      s->has_geometry = true;
      return true;
   }
   return rec_end(s, &m, volume_dreg(s, f, n, x0, y0, x1, y1, set));
}

static bool
layer_apply(struct pcx_scene *s, float d, bool clip)
{
   if (s->layer_top + 2.0f * PCX_LAYER_STEP > PCX_LAYER_MAX)
      return false;
   s->layer_top += PCX_LAYER_STEP;
   s->layer_off = s->layer_top;
   s->layer_dc = d;
   s->layer_clip = clip;
   s->layers++;
   s->ndreg = 0;
   return true;
}

/* A region split by the rectangle: its up to 4 parts outside it */
static unsigned
dreg_cut(const struct pcx_dreg *d, int x0, int y0, int x1, int y1, struct pcx_dreg *out)
{
   unsigned n = 0;

   if (x1 <= d->x0 || x0 >= d->x1 || y1 <= d->y0 || y0 >= d->y1) {
      out[0] = *d;
      return 1;
   }
   if (d->y0 < y0) {
      out[n] = *d;
      out[n++].y1 = y0;
   }
   if (y1 < d->y1) {
      out[n] = *d;
      out[n++].y0 = y1;
   }
   y0 = MAXI(y0, d->y0);
   y1 = MINI(y1, d->y1);
   if (d->x0 < x0) {
      out[n] = *d;
      out[n].y0 = y0;
      out[n].y1 = y1;
      out[n++].x1 = x0;
   }
   if (x1 < d->x1) {
      out[n] = *d;
      out[n].y0 = y0;
      out[n].y1 = y1;
      out[n++].x0 = x1;
   }
   return n;
}

static bool
layer_rect_apply(struct pcx_scene *s, int x0, int y0, int x1, int y1, float d, bool clip)
{
   struct pcx_dreg *t;
   uint32_t i, n = 0;

   x0 = MAXI(x0, 0);
   y0 = MAXI(y0, 0);
   x1 = MINI(x1, (int) s->width);
   y1 = MINI(y1, (int) s->height);
   if (x0 >= x1 || y0 >= y1)
      return true;
   if (x0 == 0 && y0 == 0 && x1 == (int) s->width && y1 == (int) s->height)
      return layer_apply(s, d, clip);
   if (s->layer_top + 2.0f * PCX_LAYER_STEP > PCX_LAYER_MAX)
      return false;
   if (!s->ndreg) {
      if (!grow((void **) &s->dreg, &s->dreg_cap, 1, sizeof(*s->dreg)))
         return false;
      s->dreg[0] = (struct pcx_dreg) { 0, 0, s->width, s->height,
                                       s->layer_off, s->layer_dc, s->layer_clip };
      s->ndreg = 1;
   }
   if (!grow((void **) &s->dreg_tmp, &s->dreg_tmp_cap, 4 * s->ndreg + 1, sizeof(*s->dreg_tmp)))
      return false;
   for (i = 0; i < s->ndreg; i++)
      n += dreg_cut(&s->dreg[i], x0, y0, x1, y1, s->dreg_tmp + n);
   s->layer_top += PCX_LAYER_STEP;
   s->dreg_tmp[n++] = (struct pcx_dreg) { x0, y0, x1, y1, s->layer_top, d, clip };
   t = s->dreg;
   s->dreg = s->dreg_tmp;
   s->dreg_tmp = t;
   i = s->dreg_cap;
   s->dreg_cap = s->dreg_tmp_cap;
   s->dreg_tmp_cap = i;
   s->ndreg = n;
   s->layers++;
   return true;
}

bool
pcx_scene_layer_rect(struct pcx_scene *s, int x0, int y0, int x1, int y1, float d, bool clip)
{
   struct pcx_rec_op *op;

   if (s->layer_top + 2.0f * PCX_LAYER_STEP > PCX_LAYER_MAX)
      return false;
   if (s->rec) {
      if (!(op = rec_op(s, PCX_REC_LAYER)))
         return false;
      op->light = 1;
      op->x0 = x0;
      op->y0 = y0;
      op->x1 = x1;
      op->y1 = y1;
      op->z = d;
      op->rgb = clip;
   }
   if (!layer_rect_apply(s, x0, y0, x1, y1, d, clip)) {
      if (s->rec)
         s->nrec_ops--;
      return false;
   }
   return true;
}

bool
pcx_scene_layer(struct pcx_scene *s, float d, bool clip)
{
   struct pcx_rec_op *op;

   if (s->layer_top + 2.0f * PCX_LAYER_STEP > PCX_LAYER_MAX)
      return false;
   if (s->rec) {
      if (!(op = rec_op(s, PCX_REC_LAYER)))
         return false;
      op->z = d;
      op->rgb = clip;
   }
   return layer_apply(s, d, clip);
}

static void
zplane_apply(struct pcx_scene *s, bool valid, float a, float b, float c)
{
   s->zp_valid = valid;
   s->zp_a = a;
   s->zp_b = b;
   s->zp_c = c;
}

static void
zplane_record(struct pcx_scene *s, bool valid, float a, float b, float c)
{
   struct pcx_rec_op *op;

   if (s->rec && (op = rec_op(s, PCX_REC_ZPLANE))) {
      op->light = valid;
      op->za = a;
      op->zb = b;
      op->z = c;
   }
   zplane_apply(s, valid, a, b, c);
}

void
pcx_scene_zplane(struct pcx_scene *s, const struct pcx_state *st,
                 const struct pcx_vert *const *v, unsigned n)
{
   float p[3];

   if (poly_zplane(s, st, v, n, p))
      zplane_record(s, true, p[0], p[1], p[2]);
   else
      zplane_record(s, false, 0.0f, 0.0f, 0.0f);
}

void
pcx_scene_zplane_clear(struct pcx_scene *s)
{
   if (s->zp_valid)
      zplane_record(s, false, 0.0f, 0.0f, 0.0f);
}

void
pcx_scene_record(struct pcx_scene *s, bool on)
{
   s->rec = on;
}

void
pcx_scene_rec_reset(struct pcx_scene *s)
{
   s->nrec_ops = s->nrec_verts = s->nrec_states = s->nrec_faces = 0;
   s->deferred = false;
}


bool
pcx_scene_replay(struct pcx_scene *s, const struct pcx_buffers *buf,
                 unsigned ty0, unsigned ty1, bool drop)
{
   uint32_t i;

   s->buf = *buf;
   s->band_ty0 = ty0;
   s->band_ty1 = ty1;
   reset_geometry(s);
   s->zp_valid = false;
   for (i = 0; i < s->nrec_ops; i++) {
      const struct pcx_rec_op *op = &s->rec_ops[i];
      const struct pcx_vert *v = s->rec_verts + op->first;
      bool ok = true;

      switch (op->type) {
      case PCX_REC_TRI:
         ok = tri_dreg(s, &s->rec_states[op->state], &v[0], &v[1], &v[2]);
         break;
      case PCX_REC_POLY: {
         unsigned k;

         if (!grow((void **) &s->rec_ptrs, &s->rec_ptrs_cap, op->n, sizeof(*s->rec_ptrs)))
            return false;
         for (k = 0; k < op->n; k++)
            s->rec_ptrs[k] = &v[k];
         ok = poly_dreg(s, &s->rec_states[op->state], s->rec_ptrs, op->n, &v[op->pv]);
         break;
      }
      case PCX_REC_RECT:
         ok = rect_dreg(s, op->x0, op->y0, op->x1, op->y1, op->z, op->rgb);
         break;
      case PCX_REC_VSET:
         vset_new(s, op->light);
         break;
      case PCX_REC_VOLUME:
         ok = volume_dreg(s, s->rec_faces + op->first, op->n, op->x0, op->y0, op->x1, op->y1,
                          op->set);
         break;
      case PCX_REC_ZPLANE:
         zplane_apply(s, op->light, op->za, op->zb, op->z);
         break;
      case PCX_REC_LAYER:
         if (op->light)
            layer_rect_apply(s, op->x0, op->y0, op->x1, op->y1, op->z, op->rgb);
         else
            layer_apply(s, op->z, op->rgb);
         break;
      }
      if (!ok && !drop)
         return false;
   }
   return true;
}

void
pcx_scene_keep_tiles(const struct pcx_scene *s, uint8_t *listed)
{
   uint32_t i;

   memset(listed, 0, s->xtiles * s->ytiles);
   for (i = 0; i < s->nbins; i++)
      listed[s->bins[i].tile] = 1;
   /* tiles with a copy from an earlier render of the scene keep it */
   if (s->keep_word)
      for (i = 0; i < s->xtiles * s->ytiles && i < s->keep_cap; i++)
         if (s->keep_word[i])
            listed[i] = 0;
}

/* A flat object at the background depth textured 1:1 with the tile copy */
static uint32_t
keep_object(struct pcx_scene *s, unsigned tile, uint32_t texword, bool bilinear)
{
   const float x0 = (float) ((tile % s->xtiles) << PCX_TILE_SHIFT);
   const float y0 = (float) ((tile / s->xtiles) << PCX_TILE_SHIFT);
   struct pcx_vert v[3];
   struct pcx_setup t;
   struct pcx_state st;
   uint32_t pos, tpos;
   unsigned i;

   memset(&st, 0, sizeof(st));
   st.kind = PCX_K_TEX;
   st.pass = PCX_PASS_OPAQUE;
   st.ctrl = PCX_TSP_DISABLE_FOG;
   st.white = true;
   st.texword = texword;
   st.tex_size = (float) PCX_TILE;
   st.us = st.vs = 1.0f;
   st.half_texel = bilinear ? 0.5f : 0.0f;
   pos = isp_alloc(s, 1);
   if (pos == ~0u)
      return 0;
   tpos = tsp_alloc(s, (pcx_tsp_dwords(&st) + 1) & ~1u);
   if (tpos == ~0u)
      return 0;
   memset(v, 0, sizeof(v));
   for (i = 0; i < 3; i++) {
      v[i].x = x0 + (i == 1 ? PCX_TILE : 0);
      v[i].y = y0 + (i == 2 ? PCX_TILE : 0);
      v[i].rhw = 1.0f;
      v[i].q = 1.0f;
      v[i].s = i == 1 ? 1.0f : 0.0f;
      v[i].t = i == 2 ? 1.0f : 0.0f;
      v[i].color = 0xffffffffu;
      v[i].spec = 0xff000000u;
      t.v[i] = &v[i];
      t.x[i] = v[i].x - 0.5f;
      t.y[i] = v[i].y - 0.5f;
   }
   t.adj[0][0] = t.y[1] - t.y[2];
   t.adj[0][1] = t.y[2] - t.y[0];
   t.adj[0][2] = t.y[0] - t.y[1];
   t.adj[1][0] = t.x[2] - t.x[1];
   t.adj[1][1] = t.x[0] - t.x[2];
   t.adj[1][2] = t.x[1] - t.x[0];
   t.adj[2][0] = t.x[1] * t.y[2] - t.x[2] * t.y[1];
   t.adj[2][1] = t.x[2] * t.y[0] - t.x[0] * t.y[2];
   t.adj[2][2] = t.x[0] * t.y[1] - t.x[1] * t.y[0];
   t.inv_det = 1.0f / (t.adj[2][0] + t.adj[2][1] + t.adj[2][2]);
   t.color = 0xffffffffu;
   t.spec = 0xff000000u;
   pcx_tsp_pack(&st, &t, s->buf.tsp + tpos);
   wflat(s, pos, s->bg_depth, PCX_ISP_FORW_VISIB_FP, tag_of(s, tpos));
   return (1u << PCX_OBJ_PCOUNT_SHIFT) | pos;
}

bool
pcx_scene_set_keep(struct pcx_scene *s, const uint32_t *texword, bool bilinear)
{
   const uint32_t n = s->xtiles * s->ytiles;
   uint32_t i;

   if (!grow((void **) &s->keep_word, &s->keep_cap, n, sizeof(*s->keep_word)))
      return false;
   for (i = 0; i < n; i++) {
      if (!texword[i])
         continue;
      s->keep_word[i] = keep_object(s, i, texword[i], bilinear);
      if (!s->keep_word[i])
         return false;
   }
   return true;
}

/*
 * The TSP blocks written since the last render into local memory: one
 * streaming copy over PCI instead of a stalled partial write per object
 */
void
pcx_scene_flush_tsp(struct pcx_scene *s)
{
   uint32_t *dst, *src, n;

   if (s->tsp_flushed > s->tsp_pos)
      s->tsp_flushed = 0;
   if (!s->buf.tsp_dev || s->tsp_flushed >= s->tsp_pos)
      return;
   dst = s->buf.tsp_dev + s->tsp_flushed;
   src = s->buf.tsp + s->tsp_flushed;
   n = s->tsp_pos - s->tsp_flushed;
#if defined(__i386__) || defined(__x86_64__)
   __asm__ volatile("rep movsl" : "+D"(dst), "+S"(src), "+c"(n) : : "memory");
#else
   memcpy(dst, src, (size_t) n * 4);
#endif
   s->tsp_flushed = s->tsp_pos;
}
