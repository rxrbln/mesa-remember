/*
 * Copyright 2001 by Alan Hourihane.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission to use, copy, modify, distribute, and sell this software and its
 * documentation for any purpose is hereby granted without fee, provided that
 * the above copyright notice appear in all copies and that both that
 * copyright notice and this permission notice appear in supporting
 * documentation, and that the name of Alan Hourihane not be used in
 * advertising or publicity pertaining to distribution of the software without
 * specific, written prior permission.  Alan Hourihane makes no representations
 * about the suitability of this software for any purpose.  It is provided
 * "as is" without express or implied warranty.
 *
 * ALAN HOURIHANE DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE,
 * INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS, IN NO
 * EVENT SHALL ALAN HOURIHANE BE LIABLE FOR ANY SPECIAL, INDIRECT OR
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE,
 * DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
 * TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 *
 * Authors:  Alan Hourihane, <alanh@tungstengraphics.com>
 *
 */

#ifndef _GAMMA_CONTEXT_H_
#define _GAMMA_CONTEXT_H_

#include <stdbool.h>
#include "dri_util.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "swrast/s_context.h"
#include "tnl/t_vertex.h"
#include "util/list.h"
#include "util/xmlconfig.h"
#include "util/driconf.h"

#include "drm-uapi/glint_drm.h"
#include "gamma_regs.h"
#include "gamma_screen.h"
#include "gamma_bo.h"
#include "gamma_cmdbuf.h"

#define GAMMA_TEX_MAXLEVELS	GLINT_TEX_MAXLEVELS	/* 2K x 2K */
#define GAMMA_MAX_TEXTURE_SIZE	2048

/* Reasons to disable hardware rasterization */
#define GAMMA_FALLBACK_TEXTURE	0x0001
#define GAMMA_FALLBACK_TARGET	0x0002	/* no hardware render target */
#define GAMMA_FALLBACK_DEPTH	0x0004	/* depth buffer not in the LB */
#define GAMMA_FALLBACK_STENCIL	0x0008
#define GAMMA_FALLBACK_RENDERMODE 0x0010
#define GAMMA_FALLBACK_FOG	0x0020
#define GAMMA_FALLBACK_TRI	0x0040	/* unfilled, two-sided or specular */
#define GAMMA_FALLBACK_BLEND	0x0080
#define GAMMA_FALLBACK_DISABLE	0x0100

/* State to be emitted before the next primitive.  Every submission starts
 * with the engine in its reset state, so all of it is emitted again.
 */
#define GAMMA_UPLOAD_TARGET	0x0001
#define GAMMA_UPLOAD_BASE	0x0002	/* constant geometry state */
#define GAMMA_UPLOAD_MODES	0x0004	/* raster and fragment unit modes */
#define GAMMA_UPLOAD_VIEWPORT	0x0008
#define GAMMA_UPLOAD_CLIP	0x0010
#define GAMMA_UPLOAD_STIPPLE	0x0020
#define GAMMA_UPLOAD_TEX0	0x0040
#define GAMMA_UPLOAD_ALL	0x007f

/* Upper bound of the dwords of gammaEmitBaseline() */
#define GAMMA_BASELINE_DWORDS	(2 * 128)

typedef struct gamma_texture_object {
   struct gl_texture_object base;

   /* All levels are stored in one LB buffer object */
   struct gamma_bo *bo;
   GLuint offsets[GAMMA_TEX_MAXLEVELS];
   GLuint totalSize;
   GLint firstLevel, lastLevel;
   GLuint log2Width, log2Height;
   GLboolean dirty;			/* system images changed */
   struct list_head lru;		/* on the screen LRU while it has a bo */

   uint32_t TextureAddressMode;
   uint32_t TextureReadMode;
   uint32_t TextureColorMode;
   uint32_t TextureFilterMode;
   uint32_t TextureFormat;
   uint32_t TextureBorderColor;
} gammaTextureObject, *gammaTextureObjectPtr;

static inline gammaTextureObjectPtr
gamma_tex_obj(struct gl_texture_object *obj)
{
   return (gammaTextureObjectPtr) obj;
}

struct gamma_renderbuffer {
   struct swrast_renderbuffer base;

   struct gamma_bo *bo;
   unsigned int cpp;
   unsigned int pitch;		/* bytes of a row as seen by the CPU */
   unsigned int hw_pitch;	/* pixels of a row as addressed by the engine */
   __DRIdrawable *dPriv;

   /* Staging of mappings that need conversion or have no CPU view */
   GLubyte *map_buffer;
   GLbitfield map_mode;
   GLuint map_row, map_rows;
};

static inline struct gamma_renderbuffer *
gamma_renderbuffer(struct gl_renderbuffer *rb)
{
   return (struct gamma_renderbuffer *) rb;
}

struct gamma_framebuffer {
   struct gl_framebuffer base;
   struct gamma_renderbuffer *color_rb[2];
   struct gamma_renderbuffer *depth_rb;	/* LB depth, NULL for software */
};

