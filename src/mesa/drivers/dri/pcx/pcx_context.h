/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pcx_context.h
 * PowerVR PCX1 / PCX2 DRI2 driver: context, render buffers, textures.
 */

#ifndef PCX_CONTEXT_H
#define PCX_CONTEXT_H

#include <stdint.h>
#include "dri_util.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "math/m_matrix.h"
#include "tnl/t_vertex.h"
#include "swrast/s_context.h"
#include "util/list.h"
#include "util/xmlconfig.h"

#include "pcx_hw.h"
#include "pcx_scene.h"
#include "pcx_screen.h"
#include "pcx_bo.h"
#include "pcx_texfmt.h"

/* Rasterization fallbacks (swrast) */
#define PCX_FALLBACK_DRAW_BUFFER	0x0001
#define PCX_FALLBACK_RENDERMODE		0x0002
#define PCX_FALLBACK_STENCIL		0x0004
#define PCX_FALLBACK_LOGICOP		0x0008
#define PCX_FALLBACK_COLORMASK		0x0010
#define PCX_FALLBACK_TEXTURE		0x0020
#define PCX_FALLBACK_DISABLE		0x0040
#define PCX_FALLBACK_BLEND		0x0080
#define PCX_FALLBACK_RASTER		0x0100	/* stipples, antialiasing */

#define PCX_MAX_TEXTURE_SIZE		(1 << PCX_MAX_TEX_LOG2)

/*
 * PARAM bo layout: the region area holds tiles x support words plus a
 * word per binned object (well below 512 KB at 1024 x 768), the planes
 * get the rest of the 2 MB TLB space (GUIDE 3)
 */
#define PCX_PARAM_REGION_BYTES		(512 * 1024)
#define PCX_PARAM_MIN_PLANE_BYTES	(512 * 1024)
/* TSP bos sized by use: grown after a full render, shrunk to twice the peak */
#define PCX_TSP_MIN_BYTES		(128 * 1024)
#define PCX_TSP_WINDOW			64	/* renders per resize decision */
#define PCX_REC_FRAMES			64	/* frames recorded after an overflow */

/* Depth plane scale (INVZ_DEFAULT_SCALE_VALUE) */
#define PCX_DEPTH_SCALE			0.01f

/* tnl vertex: struct pcx_vert */
#define PCX_V_COLOR			4
#define PCX_V_SPEC			5
#define PCX_VERTEX_DWORDS		9

typedef union {
   struct pcx_vert v;
   float f[PCX_VERTEX_DWORDS];
   uint32_t ui[PCX_VERTEX_DWORDS];
} pcxVertex;

/* One texture image set as one map in local memory */
struct pcx_tex_variant {
   struct pcx_bo *bo;
   uint32_t key;		/* VKEY of pcx_tex.c */
   uint32_t border;		/* border colour of PCX_PLACE_BORDER */
   uint32_t texword;		/* control word with address */
   unsigned log2;		/* built size */
   uint8_t drop;		/* levels dropped for local memory (log2 below the full one) */
   uint64_t try_gen;		/* scene of the last attempt to restore the full variant */
   float us, vs, uo, vo;
   uint8_t rebase_s, rebase_t;
   uint32_t flip;		/* PCX_TSP_FLIP_* */
   bool mipmap;
   uint64_t scene_gen;		/* referenced by the open scene */

   /* GL image changes since the build: whole images or boxes per level */
   bool dirty_all;
   uint16_t dirty_levels;
   int16_t box[PCX_MAX_TEX_LOG2 + 1][4];	/* x0, y0, x1, y1 (exclusive) */
};

struct pcx_tex_obj {
   struct gl_texture_object base;
   struct pcx_tex_variant *var;
   unsigned nvar, var_cap;
   bool dirty;			/* a variant has image changes to apply */
   uint64_t stamp;		/* last use (LRU eviction) */
   struct list_head link;	/* screen->textures */
};

static inline struct pcx_tex_obj *
pcx_tex_obj(struct gl_texture_object *obj)
{
   return (struct pcx_tex_obj *) obj;
}

