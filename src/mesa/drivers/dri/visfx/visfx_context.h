/* SPDX-License-Identifier: MIT */
/*
 * HP VISUALIZE-FX5/FX10 classic DRI driver
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#ifndef VISFX_CONTEXT_H
#define VISFX_CONTEXT_H

#include <assert.h>
#include <time.h>
#include <stdbool.h>
#include <stdint.h>

#include "dri_util.h"
#include "main/mtypes.h"
#include "swrast/s_context.h"
#include "util/driconf.h"
#include "util/simple_mtx.h"

#include "drm-uapi/visfx_drm.h"
#include "visfx_bo.h"
#include "visfx_hw.h"

/* XFER host words and card image pixels: 0x00RRGGBB in host order */
#define VISFX_FORMAT_XRGB	MESA_FORMAT_B8G8R8X8_UNORM

struct visfx_context;
struct visfx_shadow_ent;
struct hash_table_u64;

struct visfx_screen {
	__DRIscreen *dri;
	int fd;
	simple_mtx_t submit_lock;
	struct visfx_context *last_ctx;	/* whose state the card holds for this fd */
	uint64_t sti_id, width, height, card_mem, max_submit_dw;
	uint64_t screen_bmap, screen_fmt;
	uint64_t clip_bmap;		/* fbm 2, X's clip planes, 0: card Z off */
	bool stereo;			/* right eye screen objects (VISFX_PARAM_STEREO_BUFFERS) */
	unsigned features;		/* 1 << VISFX_F_* switched on */
	char renderer[64];
	driOptionCache optionCache;
};

/* window colour: DRI2 buffers, FBO colour: own CARD surfaces; depth / stencil in host
 * storage, a CARD depth surface only held (Z transfers and Z binding open) */
struct visfx_renderbuffer {
	struct swrast_renderbuffer base;
	bool winsys;		/* window colour buffer: storage from DRI2 */
	bool ds;		/* depth / stencil */
	struct visfx_bo *bo;	/* DRI2 buffer or own CARD surface */
	struct visfx_bo *stage;	/* SYSTEM copy of a CARD colour buffer */
	unsigned pitch;		/* bytes per host row of bo (SYSTEM) or stage */
	bool host_valid;	/* the stage holds the card contents */
	bool host_dirty;	/* the stage is newer than the card */
	bool noxfer;		/* transfers refused: host copy only */
	GLbitfield map_mode;
	bool fast_cleared;	/* Z cleared by the fast clear, pixels not real yet */
	int fc_x, fc_y, fc_w, fc_h;	/* its card rectangle */
	uint32_t fc_word;
	bool z_painted;		/* gate bit 7 set over the whole Z surface */
	bool stencil_used;	/* drawn with the stencil test: no more fast clears */
	/* fast Z clears: current tag, its clear word (words with an older tag read as this) */
	unsigned z_tag;
	uint32_t z_cw;
};

#define VISFX_RB_CLASS		0x7f5a0001

static inline struct visfx_renderbuffer *visfx_renderbuffer(struct gl_renderbuffer *rb)
{
	return rb && rb->ClassID == VISFX_RB_CLASS ? (struct visfx_renderbuffer *)rb : NULL;
}

/* the window front of either eye: drawing it needs the front flush */
static inline bool visfx_is_front(gl_buffer_index b)
{
	return b == BUFFER_FRONT_LEFT || b == BUFFER_FRONT_RIGHT;
}

/* a buffer in card memory */
static inline bool visfx_rb_on_card(const struct visfx_renderbuffer *vrb)
{
	return vrb && vrb->bo && vrb->bo->domain == VISFX_GEM_CARD && vrb->bo->bmap;
}

/* a colour buffer the card draws into */
static inline bool visfx_rb_card(const struct visfx_renderbuffer *vrb)
{
	return visfx_rb_on_card(vrb) && !vrb->ds;
}

/*
 * Hardware paths, switched one by one with VISFX_ENABLE / VISFX_DISABLE=name,... ("all"
 * for every one); VISFX_NOHW=1 or driconf no_rast turn all off.
 */
