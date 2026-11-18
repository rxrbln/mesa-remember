/* SPDX-License-Identifier: MIT */
/*
 * DEC TGA / TGA2 classic DRI context.
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * Span engine: Mesa tnl does transform, lighting and clipping, the driver
 * sets up triangles and walks their edges on the CPU as the vendor GL does
 * (docs/tga/3D-NOTES.md) and queues spans, lines and fills as packets for
 * the tga kernel driver, which writes the engine registers.
 */
#ifndef __TGA_CONTEXT_H__
#define __TGA_CONTEXT_H__

#include <stdint.h>
#include "dri_util.h"

#include "main/mtypes.h"
#include "main/macros.h"
#include "util/xmlconfig.h"
#include "swrast/s_context.h"
#include "tnl/t_context.h"
#include "tnl/t_vertex.h"

#include "drm-uapi/tga_drm.h"
#include "tga_bo.h"
#include "tga_cmdbuf.h"

struct tga_context;
typedef struct tga_context tga_context, *tgaContextPtr;

#include "tga_screen.h"

#define TGA_UPLOAD_STATE		0x1

#define TGA_FALLBACK_TEXTURE		0x0001
#define TGA_FALLBACK_DRAW_BUFFER	0x0002
#define TGA_FALLBACK_STENCIL		0x0004
#define TGA_FALLBACK_RENDER_MODE	0x0008
#define TGA_FALLBACK_BLEND		0x0010
#define TGA_FALLBACK_ALPHA_TEST		0x0020
#define TGA_FALLBACK_FOG		0x0040
#define TGA_FALLBACK_SPECULAR		0x0080
#define TGA_FALLBACK_DEPTH_MASK		0x0100	/* no Z write mask register known */
#define TGA_FALLBACK_STIPPLE		0x0200
#define TGA_FALLBACK_SMOOTH		0x0400	/* antialiased primitives */
#define TGA_FALLBACK_DISABLE		0x0800

#define _TGA_NEW_RENDER (_NEW_LINE | _NEW_POINT | _NEW_POLYGON |	\
			 _NEW_LIGHT | _NEW_PROGRAM | _NEW_POLYGONSTIPPLE)

/* The tnl-built vertex: window position (z scaled to the depth buffer),
 * packed diffuse 0xAARRGGBB as a host value */
typedef union {
	struct {
		GLfloat x, y, z, w;
		GLuint color;
	} v;
	GLfloat f[5];
	GLuint ui[5];
} tgaVertex, *tgaVertexPtr;

typedef void (*tga_tri_func)(tgaContextPtr, tgaVertexPtr, tgaVertexPtr,
			     tgaVertexPtr);
typedef void (*tga_line_func)(tgaContextPtr, tgaVertexPtr, tgaVertexPtr);
typedef void (*tga_point_func)(tgaContextPtr, tgaVertexPtr);

struct tga_renderbuffer {
	struct swrast_renderbuffer base;
	struct tga_bo *bo;
	unsigned int cpp;
	unsigned int pitch;		/* bytes */
	__DRIdrawable *dPriv;
	/* CPU Z buffers without stencil: the word's top byte is a clear
	 * generation, other generations read as zclear (0: no tags) */
	GLuint zgen;
	GLuint zclear;
	GLuint zresolved;		/* generation all words carry */
};

struct tga_framebuffer {
	struct gl_framebuffer base;
	struct tga_renderbuffer *color_rb[2];
	struct tga_renderbuffer *depth_rb;
};

static inline struct tga_renderbuffer *
tga_renderbuffer(struct gl_renderbuffer *rb)
{
	return (struct tga_renderbuffer *)rb;
}

struct tga_context {
	struct gl_context glCtx;
	__DRIcontext *driContext;
	tgaScreenPtr screen;

	GLuint Fallback;
	GLuint NewGLState;
	GLuint dirty;			/* TGA_UPLOAD_* */
	GLuint RenderIndex;
	void (*swsetup_start)(struct gl_context *ctx);

	/* vertex building (tga_vb.c), window transform with baked y flip */
	GLfloat ViewportMatrix[16];
	struct tnl_attr_map vertex_attrs[VERT_ATTRIB_MAX];
	GLuint vertex_attr_count;
	GLuint vertex_size;		/* dwords */
	GLubyte *verts;

