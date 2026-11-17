/*
 * Copyright 2000-2001 VA Linux Systems, Inc.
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
 * VA LINUX SYSTEMS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors:
 *    Keith Whitwell <keith@tungstengraphics.com>
 */

#ifndef MGALIB_INC
#define MGALIB_INC

#include <stdint.h>
#include "dri_util.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "util/u_endian.h"
#include "math/m_matrix.h"
#include "tnl/t_vertex.h"
#include "swrast/s_context.h"
#include "util/xmlconfig.h"

#include "drm-uapi/mga_drm.h"
#include "mga_bo.h"
#include "mga_cmdbuf.h"

#define MGA_SET_FIELD(reg,mask,val)  reg = ((reg) & (mask)) | ((val) & ~(mask))
#define MGA_FIELD(field,val) (((val) << (field ## _SHIFT)) & ~(field ## _MASK))
#define MGA_GET_FIELD(field, val) ((val & ~(field ## _MASK)) >> (field ## _SHIFT))

#define MGA_IS_G200(mmesa) (mmesa->mgaScreen->chipset == MGA_CARD_TYPE_G200)
#define MGA_IS_G400(mmesa) (mmesa->mgaScreen->chipset != MGA_CARD_TYPE_G200)


/* Reasons to disable hardware rasterization.
 */
#define MGA_FALLBACK_TEXTURE        0x1
#define MGA_FALLBACK_DRAW_BUFFER    0x2
#define MGA_FALLBACK_READ_BUFFER    0x4
#define MGA_FALLBACK_BLEND          0x8
#define MGA_FALLBACK_RENDERMODE     0x10
#define MGA_FALLBACK_STENCIL        0x20
#define MGA_FALLBACK_DEPTH          0x40
#define MGA_FALLBACK_BORDER_MODE    0x80
#define MGA_FALLBACK_DISABLE        0x100
#define MGA_FALLBACK_CULL           0x200


/* State to be (re-)emitted with the next vertex packet.
 */
#define MGA_UPLOAD_CONTEXT	0x1
#define MGA_UPLOAD_TEX0		0x2
#define MGA_UPLOAD_TEX1		0x4
#define MGA_UPLOAD_PIPE		0x8
#define MGA_UPLOAD_CLIPRECTS	0x100
#define MGA_UPLOAD_ALL		(MGA_UPLOAD_CONTEXT | MGA_UPLOAD_TEX0 | \
				 MGA_UPLOAD_TEX1 | MGA_UPLOAD_PIPE |	\
				 MGA_UPLOAD_CLIPRECTS)


/* Use the templated vertex format:
 */
#define TAG(x) mga##x
#include "tnl_dd/t_dd_vertex.h"
#undef TAG

typedef struct mga_context_t mgaContext;
typedef struct mga_context_t *mgaContextPtr;

typedef void (*mga_tri_func)( mgaContextPtr, mgaVertex *, mgaVertex *,
			       mgaVertex * );
typedef void (*mga_line_func)( mgaContextPtr, mgaVertex *, mgaVertex * );
typedef void (*mga_point_func)( mgaContextPtr, mgaVertex * );


/* Texture environment color
 */
#define RGB_ZERO(c)   (((c) & 0xffffff) == 0x000000)
#define RGB_ONE(c)    (((c) & 0xffffff) == 0xffffff)
#define ALPHA_ZERO(c) (((c) >> 24) == 0x00)
#define ALPHA_ONE(c)  (((c) >> 24) == 0xff)
#define RGBA_EQUAL(c) ((c) == PACK_COLOR_8888( (c) & 0xff, (c) & 0xff, \
                                               (c) & 0xff, (c) & 0xff ))

struct mga_screen_private_s;

#define G200_TEX_MAXLEVELS 5
#define G400_TEX_MAXLEVELS 11

/* 3D state, see drm_mga_pkt_context */
typedef struct {
   unsigned int maccess;
   unsigned int plnwt;
   unsigned int dwgctl;
   unsigned int alphactrl;
   unsigned int fogcolor;
   unsigned int wflag;
   unsigned int tdualstage0;
   unsigned int tdualstage1;
   unsigned int fcol;
   unsigned int stencil;
   unsigned int stencilctl;
} mga_context_regs_t;

