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


#ifndef SAVAGECONTEXT_INC
#define SAVAGECONTEXT_INC

typedef struct savage_context_t savageContext;
typedef struct savage_context_t *savageContextPtr;
typedef struct savage_texture_object_t *savageTextureObjectPtr;

#include <stdint.h>
#include "dri_util.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "math/m_matrix.h"
#include "tnl/t_vertex.h"
#include "swrast/s_context.h"
#include "util/xmlconfig.h"

#include "drm-uapi/savage_drm.h"
#include "savage_bo.h"
#include "savage_cmdbuf.h"
#include "savage_3d_reg.h"

#define DRI_CONF_COLOR_REDUCTION_ROUND 0
#define DRI_CONF_COLOR_REDUCTION_DITHER 1
#define DRI_CONF_COLOR_REDUCTION(def) \
   DRI_CONF_OPT_E(color_reduction, def, 0, 1, \
                  "Initial color reduction method", \
                  DRI_CONF_ENUM(0, "Round colors") \
                  DRI_CONF_ENUM(1, "Dither colors"))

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

#define DRI_CONF_FLOAT_DEPTH(def) \
   DRI_CONF_OPT_B(float_depth, def, "Use floating point depth buffer")

#define DRI_CONF_NO_RAST(def) \
   DRI_CONF_OPT_B(no_rast, def, "Disable 3D acceleration")

#define SAVAGE_ENABLE_FASTPATH(def) \
   DRI_CONF_OPT_B(enable_fastpath, def, "Use fast path for unclipped primitives")

#define SAVAGE_VERTEX_DMA(def) \
   DRI_CONF_OPT_B(vertex_dma, def, "Fetch vertices from bus master buffers")

#define SAVAGE_SYNC_FRAMES(def) \
   DRI_CONF_OPT_B(sync_frames, def, \
                  "Synchronize with graphics hardware after each frame")

/* Reasons to fallback on all primitives.
 */
#define SAVAGE_FALLBACK_TEXTURE        0x1
#define SAVAGE_FALLBACK_DRAW_BUFFER    0x2
#define SAVAGE_FALLBACK_READ_BUFFER    0x4
#define SAVAGE_FALLBACK_COLORMASK      0x8
#define SAVAGE_FALLBACK_SPECULAR       0x10
#define SAVAGE_FALLBACK_LOGICOP        0x20
#define SAVAGE_FALLBACK_STENCIL        0x40
#define SAVAGE_FALLBACK_RENDERMODE     0x80
#define SAVAGE_FALLBACK_BLEND_EQ       0x100
#define SAVAGE_FALLBACK_NORAST         0x200
#define SAVAGE_FALLBACK_PROJ_TEXTURE   0x400
#define SAVAGE_FALLBACK_CULL           0x800
#define SAVAGE_FALLBACK_BLEND_FUNC     0x1000


#define HW_CULL    1

/* for savagectx.new_state - manage GL->driver state changes
 */
#define SAVAGE_NEW_TEXTURE 0x1
#define SAVAGE_NEW_CULL    0x2

/* State to be (re-)emitted ahead of the next primitive packet.
 */
#define SAVAGE_UPLOAD_TARGET	0x1	/* TARGET packet */
#define SAVAGE_UPLOAD_CLIP	0x2	/* CLIP packet */
#define SAVAGE_UPLOAD_TEX0	0x4	/* TEXTURE packet of unit 0 */
#define SAVAGE_UPLOAD_TEX1	0x8	/* TEXTURE packet of unit 1 (S4) */
#define SAVAGE_UPLOAD_REGS	0x10	/* all registers, not only changed */
#define SAVAGE_UPLOAD_ALL	(SAVAGE_UPLOAD_TARGET | SAVAGE_UPLOAD_CLIP | \
				 SAVAGE_UPLOAD_TEX0 | SAVAGE_UPLOAD_TEX1 | \
				 SAVAGE_UPLOAD_REGS)

/* Use the templated vertex formats:
 */
#define TAG(x) savage##x
#include "tnl_dd/t_dd_vertex.h"
#undef TAG

