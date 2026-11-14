/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pcx_scene.h
 * Hardware independent core of the PCX driver: a frame's geometry as ISP
 * planes, TSP parameter blocks and per tile object lists, and the region
 * stream with the support objects the ISP needs (Baremetal Guide sections
 * 4 to 7).  Knows nothing about Mesa or the kernel: the device layer hands
 * in the CPU mappings of the parameter memories and gets the register
 * values of the render back.
 */

#ifndef PCX_SCENE_H
#define PCX_SCENE_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include "pcx_hw.h"

enum pcx_chip {
   PCX_C_PCX1,
   PCX_C_PCX2,		/* PCX2_002 */
   PCX_C_PCX2_003,
};

/* Per chip decisions, one row per chip in pcx_screen.c */
struct pcx_caps {
   const char *name;
   enum pcx_chip chip;
   bool ieee;			/* 4 word IEEE planes (IEEEFP = 7) */
   bool float_fix;		/* C erratum clamp (PCX2_002) */
   bool sw_edge_scale;		/* driver normalises perpendicular planes (PCX1) */
   bool blend_factors;		/* control word bits 25 / 27 (PCX2_003) */
   bool surface_bilinear;	/* control word bit 17 (PCX2_003) */
   bool tex_1555_444;		/* 1555 / 444 texel formats (PCX2_003) */
   bool vignette_fix;		/* pad the opaque pass over the plane cache */
   bool region_tlb;		/* region stream in the TLB space (PCX2) */
   unsigned words_per_plane;
   unsigned plane_min, plane_lim;
};

/* Parameter memories of one render, mapped by the device layer */
struct pcx_buffers {
   uint32_t *isp;		/* plane area of the PARAM bo */
   uint32_t isp_dwords;
   uint32_t region_dwords;	/* region area of the PARAM bo */
   uint32_t slot_dwords;	/* objects never cross these boundaries, 0: contiguous */
   uint32_t *tsp;		/* TSP parameter blocks: host copy */
   uint32_t *tsp_dev;		/* the local memory they are copied to at a render */
   uint32_t tsp_dwords;
   uint32_t tsp_tag_base;	/* tag (DWORD pair index) of tsp[0] */
};

/* Fixed textures of the screen (texture control words with address) */
struct pcx_support_tex {
   uint32_t white;		/* 2 x 2 opaque white, 555 */
   uint32_t ramp;		/* 32 x 32 white 4444, alpha 15 - (x >> 1) */
};

/*
 * Vertex as the core takes it: y down window coordinates, the depth
 * value of the depth mapping (larger is nearer), host 0xAARRGGBB colours,
 * the fog factor (255 no fog) in the specular alpha
 */
struct pcx_vert {
   float x, y, z, rhw;
   uint32_t color, spec;
   float s, t, q;
};

enum pcx_kind {
   PCX_K_FLAT,
   PCX_K_SMOOTH,
   PCX_K_TEX,
   PCX_K_TEX_SMOOTH,
};

enum pcx_pass {
   PCX_PASS_OPAQUE,
   PCX_PASS_OTRANS,		/* one translucent pass, nearest wins (alpha test) */
   PCX_PASS_TRANS,		/* ordered translucent passes */
   PCX_PASS_COUNT,
};

enum pcx_depth {
   PCX_DEPTH_TEST,		/* nearest wins */
   PCX_DEPTH_PAINTER,		/* in front of everything before (depth test off) */
};

enum pcx_alpha {
   PCX_ALPHA_CONST,		/* gtrans */
   PCX_ALPHA_VERTEX,		/* average vertex alpha (IMPLEMENT_AVG_VERTEX_TRANS) */
   PCX_ALPHA_LUM,		/* (ONE, ONE): opacity max(rgb), colour rgb / max */
   PCX_ALPHA_LUM_A,		/* (SRC_ALPHA, ONE): opacity a * max(rgb) */
   PCX_ALPHA_INVLUM,		/* (DST_COLOR, ZERO): black at opacity 1 - luminance */
   PCX_ALPHA_LUM_DARK,		/* (ZERO, ONE_MINUS_SRC_COLOR): black at opacity luminance */
   PCX_ALPHA_UNPREMUL,		/* (ONE, ONE_MINUS_SRC_ALPHA): colour rgb / a */
};

