/*
 * Author: Max Lingua <sunmax@libero.it>
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * DRI2 port on top of the s3virge GEM/TTM kernel interface.
 */

#ifndef _S3V_CONTEXT_H_
#define _S3V_CONTEXT_H_

#include <stdint.h>
#include "dri_util.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "math/m_matrix.h"
#include "tnl/t_vertex.h"
#include "swrast/s_context.h"
#include "util/xmlconfig.h"

#include "drm-uapi/s3virge_drm.h"
#include "s3v_bo.h"
#include "s3v_cmdbuf.h"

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

#define DRI_CONF_NO_RAST(def) \
   DRI_CONF_OPT_B(no_rast, def, "Disable 3D acceleration")

#define S3V_FALLBACK_TEXTURE		0x1
#define S3V_FALLBACK_DRAW_BUFFER	0x2
#define S3V_FALLBACK_BLEND		0x4
#define S3V_FALLBACK_RENDERMODE		0x8
#define S3V_FALLBACK_ALPHA_TEST		0x10
#define S3V_FALLBACK_LOGICOP		0x20
#define S3V_FALLBACK_COLORMASK		0x40
#define S3V_FALLBACK_FOG		0x80
#define S3V_FALLBACK_STENCIL		0x100
#define S3V_FALLBACK_DISABLE		0x200
#define S3V_FALLBACK_DEPTH_NEVER	0x400
#define S3V_FALLBACK_SPECULAR		0x800

#define S3V_UPLOAD_CONTEXT		0x1
#define S3V_UPLOAD_CLIP			0x2
#define S3V_UPLOAD_ALL			(S3V_UPLOAD_CONTEXT | S3V_UPLOAD_CLIP)

/* The engine takes 2^n x 2^n textures, 512x512 at most (databook 19-31) */
#define S3V_MAX_TEXTURE_LEVEL		9

/* x y z rhw, RGBA bytes, s t */
typedef union {
   struct {
      GLfloat x, y, z, w;
      GLubyte color[4];
      GLfloat s, t;
   } v;
   GLfloat f[7];
   GLuint ui[7];
   GLubyte ub4[7][4];
} s3vVertex, *s3vVertexPtr;

typedef struct s3v_context s3vContextRec;
typedef struct s3v_context *s3vContextPtr;

typedef void (*s3v_tri_func)( s3vContextPtr, s3vVertex *, s3vVertex *,
			      s3vVertex * );
typedef void (*s3v_line_func)( s3vContextPtr, s3vVertex *, s3vVertex * );
typedef void (*s3v_point_func)( s3vContextPtr, s3vVertex * );

typedef struct s3v_screen_private {
   unsigned chip;		/* PCI device id */
   uint64_t vram_size;		/* video memory for buffer objects */
   uint64_t vram_avail;		/* of it left beside the scanout reservation */
   unsigned aperture_swap;	/* byte swap unit of CPU VRAM accesses */
   GLboolean tri_affine;	/* kernel takes S3VIRGE_TRI_TEX_*_AFFINE */

   __DRIscreen *sPriv;
   struct s3v_bo_manager bom;
   driOptionCache optionCache;
} s3vScreenPrivate;

/* One stored level, a 2^level square with pitch bytes per row */
struct s3v_tex_level {
   GLuint offset;		/* bytes into the buffer object */
   GLuint level;
   GLuint pitch;
   GLuint width, height;	/* of the image, for the coordinates */
};

typedef struct s3v_texture_object {
   struct gl_texture_object base;

   /* The levels from firstLevel are stored one after the other as flat
    * textures, the mip map layout of the hardware is not documented.
    */
   struct s3v_bo *bo;
   struct s3v_tex_level *levels;
   GLuint allocLevels;		/* entries of levels */
   GLuint numLevels;		/* sampled by the filter */
   GLuint validLevels;		/* uploaded into bo */
   GLuint totalSize;		/* of the sampled levels */
   GLint firstLevel;
   GLuint cmd;			/* S3VIRGE_CMD_TEX_* | FILTER | TEX_WRAP */
   GLuint border_color;
   GLboolean repeat;		/* the padding repeats the image */
   GLboolean fallback;		/* sampler state not expressible */
   GLboolean dirty;		/* system images changed */
} s3vTextureObject, *s3vTextureObjectPtr;

struct s3v_renderbuffer {
   struct swrast_renderbuffer base;

