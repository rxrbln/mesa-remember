/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file lynx3d_context.h
 * Silicon Motion Lynx3D family DRI2 driver: context, render buffers,
 * texture objects.
 */

#ifndef LYNX3D_CONTEXT_H
#define LYNX3D_CONTEXT_H

#include <stdint.h>
#include "dri_util.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "math/m_matrix.h"
#include "tnl/t_vertex.h"
#include "swrast/s_context.h"
#include "util/xmlconfig.h"

#include "lynx3d_reg.h"
#include "lynx3d_screen.h"
#include "lynx3d_bo.h"
#include "lynx3d_cmdbuf.h"

/* Rasterization fallbacks */
#define LYNX3D_FALLBACK_TEXTURE		0x0001
#define LYNX3D_FALLBACK_DRAW_BUFFER	0x0002
#define LYNX3D_FALLBACK_RENDERMODE	0x0004
#define LYNX3D_FALLBACK_BLEND		0x0008
#define LYNX3D_FALLBACK_LOGICOP		0x0010
#define LYNX3D_FALLBACK_COLORMASK	0x0020
#define LYNX3D_FALLBACK_TEXENV		0x0040
#define LYNX3D_FALLBACK_DISABLE		0x0080

/* State to be emitted before the next primitive */
#define LYNX3D_UPLOAD_REGS		0x1
#define LYNX3D_UPLOAD_PALETTE		0x2
#define LYNX3D_UPLOAD_ALL		0x3

#define LYNX3D_MAX_TEXTURE_SIZE		(1 << LYNX3D_MAX_TEXTURE_LOG2)

/*
 * Vertex as tnl builds it: x y z rhw diffuse specular [s t [q]], colours
 * as host 0xAARRGGBB, the fog factor in the specular alpha
 */
#define LYNX3D_V_COLOR			4
#define LYNX3D_V_SPEC			5
#define LYNX3D_V_TEX			6
#define LYNX3D_V_TEX2			9
#define LYNX3D_MAX_VERTEX_DWORDS	11

typedef union {
   struct {
      float x, y, z, w;
      uint32_t color, spec;
      float s, t, q;
      float s2, t2;
   } v;
   float f[LYNX3D_MAX_VERTEX_DWORDS];
   uint32_t ui[LYNX3D_MAX_VERTEX_DWORDS];
} lynx3dVertex;

struct lynx3d_tex_obj {
   struct gl_texture_object base;

   struct lynx3d_bo *bo;
   uint32_t offsets[LYNX3D_MAX_LEVELS];
   uint32_t total_size;		/* chain as the kernel counts it */
   uint32_t min_size;		/* bo size the kernel wants as texture 2 */
   int first_level;
   unsigned levels;		/* in bo, down to 1 x 1 with mipmaps */
   unsigned log2w, log2h;	/* GL size of first_level */
   uint32_t hwfmt;		/* LYNX3D_TEXFMT_* */
   unsigned wrap;		/* LYNX3D_WRAP_* the levels below 8 texels were padded for */
   bool dirty;			/* system memory images changed: whole chain */
   /* Sub image writes per GL level, texel rows [sub_y0, sub_y1) (upload DMA) */
   bool sub_dirty;
   uint16_t sub_y0[LYNX3D_MAX_LEVELS], sub_y1[LYNX3D_MAX_LEVELS];
   int hw_first;			/* first_level of the layout in bo */
   bool palette;		/* CI8 grey palette */
   bool opaque;			/* 1555 without alpha: bit 15 set */
   bool white;			/* GL_ALPHA: RGB stored white */
};

static inline struct lynx3d_tex_obj *
lynx3d_tex_obj(struct gl_texture_object *obj)
{
   return (struct lynx3d_tex_obj *) obj;
}

struct lynx3d_renderbuffer {
   struct swrast_renderbuffer base;

   struct lynx3d_bo *bo;
   unsigned cpp;
   unsigned pitch;		/* bytes */
   __DRIdrawable *dPriv;

   /* Big-endian hosts: byte swapped copy of the mapped rows */
   void *swap;
   unsigned swap_row, swap_rows;
   GLbitfield swap_mode;

   /* Z: zero cycle clear (CMD2 IZ) to iz_value no draw used yet */
   bool iz_pending;
   uint16_t iz_value;
};

static inline struct lynx3d_renderbuffer *
lynx3d_renderbuffer(struct gl_renderbuffer *rb)
{
   return (struct lynx3d_renderbuffer *) rb;
}

struct lynx3d_framebuffer {
   struct gl_framebuffer base;
   struct lynx3d_renderbuffer *color_rb[2];
   struct lynx3d_renderbuffer *depth_rb;
};

struct lynx3d_context;

typedef void (*lynx3d_tri_func)(struct lynx3d_context *, lynx3dVertex *,
                                lynx3dVertex *, lynx3dVertex *);
typedef void (*lynx3d_line_func)(struct lynx3d_context *, lynx3dVertex *,
                                 lynx3dVertex *);
typedef void (*lynx3d_point_func)(struct lynx3d_context *, lynx3dVertex *);

struct lynx3d_context {
   struct gl_context glCtx;
   __DRIcontext *driContext;
   struct lynx3d_screen *screen;
   const struct lynx3d_chip *chip;

   /* tnl vertex */
   unsigned vertex_size;	/* dwords */
   struct tnl_attr_map vertex_attrs[VERT_ATTRIB_MAX];
   unsigned vertex_attr_count;
   GLubyte *verts;		/* tnl->clipspace.vertex_buf */
   bool vtx_tex, vtx_ptex;
   GLmatrix ViewportMatrix;

