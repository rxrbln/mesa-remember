/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file impact_imaging.c
 * The board stages of the imaging subset libGLcore exposes on IMPACT (3D
 * command reference §5.12).  API, state and the host pipeline are the shared
 * dri_imaging (IMPACT_DEBUG=noimaging turns it off).  DrawPixels /
 * CopyPixels of RGBA ub without zoom take the three colour tables, the
 * colour matrix and its scale/bias on the board's pixel path as libGLcore
 * does, histogram, minmax and the 2-D / separable convolution too
 * (IMPACT_DEBUG=noimagingboard: host); ReadPixels (libGLcore: readback, then
 * host) and texture images run the GL pipeline on the host, the board draws
 * or loads the result.
 */

#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/macros.h"
#include "main/mtypes.h"
#include "util/u_math.h"

#include "dri_imaging.h"
#include "impact_context.h"
#include "impact_imaging.h"

enum { CT_COLOR, CT_POSTCONV, CT_POSTCM, CT_NUM };

/* board chains in the short CRAM form: 13 pairs [T]; libGLcore's 14+ pair
 * header 0x8000 + bytes (0x8110) hung the MXI (HQ4 0xaa6): those run on the host
 */
#define MAX_CHAIN_PAIRS	13

/* a colour table's board LUT: R|G, then B|A, 16 bits each, in its ERAM block */
struct img_board_table {
   uint32_t *words;
   GLint nwords;		/* entries the words hold */
   bool loaded, eram;
   unsigned serial;		/* dri_imaging_table serial of the loaded LUT */
   uint32_t index;
};

struct impact_imaging {
   bool board;			/* stage symbols of the microcode present */
   bool cm_loaded;		/* GE colour matrix loaded for a board draw */
   unsigned pending;		/* tables of the board draw in preparation */
   unsigned pending_serial[CT_NUM];
   struct img_board_table ct[CT_NUM];
   uint32_t sym_clamp[CT_NUM], sym_lut[CT_NUM], sym_i2f[CT_NUM], sym_cm_sb;
   /* histogram memory (ERAM) and minmax memory
    * (CRAM) on the board, holding counts / values since their last reset
    */
   bool hist_eram, hist_used, mm_used;
   uint32_t hist_index;
   uint32_t sym_hist, sym_mm, sym_mm_mem, ent_hist, ent_mm;
   /* convolution: line memory requested with the first convolving draw and
    * kept, the taps' ERAM block (above 50 words) requested per draw
    */
   bool conv_board, lb_eram, taps_eram;
   uint32_t lb_index, taps_index;
   uint32_t taps[4 * 7 * 7];
};

static const GLfloat identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };

static GLfloat
clampf(GLfloat v)
{
   return CLAMP(v, 0.0f, 1.0f);
}

/* the RGBA components a table base format stores */
static unsigned
base_mask(GLenum base)
{
   switch (base) {
   case GL_ALPHA:
      return 0x8;
   case GL_LUMINANCE:
   case GL_RGB:
      return 0x7;
   default:
      return 0xf;
   }
}

/* ------------------------------------------------------------------ */
/* board stages (§5.12.1): colour tables and the colour matrix of RGBA ub
 * DrawPixels / CopyPixels
 */

/* LUT layout of n entries: pieces of 256 from offset 0 (R|G) and off_ba
 * (B|A), block 2 off_ba, state word 5 [T: ct-rgba-1..2048]
 */
static void
lut_layout(unsigned n, uint32_t *ctl, uint32_t *off_ba)
{
   unsigned k = 0;

   while ((0x100u << (2 * k)) < n)
      k++;
   *ctl = 0xc + k;
   *off_ba = 0x100u << (2 * k);
}

/* 16-bit truncated [T: ct-float 1/65 -> 0x3f0], components the table lacks
 * as the identity i / (n - 1) [T: ct-if-*]
 */
