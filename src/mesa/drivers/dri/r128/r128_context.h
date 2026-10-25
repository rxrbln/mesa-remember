/**************************************************************************

Copyright 1999, 2000 ATI Technologies Inc. and Precision Insight, Inc.,
                                               Cedar Park, Texas.
Copyright 2026 René Rebe <rene@exactco.de>
All Rights Reserved.

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
on the rights to use, copy, modify, merge, publish, distribute, sub
license, and/or sell copies of the Software, and to permit persons to whom
the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice (including the next
paragraph) shall be included in all copies or substantial portions of the
Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
ATI, PRECISION INSIGHT AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Kevin E. Martin <martin@valinux.com>
 *   Gareth Hughes <gareth@valinux.com>
 *
 */

#ifndef __R128_CONTEXT_H__
#define __R128_CONTEXT_H__

#include <stdint.h>
#include "dri_util.h"
#include "drm-uapi/r128_drm.h"

#include "main/mtypes.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "tnl/t_vertex.h"
#include "util/u_endian.h"
#include "util/xmlconfig.h"
#include "swrast/s_context.h"

#include "r128_reg.h"
#include "r128_bo.h"
#include "r128_cmdbuf.h"

struct r128_context;
typedef struct r128_context r128ContextRec;
typedef struct r128_context *r128ContextPtr;

#include "r128_screen.h"

/* Flags for what context state needs to be updated:
 */
#define R128_NEW_ALPHA		0x0001
#define R128_NEW_DEPTH		0x0002
#define R128_NEW_FOG		0x0004
#define R128_NEW_CLIP		0x0008
#define R128_NEW_CULL		0x0010
#define R128_NEW_MASKS		0x0020
#define R128_NEW_RENDER_NOT	0x0040
#define R128_NEW_WINDOW		0x0080
#define R128_NEW_CONTEXT	0x0100
#define R128_NEW_TEXTURE	0x0200
#define R128_NEW_STENCIL	0x0400
#define R128_NEW_ALL		0x07ff

/* Flags for software fallback cases:
 */
#define R128_FALLBACK_TEXTURE		0x0001
#define R128_FALLBACK_DRAW_BUFFER	0x0002
#define R128_FALLBACK_READ_BUFFER	0x0004
#define R128_FALLBACK_STENCIL		0x0008
#define R128_FALLBACK_RENDER_MODE	0x0010
#define R128_FALLBACK_LOGICOP		0x0020
#define R128_FALLBACK_SEP_SPECULAR	0x0040
#define R128_FALLBACK_BLEND_EQ		0x0080
#define R128_FALLBACK_BLEND_FUNC	0x0100
#define R128_FALLBACK_PROJTEX		0x0200
#define R128_FALLBACK_DISABLE		0x0400

/* State to be (re-)emitted with the next vertex packet, the DRI1 state
 * groups all travel in the context packet now
 */
#define R128_UPLOAD_CONTEXT		0x0001
#define R128_UPLOAD_SETUP		R128_UPLOAD_CONTEXT
#define R128_UPLOAD_MASKS		R128_UPLOAD_CONTEXT
#define R128_UPLOAD_WINDOW		R128_UPLOAD_CONTEXT
#define R128_UPLOAD_CORE		R128_UPLOAD_CONTEXT
#define R128_UPLOAD_TEX0		0x0002
#define R128_UPLOAD_TEX1		0x0004
#define R128_UPLOAD_CLIPRECTS		0x0008
#define R128_UPLOAD_STIPPLE		0x0010
#define R128_UPLOAD_FOG			0x0020
#define R128_UPLOAD_ALL			0x003f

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

#define R128_MAX_TEXTURE_UNITS		2

/* Use the templated vertex format:
 */
#define TAG(x) r128##x
#include "tnl_dd/t_dd_vertex.h"
#undef TAG

/* Reason why the GL_BLEND fallback mightn't work:
 */
#define R128_BLEND_MULTITEX	0x2

/* Subpixel offsets for window coordinates (triangles):
 */
#define SUBPIXEL_X  (0.0F)
#define SUBPIXEL_Y  (0.0F)


typedef void (*r128_tri_func)( r128ContextPtr,
				 r128Vertex *,
				 r128Vertex *,
				 r128Vertex * );

typedef void (*r128_line_func)( r128ContextPtr,
				  r128Vertex *,
				  r128Vertex * );

typedef void (*r128_point_func)( r128ContextPtr,
				   r128Vertex * );

