/*
 * GLX Hardware Device Driver for Intel i810
 * Copyright (C) 1999 Keith Whitwell
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * KEITH WHITWELL, OR ANY OTHER CONTRIBUTORS BE LIABLE FOR ANY CLAIM, 
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR 
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE 
 * OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 */

#ifndef I810CONTEXT_INC
#define I810CONTEXT_INC

#include <stdint.h>
#include "dri_util.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "math/m_matrix.h"
#include "tnl/t_vertex.h"
#include "swrast/s_context.h"
#include "util/xmlconfig.h"

#include "drm-uapi/i810_drm.h"
#include "i810_bo.h"
#include "i810_cmdbuf.h"
#include "i810_3d_reg.h"

typedef struct i810_context_t i810Context;
typedef struct i810_context_t *i810ContextPtr;
typedef struct i810_texture_object_t *i810TextureObjectPtr;

#include "i810screen.h"

/* Reasons to disable hardware rasterization.
 */
#define I810_FALLBACK_TEXTURE        0x1
#define I810_FALLBACK_DRAW_BUFFER    0x2
#define I810_FALLBACK_READ_BUFFER    0x4
#define I810_FALLBACK_COLORMASK      0x8
#define I810_FALLBACK_SPECULAR       0x20
#define I810_FALLBACK_LOGICOP        0x40
#define I810_FALLBACK_RENDERMODE     0x80
#define I810_FALLBACK_STENCIL        0x100
#define I810_FALLBACK_BLEND_EQ       0x200
#define I810_FALLBACK_BLEND_FUNC     0x400
#define I810_FALLBACK_DISABLE        0x800

#ifndef PCI_CHIP_I810
#define PCI_CHIP_I810              0x7121
#define PCI_CHIP_I810_DC100        0x7123
#define PCI_CHIP_I810_E            0x7125
#define PCI_CHIP_I815              0x1132
#endif

#define IS_I815(imesa) ((imesa)->i810Screen->deviceID == PCI_CHIP_I815)

/* State to be (re-)emitted before the next vertex packet
 */
#define I810_UPLOAD_CTX        0x1	/* render state instructions */
#define I810_UPLOAD_BUFFERS    0x2	/* destination buffers */
#define I810_UPLOAD_TEX0       0x4
#define I810_UPLOAD_TEX1       0x8
#define I810_UPLOAD_CLIPRECTS  0x10	/* scissor */
#define I810_UPLOAD_ALL        0x1f

#define I810_UPLOAD_TEX(i) (I810_UPLOAD_TEX0 << (i))

/* Render state instruction dwords, emitted in this order
 */
#define I810_CTXREG_CF0   0	/* GFX_OP_COLOR_FACTOR */
#define I810_CTXREG_CF1   1
#define I810_CTXREG_ST0   2	/* GFX_OP_STIPPLE */
#define I810_CTXREG_ST1   3
#define I810_CTXREG_VF    4	/* GFX_OP_VERTEX_FMT */
#define I810_CTXREG_MT    5	/* GFX_OP_MAP_TEXELS */
#define I810_CTXREG_MC0   6	/* GFX_OP_MAP_COLOR_STAGES - stage 0 */
#define I810_CTXREG_MC1   7	/* GFX_OP_MAP_COLOR_STAGES - stage 1 */
#define I810_CTXREG_MC2   8	/* GFX_OP_MAP_COLOR_STAGES - stage 2 */
#define I810_CTXREG_MA0   9	/* GFX_OP_MAP_ALPHA_STAGES - stage 0 */
#define I810_CTXREG_MA1   10	/* GFX_OP_MAP_ALPHA_STAGES - stage 1 */
#define I810_CTXREG_MA2   11	/* GFX_OP_MAP_ALPHA_STAGES - stage 2 */
#define I810_CTXREG_SDM   12	/* GFX_OP_SRC_DEST_MONO */
#define I810_CTXREG_FOG   13	/* GFX_OP_FOG_COLOR */
#define I810_CTXREG_B1    14	/* GFX_OP_BOOL_1 */
#define I810_CTXREG_B2    15	/* GFX_OP_BOOL_2 */
#define I810_CTXREG_LCS   16	/* GFX_OP_LINEWIDTH_CULL_SHADE_MODE */
#define I810_CTXREG_PV    17	/* GFX_OP_PV_RULE */
#define I810_CTXREG_ZA    18	/* GFX_OP_ZBIAS_ALPHAFUNC */
#define I810_CTXREG_AA    19	/* GFX_OP_ANTIALIAS */
#define I810_CTX_SETUP_SIZE 20

/* Texture map state, see drm_i810_pkt_texture
 */
#define I810_TEXREG_MI1  0	/* GFX_OP_MAP_INFO dword 1 */
#define I810_TEXREG_MI2  1	/* GFX_OP_MAP_INFO dword 2 */
#define I810_TEXREG_MF   2	/* GFX_OP_MAP_FILTER */
#define I810_TEXREG_MLC  3	/* GFX_OP_MAP_LOD_CTL */
#define I810_TEXREG_MLL  4	/* GFX_OP_MAP_LOD_LIMITS */
#define I810_TEXREG_MCS  5	/* GFX_OP_MAP_COORD_SETS */
#define I810_TEX_SETUP_SIZE 6

#define I810_TEX_MAXLEVELS 11

/* Use the templated vertex formats:
 */
#define TAG(x) i810##x
#include "tnl_dd/t_dd_vertex.h"
#undef TAG

typedef void (*i810_tri_func)( i810ContextPtr, i810Vertex *, i810Vertex *,
			       i810Vertex * );