static bool
table_words(struct img_board_table *b, const struct dri_imaging_table *t)
{
   const unsigned mask = base_mask(t->base), n = t->width;
   GLint i, c;

   if (b->nwords != t->width) {
      uint32_t *w = realloc(b->words, 8 * t->width);

      if (!w)
         return false;
      b->words = w;
      b->nwords = t->width;
   }
   for (i = 0; i < t->width; i++) {
      uint32_t v[4];

      for (c = 0; c < 4; c++) {
         GLfloat f;

         if (mask & (1 << c))
            f = t->rgba[4 * i + c];
         else
            f = n > 1 ? (GLfloat) i / (GLfloat) (n - 1) : 0.0f;
         v[c] = (uint32_t) (clampf(f) * 65535.0f);
      }
      b->words[i] = v[0] << 16 | v[1];
      b->words[n + i] = v[2] << 16 | v[3];
   }
   return true;
}

/* the table's ERAM block, released and requested again for every new table
 * as libGLcore (0x6d670013, 0x6d670012) [T]
 */
static bool
table_eram(struct impact_context *imp, struct img_board_table *b, GLint width)
{
   const int fd = imp->screen->sPriv->fd;
   struct drm_impact_eram_alloc req;
   uint32_t ctl, off;

   if (b->eram) {
      struct drm_impact_eram_free fr = { .ctx = imp->hw_ctx, .index = b->index };

      impact_flush_cmds(imp);
      drmIoctl(fd, DRM_IOCTL_IMPACT_ERAM_FREE, &fr);
      b->eram = false;
   }
   lut_layout(width, &ctl, &off);
   memset(&req, 0, sizeof(req));
   req.ctx = imp->hw_ctx;
   req.size = 2 * off;
   if (drmIoctl(fd, DRM_IOCTL_IMPACT_ERAM_ALLOC, &req))
      return false;
   b->index = req.index;
   b->eram = true;
   return true;
}

static void
emit_color_matrix(struct impact_context *imp, const GLfloat *m)
{
   impact_prim_close(imp);
   impact_op1(&imp->cmd, IMP_OP_MATRIX_MODE, GL_COLOR);
   if (m == identity)
      impact_op0(&imp->cmd, IMP_OP_LOAD_IDENTITY);
   else
      impact_opf(&imp->cmd, IMP_OP_LOAD_MATRIX, 16, m);
   /* the matrix atom names its mode again before its next load */
   imp->mat_mode = GL_COLOR;
}

static bool
board_hm(struct impact_context *imp)
{
   return !(IMPACT_DEBUG & IMPACT_DEBUG_NO_IMAGING_BOARD) && imp->img && imp->img->board &&
          imp->img->sym_hist != IMPACT_HQSYM_UNUSED && imp->img->sym_mm != IMPACT_HQSYM_UNUSED &&
          imp->img->sym_mm_mem != IMPACT_HQSYM_UNUSED;
}

static uint32_t
hist_var(struct impact_context *imp)
{
   return imp->screen->ge_sym[IMPACT_SYM_EMH] + imp->img->hist_index;
}

/* ------------------------------------------------------------------ */
/* board convolution (§5.12.3) */

static bool
sb_default4(const GLfloat *s, const GLfloat *b)
{
   unsigned i;

   for (i = 0; i < 4; i++)
      if (s[i] != 1.0f || b[i] != 0.0f)
         return false;
   return true;
}

/* .u indices: chain entries 2-D 3 / 5 / 7, separable 5 / 7, control CRAM
 * 0x128, taps CRAM 0xf2, 0x19b words, post convolution scale/bias 0xd11
 * [T HQ4 0x1fda/0x20c0/0x2264, 0x41b1/0x42df, 0x35a6/0x35e9/0x3623]
 */
#define SYM_CONV_CTL	202
#define SYM_CONV_TAPS	241
#define SYM_PC_SB	110
static const unsigned sym_conv2d[3] = { 224, 238, 239 };
static const unsigned sym_conv_sep[3] = { 0, 279, 280 };
static const unsigned sym_conv_store[3] = { 293, 294, 295 };

/* filter class: max(w, h) up to 3, 5, 7 [T: cs-fWxH-16x16] */
static unsigned
conv_class(GLint w, GLint h)
{
   const GLint m = MAX2(w, h);

   return m <= 3 ? 3 : m <= 5 ? 5 : 7;
}

static unsigned
conv_ci(unsigned k)
{
   return (k - 3) / 2;
}

