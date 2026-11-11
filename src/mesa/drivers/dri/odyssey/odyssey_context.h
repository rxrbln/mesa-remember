/* SPDX-License-Identifier: MIT */
/*
 * SGI VPro (Odyssey) classic DRI driver
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#ifndef ODYSSEY_CONTEXT_H
#define ODYSSEY_CONTEXT_H

#include <stdbool.h>
#include <stdint.h>

#include "dri_util.h"
#include "main/mtypes.h"
#include "math/m_vector.h"
#include "swrast/s_context.h"
#include "util/driconf.h"
#include "util/u_endian.h"

#include "util/list.h"
#include "util/simple_mtx.h"
#include "util/u_queue.h"
#include "drm-uapi/odyssey_drm.h"
#include "odyssey_bo.h"
#include "odyssey_hw.h"

/* staging layout of DRM_ODYSSEY_XFER ODYSSEY_FMT_RGBA8888: bytes R, G, B, A */
#if UTIL_ARCH_BIG_ENDIAN
#define ODY_FORMAT_RGBA		MESA_FORMAT_A8B8G8R8_UNORM
#define ODY_FORMAT_RGBX		MESA_FORMAT_X8B8G8R8_UNORM
#else
#define ODY_FORMAT_RGBA		MESA_FORMAT_R8G8B8A8_UNORM
#define ODY_FORMAT_RGBX		MESA_FORMAT_R8G8B8X8_UNORM
#endif

/*
 * Render targets: GL windows are WINDOW objects drawn in the screen's
 * double-buffered main layer as IRIX does (memory reference 2a); GLX
 * pbuffers and other offscreen buffers BOARD objects of the pbuffer layout
 * (3D 12e, T): 8 bytes per pixel, depth and stencil in the pixel (I).
 */
#define ODY_RT_CPP		8

struct ody_screen {
	__DRIscreen *dri;
	int fd;
	uint64_t board, board_mem, tex_mem, max_submit_dw;
	uint64_t fc_cpu;		/* ODYSSEY_PARAM_FC_CPU, ~0: none */
	uint64_t submit_flags;		/* ODYSSEY_PARAM_SUBMIT_FLAGS */
	uint32_t main_depth;		/* DRM_ODYSSEY_SCREEN depth: 32, 16, 8, 0 unknown */
	/* ConfigFb extras: E3, E4 hold 24-bit accumulation (texture reference 5) */
	uint32_t extra_code, extra_base[ODYSSEY_SCREEN_EXTRAS], extra_pitch16[ODYSSEY_SCREEN_EXTRAS];
	bool ucode;
	bool stereo;			/* DRM_ODYSSEY_SCREEN: stereo video format at screen creation */
	uint32_t buzz;			/* ODYSSEY_PARAM_BUZZ: major << 8 | minor */
	bool fast_clear_off;		/* ODYSSEY_FAST_CLEAR=0 (GL_ODY_FAST_CLEAR) */
	char renderer[64];		/* GL_RENDERER */
	/* board memory: bytes of our BOARD objects against tex_mem, textures in LRU order */
	uint64_t board_used;
	simple_mtx_t lru_lock;
	struct list_head lru;
	driOptionCache optionCache;
};

#define ODY_BUF_RIGHT		(ODYSSEY_BUF_FRONT_RIGHT | ODYSSEY_BUF_BACK_RIGHT)
#define ODY_BUF_FRONT		(ODYSSEY_BUF_FRONT_LEFT | ODYSSEY_BUF_FRONT_RIGHT)
#define ODY_BUF_BACK		(ODYSSEY_BUF_BACK_LEFT | ODYSSEY_BUF_BACK_RIGHT)

/*
 * Board variants (variants reference 4): Buzz A minor 1 keeps the copy and
 * stencil workarounds, Buzz B takes the larger tiles and strips
 */
static inline bool ody_buzz_b(const struct ody_screen *os)
{
	return (os->buzz >> 8) >= 1;
}

static inline bool ody_buzz_a1(const struct ody_screen *os)
{
	return os->buzz == 0x001;
}

/* pixel path and depth/stencil descriptor words traced for the 32, 16 and 8 byte layers */
static inline bool ody_layer_pixel_words(const struct ody_screen *os)
{
	return os->main_depth == 32 || os->main_depth == 16 || os->main_depth == 8;
}

/* pixel copy tile: 32 on A minor 1 (T), 64 on later A (T), 128 on B (S, ctx+0x21ee4) */
static inline unsigned ody_copy_tile(const struct ody_screen *os)
{
	return ody_buzz_b(os) ? 128 : ody_buzz_a1(os) ? 32 : 64;
}

