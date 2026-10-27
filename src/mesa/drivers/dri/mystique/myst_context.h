/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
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
 * \file myst_context.h
 * Context of the Matrox Mystique (MGA-1064SG) and Millennium II (MGA-2164W)
 * DRI2 driver: Mesa software T&L, triangles set up on the CPU as two
 * trapezoids of the drawing engine (no WARP setup engine) and submitted as
 * MGA_PKT_DRAW register blocks through the mga kernel driver.
 */

#ifndef MYST_CONTEXT_H
#define MYST_CONTEXT_H

#include <stdint.h>
#include "dri_util.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "math/m_matrix.h"
#include "tnl/t_vertex.h"
#include "swrast/s_context.h"
#include "util/xmlconfig.h"

#include "drm-uapi/mga_drm.h"
#include "myst_bo.h"
#include "myst_cmdbuf.h"

#define DRI_CONF_TEXTURE_DEPTH_FB       0
#define DRI_CONF_TEXTURE_DEPTH_32       1
#define DRI_CONF_TEXTURE_DEPTH_16       2
#define DRI_CONF_TEXTURE_DEPTH_FORCE_16 3
#define DRI_CONF_TEXTURE_DEPTH(def) \
   DRI_CONF_OPT_E(texture_depth, def, 0, 3, \
                  "Texture color depth", \
                  DRI_CONF_ENUM(0, "Prefer frame buffer color depth") \
                  DRI_CONF_ENUM(1, "Prefer 32 bits per texel") \
                  DRI_CONF_ENUM(2, "Prefer 16 bits per texel") \
                  DRI_CONF_ENUM(3, "Force 16 bits per texel"))

#define DRI_CONF_ALPHA_STIPPLE(def) \
   DRI_CONF_OPT_B(alpha_stipple, def, \
                  "Alpha blending as screen door transparency (approximate, fast)")

#define DRI_CONF_BLEND_STIPPLE(def) \
   DRI_CONF_OPT_B(blend_stipple, def, \
                  "Additive, 2x modulating and lightmap blending as screen door transparency (approximate, fast)")

#define DRI_CONF_NO_RAST(def) \
   DRI_CONF_OPT_B(no_rast, def, "Disable 3D acceleration")

/* Reasons to rasterize with swrast, see myst_tris.c for the names */
#define MYST_FALLBACK_TEXTURE		0x1
#define MYST_FALLBACK_DRAW_BUFFER	0x2
#define MYST_FALLBACK_BLEND		0x4
#define MYST_FALLBACK_RENDERMODE	0x8
#define MYST_FALLBACK_ALPHA_TEST	0x10
#define MYST_FALLBACK_LOGICOP		0x20
#define MYST_FALLBACK_FOG		0x40
#define MYST_FALLBACK_STENCIL		0x80
#define MYST_FALLBACK_DISABLE		0x100
#define MYST_FALLBACK_SPECULAR		0x200

/* State packets to emit with the next draw packet */
#define MYST_UPLOAD_CONTEXT		0x1
#define MYST_UPLOAD_TEX			0x2
#define MYST_UPLOAD_CLIP		0x4
#define MYST_UPLOAD_ALL			(MYST_UPLOAD_CONTEXT | MYST_UPLOAD_TEX | \
					 MYST_UPLOAD_CLIP)

/* Alpha test and blending, see mystUpdateAlpha */
#define MYST_ALPHA_OFF			0
#define MYST_ALPHA_TEST			1	/* GL alpha test */
#define MYST_ALPHA_BLEND		2	/* SRC_ALPHA, ONE_MINUS_SRC_ALPHA */
#define MYST_ALPHA_STIPPLE		3	/* the same as transparency pattern */
#define MYST_ALPHA_ADDITIVE		4	/* ONE or SRC_ALPHA, ONE as pattern */
#define MYST_ALPHA_MOD2X		5	/* DST_COLOR, SRC_COLOR as pattern */
#define MYST_ALPHA_LIGHTMAP		6	/* ZERO, (ONE_MINUS_)SRC_COLOR, black patterns */

/* Key predicate of the keyed texture copy: max(R, G, B) >= ref */
#define MYST_KEY_COLOR			GL_LUMINANCE
/* Key predicate of the keyed texture copy: |max(R, G, B) - 1/2| >= ref */
#define MYST_KEY_CONTRAST		GL_INTENSITY
/* Key planes of a multiplying texture: darkness 1 - L (or L) in eighths,
 * plane n holds bit 2 - n, plane 3 the full darkness, texels black
 */
#define MYST_KEY_LIGHTMAP		GL_SRC_COLOR
#define MYST_KEY_LIGHTMAP_INV		GL_ONE_MINUS_SRC_COLOR
#define MYST_LIGHTMAP_PLANES		4
/* Additive texels drawn: dimmer ones would darken instead of brighten */
#define MYST_ADDITIVE_KEY		0.5f
/* 2x modulating texels drawn: the ones that darken or brighten clearly */
#define MYST_MOD2X_KEY			0.125f

