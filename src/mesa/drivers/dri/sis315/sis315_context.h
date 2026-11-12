/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_context.h
 * SiS 310 family DRI2 driver: context, render buffers, texture objects.
 */

#ifndef SIS315_CONTEXT_H
#define SIS315_CONTEXT_H

#include <stdint.h>
#include "dri_util.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "math/m_matrix.h"
#include "tnl/t_vertex.h"
#include "swrast/s_context.h"
#include "util/xmlconfig.h"

#include "sis315_screen.h"
#include "sis315_bo.h"
#include "sis315_cmdbuf.h"
#include "sis315_vbuf.h"
#include "sis315_combine.h"

/* Rasterization fallbacks */
#define SIS315_FALLBACK_TEXTURE		0x0001
#define SIS315_FALLBACK_DRAW_BUFFER	0x0002
#define SIS315_FALLBACK_STENCIL		0x0004
#define SIS315_FALLBACK_RENDERMODE	0x0008
#define SIS315_FALLBACK_BLEND		0x0010
#define SIS315_FALLBACK_DISABLE		0x0020
#define SIS315_FALLBACK_PTEX		0x0040	/* per vertex buffer */

/* State to be emitted before the next primitive */
#define SIS315_UPLOAD_FRAME		0x1
#define SIS315_UPLOAD_TEX		0x2
#define SIS315_UPLOAD_ALL		0x3

#define SIS315_MAX_TEXTURES		2
#define SIS315_MAX_TEXTURE_SIZE		2048

/* Vertex as tnl builds it: x y z rhw diffuse [specular] [s0 t0] [s1 t1] */
typedef union {
   struct {
      float x, y, z, w;
      uint32_t color;
   } v;
   float f[10];
   uint32_t ui[10];
} sis315Vertex;

struct sis315_tex_obj {
   struct gl_texture_object base;

   struct sis315_bo *bo;
   uint32_t offsets[SIS315_TEX_MAX_LEVELS];
   uint32_t pitches[SIS315_TEX_MAX_LEVELS];
   uint32_t total_size;
   int first_level, last_level;
   bool dirty;			/* system memory images changed */
   uint32_t hwformat;		/* SIS315_TEXFMT_* */
   GLenum base_format;
   bool can_swizzle;		/* power of two levels below 2048 */
   bool swizzled;		/* video memory copy in the Morton layout */
};

static inline struct sis315_tex_obj *
sis315_tex_obj(struct gl_texture_object *obj)
{
   return (struct sis315_tex_obj *) obj;
}

/* Coarse Z buffer content (sis315_coarsez.c) */
enum sis315_cz_state {
   SIS315_CZ_NONE,
   SIS315_CZ_RESET,	/* 0xff bytes, the ICD's initial content */
   SIS315_CZ_VALID,	/* in step with Z, enabled while drawing */
   SIS315_CZ_STALE,	/* Z written without it */
};

struct sis315_renderbuffer {
   struct swrast_renderbuffer base;

   struct sis315_bo *bo;
   unsigned cpp;
   unsigned pitch;		/* bytes */
   __DRIdrawable *dPriv;

   /*
    * Converted copy for CPU access (byte order, Z24 float depth) in the
    * buffer layout; orig keeps the converted values to write back changes only
    */
   GLubyte *shadow, *orig;
   size_t shadow_size;
   unsigned map_count;
   GLbitfield map_mode;
   int valid_x0, valid_y0, valid_x1, valid_y1;	/* converted, top-down */
   bool z24f;

   /* Depth buffers: coarse Z, 8a9c [31:16] / 8aa4 of its last clear */
   struct sis315_bo *cz_bo;
   unsigned cz_pitch;
   uint32_t cz_grid, cz_clear, cz_zword;
   enum sis315_cz_state cz_state;
   /* Z24S8: every stencil byte holds stencil_value (2D fill clears) */
   bool stencil_uniform;
   uint8_t stencil_value;
};

static inline struct sis315_renderbuffer *
sis315_renderbuffer(struct gl_renderbuffer *rb)
{
   return (struct sis315_renderbuffer *) rb;
}

/* Z written without the coarse Z buffer */
static inline void
sis315CoarseZStale(struct sis315_renderbuffer *rb)
{
   if (rb->cz_state == SIS315_CZ_VALID)
      rb->cz_state = SIS315_CZ_STALE;
}

static inline void
sis315CpuWrite(struct sis315_renderbuffer *rb)
{
   sis315CoarseZStale(rb);
   rb->stencil_uniform = false;
}

struct sis315_framebuffer {
   struct gl_framebuffer base;
   struct sis315_renderbuffer *color_rb[2];
   struct sis315_renderbuffer *depth_rb;
};

struct sis315_context;
struct sis315_tnl;
struct sis315_xtex;

typedef void (*sis315_tri_func)(struct sis315_context *, sis315Vertex *,
                                sis315Vertex *, sis315Vertex *);
typedef void (*sis315_line_func)(struct sis315_context *, sis315Vertex *,
                                 sis315Vertex *);
typedef void (*sis315_point_func)(struct sis315_context *, sis315Vertex *);

struct sis315_context {
   struct gl_context glCtx;
   __DRIcontext *driContext;
   struct sis315_screen *screen;
   const struct sis315_chip *chip;

   /* Vertex layout */
   unsigned vertex_size;	/* dwords */
   struct tnl_attr_map vertex_attrs[VERT_ATTRIB_MAX];
   unsigned vertex_attr_count;
   GLubyte *verts;		/* tnl->clipspace.vertex_buf */
   unsigned specoffset;		/* dword of the specular colour, 0 without */
   unsigned ntex;		/* texture coordinate sets in the vertex */
   bool spec;
   /* Projective sets: rhw * q of set ptex_ref, s / q and t / q of each */
   bool ptex;
   unsigned ptex_ref;
   GLmatrix ViewportMatrix;