enum pcx_smooth {
   PCX_SMOOTH_SHARED,		/* shared hue + intensity (PackTSPSmoothGetI) */
   PCX_SMOOTH_FLAT,		/* vertex colour average */
   PCX_SMOOTH_SPLIT,		/* split triangles of differing hues */
};

#define PCX_CULL_POS	0x1		/* cull positive y down area (clockwise on screen) */
#define PCX_CULL_NEG	0x2

/* Per primitive state, rebuilt by the Mesa layer on state changes */
struct pcx_state {
   uint32_t ctrl;		/* TSP control bits without colour / exponent */
   uint8_t kind;		/* enum pcx_kind */
   uint8_t pass;		/* enum pcx_pass */
   uint8_t depth;		/* enum pcx_depth */
   uint8_t alpha;		/* enum pcx_alpha */
   uint8_t smooth;		/* enum pcx_smooth */
   uint8_t cull;		/* PCX_CULL_* */
   uint8_t gtrans;		/* 0 opaque .. 15 transparent */
   bool highlight;		/* flat highlight word from the specular colour */
   bool hl_pass;		/* smooth highlight by an extra pass */
   bool fog_pass;		/* vertex fog by an extra pass */
   bool sortable;		/* translucent without depth writes: back to front */
   bool tie_first;		/* GL_LESS / GREATER: the earlier object wins equal depths */
   uint16_t vset;		/* MASK_SHADOW_FLAG: lit outside the shadow / inside the light volumes of this set */
   bool fold;			/* with vset: base colour in the specular RGB (a folded ambient object) */
   bool white;			/* base colour white (GL_REPLACE) */
   bool add_spec;		/* untextured smooth: colour sum into the vertex colours */
   bool mipmap;
   bool scissor;		/* scissor planes where a bbox crosses the rect */
   bool const_uv;		/* untextured through the white texel */
   bool proj;			/* vertex q valid (projective texture coordinates), else 1 */
   uint8_t rebase_s, rebase_t;	/* 1: by integers (repeat), 2: even integers (mirror) */
   uint32_t texword;		/* texture control word with address */
   float tex_size;		/* texels of the top level */
   float half_texel;		/* 0.5 with bilinear filters, else 0 */
   float us, vs, uo, vo;	/* s' = s * us + uo (padding / rescale) */
   int mip_bias;		/* whole LOD levels */
   bool lod_centroid;		/* MIP coefficient at the centroid */
   float depth_bias;
   float wscale;		/* depth = rhw * wscale + z (W buffer), 0: z */
   uint32_t fog_color;		/* 0xRRGGBB for the fog pass */
   int sx0, sy0, sx1, sy1;	/* scissor, y down, exclusive */
};

/* An object pointer word with its tile list */
struct pcx_bin {
   uint32_t word;
   uint16_t tile;
   uint8_t list;		/* PCX_LIST_* */
   uint8_t pad;
   uint32_t tobj;		/* translucent object index */
};

/* Tile lists in pass order; the extras follow their objects' list */
enum pcx_list {
   PCX_LIST_OPAQUE,
   PCX_LIST_OPAQUE_HL,
   PCX_LIST_OPAQUE_FOG,
   PCX_LIST_OTRANS,
   PCX_LIST_OTRANS_HL,
   PCX_LIST_OTRANS_FOG,
   PCX_LIST_TRANS,
   PCX_LIST_VOLUME,		/* shadow / light volumes, tobj: the set */
   PCX_LIST_COUNT,
};

/* Translucent object: screen box, sort key, its extra pass words */
struct pcx_tobj {
   int16_t x0, y0, x1, y1;	/* inclusive pixels */
   float key;			/* depth, smaller is farther */
   uint32_t hl_word, fog_word;	/* 0: none */
   uint16_t vset;		/* volume set of a shadow flagged object */
   bool sortable;
   bool anchored;		/* coplanar with an opaque depth writing object of its own */
   uint16_t nedge;		/* edge planes at tedges[edge0] (pass coverage) */
   uint32_t edge0;
};

