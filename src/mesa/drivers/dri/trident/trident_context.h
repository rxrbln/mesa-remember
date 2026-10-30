/* SPDX-License-Identifier: MIT */
/*
 * Trident 3DImage 9750/9850 classic DRI context.
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * Rasterizer-only chip: Mesa tnl does transform, lighting and clipping, the
 * driver queues screen-space triangles as packets for the trident kernel
 * driver, which validates and programs the engine (after the s3v driver).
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

#include "drm-uapi/trident_drm.h"
#include "trident_bo.h"
#include "trident_cmdbuf.h"
#include "trident_setup.h"

struct trident_context;
typedef struct trident_context trident_context, *tridentContextPtr;

#include "trident_screen.h"

/* Hardware state to emit before the next triangles */
#define TRIDENT_UPLOAD_CONTEXT		0x1
#define TRIDENT_UPLOAD_ALL		TRIDENT_UPLOAD_CONTEXT

/* primitive counters printed at context destroy with TRIDENT_DEBUG_STATS */
enum {
	TRIDENT_STAT_HW_LINE,
	TRIDENT_STAT_HW_POINT,
	TRIDENT_STAT_SW_TRI,
	TRIDENT_STAT_SW_LINE,
	TRIDENT_STAT_SW_POINT,
	TRIDENT_STAT_FALLBACK,
	TRIDENT_STAT_COUNT
};

#define TRIDENT_FALLBACK_TEXTURE	0x0001
#define TRIDENT_FALLBACK_DRAW_BUFFER	0x0002
#define TRIDENT_FALLBACK_STENCIL	0x0004
#define TRIDENT_FALLBACK_RENDER_MODE	0x0008
#define TRIDENT_FALLBACK_LOGICOP	0x0010
#define TRIDENT_FALLBACK_BLEND		0x0020	/* blend the engine lacks */
#define TRIDENT_FALLBACK_ALPHA_TEST	0x0040	/* fragment alpha the engine lacks */
#define TRIDENT_FALLBACK_FOG		0x0080
#define TRIDENT_FALLBACK_COLORMASK	0x0100
#define TRIDENT_FALLBACK_SPECULAR	0x0200
#define TRIDENT_FALLBACK_CLIP		0x0400	/* scissor, viewport off target */
#define TRIDENT_FALLBACK_DEPTH		0x0800	/* depth test without buffer */
#define TRIDENT_FALLBACK_DISABLE	0x1000
#define TRIDENT_FALLBACK_VERTEX		0x2000	/* vertex colours of this draw */

/* GL state groups that invalidate vertex/render choices */
#define _TRIDENT_NEW_RENDER (_NEW_LINE | _NEW_POINT | _NEW_POLYGON |	\
			     _NEW_LIGHT | _NEW_PROGRAM | _NEW_POLYGONSTIPPLE)

/* The tnl-built vertex (see trident_vb.c): window-space position with 1/w,
 * a packed diffuse dword (0xAARRGGBB as a host value) and texcoord s, t.
 */
