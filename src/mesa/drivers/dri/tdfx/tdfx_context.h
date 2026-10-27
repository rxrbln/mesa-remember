/* -*- mode: c; c-basic-offset: 3 -*-
 *
 * Copyright 2000 VA Linux Systems Inc., Fremont, California.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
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
 * VA LINUX SYSTEMS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF
 * OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/*
 * New fixes:
 *	Daniel Borca <dborca@users.sourceforge.net>, 19 Jul 2004
 *
 * Original rewrite:
 *	Gareth Hughes <gareth@valinux.com>, 29 Sep - 1 Oct 2000
 *
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *
 */

#ifndef __TDFX_CONTEXT_H__
#define __TDFX_CONTEXT_H__

#include <stdbool.h>
#include "dri_util.h"
#include "main/glheader.h"
#include "main/macros.h"
#include "main/mtypes.h"
#include "swrast/s_context.h"
#include "util/xmlconfig.h"
#include "util/driconf.h"

#include "tdfx_bo.h"
#include "tdfx_cmdbuf.h"
#include "tdfx_hw.h"
#include "tdfx_screen.h"

/* Flags for fxMesa->new_state
 */
#define TDFX_NEW_COLOR		0x0001
#define TDFX_NEW_ALPHA		0x0002
#define TDFX_NEW_DEPTH		0x0004
#define TDFX_NEW_FOG		0x0008
#define TDFX_NEW_STENCIL	0x0010
#define TDFX_NEW_CLIP		0x0020
#define TDFX_NEW_VIEWPORT	0x0040
#define TDFX_NEW_CULL		0x0080
#define TDFX_NEW_TEXTURE	0x0200
#define TDFX_NEW_CONTEXT	0x0400
#define TDFX_NEW_RENDER         0x1000
#define TDFX_NEW_STIPPLE	0x2000


/* Flags for software fallback cases */
/* See correponding strings in tdfx_tris.c */
#define TDFX_FALLBACK_TEXTURE_MAP	0x0001
#define TDFX_FALLBACK_DRAW_BUFFER	0x0002
#define TDFX_FALLBACK_SPECULAR		0x0004
#define TDFX_FALLBACK_STENCIL		0x0008
#define TDFX_FALLBACK_RENDER_MODE	0x0010
#define TDFX_FALLBACK_LOGICOP		0x0020
#define TDFX_FALLBACK_TEXTURE_ENV	0x0040
#define TDFX_FALLBACK_TEXTURE_BORDER	0x0080
#define TDFX_FALLBACK_COLORMASK		0x0100
#define TDFX_FALLBACK_BLEND		0x0200
#define TDFX_FALLBACK_LINE_STIPPLE	0x0400
#define TDFX_FALLBACK_DISABLE		0x0800

/*
 * Subpixel offsets to adjust Mesa's (true) window coordinates to
 * hardware coordinates.  We need these to ensure precise rasterization.
 * Otherwise, we'll fail a bunch of conformance tests.
 */
#define TRI_X_OFFSET    ( 0.0F)
#define TRI_Y_OFFSET    ( 0.0F)
#define LINE_X_OFFSET   ( 0.0F)
#define LINE_Y_OFFSET   ( 0.125F)
#define PNT_X_OFFSET    ( 0.375F)
#define PNT_Y_OFFSET    ( 0.375F)

#define TDFX_IS_BANSHEE( fxMesa ) \
		( fxMesa->fxScreen->chip == TDFX_CHIP_BANSHEE )
#define TDFX_IS_VOODOO3( fxMesa ) \
		( fxMesa->fxScreen->chip == TDFX_CHIP_VOODOO3 )
#define TDFX_IS_NAPALM( fxMesa ) \
		( fxMesa->fxScreen->chip == TDFX_CHIP_VSA100 )
#define TDFX_IS_CVG( fxMesa ) \
		( fxMesa->fxScreen->chip == TDFX_CHIP_VOODOO2 )


typedef struct tdfx_context tdfxContextRec;
typedef struct tdfx_context *tdfxContextPtr;


typedef struct {
   GLuint swapBuffer;
   GLuint reqTexUpload;
   GLuint texUpload;
   GLuint memTexUpload;
   GLuint texSwaps;
} tdfxStats;


#define TDFX_NUM_TMU		2

/*
 * Texture object, all mipmap levels are stored in one buffer object in
 * the layout the texture units address relative to the 256 level.
 */