#define PCX_PASS_HIST	8	/* passes per tile: 0, 1, 2, 3-4, 5-8, 9-16, 17-32, more */

/* Why a primitive did not fit */
enum pcx_full {
   PCX_FULL_NONE,
   PCX_FULL_PLANES,
   PCX_FULL_REGION,
   PCX_FULL_TSP,
   PCX_FULL_TILE,
   PCX_FULL_HOST,
};

struct pcx_render_info {
   const uint32_t *region;	/* host endian region stream */
   uint32_t region_dwords;
   uint32_t isp_used;		/* DWORDs of planes */
   uint32_t tsp_used;		/* DWORDs */
   uint32_t fogamount;		/* 0: off */
   uint32_t fogcol;
   uint32_t clip_x1;		/* columns drawn, exclusive */
   uint32_t camera;
   unsigned width, height;
   unsigned tiles;		/* tile headers emitted */
   unsigned objects;		/* object pointers emitted */
   unsigned passes;		/* translucent passes */
   unsigned pass_hist[PCX_PASS_HIST];	/* tiles with geometry by passes incl. extras */
   unsigned pass_max;
};

struct pcx_stats {
   unsigned tris, polys, culled, flat_planes, smooth_flat, splits;
   unsigned renders, partial;
};

/* A recorded primitive of the frame (band re-renders) */
enum pcx_rec_type {
   PCX_REC_TRI,
   PCX_REC_POLY,
   PCX_REC_RECT,
   PCX_REC_VSET,
   PCX_REC_VOLUME,
   PCX_REC_LAYER,
   PCX_REC_ZPLANE,
};

struct pcx_rec_op {
   uint8_t type;		/* enum pcx_rec_type */
   uint8_t light;		/* VSET; LAYER: 1 the rectangle x0 .. y1 */
   uint16_t set;		/* VOLUME */
   uint32_t state;		/* TRI / POLY: index into rec_states */
   uint32_t first, n;		/* vertices or faces */
   uint32_t pv;			/* POLY: provoking vertex of first .. first + n */
   int32_t x0, y0, x1, y1;	/* RECT / VOLUME / LAYER */
   float z;			/* RECT; LAYER: the cleared depth */
   float za, zb;		/* ZPLANE: a, b (c in z, valid in light) */
   uint32_t rgb;		/* RECT; LAYER: 1 clip at the cleared depth */
};

/* Depth layers: each depth clear after depth tested geometry starts one */
struct pcx_dreg {
   int x0, y0, x1, y1;		/* y down, exclusive */
   float off, dc;
   bool clip;
};

#define PCX_LAYER_STEP	0.0125f		/* above the 0.01 depth range and its bias */
#define PCX_LAYER_MAX	0.4f		/* below the volume caps (PCX_DEPTH_NEAR) */

struct pcx_scene {
   const struct pcx_caps *caps;
   struct pcx_support_tex tex;
   struct pcx_buffers buf;
   unsigned width, height;
   unsigned xtiles, ytiles;

   uint32_t isp_pos;		/* DWORDs */
   uint32_t tsp_pos;
   uint32_t tsp_flushed;	/* TSP dwords below this are in local memory */
   uint32_t bg_clear, bg_keep;	/* background object pointers */
   uint32_t flush_ptr, tflush_ptr, trans_ptr, dummy_ptr, dummy_large_ptr;
   uint32_t clear_tag, trans_tag;
   bool clear;			/* background paints clear_color */
   uint32_t clear_color;
   float bg_depth;		/* depth of the background objects (glClearDepth) */
   bool has_geometry;
   uint8_t full;		/* enum pcx_full of the last failed primitive */

   /* region stream estimate and per tile plane counts */
   uint32_t region_est;
   uint32_t *tile_planes;
   uint32_t tiles_used;

   struct pcx_bin *bins;
   uint32_t nbins, bins_cap;
   struct pcx_tobj *tobjs;
   uint32_t ntobjs, tobjs_cap;
   float (*tedges)[3];
   uint32_t ntedges, tedges_cap;

   uint8_t bin_tie;		/* tie order flag of the object being binned */
   uint16_t bin_vset;		/* volume set of the opaque object being binned */