/* Texture pitch 8 << 0..7 texels (TEXCTL tpitch), heights to 2048 */
#define MYST_MAX_TEXTURE_LEVEL		10

/* x y z rhw, RGBA bytes, s t and q of projective texture coordinates; the
 * secondary color takes the place of s for untextured primitives
 */
typedef union {
   struct {
      GLfloat x, y, z, w;
      GLubyte color[4];
      GLfloat s, t, q;
   } v;
   GLfloat f[8];
   GLuint ui[8];
   GLubyte ub4[8][4];
} mystVertex, *mystVertexPtr;

typedef struct myst_context mystContextRec;
typedef struct myst_context *mystContextPtr;

typedef void (*myst_tri_func)( mystContextPtr, mystVertex *, mystVertex *,
			       mystVertex * );
typedef void (*myst_line_func)( mystContextPtr, mystVertex *, mystVertex * );
typedef void (*myst_point_func)( mystContextPtr, mystVertex * );

typedef struct myst_screen_private {
   unsigned chipset;		/* MGA_CARD_TYPE_1064SG or _2164W */
   uint64_t vram_size;
   uint64_t vram_avail;		/* beside the scanout reservation */
   unsigned aperture_swap;	/* byte swap unit of CPU VRAM accesses */

   __DRIscreen *sPriv;
   struct myst_bo_manager bom;
   driOptionCache optionCache;
} mystScreenPrivate;

/* One stored level: 2^log2w x 2^log2h texels, pitch 2^pitch_log2 */
struct myst_tex_level {
   GLuint offset;		/* bytes into the buffer object */
   GLuint log2w, log2h;
   GLuint pitch_log2;		/* >= 3 */
   GLuint width, height;	/* of the image, for the coordinates */
   GLuint key_offset;		/* in key_bo */
};

typedef struct myst_texture_object {
   struct gl_texture_object base;

   /* The levels the filter samples are stored one after the other, the
    * engine samples one level, selected per primitive
    */
   struct myst_bo *bo;
   struct myst_tex_level *levels;
   GLuint allocLevels;		/* entries of levels */
   GLuint numLevels;		/* sampled by the filter */
   GLuint validLevels;		/* uploaded into bo */
   GLuint totalSize;
   GLint firstLevel;
   GLuint texctl;		/* format and wrap bits */
   GLboolean fallback;		/* sampler state not expressible */
   GLboolean dirty;		/* system images changed */
   GLboolean alpha_binary;	/* every texel alpha is 0 or 1 */

   /* ARGB1555 copy whose alpha bit is the alpha test predicate, sampled
    * with the engine's alpha key (TEXCTL strans | tamask, traced)
    */
   struct myst_bo *key_bo;
   GLuint key_size;
   GLenum key_func;
   GLfloat key_ref;
   GLboolean key_valid;
   GLuint key_plane_size;	/* bytes per lightmap key plane */
   GLuint key_plane_mask;	/* lightmap planes with drawn texels */
} mystTextureObject, *mystTextureObjectPtr;

struct myst_renderbuffer {
   struct swrast_renderbuffer base;

   struct myst_bo *bo;
   unsigned int cpp;
   unsigned int pitch;		/* bytes */
   __DRIdrawable *dPriv;

   /* Byte order conversion staging of a mapping, see myst_swap.h */
   GLubyte *map_buffer;
   GLbitfield map_mode;
   GLuint map_row, map_rows;
};

struct myst_framebuffer {
   struct gl_framebuffer base;
   struct myst_renderbuffer *color_rb[2];
   struct myst_renderbuffer *depth_rb;
};

struct myst_context {
   struct gl_context glCtx;
   __DRIcontext *driContext;
   mystScreenPrivate *mystScreen;

   GLuint Fallback;
   GLuint NewGLState;
   GLuint dirty;

   /* Rasterization state */
   GLuint RenderIndex;
   GLenum raster_primitive;
   GLenum render_primitive;

   GLubyte *verts;
   GLuint vertex_size;		/* dwords */
   GLboolean tex_has_q;		/* vertices carry q, see mystSetVertexFormat */
   struct tnl_attr_map vertex_attrs[VERT_ATTRIB_MAX];
   GLuint vertex_attr_count;
   GLmatrix ViewportMatrix;

   myst_point_func draw_point;
   myst_line_func draw_line;
   myst_tri_func draw_tri;

