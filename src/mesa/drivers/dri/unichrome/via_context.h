/*
 * Copyright 1998-2003 VIA Technologies, Inc. All Rights Reserved.
 * Copyright 2001-2003 S3 Graphics, Inc. All Rights Reserved.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sub license,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
 * VIA, S3 GRAPHICS, AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */


#ifndef _VIACONTEXT_H
#define _VIACONTEXT_H

#include "dri_util.h"

#include "main/mtypes.h"
#include "swrast/s_context.h"
#include "tnl/t_vertex.h"
#include "util/xmlconfig.h"

#include "drm-uapi/via_drm.h"
#include "via_bo.h"
#include "via_cmdbuf.h"
#include "via_screen.h"

struct via_context;

#define VIA_FALLBACK_TEXTURE           	0x1
#define VIA_FALLBACK_DRAW_BUFFER       	0x2
#define VIA_FALLBACK_READ_BUFFER       	0x4
#define VIA_FALLBACK_COLORMASK         	0x8
#define VIA_FALLBACK_SPECULAR          	0x20
#define VIA_FALLBACK_LOGICOP           	0x40
#define VIA_FALLBACK_RENDERMODE        	0x80
#define VIA_FALLBACK_STENCIL           	0x100
#define VIA_FALLBACK_BLEND_EQ          	0x200
#define VIA_FALLBACK_BLEND_FUNC        	0x400
#define VIA_FALLBACK_USER_DISABLE      	0x800
#define VIA_FALLBACK_PROJ_TEXTURE      	0x1000
#define VIA_FALLBACK_POLY_STIPPLE	0x2000
#define VIA_FALLBACK_SCISSOR		0x4000

/* Raw 3D command run, flushed into the packet stream as one VIA_PKT_HC */
#define VIA_DMA_BUFSIZ                  (32 * 1024)
#define VIA_DMA_HIGHWATER               (VIA_DMA_BUFSIZ - 512)

/* Hardware state not yet in the packet stream */
#define VIA_EMIT_SURFACE		0x1	/* surface, clip and texture images */
#define VIA_EMIT_STATE			0x2	/* attribute registers */


/* Use the templated vertex formats:
 */
#define TAG(x) via##x
#include "tnl_dd/t_dd_vertex.h"
#undef TAG

typedef void (*via_tri_func)(struct via_context *, viaVertex *, viaVertex *,
                             viaVertex *);
typedef void (*via_line_func)(struct via_context *, viaVertex *, viaVertex *);
typedef void (*via_point_func)(struct via_context *, viaVertex *);

/**
 * Window system renderbuffer backed by a buffer object.  Color buffers
 * come from the DRI2 loader, depth buffers are allocated by the driver.
 */
struct via_renderbuffer {
   struct swrast_renderbuffer base;	/* must be first! */
   struct via_bo *bo;
   GLuint pitch;			/* bytes */
   GLuint cpp;
   __DRIdrawable *dPriv;

   /* Converted copy mapped on big-endian hosts */
   GLubyte *map_buffer;
   GLbitfield map_mode;
   GLuint map_row, map_rows;
};

struct via_framebuffer {
   struct gl_framebuffer base;
   struct via_renderbuffer *color_rb[2];	/* front, back */
   struct via_renderbuffer *depth_rb;
};


#define VIA_MAX_TEXLEVELS	VIA_MAX_TEX_LEVELS

struct via_texture_object {
   struct gl_texture_object obj; /* The "parent" object */

   struct via_bo *bo;		/* all levels, uploaded on use */
   GLboolean dirty;		/* system images changed */

   GLuint texFormat;		/* HC_HTXnFM_* */
   GLuint firstLevel, lastLevel;  /* upload tObj->Image[first .. lastLevel] */
   GLuint totalSize;
   struct drm_via_tex_level level[VIA_MAX_TEXLEVELS];
};


struct via_context {
   struct gl_context glCtx;	/* must be first */

   viaScreenPrivate *viaScreen;
   __DRIcontext *driContext;

   GLboolean hasDepth;
   GLboolean hasStencil;
   GLuint    depthBits;
   GLuint    stencilBits;

   GLboolean have_hw_stencil;
   GLuint ClearDepth;
   GLuint depth_clear_mask;
   GLuint stencil_clear_mask;
   GLfloat depth_max;
   GLfloat polygon_offset_scale;	/* depth steps per offset unit */

   /* Raw 3D command run */
   GLubyte *dma;
   GLuint dmaLow;
   GLuint dmaLastPrim;

   /* Packet stream of the next submission */
   struct via_cmdbuf cmdbuf;
   GLuint emitDirty;		/* VIA_EMIT_* */
   GLboolean texDirty;		/* clear the texture cache */

