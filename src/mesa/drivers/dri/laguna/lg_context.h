/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * Cirrus Logic CL-GD5465 (Laguna3D) DRI2 driver on top of the laguna
 * GEM/TTM kernel interface, structured after the s3v driver by Max Lingua
 * <sunmax@libero.it>.
 */

#ifndef _LG_CONTEXT_H_
#define _LG_CONTEXT_H_

#include <stdint.h>
#include "dri_util.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "math/m_matrix.h"
#include "tnl/t_vertex.h"
#include "swrast/s_context.h"
#include "util/xmlconfig.h"

#include "drm-uapi/laguna_drm.h"
#include "lg_bo.h"
#include "lg_cmdbuf.h"
#include "lg_setup.h"
#include "lg_texheap.h"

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

#define DRI_CONF_TEXTURE_HEAPS_ALL      0
#define DRI_CONF_TEXTURE_HEAPS_CARD     1
#define DRI_CONF_TEXTURE_HEAPS_GART     2
#define DRI_CONF_TEXTURE_HEAPS(def) \
   DRI_CONF_OPT_E(texture_heaps, def, 0, 2, \
                  "Used types of texture memory", \
                  DRI_CONF_ENUM(0, "Video and AGP memory, video memory first") \
                  DRI_CONF_ENUM(1, "Only video memory") \
                  DRI_CONF_ENUM(2, "Only AGP memory, if available"))

#define DRI_CONF_LIGHTMAP_BLEND(def) \
   DRI_CONF_OPT_B(lightmap_blend, def, \
                  "Multiplying blend (lightmaps) as alpha blending of black by 1 - luminance")

#define DRI_CONF_ALPHA_TEST_COLORKEY(def) \
   DRI_CONF_OPT_B(alpha_test_colorkey, def, \
                  "Alpha test of textures with 0 / 1 alpha by the texture colour key")

#define DRI_CONF_FOG_BLEND_SOFTWARE(def) \
   DRI_CONF_OPT_B(fog_blend_software, def, \
                  "Fog of blended primitives by software rasterization, else blending without fog as the vendor driver")

#define DRI_CONF_VRAM_ACCESS_IDLE(def) \
   DRI_CONF_OPT_B(vram_access_idle, def, \
                  "CPU writes and reads of video memory only with the engine idle")

#define DRI_CONF_NO_RAST(def) \
   DRI_CONF_OPT_B(no_rast, def, "Disable 3D acceleration")

#define LG_FALLBACK_TEXTURE		0x1
#define LG_FALLBACK_DRAW_BUFFER		0x2
#define LG_FALLBACK_BLEND		0x4
#define LG_FALLBACK_RENDERMODE		0x8
#define LG_FALLBACK_ALPHA_TEST		0x10
#define LG_FALLBACK_LOGICOP		0x20
#define LG_FALLBACK_COLORMASK		0x40
#define LG_FALLBACK_FOG			0x80
#define LG_FALLBACK_STENCIL		0x100
#define LG_FALLBACK_DISABLE		0x200

#define LG_UPLOAD_CONTEXT		0x1	/* render target, depth buffer */
#define LG_UPLOAD_STATE			0x2	/* render control, fog, dither */
#define LG_UPLOAD_TEXTURE		0x4
#define LG_UPLOAD_ALL			(LG_UPLOAD_CONTEXT | LG_UPLOAD_STATE | \
					 LG_UPLOAD_TEXTURE)

/* Stored texture contents: the images, black with alpha 1 - luminance for
 * multiplying blends, transparent texels in the colour key
 */
#define LG_TEX_IMAGE			0
#define LG_TEX_INVLUM			1
#define LG_TEX_COLORKEY			2
#define LG_TEX_LUM			3

/* Colour key of LG_TEX_COLORKEY textures, RGB888 */
#define LG_COLORKEY			0x00ff00ff

/* Texture size codes 16..512 texels */
#define LG_MIN_TEXTURE_LEVEL		4
#define LG_MAX_TEXTURE_LEVEL		9