enum visfx_feature {
	VISFX_F_CLEAR,		/* colour clears by the 2D solid fill */
	VISFX_F_COPYPIX,	/* glCopyPixels by the 2D screen to screen copy */
	VISFX_F_DRAWPIX,	/* glDrawPixels by XFER of the rectangle */
	VISFX_F_DRAWDEPTH,	/* glDrawPixels(GL_DEPTH_COMPONENT) through the pixel stream */
	VISFX_F_BITMAP,		/* glBitmap by 1 bpp expansion */
	VISFX_F_DRAW,		/* primitives in window space after Mesa's transform */
	VISFX_F_TNL,		/* transform on the card */
	VISFX_F_LIGHT,		/* lighting on the card */
	VISFX_F_TEX,		/* textures on the card */
	VISFX_F_TEX3D,		/* 3D textures on the card */
	VISFX_F_COPYTEX,	/* glCopyTexSubImage by the 2D copy into the texture level */
	VISFX_F_LODCLAMP,	/* MIN / MAX_LOD as the range of levels sent */
	VISFX_F_DEPTH,		/* depth / stencil buffers on the card */
	VISFX_F_FASTCLEAR,	/* 0x9211d8 fast clears */
	VISFX_F_SCISSOR,	/* scissor as the 0xe00900 clip rectangle */
	VISFX_F_CULL,		/* face culling */
	VISFX_F_STIPPLE,	/* polygon stipple */
	VISFX_F_FACEFLIP,	/* front face winding inverted (window y flip test) */
	VISFX_F_FOG,		/* fog */
	VISFX_F_RETARGET,	/* fixed formats through a retargeter slot */
	VISFX_F_OCCLUSION,	/* occlusion queries by the occlusion test */
	VISFX_F_MULTIBUF,	/* several draw buffers (both eyes, front and back) in one pass */
	VISFX_F_PACKED,		/* vertex colours as one packed word 0xee235c, else floats */
	VISFX_F_COUNT
};

struct visfx_feature_desc {
	const char *name;
	bool verified;		/* every value from verified RE */
	bool on;		/* default; off where a wrong value could hang the card */
	const char *inferred;	/* what rests on inference */
};

extern const struct visfx_feature_desc visfx_feature_desc[VISFX_F_COUNT];

/* per state reasons the software path draws (VISFX_DEBUG=1 prints them) */
#define VISFX_FB_NOHW		(1u << 0)
#define VISFX_FB_TARGET		(1u << 1)
#define VISFX_FB_RENDERMODE	(1u << 2)
#define VISFX_FB_TEXTURE	(1u << 3)
#define VISFX_FB_TWOSIDE	(1u << 4)
#define VISFX_FB_FOG		(1u << 5)
#define VISFX_FB_STENCIL	(1u << 6)
#define VISFX_FB_DEPTH		(1u << 7)
#define VISFX_FB_SCISSOR	(1u << 8)
#define VISFX_FB_BLEND		(1u << 9)
#define VISFX_FB_CULL		(1u << 10)
#define VISFX_FB_UNFILLED	(1u << 11)
#define VISFX_FB_STIPPLE	(1u << 12)
#define VISFX_FB_SPECULAR	(1u << 13)
#define VISFX_FB_POFS_POINT	(1u << 14)
#define VISFX_FB_SMOOTH_WIDE	(1u << 15)
#define VISFX_FB_NBITS		16

/* the register words of the fragment and raster state (visfx_state.c) */
struct visfx_hw_state {
	uint32_t blend, depth, stencil, alpha, cmask;
	uint32_t polymode, rast, rast_ctrl, lstipple, light_fog, rast_enable;
	uint32_t line_width, point_size, pofs_factor, pofs_units;
	uint32_t scissor[2];
	bool fog;
	bool tex;
	uint32_t fog_code, fog_color, fog_params[5];
};

struct visfx_context {
	struct gl_context ctx;		/* first: the Mesa context */
	struct visfx_screen *screen;
	__DRIcontext *dri;
	driOptionCache optionCache;

