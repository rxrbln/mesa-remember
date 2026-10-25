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
 *	Jos�Fonseca <j_r_fonseca@yahoo.co.uk>
 */

#ifndef __MACH64_CONTEXT_H__
#define __MACH64_CONTEXT_H__

#include <stdint.h>
#include "dri_util.h"
#include "drm-uapi/mach64_drm.h"

#include "main/mtypes.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "util/u_endian.h"
#include "util/u_math.h"
#include "util/xmlconfig.h"
#include "swrast/s_context.h"

#include "mach64_reg.h"
#include "mach64_bo.h"
#include "mach64_cmdbuf.h"

struct mach64_context;
typedef struct mach64_context mach64ContextRec;
typedef struct mach64_context *mach64ContextPtr;

#include "mach64_screen.h"

/* Flags for what context state needs to be updated:
 */
#define MACH64_NEW_ALPHA		0x0001
#define MACH64_NEW_DEPTH		0x0002
#define MACH64_NEW_FOG			0x0004
#define MACH64_NEW_CLIP			0x0008
#define MACH64_NEW_CULL			0x0010
#define MACH64_NEW_MASKS		0x0020
#define MACH64_NEW_RENDER_UNUSED	0x0040
#define MACH64_NEW_WINDOW		0x0080
#define MACH64_NEW_TEXTURE		0x0100
#define MACH64_NEW_CONTEXT		0x0200
#define MACH64_NEW_ALL			0x03ff

/* Flags for software fallback cases:
 */
#define MACH64_FALLBACK_TEXTURE		0x0001
#define MACH64_FALLBACK_DRAW_BUFFER	0x0002
#define MACH64_FALLBACK_READ_BUFFER	0x0004
#define MACH64_FALLBACK_STENCIL		0x0008
#define MACH64_FALLBACK_RENDER_MODE	0x0010
#define MACH64_FALLBACK_LOGICOP		0x0020
#define MACH64_FALLBACK_SEP_SPECULAR	0x0040
#define MACH64_FALLBACK_BLEND_EQ	0x0080
#define MACH64_FALLBACK_BLEND_FUNC	0x0100
#define MACH64_FALLBACK_DISABLE		0x0200

/* State to be (re-)emitted with the next vertex packet:
 */
#define MACH64_UPLOAD_CONTEXT		0x0001
#define MACH64_UPLOAD_TEXTURE		0x0002
#define MACH64_UPLOAD_CLIPRECTS		0x0004
#define MACH64_UPLOAD_ALL		0x0007

#define CARD32 GLuint		/* KW: For building in mesa tree */

/* The vertex structures.
 */

/* The size of this union is not of relevence:
 */
union mach64_vertex_t {
   GLfloat f[16];
   GLuint ui[16];
   GLushort us2[16][2];
   GLubyte ub4[16][4];
};

typedef union mach64_vertex_t mach64Vertex, *mach64VertexPtr;

/* Subpixel offsets for window coordinates:
 * These are enough to fix most glean tests except polygonOffset.
 * There are also still some gaps that show in e.g. the tunnel Mesa demo
 * or the lament xscreensaver hack.
 */
#define SUBPIXEL_X	(0.15F)
#define SUBPIXEL_Y	(0.15F)


typedef void (*mach64_tri_func)( mach64ContextPtr,
				   mach64Vertex *,
				   mach64Vertex *,
				   mach64Vertex * );

typedef void (*mach64_line_func)( mach64ContextPtr,
				    mach64Vertex *,
				    mach64Vertex * );

typedef void (*mach64_point_func)( mach64ContextPtr,
				     mach64Vertex * );

/* 3D state, see drm_mach64_pkt_context and drm_mach64_pkt_texture */
typedef struct {
   GLuint z_cntl;
   GLuint alpha_tst_cntl;
   GLuint scale_3d_cntl;
   GLuint setup_cntl;
   GLuint dp_mix;
   GLuint dp_write_mask;
   GLuint dp_fog_clr;
   GLuint tex_cntl;
} mach64_context_regs_t;

/* The base level, or the mipmap chain from it, stored with a pitch of the
 * level width in one buffer object per texture.
 */
struct mach64_texture_object {
   struct gl_texture_object base;

   struct mach64_bo *bo;
   GLuint totalSize;
   GLboolean dirty;		/* system memory image changed */
   GLuint levels;		/* levels stored in the buffer object */
   GLuint levelOffset[MACH64_TEX_MAX_LEVELS];

   GLint widthLog2;
   GLint heightLog2;
   GLint maxLog2;

   GLint hasAlpha;
   GLint textureFormat;

   GLboolean BilinearMin;
   GLboolean BilinearMag;
   GLboolean MipMin;		/* minification selects mipmap levels */
   GLboolean MipLinear;		/* and blends between two of them */
   GLboolean ClampS;
   GLboolean ClampT;
};

typedef struct mach64_texture_object mach64TexObj, *mach64TexObjPtr;

static inline mach64TexObjPtr
mach64_tex_obj( struct gl_texture_object *tObj )
{
   return (mach64TexObjPtr) tObj;
}