typedef struct tdfxTexInfo_t
{
   struct gl_texture_object base;

   struct tdfx_bo *bo;
   int32_t tex_base;		/* texBaseAddr offset into bo */
   GLuint size;			/* bytes of all levels */
   GLboolean dirty;		/* images changed since the upload */

   /* hardware description of the levels in use */
   GLint format;		/* SST_TEXFMT_* */
   GLint largeLog2, smallLog2;	/* log2 of the wider side */
   GLint aspect;		/* log2 of width / height, -3 ... 3 */
   GLint minLevel, maxLevel;
   GLboolean mipmap;
   GLboolean lodBlend;		/* *_MIPMAP_LINEAR: trilinear or LOD dither */
   GLuint mode;			/* textureMode filter and clamp bits */
   GLuint lod;			/* tLOD mirror bits */
   GLfloat sScale, tScale;	/* texcoord scale factor */

   /* Voodoo2: one copy in the memory of each TMU sampling the texture */
   struct tdfx_bo *tmu_bo[TDFX_NUM_TMU];
   GLboolean tmu_stale[TDFX_NUM_TMU];
   struct list_head tmu_link[TDFX_NUM_TMU];
   /* Voodoo2: image rows written since the upload, per level, y0 >= y1 none */
   GLboolean subDirty;
   GLint dirtyY0[MAX_TEXTURE_LEVELS], dirtyY1[MAX_TEXTURE_LEVELS];
}
tdfxTexInfo;

#define TDFX_TEXTURE_DATA(mesaObj) ((tdfxTexInfo *)(mesaObj))


/* GL state the fog table was built for */
struct tdfx_fog_key {
   GLboolean valid;
   GLboolean table;			/* per pixel by w, else vertex factors */
   GLenum mode;
   GLfloat density, start, end, scale;
};

/*
 * Hardware vertex, the packet 3 data of one vertex (spec 12.1.6): X, Y,
 * packed color and Z, followed by the parameters of the vertex format.
 */
typedef struct tdfx_vertex {
   GLfloat x, y;
   GLuint argb;				/* A8R8G8B8 */
   GLfloat z;
   GLfloat data[];			/* Wb, W0, S0, T0, W1, S1, T1 */
} tdfxVertex, *tdfxVertexPtr;

#define TDFX_VTX_MAX_DW		12	/* 11 hardware dwords and 1/w */

#define TDFX_PACK_ARGB(r, g, b, a) \
   (((GLuint) (a) << 24) | ((GLuint) (r) << 16) | ((GLuint) (g) << 8) | \
    (GLuint) (b))

/* Layout of the vertices in the vertex buffer, offsets into data[] */
struct tdfx_vertex_format {
   GLuint size;				/* hardware dwords */
   GLuint stride;			/* dwords per vertex, size or size + 1 */
   GLuint pmask;			/* packet 3 parameter mask */
   GLbyte rhw, fog, w0, st0, w1, st1;	/* -1 if absent */
};

/* Window system buffer, color or depth */
struct tdfx_renderbuffer {
   struct swrast_renderbuffer base;
   struct tdfx_bo *bo;
   GLuint pitch;			/* bytes */
   GLuint cpp;
   __DRIdrawable *dPriv;
   GLint cvg_buffer;			/* Voodoo2: TDFX_CVG_*, -1 if none */

   /* destination alpha planes of a 565 buffer, shared by front and back */
   struct tdfx_renderbuffer *alpha_rb;
   /* converted copy while mapped, see tdfx_swap.h */
   GLubyte *map_buffer;
   GLbitfield map_mode;
   GLuint map_row, map_rows;
   GLuint map_x, map_w;
};

struct tdfx_framebuffer {
   struct gl_framebuffer base;
   struct tdfx_renderbuffer *color_rb[2];	/* front, back */
   struct tdfx_renderbuffer *depth_rb;
   struct tdfx_renderbuffer *alpha_rb;
};

static inline struct tdfx_renderbuffer *
tdfx_renderbuffer(struct gl_renderbuffer *rb)
{
   return (struct tdfx_renderbuffer *) rb;
}


typedef void (*tdfx_tri_func)( tdfxContextPtr, tdfxVertex *, tdfxVertex *,
			       tdfxVertex * );
typedef void (*tdfx_line_func)( tdfxContextPtr, tdfxVertex *, tdfxVertex * );
typedef void (*tdfx_point_func)( tdfxContextPtr, tdfxVertex * );