/* eyes of a buffer mask: 1 left, 2 right (the 0x10424 select picks them, 3D 12) */
static inline unsigned ody_eyes(uint32_t m)
{
	return (m & (ODYSSEY_BUF_FRONT_LEFT | ODYSSEY_BUF_BACK_LEFT) ? 1 : 0) |
	       (m & ODY_BUF_RIGHT ? 2 : 0);
}

/* geometry engine state: inputs of the transform model and its blocks */
struct ody_xform {
	double A, B, C, D;		/* projection z/w rows (ctx+0x165f8..0x16610) */
	double n, f;			/* eye distances at NDC z -1 and +1 (0x165c8/d0) */
	float sx, ox, sy, oy;		/* viewport (ctx+0x6b8..0x6c4) */
	float zs, zc;			/* depth range scale and center (0x6c8/0x6cc) */
};

enum ody_rb_kind {
	ODY_RB_COLOR,
	ODY_RB_DEPTH,		/* window depth: EyeZ24 words on the board */
	ODY_RB_STENCIL,		/* window stencil: STENCIL8 transfers */
	ODY_RB_PACKED,		/* FBO GL_DEPTH_STENCIL: S8_Z24 host words, comp[] on the board */
};

struct ody_renderbuffer {
	struct swrast_renderbuffer base;
	enum ody_rb_kind kind;
	struct ody_bo *bo;		/* DRI2 buffer of the X server */
	unsigned cpp, pitch;		/* as the X server reported them */
	uint32_t logical;		/* ODYSSEY_BUF_* of this buffer of a window */
	bool double_buffered;		/* the window has a back buffer */
	bool zpixel;			/* the window's visual has depth in its pixel */
	bool rgba4;			/* 8-byte layer: the window's colour is 4/4/4/4 */
	bool fbo;			/* user FBO colour buffer in the pbuffer layout; depth/stencil: paired with one */
	GLuint ds_w, ds_h, ds_flip;	/* paired depth/stencil: region on the board, the object's rows */
	struct ody_renderbuffer *comp[2];	/* packed depth/stencil: its depth and stencil */
	struct gl_texture_image *rtt_image;	/* render to texture: the level drawn */
	struct gl_framebuffer *rtt_fb;
	struct gl_renderbuffer_attachment *rtt_att;
	struct ody_bo *stage;		/* SYSTEM copy for CPU access */
	bool host_valid;		/* stage holds the board contents */
	bool host_dirty;		/* stage is newer than the board */
	bool board_dirty;		/* rendered since the last download */
	bool board_valid;		/* render to texture: a full clear initialised the board copy */
	bool soft;			/* moved to swrast storage for good */
	bool noxfer;			/* the kernel refused its transfers: host storage only */
	struct ody_bo *accum_sa, *accum_sb;	/* window: accumulation scratch, 8 bytes per pixel */
	unsigned accum_w, accum_h;
	GLbitfield map_mode;
	/* depth/stencil: host values as fetched, and the transform they were converted with */
	void *orig;
	struct ody_xform zkey;
	bool zkey_set;
};

#define ODY_RB_CLASS	0x0d550001

static inline struct ody_renderbuffer *ody_renderbuffer(struct gl_renderbuffer *rb)
{
	return (struct ody_renderbuffer *)rb;
}


/* geometry engine program and parameters of the transform/lighting state (3D 10a) */
#define ODY_GE_MAX_PROG		32
#define ODY_GE_LIGHTS		8
#define ODY_GE_OV_POS1		1	/* overlays, odyssey_ge_overlay.h */
#define ODY_GE_OV_POS1_NRM	2
#define ODY_GE_OV_POS2		3
#define ODY_GE_OV_SEPSPEC_TEX	4
#define ODY_GE_OV_POS2_NRM	5
#define ODY_GE_OV_POS1_LV	6
#define ODY_GE_OV_POS1_NRM_LV	7
#define ODY_GE_OV_SEPSPEC_CLIP	8
#define ODY_GE_STUB_FA		1	/* stubs patched for texgen / clip planes */
#define ODY_GE_STUB_5D4		2
#define ODY_GE_STUB_6FF		3
#define ODY_GE_STUB_64B		4
#define ODY_GE_STUB_759		5
#define ODY_GE_STUB_682		6
#define ODY_GE_STUB_6B7		7
#define ODY_GE_STUB_605		8
#define ODY_GE_STUB_755		9
#define ODY_GE_STUB_LAST	ODY_GE_STUB_755