struct pcx_renderbuffer {
   struct swrast_renderbuffer base;
   struct pcx_bo *bo;
   unsigned cpp;
   unsigned pitch;		/* bytes */
   __DRIdrawable *dPriv;
   uint64_t seqno;		/* last render into it */
   bool undefined;		/* back buffer after a swap: the next scene paints the background */

   GLbitfield map_mode;

   /* Big-endian hosts: byte swapped copy of the mapped rows */
   void *swap;
   unsigned swap_row, swap_rows;
   GLbitfield swap_mode;
};

static inline struct pcx_renderbuffer *
pcx_renderbuffer(struct gl_renderbuffer *rb)
{
   return (struct pcx_renderbuffer *) rb;
}

struct pcx_framebuffer {
   struct gl_framebuffer base;
   struct pcx_renderbuffer *color_rb[2];
   /* whole swrast depth / stencil buffer clears deferred to their next CPU access */
   bool depth_pending, stencil_pending;
   float depth_value;
   uint8_t stencil_value;
   /* scissored clears after them, in order (GL coordinates) */
   struct pcx_softrect {
      int x, y, w, h;
      float z;
      uint8_t s, bits;		/* 1 depth, 2 stencil */
   } *rects;
   uint32_t nrects, rects_cap;
#define PCX_SOFT_RECTS_MAX	64
};

/* PARAM / TSP bo set, rotated per render (vendor buffers A / B) */
struct pcx_param_set {
   struct pcx_bo *param, *tsp;
   uint32_t *isp, *tspmap;
   uint32_t *tsp_host;		/* written by the scene, copied to tspmap per render */
   uint32_t tsp_bytes;
   uint64_t seqno;
};

/* Why a scene was rendered (PCX_DEBUG=stats) */
enum pcx_reason {
   PCX_R_SWAP,
   PCX_R_FINISH,
   PCX_R_FRONT,			/* front buffer flush */
   PCX_R_MAKECURRENT,
   PCX_R_READBACK,		/* CPU access to the target */
   PCX_R_FALLBACK,		/* swrast draws */
   PCX_R_CLEAR,			/* scissored / depth clear after geometry */
   PCX_R_POLARITY,		/* depth mapping change */
   PCX_R_PLANES,		/* plane memory full */
   PCX_R_REGION,		/* region area full */
   PCX_R_TSP,			/* TSP memory full */
   PCX_R_TILE,			/* per tile plane budget */
   PCX_R_HOST,			/* host memory */
   PCX_R_TEXMEM,		/* local memory for textures */
   PCX_R_FOG,			/* fog change mid scene */
   PCX_R_PAINTER,		/* depth tested geometry behind a painter object */
   PCX_R_DRAWBUF,		/* draw buffer change */
   PCX_R_DESTROY,
   PCX_R_COUNT,
};

/* Counters and times of the frames since the last print */
struct pcx_perf {
   unsigned frames;
   unsigned renders[PCX_R_COUNT];
   unsigned submits, skipped;	/* skipped: empty flushes that rendered nothing */
   uint64_t t_last;		/* ns of the last print */
   uint64_t ns_draw, ns_finish, ns_submit, ns_wait, ns_wait_set;
   uint64_t tiles, objects, passes;
   uint32_t isp_max, tsp_max, region_max;
   unsigned pass_hist[PCX_PASS_HIST];
   unsigned pass_max;
   unsigned tex_builds, tex_inplace, tex_renames, tex_reuse, tex_evicts, tex_enospc;
   unsigned tex_fail;		/* draws untextured: no local memory for the variant */
   unsigned tex_reduced, tex_restored;	/* variants built with levels dropped / back to full */
   uint64_t tex_bytes;		/* texels written to local memory */
   unsigned bitmaps, bitmap_rects, bitmap_sw;
   unsigned bg_fresh;		/* scenes opened on an undefined back buffer */
   unsigned tsp_resizes;
   unsigned folds, fold_misses;	/* lit pass objects folded / not matched */
   unsigned anchors, anchor_misses;
   unsigned deferred[PCX_R_COUNT];	/* frames deferred to bands, by the overflow */
   unsigned bands, band_drops;
   unsigned layers;		/* depth layers instead of renders */
   unsigned keep_tiles;		/* target tiles copied as backgrounds */
   unsigned soft_resolves;	/* deferred swrast depth / stencil clears performed */
   uint64_t soft_pixels;
};