/* x y z rhw, RGBA bytes, specular RGB + fog factor bytes, s t */
typedef union {
   struct {
      GLfloat x, y, z, w;
      GLubyte color[4];
      GLubyte specular[4];
      GLfloat s, t;
   } v;
   GLfloat f[8];
   GLuint ui[8];
   GLubyte ub4[8][4];
} lgVertex, *lgVertexPtr;

typedef struct lg_context lgContextRec;
typedef struct lg_context *lgContextPtr;

typedef void (*lg_tri_func)( lgContextPtr, lgVertex *, lgVertex *,
			     lgVertex * );
typedef void (*lg_line_func)( lgContextPtr, lgVertex *, lgVertex * );
typedef void (*lg_point_func)( lgContextPtr, lgVertex * );

typedef struct lg_screen_private {
   unsigned chip;		/* PCI device id */
   unsigned rev;
   uint64_t vram_size;		/* video memory for buffer objects */
   uint64_t vram_avail;		/* of it left beside the scanout reservation */
   uint64_t gtt_size;		/* AGP memory for textures, 0 without */
   int64_t vram_tex;		/* bytes of video memory texture pages */
   struct lg_tex_heap texheap;
   unsigned pitch;		/* global tiled pitch at screen creation */

   __DRIscreen *sPriv;
   struct lg_bo_manager bom;
   driOptionCache optionCache;
} lgScreenPrivate;

/*
 * One stored level: a tiled rectangle at the global pitch inside the
 * texture buffer object, at least 16 texels wide and high.
 */
struct lg_tex_level {
   GLuint offset;		/* bytes into the layout (origin) */
   GLuint wcode, hcode;		/* log2(stored size) - 4 */
   GLuint width, height;	/* of the image, for the coordinates */
};

typedef struct lg_texture_object {
   struct gl_texture_object base;

   struct lg_bo *bo;		/* own (AGP / pool) or the heap page's */
   struct lg_tex_rect rect;	/* video memory: in a heap page */
   GLuint origin;		/* byte offset of the layout in bo */
   GLuint box_w, box_h;		/* video memory layout: bytes, lines */
   GLuint used_frame;		/* context frame + 1 of the last batch using it */
   struct lg_tex_level *levels;
   GLuint allocLevels;		/* entries of levels */
   GLuint numLevels;		/* sampled by the filter */
   GLuint validLevels;		/* uploaded into bo */
   GLuint pitch;		/* the global pitch of the layout */
   GLuint totalSize;
   GLint firstLevel;
   GLuint control;		/* LAGUNA_TEX_FORMAT_* | CLAMP | BILINEAR */
   GLboolean repeat_s, repeat_t;	/* the padding repeats the image */
   GLboolean gtt;		/* bo in AGP / pool memory, levels linear */
   GLboolean fallback;		/* sampler state not expressible */
   GLboolean dirty;		/* system images changed */
   GLuint variant;		/* LG_TEX_* of the stored contents */
   GLuint variant_key;		/* LG_TEX_COLORKEY: lgAlphaTexelKey of it */
   GLuint alpha_state;		/* 0 unknown, 1 alpha only 0 / 1, 2 other */
} lgTextureObject, *lgTextureObjectPtr;

struct lg_renderbuffer {
   struct swrast_renderbuffer base;

   struct lg_bo *bo;
   unsigned int cpp;
   unsigned int pitch;		/* bytes */
   __DRIdrawable *dPriv;

   /* Byte order conversion staging of a mapping, see lg_swap.h */
   GLubyte *map_buffer;
   /* Software store of a renderbuffer the X server gave no buffer */
   GLubyte *scratch;
   size_t scratch_size;
   GLbitfield map_mode;
   GLuint map_row, map_rows;
};

struct lg_framebuffer {
   struct gl_framebuffer base;
   struct lg_renderbuffer *color_rb[2];
   struct lg_renderbuffer *depth_rb;
};