/* pixel transfer scale/bias and maps before a convolution: no vendor words */
static bool
conv_possible(struct impact_context *imp, unsigned st)
{
   struct gl_context *ctx = &imp->glCtx;
   struct dri_imaging_conv cv;

   return imp->img->conv_board && dri_imaging_conv(ctx, &cv) && cv.w >= 1 && cv.h >= 1 &&
          cv.w <= 7 && cv.h <= 7 &&
          !(ctx->_ImageTransferState & (IMAGE_SCALE_BIAS_BIT | IMAGE_MAP_COLOR_BIT));
}

/* the tap words: per component a K x K plane, tap (x, y) at y K + x, or
 * above 3 separable K row then K column taps; components the filter lacks
 * pass the source pixel under the centre as a delta [T: c2-if-*, cs-*]
 */
static unsigned
conv_taps(uint32_t *t, const struct dri_imaging_conv *cv, unsigned k, bool sep)
{
   const unsigned mask = base_mask(cv->base);
   const unsigned cx = (cv->w - 1) / 2, cy = (cv->h - 1) / 2;
   const unsigned plane = sep ? 2 * k : k * k;
   unsigned c, x, y;

   memset(t, 0, 4 * 4 * plane);
   for (c = 0; c < 4; c++) {
      uint32_t *p = t + c * plane;

      if (!(mask & (1 << c))) {
         if (sep) {
            p[cx] = fui(1.0f);
            p[k + cy] = fui(1.0f);
         } else {
            p[cy * k + cx] = fui(1.0f);
         }
         continue;
      }
      if (sep) {
         for (x = 0; x < (unsigned) cv->w; x++)
            p[x] = fui(cv->row[4 * x + c]);
         for (y = 0; y < (unsigned) cv->h; y++)
            p[k + y] = fui(cv->col[4 * y + c]);
      } else {
         for (y = 0; y < (unsigned) cv->h; y++)
            for (x = 0; x < (unsigned) cv->w; x++)
               p[y * k + x] = fui(cv->f[4 * (y * cv->w + x) + c]);
      }
   }
   return 4 * plane;
}

/* an ERAM block of the context: the previous one of the resource freed */
static bool
img_eram(struct impact_context *imp, bool *held, uint32_t *index, uint32_t size)
{
   const int fd = imp->screen->sPriv->fd;
   struct drm_impact_eram_alloc req;

   if (*held) {
      struct drm_impact_eram_free fr = { .ctx = imp->hw_ctx, .index = *index };

      impact_flush_cmds(imp);
      drmIoctl(fd, DRM_IOCTL_IMPACT_ERAM_FREE, &fr);
      *held = false;
   }
   memset(&req, 0, sizeof(req));
   req.ctx = imp->hw_ctx;
   req.size = size;
   if (drmIoctl(fd, DRM_IOCTL_IMPACT_ERAM_ALLOC, &req))
      return false;
   *index = req.index;
   *held = true;
   return true;
}

/*
 * The stage of a draw: line capacity 4 odd(t) and 1-GE line of odd(t) / 4
 * columns with an odd output, t = (0x7ce - SYM[0x310]) / 3n with n 2 for
 * class 3, else 3 (__glMgrMakeTiles [T: 0x234 / 0x174, 35 / 23 columns]);
 * line memory 0x400 words with the first convolving draw, the taps' ERAM
 * block of 0x100 words requested again per draw [T: eram 0x6d670012/13]
 */