/* 3D state, see drm_r128_pkt_context */
typedef struct {
   GLuint dp_gui_master_cntl_c;
   GLuint z_sten_cntl_c;
   GLuint tex_cntl_c;
   GLuint misc_3d_state_cntl_reg;
   GLuint texture_clr_cmp_clr_c;
   GLuint texture_clr_cmp_msk_c;
   GLuint fog_color_c;
   GLuint constant_color_c;
   GLuint pm4_vc_fpu_setup;
   GLuint setup_cntl;
   GLuint dp_write_mask;
   GLuint sten_ref_mask_c;
   GLuint plane_3d_mask_c;
   GLuint scale_3d_cntl;
} r128_context_regs_t;

/* Texture unit registers of a texture object, see drm_r128_pkt_texture */
typedef struct {
   GLuint tex_cntl;
   GLuint tex_size_pitch;
   GLuint tex_border_color;
} r128_texture_regs_t;

struct r128_mipmap_tree;

/* The levels in use are in one mipmap tree, see r128_tex.h */
struct r128_tex_obj {
   struct gl_texture_object base;

   struct r128_mipmap_tree *mt;	/* tree new images go to */
   struct r128_bo *bo;		/* buffer of the validated levels */

   GLint firstLevel, lastLevel;
   GLuint offsets[R128_MAX_TEXTURE_LEVELS];

   uint32_t textureFormat;	/* PRIM_TEX_CNTL datatype */

   r128_texture_regs_t setup;
};

typedef struct r128_tex_obj r128TexObj, *r128TexObjPtr;

static inline r128TexObjPtr
r128_tex_obj( struct gl_texture_object *tObj )
{
   return (r128TexObjPtr) tObj;
}

struct r128_renderbuffer {
   struct swrast_renderbuffer base;

   struct r128_bo *bo;
   unsigned int cpp;
   unsigned int pitch;		/* bytes */
   unsigned int offset;		/* bytes, of a texture level */
   unsigned int layer;		/* slice of a texture image */
   bool tiled;			/* R128_GEM_TILED depth buffer */
   __DRIdrawable *dPriv;

   /* Byte order conversion staging of a mapping, see r128_swap.h */
   GLubyte *map_buffer;
   GLbitfield map_mode;
   GLuint map_row, map_rows;

   /* Linear copy of the mapped rows of a tiled buffer */
   struct r128_bo *map_bo;
   GLuint map_x, map_w;
};

struct r128_framebuffer {
   struct gl_framebuffer base;
   struct r128_renderbuffer *color_rb[2];
   struct r128_renderbuffer *depth_rb;
};

static inline struct r128_renderbuffer *
r128_renderbuffer( struct gl_renderbuffer *rb )
{
   return (struct r128_renderbuffer *) rb;
}

struct r128_context {
   struct gl_context glCtx;		/* Mesa context */
   __DRIcontext *driContext;		/* DRI context */
   r128ScreenPtr r128Screen;		/* Screen private DRI data */

   /* Driver and hardware state management
    */
   GLuint new_state;
   GLuint dirty;			/* Hardware state to be updated */
   r128_context_regs_t setup;
   GLuint stipple[32];
   GLboolean table_fog;			/* per pixel fog from window Z */
   GLubyte fog_table[256];

   /* Vertex state */
   GLuint vertex_size;
   GLuint vertex_format;
   struct tnl_attr_map vertex_attrs[VERT_ATTRIB_MAX];
   GLuint vertex_attr_count;
   char *verts;			/* points to tnl->clipspace.vertex_buf */
   GLuint num_verts;
   int coloroffset, specoffset;
   GLbitfield64 tnl_state_bitset;	/* render inputs of _tnl_install_attrs */

   /* Projective texture coordinates folded into 1/w, see r128_tris.c */
   GLboolean ptex;
   GLuint ptex_attr;			/* attribute holding q */
   GLuint ptex_st[2];			/* dword of s per unit, 0 if unused */
   GLfloat st_bias[2][2];		/* per unit, see r128SetupTexShift */
   GLubyte st_wrap[2][2];		/* 0 clamping, 1 repeat, 2 mirrored */
   GLfloat st_add[2][2];		/* added to s and t of the vertices */
   GLfloat *ptex_q;			/* q per vertex, tnl vb.Size entries */

   GLuint NewGLState;
   GLuint Fallback;
   GLuint RenderIndex;
   GLfloat hw_viewport[16];
   GLfloat depth_scale;			/* polygon offset unit in _MRD */

   uint32_t ClearColor;			/* Color used to clear color buffer */
   uint32_t ClearDepth;			/* Value used to clear depth buffer */

