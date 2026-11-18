/*
 * Copyright 2026 René Rebe <rene@exactco.de>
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

#ifndef IMPACT_CONTEXT_H
#define IMPACT_CONTEXT_H

#include "main/mtypes.h"
#include "main/texobj.h"
#include "swrast/s_context.h"
#include "dri_util.h"
#include "util/xmlconfig.h"

#include "impact_bo.h"
#include "impact_cmd.h"
#include "impact_hqsym.h"
#include "impact_imaging.h"
#include "impact_texext.h"

/* Textures of this process holding TEX_ALLOC ranges, for LRU eviction */
/* TEX_ALLOC blocks of this process (impact_tex.c), LRU eviction per block */
struct impact_tram {
   void **blocks;
   unsigned nr, max;
   uint64_t clock;
};

struct impact_screen {
   __DRIscreen *sPriv;
   struct impact_bo_manager bom;
   driOptionCache optionCache;
   unsigned chip;		/* IMPACT_CHIP_* */
   unsigned num_ge, num_rss;
   unsigned fb_width, fb_height, fb_banks;
   unsigned fb_layout;		/* IMPACT_LAYOUT_*: visible banks, DB32, Z */
   unsigned screen_mode;	/* DID 0's XMAP mode word: the screen's pixel class */
   uint64_t tex_mem;
   bool tram_big;		/* 2 MiB TRAM per RSS and more */
   unsigned max_sel;
   bool ge_ucode;
   bool cmd_lists;		/* LIST_CREATE (IMPACT_PARAM_CMD_LISTS) */
   struct impact_hq hq;		/* symbols of the loaded microcode */
   uint32_t ge_sym[IMPACT_GE_SYMBOLS];	/* the whole .u symbol table */
   uint32_t *mc_words;		/* MakeCurrent stream with them */
   unsigned mc_len, mc_viewport, mc_scissor;
   /* make-current tokens patched per context: op 0x9a, buffer selects (0: none) */
   unsigned mc_pp1read, mc_bufsel[4], mc_nbufsel;
   struct impact_tram tram;
   char renderer[40];	/* vendor GL_RENDERER "IMPACT/<GE>/<RSS>/<TRAM>" */
};

#define IMPACT_RB_CLASS 0x696d7063	/* "impc" */

/* Window renderbuffers: no storage of their own, mapped by DMA */
struct impact_renderbuffer {
   struct swrast_renderbuffer base;
   struct impact_bo *bo;	/* DRI2 board object (colour buffers) */
   GLenum buffer;		/* GL_FRONT / GL_BACK, plane of the colour bank */
   __DRIdrawable *dPriv;

   /* DMA mapping */
   struct impact_bo *map_bo;
   GLubyte *map;
   GLbitfield map_mode;
   GLint map_x, map_y, map_w, map_h, map_stride;

   /* host copy of the whole buffer for swrast: valid = equal to or newer
    * than the board, dirty = newer (written back where the board needs it)
    */
   struct impact_bo *sh_bo;
   GLint sh_w, sh_h, sh_stride;
   bool sh_valid, sh_dirty, sh_mapped;
   GLint sh_y0, sh_y1;		/* dirty rows */
   GLint sh_v0, sh_v1;		/* valid rows (of a valid copy) */
};

struct impact_framebuffer {
   struct gl_framebuffer base;
   struct impact_renderbuffer *color_rb[2];
};

/* Texture image of one level as sent to TRAM */
struct impact_texture_object {
   struct gl_texture_object base;
   uint32_t slot;		/* mgrTM slot, IMPACT_SLOT_NONE before the upload */
   bool dirty;			/* levels to upload */
   GLuint uploaded_levels;	/* last level + 1 in TRAM */
   struct impact_texext_obj ext;	/* IMPACT_DEBUG texext state */
};

#define IMPACT_SLOT_NONE 0xffffffffu