static bool
conv_setup(struct impact_context *imp, struct impact_img_draw *s)
{
   struct gl_context *ctx = &imp->glCtx;
   struct impact_imaging *img = imp->img;
   const uint32_t *sym = imp->screen->ge_sym;
   const uint32_t emh = sym[IMPACT_SYM_EMH];
   struct impact_img_conv *c = &s->cv;
   struct dri_imaging_conv cv;
   uint32_t t;
   bool sep;
   unsigned i;

   if (!dri_imaging_conv(ctx, &cv))
      return false;
   c->fw = cv.w;
   c->fh = cv.h;
   c->k = conv_class(cv.w, cv.h);
   sep = cv.separable && c->k > 3;
   c->entry = sym[sep ? sym_conv_sep[conv_ci(c->k)] : sym_conv2d[conv_ci(c->k)]];
   c->ctl = sym[SYM_CONV_CTL];
   c->store = sym[sym_conv_store[conv_ci(c->k)]];
   t = (0x7ce - imp->hq->pp_split) / (3 * (c->k == 3 ? 2 : 3));
   t -= !(t & 1);
   c->cap = 4 * t;
   c->chunk = t / 4;
   if (!((c->chunk - c->fw + 1) & 1))
      c->chunk--;
   c->e43 = c->fh > 1 ? -(int32_t) (c->k + 1 - c->fh) : 0;
   c->ntaps = conv_taps(img->taps, &cv, c->k, sep);
   c->taps = img->taps;
   if (c->ntaps <= c->ctl - 4 - sym[SYM_CONV_TAPS])
      c->taps_addr = sym[SYM_CONV_TAPS];
   else
      c->taps_addr = c->ctl - 4 - c->ntaps;
   c->move = c->taps_addr < sym[SYM_CONV_TAPS];
   c->move_n = sym[SYM_CONV_TAPS] - c->taps_addr;
   /* the taps' block before the line memory [T: first draw 7x7 c99 / c9a] */
   if (c->move) {
      if (!img_eram(imp, &img->taps_eram, &img->taps_index, 0x100))
         return false;
      c->move_var = emh + img->taps_index;
   }
   if (!img->lb_eram && !img_eram(imp, &img->lb_eram, &img->lb_index, 0x400))
      return false;
   c->lb_var = emh + img->lb_index;
   if (!sb_default4(cv.pc_scale, cv.pc_bias)) {
      s->pc_sb = true;
      s->pc_sb_addr = sym[SYM_PC_SB];
      for (i = 0; i < 12; i++) {
         s->pc_sbv[2 * i] = cv.pc_bias[i % 4];
         s->pc_sbv[2 * i + 1] = cv.pc_scale[i % 4];
      }
   }
   s->conv = true;
   return true;
}

/* source, I2F, colour matrix, store; scale/bias 1, maps 3 */
bool
impact_imaging_board_possible(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;
   const struct impact_imaging *img = imp->img;
   const unsigned st = dri_imaging_stages(ctx);
   const bool hm = board_hm(imp);
   struct dri_imaging_histmm h;
   unsigned i, pairs = 4;

   if (!img || !img->board || ((st & DRI_IMAGING_CONV) && !conv_possible(imp, st)))
      return false;
   if (st & DRI_IMAGING_CONV)
      pairs += (st & DRI_IMAGING_PC_SB) ? 2 : 1;
   dri_imaging_histmm(ctx, &h);
   /* histogram / minmax: opt-in, no sinks (their draw words differ [T]),
    * the board's 256 counters
    */
   if (h.hist) {
      if (!hm || h.hist_sink || !img->hist_eram || h.hist_width > 256)
         return false;
      pairs++;
   }
   if (h.mm) {
      if (!hm || h.mm_sink)
         return false;
      pairs++;
   }
   for (i = 0; i < CT_NUM; i++)
      if (st & (DRI_IMAGING_CT << i))
         pairs += 3;
   if (st & DRI_IMAGING_PCM_SB)
      pairs++;
   if (ctx->_ImageTransferState & IMAGE_SCALE_BIAS_BIT)
      pairs++;
   if (ctx->_ImageTransferState & IMAGE_MAP_COLOR_BIT)
      pairs += 3;
   return pairs <= MAX_CHAIN_PAIRS;
}