/* material attribute state, written when it changes (ge reference 5.4, 7) */
struct ody_mat {
	uint32_t mat[2][4][4];		/* front/back ambient, diffuse, specular, emission */
	uint32_t shin[2], lmvec[4];
	uint32_t colormat;		/* 0x35 mask */
	uint32_t colour[4];		/* the Color4f re-sent after 0x35 */
};
struct ody_ge {
	uint16_t prog[ODY_GE_MAX_PROG];	/* program list */
	unsigned nprog;
	uint16_t entry[3];		/* 0x29 / 0x2a / 0x2c entries */
	uint8_t sel33[2];
	uint16_t entry2[3];		/* software clip path: the second pass's triple and 0x33 words */
	uint8_t sel33_2[2];
	uint8_t patch;			/* ODY_GE_STUB_* patched for texgen / clip planes, 0 none */
	uint8_t overlay;		/* ODY_GE_OV_* overlay at 0x738..0x7fe, 0 none */
	bool lit, twoside, texmat;
	bool lv, sep;			/* light model: local viewer, separate specular */
	unsigned nlights, texgen_mask, nclip;
	unsigned gep;			/* planes the GE clips (0x10405 bits 2..0) */
	bool sclip;			/* libGLcore's software clip path: doubled list, host planes */
	uint32_t sclip_colour[4];	/* Color4f of its validation */
	uint32_t scene[4];
	uint32_t slot[ODY_GE_LIGHTS][16];
	uint32_t lcol[ODY_GE_LIGHTS][3][4];	/* diffuse, specular, ambient */
	uint32_t texmat_words[16];
	uint32_t texgen[4][4];
	uint32_t clip[6][4];
};

struct ody_hw {
	uint32_t enables, enables2;
	uint32_t stencil, alpha, depthfunc, logicop, polymode, polyofs;
	uint32_t blend[3], masks, scissor[2], widths[2], lstipple[3];
	uint32_t pstipple_en, pstipple[32];
	uint32_t texenv[5], fog[6];
	uint32_t buffer[4], height;
	uint32_t comb[16], v1df[4], mv[16], norm[16];
	bool textured;			/* texture state on the board */
	struct ody_ge ge;
	struct ody_mat mat;
	uint32_t texsetup[7], tex13[4];
	uint32_t texlevel[ODY_TEXLEVELS][3];
	unsigned texlevels;		/* entries in use */
};

#define ODY_FALLBACK_TEXTURE	(1 << 0)
#define ODY_FALLBACK_RENDERMODE	(1 << 2)
#define ODY_FALLBACK_SPECULAR	(1 << 3)
#define ODY_FALLBACK_BLEND	(1 << 4)
#define ODY_FALLBACK_STENCIL	(1 << 5)
#define ODY_FALLBACK_FOG	(1 << 6)
#define ODY_FALLBACK_SMOOTH	(1 << 7)
#define ODY_FALLBACK_TARGET	(1 << 8)
#define ODY_FALLBACK_DISABLE	(1 << 9)
#define ODY_FALLBACK_FBO_DS	(1 << 10)	/* pbuffer layout depth/stencil not established */
/* the board does not draw at all; the other bits are per primitive state */
#define ODY_FALLBACK_NO_BOARD	(ODY_FALLBACK_DISABLE | ODY_FALLBACK_TARGET | \
				 ODY_FALLBACK_RENDERMODE)

/* software triangle setup needed: facing chosen by the driver */
#define ODY_TRI_TWOSIDE		(1 << 0)
#define ODY_TRI_UNFILLED	(1 << 1)
#define ODY_TRI_CULL_ALL	(1 << 2)

/* ODYSSEY_STATS counters: words (and calls) per kind */
enum ody_stat {
	ODY_ST_WORDS, ODY_ST_SUBMITS, ODY_ST_VALIDATE, ODY_ST_NVALIDATE, ODY_ST_GE, ODY_ST_RASTER,
	ODY_ST_TEX, ODY_ST_NTEX, ODY_ST_TCL, ODY_ST_NTCL, ODY_ST_NTEXONLY, ODY_ST_QWAIT_NS, ODY_ST_NQWAIT,
	ODY_ST_DRAIN_NS, ODY_ST_NDRAIN, ODY_ST_N
};

/* the end of a pixel transfer: DrawPixels / X image DMA, PIO pixels, texture upload */
enum ody_pixel_end { ODY_END_PIXEL, ODY_END_PIXEL_PIO, ODY_END_TEX };
#define ODY_PIXEL_END_DW	(2 + 4 + 1 + 4 + 3 + 6 + 4)

struct ody_context {
	struct gl_context ctx;		/* first: the Mesa context */
	struct ody_screen *screen;
	__DRIcontext *dri;
	driOptionCache optionCache;
	uint32_t hwctx;			/* DRM_ODYSSEY_CTX_CREATE */