/* Texture unit state, see drm_mga_pkt_texture */
typedef struct {
   unsigned int texctl;
   unsigned int texctl2;
   unsigned int texfilter;
   unsigned int texbordercol;
   unsigned int texorg;
   unsigned int texorg1;
   unsigned int texorg2;
   unsigned int texorg3;
   unsigned int texorg4;
   unsigned int texwidth;
   unsigned int texheight;
} mga_texture_regs_t;

typedef struct mga_texture_object_s
{
   struct gl_texture_object base;

   /* All mipmap levels are packed into one buffer object.  The G200
    * has five offset pointers, one per level.  The G400 computes the
    * address of each level from the base address and the size of the
    * base level (offset selection mode):  texorg points to level 0 with
    * TO_texorgoffsetsel set and texorg1 holds the size of level 0.
    */
   struct mga_bo     *bo;
   GLuint             offsets[G400_TEX_MAXLEVELS];
   GLuint             totalSize;
   GLint              firstLevel, lastLevel;
   GLboolean          dirty;		/* system images changed */
   GLuint             reloc_mask;

   /* Images stored in bo itself, laid out as a mipmap tree from level 0,
    * tree_levels is 0 without a tree
    */
   mesa_format        tree_format;
   GLuint             tree_width, tree_height, tree_levels;
   GLuint             tree_offsets[MAX_TEXTURE_LEVELS];
   GLuint             tree_size;

   mga_texture_regs_t setup;

   /* If one texture dimension wraps with GL_CLAMP and the other with
    * GL_CLAMP_TO_EDGE, we have to fallback to software.  We would also have
    * to fallback for GL_CLAMP_TO_BORDER.
    */
   GLboolean          border_fallback;
   /* Depending on multitxturing and environment color
    * GL_BLEND may have to be a software fallback.
    */
   GLboolean texenv_fallback;
} mgaTextureObject_t;

struct mga_hw_state {
   GLuint   specen;
   GLuint   cull;
   GLuint   cull_dualtex;
   GLuint   stencil;
   GLuint   stencilctl;
   GLuint   stencil_enable;
   GLuint   zmode;
   GLuint   rop;
   GLuint   alpha_func;
   GLuint   alpha_func_enable;
   GLuint   blend_func;
   GLuint   blend_func_enable;
   GLuint   alpha_sel;
   /* GL state used when emitting, latched after flushing older vertices */
   GLboolean depth_test;
   GLboolean logicop;
   GLboolean dualtex;
};

struct mga_renderbuffer {
   struct swrast_renderbuffer base;

   struct mga_bo *bo;
   unsigned int cpp;
   unsigned int pitch;		/* bytes */
   __DRIdrawable *dPriv;

   /* Byte order conversion staging of a mapping, see mga_swap.h */
   GLubyte *map_buffer;
   GLbitfield map_mode;
   GLuint map_row, map_rows;
};

struct mga_framebuffer {
   struct gl_framebuffer base;
   struct mga_renderbuffer *color_rb[2];
   struct mga_renderbuffer *depth_rb;
};

struct mga_context_t {
   struct gl_context glCtx;
   __DRIcontext *driContext;
   struct mga_screen_private_s *mgaScreen;

   /* Hardware state management
    */
   struct mga_hw_state hw;

   /* Bookkeeping for texturing
    */
   struct mga_texture_object_s *CurrentTexObj[2];
   /* GL_ALPHA texel bound while untextured: the color sum is texture stage */
   struct gl_texture_object *colorsum_tex;

   /* Map GL texture units onto hardware.
    */
   GLuint tmu_source[2];

   int texture_depth;

   /* Manage fallbacks
    */
   GLuint Fallback;

   /* Texture environment color.
    */
   unsigned int envcolor[2];
   GLboolean fcol_used;
   GLboolean force_dualtex;
   GLboolean combine_scale_approx;	/* driconf combine_scale_approx */
   GLuint setup_index;			/* t_dd_vbtmp vertex setup, 0: t_vertex */
   GLboolean color_scale2;		/* G200: vertex colors doubled */