	/* packets of the open batch, one DRM_VISFX_SUBMIT, and its restore stream */
	uint32_t *cmd;
	unsigned cmd_count, cmd_size, max_dw;
	unsigned vert_dw;		/* vertex batch: the card drains one while the next is built */
	uint32_t *rst;
	unsigned rst_count, rst_size;
	/* state packets as the card holds them (visfx_cmd.c) */
	struct visfx_shadow_ent *sh;
	unsigned nsh, sh_size, sh_dead;
	uint32_t *shx_key, *shx_val;	/* register + 4 (0 empty, 1 deleted) -> entry + 1 */
	unsigned shx_size, shx_used;
	uint32_t *sh_w;
	unsigned nsh_w, sh_w_size;
	/* retargeter units: format index whose program starts there, -1 none; ring position */
	int8_t rt_owner[VISFX_RT_SLOTS];
	unsigned rt_next;

	unsigned features;		/* 1 << VISFX_F_* usable */
	unsigned fallback;		/* VISFX_FB_* of the current state */
	unsigned fallback_seen;		/* reasons printed so far */
	bool hw_dead;			/* the kernel refused the stream: software from now on */
	bool debug;			/* VISFX_DEBUG */
	bool dump;			/* VISFX_DUMP: packets to stderr */
	bool sync;			/* VISFX_SYNC: idle wait after every batch */
	bool warned_xfer;
	bool occl_on;			/* the card's occlusion test runs for the active query */
	bool warned_noname;
	struct visfx_bo *scratch;	/* SYSTEM staging of pixel rectangles */
	bool front_dirty;		/* front buffer drawn since the last flushFrontBuffer */

	struct visfx_hw_state hw;	/* words of the next hardware draw */
	GLfloat zmax;			/* depth buffer maximum of the bound Z buffer, 1 without */
	uint32_t frag_src;		/* 0xa00858 of the next draw (texture word or 0x94) */
	/* VISFX_STATS: primitives per path since the last report, first decline reasons */
	unsigned stats;			/* report period in frames, 0 off */
	unsigned st_frames, st_tnl, st_win, st_sw, st_submits;
	uint64_t st_dw, st_up_dw;
	uint64_t st_draw_ns, st_submit_ns, st_t0;
	unsigned st_uploads;
	const char *st_tnl_why, *st_win_why;
	const char *draw_why;		/* why visfx_hw_draw refused */
	const char *tex_why;
	char tex_why_buf[64];		/* last texture software path reason printed (VISFX_DEBUG) */
	/* GL_NORMALIZE / GL_RESCALE_NORMAL: eye space normals from the host, identity 0xc80380 */
	bool eye_normals, eye_normalize;
	GLfloat eye_nrm[9], eye_scale;
	/* immediate mode: the card keeps the last attribute values, packets only on change */
	uint32_t att_hdr[3], att_w[3][4];
	/* 3D state X's 2D must not see, restored lazily before 2D work and at the batch end */
	bool need_2d_reset, reset_tex;
	/* texture commit (0xce5860 / 0xe00850) only after a change of the sampled texture */
	bool tex_commit_needed;
	const void *tex_bound;
	uint32_t tex_bound_bmap;
	GLuint *fan_list;		/* vertex positions of triangles sent as fans */
	GLuint fan_size;
	bool z_bound;
	bool fc_tags_on;		/* 0x9211d8 tag compare on: 0 again for X at the batch end */			/* 0x92113c holds a private Z: fbm 2 back at the batch end */
	uint32_t tex_param, tex_env;	/* shadows of 0xce5810 / 0xd20420 */
	uint32_t tex_levels;		/* shadow of 0xce5060 */
	unsigned texgen_hw;		/* S_BIT / T_BIT / R_BIT generated on the card this draw */

	GLboolean (*soft_storage)(struct gl_context *ctx, struct gl_renderbuffer *rb,
				  GLenum internalFormat, GLuint width, GLuint height);
};

static inline uint64_t visfx_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000u + t.tv_nsec;
}

static inline struct visfx_context *visfx_context(struct gl_context *ctx)
{
	return (struct visfx_context *)ctx;
}

static inline uint32_t visfx_fui(float f)
{
	union { float f; uint32_t u; } v = { .f = f };

	return v.u;
}