	/* command stream of the current batch and its restore stream */
	uint32_t *cmd;
	unsigned cmd_count, cmd_size;
	uint32_t *rst;
	unsigned rst_count, rst_size;
	uint32_t *bos;
	unsigned nbos, bos_size;
	struct ody_bo **bo_refs;	/* the batch's objects, held until it is submitted */
	unsigned bo_refs_size;
	unsigned max_dw;
	bool first_submit;
	bool hold_next;			/* the next batch ends inside a pixel transfer */
	uint32_t hold_close[ODY_PIXEL_END_DW];	/* its end words */
	unsigned hold_close_ndw;
	struct ody_bo *xfer_next;	/* stage of the transfer after the next batch */
	struct drm_odyssey_xfer xfer_args;
	struct ody_bo *lut_stage;	/* colour-table DrawPixels staging level (ody_tex_lut_draw) */
	uint64_t last_fence;
	/* asynchronous submission: batches queued to a submit thread (odyssey_cmd.c) */
	bool async;
	struct util_queue submit_q;
	struct ody_batch *batches;
	unsigned next_batch;

	struct ody_hw hw;		/* words last sent to the board */
	struct ody_hw hw_tex;		/* texture words of a texture-only validation */
	bool full_dirty;		/* state other than texture bindings and raster groups changed */
	bool raster_dirty;		/* raster groups (ODY_RASTER_STATE) changed */
	struct {
		GLbitfield units, texgen, genflags, texmat;
		GLenum target;
	} tex_snap;			/* texture inputs of the last full validation */
	/* GL state or the shadow changed since the last full validation */
	bool state_dirty;
	bool hw_valid;			/* hw describes the board's state */
	struct ody_xform xf;
	bool hw_tcl;			/* the state runs on the geometry engine */
	bool sw_unit_z;			/* software path vertices carry ODY_SW_Z (ody_xform_blocks_sw) */
	int sw_why;			/* ody_ge_why of the software transform state */
	struct ody_stat_line { int line; uint64_t draws; } *ge_stats;	/* ODYSSEY_STATS */
	unsigned nstats, stats_cap;
	uint64_t stats_ge, stats_swrast, stats_swaps;
	bool stats_on;
	unsigned stats_every;		/* ODYSSEY_STATS=N > 1: print every N swaps, else 256 */
	bool no_direct;			/* ODYSSEY_DIRECT=0: every draw through tnl */
	bool imaging;			/* dri_imaging subset installed */
	bool imaging_board;		/* colour tables on the board (ODYSSEY_IMAGING_BOARD=0: host) */
	unsigned gen_mipmap;		/* ODYSSEY_GENMIPMAP: 0 host, 1 board NEAREST, 2 board box (default) */
	bool join;			/* ODYSSEY_JOIN: smooth list triangles rotated, centre runs as fans */
	GLuint *join_idx;		/* their VB indices */
	unsigned join_cap;
	GLuint *direct_elts;		/* indices of a direct indexed draw */
	GLuint direct_elts_size;
	const GLubyte *tcl_col_ub;	/* unsigned byte colours of a direct draw, else NULL */
	unsigned tcl_col_ub_stride, tcl_col_ub_size;
	uint32_t vtx_col_ub;		/* the last of them sent (with vtx_cur bit 0) */
	bool no_frame_end;		/* ODYSSEY_FRAME_END=0: swaps drain the batches first */
	bool no_fast_validate;		/* ODYSSEY_FAST_VALIDATE=0: every validation in full */
	bool frame_end_next;		/* the next batch carries SUBMIT_FLAG_FRAME_END */
	const struct ody_bo *fe_bo;	/* window of the last frame end (no reference) */
	uint64_t batch_serial, fe_serial;	/* queued batches, the last frame end among them */
	uint8_t overlay_loaded;		/* ODY_GE_OV_* on the board */
	/* light slots and colours on the board: re-sent only when they change (ge reference 9) */
	uint32_t ge_slot[ODY_GE_LIGHTS][16], ge_lcol[ODY_GE_LIGHTS][3][4];
	bool ge_lights_valid;
	bool vtx_materials;		/* per-vertex materials in the vertex buffer */
	bool vtx_lines;			/* points or lines in the vertex buffer */
	bool vtx_alpha;			/* colour material: a vertex alpha other than 1 */
	bool sc_mat_dirty;		/* clip path: the board's material is not the real one */
	bool no_tcl;			/* driconf odyssey_no_tcl */
	bool tex_downscale;		/* driconf odyssey_tex_downscale */
	bool fbo_board;			/* FBO colour on the board (ODYSSEY_FBO_BOARD=0: swrast) */
	bool tex_reduce;		/* driconf odyssey_tex_reduce */
	bool tex_tables;		/* the texture LUT/table words are on the board */
	bool trace_marks;		/* ODYSSEY_TRACE_MARKS=1: stream markers for the kernel trace */
	/* ODYSSEY_STATS=1: command words per kind, printed when the context goes */
	bool stats;
	uint64_t st[ODY_ST_N];
	bool dump;			/* ODYSSEY_DUMP: batches to stderr */
	bool in_prim;
	GLenum prim;			/* open hardware primitive */
	GLenum render_prim;		/* tnl primitive being rendered */
	unsigned tri_flags;
	/* polygon LINE / POINT on the board: edge-flag words with the vertices */
	int edgeflag;			/* flag on the board, -1 unknown */
	bool edge_hw;			/* this draw sends edge-flag words */
	bool edge_every;		/* per-vertex flags: a word before every vertex (T) */
	unsigned edge_prim;		/* 0 none, 1 vertex flags, 2 all edges (strips, fans), 3 array words */
	bool edge_array;		/* FILL with EDGE_FLAG_ARRAY on the GE path: a word per vertex (T) */
	int edge_override;		/* flag of the next vertex, -1 its own */
	struct ody_speclut *speclut;	/* soft clip power tables per exponent */
	unsigned nspeclut, speclut_size;
	unsigned vtx_attrs;		/* software path vertex attributes (odyssey_render.c) */
	const GLvector4f *tcl_pos, *tcl_col, *tcl_tex, *tcl_nrm;
	/* GE current colour / normal words sent in this draw and batch (bit 0 colour, 1 normal) */
	unsigned vtx_cur;
	uint32_t vtx_col[4], vtx_nrm[3];

