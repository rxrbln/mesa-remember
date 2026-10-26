/*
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
 * THE AUTHORS AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

/**
 * \file pm2_context.h
 * Context of the Permedia 2 DRI2 driver: Mesa software T&L feeding the
 * Delta setup unit of the TI TVP4020 / 3Dlabs Permedia 2 through the glint
 * kernel driver.
 */

#ifndef PM2_CONTEXT_H
#define PM2_CONTEXT_H

/* driconf texture_depth */
#define DRI_CONF_TEXTURE_DEPTH_FB	0
#define DRI_CONF_TEXTURE_DEPTH_32	1
#define DRI_CONF_TEXTURE_DEPTH_16	2
#define DRI_CONF_TEXTURE_DEPTH_FORCE_16	3
#define DRI_CONF_TEXTURE_DEPTH(def) \
   DRI_CONF_OPT_E(texture_depth, def, 0, 3, \
                  "Texture color depth", \
                  DRI_CONF_ENUM(0, "Prefer frame buffer color depth") \
                  DRI_CONF_ENUM(1, "Prefer 32 bits per texel") \
                  DRI_CONF_ENUM(2, "Prefer 16 bits per texel") \
                  DRI_CONF_ENUM(3, "Force 16 bits per texel"))

#include <stdbool.h>
#include "dri_util.h"
#include "main/mtypes.h"
#include "swrast/s_context.h"
#include "tnl/t_vertex.h"
#include "util/xmlconfig.h"

#include "pm2_bo.h"
#include "pm2_cmdbuf.h"
#include "pm2_screen.h"

/* Software fallbacks of whole primitives, see pm2_tris.c for the names */
#define PM2_FALLBACK_TEXTURE		0x0001
#define PM2_FALLBACK_DRAW_BUFFER	0x0002
#define PM2_FALLBACK_SPECULAR		0x0004
#define PM2_FALLBACK_RENDER_MODE	0x0008
#define PM2_FALLBACK_BLEND		0x0010
#define PM2_FALLBACK_TEXENV		0x0020
#define PM2_FALLBACK_ALPHA_TEST		0x0040
#define PM2_FALLBACK_STENCIL		0x0080
#define PM2_FALLBACK_DISABLE		0x0100
#define PM2_FALLBACK_TEXLOD		0x0200

/* Hardware state groups to emit, all are lost with each submission */
#define PM2_UPLOAD_TARGET	0x0001
#define PM2_UPLOAD_FB		0x0002
#define PM2_UPLOAD_LB		0x0004
#define PM2_UPLOAD_SCISSOR	0x0008
#define PM2_UPLOAD_SHADE	0x0010
#define PM2_UPLOAD_TEX		0x0020
#define PM2_UPLOAD_ALPHA	0x0040
#define PM2_UPLOAD_ALL		0x007f

/* Hardware vertex built by t_vertex, floats */
#define PM2_V_X		0
#define PM2_V_Y		1
#define PM2_V_Z		2
#define PM2_V_W		3	/* 1 / clip w */
#define PM2_V_R		4
#define PM2_V_G		5
#define PM2_V_B		6
#define PM2_V_A		7
#define PM2_V_F		8	/* fog blend factor */
#define PM2_V_S		9
#define PM2_V_T		10
#define PM2_V_Q		11
#define PM2_V_S1	12	/* Permedia 3 texture unit 1 */
#define PM2_V_T1	13
#define PM2_V_Q1	14
#define PM2_V_SIZE	15
#define PM2_V_R3	11	/* 3D textures: s, t, r, q from PM2_V_S */
#define PM2_V_Q3	12

/* Window system buffers have the origin at the top left corner, the
 * offsets move GL pixel centers to the Delta sample points.
 * needs hw test: Delta sample point (0 assumes pixel centers at +0.5)
 */
#define PM2_X_OFFSET	0.0f
#define PM2_Y_OFFSET	0.0f

/* 2048 texels per side (TextureReadMode, PRM p.267), one level per side */
#define PM2_MAX_TEXTURE_LEVELS	12

struct pm2_renderbuffer {
   struct swrast_renderbuffer base;
   struct pm2_bo *bo;
   GLuint pitch;		/* bytes */
   GLuint cpp;
   GLuint hw_pitch;		/* pixels, 0 if not a partial product width */
   GLboolean stencil;		/* 15 bit depth with the stencil bit 15 */
   GLboolean z24s8;		/* Permedia 3: 24 bit depth, 8 bit stencil above */
   GLboolean stencil_view;	/* the stencil bit of a depth_rb with stencil */
   __DRIdrawable *dPriv;

   /* converted copy while mapped */
   GLubyte *map_buffer;
   GLbitfield map_mode;
   GLuint map_x, map_y, map_w, map_h;	/* buffer rows, top to bottom */
};