/* State atoms emitted at validation */
enum {
   IMPACT_ST_VIEWPORT	= 1 << 0,
   IMPACT_ST_SCISSOR	= 1 << 1,
   IMPACT_ST_DEPTH	= 1 << 2,
   IMPACT_ST_STENCIL	= 1 << 3,
   IMPACT_ST_COLOR	= 1 << 4,	/* alpha, blend, logic op, dither, mask */
   IMPACT_ST_CLEARVAL	= 1 << 5,
   IMPACT_ST_FOG	= 1 << 6,
   IMPACT_ST_LIGHT	= 1 << 7,
   IMPACT_ST_TRANSFORM	= 1 << 8,	/* normalize, clip planes */
   IMPACT_ST_TEXGEN	= 1 << 9,
   IMPACT_ST_POLYGON	= 1 << 10,
   IMPACT_ST_STIPPLE	= 1 << 11,
   IMPACT_ST_LINE	= 1 << 12,
   IMPACT_ST_POINT	= 1 << 13,
   IMPACT_ST_MATRIX	= 1 << 14,
   IMPACT_ST_BUFFERS	= 1 << 15,
   IMPACT_ST_TEXTURE	= 1 << 16,
   IMPACT_ST_MATERIAL	= 1 << 17,
   IMPACT_ST_SHADE	= 1 << 18,
   IMPACT_ST_ALL	= (1 << 19) - 1,
   IMPACT_ST_NUM	= 19,
};

/* Draws swrast takes over: GL state without a board path */
enum {
   IMPACT_FALLBACK_TEXENV	= 1 << 0,	/* ADD, COMBINE beyond MODULATE */
   IMPACT_FALLBACK_MIRROR	= 1 << 1,	/* MIRRORED_REPEAT wrap */
   IMPACT_FALLBACK_FOGCOORD	= 1 << 2,	/* FOG_COORD_SRC = FOG_COORD */
   IMPACT_FALLBACK_TEX3D	= 1 << 3,	/* 3D mipmaps, CLAMP_TO_EDGE on R, ... */
   IMPACT_FALLBACK_NOTRAM	= 1 << 4,	/* texture not resident, no TRAM */
   IMPACT_FALLBACK_BLEND_SQUARE = 1 << 5,	/* SRC_COLOR source, DST_COLOR destination factor */
   IMPACT_FALLBACK_STENCIL_WRAP = 1 << 6,	/* INCR_WRAP, DECR_WRAP */
   IMPACT_FALLBACK_TWOSIDE_SW = 1 << 7,	/* two-sided lighting on the software T&L path */
};

/* Fragment colour sent for TexEnv REPLACE (MODULATE word) */
enum impact_replace {
   IMPACT_REPLACE_NONE,
   IMPACT_REPLACE_WHITE,	/* RGBA, LA, INTENSITY */
   IMPACT_REPLACE_WHITE_RGB,	/* RGB, LUMINANCE: fragment alpha */
   IMPACT_REPLACE_ALPHA_ONE,	/* ALPHA: fragment colour, alpha 1 */
};

/* How the GE transforms the vertices it gets */
enum impact_tcl_mode {
   IMPACT_TCL_HW,		/* object coordinates, GE T&L */
   IMPACT_TCL_SW,		/* eye coordinates, lit by tnl */
};

/* matrix stack levels the GE follows Mesa's pushes to [I: libGLcore's GE stacks, depth unknown] */
#define IMPACT_GE_STACK 8

struct impact_context {
   struct gl_context glCtx;
   __DRIcontext *driContext;
   struct impact_screen *screen;
   const struct impact_hq *hq;

   uint32_t hw_ctx;
   struct impact_cmdbuf cmd;
   bool sel_on;			/* GE selection: hits in the ERAM block sel_index */
   uint32_t sel_index;
   /* pp_send words 0..3 of the last histogram / minmax / convolution draw,
    * kept by later DrawPixels [T: c1-*, c2-post-sb-only]
    */
   uint32_t pp_send[4];
   struct impact_bo *bound_bo;	/* CTX_BIND object */
   struct impact_bo *bound_read_bo;	/* CTX_BIND read object, NULL: the same */
   bool initial_sent;