	struct ody_renderbuffer *target;	/* colour buffer drawn into */
	uint32_t draw_handle, read_handle;	/* SUBMIT draw/read window wanted */
	struct ody_bo *draw_bo, *read_bo;	/* their objects */
	uint32_t draw_buffers;			/* SUBMIT buffers wanted */
	struct ody_bo *scratch;			/* SYSTEM staging of pixel transfers */
	struct ody_bo *rgba4_stage;		/* BOARD RGBA8 level of RGBA4 window reads */
	GLboolean (*soft_storage)(struct gl_context *ctx, struct gl_renderbuffer *rb,
				  GLenum internalFormat, GLuint width, GLuint height);
	uint32_t batch_draw, batch_read, batch_buffers;	/* of the open batch */
	struct ody_bo *batch_draw_bo, *batch_read_bo;	/* referenced until submitted */
	bool frontback_octbytes;		/* driconf: FRONT_AND_BACK in one pass */
	bool setprogram_vendor;			/* driconf: SetProgram whenever libGLcore re-runs it */
	/* GL state of libGLcore's dirty groups 0x4000, 0x0800, 0x1000 (GE reference 3a) */
	struct ody_sp_key {
		double near, far;
		GLenum depthfunc, fogmode;
		GLfloat linewidth, pointsize, fogdensity, fogstart, fogend;
		uint32_t enables;
	} sp_key;
	bool sp_key_valid;
	bool sp_dirty;			/* texture state or scissor calls since the last validation */
	uint32_t px_scissor[2];		/* scissor of clears and pixel rectangles */
	struct gl_texture_object *tex_bound;	/* texture of hw.texlevel */
	unsigned tex_stamp;

	GLuint fallback;
	bool warned_fallback;
	bool warned_copytex;
	bool warned_upload;
	bool soft_depth_used;		/* swrast depth/stencil written */
	bool clip_clobbered;		/* the batch wrote the null clip into a window */
};

/* words emitted so far, flush-safe: submitted plus the open batch */
static inline uint64_t ody_st_pos(const struct ody_context *octx)
{
	return octx->st[ODY_ST_WORDS] + octx->cmd_count;
}

static inline struct ody_context *ody_context(struct gl_context *ctx)
{
	return (struct ody_context *)ctx;
}

/* the shadow written outside ody_validate: the next draw validates in full */
static inline struct ody_hw *ody_hw_oob(struct ody_context *octx)
{
	octx->state_dirty = octx->full_dirty = true;
	return &octx->hw;
}

static inline uint32_t ody_fui(float f)
{
	union { float f; uint32_t u; } v = { .f = f };

	return v.u;
}

static inline float ody_uif(uint32_t u)
{
	union { uint32_t u; float f; } v = { .u = u };

	return v.f;
}

/* 12 bit colour channels of blend, fog and texture environment colours (T) */
static inline uint32_t ody_c12(float c)
{
	if (c <= 0.0f)
		return 0;
	if (c >= 1.0f)
		return 0xfff;
	return (uint32_t)(c * 4095.0f);
}