struct pm2_framebuffer {
   struct gl_framebuffer base;
   struct pm2_renderbuffer *color_rb[2];	/* front, back */
   struct pm2_renderbuffer *depth_rb;
   struct pm2_renderbuffer *stencil_rb;	/* view of depth_rb's bo */
};

static inline struct pm2_renderbuffer *
pm2_renderbuffer(struct gl_renderbuffer *rb)
{
   return (struct pm2_renderbuffer *) rb;
}

/* One stored mipmap level of a texture */
struct pm2_tex_level {
   GLuint offset;		/* bytes into the buffer object */
   GLuint pitch;		/* texels, a partial product width */
   GLuint width_log2, height_log2;
   GLboolean subpatch;		/* stored in 32x32 texel patches */
};

typedef struct pm2_texture {
   struct gl_texture_object base;

   struct pm2_bo *bo;
   GLboolean dirty;		/* images changed since the upload */
   GLboolean hw_ok;		/* the hardware can sample it */
   GLuint hw_format;		/* PM2_FMT_* */
   GLuint texel_size;		/* PM2_TEXEL_* */
   GLuint cpp;
   GLboolean no_alpha;		/* alpha reads as 1 */
   GLenum base_format;		/* of the base level */
   GLint first_level;		/* GL level of level[0] */
   GLuint num_levels;
   GLboolean is3d;		/* Permedia 3: the base level, both read units */
   GLuint hw_type;		/* Permedia 3 TextureReadMode type: 2 UYVY, 3 YUYV */
   GLuint depth_log2;		/* 3D: of the stored slices */
   GLuint chain_levels;		/* 3D: levels of the GL texture */
   struct pm2_tex_level level[PM2_MAX_TEXTURE_LEVELS];
   GLuint size;			/* bytes of all levels */
} pm2TexObj;

static inline pm2TexObj *
pm2_texture(struct gl_texture_object *t)
{
   return (pm2TexObj *) t;
}

typedef struct pm2_context pm2ContextRec, *pm2ContextPtr;

typedef struct pm2_vertex {
   GLfloat f[PM2_V_SIZE];
} pm2Vertex;

typedef void (*pm2_tri_func)(pm2ContextPtr, pm2Vertex *, pm2Vertex *,
                             pm2Vertex *);
typedef void (*pm2_line_func)(pm2ContextPtr, pm2Vertex *, pm2Vertex *);
typedef void (*pm2_point_func)(pm2ContextPtr, pm2Vertex *);

/* Register values of the long term state, emitted per group */
struct pm2_hw_state {
   GLuint fb_read_mode;
   GLuint fb_write_mode;
   GLuint fb_hw_write_mask;
   GLuint dither_mode;
   GLuint alpha_blend_mode;	/* Permedia 3: AlphaBlendColorMode */
   GLuint alpha_blend_alpha_mode;	/* Permedia 3 */
   GLuint logical_op_mode;

   GLuint lb_read_mode;
   GLuint lb_format;
   GLuint lb_write_mode;
   GLuint window;
   GLuint depth_mode;
   GLuint stencil_mode;
   GLuint stencil_data;

   GLuint scissor_mode;
   GLuint scissor_min, scissor_max;

   GLuint color_dda_mode;
   GLuint delta_mode;
   GLuint fog_mode;
   GLuint fog_color;

   GLuint texture_address_mode;	/* Permedia 3: TextureCoordMode */
   GLuint texture_color_mode;	/* Permedia 3: composite color mode 0 */
   GLuint texture_alpha_mode;	/* Permedia 3: composite alpha mode 0 */
   GLuint texture_index_mode;	/* Permedia 3: TextureIndexMode0 */
   GLuint texture_lod_bias;	/* Permedia 3: TextureLODBiasS/T */
   GLuint texture_lod_range;	/* Permedia 3: LodRange0/1 */
   GLuint texture_index_mode1;	/* Permedia 3: TextureIndexMode1 */
   GLuint texture_color_mode1;	/* Permedia 3: composite color mode 1 */
   GLuint texture_alpha_mode1;	/* Permedia 3: composite alpha mode 1 */
   GLuint texture_app_mode;	/* Permedia 3: TextureApplicationMode, 0 composite */
   GLuint texture_env_color;
   GLuint texture_factor[2];	/* Permedia 3 composite constants, GL_COMBINE */
   GLuint texture_border[2];	/* Permedia 3 border colors of the units */	/* Permedia 3 */
   GLuint texture_data_format;	/* Permedia 3: TextureFilterMode */

   GLuint yuv_mode;
   GLuint alpha_test_mode;	/* Permedia 3 */
   GLuint chroma_lower, chroma_upper;
};

