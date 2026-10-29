/* SPDX-License-Identifier: MIT */
/*
 * Trident 3DImage 9750/9850 classic DRI context.
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * Rasterizer-only chip: Mesa tnl/swrast do T&L, clipping, viewport and the
 * fragment fallbacks; we emit triangles + state to the GE via trident_cmd.
 */
#ifndef __TRIDENT_CONTEXT_H__
#define __TRIDENT_CONTEXT_H__

#include <stdint.h>
#include "dri_util.h"

#include "main/mtypes.h"
#include "main/macros.h"
#include "util/u_math.h"
#include "util/xmlconfig.h"
#include "swrast/s_context.h"
#include "tnl/t_context.h"
#include "tnl/t_vertex.h"

#include "trident_cmd.h"
#include "trident_bo.h"
#include "trident_cmdbuf.h"

struct trident_context;
typedef struct trident_context trident_context, *tridentContextPtr;

#include "trident_screen.h"

/* dirty / fallback flags */
#define TRIDENT_NEW_STATE	0x0001
#define TRIDENT_NEW_CLIP	0x0002
#define TRIDENT_NEW_CONTEXT	0x0004
#define TRIDENT_NEW_ALL		0x0007

#define TRIDENT_FALLBACK_TEXTURE	0x0001
#define TRIDENT_FALLBACK_DRAW_BUFFER	0x0002
#define TRIDENT_FALLBACK_READ_BUFFER	0x0004
#define TRIDENT_FALLBACK_STENCIL	0x0008
#define TRIDENT_FALLBACK_RENDER_MODE	0x0010
#define TRIDENT_FALLBACK_LOGICOP	0x0020
#define TRIDENT_FALLBACK_DEPTH		0x0040	/* no hardware depth buffer */
#define TRIDENT_FALLBACK_BLEND		0x0080	/* no verified hardware blend */
#define TRIDENT_FALLBACK_DISABLE	0x0100

/* GL state groups that invalidate vertex/render choices */
#define _TRIDENT_NEW_RENDER (_NEW_LINE | _NEW_POINT | _NEW_POLYGON |	\
			     _NEW_LIGHT | _NEW_PROGRAM | _NEW_POLYGONSTIPPLE)
#define _TRIDENT_NEW_VERTEX (_NEW_TEXTURE | _NEW_LIGHT | _NEW_PROGRAM |	\
			     _NEW_FOG | _NEW_POLYGON)

/* hardware shadow state words emitted to the GE (3D-NOTES render-state table) */
typedef struct {
	uint32_t cmd_c4;	/* [obj+0xC4] topology/fill/z-func	*/
	uint32_t cmd_c8;	/* [obj+0xC8] blend/alpha fields		*/
	uint32_t mode_e8;	/* [obj+0xE8] cull/blend-enable		*/
	uint32_t mode_ec;	/* [obj+0xEC]				*/
	uint32_t mode_f0;	/* [obj+0xF0] fog mode			*/
	uint32_t mode_f4;	/* [obj+0xF4]				*/
	uint32_t mode_e4;	/* second dispatcher mode word		*/
} trident_hw_state;

/* The tnl-built vertex (see trident_vb.c): window-space position, a packed
 * BGRA diffuse dword (little-endian 0xAARRGGBB == hardware ARGB) and an
 * optional texcoord pair.  trident_tris.c converts it to struct tr_vertex.
 */
typedef union {
	struct {
		GLfloat x, y, z, w;	/* 0..3: EMIT_4F_VIEWPORT	*/
		GLuint color;		/* 4: EMIT_4UB_4F_BGRA		*/
		GLfloat u, v;		/* 5,6: EMIT_2F (textured)	*/
	} v;
	GLfloat f[7];
	GLuint ui[7];
	GLubyte ub4[7][4];
} tridentVertex, *tridentVertexPtr;

typedef void (*trident_tri_func)(tridentContextPtr, tridentVertexPtr,
				 tridentVertexPtr, tridentVertexPtr);
typedef void (*trident_line_func)(tridentContextPtr, tridentVertexPtr,
				  tridentVertexPtr);
typedef void (*trident_point_func)(tridentContextPtr, tridentVertexPtr);

struct trident_renderbuffer {
	struct swrast_renderbuffer base;
	struct trident_bo *bo;
	unsigned int cpp;
	unsigned int pitch;	/* bytes */
	__DRIdrawable *dPriv;
	/* staging for a byte-swapped mapped span, see trident_span.c */
	uint8_t *map_buffer;
	GLbitfield map_mode;
	GLuint map_row, map_rows;
};