/* odyssey_screen.c */
const __DRIextension **__driDriverGetExtensions_odyssey(void);

/* odyssey_context.c */
GLboolean ody_create_context(gl_api api, const struct gl_config *visual,
			     __DRIcontext *dri, const struct __DriverContextConfig *cfg,
			     unsigned *error, void *share);
void ody_destroy_context(__DRIcontext *dri);
GLboolean ody_make_current(__DRIcontext *dri, __DRIdrawable *draw, __DRIdrawable *read);
GLboolean ody_unbind_context(__DRIcontext *dri);
bool ody_update_buffers(struct ody_context *octx, __DRIdrawable *drawable);
void ody_prepare_render(struct ody_context *octx);
void ody_update_target(struct ody_context *octx);
struct ody_renderbuffer *ody_create_renderbuffer(mesa_format format, bool soft);
void ody_fallback(struct ody_context *octx, GLuint bit, bool on);

/* odyssey_cmd.c */
bool ody_cmd_init(struct ody_context *octx);
void ody_cmd_fini(struct ody_context *octx);
void ody_cmd_space(struct ody_context *octx, unsigned n);
bool ody_cmd_fits(struct ody_context *octx, unsigned n);
void ody_cmd_flush(struct ody_context *octx);
void ody_cmd_drain(struct ody_context *octx);
void ody_cmd_finish(struct ody_context *octx);
void ody_cmd_finish_hold(struct ody_context *octx, enum ody_pixel_end end);
bool ody_tex_lut_draw(struct ody_context *octx, int x, int y, unsigned w, unsigned h,
		      const GLubyte *rgba, const GLfloat lut[256][4]);
void ody_cmd_flush_xfer(struct ody_context *octx, enum ody_pixel_end end,
			const struct drm_odyssey_xfer *xf, struct ody_bo *stage);
unsigned ody_pixel_end_words(const struct ody_context *octx, enum ody_pixel_end kind, bool unit,
			     uint32_t *w);
void ody_emit_pixel_end_kind(struct ody_context *octx, enum ody_pixel_end kind, bool unit);
void ody_cmd_use_bo(struct ody_context *octx, struct ody_bo *bo);
void ody_cmd_select(struct ody_context *octx, struct ody_bo *draw, struct ody_bo *read,
		    uint32_t buffers);
void ody_emit_sync(struct ody_context *octx);
void ody_emit_sync_long(struct ody_context *octx);
void ody_emit_sync_after(struct ody_context *octx);
void ody_prim_begin(struct ody_context *octx, GLenum mode);
void ody_mark_emit(struct ody_context *octx, const char *fmt, ...) PRINTFLIKE(2, 3);
#define ody_mark(octx, ...) \
	do { \
		if (unlikely((octx)->trace_marks)) \
			ody_mark_emit((octx), __VA_ARGS__); \
	} while (0)
void ody_prim_end(struct ody_context *octx);
void ody_clear(struct gl_context *ctx, GLbitfield mask);

static inline void ody_out(struct ody_context *octx, uint32_t w)
{
	octx->cmd[octx->cmd_count++] = w;
}

static inline void ody_outf(struct ody_context *octx, float f)
{
	octx->cmd[octx->cmd_count++] = ody_fui(f);
}

/* odyssey_state.c */
void ody_init_state_funcs(struct dd_function_table *functions);
void ody_hw_defaults(struct ody_hw *hw);
void ody_validate(struct gl_context *ctx);
void ody_serialize_restore(struct ody_context *octx);
void ody_update_fallbacks(struct gl_context *ctx);
uint32_t ody_scissor_word(int lo, int hi);
void ody_px_scissor(struct ody_context *octx);

/* odyssey_ge.c */
void ody_xform_update(struct gl_context *ctx, struct ody_xform *xf);
/* vertex z of the software path's perspective depth rows: a power of two inside any near plane */
#define ODY_SW_Z	(1.0 / 1048576.0)
bool ody_xform_blocks_sw(const struct ody_xform *xf, uint32_t comb[16], uint32_t v1df[4]);
void ody_xform_blocks(const struct ody_xform *xf, const GLfloat *mvp, const GLfloat *mv,
		      const GLfloat *P, uint32_t comb[16], uint32_t v1df[4]);
