/**************************************************************************

Copyright 2000 Silicon Integrated Systems Corp, Inc., HsinChu, Taiwan.
Copyright 2003 Eric Anholt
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
ERIC ANHOLT OR SILICON INTEGRATED SYSTEMS CORP BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Sung-Ching Lin <sclin@sis.com.tw>
 *   Eric Anholt <anholt@FreeBSD.org>
 */

#ifndef _sis_ctx_h_
#define _sis_ctx_h_

#include <stdint.h>
#include "dri_util.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "math/m_matrix.h"
#include "tnl/t_vertex.h"
#include "swrast/s_context.h"
#include "util/xmlconfig.h"

#include "drm-uapi/sis_drm.h"
#include "sis_screen.h"
#include "sis_reg.h"
#include "sis_bo.h"
#include "sis_cmdbuf.h"

/* Flags for software fallback cases:
 */
#define SIS_FALLBACK_TEXTURE		0x0001
#define SIS_FALLBACK_TEXTURE0		0x0002
#define SIS_FALLBACK_TEXTURE1		0x0004
#define SIS_FALLBACK_TEXENV0		0x0008
#define SIS_FALLBACK_TEXENV1		0x0010
#define SIS_FALLBACK_DRAW_BUFFER	0x0020
#define SIS_FALLBACK_STENCIL		0x0040
#define SIS_FALLBACK_WRITEMASK		0x0080
#define SIS_FALLBACK_DISABLE		0x0100
#define SIS_FALLBACK_RENDERMODE		0x0200
#define SIS_FALLBACK_BLEND		0x0400
#define SIS_FALLBACK_CULL		0x0800
#define SIS_FALLBACK_FOG		0x1000
#define SIS_FALLBACK_LOGICOP		0x2000

/* State to be (re-)emitted with the next vertex packet */
#define SIS_UPLOAD_CONTEXT		0x1
#define SIS_UPLOAD_TEX0			0x2
#define SIS_UPLOAD_TEX1			0x4
#define SIS_UPLOAD_CLIP			0x8
#define SIS_UPLOAD_ALL			0xf

/* Use the templated vertex format:
 */
#define TAG(x) sis##x
#include "tnl_dd/t_dd_vertex.h"
#undef TAG

/* Subpixel offsets for window coordinates (triangles):
 */
#define SUBPIXEL_X  (-0.5F)
#define SUBPIXEL_Y  (-0.5F)

#define SIS_MAX_TEXTURE_SIZE		2048
#define SIS_MAX_TEXTURES		2
#define SIS_MAX_TEXTURE_LEVELS		12

/* Texture object, all levels packed into one buffer object */
typedef struct sis_tex_obj {
   struct gl_texture_object base;

   struct sis_bo *bo;
   GLuint offsets[SIS_MAX_TEXTURE_LEVELS];
   GLuint pitches[SIS_MAX_TEXTURE_LEVELS];
   GLuint totalSize;
   GLint firstLevel, lastLevel;
   GLboolean dirty;		/* system images changed */
   GLuint hwformat;		/* TEXEL_* */
   GLenum format;		/* base format for the texture environment */
} sisTexObj, *sisTexObjPtr;

static inline sisTexObjPtr
sis_tex_obj( struct gl_texture_object *tObj )
{
   return (sisTexObjPtr) tObj;
}

/* Texture unit registers, see drm_sis_pkt_texture(_6326) */
struct sis_tex_unit {
   sisTexObjPtr obj;
   GLuint set;
   GLuint mip;
   GLuint border;
   GLuint blend, size, lum;	/* 6326 */
};

/* 3D engine registers, see drm_sis_pkt_context */
typedef struct __GLSiSHardwareRec
{
  GLuint hwCapEnable, hwCapEnable2;	/* Enable Setting */
  GLuint hwZ;				/* Z Setting */
  GLuint hwZBias, hwZMask;
  GLuint hwAlpha;			/* Alpha Setting */
  GLuint hwDstSet, hwDstMask;		/* Destination Setting */
  GLuint hwFog;				/* Fog Setting */
  GLuint hwFogFar, hwFogInverse;	/* Fog Distance setting */
  GLuint hwFogDensity;			/* Fog factor & density */
  GLuint hwStSetting, hwStSetting2;	/* Stencil Setting */
  GLuint hwDstSrcBlend;			/* Blending mode Setting */
  GLuint hwTexEnvColor;			/* Texture Blending Setting */
  GLuint hwTexBlendColor0;
  GLuint hwTexBlendColor1;
  GLuint hwTexBlendAlpha0;
  GLuint hwTexBlendAlpha1;
} __GLSiSHardware;

typedef struct sis_context sisContextRec;
typedef struct sis_context *sisContextPtr;

typedef void (*sis_quad_func)( sisContextPtr, sisVertex *, sisVertex *,
			       sisVertex *, sisVertex * );
typedef void (*sis_tri_func)( sisContextPtr, sisVertex *, sisVertex *,
			      sisVertex * );
typedef void (*sis_line_func)( sisContextPtr, sisVertex *, sisVertex * );
typedef void (*sis_point_func)( sisContextPtr, sisVertex * );