   /* volume sets: light volumes (after the complete shadow) or shadow volumes */
   uint8_t *vset_light;
   uint32_t nvsets, vsets_cap;
   uint32_t cshadow_ptr;	/* complete shadow object */
   uint16_t *pass_vset;
   uint32_t pass_vset_cap;

   /* per tile depth of the nearest geometry so far (painter's order) */
   float *tile_depth;

   /* fog of the scene */
   bool fog;
   uint32_t fogamount, fogcol;

   /* region stream (host endian) and its generation scratch */
   uint32_t *region;
   uint32_t region_cap;
   uint32_t *tile_start, *tile_count;
   struct pcx_bin *sorted;
   uint32_t sorted_cap;
   uint32_t *pass_of, pass_cap;
   int16_t (*pass_box)[4];
   uint32_t pass_box_cap;
   uint32_t (*pass_mask)[32];	/* pixels of each pass in the tile */
   uint32_t pass_mask_cap;
   uint8_t *pass_flags;
   uint32_t pass_flags_cap;
   uint32_t (*omask)[32];	/* object masks of the tile */
   uint32_t omask_cap;
   uint8_t *omask_ok;		/* omask[i] built for this tile */
   uint32_t omask_ok_cap;
   /*
    * The next translucent objects are anchored: identical screen vertices
    * as an opaque depth writing object of the scene, depth func passing
    * on equality, no depth writes (set by the caller around the call)
    */
   bool next_anchored;
   /*
    * The depth plane of the polygon being drawn (before the layer offset):
    * every piece of it (one object, fan or split triangles, sub-triangles)
    * uses the same coefficients, so passes of one surface compare equal
    * whatever representation their state chooses
    */
   bool zp_valid;
   float zp_a, zp_b, zp_c;
   uint32_t *order, *order_tmp;
   uint32_t order_cap, order_tmp_cap;

   /* polygon scratch, the edges an object keeps */
   float (*edges)[3], (*kedges)[3];
   uint32_t edges_cap, kedges_cap;

   /*
    * Depth layer: depth tested geometry after a depth clear lies above all
    * earlier geometry (layer_off added to its depth) and, when the clear
    * value is not the far end, is clipped to be nearer than it
    */
   float layer_off, layer_dc;
   bool layer_clip;
   unsigned layers;
   float layer_top;		/* highest layer offset used */
   /*
    * After a scissored depth clear: the screen as rectangles of their own
    * layer (none: the whole screen in layer_off); each primitive is
    * emitted per region it reaches, scissored to it
    */
   struct pcx_dreg *dreg, *dreg_tmp;
   uint32_t ndreg, dreg_cap, dreg_tmp_cap;
   struct pcx_vface *vf_tmp;
   uint32_t vf_tmp_cap;

   /*
    * Tiles drawn over a target that must be kept: the background of a
    * listed tile is a copy of the target's tile as a texture (object
    * pointer words per tile, 0: the transparent background)
    */
   uint32_t *keep_word;
   uint32_t keep_cap;

   /* tile rows of the render [band_ty0, band_ty1) */
   unsigned band_ty0, band_ty1;

   /*
    * The frame's primitives since the scene began (when rec): after an
    * overflow (deferred) they are only recorded and render by tile bands,
    * each band with all of the frame's geometry
    */
   bool rec, deferred;
   struct pcx_rec_op *rec_ops;
   uint32_t nrec_ops, rec_ops_cap;
   struct pcx_vert *rec_verts;
   uint32_t nrec_verts, rec_verts_cap;
   struct pcx_state *rec_states;
   uint32_t nrec_states, rec_states_cap;
   struct pcx_vface *rec_faces;
   uint32_t nrec_faces, rec_faces_cap;
   const struct pcx_vert **rec_ptrs;	/* replay scratch */
   uint32_t rec_ptrs_cap;

   struct pcx_stats stats;
};

bool pcx_scene_init(struct pcx_scene *s, const struct pcx_caps *caps,
                    const struct pcx_support_tex *tex);
void pcx_scene_fini(struct pcx_scene *s);

/* Start a render into buf at w x h (<= 1024 x 1024) */
bool pcx_scene_begin(struct pcx_scene *s, const struct pcx_buffers *buf,
                     unsigned w, unsigned h);