void ody_fog_words(struct gl_context *ctx, const struct ody_xform *xf, uint32_t w[4]);
float ody_window_to_norm_eye_z(const struct ody_xform *xf, float wz);
extern int ody_ge_why;
void ody_stats_draw(struct ody_context *octx);
void ody_stats_print(struct ody_context *octx, bool final);
uint32_t ody_polygon_offset_word(struct gl_context *ctx, const struct ody_xform *xf);
bool ody_tcl_capable(struct gl_context *ctx);
bool ody_ge_compute(struct gl_context *ctx, bool textured, struct ody_ge *ge);
void ody_ge_materials(struct gl_context *ctx, struct ody_mat *m);
void ody_ge_basic(bool textured, struct ody_ge *ge);
void ody_ge_setprogram(struct ody_context *octx, bool second);
uint32_t ody_ge_normal_scale(struct gl_context *ctx);

/* odyssey_render.c */
void ody_init_render(struct gl_context *ctx);
bool ody_flush_frame_end(struct ody_context *octx, struct gl_framebuffer *fb);
void ody_cmd_wait_frame_end(struct ody_context *octx);
bool ody_draw_direct(struct gl_context *ctx, const struct _mesa_prim *prims, unsigned nr_prims,
		     const struct _mesa_index_buffer *ib, bool primitive_restart,
		     unsigned num_instances);
void ody_render_state_changed(struct gl_context *ctx);
extern const struct tnl_pipeline_stage *ody_pipeline[];

/* odyssey_tex.c */
void ody_init_texture_funcs(struct dd_function_table *functions);
bool ody_tex_validate(struct gl_context *ctx, struct ody_hw *hw);
void ody_tex_use_bos(struct ody_context *octx);
struct ody_bo *ody_board_alloc(struct ody_context *octx, uint32_t type, uint32_t w, uint32_t h,
			       uint32_t cpp, uint64_t size);
void ody_tex_image_changed(struct gl_context *ctx, struct gl_texture_image *img);
void ody_rtt_flush_image(struct gl_context *ctx, struct gl_texture_image *img);

/*
 * Rows of the board target from the top: an FBO colour object is its own
 * height, the framebuffer only the smallest of its attachments
 */
static inline int ody_target_height(const struct ody_context *octx,
				    const struct gl_framebuffer *fb)
{
	return octx->target && octx->target->fbo ? (int)octx->target->base.Base.Height :
						    (int)fb->Height;
}
bool ody_tex_copy_from_rb(struct gl_context *ctx, struct gl_texture_image *img,
			  struct gl_renderbuffer *rb);
bool ody_rgba4_read(struct ody_context *octx, struct ody_renderbuffer *orb, unsigned y0,
		    unsigned h, struct ody_bo *host, uint64_t host_offset);

/* odyssey_pixel.c */
/*
 * GLX pixmaps and pbuffers: X driver EXA pixmaps (BOARD, 4 bytes per pixel),
 * drawn by swrast over an X image transfer copy (ODYSSEY_FMT_XBGR8888, words
 * 0xXXBBGGRR, red in the low byte), rows top first as the X driver moves them.
 */
#define ODY_FORMAT_XBGR		MESA_FORMAT_R8G8B8X8_UNORM
static inline bool ody_rb_ximage(const struct ody_renderbuffer *rb)
{
	return rb && rb->bo && rb->bo->domain == ODYSSEY_GEM_DOMAIN_BOARD && !rb->fbo &&
	       rb->cpp == 4;
}
void ody_window_origin(struct ody_context *octx, const struct ody_renderbuffer *rb, int *x,
		       int *y);
static inline bool ody_rb_window(const struct ody_renderbuffer *rb)
{
	return rb && rb->bo && rb->bo->domain == ODYSSEY_GEM_DOMAIN_WINDOW;
}
uint32_t ody_buffer_mode(const struct ody_context *octx, const struct ody_renderbuffer *rb);
bool ody_frontback_one_pass(const struct ody_context *octx, const struct ody_renderbuffer *rb);
uint32_t ody_copy_src_fmt(const struct ody_context *octx, const struct ody_renderbuffer *r);
void ody_init_pixel_funcs(struct dd_function_table *functions);
void ody_span_render_start(struct gl_context *ctx);
void ody_span_render_finish(struct gl_context *ctx);
void ody_rb_sync_board(struct ody_context *octx, struct ody_renderbuffer *rb);
void ody_rb_invalidate_host(struct ody_renderbuffer *rb);
void ody_target_drawn(struct ody_context *octx);
bool ody_copy_sub_buffer(struct ody_context *octx, struct gl_framebuffer *fb, int x, int y,
			 int w, int h);
void ody_sync_framebuffer(struct ody_context *octx, struct gl_framebuffer *fb, bool invalidate);
void ody_rb_detach(struct ody_context *octx, struct ody_renderbuffer *orb);
bool ody_rb_board_target(const struct ody_renderbuffer *orb);
void ody_emit_pixel_state(struct ody_context *octx, uint32_t enables, uint32_t masks,
			  uint32_t texsetup4, uint32_t pixfmt, const uint32_t *scissor);