bool
impact_imaging_board(struct impact_context *imp, struct impact_img_draw *s)
{
   struct gl_context *ctx = &imp->glCtx;
   struct impact_imaging *img = imp->img;
   const unsigned st = dri_imaging_stages(ctx);
   struct dri_imaging_histmm h;
   unsigned i;

   if (!impact_imaging_board_possible(imp))
      return false;
   memset(s, 0, sizeof(*s));
   img->pending = 0;
   for (i = 0; i < CT_NUM; i++) {
      struct img_board_table *b = &img->ct[i];
      struct dri_imaging_table t;
      struct impact_img_lut *l;
      bool loaded;

      if (!(st & (DRI_IMAGING_CT << i)) || !dri_imaging_table(ctx, i, &t))
         continue;
      loaded = b->loaded && b->serial == t.serial;
      if (!loaded && (!table_eram(imp, b, t.width) || !table_words(b, &t)))
         return false;
      if (i == CT_POSTCM)
         s->npre = s->nlut;
      if (i == CT_COLOR)
         s->nct = 1;
      l = &s->lut[s->nlut++];
      l->clamp = img->sym_clamp[i];
      l->lut = img->sym_lut[i];
      l->i2f = img->sym_i2f[i];
      l->var = imp->screen->ge_sym[IMPACT_SYM_EMH] + b->index;
      l->n = t.width;
      lut_layout(t.width, &l->ctl, &l->off_ba);
      if (!loaded) {
         l->rg = b->words;
         l->ba = b->words + t.width;
         img->pending |= 1u << i;
         img->pending_serial[i] = t.serial;
      }
   }
   if (!(st & DRI_IMAGING_PCMCT))
      s->npre = s->nlut;
   if ((st & DRI_IMAGING_CONV) && !conv_setup(imp, s))
      return false;
   dri_imaging_histmm(ctx, &h);
   if (h.hist) {
      s->hist = true;
      s->hist_addr = img->sym_hist;
      s->hist_entry = img->ent_hist;
      s->hist_var = hist_var(imp);
      s->hist_scale = (GLfloat) (h.hist_width - 1);
      img->hist_used = true;
   }
   if (h.mm) {
      s->mm = true;
      s->mm_addr = img->sym_mm;
      s->mm_entry = img->ent_mm;
      img->mm_used = true;
   }
   /* a table load comes with the chain again [T: ct-rgba-*, ct-reload-same];
    * its stage words are never left out (the block may have moved)
    */
   if (img->pending) {
      imp->cmd.pp[IMPACT_PP_CHAIN].len = 0;
      impact_pp_stages_reset(&imp->cmd);
   }
   if (st & DRI_IMAGING_PCM_SB) {
      const GLfloat *scale, *bias;

      dri_imaging_pcm_scale_bias(ctx, &scale, &bias);
      s->cm_sb = true;
      s->cm_sb_addr = img->sym_cm_sb;
      for (i = 0; i < 12; i++) {
         s->cm_sbv[2 * i] = bias[i % 4];
         s->cm_sbv[2 * i + 1] = scale[i % 4];
      }
   }
   /* the 0x1b4 stage of every chain applies the GE's colour matrix: loaded
    * for this transfer, identity again after it (texture loads and buffer
    * write-backs pass the same stage) [T: cm-* 0x2a04 {0x1800}]
    */
   if (st & DRI_IMAGING_CM) {
      emit_color_matrix(imp, dri_imaging_color_matrix(ctx));
      img->cm_loaded = true;
   }
   return true;
}

void
impact_imaging_board_done(struct impact_context *imp)
{
   struct impact_imaging *img = imp->img;
   unsigned i;

   for (i = 0; i < CT_NUM; i++)
      if (img->pending & (1u << i)) {
         img->ct[i].loaded = true;
         img->ct[i].serial = img->pending_serial[i];
      }
   img->pending = 0;
   if (img->cm_loaded) {
      emit_color_matrix(imp, identity);
      img->cm_loaded = false;
   }
}

/* ------------------------------------------------------------------ */
/* board histogram / minmax (§5.12.5) */

/* __glMgrResetHistogramMemory: 0x830c {0x100, 0, var} [T] */
static void
hist_reset_board(struct impact_context *imp)
{
   const uint32_t w[3] = { 0x100, 0, hist_var(imp) };

   impact_prim_close(imp);
   impact_opv(&imp->cmd, 0x83, 3, w);
   imp->img->hist_used = false;
}

/* __glMgrResetMinMaxMemory: CRAM 0x1ac {1.0 x 4, 0 x 4} [T] */
static void
mm_reset_board(struct impact_context *imp)
{
   static const uint32_t w[8] = {
      0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000, 0, 0, 0, 0
   };

   impact_prim_close(imp);
   impact_gemem(&imp->cmd, true, imp->img->sym_mm_mem, w, 8, NULL, 0);
   imp->img->mm_used = false;
}