struct tdfx_context {
   /* the core Mesa context, first so the context pointers convert */
   struct gl_context glCtx;

   GLuint new_gl_state;
   GLuint new_state;

   /* GL texture unit providing the coordinates of ST0 and ST1 */
   GLuint tmu_source[TDFX_NUM_TMU];
   /* FBI state parts combined into one register */
   GLuint fogBits, blendEquationBits;	/* fogMode */
   struct tdfx_fog_key fogKey;
   GLboolean stippleNeeded;		/* the pattern masks pixels */
   GLboolean fogTable;			/* fog per pixel from w, see tdfxUpdateFog */

   /* Fallback rasterization functions
    */
   tdfx_point_func draw_point;
   tdfx_line_func draw_line;
   tdfx_tri_func draw_triangle;

   /* Hardware vertices, vtx.stride dwords each */
   struct tdfx_vertex_format vtx;
   GLuint *verts;

   GLfloat hw_viewport[16];

   GLuint SetupIndex;
   GLuint SetupNewInputs;
   GLuint RenderIndex;
   GLuint Fallback;
   GLenum render_primitive;	/* what GL thinks */
   GLenum raster_primitive;	/* what the hardware thinks */

   GLfloat sScale0, tScale0;
   GLfloat sScale1, tScale1;


   GLboolean haveTwoTMUs;      /* True if we have 2 tmu's  */
   GLboolean haveHwAlpha;
   GLboolean haveHwStencil;
   GLboolean haveHwStipple;
   GLboolean texEnvApprox;	/* texenv_approx driconf option */
   GLboolean texLodBlend;	/* texture_lod_blend driconf option */
   GLboolean depthWBuffer;	/* depth_wbuffer driconf option */

   char rendererString[100];

   __DRIcontext *driContext;
   tdfxScreenPrivate *fxScreen;

   /* draw buffer size, buffers are stored top to bottom */
   int width, height;

   /* bound window system buffers */
   struct tdfx_renderbuffer *draw_rb;
   struct tdfx_renderbuffer *depth_rb;
   struct tdfx_renderbuffer *alpha_rb;
   GLboolean front_buffer_dirty;
   GLuint cvg_width, cvg_height;	/* Voodoo2: screen of the video mode */

   /* command submission */
   struct tdfx_hw_state hw;
   struct tdfx_cmdbuf cmdbuf;
   struct tdfx_bo *sync_bo;
   struct tdfx_bo *throttle_bo[2];
   unsigned frame;

   tdfxStats stats;

   /* Configuration cache
    */
   driOptionCache optionCache;
};

#define TDFX_CONTEXT(ctx)	((tdfxContextPtr)(ctx))
#define TDFX_VERTEX(fx, e) \
   ((tdfxVertex *) ((fx)->verts + (e) * (fx)->vtx.stride))


extern GLboolean
tdfxCreateContext( gl_api api,
		   const struct gl_config *mesaVis,
                   __DRIcontext *driContextPriv,
                   const struct __DriverContextConfig *ctx_config,
                   unsigned *error,
                   void *sharedContextPrivate );

extern void
tdfxDestroyContext( __DRIcontext *driContextPriv );

extern GLboolean
tdfxUnbindContext( __DRIcontext *driContextPriv );

extern GLboolean
tdfxMakeCurrent( __DRIcontext *driContextPriv,
                 __DRIdrawable *driDrawPriv,
                 __DRIdrawable *driReadPriv );

extern void
tdfx_update_renderbuffers( __DRIcontext *context, __DRIdrawable *drawable );

extern void
tdfxPrepareRender( tdfxContextPtr fxMesa );

#define DO_DEBUG		1
#if DO_DEBUG
extern int TDFX_DEBUG;
#else
#define TDFX_DEBUG		0
#endif

#define DEBUG_ALWAYS_SYNC	0x01
#define DEBUG_VERBOSE_API	0x02
#define DEBUG_VERBOSE_DRI	0x04
#define DEBUG_VERBOSE_FALL	0x08
#define DEBUG_VERBOSE_IOCTL	0x10
#define DEBUG_DUMP		0x20	/* streams to TDFX_DUMP_FILE */
#define DEBUG_VERBOSE_TEX	0x40	/* texture uploads */
#define DEBUG_STATS		0x80	/* counters at context destruction */

#endif /* __TDFX_CONTEXT_H__ */
