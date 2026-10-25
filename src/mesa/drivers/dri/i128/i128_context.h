/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * GARETH HUGHES BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *	Leif Delgass <ldelgass@retinalburn.net>
 *	José Fonseca <j_r_fonseca@yahoo.co.uk>
 */

#ifndef __I128_CONTEXT_H__
#define __I128_CONTEXT_H__

#include <stdint.h>
#include "dri_util.h"
#include "drm-uapi/i128_drm.h"

#include "main/mtypes.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "util/u_endian.h"
#include "util/u_math.h"
#include "util/xmlconfig.h"
#include "swrast/s_context.h"
#include "tnl/t_vertex.h"

#include "i128_reg.h"
#include "i128_bo.h"
#include "i128_cmdbuf.h"

struct i128_context;
typedef struct i128_context i128ContextRec;
typedef struct i128_context *i128ContextPtr;

#include "i128_screen.h"

/* Flags for what context state needs to be updated:
 */
#define I128_NEW_ALPHA		0x0001
#define I128_NEW_DEPTH		0x0002
#define I128_NEW_FOG		0x0004
#define I128_NEW_CLIP		0x0008
#define I128_NEW_CULL		0x0010
#define I128_NEW_MASKS		0x0020
#define I128_NEW_WINDOW		0x0080
#define I128_NEW_TEXTURE	0x0100
#define I128_NEW_CONTEXT	0x0200
#define I128_NEW_ALL		0x03ff

/* Flags for software fallback cases:
 */
#define I128_FALLBACK_TEXTURE		0x0001
#define I128_FALLBACK_DRAW_BUFFER	0x0002
#define I128_FALLBACK_READ_BUFFER	0x0004
#define I128_FALLBACK_STENCIL		0x0008
#define I128_FALLBACK_RENDER_MODE	0x0010
#define I128_FALLBACK_COLORMASK		0x0020
#define I128_FALLBACK_BLEND_EQ		0x0040
#define I128_FALLBACK_BLEND_FUNC	0x0080
#define I128_FALLBACK_DISABLE		0x0100

/* State to be (re-)emitted with the next triangle packet:
 */
#define I128_UPLOAD_CONTEXT		0x0001
#define I128_UPLOAD_TEXTURE		0x0002
#define I128_UPLOAD_CLIPRECTS		0x0004
#define I128_UPLOAD_ALL			0x0007

/* Vertices as built by t_vertex: X Y Z W, diffuse BGRA, specular BGR with
 * the fog factor in alpha, U V; the triangle packets take a subset
 */
#define I128_VTX_X	0
#define I128_VTX_Y	1
#define I128_VTX_Z	2
#define I128_VTX_W	3
#define I128_VTX_C	4
#define I128_VTX_S	5
#define I128_VTX_U	6
#define I128_VTX_V	7
#define I128_VTX_DWORDS	8

union i128_vertex_t {
   GLfloat f[I128_VTX_DWORDS];
   GLuint ui[I128_VTX_DWORDS];
   GLubyte ub4[I128_VTX_DWORDS][4];
};

typedef union i128_vertex_t i128Vertex, *i128VertexPtr;

typedef void (*i128_tri_func)( i128ContextPtr,
			       i128Vertex *,
			       i128Vertex *,
			       i128Vertex * );

typedef void (*i128_line_func)( i128ContextPtr,
				i128Vertex *,
				i128Vertex * );

typedef void (*i128_point_func)( i128ContextPtr,
				 i128Vertex * );

/* 3D state, see drm_i128_pkt_context */
typedef struct {
   GLuint ctrl_3d;
   GLuint acntrl;
   GLuint alpha;
   GLuint fog_color;
   GLuint rop;
} i128_context_regs_t;

/* The base level, or the mipmap chain from it, each level with the pitch
 * the engine derives from level 0, in one buffer object per texture.
 */
struct i128_texture_object {
   struct gl_texture_object base;

   struct i128_bo *bo;
   GLuint totalSize;
   GLboolean dirty;		/* system memory image changed */
   GLuint levels;		/* levels stored in the buffer object */
   GLuint levelOffset[I128_TEX_MAX_LEVELS];
   GLuint pitch;		/* bytes of level 0 */

   GLint widthLog2;
   GLint heightLog2;

   GLboolean hasAlpha;
   GLuint textureFormat;	/* I128_TEXFMT_* */

   GLuint filter;		/* TEX_CNTRL NMG and NMN */
   GLuint clamp;		/* TEX_CNTRL TCU, TCV and CCS */
   GLuint border;		/* TEX_BORDER, packed ARGB */
   GLboolean MipMin;		/* minification selects mipmap levels */
   GLboolean MipLinear;		/* and blends two of them */
   GLboolean mixedClamp;	/* edge and border clamps, one CCS bit */
};

