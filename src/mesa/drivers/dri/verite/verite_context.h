/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright 2026 René Rebe <rene@exactco.de>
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

#ifndef __VERITE_CONTEXT_H__
#define __VERITE_CONTEXT_H__

#include <stdint.h>
#include "dri_util.h"
#include "drm-uapi/verite_drm.h"

#include "main/mtypes.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "util/u_endian.h"
#include "util/u_math.h"
#include "util/xmlconfig.h"
#include "swrast/s_context.h"
#include "tnl/t_vertex.h"

#include "verite_reg.h"
#include "verite_bo.h"
#include "verite_cmdbuf.h"

struct verite_context;
typedef struct verite_context veriteContextRec;
typedef struct verite_context *veriteContextPtr;

#include "verite_screen.h"

/* Driver state to be recomputed */
#define VERITE_NEW_ALPHA	0x0001	/* blend, alpha test, logic op, masks */
#define VERITE_NEW_DEPTH	0x0002
#define VERITE_NEW_FOG		0x0004
#define VERITE_NEW_CLIP		0x0008
#define VERITE_NEW_CULL		0x0010
#define VERITE_NEW_WINDOW	0x0020
#define VERITE_NEW_TEXTURE	0x0040
#define VERITE_NEW_CONTEXT	0x0080	/* lighting, programs, colour sum */
#define VERITE_NEW_ALL		0x00ff

/* Software fallbacks */
#define VERITE_FALLBACK_TEXTURE		0x0001
#define VERITE_FALLBACK_DRAW_BUFFER	0x0002
#define VERITE_FALLBACK_RENDER_MODE	0x0004
#define VERITE_FALLBACK_BLEND_FUNC	0x0008
#define VERITE_FALLBACK_ALPHA_TEST	0x0010
#define VERITE_FALLBACK_SPECULAR	0x0020
#define VERITE_FALLBACK_PROGRAM		0x0040
#define VERITE_FALLBACK_DISABLE		0x0080

/* State to be emitted ahead of the next primitive packet */
#define VERITE_UPLOAD_CONTEXT		0x0001
#define VERITE_UPLOAD_TEXTURE		0x0002
#define VERITE_UPLOAD_SCISSOR		0x0004
#define VERITE_UPLOAD_ALL		0x0007

/* Vertices as built by t_vertex: X Y Z W (W = 1/w), colour R G B A and
 * specular R G B plus fog factor as bytes, U V and the projective Q;
 * the packets take a subset as floats
 */
#define VERITE_VTX_X		0
#define VERITE_VTX_Y		1
#define VERITE_VTX_Z		2
#define VERITE_VTX_W		3
#define VERITE_VTX_C		4
#define VERITE_VTX_S		5
#define VERITE_VTX_U		6
#define VERITE_VTX_V		7
#define VERITE_VTX_Q		8
#define VERITE_VTX_DWORDS	9

/* Byte of the fog factor in the specular dword */
#define VERITE_VTX_FOG_BYTE	3

union verite_vertex_t {
   GLfloat f[VERITE_VTX_DWORDS];
   GLuint ui[VERITE_VTX_DWORDS];
   GLubyte ub4[VERITE_VTX_DWORDS][4];
};

typedef union verite_vertex_t veriteVertex, *veriteVertexPtr;

typedef void (*verite_tri_func)( veriteContextPtr,
				 veriteVertex *,
				 veriteVertex *,
				 veriteVertex * );

typedef void (*verite_line_func)( veriteContextPtr,
				  veriteVertex *,
				  veriteVertex * );

typedef void (*verite_point_func)( veriteContextPtr,
				   veriteVertex * );

/* Packet vertex contents beyond the format, see verite_emit_vertex */
#define VERITE_EMIT_ALPHA	0x0001	/* R A G B instead of R G B */
#define VERITE_EMIT_FOG		0x0002
#define VERITE_EMIT_Z		0x0004
#define VERITE_EMIT_UV		0x0008
#define VERITE_EMIT_PROJ	0x0010	/* U V Q from s/q, t/q, q/w */
#define VERITE_EMIT_WHITE	0x0020	/* RGB forced to 255 */
#define VERITE_EMIT_OPAQUE	0x0040	/* alpha forced to 255 */
#define VERITE_EMIT_SPEC	0x0080	/* specular added to the colour */

/* Pixel engine state, see drm_verite_pkt_context */
typedef struct {
   GLuint dst_mode;
   GLuint pmask;
   GLuint fog_color;
   GLuint alpha_thres;
   GLuint fg_color;
} verite_context_regs_t;

/* One level of the texture in a buffer object, in the hardware format */
struct verite_texture_object {
   struct gl_texture_object base;

   /* The buffer object holds the levels firstLevel..lastLevel (one level
    * without mipmap filtering); the engine samples one level at a time,
    * selected per primitive
    */
   struct verite_bo *bo;
   GLint firstLevel;
   GLint lastLevel;
   GLint level;			/* level currently selected for the engine */
   GLuint levelOffset[MAX_TEXTURE_LEVELS];	/* bytes into the bo */
   GLuint levelPitch[MAX_TEXTURE_LEVELS];	/* encodable pitch, bytes */
   GLuint hwFormat;		/* VERITE_FMT_* */
   GLuint cpp;			/* bytes per texel */
   GLuint size;			/* bytes of all resident levels */
   GLboolean direct;		/* Mesa format equals the hardware format */
   GLboolean dirty;		/* system memory images changed */
   GLboolean stale;		/* buffer object changed by the engine */