   GLbitfield new_gl_state;
   GLbitfield dirty;
   /* the words each state atom sent last, while the GE still holds them */
   struct impact_atom_cache {
      uint32_t *words;
      unsigned len, max;
      bool ok;
   } atom_cache[IMPACT_ST_NUM];
   /* matrices (projection, texture, modelview) and material faces the GE
    * holds, valid while their atom's cache is */
   GLfloat mat_sent[3][16];
   GLfloat matl_sent[2][5][4];	/* front, back x AMBIENT .. SHININESS */
   GLenum mat_mode;		/* the GE's matrix mode after the matrix atom */
   bool mat_valid[3];		/* GE top equals mat_sent (impact_matrix.c) */
   bool ge_pushed[2][IMPACT_GE_STACK + 1];	/* projection, modelview: push the GE followed */
   uint32_t clear_sent[7];	/* clear colour, depth, stencil words (valid as CLEARVAL) */
   enum impact_tcl_mode tcl_mode;
   enum impact_replace tex_replace;
   bool tex_replace_white;	/* GE lighting off for REPLACE (whitereplace) */
   bool tex_on;			/* texturing enabled in the GE */
   uint32_t ld_r1a1, ld_r1a2;	/* 0x1a1 / 0x1a2 of the last texture load */
   uint8_t tex_sel;		/* 0x111 bits 8:7 last written (libGLcore S, §4.6.1 rules 7-9) */
   uint32_t tx_xfer[8], tx_dma[3];	/* 0x8d20 words, DMA pitch / rows / bytes of the last texture strip */
   bool tx_valid;		/* no other pixel transfer since */
   uint32_t r181;		/* 0x181 last written (a sub-load's RSSRestore puts it back) */
   bool ld_valid, r181_valid;
   const void *tex_chain_fmt, *tex_chain_cls;	/* host format, class of the last load's chain */
   GLbitfield fallback;		/* IMPACT_FALLBACK_* of the last draw */
   struct hash_table *dl_cache;	/* display-list draws as kernel command lists */
   bool dl_capture;		/* a draw's words become a command list: no flush */
   GLuint *elts;			/* direct draws: 8/16-bit or rebased indices as 32-bit */
   unsigned elts_size;
   unsigned face_pass;		/* IMPACT_FACES_* pass of a polygon offset split, 0 none */
   /* a GE primitive left open across a Mesa vertex buffer split (as
    * libGLcore streams one Begin/End), its mode or -1, the split part's
    * vertex count, the vertices since Begin and the Begin word's position
    */
   int prim_mode;
   GLuint prim_part, prim_total, prim_begin_pos;
   /* stipple distance of an AA stippled line strip across vertex buffer parts */
   GLfloat line_stip_dist;
   bool aa_line_coverage;	/* driconf aa_line_coverage */
   bool tex_shrink;		/* driconf texture_shrink */

   /* ERAM block of the pixel-map LUT (ERAM_ALLOC index) and its tables */
   bool lut_valid;
   uint32_t lut_index, lut_addr;
   uint32_t *lut_words;
   unsigned lut_len, lut_max;

   /* GE raster position glBitmap places against: window (x, y) + 0.25,
    * z, colour, framebuffer and its size; void after any other raster
    * position or a GE state reset
    */
   struct {
      bool valid;
      int x, y;
      const struct gl_framebuffer *fb;
      unsigned fb_w, fb_h;
      GLfloat z, color[4];
   } bm;

   /* staging host objects for DMA */
   struct impact_bo **staging;
   unsigned nr_staging, max_staging;
   struct impact_bo *stream_bo;	/* small uploads: ranges of one object, one DMA table */
   uint32_t stream_head;

   GLboolean front_buffer_dirty;
   bool sw_quiet;		/* host copy transfers: no release in validation */
   bool sw_rendering;		/* inside swrast's span render start / finish */
   GLint sw_need0, sw_need1;	/* rows the span render batch can touch */

   struct impact_imaging *img;	/* IMPACT_DEBUG imaging, else NULL */
   struct impact_texext *tx;	/* IMPACT_DEBUG texext, else NULL */
};