   /* Hardware vertex: FVF groups, Go bits of a draw, coordinate limits */
   uint32_t fvf;
   uint32_t go_base;		/* ALL_GO, two textures */
   unsigned hw_vsize;		/* dwords */
   uint32_t go;
   bool flat;
   float xmax, ymax;		/* validator range of the render target */
   int32_t xmax_bits, ymax_bits, ymin_bits, zmax_bits;	/* as float bit patterns */
   void *tri_params;		/* lynx3d_tp_func of the vertex format */
   void *emit_attr;		/* lynx3d_attr_func of the vertex format */
   float tex_w, tex_h;		/* texels of the base level */
   float texel_off;		/* 0.5 with bilinear filters */
   bool rebase;			/* wrap / mirror: u, v moved by even integers */
   float tex2_w, tex2_h;
   bool rebase2;
   /* Per triangle texture coordinate parameters the sets were sent with */
   float tp_scale;		/* 1/W scale, 0: affine */
   float tp_bu, tp_bv, tp_bu2, tp_bv2;

   /* Vertex sets as the engine holds them after the last packet */
   const lynx3dVertex *hwset[3];
   unsigned hwset_gen;		/* == gen: loaded in this submission */
   unsigned gen;		/* submission counter */

   /* Screen space clipping (scissor, viewport beyond the target) */
   bool clip_tris;
   bool clip_empty;
   float clip_x0, clip_y0, clip_x1, clip_y1;
   lynx3dVertex *clip_verts;
   unsigned clip_verts_size;

   GLenum render_primitive;
   GLenum reduced_primitive;
   GLuint NewGLState;
   GLuint Fallback;
   GLuint RenderIndex;
   GLuint dirty;		/* LYNX3D_UPLOAD_* */

   void (*sw_render_start)(struct gl_context *ctx);	/* swrast_setup's */
   lynx3d_point_func draw_point;
   lynx3d_line_func draw_line;
   lynx3d_tri_func draw_tri;

   /* Draw command (CMD1 [2:0]) in the engine and per primitive class */
   uint32_t hw_draw, tri_cmd;
   bool line_aa, hw_line_on, hw_point_on;
   unsigned point_gen;		/* == gen: the sets hold points */

   bool cull_pos, cull_neg;	/* culled by the sign of the y down window area */
   float line_width, point_size;
   bool strips;			/* lynx3d_strips */

   /* Register state of the next primitives */
   uint32_t tex_blend;		/* DPRC8 */
   uint32_t cmd0, cmd1, cmd2;
   uint32_t alpha_ref;		/* DPR9C */
   uint32_t fog_color;		/* DPREC */
   uint32_t cmd2_pulse;		/* one cycle bits of the next CMD2 write */
   uint32_t ckey_mask;		/* DPRA8 */
   uint32_t z_init;		/* DPR94 */
   bool palette_on;		/* CI8 texture bound */
   bool lut_on;			/* DPR300 holds palette[] */
   uint32_t palette[LYNX3D_PALETTE_DWORDS];	/* CI8 palette or fog table */
   bool fog_table;
   uint32_t clip0, clip1;	/* DPRAC, DPRB0 */
   bool alpha_blend_test;	/* 0820: alpha test approximated by blending */

   /* Texture 1 (lynx3d_tex.c): CMD0 / CMD2 fields, blend, morph alpha */
   struct lynx3d_tex_obj *tex, *tex2;
   uint32_t tex_cmd0, tex_cmd2, tex2_blend;
   uint8_t morph;

   /* Current render target */
   struct lynx3d_renderbuffer *draw_rb;
   struct lynx3d_renderbuffer *depth_rb;
   bool front_buffer_dirty;

   struct lynx3d_cmdbuf cmdbuf;

   /*
    * Texture upload DMA: staging bos (system domain) used round robin, each
    * reusable once the submission that read it completed
    */
   struct lynx3d_staging {
      struct lynx3d_bo *bo;
      uint8_t *map;
      uint32_t used;
      uint64_t seqno;		/* of the last submission reading it */
      bool in_batch;		/* read by the open submission */
   } *staging;
   unsigned nr_staging, cur_staging;
   unsigned stream_limit;	/* dwords of one submission */
   uint32_t *scratch;		/* vertices without a render target */
   unsigned scratch_size;

   /* Fences of the last submission and the last two frames */
   uint64_t last_seqno;
   uint64_t frame_seqno[2];
   unsigned frame_count;

   driOptionCache optionCache;
   int texture_depth;
};

#define LYNX3D_CONTEXT(ctx)	((struct lynx3d_context *)(ctx))

GLboolean lynx3dCreateContext(gl_api api, const struct gl_config *visual,
                              __DRIcontext *driContextPriv,
                              const struct __DriverContextConfig *ctx_config,
                              unsigned *error, void *sharedContextPrivate);
void lynx3dDestroyContext(__DRIcontext *driContextPriv);
GLboolean lynx3dMakeCurrent(__DRIcontext *driContextPriv,
                            __DRIdrawable *driDrawPriv,
                            __DRIdrawable *driReadPriv);
GLboolean lynx3dUnbindContext(__DRIcontext *driContextPriv);

extern int LYNX3D_DEBUG;

#define DEBUG_FALLBACKS		0x01
#define DEBUG_IOCTL		0x02
#define DEBUG_DRI		0x04
#define DEBUG_DUMP		0x08

#define LYNX3D_PACK8888(a, r, g, b) \
   (((uint32_t) (a) << 24) | ((uint32_t) (r) << 16) | ((g) << 8) | (b))
#define LYNX3D_PACK565(r, g, b) \
   ((((r) & 0xf8) << 8) | (((g) & 0xfc) << 3) | (((b) & 0xf8) >> 3))

#endif