   /* Hardware state latched for the pending trapezoids */
   GLuint maccess;
   GLuint plnwt;
   GLuint dwgctl;		/* of untextured triangles, opcode TRAP */
   GLboolean draw_nothing;	/* depth test GL_NEVER */
   mystTextureObjectPtr CurrentTexObj;
   struct myst_bo *tex_bo;	/* of CurrentTexObj when latched */
   GLuint texctl;		/* of the bound level, tmodulate included */
   GLuint texwidth, texheight;	/* setup values of the bound level */
   GLuint texwidth_trap, texheight_trap;	/* rewritten per trapezoid */
   GLuint tex_offset;
   GLfloat tex_scale_s, tex_scale_t;	/* texcoord to the bound level */
   GLuint tex_cur;		/* index of the bound stored level */
   GLboolean tex_enabled;	/* textured triangles */
   GLboolean tex_key;		/* the alpha keyed copy is bound */
   GLboolean tex_alpha_binary;	/* upload scratch */

   /* Alpha test and blending decided per primitive or by the alpha key */
   GLuint alpha_mode;		/* MYST_ALPHA_* */
   GLenum alpha_func;
   GLubyte alpha_ref;
   GLboolean alpha_tex;		/* fragment alpha from the texture */
   GLboolean alpha_modulate;	/* times the vertex alpha */
   GLboolean alpha_stipple;	/* driconf alpha_stipple */
   GLboolean blend_stipple;	/* driconf blend_stipple */
   GLboolean additive_alpha;	/* additive by SRC_ALPHA, ONE */
   GLuint trans;		/* DWGCTL transparency of the primitive */
   GLboolean alpha_test_key;	/* the stipple key includes the alpha test */
   GLboolean lightmap_inv;	/* ZERO, ONE_MINUS_SRC_COLOR */
   GLint lm_plane;		/* lightmap plane of the pass, -1 none */
   GLint lm_first;		/* first plane of the vertex buffer */
   GLuint logic_dwgctl;		/* constant colored logic op trapezoids, 0 off */
   GLboolean spec_add;		/* secondary color summed into the vertex */

   /* Level selection per primitive with mipmap filters */
   GLboolean tex_lod;
   GLfloat tex_lod_bias, tex_min_lod, tex_max_lod;
   GLfloat tex_lod_thresh;	/* lambda above it minifies */

   struct myst_renderbuffer *draw_rb;
   struct myst_renderbuffer *depth_rb;
   struct drm_mga_pkt_clip clip;
   GLboolean front_buffer_dirty;
   int texture_depth;
   GLuint max_tex_level;	/* log2 of the largest texture */

   /* Texture buffer objects of deleted or reallocated textures, reused
    * once idle: they stay in video memory instead of new objects being
    * filled in system memory and moved
    */
   struct myst_bo **bo_cache;
   GLuint bo_cache_n, bo_cache_max;
   uint64_t bo_cache_bytes;

   /* Register blocks of the next draw packet */
   GLuint *vb;
   GLuint vb_used;		/* dwords, whole blocks */
   GLuint vb_size;		/* dwords */
   GLuint blk;			/* dword index of the open block header */
   GLuint blk_n;		/* registers in the open block, 0 if none */
   GLuint cur_dwgctl;		/* written in this packet, ~0 if none */
   GLuint slope[8];		/* static DR slope registers written in */
   GLuint slope_valid;		/* this packet, bit per entry */

   struct myst_cmdbuf cmdbuf;

   /* Referenced by every submission to wait for all rendering, and
    * alternating per-frame buffers to throttle the command queue
    */
   struct myst_bo *sync_bo;
   struct myst_bo *throttle_bo[2];
   unsigned frame;

   driOptionCache optionCache;
};

#define MYST_CONTEXT(ctx)	((mystContextPtr)(ctx))

static inline struct myst_renderbuffer *
myst_renderbuffer(struct gl_renderbuffer *rb)
{
   return (struct myst_renderbuffer *) rb;
}

static inline mystTextureObjectPtr
myst_tex_obj(struct gl_texture_object *tObj)
{
   return (mystTextureObjectPtr) tObj;
}

static inline GLuint
mystPackColor( GLuint cpp, GLubyte r, GLubyte g, GLubyte b, GLubyte a )
{
   switch (cpp) {
   case 2:
      return PACK_COLOR_565( r, g, b );
   case 4:
      return PACK_COLOR_8888( a, r, g, b );
   default:
      return 0;
   }
}

extern int MYST_DEBUG;

#define DEBUG_VERBOSE_FALLBACK	0x1
#define DEBUG_VERBOSE_IOCTL	0x2
#define DEBUG_VERBOSE_TEXTURE	0x4
#define DEBUG_VERBOSE_DRI	0x8

void mystFallback( struct gl_context *ctx, GLuint bit, GLboolean mode );
#define FALLBACK( ctx, bit, mode ) mystFallback( ctx, bit, mode )

void myst_update_renderbuffers( __DRIcontext *context, __DRIdrawable *drawable );
void mystPrepareRender( mystContextPtr mmesa );
const __DRIextension **__driDriverGetExtensions_mystique(void);

#endif /* MYST_CONTEXT_H */
