/* SPDX-License-Identifier: MIT */
/*
 * 3Dlabs Wildcat II classic DRI driver (drm/wildcat2, GBM/KMS)
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#ifndef WILDCAT2_CONTEXT_H
#define WILDCAT2_CONTEXT_H

#include "dri_util.h"
#include "main/mtypes.h"
#include "main/renderbuffer.h"
#include "swrast/s_context.h"
#include "util/driconf.h"
#include "util/u_endian.h"

#include "wildcat2_bo.h"
#include "wildcat2_hw.h"

/* storage of DRM XRGB8888: B, G, R, X bytes, the packed format of that order on this host */
#if UTIL_ARCH_BIG_ENDIAN
#define WC2_FORMAT_XRGB	MESA_FORMAT_X8R8G8B8_UNORM
#define WC2_FORMAT_ARGB	MESA_FORMAT_A8R8G8B8_UNORM
#else
#define WC2_FORMAT_XRGB	MESA_FORMAT_B8G8R8X8_UNORM
#define WC2_FORMAT_ARGB	MESA_FORMAT_B8G8R8A8_UNORM
#endif
/* the depth/stencil word: Z in bits 8..31, stencil in 0..7 (inf) */
#define WC2_FORMAT_ZS	MESA_FORMAT_Z24_UNORM_S8_UINT

/*
 * GA parameters of the vertices: 0x000 (identity or P x MV), 0x220 (fog
 * P^-1 or MV), 0x2f0, the normal matrix, texgen and clip planes, lights
 * and materials (wildcat2_tcl.c)
 */
struct wc2_ga {
	bool tcl;
	uint32_t m000[16], m220[16], m2f0[16];
	uint32_t nrm[9];
	uint32_t texgen[16];
	unsigned texgen_words;
	uint32_t clip[24];
	uint32_t lights[1 + 22 * MAX_LIGHTS];
	unsigned light_words;
	uint32_t mat[2][5][4];
};

/* words of all wc2_ga blocks */
#define WC2_TCL_WORDS	(3 * 17 + 10 + 17 + 27 + 1 + 22 * MAX_LIGHTS + 2 * 19)

struct wc2_screen {
	__DRIscreen *dri;
	int fd;
	uint64_t family, cls, memsize, units, planes;
	bool ucode;
	bool hw_accum;		/* accumulation buffer in the tile heap (driconf) */
	const struct wc2_build *build;	/* GA tables of the loaded microcode, NULL: no 3D */
	struct wc2_bo *screen_bo[2];	/* screens A and B handed out to images */
	struct wc2_tex_obj *resident;	/* textures with levels in texture memory */
	driOptionCache optionCache;
};

/* __DRIimage: a buffer object with the display's layout */
struct __DRIimageRec {
	struct wc2_bo *bo;
	int width, height;
	int pitch;		/* bytes */
	int dri_format;		/* __DRI_IMAGE_FORMAT_* */
	uint32_t fourcc;
	mesa_format format;
	void *loader_private;
	int x, y;		/* origin of a DRI2 back buffer rectangle in its screen */
};

struct wc2_renderbuffer {
	struct swrast_renderbuffer base;
	__DRIimage *image;	/* colour: window buffers from the image loader */
	struct wc2_bo *bo;	/* depth/stencil: the layout buffer of the screens */
	int pitch;
	int x, y;		/* origin of the window's rectangle in bo */
	GLubyte *soft;		/* depth/stencil of a window not on a screen */
	GLubyte *swapped;	/* big-endian copy of a mapped depth buffer */
	GLbitfield map_mode;
	GLuint map_x, map_y, map_w, map_h;
};

static inline struct wc2_renderbuffer *wc2_renderbuffer(struct gl_renderbuffer *rb)
{
	return (struct wc2_renderbuffer *)rb;
}

#define WC2_FALLBACK_TEXTURE	(1 << 0)
#define WC2_FALLBACK_FOG	(1 << 1)
#define WC2_FALLBACK_TARGET	(1 << 2)
#define WC2_FALLBACK_RASTER	(1 << 3)	/* stipple, smooth, unfilled, two-side */
#define WC2_FALLBACK_BLEND	(1 << 4)
#define WC2_FALLBACK_RENDERMODE	(1 << 5)
#define WC2_FALLBACK_SPECULAR	(1 << 6)
#define WC2_FALLBACK_POINT	(1 << 7)
#define WC2_FALLBACK_DISABLE	(1 << 8)

struct wc2_context {
	struct gl_context ctx;	/* first: the Mesa context */
	struct wc2_screen *screen;
	__DRIcontext *dri;
	driOptionCache optionCache;