/* the histogram's ERAM block (0x400 words), requested again per glHistogram [T] */
static bool
hist_eram(struct impact_context *imp)
{
   struct impact_imaging *img = imp->img;
   const int fd = imp->screen->sPriv->fd;
   struct drm_impact_eram_alloc req;

   if (img->hist_eram) {
      struct drm_impact_eram_free fr = { .ctx = imp->hw_ctx, .index = img->hist_index };

      impact_flush_cmds(imp);
      drmIoctl(fd, DRM_IOCTL_IMPACT_ERAM_FREE, &fr);
      img->hist_eram = false;
   }
   memset(&req, 0, sizeof(req));
   req.ctx = imp->hw_ctx;
   req.size = 0x400;
   if (drmIoctl(fd, DRM_IOCTL_IMPACT_ERAM_ALLOC, &req))
      return false;
   img->hist_index = req.index;
   img->hist_eram = true;
   return true;
}

/*
 * __glMgr_ReadEramDMAHQSetup per GE: finish query, 0x000c0004 0x200, the
 * DMA of bytes into GE g's slot of the staging object, the read selector,
 * the GE command (0x8a0c ERAM / 0xf308 CRAM), 0x00000100, 0x000e0100,
 * 0x000c0004 0xe00 [T: hist-32, mm]; the slots in dst (num_ge x bytes)
 */
static bool
ge_readback(struct impact_context *imp, unsigned op, const uint32_t *pl,
            unsigned npl, uint32_t bytes, void *dst)
{
   struct impact_cmdbuf *cb = &imp->cmd;
   const unsigned n = cb->num_ge;
   struct impact_bo *bo = impact_staging_get(imp, (uint64_t) n * bytes);
   unsigned g;
   int sel;

   if (!bo)
      return false;
   impact_prim_close(imp);
   sel = impact_dma_bo(imp, bo, IMPACT_SUBMIT_BO_WRITE);
   if (sel < 0) {
      impact_staging_put(imp, bo);
      return false;
   }
   for (g = 0; g < n; g++) {
      impact_ge_query(cb, imp->hq->q_enables_a);
      impact_unit1(cb, IMP_HQ_0C, 0x200);
      impact_dma_setup(cb, bytes, g * bytes, 1, bytes);
      impact_unit1(cb, IMP_DMA_CTRL, IMP_DMA_CTRL_READ(sel));
      impact_opv(cb, op, npl, pl);
      impact_out(cb, 0x00000100);
      impact_out(cb, IMP_DMA_READY);
      impact_unit1(cb, IMP_HQ_0C, 0xe00);
   }
   impact_finish(imp);
   memcpy(dst, bo->map, (size_t) n * bytes);
   impact_staging_put(imp, bo);
   return true;
}

/* board counts: per GE four planes of 256 32-bit counters, R G B A [S:
 * __glMgr_PackHistogram planar input, stage words 0x100 / 4; I: the GE's
 * memory in that order], the GEs' counts added
 */
static void
hist_from_board(struct impact_context *imp, GLuint *count, GLint width)
{
   const unsigned n = imp->cmd.num_ge;
   const uint32_t pl[3] = { hist_var(imp), 0, 0x400 };
   uint32_t *w = malloc((size_t) n * 0x1000);
   unsigned g, i, c;

   if (!w)
      return;
   if (ge_readback(imp, 0x8a, pl, 3, 0x1000, w))
      for (g = 0; g < n; g++)
         for (i = 0; i < (unsigned) width; i++)
            for (c = 0; c < 4; c++)
               count[4 * i + c] += w[g * 0x400 + c * 0x100 + i];
   free(w);
}

/* board min / max: CRAM 0x1ac {min RGBA, max RGBA} per GE [T reset layout] */
static void
mm_from_board(struct impact_context *imp, GLfloat *v)
{
   const unsigned n = imp->cmd.num_ge;
   const uint32_t pl[2] = { imp->img->sym_mm_mem, 8 };
   GLfloat *f = malloc((size_t) n * 0x20);
   unsigned g, c;

   if (!f)
      return;
   if (ge_readback(imp, 0xf3, pl, 2, 0x20, f))
      for (g = 0; g < n; g++)
         for (c = 0; c < 4; c++) {
            v[c] = MIN2(v[c], f[8 * g + c]);
            v[4 + c] = MAX2(v[4 + c], f[8 * g + 4 + c]);
         }
   free(f);
}

/* dri_imaging hooks: the board's memory beside the host counts / values */