typedef struct i128_texture_object i128TexObj, *i128TexObjPtr;

static inline i128TexObjPtr
i128_tex_obj( struct gl_texture_object *tObj )
{
   return (i128TexObjPtr) tObj;
}

struct i128_renderbuffer {
   struct swrast_renderbuffer base;

   struct i128_bo *bo;
   unsigned int cpp;
   unsigned int pitch;		/* bytes */
   unsigned int offset;		/* into the buffer object, page flip images */
   __DRIdrawable *dPriv;

   /* Byte order conversion staging of a mapping, see i128_swap.h */
   GLubyte *map_buffer;
   GLbitfield map_mode;
   GLuint map_row, map_rows;
};

struct i128_framebuffer {
   struct gl_framebuffer base;
   struct i128_renderbuffer *color_rb[2];
   struct i128_renderbuffer *depth_rb;
};

static inline struct i128_renderbuffer *
i128_renderbuffer( struct gl_renderbuffer *rb )
{
   return (struct i128_renderbuffer *) rb;
}

struct i128_context {
   struct gl_context glCtx;
   __DRIcontext *driContext;	/* DRI context */
   i128ScreenPtr i128Screen;	/* Screen private DRI data */

   /* Driver and hardware state management
    */
   GLuint new_state;
   GLuint dirty;		/* Hardware state to be updated */
   i128_context_regs_t setup;
   GLuint tex_cntl;		/* TEX_CNTRL user bits of the bound texture */

   GLuint NewGLState;
   GLuint Fallback;
   GLuint RenderIndex;
   GLmatrix ViewportMatrix;
   GLuint vertex_size;		/* dwords */
   GLubyte *verts;
   GLbitfield64 tnl_index_bitset;
   struct tnl_attr_map vertex_attrs[VERT_ATTRIB_MAX];
   GLuint vertex_attr_count;
   GLuint tri_fmt;		/* I128_TRI_* of the vertex components needed */

   GLuint cpp;			/* bytes per pixel of the visual */

   /* Texture object bookkeeping
    */
   i128TexObjPtr CurrentTexObj;
   GLfloat uv_bias[2];		/* half a texel of the base level, U and V */
   GLint uv_log2[2];		/* base level size, U and V */
   GLint uv_max_level;		/* last level the engine may select, 0 without mipmaps */
   GLboolean uv_mip_linear;	/* level from floor instead of round of the LOD */

   /* Fallback rasterization functions
    */
   i128_point_func draw_point;
   i128_line_func draw_line;
   i128_tri_func draw_tri;

   /* glCullFace(GL_FRONT_AND_BACK): no polygon is drawn */
   GLboolean cull_all;

   /* Open triangle packet in the command buffer */
   unsigned tri_hdr;		/* dword index of its header, ~0 without */

   GLenum render_primitive;
   GLuint hw_primitive;

   /* Current render target and scissor
    */
   struct i128_renderbuffer *draw_rb;
   struct i128_renderbuffer *depth_rb;
   struct drm_i128_pkt_clip clip;
   GLboolean front_buffer_dirty;

   struct i128_cmdbuf cmdbuf;

   /* Referenced by every submission to wait for all rendering, and
    * alternating per-frame buffers to throttle the command queue
    */
   struct i128_bo *sync_bo;
   struct i128_bo *throttle_bo[2];
   unsigned frame;

   /* Configuration cache
    */
   driOptionCache optionCache;
};

#define I128_CONTEXT(ctx)		((i128ContextPtr)(ctx))

struct __DriverContextConfig;

GLboolean i128CreateContext( gl_api api,
			     const struct gl_config *glVisual,
			     __DRIcontext *driContextPriv,
			     const struct __DriverContextConfig *ctx_config,
			     unsigned *error,
			     void *sharedContextPrivate );
void i128DestroyContext( __DRIcontext *driContextPriv );
GLboolean i128MakeCurrent( __DRIcontext *driContextPriv,
			   __DRIdrawable *driDrawPriv,
			   __DRIdrawable *driReadPriv );
GLboolean i128UnbindContext( __DRIcontext *driContextPriv );

/* ================================================================
 * Debugging:
 */

#define DO_DEBUG		1

#if DO_DEBUG
extern int I128_DEBUG;
#else
#define I128_DEBUG		0
#endif

#define DEBUG_ALWAYS_SYNC	0x001
#define DEBUG_VERBOSE_API	0x002
#define DEBUG_VERBOSE_MSG	0x004
#define DEBUG_VERBOSE_DRI	0x010
#define DEBUG_VERBOSE_IOCTL	0x020
#define DEBUG_VERBOSE_PRIMS	0x040
#define DEBUG_NOWAIT		0x100
#define DEBUG_VERBOSE_FALLBACK	0x200
#define DEBUG_DUMP_CMDS		0x400
#endif /* __I128_CONTEXT_H__ */