   /* Rasterization state
    */
   GLuint RenderIndex;
   GLuint hw_primitive;
   GLenum raster_primitive;
   GLenum render_primitive;

   GLubyte *verts;
   GLuint vertex_format;		/* WARP pipe */
   GLuint vertex_size;		/* dwords */
   struct tnl_attr_map vertex_attrs[VERT_ATTRIB_MAX];
   GLuint vertex_attr_count;
   GLbitfield64 tnl_index_bitset;
   GLmatrix ViewportMatrix;

   /* Fallback rasterization functions
    */
   mga_point_func draw_point;
   mga_line_func draw_line;
   mga_tri_func draw_tri;

   /* Manage driver and hardware state
    */
   GLuint        NewGLState;
   GLuint        dirty;
   mga_context_regs_t setup;
   GLuint        poly_stipple;
   GLuint        depth_clear_mask;
   GLuint        stencil_clear_mask;
   GLuint        hw_stencil;
   GLuint        haveHwStipple;

   /* Current render target
    */
   struct mga_renderbuffer *draw_rb;
   struct mga_renderbuffer *depth_rb;
   struct drm_mga_pkt_clip clip;
   GLboolean front_buffer_dirty;

   /* Vertex data of the next vertex packet, little-endian words
    */
   GLuint *vb;
   GLuint vb_used;		/* bytes */
   GLuint vb_size;		/* bytes */

   /* With vertex buffer objects vb points into the current one; buffers are
    * added while all are busy, up to MGA_VTX_BOS_MAX
    */
   struct mga_bo **vtx_bo;
   unsigned vtx_nr;
   unsigned vtx_cur;
   GLuint vtx_offset;		/* bytes, of vb in vtx_bo[vtx_cur] */

   /* MGA_PKT_VERTEX_INDEXED: the vertices of the current VB copied once to
    * ivtx_offset of vtx_bo[ivtx_cur]; with vb_indexed vb holds __u16
    * indices into them
    */
   GLboolean vertex_indexed;	/* driconf: indexed triangles allowed */
   GLboolean setup_pipe_min;	/* driconf: cheapest G200 setup pipe */
   GLboolean vb_indexed;
   GLboolean ivtx_valid;
   GLuint ivtx_cur;
   GLuint ivtx_offset;
   GLuint ivtx_count;

   struct mga_cmdbuf cmdbuf;

   /* Referenced by every submission to wait for all rendering, and
    * alternating per-frame buffers to throttle the command queue
    */
   struct mga_bo *sync_bo;
   struct mga_bo *throttle_bo[2];
   unsigned frame;

   /* Configuration cache
    */
   driOptionCache optionCache;
};

#define MGA_CONTEXT(ctx) ((mgaContextPtr)(ctx))

static inline struct mga_renderbuffer *
mga_renderbuffer(struct gl_renderbuffer *rb)
{
   return (struct mga_renderbuffer *) rb;
}

#define DO_DEBUG		1
#if DO_DEBUG
extern int MGA_DEBUG;
#else
#define MGA_DEBUG		0
#endif

#define DEBUG_VERBOSE_MSG	0x01
#define DEBUG_VERBOSE_DRI	0x02
#define DEBUG_VERBOSE_IOCTL	0x04
#define DEBUG_VERBOSE_TEXTURE   0x08
#define DEBUG_VERBOSE_FALLBACK	0x10
#define DEBUG_SW_BITMAP		0x20

static inline GLuint mgaPackColor(GLuint cpp,
                                  GLubyte r, GLubyte g,
                                  GLubyte b, GLubyte a)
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

/* Pixel center relative to the WARP setup engine */
#define SUBPIXEL_X (-0.5F)
#define SUBPIXEL_Y (-0.5F + 0.125)

#define MGA_WA_TRIANGLES     0x18000000
#define MGA_WA_TRISTRIP_T0   0x02010200
#define MGA_WA_TRIFAN_T0     0x01000408
#define MGA_WA_TRISTRIP_T0T1 0x02010400
#define MGA_WA_TRIFAN_T0T1   0x01000810

#endif