   struct s3v_bo *bo;
   unsigned int cpp;
   unsigned int pitch;		/* bytes */
   __DRIdrawable *dPriv;

   /* Byte order conversion staging of a mapping, see s3v_swap.h */
   GLubyte *map_buffer;
   GLbitfield map_mode;
   GLuint map_row, map_rows;
};

struct s3v_framebuffer {
   struct gl_framebuffer base;
   struct s3v_renderbuffer *color_rb[2];
   struct s3v_renderbuffer *depth_rb;
};

struct s3v_context {
   struct gl_context glCtx;
   __DRIcontext *driContext;
   s3vScreenPrivate *s3vScreen;

   GLuint Fallback;
   GLuint NewGLState;
   GLuint dirty;

   /* Rasterization state */
   GLuint RenderIndex;
   GLenum raster_primitive;
   GLenum render_primitive;

   GLubyte *verts;
   GLuint vertex_size;		/* dwords */
   struct tnl_attr_map vertex_attrs[VERT_ATTRIB_MAX];
   GLuint vertex_attr_count;
   GLmatrix ViewportMatrix;

   s3v_point_func draw_point;
   s3v_line_func draw_line;
   s3v_tri_func draw_tri;

   /* Hardware state latched for the pending triangles */
   GLuint cmd;			/* S3VIRGE_CMD_* of the context packet */
   GLuint tri_prim;		/* S3VIRGE_TRI_* */
   GLuint fog_color;
   s3vTextureObjectPtr CurrentTexObj;
   struct s3v_bo *tex_bo;	/* of CurrentTexObj when latched */
   GLuint tex_offset;
   GLuint tex_pitch;
   GLfloat tex_scale_s, tex_scale_t;	/* texels of the stored level */
   GLuint tex_level;
   GLuint tex_cur;			/* index of the bound stored level */

   /* Level and filter selection per primitive with mipmap filters */
   GLboolean tex_lod;
   GLfloat tex_lod_bias, tex_min_lod, tex_max_lod;
   GLfloat tex_lod_thresh;		/* lambda above it minifies */
   GLuint tex_min_filter, tex_mag_filter;	/* S3VIRGE_CMD_FILTER_* */

   struct s3v_renderbuffer *draw_rb;
   struct s3v_renderbuffer *depth_rb;
   struct drm_s3virge_pkt_clip clip;
   GLboolean front_buffer_dirty;
   int texture_depth;

   /* Register blocks of the next triangle packet */
   GLuint *vb;
   GLuint vb_used;		/* dwords */
   GLuint vb_size;		/* dwords */
   GLuint vb_prim;		/* S3VIRGE_TRI_* of the blocks */

   struct s3v_cmdbuf cmdbuf;

   /* Referenced by every submission to wait for all rendering, and
    * alternating per-frame buffers to throttle the command queue
    */
   struct s3v_bo *sync_bo;
   struct s3v_bo *throttle_bo[2];
   unsigned frame;

   driOptionCache optionCache;
};

#define S3V_CONTEXT(ctx)	((s3vContextPtr)(ctx))

static inline struct s3v_renderbuffer *
s3v_renderbuffer(struct gl_renderbuffer *rb)
{
   return (struct s3v_renderbuffer *) rb;
}

static inline s3vTextureObjectPtr
s3v_tex_obj(struct gl_texture_object *tObj)
{
   return (s3vTextureObjectPtr) tObj;
}

/* ZRGB1555 of the engine, X = 0 */
static inline GLuint
s3vPack1555( GLubyte r, GLubyte g, GLubyte b )
{
   return ((r & 0xf8) << 7) | ((g & 0xf8) << 2) | (b >> 3);
}

extern int S3V_DEBUG;

#define DEBUG_VERBOSE_FALLBACK	0x1
#define DEBUG_VERBOSE_IOCTL	0x2
#define DEBUG_VERBOSE_TEXTURE	0x4
#define DEBUG_VERBOSE_DRI	0x8

void s3vFallback( struct gl_context *ctx, GLuint bit, GLboolean mode );
#define FALLBACK( ctx, bit, mode ) s3vFallback( ctx, bit, mode )

void s3v_update_renderbuffers( __DRIcontext *context, __DRIdrawable *drawable );
void s3vPrepareRender( s3vContextPtr vmesa );
const __DRIextension **__driDriverGetExtensions_s3virge(void);

#endif /* _S3V_CONTEXT_H_ */