   /* Map GL texture units onto hardware
    */
   GLint multitex;
   GLint tmu_source[2];
   GLuint tex_combine[2];
   GLuint blend_flags;
   GLuint env_color[2];			/* of the units, packed ARGB */
   GLuint const_units;			/* units reading the constant color */
   int texture_depth;
   GLboolean depth_tile;		/* allocate tiled depth buffers */

   /* Texture object bookkeeping
    */
   r128TexObjPtr CurrentTexObj[2];

   /* Fallback rasterization functions
    */
   r128_point_func draw_point;
   r128_line_func draw_line;
   r128_tri_func draw_tri;

   /* Vertex data of the next vertex packet, host endian dwords
    */
   GLuint *vert_buf;
   unsigned vert_total;			/* bytes */
   unsigned vert_used;			/* bytes */

   GLuint hw_primitive;
   GLenum render_primitive;

   /* Indices of the next index packet into the vertices of the pipeline
    * run, sent once per submission as vertex buffer, see R128_ELT_XOR
    */
   GLboolean elts_mode;
   GLuint vb_count;
   GLboolean vb_sent;			/* in the current submission */
   uint16_t *elt_buf;
   unsigned elt_total;
   unsigned elt_used;

   /* Ring of GART buffer objects the vertex buffers are stored in, little
    * endian, and the one holding the vertices of the pipeline run
    */
   struct r128_bo **vbo;
   unsigned vbo_nr, vbo_max, vbo_cur;
   unsigned vbo_size, vbo_used;		/* bytes */
   struct r128_bo *vb_bo;
   unsigned vb_offset;

   /* Current render target and scissor, user framebuffers are stored
    * bottom to top
    */
   struct r128_renderbuffer *draw_rb;
   struct r128_renderbuffer *depth_rb;
   GLboolean draw_y_up;
   struct drm_r128_pkt_clip clip;
   GLboolean front_buffer_dirty;

   struct r128_cmdbuf cmdbuf;

   /* Staging buffers of engine uploads, see r128AllocStaging() */
   struct r128_bo *staging_bo;
   struct r128_bo *staging_spare;
   unsigned staging_used;		/* bytes */
   unsigned staging_maps;		/* open staged mappings */

   /* Referenced by every submission to wait for all rendering, and
    * alternating per-frame buffers to throttle the command queue
    */
   struct r128_bo *sync_bo;
   struct r128_bo *throttle_bo[2];
   unsigned frame;

   /* Configuration cache
    */
   driOptionCache optionCache;
};

#define R128_CONTEXT(ctx)		((r128ContextPtr)(ctx))

#define R128_IS_PLAIN( rmesa ) \
		(rmesa->r128Screen->family == R128_FAMILY_R128)
#define R128_IS_PRO( rmesa ) \
		(rmesa->r128Screen->family == R128_FAMILY_R128_PRO)
#define R128_IS_MOBILITY( rmesa ) \
		(rmesa->r128Screen->family == R128_FAMILY_R128_MOBILITY)

struct __DriverContextConfig;

extern GLboolean r128CreateContext( gl_api api,
				    const struct gl_config *glVisual,
				    __DRIcontext *driContextPriv,
				    const struct __DriverContextConfig *ctx_config,
				    unsigned *error,
				    void *sharedContextPrivate );

extern void r128DestroyContext( __DRIcontext * );

extern GLboolean r128MakeCurrent( __DRIcontext *driContextPriv,
                                  __DRIdrawable *driDrawPriv,
                                  __DRIdrawable *driReadPriv );

extern GLboolean r128UnbindContext( __DRIcontext *driContextPriv );

/* ================================================================
 * Debugging:
 */
#define DO_DEBUG		1

#if DO_DEBUG
extern int R128_DEBUG;
#else
#define R128_DEBUG		0
#endif

#define DEBUG_ALWAYS_SYNC	0x01
#define DEBUG_VERBOSE_API	0x02
#define DEBUG_VERBOSE_MSG	0x04
#define DEBUG_VERBOSE_LRU	0x08
#define DEBUG_VERBOSE_DRI	0x10
#define DEBUG_VERBOSE_IOCTL	0x20
#define DEBUG_VERBOSE_2D	0x40
#define DEBUG_VERBOSE_FALL	0x80
#define DEBUG_NOWAIT		0x100
#define DEBUG_NO_ELTS		0x200
#define DEBUG_NO_VBO		0x400

#endif /* __R128_CONTEXT_H__ */