struct lg_context {
   struct gl_context glCtx;
   __DRIcontext *driContext;
   lgScreenPrivate *lgScreen;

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
   GLboolean has_tex;		/* vertices carry s t */

   lg_point_func draw_point;
   lg_line_func draw_line;
   lg_tri_func draw_tri;

   /* Hardware state latched for the pending primitives */
   GLuint render;		/* LAGUNA_REG_RENDER bits */
   GLuint fog_color;		/* RGB888 */
   GLuint blend_src, blend_dst;	/* LAGUNA_REG_BLEND_* of BLEND_CONST */
   GLboolean dither;
   struct lg_setup setup;	/* header flags and texture scale */
   lgTextureObjectPtr CurrentTexObj;
   struct lg_bo *tex_bo;	/* of CurrentTexObj when latched */
   GLuint tex_offset;
   GLuint tex_control;		/* of the bound level */
   GLuint tex_cur;		/* index of the bound stored level */
   GLboolean tex_persp;		/* perspective corrected texturing */

   /* Level selection per primitive with mipmap filters */
   GLboolean tex_lod;
   GLfloat tex_lod_bias, tex_min_lod, tex_max_lod;
   GLfloat tex_lod_thresh;	/* lambda above it minifies */
   GLuint tex_min_filter, tex_mag_filter;	/* LAGUNA_TEX_BILINEAR or 0 */

   /* Blend and alpha test mappings, see lg_state.c */
   GLuint mul_blend;		/* lgMultiplyBlend: black blended by 1 - L / L */
   GLboolean colorkey;		/* alpha test by the texture colour key */
   GLboolean lightmap_blend, alpha_test_colorkey;	/* driconf */
   GLboolean vram_access_idle;	/* driconf */
   GLboolean fog_blend_software;	/* driconf */
   GLboolean draw_none;		/* depth or alpha test GL_NEVER */
   GLuint alpha_key;		/* lgAlphaTexelKey of the alpha test */

   /* Scissor rectangle in buffer rows top to bottom, x0 <= x < x1 */
   GLint clip_x0, clip_x1, clip_y0, clip_y1;

   struct lg_renderbuffer *draw_rb;
   struct lg_renderbuffer *depth_rb;
   GLboolean ctx_depth;		/* the last context packet bound depth */
   GLboolean front_buffer_dirty;
   int texture_depth;
   int texture_heaps;

   /* Hardware primitive packets of the next LAGUNA_PKT_PRIM */
   GLuint *vb;
   GLuint vb_used;		/* dwords */
   GLuint vb_size;		/* dwords */

   struct lg_cmdbuf cmdbuf;

   /* Referenced by every submission to wait for all rendering, and
    * alternating per-frame buffers to throttle the command queue
    */
   struct lg_bo *sync_bo;
   struct lg_bo *throttle_bo[2];
   unsigned frame;

   driOptionCache optionCache;
};

#define LG_CONTEXT(ctx)	((lgContextPtr)(ctx))

static inline struct lg_renderbuffer *
lg_renderbuffer(struct gl_renderbuffer *rb)
{
   return (struct lg_renderbuffer *) rb;
}

static inline lgTextureObjectPtr
lg_tex_obj(struct gl_texture_object *tObj)
{
   return (lgTextureObjectPtr) tObj;
}

extern int LG_DEBUG;

#define DEBUG_VERBOSE_FALLBACK	0x1
#define DEBUG_VERBOSE_IOCTL	0x2
#define DEBUG_VERBOSE_TEXTURE	0x4
#define DEBUG_VERBOSE_DRI	0x8
#define DEBUG_VERBOSE_PRIM	0x10

void lgFallback( struct gl_context *ctx, GLuint bit, GLboolean mode );
#define FALLBACK( ctx, bit, mode ) lgFallback( ctx, bit, mode )

void lg_update_renderbuffers( __DRIcontext *context, __DRIdrawable *drawable );
void lgPrepareRender( lgContextPtr lmesa );
const __DRIextension **__driDriverGetExtensions_laguna(void);

#endif /* _LG_CONTEXT_H_ */