/* visfx_screen.c */
const __DRIextension **__driDriverGetExtensions_visfx(void);

/* visfx_context.c */
GLboolean visfx_create_context(gl_api api, const struct gl_config *visual, __DRIcontext *dri,
			       const struct __DriverContextConfig *cfg, unsigned *error,
			       void *share);
void visfx_destroy_context(__DRIcontext *dri);
GLboolean visfx_make_current(__DRIcontext *dri, __DRIdrawable *draw, __DRIdrawable *read);
GLboolean visfx_unbind_context(__DRIcontext *dri);
void visfx_prepare_render(struct visfx_context *vctx);
void visfx_flush_drawable(struct visfx_context *vctx, __DRIdrawable *drawable);
void visfx_hw_failed(struct visfx_context *vctx, const char *what, int err);

/* visfx_cmd.c */
bool visfx_cmd_init(struct visfx_context *vctx);
void visfx_cmd_fini(struct visfx_context *vctx);
bool visfx_cmd_space(struct visfx_context *vctx, unsigned ndw);
void visfx_cmd_flush(struct visfx_context *vctx, uint32_t flags);
void visfx_state(struct visfx_context *vctx, uint32_t hdr, const uint32_t *w, bool always);
bool visfx_state_changed(struct visfx_context *vctx, uint32_t hdr, const uint32_t *w);
void visfx_shadow_forget(struct visfx_context *vctx, uint32_t reg);
void visfx_hw_init_emit(struct visfx_context *vctx);
void visfx_prim_state(struct visfx_context *vctx, GLenum mode);

/* one shadowed state register */
static inline void visfx_state1(struct visfx_context *vctx, uint32_t reg, uint32_t v)
{
	visfx_state(vctx, VISFX_PKT(1, reg), &v, false);
}

/* 2D sequences write registers the 3D state shares: re-sent by the next draw */
#define VISFX_3D_END_DW		16
void visfx_3d_end(struct visfx_context *vctx);
bool visfx_cmd_room(struct visfx_context *vctx, unsigned ndw);

static inline void visfx_2d_begin(struct visfx_context *vctx)
{
	/*
	 * plus the GL words at the +0x400000 alias of the 2D plane mask and ROP block (inferred);
	 * every 2D sequence writes the ROP word itself (0: GXcopy)
	 */
	static const uint32_t regs[] = { VISFX_DST_BMAP, VISFX_DST_DESC, VISFX_SRC_BMAP, VISFX_CMD,
					 VISFX_SRC_FMT, VISFX_PIX_OFFSET, VISFX_CLIP_MIN,
					 VISFX_REG_9211E8, VISFX_ZBUF(0), VISFX_GL_CMASK, VISFX_ORIGIN3D,
					 VISFX_GL_BLEND, VISFX_GL_DEPTH, VISFX_GL_STENCIL, VISFX_FG };
	unsigned i;

	visfx_3d_end(vctx);
	for (i = 0; i < sizeof(regs) / sizeof(regs[0]); i++)
		visfx_shadow_forget(vctx, regs[i]);
}

static inline void visfx_out(struct visfx_context *vctx, uint32_t w)
{
	assert(vctx->cmd_count < vctx->cmd_size);
	vctx->cmd[vctx->cmd_count++] = w;
}

/* one register: room reserved by visfx_cmd_space */
static inline void visfx_reg(struct visfx_context *vctx, uint32_t reg, uint32_t v)
{
	visfx_out(vctx, VISFX_PKT(1, reg));
	visfx_out(vctx, v);
}

/* visfx_buffers.c */
struct visfx_renderbuffer *visfx_create_winsys_renderbuffer(mesa_format format);
struct visfx_renderbuffer *visfx_create_ds_renderbuffer(GLenum internal_format);
struct gl_renderbuffer *visfx_new_renderbuffer(struct gl_context *ctx, GLuint name);
bool visfx_rb_set_dri2(struct visfx_context *vctx, struct visfx_renderbuffer *vrb,
		       const __DRIbuffer *buf);