static inline struct impact_context *
IMPACT_CONTEXT(struct gl_context *ctx)
{
   return (struct impact_context *) ctx;
}

static inline struct impact_renderbuffer *
impact_renderbuffer(struct gl_renderbuffer *rb)
{
   return rb && rb->ClassID == IMPACT_RB_CLASS ?
      (struct impact_renderbuffer *) rb : NULL;
}

static inline struct impact_texture_object *
impact_texture_object(struct gl_texture_object *t)
{
   return (struct impact_texture_object *) t;
}

static inline uint32_t
impact_fui(float f)
{
   union { float f; uint32_t u; } x = { .f = f };
   return x.u;
}

/* Submissions are cut at this size between primitives */
#define IMPACT_FLUSH_WORDS (64 * 1024)

extern int IMPACT_DEBUG;
#define IMPACT_DEBUG_FALLBACK	0x1
#define IMPACT_DEBUG_CMD	0x2
#define IMPACT_DEBUG_DRI	0x4
/* force the earlier software or RGBA path of a hardware feature */
#define IMPACT_DEBUG_SW_RESCALE	0x8
#define IMPACT_DEBUG_RGBA_TEX	0x10
#define IMPACT_DEBUG_NO_TEX3D	0x20
#define IMPACT_DEBUG_NO_BORDER	0x40
#define IMPACT_DEBUG_WHITE_REPLACE 0x80
/* EYE_LINEAR planes through the GE plane transform [I] */
#define IMPACT_DEBUG_GE_EYEPLANE	0x100
/* DrawPixels/CopyPixels through meta (earlier path) */
#define IMPACT_DEBUG_META_PIXELS	0x400
/* board pixel zoom for every factor of the traced rules [I] */
#define IMPACT_DEBUG_ZOOM_ANY	0x800
/* evaluator meshes by vbo instead of the GE */
#define IMPACT_DEBUG_SW_EVAL	0x1000
/* every L/LA texture in a TRAM block of its own on channel 0 */
#define IMPACT_DEBUG_TRAM_OWN	0x2000
/* send every pixel-path block, no cache */
#define IMPACT_DEBUG_NO_PP_CACHE	0x200
/* build and (with cmd) print the submissions, send none: streams for vendor
 * comparison without board access
 */
#define IMPACT_DEBUG_NO_SUBMIT	0x4000
/* matrix calls as libGLcore's GE tokens (impact_matrix.c) instead of the
 * computed matrices only [I: the GE stack depth, opt-in until board-verified]
 */
#define IMPACT_DEBUG_MAT_OPS	0x8000
/* TexSubImage reloads the whole level instead of libGLcore's sub-load */
#define IMPACT_DEBUG_NO_SUBLOAD	0x10000
/* 0x111 select = the texture's own channel, 0 for RGB/RGBA (before the vendor's S) */
#define IMPACT_DEBUG_OWN_SEL	0x20000
/* stage blocks at every TexSubImage load (before the vendor's cache rule) */
#define IMPACT_DEBUG_SUB_STAGES	0x40000
/* 12/16-bit formats stored 8-bit (before the vendor's deep uploads) */
#define IMPACT_DEBUG_NO_DEEP	0x80000
/* TRAM units of a level by the earlier rule (before deepshape) */
#define IMPACT_DEBUG_OLD_UNITS	0x100000
/* AA stippled lines by the GE's stipple (libGLcore) instead of AA segments */
#define IMPACT_DEBUG_HW_AA_STIPPLE	0x200000
/* every draw through tnl (no impact_draw_direct) */
#define IMPACT_DEBUG_TNL_DRAW	0x400000
/* glBitmap by meta instead of the GE's bitmap command */
#define IMPACT_DEBUG_META_BITMAP	0x800000
/* texture loads copy into staging objects (no image rows for sub-loads, no upload stream) */
#define IMPACT_DEBUG_SUB_STAGING	0x1000000
/* no imaging subset (impact_imaging.c) */
#define IMPACT_DEBUG_NO_IMAGING	0x2000000
/* texture select, detail texture, texture colour table (impact_texext.c) */
#define IMPACT_DEBUG_TEXEXT	0x4000000
/* no kernel command lists for display-list draws */
#define IMPACT_DEBUG_NO_LISTS	0x8000000
/* no 4-bit storage of generic RGB/RGBA textures when texture memory is full */
#define IMPACT_DEBUG_NO_SHRINK	0x20000000
#define IMPACT_DEBUG_NO_SW_COPY	0x10000000	/* swrast maps read and write back per batch */
#define IMPACT_DEBUG_SW_SELECT	0x40000000	/* Mesa's software selection, not the GE's */