struct pcx_context;

typedef void (*pcx_tri_func)(struct pcx_context *, pcxVertex *, pcxVertex *,
                             pcxVertex *);
typedef void (*pcx_line_func)(struct pcx_context *, pcxVertex *, pcxVertex *);
typedef void (*pcx_point_func)(struct pcx_context *, pcxVertex *);

struct pcx_context {
   struct gl_context glCtx;
   __DRIcontext *driContext;
   struct pcx_screen *screen;
   const struct pcx_caps *caps;

   /* tnl vertex */
   unsigned vertex_size;	/* dwords */
   struct tnl_attr_map vertex_attrs[VERT_ATTRIB_MAX];
   unsigned vertex_attr_count;
   GLubyte *verts;
   GLmatrix ViewportMatrix;
   bool depth_reverse;		/* D = s (1 - z): GL offsets move to smaller D */
   int polarity;		/* 1: nearest is smallest window Z, 2: largest */

   /* The open render */
   struct pcx_scene scene;
   bool scene_open;
   uint64_t scene_gen;
   int scene_polarity;		/* 0: nothing drawn yet */
   int scene_filter;		/* -1: no textured draw yet */
   struct pcx_param_set *sets;
   unsigned nsets, cur;
   uint32_t tsp_want;		/* TSP bo size for the next scenes */
   uint32_t tsp_peak;		/* TSP bytes used, the window's maximum */
   unsigned tsp_renders;
   struct pcx_bo **scene_bos;	/* LOCAL bos the render reads */
   unsigned nscene_bos, scene_bos_cap;
   bool clear_pending;
   uint32_t clear_rgb;
   bool chain;			/* the open scene was rendered (renders in flight read it) */
   unsigned rec_frames;		/* frames still recording for band renders */
   uint32_t chain_nbins;		/* scene objects at its last render */
   uint8_t *keep_listed;	/* per tile scratch of keep_target() */
   uint32_t *keep_tex;
   uint32_t keep_cap;
   float clear_depth;		/* of the last whole depth clear */
   bool depth_cleared;		/* in this frame */
   /* scissored depth clears since then (y down, exclusive), as depth regions */
   struct pcx_zclear {
      int x0, y0, x1, y1;
      float c;
   } *zclears;
   uint32_t nzclears, zclears_cap;
   bool scene_fogged;		/* the open scene holds per pixel fogged geometry */

   /* Per pixel fog of the render */
   bool fog_on;
   bool fog_custom;
   uint32_t fog_amount, fog_rgb;
   uint32_t fog_table[PCX_FOG_ENTRIES];

   /* Per primitive state */
   struct pcx_state st;
   bool skip;			/* exactly invisible (GL_NEVER, no colour writes) */
   struct pcx_tex_obj *tex;
   struct pcx_tex_obj *tex_busy;	/* variants being looked up / built: not evicted */
   struct pcx_tex_variant *texvar;
   int tex_filter;		/* PCX_FILTER_* the texture asks for */
   bool flat;
   bool polygons;		/* merge planar quads */
   float line_width, point_size;

   GLenum render_primitive;
   GLenum reduced_primitive;
   GLuint NewGLState;
   GLuint Fallback;
   GLuint RenderIndex;
   void (*sw_render_start)(struct gl_context *ctx);
   pcx_point_func draw_point;
   pcx_line_func draw_line;
   pcx_tri_func draw_tri;

   struct pcx_renderbuffer *draw_rb;
   __DRIdrawable *bound_draw, *bound_read;	/* of the last MakeCurrent */
   bool front_buffer_dirty;