/* Discard the geometry so far (full clears) */
void pcx_scene_reset(struct pcx_scene *s);
void pcx_scene_set_clear(struct pcx_scene *s, bool clear, uint32_t rgb);
void pcx_scene_set_fog(struct pcx_scene *s, uint32_t fogamount, uint32_t rgb);
/* The background at depth D: the depth clear value */
void pcx_scene_set_bg_depth(struct pcx_scene *s, float d);
/*
 * A depth clear to D (clip: not the far end) after depth tested geometry:
 * a new depth layer, recorded; false when the layers are used up
 */
bool pcx_scene_layer(struct pcx_scene *s, float d, bool clip);
/*
 * The depth plane of polygon v[0..n) from its positions for the triangles
 * drawn until pcx_scene_zplane_clear (recorded for band renders)
 */
void pcx_scene_zplane(struct pcx_scene *s, const struct pcx_state *st,
                      const struct pcx_vert *const *v, unsigned n);
void pcx_scene_zplane_clear(struct pcx_scene *s);
/* The TSP blocks since the last render into local memory */
void pcx_scene_flush_tsp(struct pcx_scene *s);
/* The same for a scissored depth clear of x0, y0 .. x1, y1 (y down, exclusive) */
bool pcx_scene_layer_rect(struct pcx_scene *s, int x0, int y0, int x1, int y1,
                          float d, bool clip);

static inline bool
pcx_scene_empty(const struct pcx_scene *s)
{
   return !s->has_geometry;
}

/*
 * Geometry: false when a parameter memory or a tile's plane budget is
 * full, the caller renders the scene so far and retries in a new one
 */
bool pcx_tri(struct pcx_scene *s, const struct pcx_state *st,
             const struct pcx_vert *v0, const struct pcx_vert *v1,
             const struct pcx_vert *v2);
bool pcx_poly(struct pcx_scene *s, const struct pcx_state *st,
              const struct pcx_vert **v, unsigned n,
              const struct pcx_vert *pv);
/*
 * Convex volume face in screen space: depth plane D = a x + b y + c over
 * the -0.5 offset pixel grid (forward / reverse faces), or an edge-on
 * face as a perpendicular plane a x + b y + c >= 0 inside
 */
enum pcx_vface_kind {
   PCX_VF_FWD,
   PCX_VF_REV,
   PCX_VF_PERP,
};

struct pcx_vface {
   float a, b, c;
   uint8_t kind;
};

/* A new volume set of the scene; 0 when out of memory */
uint16_t pcx_scene_new_vset(struct pcx_scene *s, bool light);
/* One convex volume (PackLightShadVolParams) over the pixel box x0..x1, y0..y1 */
bool pcx_volume(struct pcx_scene *s, const struct pcx_vface *f, unsigned n,
                int x0, int y0, int x1, int y1, uint16_t set);

struct pcx_volstats {
   unsigned volumes, nonconvex, faces;
};

/*
 * Closed volumes from triangles (x, y, D per vertex, 9 floats each):
 * connected pieces, coplanar faces merged, open boundaries (near / far
 * clipping, missing caps) closed by their loop's plane, each convex
 * piece one volume of the set; non convex pieces are counted and dropped
 */
bool pcx_volumes_build(struct pcx_scene *s, const float *tri, unsigned ntri,
                       uint16_t set, struct pcx_volstats *vs);

/* Opaque flat rectangle at depth z (scissored clears), y down, exclusive */
bool pcx_rect(struct pcx_scene *s, int x0, int y0, int x1, int y1,
              float z, uint32_t rgb);

/* Region stream into the ISP memory, the render's register values */
bool pcx_scene_finish(struct pcx_scene *s, struct pcx_render_info *info);

/* Record the frame's primitives from now on (band re-renders) */
void pcx_scene_record(struct pcx_scene *s, bool on);
/* Overflowed: later primitives are recorded only */
static inline void
pcx_scene_defer(struct pcx_scene *s)
{
   s->deferred = true;
}
/*
 * The recorded frame for tile rows [ty0, ty1) into buf (clear and fog
 * kept): false when the band overflows; drop: what does not fit is left
 * out (a single tile row)
 */