typedef union {
	struct {
		GLfloat x, y, z, w;
		GLuint color;
		GLuint specular;	/* 0x00RRGGBB */
		GLfloat fog;		/* factor, clipped unclamped */
		GLfloat s, t;
	} v;
	GLfloat f[9];
	GLuint ui[9];
	GLubyte ub4[9][4];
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
	unsigned int pitch;		/* bytes */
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

/* Texels drawn: alpha test (func, ref) and, with cut, alpha >= 0.5 */
struct trident_key_req {
	GLboolean on;
	GLenum func;
	GLfloat ref;
	GLboolean cut;
};

struct trident_texture_object {
	struct gl_texture_object base;
	struct trident_bo *bo;		/* the levels one after the other, target format */
	GLuint log2w, log2h;
	GLuint scale;			/* small texture enlarged 2^scale times */
	GLuint first_level;		/* of the state: base level, MIN_LOD */
	GLuint base_level;		/* first level in bo */
	GLuint levels;			/* in bo */
	GLuint cpp;
	GLboolean dirty;		/* system image changed */
	/* texel alpha of the levels last scanned (8888 images) */
	GLboolean scanned;
	GLuint scan_base, scan_levels;
	GLboolean alpha_opaque, alpha_binary;
	/* texels failing the key request were written as key */
	struct trident_key_req key_req;
	GLboolean keyed;
	GLuint key;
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

	GLuint Fallback;
	GLuint stat[TRIDENT_STAT_COUNT];	/* TRIDENT_DEBUG_STATS */
	GLboolean stats;			/* TRIDENT_DEBUG_STATS */
	double stat_bil_area, stat_bil_min_area;
	void (*swsetup_start)(struct gl_context *ctx);	/* Render.Start in fallback */
	GLuint NewGLState;
	GLuint dirty;			/* TRIDENT_UPLOAD_* */
	GLuint RenderIndex;

	/* vertex building (trident_vb.c); window transform with baked y-flip */
	GLfloat ViewportMatrix[16];
	struct tnl_attr_map vertex_attrs[VERT_ATTRIB_MAX];
	GLuint vertex_attr_count;
	GLuint vertex_size;		/* dwords */
	GLboolean vertex_tex;		/* the vertices carry s, t */
	GLubyte *verts;			/* tnl->clipspace.vertex_buf */

	GLuint cpp;

	trident_point_func draw_point;
	trident_line_func draw_line;
	trident_tri_func draw_tri;

	GLboolean cull_neg_area, cull_pos_area;
	GLenum render_primitive;
	GLenum reduced_primitive;

	/* state latched for the pending triangles (context packet) */
	GLuint zfunc;			/* TRIDENT_ZCMP_* */
	GLuint ctx_flags;		/* TRIDENT_CTX_* */
	GLuint blend_src, blend_dst;	/* TRIDENT_BLEND_* */
	GLuint alpha_func, alpha_ref;
	GLuint tex_levels;
	GLboolean depth_test;
	GLboolean const_alpha;		/* one alpha per triangle, see tris */
	GLboolean modulate_white;	/* modulate drawn as replace: white colours only */
	GLboolean two_pass;		/* modulate under blending through the strip */
	GLboolean pass_specular;	/* textured: extra specular pass */
	GLboolean pass_fog;		/* textured: extra fog pass */
	GLboolean fold_fog;		/* textured, black fog: colour times f */
	GLboolean fold_white;		/* ... of a replace texture, as modulate */
	GLboolean fog_fold_dark;	/* driconf: fold within one step of black */
	GLboolean exact_color_centers;	/* driconf: colours shifted to GL centres */
	GLboolean fast_minify;		/* driconf: minified triangles nearest */
	GLboolean min_linear, mag_linear;	/* GL filters of the texture */
	GLboolean filter_per_tri;	/* choose the filter per triangle */
	GLboolean untex_fog;		/* untextured fog, the factor as alpha */
	GLboolean add_specular;		/* untextured: specular added to the colour */
	GLboolean vertex_spec, vertex_fog;	/* in the hardware vertex */
	GLuint fog_color;		/* 0x00RRGGBB */
	GLuint rop;			/* with TRIDENT_CTX_LOGIC_OP */
	GLboolean scissor;
	GLuint clip_x0, clip_y0, clip_x1, clip_y1;
	struct trident_bo *strip_bo;	/* TRIDENT_STRIP_SIZE scratch of the two passes */
	GLboolean vertex_alpha_read;	/* the state depends on the vertex alpha */
	GLboolean assume_alpha_one;	/* state built for vertex alpha 1 */
	GLboolean modulate_read;	/* the state depends on white colours */
	GLboolean assume_white;		/* state built for white: modulate as replace */
	struct trident_key_req key_req;	/* of the current texture */
	GLboolean tex_keyed;
	GLuint tex_key;
	struct tr_setup_state setup;
	struct trident_texture_object *CurrentTexObj;
	struct trident_bo *tex_bo;	/* of CurrentTexObj when latched */

	struct trident_renderbuffer *draw_rb;
	struct trident_renderbuffer *depth_rb;
	GLboolean front_buffer_dirty;

	/* setup words of the next triangle or line packet */
	GLuint vb_kind;			/* TRIDENT_VB_* */
	GLboolean hw_lines, hw_points;	/* the engine draws them in this state */
	GLboolean vtx_ok;		/* small triangles may take the vertex setup */
	GLboolean alpha_threshold;	/* driconf: key partial alpha when blended */
	GLboolean vertex_alpha_untextured;	/* driconf, see trident_resolve_alpha */
	GLboolean drop_texture;		/* this state draws untextured */
	GLuint *vb;
	GLuint vb_used;			/* dwords */
	GLuint vb_size;			/* dwords */
	/* specular and fog pass words of a TRIDENT_VB_MULTI batch */
	GLuint *vb_pass[2];
	GLuint vb_pass_used[2];
	GLuint vb_pass_size[2];

	struct trident_cmdbuf cmdbuf;
	driOptionCache optionCache;
};

#define TRIDENT_CONTEXT(ctx)	((tridentContextPtr)(ctx))

#define TRIDENT_VB_TRI		0
#define TRIDENT_VB_LINES	1
#define TRIDENT_VB_POINTS	2
#define TRIDENT_VB_VTX		3	/* small triangles, vertex setup */
#define TRIDENT_VB_MULTI	4	/* textured with specular or fog passes */

/* Queue the pending triangles before the state they were drawn with changes */
#define FLUSH_BATCH(tmesa)						\
do {									\
	if ((tmesa)->vb_used)						\
		tridentFlushVertices(tmesa);				\
} while (0)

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
void tridentUpdateHwState(struct gl_context *ctx);
void tridentDDInitStateFuncs(struct gl_context *ctx);
void tridentDDInitState(tridentContextPtr tmesa);
void tridentCalcViewport(struct gl_context *ctx);
void tridentDDInitSpanFuncs(struct gl_context *ctx);
void tridentInitTextureFuncs(struct dd_function_table *functions);
void tridentInitRenderbufferFuncs(struct dd_function_table *functions);
void tridentInitIoctlFuncs(struct dd_function_table *functions);
void tridentFlushVertices(tridentContextPtr tmesa);
void tridentFlushCmdBuf(tridentContextPtr tmesa);
void tridentWaitRenderbuffer(tridentContextPtr tmesa,
			     struct trident_renderbuffer *rb, GLbitfield mode);
GLboolean tridentReserveVertices(tridentContextPtr tmesa, GLuint ndw);

#define FALLBACK(tmesa, bit, mode) tridentFallback(tmesa, bit, mode)
void tridentFallback(tridentContextPtr tmesa, GLuint bit, GLboolean mode);

#endif