struct trident_framebuffer {
	struct gl_framebuffer base;
	struct trident_renderbuffer *color_rb[2];
	struct trident_renderbuffer *depth_rb;
};

struct trident_texture_object {
	struct gl_texture_object base;
	struct trident_bo *bo;
	GLuint totalSize;
	GLuint pitch;			/* bytes per row in the VRAM copy	*/
	GLboolean dirty;
	GLint widthLog2, heightLog2;
	GLint textureFormat;
	struct tr_texture hwdesc;	/* built for tr_3d_tex (trident_tex.c)	*/
};

static inline struct trident_renderbuffer *
trident_renderbuffer(struct gl_renderbuffer *rb)
{
	return (struct trident_renderbuffer *)rb;
}

static inline struct trident_texture_object *
trident_tex_obj(struct gl_texture_object *t)
{
	return (struct trident_texture_object *)t;
}

struct trident_context {
	struct gl_context glCtx;
	__DRIcontext *driContext;
	tridentScreenPtr screen;

	GLuint new_state;		/* TRIDENT_NEW_*			*/
	GLuint NewGLState;		/* _NEW_* accumulated for the pipeline	*/
	GLuint dirty;
	GLuint Fallback;
	GLuint RenderIndex;

	/* vertex building (trident_vb.c); window transform with baked y-flip */
	GLfloat ViewportMatrix[16];
	struct tnl_attr_map vertex_attrs[VERT_ATTRIB_MAX];
	GLuint vertex_attr_count;
	GLuint vertex_size;		/* in dwords				*/
	GLuint specoffset;
	GLbitfield64 tnl_index_bitset;
	GLubyte *verts;			/* tnl->clipspace.vertex_buf		*/

	GLuint cpp;
	trident_hw_state hw;

	struct trident_texture_object *CurrentTexObj[2];

	trident_point_func draw_point;
	trident_line_func draw_line;
	trident_tri_func draw_tri;

	GLboolean cull_neg_area, cull_pos_area;
	GLenum render_primitive;	/* GL primitive being rendered		*/
	GLenum reduced_primitive;	/* points/lines/triangles		*/
	GLuint hw_primitive;		/* current GE primitive class		*/

	struct trident_renderbuffer *draw_rb;
	struct trident_renderbuffer *depth_rb;
	uint32_t draw_offset;		/* VRAM gpu_addr of the draw target	*/
	GLboolean front_buffer_dirty;

	struct trident_cmdbuf cmdbuf;
	driOptionCache optionCache;
};

#define TRIDENT_CONTEXT(ctx)	((tridentContextPtr)(ctx))

struct __DriverContextConfig;

GLboolean tridentCreateContext(gl_api api, const struct gl_config *glVisual,
			       __DRIcontext *driContextPriv,
			       const struct __DriverContextConfig *ctx_config,
			       unsigned *error, void *sharedContextPrivate);
void tridentDestroyContext(__DRIcontext *driContextPriv);
GLboolean tridentMakeCurrent(__DRIcontext *, __DRIdrawable *, __DRIdrawable *);
GLboolean tridentUnbindContext(__DRIcontext *);
void trident_update_renderbuffers(__DRIcontext *, __DRIdrawable *);
void tridentPrepareRender(tridentContextPtr);
void tridentUpdateDrawBuffer(struct gl_context *ctx);

/* from the other framework files */
void tridentInitVB(struct gl_context *ctx);
void tridentFreeVB(struct gl_context *ctx);
void tridentInitTriFuncs(struct gl_context *ctx);
void tridentChooseRenderState(struct gl_context *ctx);
void tridentDDInitStateFuncs(struct gl_context *ctx);
void tridentDDInitState(tridentContextPtr tmesa);
void tridentDDUpdateHWState(struct gl_context *ctx);
void tridentCalcViewport(struct gl_context *ctx);
void tridentEmitRenderTarget(tridentContextPtr tmesa);
void tridentDDInitSpanFuncs(struct gl_context *ctx);
void tridentInitTextureFuncs(struct dd_function_table *functions);
void tridentInitRenderbufferFuncs(struct dd_function_table *functions);
void tridentFlushCmdBuf(tridentContextPtr tmesa);

#define FALLBACK(tmesa, bit, mode) tridentFallback(tmesa, bit, mode)
void tridentFallback(tridentContextPtr tmesa, GLuint bit, GLboolean mode);

#endif