bool visfx_rb_flipped(const struct visfx_renderbuffer *vrb);
void visfx_rb_push(struct visfx_context *vctx, struct visfx_renderbuffer *vrb);
void visfx_rb_ds_resolve(struct visfx_context *vctx, struct visfx_renderbuffer *vrb);
void visfx_rb_card_drawn(struct visfx_renderbuffer *vrb);
void visfx_rb_make_real(struct visfx_context *vctx, struct visfx_renderbuffer *vrb);
void visfx_rb_z_paint(struct visfx_context *vctx, struct visfx_renderbuffer *vrb);
struct visfx_renderbuffer *visfx_fb_ds(struct gl_framebuffer *fb);
struct visfx_renderbuffer *visfx_fb_card_ds(struct visfx_context *vctx, struct gl_framebuffer *fb);
unsigned visfx_fb_card_targets(struct visfx_context *vctx, struct gl_framebuffer *fb,
			       struct visfx_renderbuffer *t[VISFX_MAX_TARGETS]);
uint32_t visfx_buf_distance(const struct visfx_renderbuffer *vrb,
			    const struct visfx_renderbuffer *first);
void visfx_sync_framebuffer(struct visfx_context *vctx, struct gl_framebuffer *fb);
void visfx_init_buffer_funcs(struct dd_function_table *functions);
void visfx_span_render_start(struct gl_context *ctx);
void visfx_span_render_finish(struct gl_context *ctx);

bool visfx_scratch(struct visfx_context *vctx, uint64_t size);

/* visfx_pixel.c */
void visfx_init_pixel_funcs(struct dd_function_table *functions);
void visfx_init_query_funcs(struct dd_function_table *functions);
bool visfx_draw_depth_pixels(struct gl_context *ctx, GLint x, GLint y, GLsizei width,
			     GLsizei height, GLenum type, const struct gl_pixelstore_attrib *unpack,
			     const GLvoid *pixels);

/* visfx_clear.c */
void visfx_clear(struct gl_context *ctx, GLbitfield mask);

/* visfx_state.c */
void visfx_init_state_funcs(struct dd_function_table *functions);
void visfx_update_fallbacks(struct gl_context *ctx);
void visfx_state_compute(struct gl_context *ctx, struct visfx_hw_state *hw, bool fog, bool zbuf,
			 bool tex);
unsigned visfx_state_emit_dw(void);
void visfx_state_emit(struct visfx_context *vctx);

/* visfx_render.c */
void visfx_init_render(struct gl_context *ctx);

static inline bool visfx_has(const struct visfx_context *vctx, enum visfx_feature f)
{
	return !vctx->hw_dead && (vctx->features & (1u << f));
}

/* any primitive path on the card */
static inline bool visfx_has_draw(const struct visfx_context *vctx)
{
	return visfx_has(vctx, VISFX_F_DRAW) || visfx_has(vctx, VISFX_F_TNL);
}

/* visfx_light.c */
unsigned visfx_light_dw(void);
bool visfx_light_hw_ok(struct gl_context *ctx);
void visfx_light_bits(const struct gl_context *ctx, struct visfx_hw_state *hw);
void visfx_light_emit(struct visfx_context *vctx);
void visfx_normal_matrix_emit(struct visfx_context *vctx);
void visfx_clip_planes_emit(struct visfx_context *vctx);
uint32_t visfx_clip_rast_bits(const struct gl_context *ctx);

/* visfx_tex.c */
void visfx_init_texture_funcs(struct dd_function_table *functions);
bool visfx_tex_hw_ok(struct gl_context *ctx);
void visfx_tex_sync_sw(struct gl_context *ctx);
bool visfx_texgen_hw_ok(struct gl_context *ctx);
unsigned visfx_tex_sphere_bits(struct gl_context *ctx);
uint32_t visfx_tex_rast_bits(struct gl_context *ctx);
bool visfx_tex_prepare(struct visfx_context *vctx);
uint32_t visfx_tex_poly_bits(struct gl_context *ctx);
unsigned visfx_tex_emit_dw(struct gl_context *ctx);
uint32_t visfx_tex_frag_word(struct gl_context *ctx);
void visfx_tex_emit(struct visfx_context *vctx, const GLfloat *texm);

#endif