/* GL alpha test emulation, see pm2_state.c */
enum pm2_alpha_test {
   PM2_ALPHA_OFF,		/* no test or always passing */
   PM2_ALPHA_CPU,		/* alpha constant per primitive, decided on the CPU */
   PM2_ALPHA_CHROMA,		/* texel alpha tested by the chroma unit */
};

struct pm2_context {
   struct gl_context glCtx;	/* first, the context pointers convert */

   __DRIcontext *driContext;
   pm2ScreenPtr screen;
   GLboolean pm3;		/* Permedia 3 registers */

   GLuint new_gl_state;		/* _NEW_* since the last state update */
   GLuint new_render_state;	/* _NEW_* since the render functions were chosen */
   GLuint dirty;		/* PM2_UPLOAD_* */
   GLuint Fallback;
   GLuint RenderIndex;
   GLenum render_primitive;
   GLenum raster_primitive;

   /* t_vertex setup */
   struct tnl_attr_map vertex_attrs[VERT_ATTRIB_MAX];
   GLuint vertex_attr_count;
   GLuint vertex_size;		/* bytes */
   GLubyte *verts;
   GLuint setup_index;
   GLboolean tex_has_q;
   GLuint tex_q;		/* float index of q: PM2_V_Q, PM2_V_Q3 for 3D */
   GLfloat hw_viewport[16];

   /* per primitive software paths */
   pm2_point_func draw_point;
   pm2_line_func draw_line;
   pm2_tri_func draw_tri;
   GLboolean sw_active;		/* swrast rendering started for fallback primitives */

   /* Delta vertex stores: the vertex each holds, valid for slot_gen */
   const pm2Vertex *slot[3];
   GLuint slot_valid[3];
   GLuint slot_gen;
   GLboolean slot_reuse;	/* vertices are not changed between primitives */
   GLuint draw_cmd;		/* Render bits of the Draw commands */
   GLboolean depth_enabled;
   GLboolean fog_enabled;
   GLuint cull;			/* 1 back, 2 front faces */
   GLboolean front_ccw;
   GLboolean alpha_varies;	/* varying alpha changes the result */

   /* Permedia 3 texture unit 1, with unit 0 (GL units 0 and 1) */
   pm2TexObj *tex1;
   GLboolean tex1_enabled;
   GLboolean tex1_has_q;
   GLfloat tex1_period_s, tex1_period_t;
   GLfloat tex1_off_s, tex1_off_t;
   GLfloat tex1_k;		/* Permedia 3 S1, T1, Q1 scale */
   GLfloat aa_point_size;	/* Permedia 3 point table loaded for */
   GLuint aa_point_s;
   GLboolean tex_lod_tri;	/* LOD per triangle in LOD/LOD1, both units mipmap filtered */
   GLuint tex1_levels;		/* levels in slots 12-15 */
   GLfloat tex1_level0_w, tex1_level0_h;
   GLfloat tex1_lod_bias;
   GLboolean tex_mipmap1;

   /* bound texture */
   pm2TexObj *tex;
   GLboolean tex_enabled;
   GLboolean tex_lod;		/* the level or filter follows the primitive's LOD */
   GLint tex_level;		/* bound level, -1 for none */
   GLboolean tex_bilinear;	/* filter of the bound level */
   GLint tex_want_level;	/* level and filter the next primitive needs */
   GLboolean tex_want_bilinear;
   GLboolean tex_min_linear, tex_mag_linear, tex_mipmap;
   GLint tex_min_level, tex_max_level;	/* stored levels usable */
   GLfloat tex_min_lod, tex_max_lod, tex_lod_bias;
   GLuint tex_wrap;		/* TextureReadMode wrap bits */
   /* wrap periods in map units: 1 repeat, 2 mirrored repeat, 0 clamps */
   GLfloat tex_period_s, tex_period_t;
   GLfloat tex_k;		/* Permedia 3 S, T, Q scale */
   GLfloat tex_scale_s, tex_scale_t;	/* texcoord to texels */
   GLint texture_depth;		/* DRI_CONF_TEXTURE_DEPTH_*, FB resolved */
   GLboolean subpatch;		/* subpatched textures: kernel and driconf */
   GLfloat tex_off_s, tex_off_t;	/* repeat offset in hardware units */
   GLboolean tex_3d;		/* Permedia 3 3D texture, r on unit 1 */
   GLfloat tex_period_r;
   GLfloat tex_off_r;
   GLfloat tex_level0_w, tex_level0_h;

   /* alpha test */
   enum pm2_alpha_test alpha_test;
   GLenum alpha_func;
   GLubyte alpha_ref;
   GLboolean alpha_modulate;	/* fragment alpha = texel alpha * vertex alpha */
   GLubyte alpha_scaled;	/* vertex alpha the chroma bounds were set for */