	tga_point_func draw_point;
	tga_line_func draw_line;
	tga_tri_func draw_tri;

	GLboolean cull_neg_area, cull_pos_area;
	GLenum render_primitive;
	GLenum reduced_primitive;

	/* state of the next STATE packet */
	GLuint mode;			/* TGA_MODE_* without interpolation bits */
	GLuint rop;
	GLuint planemask;
	GLuint stencil;			/* stencil mode register */
	GLuint stencil_ref;
	GLboolean dither;
	GLboolean flat;			/* GL_FLAT */
	GLboolean depth_test;		/* with a depth buffer */
	GLboolean depth_write;
	GLboolean hw_z;			/* Z planes test, else the CPU */
	GLuint zfunc;			/* GL depth function, CPU path */
	GLuint state_mode;		/* mode of the STATE in the batch */
	GLboolean state_valid;

	/* drawing area of the target: scissor and target bounds */
	GLint clip_x0, clip_y0, clip_x1, clip_y1;	/* x1, y1 exclusive */

	struct tga_renderbuffer *draw_rb;
	struct tga_renderbuffer *depth_rb;
	GLboolean front_buffer_dirty;
	GLboolean swrast_rendering;	/* maps for swrast span rendering */

	/* TGA_DEBUG_STATS: per frame triangle and span load */
	GLboolean stats;
	unsigned stat_frames, stat_tris, stat_spans, stat_full, stat_states;
	uint64_t stat_pix_in, stat_pix_pass;

	uint32_t *zmap;			/* CPU mapping of a system memory depth buffer */
	GLuint zpitch;			/* words */

	struct tga_cmdbuf cmdbuf;
	driOptionCache optionCache;
};

#define TGA_CONTEXT(ctx)	((tgaContextPtr)(ctx))

struct __DriverContextConfig;

GLboolean tgaCreateContext(gl_api api, const struct gl_config *glVisual,
			   __DRIcontext *driContextPriv,
			   const struct __DriverContextConfig *ctx_config,
			   unsigned *error, void *sharedContextPrivate);
void tgaDestroyContext(__DRIcontext *driContextPriv);
GLboolean tgaMakeCurrent(__DRIcontext *, __DRIdrawable *, __DRIdrawable *);
GLboolean tgaUnbindContext(__DRIcontext *);
void tga_update_renderbuffers(__DRIcontext *, __DRIdrawable *);
void tgaPrepareRender(tgaContextPtr);
void tgaUpdateDrawBuffer(struct gl_context *ctx);

void tgaInitVB(struct gl_context *ctx);
void tgaFreeVB(struct gl_context *ctx);
GLboolean tgaSetVertexFormat(struct gl_context *ctx);
void tgaInitTriFuncs(struct gl_context *ctx);
void tgaChooseRenderState(struct gl_context *ctx);
void tgaUpdateHwState(struct gl_context *ctx);
void tgaDDInitStateFuncs(struct gl_context *ctx);
void tgaDDInitState(tgaContextPtr tmesa);
void tgaCalcViewport(struct gl_context *ctx);
void tgaDDInitSpanFuncs(struct gl_context *ctx);
void tgaInitRenderbufferFuncs(struct dd_function_table *functions);
void tgaInitIoctlFuncs(struct dd_function_table *functions);
void tgaInitDriverFuncs(struct dd_function_table *functions);
const char *tgaGetRendererString(tgaScreenPtr screen);

void tgaFlushCmdBuf(tgaContextPtr tmesa);
uint32_t *tgaPrimPacket(tgaContextPtr tmesa, unsigned type, unsigned ndw);
void tgaWaitRenderbuffer(tgaContextPtr tmesa, struct tga_renderbuffer *rb);
void tgaResolveDepth(struct tga_renderbuffer *rb);

struct tga_renderbuffer *tga_create_renderbuffer(mesa_format format,
						 __DRIdrawable *driDrawPriv);

#define FALLBACK(tmesa, bit, mode) tgaFallback(tmesa, bit, mode)
void tgaFallback(tgaContextPtr tmesa, GLuint bit, GLboolean mode);
void tgaDDValidateState(struct gl_context *ctx);
void tgaBitmap(struct gl_context *ctx, GLint px, GLint py, GLsizei width,
	       GLsizei height, const struct gl_pixelstore_attrib *unpack,
	       const GLubyte *bitmap);

#endif