bool pcx_scene_replay(struct pcx_scene *s, const struct pcx_buffers *buf,
                      unsigned ty0, unsigned ty1, bool drop);
/*
 * Keeping the target: listed[tile] = 1 for the tiles the render will list
 * (the scene's bins) that have no copy yet; then per tile the texture
 * control word of a 32 x 32 16 bit copy of the target tile (0: none)
 * becomes its background object
 */
void pcx_scene_keep_tiles(const struct pcx_scene *s, uint8_t *listed);
bool pcx_scene_set_keep(struct pcx_scene *s, const uint32_t *texword, bool bilinear);
/* The deferred frame rendered: recording starts over */
void pcx_scene_rec_reset(struct pcx_scene *s);

/* Volume caps at the near end: C stays below 1.0 (ISP fixed point) */
#define PCX_DEPTH_NEAR	0.5f

/* Depth just above the background (clears) */
#define PCX_DEPTH_FLOOR	(1.0f / (1u << 26))

/* Triangle setup shared by the plane and TSP packers, det > 0 */
struct pcx_setup {
   const struct pcx_vert *v[3];
   float x[3], y[3];		/* offset by -0.5: planes are sampled at integers */
   float adj[3][3];		/* adjoint of the screen xy matrix */
   float inv_det;
   uint32_t color, spec;	/* flat colours (provoking vertex) */
};

/* TSP block packing (pcx_tsp.c) */
unsigned pcx_tsp_dwords(const struct pcx_state *st);
void pcx_tsp_pack(const struct pcx_state *st, const struct pcx_setup *t,
                  uint32_t *out);
void pcx_tsp_pack_extra(const struct pcx_state *st, const struct pcx_setup *t,
                        uint32_t texword, uint32_t rgb, const float k[3],
                        uint32_t *out);
uint32_t pcx_smooth_get_i(uint32_t c0, uint32_t c1, uint32_t c2,
                          float inv_det, float inten[3]);
bool pcx_hue_differs(uint32_t c0, uint32_t c1, uint32_t c2);
bool pcx_spec_const(const struct pcx_setup *t);
uint32_t pcx_avg_555_top(uint32_t c0, uint32_t c1, uint32_t c2);

/* PCX1 20 bit plane float (Source/pto20b.h) */
int32_t pcx_pack_20bit(float v);

/*
 * min / max / floor / ceil inline: on i586 the libm calls and the x87
 * rounding mode switches of floorf / ceilf cost more than the setup math
 * around them (perf, K6)
 */
static inline float
pcx_minf(float a, float b)
{
   return a < b ? a : b;
}

static inline float
pcx_maxf(float a, float b)
{
   return a > b ? a : b;
}

/* |x| below 2^30 */
static inline int
pcx_floori(float x)
{
   const int r = (int) lrintf(x);

   return r - (r > x);
}

/* C's truncating conversion without the x87 rounding mode switch, |x| below 2^30 */
static inline int
pcx_trunci(float x)
{
   const int r = (int) lrintf(x);

   return x >= 0.0f ? r - (r > x) : r + (r < x);
}

static inline int
pcx_ceili(float x)
{
   const int r = (int) lrintf(x);

   return r + (r < x);
}

/* floorf for any float: from 2^23 up floats are integers (also inf, NaN) */
static inline float
pcx_floorf(float x)
{
   return fabsf(x) < 8388608.0f ? (float) pcx_floori(x) : x;
}

/* 64 bit floor / ceil / truncation of doubles, |x| below 2^53 */
static inline int64_t
pcx_floorll(double x)
{
   const int64_t r = llrint(x);

   return r - (r > x);
}

static inline int64_t
pcx_ceilll(double x)
{
   const int64_t r = llrint(x);

   return r + (r < x);
}

static inline int64_t
pcx_truncll(double x)
{
   return x >= 0.0 ? pcx_floorll(x) : pcx_ceilll(x);
}

static inline uint32_t
pcx_fui(float f)
{
   union { float f; uint32_t u; } x = { .f = f };
   return x.u;
}

static inline float
pcx_uif(uint32_t u)
{
   union { float f; uint32_t u; } x = { .u = u };
   return x.f;
}

#endif