   /* draw buffer, rows top to bottom */
   int width, height;
   struct pm2_renderbuffer *draw_rb;
   struct pm2_renderbuffer *depth_rb;
   GLboolean front_buffer_dirty;

   struct pm2_hw_state hw;
   struct pm2_cmdbuf cmdbuf;
   struct pm2_bo *sync_bo;
   struct pm2_bo *throttle_bo[2];
   unsigned frame;

   driOptionCache optionCache;
};

#define PM2_CONTEXT(ctx)	((pm2ContextPtr)(ctx))
#define PM2_VERTEX(pm2, e)	((pm2Vertex *) ((pm2)->verts + (e) * (pm2)->vertex_size))

GLboolean pm2CreateContext(gl_api api, const struct gl_config *mesaVis,
                           __DRIcontext *driContextPriv,
                           const struct __DriverContextConfig *ctx_config,
                           unsigned *error, void *sharedContextPrivate);
void pm2DestroyContext(__DRIcontext *driContextPriv);
void pm2_update_renderbuffers(__DRIcontext *context, __DRIdrawable *drawable);
void pm2PrepareRender(pm2ContextPtr pm2);

				/* pm2_render.c */
void pm2FlushCmdBuf(pm2ContextPtr pm2);
void pm2FlushFrame(pm2ContextPtr pm2);
void pm2WaitRenderbuffer(pm2ContextPtr pm2, struct pm2_renderbuffer *rb,
                         GLbitfield mode);
uint32_t *pm2AllocRegs(pm2ContextPtr pm2, unsigned ndw);
void pm2CommitRegs(pm2ContextPtr pm2, const uint32_t *end);
int pm2AddBo(pm2ContextPtr pm2, struct pm2_bo *bo, uint32_t flags);
void pm2InitRenderFuncs(struct dd_function_table *functions);

				/* pm2_state.c */
void pm2InitState(pm2ContextPtr pm2);
void pm2DDInitStateFuncs(struct gl_context *ctx);
void pm2UpdateHwState(struct gl_context *ctx);
void pm2EmitState(pm2ContextPtr pm2);
void pm2UpdateDrawBuffer(struct gl_context *ctx);
void pm2UpdateViewport(struct gl_context *ctx);
void pm2UpdateAlphaTest(pm2ContextPtr pm2);
void pm3_emit_target(pm2ContextPtr pm2, int ci, uint32_t offset, int di,
                     GLuint dcpp, GLuint pitch, GLuint width, GLuint height,
                     GLuint cpp);

				/* pm2_tris.c */
void pm2InitTriFuncs(struct gl_context *ctx);
void pm2Fallback(pm2ContextPtr pm2, GLuint bit, GLboolean mode);
void pm2SwFinish(pm2ContextPtr pm2);
#define FALLBACK(pm2, bit, mode)	pm2Fallback(pm2, bit, mode)

				/* pm2_tex.c */
GLuint pm2_pp_width(GLuint w);
void pm2InitTextureFuncs(struct dd_function_table *functions);
GLboolean pm2UpdateTexture(pm2ContextPtr pm2);
void pm2EmitTexture(pm2ContextPtr pm2);
GLboolean pm2SelectTexLevel(pm2ContextPtr pm2, GLfloat lod);
GLfloat pm2TriangleLod(pm2ContextPtr pm2, const pm2Vertex *v0,
                       const pm2Vertex *v1, const pm2Vertex *v2);
GLfloat pm2LineLod(pm2ContextPtr pm2, const pm2Vertex *v0,
                   const pm2Vertex *v1);

				/* pm3_tex.c */
GLboolean pm3_tex_format(pm2TexObj *t, mesa_format format);
GLboolean pm3UpdateTexture(pm2ContextPtr pm2, pm2TexObj *t);
void pm3EmitTexture(pm2ContextPtr pm2);
GLboolean pm2_tex_validate(pm2ContextPtr pm2, pm2TexObj *t);
GLboolean pm3UpdateTextures(pm2ContextPtr pm2);

				/* pm2_span.c */
struct pm2_renderbuffer *pm2_create_renderbuffer(mesa_format format,
                                                 __DRIdrawable *driDrawPriv);
void pm2InitRenderbufferFuncs(struct dd_function_table *functions);
void pm2DDInitSpanFuncs(struct gl_context *ctx);

#define DO_DEBUG		1
#if DO_DEBUG
extern int PM2_DEBUG;
#else
#define PM2_DEBUG		0
#endif

#define DEBUG_FALLBACKS		0x01
#define DEBUG_IOCTL		0x02
#define DEBUG_DRI		0x04
#define DEBUG_SYNC		0x08
#define DEBUG_TEX		0x10

#endif