typedef void (*i810_line_func)( i810ContextPtr, i810Vertex *, i810Vertex * );
typedef void (*i810_point_func)( i810ContextPtr, i810Vertex * );

/* All levels share the pitch of the base level and follow each other in
 * one buffer object per texture.
 */
struct i810_texture_object_t {
   struct gl_texture_object base;

   struct i810_bo *bo;
   GLuint totalSize;
   GLboolean dirty;		/* system memory images changed */

   GLint firstLevel, lastLevel;
   GLuint Pitch;
   GLuint offsets[I810_TEX_MAXLEVELS];

   GLuint Setup[I810_TEX_SETUP_SIZE];
};

static inline i810TextureObjectPtr
i810_tex_obj( struct gl_texture_object *tObj )
{
   return (i810TextureObjectPtr) tObj;
}

struct i810_renderbuffer {
   struct swrast_renderbuffer base;

   struct i810_bo *bo;
   unsigned int cpp;
   unsigned int pitch;		/* bytes */
   __DRIdrawable *dPriv;

   /* Byte order conversion staging of a mapping, see i810_swap.h */
   GLubyte *map_buffer;
   GLbitfield map_mode;
   GLuint map_row, map_rows;
};

struct i810_framebuffer {
   struct gl_framebuffer base;
   struct i810_renderbuffer *color_rb[2];
   struct i810_renderbuffer *depth_rb;
};

static inline struct i810_renderbuffer *
i810_renderbuffer( struct gl_renderbuffer *rb )
{
   return (struct i810_renderbuffer *) rb;
}

struct i810_context_t {
   struct gl_context glCtx;
   __DRIcontext *driContext;
   i810ScreenPrivate *i810Screen;

   struct i810_texture_object_t *CurrentTexObj[2];
   GLuint TexSetup[2][I810_TEX_SETUP_SIZE];	/* per unit, see i810tex.c */

   /* Bit flag to keep track of fallbacks.
    */
   GLuint Fallback;

   /* State for i810vb.c and i810tris.c.
    */
   GLuint NewGLState;		/* _NEW_* flags */
   GLuint RenderIndex;
   GLmatrix ViewportMatrix;
   GLenum render_primitive;
   GLenum reduced_primitive;
   GLuint hw_primitive;		/* I810_PRIM_* */
   GLubyte *verts;
   GLuint vertex_size;		/* dwords */
   GLuint specoffset;		/* dword of the specular/fog color, 0 if none */

   struct tnl_attr_map vertex_attrs[VERT_ATTRIB_MAX];
   GLuint vertex_attr_count;
   GLbitfield64 tnl_index_bitset;

   /* Vertices of the next vertex packet
    */
   GLuint *vert_buf;
   unsigned vert_total;		/* bytes */
   unsigned vert_used;		/* bytes */
   GLuint vert_prim;		/* primitive of the pending vertices */

   /* Fallback rasterization functions
    */
   i810_point_func draw_point;
   i810_line_func draw_line;
   i810_tri_func draw_tri;

   /* Hardware state
    */
   GLuint dirty;		/* I810_UPLOAD_* */
   GLuint Setup[I810_CTX_SETUP_SIZE];
   GLboolean stipple_in_hw;

   /* State which can't be computed completely on the fly:
    */
   GLuint LcsCullMode;
   GLuint LcsLineWidth;
   GLuint LcsPointSize;

   /* Current render target and scissor in buffer coordinates
    */
   struct i810_renderbuffer *draw_rb;
   struct i810_renderbuffer *depth_rb;
   struct {
      GLuint x1, y1, x2, y2;
   } clip;
   GLboolean scissor;
   GLboolean front_buffer_dirty;

   struct i810_cmdbuf cmdbuf;

   /* Referenced by every submission to wait for all rendering, and
    * alternating per-frame buffers to throttle the command queue
    */
   struct i810_bo *sync_bo;
   struct i810_bo *throttle_bo[2];
   unsigned frame;

   driOptionCache optionCache;
};

#define I810_CONTEXT(ctx)    ((i810ContextPtr)(ctx))

struct __DriverContextConfig;

GLboolean i810CreateContext( gl_api api,
			     const struct gl_config *mesaVis,
			     __DRIcontext *driContextPriv,
			     const struct __DriverContextConfig *ctx_config,
			     unsigned *error,
			     void *sharedContextPrivate );
void i810DestroyContext( __DRIcontext *driContextPriv );
GLboolean i810UnbindContext( __DRIcontext *driContextPriv );
GLboolean i810MakeCurrent( __DRIcontext *driContextPriv,
			   __DRIdrawable *driDrawPriv,
			   __DRIdrawable *driReadPriv );

void i810_update_renderbuffers( __DRIcontext *context,
				__DRIdrawable *drawable );
void i810PrepareRender( i810ContextPtr imesa );

#define SUBPIXEL_X -.5
#define SUBPIXEL_Y -.5

/* ================================================================
 * Debugging:
 */
#define DO_DEBUG		1
#if DO_DEBUG
extern int I810_DEBUG;
#else
#define I810_DEBUG		0
#endif

#define DEBUG_TEXTURE	0x1
#define DEBUG_STATE	0x2
#define DEBUG_IOCTL	0x4
#define DEBUG_PRIMS	0x8
#define DEBUG_VERTS	0x10
#define DEBUG_FALLBACKS	0x20
#define DEBUG_VERBOSE	0x40
#define DEBUG_DRI       0x80
#define DEBUG_SYNC      0x400
#define DEBUG_NOWAIT    0x800

#endif