	/* command buffer of one submit */
	uint32_t *cmd;
	unsigned cmd_count, cmd_size;
	uint32_t prim;		/* open GA begin code or 0 */
	int vtx_hdr;		/* index of the open vertex packet or -1 */
	uint32_t vtx_word;	/* vertex packet header of the open primitive */
	bool destroying;	/* in wc2_destroy_context */
	bool imaging;		/* the imaging subset (dri_imaging) */
	bool imaging_board;	/* its convolution on the GA */
	bool unfilled;		/* a polygon mode other than FILL */
	uint32_t color;		/* last colour attribute in this primitive */
	bool color_valid;
	GLfloat tc[4];		/* last texture coordinate attribute */
	bool tc_valid;
	unsigned tc_size;	/* texture coordinates in the vertex: 0, 2, 3 or 4 */

	struct wc2_hwstate hw;	/* state for the next draw */
	bool hw_dirty;		/* hw differs from the stream */
	bool hw_pending;	/* submitted, not waited for */
	int target;		/* screen rendered into: 0 A, 1 B, -1 none */
	int ox, oy;		/* origin of the drawable in that screen */

	struct wc2_ga ga;	/* GA parameters as sent (wildcat2_tcl.c) */
	bool tcl_capable;	/* the state can run on the GA */
	bool tcl_suspend;	/* a VB Mesa transforms: clip-space selectors */
	unsigned vtx_max;	/* vertices per 74 packet (driconf wildcat2_vtx_max) */
	int edge;		/* the GA's current edge flag, -1 unknown */
	bool alpha_buffer;

	GLuint fallback;
	GLuint vertex_size;
	void (*swsetup_start)(struct gl_context *ctx);
};

static inline struct wc2_context *wc2_context(struct gl_context *ctx)
{
	return (struct wc2_context *)ctx;
}

GLboolean wc2_create_context(gl_api api, const struct gl_config *visual,
			     __DRIcontext *dri, const struct __DriverContextConfig *cfg,
			     unsigned *error, void *share);
void wc2_destroy_context(__DRIcontext *dri);
GLboolean wc2_make_current(__DRIcontext *dri, __DRIdrawable *draw, __DRIdrawable *read);
GLboolean wc2_unbind_context(__DRIcontext *dri);
void wc2_update_buffers(struct wc2_context *wctx, __DRIdrawable *drawable);
void wc2_validate(struct gl_context *ctx);
struct wc2_renderbuffer *wc2_create_renderbuffer(mesa_format format);
uint32_t wc2_layout_pitch(uint32_t width);
const __DRIextension **__driDriverGetExtensions_wildcat2(void);

/* wildcat2_cmd.c */
bool wc2_cmd_init(struct wc2_context *wctx);
void wc2_cmd_fini(struct wc2_context *wctx);
void wc2_cmd_space(struct wc2_context *wctx, unsigned n);
void wc2_cmd_flush(struct wc2_context *wctx);
void wc2_cmd_flush_image(struct wc2_context *wctx);
void wc2_cmd_finish(struct wc2_context *wctx);
void wc2_emit_state(struct wc2_context *wctx);
void wc2_prim_begin(struct wc2_context *wctx, uint32_t begin);
void wc2_prim_end(struct wc2_context *wctx);
void wc2_emit_vertex(struct wc2_context *wctx, const GLfloat *pos, uint32_t color,
		     const GLfloat *tc);
void wc2_clear(struct gl_context *ctx, GLbitfield mask);

/* wildcat2_tcl.c */
bool wc2_tcl_capable(struct gl_context *ctx);
bool wc2_tcl_vb_ok(struct gl_context *ctx);
void wc2_tcl_selectors(struct gl_context *ctx, struct wc2_hwstate *hw, uint32_t f);
bool wc2_tcl_build(struct gl_context *ctx, bool tcl, struct wc2_ga *ga);
void wc2_tcl_emit_blocks(struct wc2_context *wctx, const struct wc2_ga *ga, bool force);
bool wc2_tcl_emit(struct gl_context *ctx, bool tcl);

static inline void wc2_out(struct wc2_context *wctx, uint32_t w)
{
	wctx->cmd[wctx->cmd_count++] = w;
}

/* wildcat2_state.c */
void wc2_init_state(struct wc2_context *wctx);
void wc2_update_hw_state(struct gl_context *ctx);
void wc2_fallback(struct wc2_context *wctx, GLuint bit, bool on);

/* wildcat2_screen.c */
uint32_t wc2_accum_location(struct wc2_screen *ws);

/* wildcat2_pixel.c */
bool wc2_accum_clear(struct gl_context *ctx);
void wc2_init_pixel_funcs(struct dd_function_table *functions);

/* wildcat2_tex.c */
struct dd_function_table;
void wc2_init_texture_funcs(struct dd_function_table *functions);
bool wc2_tex_state(struct gl_context *ctx, struct wc2_hwstate *hw, uint32_t *flags);

/* wildcat2_tris.c */
void wc2_init_tri_funcs(struct gl_context *ctx);
void wc2_tris_fallback(struct gl_context *ctx, bool on);

#endif