const __DRIextension **__driDriverGetExtensions_impact(void);

/* impact_context.c */
GLboolean impactCreateContext(gl_api api, const struct gl_config *mesaVis,
                              __DRIcontext *driContextPriv,
                              const struct __DriverContextConfig *ctx_config,
                              unsigned *error, void *sharedContextPrivate);
void impactDestroyContext(__DRIcontext *driContextPriv);
void impact_flush_cmds(struct impact_context *imp);
void impact_prim_close(struct impact_context *imp);
void impact_state_clobber(struct impact_context *imp, GLbitfield atoms);
void impact_init_matrix_dispatch(struct impact_context *imp);
void impact_finish(struct impact_context *imp);
int impact_dma_bo(struct impact_context *imp, struct impact_bo *bo,
                  uint32_t flags);
struct impact_bo *impact_staging_get(struct impact_context *imp,
                                     uint64_t size);
void impact_staging_put(struct impact_context *imp, struct impact_bo *bo);
struct impact_bo *impact_stream_get(struct impact_context *imp, uint64_t size, uint32_t *off);
void impact_bind_drawables(struct impact_context *imp);
void impact_emit_initial_state(struct impact_context *imp,
                               unsigned width, unsigned height);


/* impact_screen.c */
void impact_update_renderbuffers(__DRIcontext *context,
                                 __DRIdrawable *drawable);
void impact_prepare_render(struct impact_context *imp);
bool impact_read_visible(struct impact_context *imp, int *x0, int *y0, int *x1, int *y1);

/* impact_state.c */
void impactInitStateFuncs(struct dd_function_table *functions);
void impact_validate_state(struct impact_context *imp);
void impact_set_tcl_mode(struct impact_context *imp,
                         enum impact_tcl_mode mode);
bool impact_hw_tcl_possible(struct gl_context *ctx);
enum { IMPACT_FACES_FILL = 1, IMPACT_FACES_OTHER };
bool impact_offset_face_split(const struct gl_context *ctx);
bool impact_check_fallback(struct impact_context *imp);
void impact_emit_passthrough_fragment(struct impact_context *imp,
                                      unsigned plane);

/* impact_render.c */
void impact_init_pipeline(struct gl_context *ctx);
void impact_dl_flush(struct impact_context *imp);
void impact_dl_fini(struct impact_context *imp);
void impact_draw(struct gl_context *ctx, const struct _mesa_prim *prim, unsigned nr_prims,
                 const struct _mesa_index_buffer *ib, bool index_bounds_valid,
                 bool primitive_restart, unsigned restart_index, unsigned min_index,
                 unsigned max_index, unsigned num_instances, unsigned base_instance);
void impactInitRenderFuncs(struct dd_function_table *functions);
void impact_init_eval(struct gl_context *ctx);

/* impact_tex.c */
void impactInitTextureFuncs(struct dd_function_table *functions);
void impact_tram_fini(struct impact_screen *screen);
void impact_emit_texture_state(struct impact_context *imp);
bool impact_texture_enabled(struct gl_context *ctx);
GLenum impact_env_mode(struct gl_context *ctx);
GLbitfield impact_tex_fallback(struct gl_context *ctx);
void impact_emit_chain(struct impact_context *imp, const uint32_t *chain,
                       unsigned n);
void impact_emit_rgba_ub_path(struct impact_context *imp, unsigned wpl,
                              uint32_t cleanup_w6, bool idle);