void ody_emit_pixel_end(struct ody_context *octx, bool unit);
void ody_emit_pixel_end_pio(struct ody_context *octx);
void ody_emit_read_drain(struct ody_context *octx);
uint32_t ody_pixel_enables(uint32_t e);
#define ODY_PIX_DRAW	0x03644000	/* 0x11c16 w4 of DrawPixels (T) */
#define ODY_PIX_COPY	0x03640000	/* of CopyPixels (T) */
#define ODY_PIX_DS	0x03640000	/* of depth / stencil DrawPixels (gl-pix px-draw256-depth/stencil, T) */
/* 0x4b0 by host data (gl-pix): depth/stencil words, 8-bit components, 16/32-bit components (T) */
#define ODY_PIXFMT_WORDS	0x00013c10
#define ODY_PIXFMT_8		0x00013c11
#define ODY_PIXFMT_16		0x00013c12
/* stencil DrawPixels: enables stencil test only, 0x1041f ALWAYS / KEEP, mask 0xff (T) */
#define ODY_PIX_STENCIL_ENABLES	0x00008000
#define ODY_PIX_STENCIL_FUNC	0x0e00ff00
#define ODY_PIX_STATE_DW	160	/* words of the pixel path state and its end */
#define ODY_VALIDATE_DW		4096	/* words of one state validation (overlay download included) */
#define ODY_CMD_MIN_DW		(2 * ODY_VALIDATE_DW)

/* odyssey_accum.c */
void ody_init_accum_funcs(struct dd_function_table *functions);
bool ody_accum_clear(struct gl_context *ctx);

/* odyssey_depth.c */
struct ody_renderbuffer *ody_create_ds_renderbuffer(enum ody_rb_kind kind);
bool ody_rb_ds_board(const struct ody_context *octx, const struct ody_renderbuffer *orb);
void ody_fbo_pair_ds(struct ody_context *octx, struct gl_framebuffer *fb, struct ody_renderbuffer *t);
GLboolean ody_ds_alloc(struct ody_renderbuffer *orb, enum ody_rb_kind kind, GLenum internalFormat,
		       GLuint width, GLuint height);
GLboolean ody_ds_alloc_packed(struct gl_context *ctx, struct ody_renderbuffer *orb,
			      GLenum internalFormat, GLuint width, GLuint height);
void ody_ds_free_packed(struct gl_context *ctx, struct ody_renderbuffer *orb);
void ody_ds_packed_map(struct gl_context *ctx, struct ody_renderbuffer *orb, GLuint x, GLuint y,
		       GLuint w, GLuint h, GLbitfield mode, GLubyte **out_map, GLint *out_stride);
void ody_ds_packed_unmap(struct gl_context *ctx, struct ody_renderbuffer *orb);
/* the depth or stencil part of a packed buffer for attachment i */
static inline struct ody_renderbuffer *ody_ds_part(struct ody_renderbuffer *orb, gl_buffer_index i)
{
	return orb && orb->kind == ODY_RB_PACKED ? orb->comp[i == BUFFER_STENCIL] : orb;
}
void ody_ds_map(struct gl_context *ctx, struct ody_renderbuffer *orb, GLuint x, GLuint y,
		GLuint w, GLuint h, GLbitfield mode, GLubyte **out_map, GLint *out_stride);
void ody_ds_unmap(struct gl_context *ctx, struct ody_renderbuffer *orb);
void ody_ds_sync_board(struct ody_context *octx, struct ody_renderbuffer *orb);
void ody_ds_invalidate(struct ody_renderbuffer *orb);
uint32_t ody_eyez24_word(const struct ody_xform *xf, float wz);
float ody_eyez24_window_z(const struct ody_xform *xf, uint32_t w);
bool ody_draw_pixels_ds(struct gl_context *ctx, GLint x, GLint y, GLsizei w, GLsizei h,
			GLenum format, GLenum type, const struct gl_pixelstore_attrib *unpack,
			const GLvoid *pixels);
bool ody_copy_pixels_ds(struct gl_context *ctx, GLint srcx, GLint srcy, GLsizei w, GLsizei h,
			GLint dstx, GLint dsty, GLenum type);
struct gl_renderbuffer *ody_new_renderbuffer(struct gl_context *ctx, GLuint name);
void ody_render_texture(struct gl_context *ctx, struct gl_framebuffer *fb,
			struct gl_renderbuffer_attachment *att);
void ody_finish_render_texture(struct gl_context *ctx, struct gl_renderbuffer *rb);

#endif