   /* Open vertex burst of the stream, ~0u when closed */
   unsigned burst;
   enum sis315_prim hw_prim;	/* primitive class of the burst */
   enum sis315_topo burst_topo;	/* topology of the open burst */
   uint32_t burst_prim;		/* 0x8ae8 of the group without the topology */
   unsigned strips;		/* sis315_strips: 0 lists, 1 native, 2 + any flat */
   GLenum render_primitive;
   GLenum raster_primitive;

   GLuint NewGLState;
   GLuint Fallback;
   GLuint RenderIndex;
   GLuint dirty;		/* SIS315_UPLOAD_* */

   sis315_point_func draw_point;
   sis315_line_func draw_line;
   sis315_tri_func draw_tri;

   /* Register state of the frame block, the targets filled at emission */
   struct sis315_frame frame;
   bool flat_shade;
   bool cull_bit;		/* 0x8ae8 bit 31 */
   unsigned cull_mask;		/* bit 0 front, bit 1 back faces culled */
   bool front_bit;		/* _mesa_polygon_get_front_bit */
   bool clip_empty;
   bool wide_lines, wide_points;
   float line_width, point_size;
   float depth_scale;		/* polygon offset units per _MRD */
   enum sis315_zfmt zfmt;
   unsigned color_mask;		/* frame buffer format write mask of all */

   /* Texture stages */
   struct sis315_tex_obj *tex[SIS315_MAX_TEXTURES];
   unsigned tmu_source[SIS315_MAX_TEXTURES];
   unsigned nstages;
   struct sis315_texunit texunit[SIS315_MAX_TEXTURES];
   uint32_t comb_color[SIS315_MAX_TEXTURES];
   uint32_t comb_alpha[SIS315_MAX_TEXTURES];
   uint32_t env_color;

   /* Current render target */
   struct sis315_renderbuffer *draw_rb;
   struct sis315_renderbuffer *depth_rb;
   bool front_buffer_dirty;

   /* glBitmap mask textures, the engine holds the bitmap stage 0 state */
   struct sis315_bo *bitmap_bo;
   uint32_t bitmap_offset;
   bool bitmap_regs;
   uint16_t *bitmap_texels;
   size_t bitmap_texels_size;
   unsigned frame_emits;	/* frame state blocks emitted */

   /*
    * Pixels a software operation touches (GL coordinates, exclusive) and
    * whether it uses the depth / stencil buffer regardless of the tests
    */
   struct {
      bool set, zs;
      int x0, y0, x1, y1;
      GLbitfield mapped;	/* attachments mapped by SpanRenderStart */
      bool swrast;		/* user framebuffer, swrast's own mapping */
      bool auto_bounds;
   } sw;
   void (*sw_render_start)(struct gl_context *ctx);	/* swrast_setup's */
   void (*sw_render_finish)(struct gl_context *ctx);

   /* Hardware T&L (sis315_tnl.c), NULL with software T&L only */
   struct sis315_tnl *tnl;
   /* Stipple and smooth point textures (sis315_xtex.c) */
   struct sis315_xtex *xtex;
   bool tnl_emit;		/* vertices being emitted are T&L input */
   bool tnl_burst;		/* the open burst holds T&L input */

   struct sis315_cmdbuf cmdbuf;
   struct sis315_vbuf vbuf;	/* indexed buffer mode */
   unsigned stream_limit;	/* dwords of one submission */
   uint32_t *scratch;		/* vertices without a render target */
   unsigned scratch_size;

   /* Fences of the last submission and the last two frames */
   uint64_t last_seqno;
   uint64_t frame_seqno[2];
   unsigned frame_count;

   driOptionCache optionCache;
   int texture_depth;
   bool dxt;
   bool coarse_z;		/* sis315_coarsez and kernel support */
   bool zfill;			/* sis315_zfill: Z24S8 clears by 2D fills */
   int tex_swizzle;		/* sis315_texswizzle: 0 off, 1 multitexture, 2 all */
   int z_swizzle;		/* sis315_zswizzle, probe only */
};

#define SIS315_CONTEXT(ctx)	((struct sis315_context *)(ctx))

GLboolean sis315CreateContext(gl_api api, const struct gl_config *visual,
                              __DRIcontext *driContextPriv,
                              const struct __DriverContextConfig *ctx_config,
                              unsigned *error, void *sharedContextPrivate);
void sis315DestroyContext(__DRIcontext *driContextPriv);
GLboolean sis315MakeCurrent(__DRIcontext *driContextPriv,
                            __DRIdrawable *driDrawPriv,
                            __DRIdrawable *driReadPriv);
GLboolean sis315UnbindContext(__DRIcontext *driContextPriv);

extern int SIS315_DEBUG;

#define DEBUG_FALLBACKS		0x01
#define DEBUG_IOCTL		0x02
#define DEBUG_DRI		0x04
#define DEBUG_DUMP		0x08
#define DEBUG_BLEND_COLOR	0x10	/* board probe: CONSTANT_* factors with 0x8b60 */

#define SIS315_PACK8888(a, r, g, b) \
   (((uint32_t) (a) << 24) | ((r) << 16) | ((g) << 8) | (b))
#define SIS315_PACK565(r, g, b) \
   ((((r) & 0xf8) << 8) | (((g) & 0xfc) << 3) | (((b) & 0xf8) >> 3))

#endif