void impact_emit_xfer(struct impact_context *imp, unsigned wpl,
                      unsigned wpl_b, unsigned lines, unsigned depth,
                      uint32_t entry, bool dma_store);
void impact_dma_setup(struct impact_cmdbuf *cb, uint32_t pitch,
                      uint32_t offset, uint32_t rows, uint32_t bytes);
void impact_dma_coalesce(uint32_t *rows, uint32_t *bytes);
void impact_emit_dma_rows(struct impact_context *imp, int sel,
                          uint32_t offset, uint32_t rows, uint32_t rowbytes);
void impact_emit_dma_write(struct impact_context *imp, int sel,
                           uint32_t pitch, uint32_t offset, uint32_t rows,
                           uint32_t bytes);

/* impact_pixels.c */

/* Host pixel types of the board's DrawPixels path [T: sweeps2 zd-*] */
enum impact_pix {
   IMPACT_PIX_RGBA_UB,
   IMPACT_PIX_DEPTH_UB, IMPACT_PIX_DEPTH_US, IMPACT_PIX_DEPTH_UI,
   IMPACT_PIX_DEPTH_F,
   IMPACT_PIX_STENCIL_UB, IMPACT_PIX_STENCIL_US, IMPACT_PIX_STENCIL_UI,
   IMPACT_PIX_STENCIL_F,
};

/* One DrawPixels transfer of w x h host pixels (rows of pitch bytes at
 * offset 0 of the source object) at the GE raster position
 */
struct impact_pix_draw {
   enum impact_pix type;
   unsigned w, h, pitch;
   uint32_t off;		/* first byte in the source object */
   float zx, zy;		/* RGBA only */
   bool dma;			/* CopyPixels: always DMA */
   bool scale_bias;		/* pp_scale_bias (bias, scale) floats */
   GLfloat sb[24];
   bool lut;			/* RGBA pixel maps in ERAM at lut_base */
   uint32_t lut_base;
   unsigned lut_n[2];		/* entries of table 0 (R|G) and 1 (B|A) */
   const uint32_t *lut_tab[2];
   GLfloat lut_scale[4];	/* map size - 1 per channel */
   const struct impact_img_draw *img;	/* imaging stages, NULL none */
};
void impactInitPixelFuncs(struct dd_function_table *functions);
void impact_init_span_funcs(struct gl_context *ctx);
void impact_sw_release(struct impact_context *imp, GLbitfield bits, bool keep);
void impact_sw_release_for_draw(struct impact_context *imp);
GLbitfield impact_sw_owned(struct impact_context *imp);
void impact_sw_drop(struct impact_renderbuffer *irb);
void impact_sw_mark_dirty(struct impact_context *imp, GLbitfield bits);
void impact_sw_adopt_cleared(struct impact_context *imp, GLbitfield mask);
bool impact_read_rect(struct impact_context *imp, struct impact_bo *dst,
                      uint32_t dst_offset, uint32_t dst_pitch,
                      GLenum buffer, unsigned plane,
                      int x, int y, int w, int h);
bool impact_draw_pixels(struct impact_context *imp,
                        const struct impact_pix_draw *d,
                        struct impact_bo *src);
void impact_set_raster_window(struct impact_context *imp,
                              float x, float y, float z);

/* pixel planes of impact_read_rect */
enum { IMPACT_PLANE_RGBA, IMPACT_PLANE_DEPTH, IMPACT_PLANE_STENCIL };

/* GE buffer codes of the context's visual (IRIX libGLcore, irixemu octane-si/-mxi) */
unsigned impact_back_code(const struct gl_config *vis);
void impact_draw_buffer_words(unsigned back, GLenum draw, uint32_t dw[3]);
void impact_read_buffer_words(unsigned back, GLenum read, uint32_t rw[3]);

/* selection on the GE (impact_select.c) */
void impact_select_init(struct gl_context *ctx);
void impact_select_fini(struct impact_context *imp);
bool impact_select_on(const struct impact_context *imp);
void impact_select_window_points(struct impact_context *imp, float x, float y,
                                 float z0, float z1);

#endif