typedef void (*savage_tri_func)( savageContextPtr, savageVertex *,
				 savageVertex *, savageVertex * );
typedef void (*savage_line_func)( savageContextPtr,
				  savageVertex *, savageVertex * );
typedef void (*savage_point_func)( savageContextPtr, savageVertex * );

/* Kernel limits of render targets, see struct drm_savage_pkt_target */
#define SAVAGE_MAX_TARGET	2048
#define SAVAGE_MAX_COLOR_TILES	127
#define SAVAGE_MAX_DEPTH_TILES	63

#define SAVAGE_TEX_MAXLEVELS 12

/** \brief Texture tiling information */
typedef struct savage_tileinfo_t {
    GLuint width, height;       /**< tile width and height */
    GLuint wInSub, hInSub;      /**< tile width and height in subtiles */
    GLuint subWidth, subHeight; /**< subtile width and height */
    GLuint tinyOffset[2];       /**< internal offsets size 1 and 2 images */
} savageTileInfo, *savageTileInfoPtr;

/* All mipmap levels of a texture are stored in one buffer object in the
 * tiled layout of the hardware, at the level offsets the hardware derives
 * from the base level size.
 */
typedef struct savage_texture_object_t {
    struct gl_texture_object base;

    struct savage_bo *bo;
    GLuint totalSize;		/* bytes the hardware may read */
    GLint firstLevel, lastLevel;
    GLuint offsets[SAVAGE_TEX_MAXLEVELS];
    GLboolean dirty;		/* system images changed */

    GLuint hwFormat;
    GLuint texelBytes;
    const savageTileInfo *tileInfo;
} savageTexObj, *savageTexObjPtr;

typedef struct savage_screen_private {
   unsigned chip;		/* PCI device id */
   unsigned family;		/* SAVAGE_FAMILY_* */
   uint64_t vram_size;		/* video memory for buffer objects */
   uint64_t vram_avail;		/* of it left beside the scanout reservation */
   uint64_t agp_size;		/* AGP memory for textures */
   unsigned aperture_swap;	/* byte swap unit of CPU VRAM accesses */
   GLboolean vertex_dma;	/* SAVAGE_PKT_VTX_IDX available */
   GLboolean prim_runs;		/* SAVAGE_PKT_PRIM_RUNS available */

   __DRIscreen *sPriv;
   struct savage_bo_manager bom;
   driOptionCache optionCache;
} savageScreenPrivate;

struct savage_renderbuffer {
   struct swrast_renderbuffer base;

   struct savage_bo *bo;
   unsigned int cpp;
   unsigned int pitch;		/* bytes */
   unsigned int offset;		/* bytes into bo, page flipping */
   GLboolean tiled;
   __DRIdrawable *dPriv;

   /* Linear copy of a mapped rectangle, see savagespan.c */
   struct savage_bo *map_bo;
   GLubyte *map_buffer;
   GLbitfield map_mode;
   GLuint map_count;			/* nested mappings */
   GLboolean map_dirty;			/* copy newer than the buffer */
   GLboolean fill_known;		/* the whole buffer holds fill_value */
   GLuint fill_value;
   GLuint map_x, map_y, map_w, map_h;	/* top-down buffer coordinates */
   GLuint map_pitch;
};

struct savage_framebuffer {
   struct gl_framebuffer base;
   struct savage_renderbuffer *color_rb[2];
   struct savage_renderbuffer *depth_rb;
};

/* Ring of bus master vertex buffers, written once and reused when idle */
#define SAVAGE_VTX_RING_MAX	8
#define SAVAGE_VTX_BO_SIZE	(256 * 1024)

struct savage_vtx_ring {
   struct savage_bo *bo[SAVAGE_VTX_RING_MAX];
   unsigned nr;			/* buffers allocated */
   unsigned cur;		/* buffer being filled */
   GLuint used;			/* bytes of the current buffer */
};

struct savage_context_t {
    struct gl_context glCtx;
    __DRIcontext *driContext;
    savageScreenPrivate *savageScreen;
    GLboolean isS3D;		/* Savage3D, Savage/MX/IX */