/* Raster and fragment unit registers, see GAMMA_UPLOAD_MODES */
struct gamma_hw_modes {
   uint32_t AlphaTestMode;
   uint32_t AlphaBlendMode;
   uint32_t FBReadMode;
   uint32_t DitherMode;
   uint32_t LogicalOpMode;
   uint32_t FBHardwareWriteMask;
   uint32_t LBWriteMode;
   uint32_t LBReadMode;
   uint32_t LBReadFormat;
   uint32_t DepthMode;
   uint32_t DeltaMode;
   uint32_t ColorDDAMode;
   uint32_t GeometryMode;
   uint32_t AntialiasMode;
   uint32_t PointMode;
   uint32_t LineMode;
   uint32_t TriangleMode;
   uint32_t AreaStippleMode;
   uint32_t ScissorMode;
   uint32_t ScissorMinXY;
   uint32_t ScissorMaxXY;
   uint32_t LineWidth;
   uint32_t LineWidthOffset;
   uint32_t PointSize;
   GLfloat AAlineWidth;
   GLfloat AApointSize;
   GLfloat PolygonOffsetBias;
   GLfloat PolygonOffsetFactor;
};

struct gamma_context;
typedef struct gamma_context gammaContextRec;
typedef struct gamma_context *gammaContextPtr;

struct gamma_context {
   struct gl_context glCtx;
   __DRIcontext *driContext;
   gammaScreenPtr gammaScreen;

   GLuint NewGLState;
   GLuint dirty;
   GLuint Fallback;
   GLuint RenderIndex;

   struct gamma_cmdbuf cmdbuf;

   /* Current render target */
   struct gamma_renderbuffer *draw_rb;
   struct gamma_renderbuffer *depth_rb;
   GLboolean front_buffer_dirty;

   /* Primitive assembly, hw_primitive is the open Begin type or 0 */
   GLuint hw_primitive;
   GLenum render_primitive;
   GLuint Begin;

   /* Hardware vertices built with t_vertex */
   GLubyte *verts;
   GLuint vertex_size;		/* dwords */
   GLuint vertex_tex;		/* texture coordinates per vertex, 0, 2 or 4 */
   struct tnl_attr_map vertex_attrs[VERT_ATTRIB_MAX];
   GLuint vertex_attr_count;

   /* Texturing */
   gammaTextureObjectPtr CurrentTexObj;

   /* Register shadows */
   struct gamma_hw_modes modes;
   uint32_t AreaStipple[32];
   GLfloat ViewportScale[3];
   GLfloat ViewportOffset[3];
   uint32_t TextureEnvColor;
   GLuint DepthSize;		/* bits of the depth buffer */

   /* Referenced by every submission to wait for all rendering, and
    * alternating per-frame buffers to throttle the command queue
    */
   struct gamma_bo *sync_bo;
   struct gamma_bo *throttle_bo[2];
   unsigned frame;

   driOptionCache optionCache;
};

#define GAMMA_CONTEXT(ctx)	((gammaContextPtr)(ctx))

#define DO_DEBUG		1
#if DO_DEBUG
extern int GAMMA_DEBUG;
#else
#define GAMMA_DEBUG		0
#endif

#define DEBUG_VERBOSE_MSG	0x01
#define DEBUG_VERBOSE_DRI	0x02
#define DEBUG_VERBOSE_IOCTL	0x04
#define DEBUG_VERBOSE_TEXTURE	0x08
#define DEBUG_VERBOSE_FALLBACK	0x10

/* Register write helpers, see gamma_cmdbuf_regs_begin() */
#define OUT(p, reg, val)	((p) = gamma_out((p), Glint##reg##Tag, (val)))
#define OUTF(p, reg, val)	((p) = gamma_out((p), Glint##reg##Tag, fui(val)))

static inline uint32_t
gammaPackColor(GLubyte r, GLubyte g, GLubyte b, GLubyte a)
{
   return PACK_COLOR_8888(a, r, g, b);
}

/* gamma_xmesa.c */
void gamma_update_renderbuffers(__DRIcontext *context, __DRIdrawable *drawable);
void gammaPrepareRender(gammaContextPtr gmesa);
const __DRIextension **__driDriverGetExtensions_glint(void);

/* gamma_context.c */
GLboolean gammaCreateContext(gl_api api, const struct gl_config *mesaVis,
                             __DRIcontext *driContextPriv,
                             const struct __DriverContextConfig *ctx_config,
                             unsigned *error, void *sharedContextPrivate);
void gammaDestroyContext(__DRIcontext *driContextPriv);

/* gamma_dd.c */
const char *gammaGetRendererString(const gammaScreenRec *screen);
void gammaInitDriverFuncs(struct dd_function_table *functions);

/* gamma_inithw.c */
void gammaInitHW(gammaContextPtr gmesa);
GLboolean gammaEmitBaseline(gammaContextPtr gmesa);

/* gamma_state.c */
void gammaDDInitStateFuncs(struct gl_context *ctx);
void gammaValidateState(struct gl_context *ctx);
void gammaUpdateDrawBuffer(struct gl_context *ctx);
GLboolean gammaEmitState(gammaContextPtr gmesa, unsigned ndw);
GLboolean gammaPitchSupported(unsigned pitch);

/* gamma_span.c */
struct gamma_renderbuffer *gamma_create_renderbuffer(mesa_format format,
                                                     __DRIdrawable *driDrawPriv);
void gammaInitRenderbufferFuncs(struct dd_function_table *functions);
void gammaDDInitSpanFuncs(struct gl_context *ctx);

/* gamma_tex.c */
void gammaInitTextureFuncs(struct dd_function_table *functions);
void gammaDestroyTexObj(gammaContextPtr gmesa, gammaTextureObjectPtr t);

/* gamma_texstate.c */
void gammaUpdateTextureState(struct gl_context *ctx);

/* gamma_texmem.c */
int gammaUploadTexImages(gammaContextPtr gmesa, gammaTextureObjectPtr t);
void gammaReleaseTextures(gammaContextPtr gmesa);

#endif /* _GAMMA_CONTEXT_H_ */