struct mach64_renderbuffer {
   struct swrast_renderbuffer base;

   struct mach64_bo *bo;
   unsigned int cpp;
   unsigned int pitch;		/* bytes */
   __DRIdrawable *dPriv;

   /* Byte order conversion staging of a mapping, see mach64_swap.h */
   GLubyte *map_buffer;
   GLbitfield map_mode;
   GLuint map_row, map_rows;
};

struct mach64_framebuffer {
   struct gl_framebuffer base;
   struct mach64_renderbuffer *color_rb[2];
   struct mach64_renderbuffer *depth_rb;
};

static inline struct mach64_renderbuffer *
mach64_renderbuffer( struct gl_renderbuffer *rb )
{
   return (struct mach64_renderbuffer *) rb;
}

struct mach64_context {
   struct gl_context glCtx;
   __DRIcontext *driContext;	/* DRI context */
   mach64ScreenPtr mach64Screen;	/* Screen private DRI data */

   /* Driver and hardware state management
    */
   GLuint new_state;
   GLuint dirty;			/* Hardware state to be updated */
   mach64_context_regs_t setup;

   GLuint NewGLState;
   GLuint Fallback;
   GLuint SetupIndex;
   GLuint SetupNewInputs;
   GLuint RenderIndex;
   GLfloat hw_viewport[16];
   GLfloat depth_scale;
   GLuint vertex_size;
   GLuint vertex_stride_shift;
   GLuint vertex_format;
   GLuint num_verts;
   GLubyte *verts;

   GLuint cpp;				/* bytes per pixel of the visual */

   /* Map GL texture units onto hardware
    */
   GLint multitex;
   GLint tmu_source[2];
   GLint tex_dest[2];

   /* Texture object bookkeeping
    */
   mach64TexObjPtr CurrentTexObj[2];

   /* Fallback rasterization functions
    */
   mach64_point_func draw_point;
   mach64_line_func draw_line;
   mach64_tri_func draw_tri;

   /* Culling by the sign of the window area */
   GLboolean cull_neg_area, cull_pos_area;

   /* Vertex data of the next vertex packet, a little-endian register
    * write stream
    */
   GLuint *vert_buf;
   unsigned vert_total;		/* bytes */
   unsigned vert_used;		/* bytes */

   GLuint hw_primitive;
   GLenum render_primitive;

   /* Current render target and scissor
    */
   struct mach64_renderbuffer *draw_rb;
   struct mach64_renderbuffer *depth_rb;
   struct drm_mach64_pkt_clip clip;
   GLboolean front_buffer_dirty;

   struct mach64_cmdbuf cmdbuf;

   /* Referenced by every submission to wait for all rendering, and
    * alternating per-frame buffers to throttle the command queue
    */
   struct mach64_bo *sync_bo;
   struct mach64_bo *throttle_bo[2];
   unsigned frame;

   /* Configuration cache
    */
   driOptionCache optionCache;
};

#define MACH64_CONTEXT(ctx)		((mach64ContextPtr)(ctx))

struct __DriverContextConfig;

GLboolean mach64CreateContext( gl_api api,
			       const struct gl_config *glVisual,
			       __DRIcontext *driContextPriv,
			       const struct __DriverContextConfig *ctx_config,
			       unsigned *error,
			       void *sharedContextPrivate );
void mach64DestroyContext( __DRIcontext *driContextPriv );
GLboolean mach64MakeCurrent( __DRIcontext *driContextPriv,
			     __DRIdrawable *driDrawPriv,
			     __DRIdrawable *driReadPriv );
GLboolean mach64UnbindContext( __DRIcontext *driContextPriv );


/* ================================================================
 * Byte ordering
 */
/* The vertex data is a little-endian register write stream */
#if UTIL_ARCH_LITTLE_ENDIAN
#define MACH64_LE32( v )	(v)
#else
#define MACH64_LE32( v )	util_bswap32( v )
#endif

#define LE32_IN( x )		MACH64_LE32( *(GLuint *)(x) )
#define LE32_IN_FLOAT( x )	uif( LE32_IN( x ) )
#define LE32_OUT( x, y )	do { *(GLuint *)(x) = MACH64_LE32( y ); } while (0)
#define LE32_OUT_FLOAT( x, y )	LE32_OUT( x, fui( y ) )

/* ================================================================
 * Debugging:
 */

#define DO_DEBUG		1

#if DO_DEBUG
extern int MACH64_DEBUG;
#else
#define MACH64_DEBUG		0
#endif

#define DEBUG_ALWAYS_SYNC	0x001
#define DEBUG_VERBOSE_API	0x002
#define DEBUG_VERBOSE_MSG	0x004
#define DEBUG_VERBOSE_LRU	0x008
#define DEBUG_VERBOSE_DRI	0x010
#define DEBUG_VERBOSE_IOCTL	0x020
#define DEBUG_VERBOSE_PRIMS	0x040
#define DEBUG_VERBOSE_COUNT	0x080
#define DEBUG_NOWAIT		0x100
#define DEBUG_VERBOSE_FALLBACK	0x200
#endif /* __MACH64_CONTEXT_H__ */