   /* Bit flag to keep track of fallbacks.
    */
   GLuint Fallback;

   /* State for via_tris.c.
    */
   GLuint newState;            /* _NEW_* flags */
   GLuint newRenderState;            /* _NEW_* flags */

   struct tnl_attr_map vertex_attrs[VERT_ATTRIB_MAX];
   GLuint vertex_attr_count;

   GLuint setupIndex;
   GLuint renderIndex;
   GLmatrix ViewportMatrix;
   GLenum renderPrimitive;
   GLenum hwPrimitive;
   GLenum hwShadeModel;
   unsigned char *verts;

   /* Fallback rasterization functions
    */
   via_point_func drawPoint;
   via_line_func drawLine;
   via_tri_func drawTri;

   /* Hardware register
    */
   GLuint regCmdA_End;
   GLuint regCmdB;

   GLuint regEnable;
   GLuint regHFBBMSKL;
   GLuint regHROP;

   GLuint regHZWTMD;
   GLuint regHSTREF;
   GLuint regHSTMD;

   GLuint regHATMD;
   GLuint regHABLCsat;
   GLuint regHABLCop;
   GLuint regHABLAsat;
   GLuint regHABLAop;
   GLuint regHABLRCa;
   GLuint regHABLRFCa;
   GLuint regHABLRCbias;
   GLuint regHABLRCb;
   GLuint regHABLRFCb;
   GLuint regHABLRAa;
   GLuint regHABLRAb;
   GLuint regHFogLF;
   GLuint regHFogCL;
   GLuint regHFogCH;

   GLuint regHLP;
   GLuint regHLPRF;

   GLuint regHTXnCLOD[2];
   GLuint regHTXnTB[2];
   GLuint regHTXnMPMD[2];
   GLuint regHTXnTBLCsat[2];
   GLuint regHTXnTBLCop[2];
   GLuint regHTXnTBLMPfog[2];
   GLuint regHTXnTBLAsat[2];
   GLuint regHTXnTBLRCb[2];
   GLuint regHTXnTBLRAa[2];
   GLuint regHTXnTBLRFog[2];
   GLuint regHTXnTBLRCa[2];
   GLuint regHTXnTBLRCc[2];
   GLuint regHTXnTBLRCbias[2];
   GLuint regHTXnTBC[2];
   GLuint regHTXnTRAH[2];

   int vertexSize;
   int hwVertexSize;
   GLboolean ptexHack;
   int coloroffset;
   int specoffset;

   GLuint ClearColor;
   GLuint ClearMask;

   /* Render target of the next primitives, buffer coordinates */
   struct via_renderbuffer *drawRb;
   struct via_renderbuffer *depthRb;
   drm_clip_rect_t clipRect;
   GLboolean front_buffer_dirty;

   /* Configuration cache
    */
   driOptionCache optionCache;

   /* Synchronization: every submission references sync_bo, frames are
    * throttled by waiting for the previous one
    */
   struct via_bo *sync_bo;
   struct via_bo *throttle_bo[2];
   unsigned frame;
};


static inline struct via_context *
VIA_CONTEXT(const struct gl_context *ctx)
{
   return (struct via_context *) ctx;
}

static inline struct via_renderbuffer *
via_renderbuffer(struct gl_renderbuffer *rb)
{
   return (struct via_renderbuffer *) rb;
}

static inline struct via_texture_object *
via_tex_obj(struct gl_texture_object *t)
{
   return (struct via_texture_object *) t;
}


extern GLuint VIA_DEBUG;

#define DEBUG_TEXTURE	0x1
#define DEBUG_STATE	0x2
#define DEBUG_IOCTL	0x4
#define DEBUG_PRIMS	0x8
#define DEBUG_VERTS	0x10
#define DEBUG_FALLBACKS	0x20
#define DEBUG_VERBOSE	0x40
#define DEBUG_DRI       0x80
#define DEBUG_DMA       0x100
#define DEBUG_SANITY    0x200
#define DEBUG_SYNC      0x400
#define DEBUG_SLEEP     0x800
#define DEBUG_PIXEL     0x1000
#define DEBUG_2D        0x2000


extern GLboolean viaTexCombineState(struct via_context *vmesa,
				    const struct gl_tex_env_combine_state * combine,
				    unsigned unit );

extern void via_update_renderbuffers(__DRIcontext *context,
				     __DRIdrawable *drawable);
extern void viaPrepareRender(struct via_context *vmesa);
extern void viaUpdateDrawBuffer(struct gl_context *ctx);

/* Via hw already adjusted for GL pixel centers:
 */
#define SUBPIXEL_X 0
#define SUBPIXEL_Y 0

#endif