    savageTexObjPtr CurrentTexObj[2];

    /* Hardware state: the register shadow and the values emitted in the
     * current batch.
     */
    savageRegisters regs, oldRegs;

    /* Manage our own state */
    GLuint new_state;
    GLuint NewGLState;
    GLuint NewRenderState;	/* GL state since the last render state choice */
    GLboolean ptexHack;

    /* Manage hardware state */
    GLuint dirty;
    GLuint bTexEn1;
    /* One of the few bits of hardware state that can't be calculated
     * completely on the fly:
     */
    GLuint LcsCullMode;
    GLuint texEnvColor;

   /* Vertex state
    */
   GLuint vertex_size;
   struct tnl_attr_map vertex_attrs[VERT_ATTRIB_MAX];
   GLuint vertex_attr_count;
   GLubyte *verts;		/* points to tnl->clipspace.vertex_buf */
   GLmatrix ViewportMatrix;

   /* Rasterization state
    */
   GLuint SetupIndex;
   GLuint RenderIndex;

   GLenum raster_primitive;
   GLenum render_primitive;

   GLuint skip;
   GLubyte HwPrim;
   GLuint HwVertexSize;

   /* Fallback rasterization functions
    */
   savage_point_func draw_point;
   savage_line_func draw_line;
   savage_tri_func draw_tri;

    /* Two flags to keep track of fallbacks. */
    GLuint Fallback;

    /* Current render target */
    struct savage_renderbuffer *draw_rb;
    struct savage_renderbuffer *depth_rb;
    struct drm_savage_pkt_clip clip;
    GLboolean front_buffer_dirty;

    /* Vertices of the next primitive packet, SAVAGE_PRIM(vb_prim, vb_skip)
     * with vb_vsize dwords per vertex
     */
    GLuint *vb;
    GLuint vb_used;		/* dwords */
    GLuint vb_size;		/* dwords */
    GLuint vb_prim, vb_skip, vb_vsize;

    struct savage_cmdbuf cmdbuf;

    /* Referenced by every submission to wait for all rendering, and
     * alternating per-frame buffers to throttle the command queue
     */
    struct savage_bo *sync_bo;
    struct savage_bo *throttle_bo[2];
    unsigned frame;

    GLboolean hw_stencil;

    /* Write low watermarks in effect while the pending write flushes are off */
    GLuint zWriteLow, destWriteLow;

    /* Configuration cache
     */
    driOptionCache optionCache;
    GLint texture_depth;
    GLboolean no_rast;
    GLboolean float_depth;
    GLboolean enable_fastpath;
    GLboolean vertex_dma;
    struct savage_vtx_ring vring;
    GLboolean fog_table;	/* per pixel table fog, vertices carry rhw */
    void *strip_idx;		/* scratch of the run conversion */
    size_t strip_idx_size;	/* bytes */
    GLboolean sync_frames;
};

#define SAVAGE_CONTEXT(ctx) ((savageContextPtr)(ctx))

static inline struct savage_renderbuffer *
savage_renderbuffer(struct gl_renderbuffer *rb)
{
   return (struct savage_renderbuffer *) rb;
}

static inline savageTexObjPtr
savage_tex_obj(struct gl_texture_object *tObj)
{
   return (savageTexObjPtr) tObj;
}

/* To remove all debugging, make sure SAVAGE_DEBUG is defined as a
 * preprocessor symbol, and equal to zero.
 */
#ifndef SAVAGE_DEBUG
extern int SAVAGE_DEBUG;
#endif

#define DEBUG_FALLBACKS      0x001
#define DEBUG_VERBOSE_API    0x002
#define DEBUG_VERBOSE_TEX    0x004
#define DEBUG_VERBOSE_MSG    0x008
#define DEBUG_DMA            0x010
#define DEBUG_STATE          0x020

#define SUBPIXEL_X -0.5
#define SUBPIXEL_Y -0.375

void savage_update_renderbuffers( __DRIcontext *context,
                                  __DRIdrawable *drawable );
void savagePrepareRender( savageContextPtr imesa );
const __DRIextension **__driDriverGetExtensions_savage(void);

#endif