static void
hook_hist_define(struct gl_context *ctx, GLint width)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);

   if (board_hm(imp) && width <= 256 && hist_eram(imp))
      hist_reset_board(imp);
}

static void
hook_hist_reset(struct gl_context *ctx)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);

   if (imp->img->hist_eram)
      hist_reset_board(imp);
}

static void
hook_hist_read(struct gl_context *ctx, GLuint *count, GLint width)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);

   if (imp->img->hist_eram && imp->img->hist_used)
      hist_from_board(imp, count, width);
}

static void
hook_mm_reset(struct gl_context *ctx)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);

   if (board_hm(imp))
      mm_reset_board(imp);
}

static void
hook_mm_read(struct gl_context *ctx, GLfloat v[8])
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);

   if (imp->img->mm_used)
      mm_from_board(imp, v);
}

static const struct dri_imaging_hooks board_hooks = {
   .hist_define = hook_hist_define,
   .hist_reset = hook_hist_reset,
   .hist_read = hook_hist_read,
   .mm_reset = hook_mm_reset,
   .mm_read = hook_mm_read,
};

/* ------------------------------------------------------------------ */

static bool
sym_ok(const uint32_t *sym, unsigned i)
{
   return sym[i] != IMPACT_HQSYM_UNUSED;
}

void
impact_imaging_init(struct impact_context *imp)
{
   /* .u indices of the stage targets: clamp, LUT, I2F per table [T: HQ4
    * 0xdc0/0xd67/0xd9d, 0xdd1/0xd75/0xda3, 0xde2/0xd83/0xda9], post colour
    * matrix scale/bias 0xd2e
    */
   static const unsigned clamp[CT_NUM] = { 190, 191, 192 };
   static const unsigned lut[CT_NUM] = { 114, 183, 218 };
   static const unsigned i2f[CT_NUM] = { 186, 187, 188 };
   const uint32_t *sym = imp->screen->ge_sym;
   struct gl_context *ctx = &imp->glCtx;
   struct impact_imaging *img;
   unsigned i;

   if (IMPACT_DEBUG & IMPACT_DEBUG_NO_IMAGING)
      return;
   img = calloc(1, sizeof(*img));
   if (!img)
      return;
   if (!dri_imaging_init(ctx)) {
      free(img);
      return;
   }
   for (i = 0; i < CT_NUM; i++) {
      img->sym_clamp[i] = sym[clamp[i]];
      img->sym_lut[i] = sym[lut[i]];
      img->sym_i2f[i] = sym[i2f[i]];
   }
   img->sym_cm_sb = sym[111];
   /* CRAM 0x19d / 0x1a5 / 0x1ac, entries 0x12eb / 0x1375 [T HQ4] */
   img->sym_hist = sym[116];
   img->sym_mm = sym[117];
   img->sym_mm_mem = sym[118];
   img->ent_hist = sym[228];
   img->ent_mm = sym[231];
   img->board = imp->screen->ge_ucode && sym_ok(sym, IMPACT_SYM_EMH) && sym_ok(sym, 111);
   img->conv_board = sym_ok(sym, SYM_CONV_CTL) && sym_ok(sym, SYM_CONV_TAPS) &&
                     sym_ok(sym, SYM_PC_SB) && imp->hq->pp_split < 0x7ce - 9 * 9;
   for (i = 0; i < 3; i++)
      img->conv_board = img->conv_board && sym_ok(sym, sym_conv2d[i]) &&
                        sym_ok(sym, sym_conv_store[i]) && (!i || sym_ok(sym, sym_conv_sep[i]));
   for (i = 0; i < CT_NUM; i++)
      img->board = img->board && sym_ok(sym, clamp[i]) && sym_ok(sym, lut[i]) &&
                   sym_ok(sym, i2f[i]);
   imp->img = img;
   if (img->board)
      dri_imaging_set_hooks(ctx, &board_hooks);
}

void
impact_imaging_destroy(struct impact_context *imp)
{
   struct impact_imaging *img = imp->img;
   unsigned i;

   if (!img)
      return;
   dri_imaging_destroy(&imp->glCtx);
   for (i = 0; i < CT_NUM; i++)
      free(img->ct[i].words);
   free(img);
   imp->img = NULL;
}