struct sis_renderbuffer {
   struct swrast_renderbuffer base;

   struct sis_bo *bo;
   unsigned int cpp;
   unsigned int pitch;		/* bytes */
   __DRIdrawable *dPriv;

   /* Byte order conversion staging of a mapping, see sis_swap.h */
   GLubyte *map_buffer;
   GLbitfield map_mode;
   GLuint map_row, map_rows;
   GLuint map_x, map_w;

   struct sis_renderbuffer *alpha_rb;	/* 6326: A8 planes of RGB565 */
};

struct sis_framebuffer {
   struct gl_framebuffer base;
   struct sis_renderbuffer *color_rb[2];
   struct sis_renderbuffer *depth_rb;
   struct sis_renderbuffer *alpha_rb;
};

/* Device dependent context state */

struct sis_context
{
  struct gl_context glCtx;
  __DRIcontext *driContext;
  sisScreenPtr sisScreen;

  /* Vertex state */
  GLuint vertex_size;		/* dwords */
  struct tnl_attr_map vertex_attrs[VERT_ATTRIB_MAX];
  GLuint vertex_attr_count;
  GLubyte *verts;		/* points to tnl->clipspace.vertex_buf */
  GLuint vtx_format;		/* SIS_VTX_W/SPEC/UV0/UV1 of the layout */
  GLint coloroffset;		/* dword of the color in a vertex */
  GLint specoffset;		/* dword of the specular color, 0 without */
  GLmatrix ViewportMatrix;

  /* Vertices of the next vertex packet, one primitive type */
  GLuint *vb;
  GLuint vb_used;		/* bytes */
  GLuint vb_size;		/* bytes */
  GLuint vb_prim;		/* SIS_PRIM_* */
  GLuint vb_flags;		/* SIS_VTX_* */

  GLuint NewGLState;
  GLuint Fallback;
  GLuint RenderIndex;
  GLuint dirty;			/* SIS_UPLOAD_* */

  /* HW RGBA layout */
  unsigned int redMask, greenMask, blueMask, alphaMask;

  /* Depth format of the visual, SIS_DEPTH_* */
  unsigned int zFormat;
  GLfloat depth_scale;

  /* Fallback rasterization functions */
  sis_point_func draw_point;
  sis_line_func draw_line;
  sis_tri_func draw_tri;

  GLuint hw_primitive;		/* SIS_PRIM_* */
  GLenum raster_primitive;
  GLenum render_primitive;
  GLboolean flat_shade;
  GLboolean cull_ccw;
  GLboolean is6326;		/* SiS 6326 register layout */
  GLuint cull_faces;		/* 6326 culling: bit n drops (area > 0) == n */
  GLfloat z_scale;		/* window Z to engine Z, also for polygon offset */

  __GLSiSHardware hw;
  struct sis_tex_unit tex[SIS_MAX_TEXTURES];
  GLuint tmu_source[SIS_MAX_TEXTURES];

  /* Current render target */
  struct sis_renderbuffer *draw_rb;
  struct sis_renderbuffer *depth_rb;
  struct drm_sis_pkt_clip clip;
  GLboolean front_buffer_dirty;

  struct sis_cmdbuf cmdbuf;

  /* Referenced by every submission to wait for all rendering, and
   * alternating per-frame buffers to throttle the command queue
   */
  struct sis_bo *sync_bo;
  struct sis_bo *throttle_bo[2];
  unsigned frame;

  /* Configuration cache */
  driOptionCache optionCache;
  GLint texture_depth;
};

#define SIS_CONTEXT(ctx)		((sisContextPtr)(ctx))

static inline struct sis_renderbuffer *
sis_renderbuffer(struct gl_renderbuffer *rb)
{
   return (struct sis_renderbuffer *) rb;
}

#define SISPACKCOLOR565( r, g, b )					\
   ((((r) & 0xf8) << 8) | (((g) & 0xfc) << 3) | (((b) & 0xf8) >> 3))

#define SISPACKCOLOR8888( r, g, b, a )					\
   (((a) << 24) | ((r) << 16) | ((g) << 8) | (b))

extern GLboolean sisCreateContext( gl_api api,
				   const struct gl_config *glVisual,
				   __DRIcontext *driContextPriv,
				   const struct __DriverContextConfig *ctx_config,
				   unsigned *error,
				   void *sharedContextPrivate );
extern void sisDestroyContext( __DRIcontext * );

extern GLboolean sisMakeCurrent( __DRIcontext *driContextPriv,
                                  __DRIdrawable *driDrawPriv,
                                  __DRIdrawable *driReadPriv );

extern GLboolean sisUnbindContext( __DRIcontext *driContextPriv );

/* ================================================================
 * Debugging:
 */
#define DO_DEBUG		1

#if DO_DEBUG
extern int SIS_DEBUG;
#else
#define SIS_DEBUG		0
#endif

#define DEBUG_FALLBACKS		0x01
#define DEBUG_IOCTL		0x02
#define DEBUG_DRI		0x04
#define DEBUG_DUMP		0x08

#endif /* _sis_ctx_h_ */