   GLuint src_mode;		/* SrcMode filter and clamp bits */
};

typedef struct verite_texture_object veriteTexObj, *veriteTexObjPtr;

static inline veriteTexObjPtr
verite_tex_obj( struct gl_texture_object *tObj )
{
   return (veriteTexObjPtr) tObj;
}

/* ClassID of the window system renderbuffers of the engine */
#define VERITE_RB_CLASS		0x76657262	/* "verb" */

struct verite_renderbuffer {
   struct swrast_renderbuffer base;

   struct verite_bo *bo;
   unsigned int cpp;
   unsigned int pitch;		/* bytes */
   unsigned int offset;		/* into the buffer object */
   __DRIdrawable *dPriv;

   /* Byte order conversion staging of a mapping, see verite_swap.h */
   GLubyte *map_buffer;
   GLbitfield map_mode;
   GLuint map_row, map_rows;
};

struct verite_framebuffer {
   struct gl_framebuffer base;
   struct verite_renderbuffer *color_rb[2];
   struct verite_renderbuffer *depth_rb;
};

static inline struct verite_renderbuffer *
verite_renderbuffer( struct gl_renderbuffer *rb )
{
   return (struct verite_renderbuffer *) rb;
}

struct verite_context {
   struct gl_context glCtx;
   __DRIcontext *driContext;	/* DRI context */
   veriteScreenPtr veriteScreen;	/* Screen private DRI data */

   /* Driver and hardware state management
    */
   GLuint new_state;
   GLuint dirty;		/* Hardware state to be emitted */
   verite_context_regs_t setup;
   GLuint src_mode;		/* SrcMode of the bound texture */
   GLboolean need_alpha;	/* source alpha read by blend or alpha test */

   GLuint NewGLState;
   GLuint Fallback;
   GLuint RenderIndex;
   GLmatrix ViewportMatrix;
   GLuint vertex_size;		/* dwords */
   GLubyte *verts;
   struct tnl_attr_map vertex_attrs[VERT_ATTRIB_MAX];
   GLuint vertex_attr_count;

   GLuint vtx_fmt;		/* microcode vertex format 1 ... 24 */
   GLuint vtx_words;		/* dwords of one packet vertex */
   GLuint emit;			/* VERITE_EMIT_* */
   GLuint emit_tex;		/* texture flags of the bound texture */

   GLuint cpp;			/* bytes per pixel of the visual */

   veriteTexObjPtr CurrentTexObj;

   /* Per primitive mipmap level selection (no LOD unit): the level is
    * picked from the texel to pixel area ratio and switched with a
    * texture state packet between primitives
    */
   GLboolean tex_mip;		/* a mipmap minification filter is active */
   GLfloat tex_base_w;		/* base level size in texels */
   GLfloat tex_base_h;
   GLfloat tex_min_lod;		/* sampler lod clamps */
   GLfloat tex_max_lod;
   GLuint tex_min_linear;	/* SrcFilter bit when minifying */
   GLuint tex_mag_linear;	/* SrcFilter bit when magnifying */

   /* Fallback rasterization functions
    */
   verite_point_func draw_point;
   verite_line_func draw_line;
   verite_tri_func draw_tri;

   /* Host culling: bit 0 front facing, bit 1 back facing triangles */
   GLuint cull_mask;
   GLuint front_bit;		/* GL front face is clockwise in window space */

   /* Open primitive packet in the command buffer */
   unsigned prim_hdr;		/* dword index of its header, ~0 without */

   GLenum render_primitive;
   GLuint hw_primitive;

   /* Current render target and scissor
    */
   struct verite_renderbuffer *draw_rb;
   struct verite_renderbuffer *depth_rb;
   struct drm_verite_pkt_scissor scissor;
   GLboolean front_buffer_dirty;

   struct verite_cmdbuf cmdbuf;

   /* Referenced by every submission to wait for all rendering, and
    * alternating per-frame buffers to throttle the command queue
    */
   struct verite_bo *sync_bo;
   struct verite_bo *throttle_bo[2];
   unsigned frame;

   /* Configuration cache
    */
   driOptionCache optionCache;
};

#define VERITE_CONTEXT(ctx)		((veriteContextPtr)(ctx))

struct __DriverContextConfig;

GLboolean veriteCreateContext( gl_api api,
			       const struct gl_config *glVisual,
			       __DRIcontext *driContextPriv,
			       const struct __DriverContextConfig *ctx_config,
			       unsigned *error,
			       void *sharedContextPrivate );
void veriteDestroyContext( __DRIcontext *driContextPriv );
GLboolean veriteMakeCurrent( __DRIcontext *driContextPriv,
			     __DRIdrawable *driDrawPriv,
			     __DRIdrawable *driReadPriv );
GLboolean veriteUnbindContext( __DRIcontext *driContextPriv );

/* ================================================================
 * Debugging:
 */

#define DO_DEBUG		1

#if DO_DEBUG
extern int VERITE_DEBUG;
#else
#define VERITE_DEBUG		0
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
#endif /* __VERITE_CONTEXT_H__ */