   /*
    * Stencil shadow / light volume idiom (pcx_shadow_volumes): volume
    * pass triangles captured, packed as volumes of a set at the first lit
    * pass of the scene that uses them
    */
   uint8_t vmode;		/* PCX_VMODE_* */
   bool vlight;			/* the lit pass draws inside the volumes (NOTEQUAL) */
   bool vlit;			/* a lit pass used the capture: the next volume pass starts anew */
   float *vtris;		/* 9 floats per triangle: x, y, D */
   uint32_t nvtris, vtris_cap;
   uint16_t vset_shadow, vset_light;	/* sets of the capture in the open scene */
   struct pcx_volstats vstats;

   uint8_t fold_mode;		/* PCX_FOLD_* */
   uint8_t anchor_mode;		/* PCX_ANCHOR_* */
   bool anchor_seen, anchor_wanted;	/* this / the last frame had anchor candidates */
   bool anchor_hit;		/* a candidate of this frame found its surface */
   unsigned anchor_backoff;	/* frames without recording after a frame without hits */
   bool fold_alpha;		/* (SRC_ALPHA, ONE) lit pass */
   uint64_t fold_gen;		/* scene of the records */
   struct hash_table_u64 *fold_ht;	/* position hash -> record index + 1 */
   struct pcx_fold_rec *fold_recs;
   uint32_t nfold, fold_cap;
   float *fold_pos;		/* x, y, z per vertex */
   uint32_t *fold_col;
   uint32_t nfold_v, fold_v_cap;

   uint64_t last_seqno;
   bool lost;			/* a SUBMIT failed: further renders dropped */

   struct hash_table *bitmaps;	/* glBitmap rectangle lists (pcx_bitmap.c) */

   struct pcx_perf perf;
   unsigned long swaps;		/* SwapBuffers of the context so far */
   bool dump;			/* PCX_DUMP set */
   uint64_t t_draw;		/* RenderStart of the running draw */

   driOptionCache optionCache;
};

#define PCX_CONTEXT(ctx)	((struct pcx_context *)(ctx))

#define PCX_VMODE_NONE		0
#define PCX_VMODE_CAPTURE	1	/* volume pass: triangles are volume faces */
#define PCX_VMODE_IGNORE	2	/* the second half of a single sided volume pair */
#define PCX_VMODE_LIT		3	/* stencil test against the volumes' count 0 */

#define PCX_FOLD_NONE		0
#define PCX_FOLD_RECORD		1	/* opaque depth writing objects are recorded */
#define PCX_FOLD_LIT		2	/* additive lit pass: folded into a recorded object */

/* A recorded opaque object: screen vertices at fold_pos, colours at fold_col */
struct pcx_fold_rec {
   uint32_t pos0, n;
   uint32_t pv_color;
   const struct pcx_tex_obj *tex;	/* NULL: untextured */
   uint32_t texword;
   float depth_bias;
   uint16_t layer;
   uint8_t kind;
   bool folded;
   bool anchored;		/* a translucent object anchored to it */
};

#define PCX_ANCHOR_NONE		0
#define PCX_ANCHOR_RECORD	1	/* opaque depth writing objects recorded */
#define PCX_ANCHOR_LOOKUP	2	/* translucent objects over a recorded one share passes */

GLboolean pcxCreateContext(gl_api api, const struct gl_config *visual,
                           __DRIcontext *driContextPriv,
                           const struct __DriverContextConfig *ctx_config,
                           unsigned *error, void *sharedContextPrivate);
void pcxDestroyContext(__DRIcontext *driContextPriv);
GLboolean pcxMakeCurrent(__DRIcontext *driContextPriv,
                         __DRIdrawable *driDrawPriv,
                         __DRIdrawable *driReadPriv);
GLboolean pcxUnbindContext(__DRIcontext *driContextPriv);

extern int PCX_DEBUG;

#define DEBUG_FALLBACKS		0x01
#define DEBUG_IOCTL		0x02
#define DEBUG_DRI		0x04
#define DEBUG_STATS		0x08

#endif
