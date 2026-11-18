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

/**
 * \file impact_pixels.c
 * Pixel transfers (3D command reference §5.4, §5.5, §5.10 items 7/8, §6d):
 * window readback by DMA, host->board DrawPixels through the GE pixel path
 * at the GE raster position: RGBA ub with zoom (X in the raster subsystem,
 * Y by the GE store ent235, fractional X > 1 by stage ent277), scale/bias
 * and pixel maps (LUT in an ERAM block), depth ub/us/ui/f and
 * stencil ub/us/ui/f by their per-type chains, PIO up to 4 KiB and DMA
 * above, the stencil fast path for DMA.  CopyPixels is readback + draw (no
 * on-board copy).  glBitmap by the GE's packed bitmap command (§4.10).  The
 * renderbuffer mappings swrast and the core use read by DMA and write
 * colour, depth and stencil back by the same draws.  The accumulation
 * buffer is a host buffer (§5.6).
 */

#include <math.h>
#include <xf86drm.h>

#include "main/bufferobj.h"
#include "main/stencil.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "main/glformats.h"
#include "main/image.h"
#include "main/macros.h"
#include "main/pbo.h"
#include "main/readpix.h"
#include "main/state.h"
#include "swrast/swrast.h"
#include "swrast/s_context.h"
#include "swrast/s_renderbuffer.h"
#include "tnl/t_context.h"
#include "main/viewport.h"
#include "math/m_xform.h"
#include "drivers/common/meta.h"

#include "impact_context.h"

/*
 * Readback column chunks as libGLcore's: 64 -> 41 + 23, 100 -> 89 + 11,
 * 128 -> 113 + 15, 256 -> 233 + 23, 640 -> 617 + 23 [T]; up to 32 one chunk
 * [T], 33..41 one chunk as the board-proven X readback [I]
 */
static int
impact_read_split(int w)
{
   const int first = 24 * ((w + 7) / 24) - 7;

   return w < 42 || first >= w ? w : first;
}

static void
emit_read_buffer(struct impact_context *imp, GLenum buffer)
{
   const uint32_t sel[2] = { imp->hq->read_sel, buffer };
   uint32_t rw[3];

   impact_read_buffer_words(impact_back_code(&imp->glCtx.Visual), buffer, rw);
   impact_opv(&imp->cmd, IMP_OP_BUFFER_SEL, 2, sel);
   impact_opv(&imp->cmd, IMP_OP_READ_BUFFER, 3, rw);
}

/* The bank the ReadBuffer state selects (impact_state.c emit_buffers) */
static GLenum
state_read_buffer(const struct gl_context *ctx)
{
   const GLenum r = ctx->ReadBuffer ? ctx->ReadBuffer->ColorReadBuffer : GL_NONE;

   return r == GL_BACK || r == GL_BACK_LEFT ? GL_BACK : GL_FRONT;
}

/* Board->host DMA of a window rectangle (GL window coordinates, rows from
 * the bottom) into dst; each chunk is the traced single-chunk ReadPixels
 * (readpixels-rgba-16, p-read-pack-row-32, p-read-depth/stencil-ub).
 * The kernel waits for the transfer inside the submission.
 */
static void sw_sync_read(struct impact_context *imp, GLenum buffer, unsigned plane);

bool
impact_read_rect(struct impact_context *imp, struct impact_bo *dst,
                 uint32_t dst_offset, uint32_t dst_pitch, GLenum buffer,
                 unsigned plane, int x, int y, int w, int h)
{
   struct impact_cmdbuf *cb = &imp->cmd;
   const struct impact_hq *hq = imp->hq;
   static const uint32_t save[3][5] = {
      { 0x11e23929, 0x01000000, 0x000000ff, 0x00000000, 2 },
      { 0x11e23929, 0x01000000, 0x01e000ff, 0x01c00000, 2 },
      { 0x11e23929, 0x01000000, 0x01e000ff, 0x01800000, 2 },
   };
   /* pixel descriptor bits 7:4 format, 3:0 type: RGBA ub, depth as
    * 32-bit, stencil ub [T: zr-*]
    */
   static const uint32_t desc[3] = { 0x00c00080, 0x00c00023, 0x00c00010 };
   static const unsigned cpp[3] = { 4, 4, 1 };
   static const uint32_t e31e[1] = { 0x18d };
   int cx, cw, sel, vx0, vy0, vx1, vy1;
   bool q;

   /* pixels outside the screen do not exist: skipped, dst keeps its bytes there */
   if (impact_read_visible(imp, &vx0, &vy0, &vx1, &vy1)) {
      const int nx = MAX2(x, vx0), ny = MAX2(y, vy0);
      const int nw = MIN2(x + w, vx1) - nx, nh = MIN2(y + h, vy1) - ny;

      if (nw <= 0 || nh <= 0)
         return true;
      dst_offset += (nx - x) * cpp[plane] + (ny - y) * dst_pitch;
      x = nx;
      y = ny;
      w = nw;
      h = nh;
   }

   sw_sync_read(imp, buffer, plane);
   q = imp->sw_quiet;
   imp->sw_quiet = true;
   impact_validate_state(imp);
   imp->sw_quiet = q;
   /* libGLcore reads through the ReadBuffer state; a select of its own only
    * for another bank (mapped draw buffers, depth/stencil of the drawing bank)
    * or while a buffer change is not yet validated [T: pgscissor, dsclear]
    */
   if (buffer != state_read_buffer(&imp->glCtx) ||
       (imp->glCtx.NewState & _NEW_BUFFERS)) {
      emit_read_buffer(imp, buffer);
      impact_state_clobber(imp, IMPACT_ST_BUFFERS);
   }

   /*
    * __glMgrDoReadPixels [T: blend-rb, p-read-*]: the finish query 0xa20c
    * {enables A, 1, 1} before the RSS save (the kernel waits for the GE's
    * answer), the save and pixel mode once, per chunk the clip box and finish
    * queries before its set-up, the restore after the last chunk
    */
   /* listed first: a full selector set flushes here, not inside the read */
   sel = impact_dma_bo(imp, dst, IMPACT_SUBMIT_BO_WRITE);
   if (sel < 0)
      return false;
   impact_op0(cb, IMP_OP_READ_BEGIN);
   impact_ge_query(cb, hq->q_enables_a);
   impact_opv(cb, IMP_OP_RSS_SAVE, 5, save[plane]);
   impact_gemem(cb, false, hq->pix_mode, e31e, 1, NULL, 0);
   for (cx = 0; cx < w; cx += cw) {
      cw = cx ? w - cx : impact_read_split(w);
      /* (rows << 16) | pixels: p-read-size-16x8 0x00080010 [T] */
      const uint32_t size = ((uint32_t) h << 16) | cw;
      const uint32_t r153[1][3] = { { 0x153, size, hq->tag_153 } };
      /* 10:8 host start mod 8, 16:14 (next row start mod 8 + row end pad
       * to 8) mod 8: one 3-bit field (__glMgrDoReadPixels +0xe4..0xf4,
       * the formula of mgrasReadPixels +0x458..0x4f8 [S])
       */
      const unsigned bytes = cw * cpp[plane];
      const unsigned start = dst_offset + cx * cpp[plane];
      const uint32_t dsc = desc[plane] | (start % 8) << 8 |
                           ((((start + dst_pitch) & 7) + ((8 - (start + bytes)) & 7)) & 7) << 14;
      const uint32_t r158[2][2] = { { 0x158, size }, { 0x159, dsc } };
      const uint32_t rect[2][3] = {
         { 0x46, ((uint32_t)(x + cx) << 16) | y, hq->tag_46 },
         { 0x47, ((uint32_t)(x + cx + cw - 1) << 16) | (y + h - 1), hq->tag_47 },
      };

      impact_ge_query(cb, hq->q_read_clip);
      impact_ge_query(cb, hq->q_enables_a);
      impact_reglist(cb, r153, 1);
      impact_reglist_b(cb, r158, 2);
      impact_reglist(cb, rect, 2);
      impact_op1(cb, IMP_OP_READ_DB, 0x4009);
      impact_op0(cb, IMP_OP_READ_WAIT);
      impact_unit1(cb, IMP_HQ_0C, 0x200);
      if (cw == w && dst_pitch == bytes && !(bytes % 8)) {
         uint32_t rows = h, rb = bytes;

         impact_dma_coalesce(&rows, &rb);
         impact_dma_setup(cb, rb, dst_offset, rows, rb);
      } else {
         impact_dma_setup(cb, dst_pitch, dst_offset + cx * cpp[plane], h, bytes);
      }
      impact_unit1(cb, IMP_RD_BYTES, cw * cpp[plane]);
      impact_unit1(cb, IMP_RD_SIZE, size);
      impact_unit1(cb, IMP_RD_DESC, dsc);
      impact_unit1(cb, IMP_RD_06, 0xa);
      impact_unit1(cb, IMP_DMA_CTRL, IMP_DMA_CTRL_READ(sel));
      impact_unit1(cb, IMP_RD_05, 0x4009);
      impact_out(cb, IMP_DMA_START);
      impact_out(cb, IMP_DMA_READY);
      impact_unit1(cb, IMP_RD_07, 0);
      impact_unit1(cb, IMP_HQ_0C, 0xe00);
      impact_op0(cb, IMP_OP_READ_DA);
   }
   impact_op0(cb, IMP_OP_RSS_RESTORE);
   impact_op0(cb, IMP_OP_READ_END);
   /* the read reprograms the GE pixel path: the next transfer sends its stages
    * again (libGLcore sends them per transfer; a texture upload after a read
    * with the stages left out hung the GE on the Octane MXI)
    */
   impact_pp_invalidate(cb);
   return true;
}

/* Components per GE line of two-GE depth/stencil transfers: 4-byte 190,
 * 2-byte 276 [T: pgdepthw ui/f, us]
 */
static unsigned
zs2_cap(unsigned cpp)
{
   return cpp == 2 ? 276 : 190;
}

/* Per host type: bytes per pixel, GE line limit in words (256 components,
 * at most 128 words; stencil 128 [I: fits all zd-* and pz-* cases]),
 * components per word, descriptor bits 7:0, pp_send word 4, stencil
 * fast-path type, SaveRSS words 2/3 (§5.10 item 8) [T]
 */
static const struct impact_pix_type {
   unsigned cpp, cap, cpw;
   uint8_t desc, e43, fast;
   uint32_t save2, save3;
} pix_types[] = {
   [IMPACT_PIX_RGBA_UB] = { 4, 64, 4, 0x80, 1, 0, 0, 0 },
   [IMPACT_PIX_DEPTH_UB] = { 1, 64, 4, 0x20, 1, 0, 0x001fc0cf, 0x001c0000 },
   [IMPACT_PIX_DEPTH_US] = { 2, 128, 2, 0x21, 3, 0, 0x001fc0cf, 0x001c0000 },
   [IMPACT_PIX_DEPTH_UI] = { 4, 128, 1, 0x23, 4, 0, 0x001fc0cf, 0x001c0000 },
   [IMPACT_PIX_DEPTH_F] = { 4, 128, 1, 0x23, 4, 0, 0x001fc0cf, 0x001c0000 },
   [IMPACT_PIX_STENCIL_UB] = { 1, 128, 4, 0x10, 4, 1, 0x001fc0ff, 0x00180000 },
   [IMPACT_PIX_STENCIL_US] = { 2, 128, 2, 0x11, 4, 2, 0x001fc0ff, 0x00180000 },
   [IMPACT_PIX_STENCIL_UI] = { 4, 128, 1, 0x13, 4, 3, 0x001fc0ff, 0x00180000 },
   [IMPACT_PIX_STENCIL_F] = { 4, 128, 1, 0x13, 4, 0, 0x001fc0ff, 0x00180000 },
};

#define F_ONE		0x3f800000u
#define F_255		0x437f0000u
#define F_1_255		0x3b808081u
#define F_1_65535	0x37800080u

static const uint32_t pack_rgba8[8] = {
   0x83800, 0x83000, 0x82800, 0x82000, 0x81800, 0x81000, 0x80800, 0x40080000
};
static const uint32_t pack_z32[8] = {
   0x202000, 0x40200000, 0x202000, 0x40200000, 0x202000, 0x40200000,
   0x202000, 0x40200000
};
static const uint32_t pack_z16[8] = {
   0x103000, 0x102000, 0x101000, 0x40100000, 0x103000, 0x102000, 0x101000,
   0x40100000
};
static const uint32_t pack_s8[8] = {
   0x2202000, 0x42200000, 0x2202000, 0x42200000, 0x2202000, 0x42200000,
   0x2202000, 0x42200000
};

/* Zoom classes of the RGBA path (§5.10 item 7) */
static bool
zoom_y(const struct impact_pix_draw *d)
{
   return d->zy != 1.0f && d->zy != -1.0f;
}

static bool
zoom_x_frac(const struct impact_pix_draw *d)
{
   return fabsf(d->zx) != floorf(fabsf(d->zx));
}

/* zoomed extent of n source pixels: ceil(n |z|) [T: 17 x 0.5 = 9, x 1.5 = 26] */
static unsigned
zext(unsigned n, float z)
{
   return (unsigned) ceilf(n * fabsf(z));
}

/* PIO below 8 KiB of host bytes, DMA from 8 KiB; zoom_x != +-1 and
 * CopyPixels always DMA, the stencil fast path DMA [T: zd-*, pz-*; depth
 * 6400 bytes PIO, 8192 DMA (pgdepthw); RGBA ub 5120 PIO, 14884 DMA
 * (pgrgba); stencil I]
 */
static bool
pix_dma(const struct impact_pix_draw *d)
{
   return d->dma || (uint64_t) d->pitch * d->h >= 8192 ||
          fabsf(d->zx) != 1.0f;
}

/* A stage block (or LUT table) recorded per GE for an uneven two-GE line */
struct pp_rec {
   bool lut, cram;
   unsigned op;			/* a GE op of n words (once for both GEs) */
   uint32_t addr, zmask, off;
   unsigned n;
   const uint32_t *e;		/* LUT entries, or the words of a long block */
   uint32_t w[32];
};

/* Where stage blocks go: the stream (both GEs alike, the second zeroed when
 * idle), or a record list for a GE of its own; a line program has at most
 * 20 blocks (RGBA with LUT, X and Y zoom)
 */
#define PP_MAX_REC 24

struct pp_sink {
   struct impact_cmdbuf *cb;
   bool idle, record;
   unsigned nrec;
   struct pp_rec rec[PP_MAX_REC];
};

static struct pp_rec *
pp_rec_add(struct pp_sink *s)
{
   assert(s->nrec < PP_MAX_REC);
   memset(&s->rec[s->nrec], 0, sizeof(s->rec[0]));
   return &s->rec[s->nrec++];
}

static void
emit_block(struct pp_sink *s, bool cram, uint32_t addr,
           const uint32_t *w, unsigned n, uint32_t zmask)
{
   struct pp_rec *r;

   if (!s->record) {
      impact_gemem_pp(s->cb, cram, addr, w, n, zmask, s->idle);
      return;
   }
   r = pp_rec_add(s);
   r->cram = cram;
   r->addr = addr;
   r->zmask = zmask;
   r->n = n;
   /* long blocks (convolution taps) stay where they are */
   if (n > ARRAY_SIZE(r->w))
      r->e = w;
   else
      memcpy(r->w, w, 4 * n);
}

static void
emit_op(struct pp_sink *s, unsigned op, const uint32_t *w, unsigned n)
{
   struct pp_rec *r;

   if (!s->record) {
      impact_opv(s->cb, op, n, w);
      return;
   }
   assert(n <= ARRAY_SIZE(r->w));
   r = pp_rec_add(s);
   r->op = op;
   r->n = n;
   memcpy(r->w, w, 4 * n);
}

/* LUT load 0x8904 {n / 4} + raw {n % 4, 4n, ERAM base, 0, table offset,
 * n, entries} [T: pm-*]
 */
static void
emit_lut_raw(struct impact_cmdbuf *cb, uint32_t base, uint32_t off,
             unsigned n, const uint32_t *e)
{
   uint32_t *p;

   impact_op1(cb, 0x89, n / 4);
   p = impact_raw(cb, 6 + n);
   p[0] = n % 4;
   p[1] = 4 * n;
   p[2] = base;
   p[3] = 0;
   p[4] = off;
   p[5] = n;
   memcpy(p + 6, e, 4 * n);
}

static void
emit_lut_table(struct pp_sink *s, uint32_t base, uint32_t off,
               unsigned n, const uint32_t *e)
{
   struct pp_rec *r;

   if (!s->record) {
      emit_lut_raw(s->cb, base, off, n, e);
      return;
   }
   r = pp_rec_add(s);
   r->lut = true;
   r->addr = base;
   r->off = off;
   r->n = n;
   r->e = e;
}

/* A colour-table group: index clamp (n - 1), the tables in pieces of 256
 * (R|G from 0, B|A from off_ba), LUT state (5 words without a load), I2F
 * 1/65535 [T: imgscene ct-*, §5.12.1]
 */
static void
emit_img_lut(struct pp_sink *s, uint32_t pw, const struct impact_img_lut *l,
             unsigned c24, unsigned m24, bool tables)
{
   const uint32_t f = impact_fui((float) (l->n - 1));
   const bool load = tables && l->rg;
   const uint32_t lut[14] = {
      pw, 0, pw, c24, m24, l->ctl, l->var, 0, l->off_ba, 0, l->off_ba, 0,
      l->off_ba, 0x4b000000
   };
   const uint32_t i2f[6] = { pw, 0, pw, c24, m24, F_1_65535 };
   uint32_t v[17];
   unsigned i;

   v[0] = pw; v[1] = 0; v[2] = pw; v[3] = c24; v[4] = m24;
   for (i = 5; i < 17; i++)
      v[i] = f;
   emit_block(s, false, l->clamp, v, 17, IMP_PPZ_I2F);
   for (i = 0; load && 256 * i < l->n; i++)
      emit_lut_table(s, l->var, 0x100 * i, MIN2(256, l->n - 256 * i), l->rg + 256 * i);
   for (i = 0; load && 256 * i < l->n; i++)
      emit_lut_table(s, l->var, l->off_ba + 0x100 * i, MIN2(256, l->n - 256 * i),
                     l->ba + 256 * i);
   emit_block(s, false, l->lut, lut, load ? 14 : 5, IMP_PPZ_I2F);
   emit_block(s, false, l->i2f, i2f, 6, IMP_PPZ_I2F);
}

/*
 * The convolution stage after the I2F and colour table: control {line
 * memory 0x80c8, I2F + 1, 0, 0x10, taps, 0, capacity x2, output columns, 0,
 * 1, 0 x4, line memory variable} (idle GE: words 6..8 cleared), with the
 * first column chunk the ERAM move of the taps below 0xf2 (0x850c, sent
 * before them) and the taps; the post convolution scale/bias block after
 * it [T: cs-*, cw-*, c2-post-scale-bias]
 */
static void
emit_conv_stage(struct pp_sink *s, const struct impact_hq *hq,
                const struct impact_img_draw *g, unsigned rw, unsigned co,
                bool tables)
{
   const struct impact_img_conv *cv = &g->cv;
   const uint32_t ctl[16] = {
      0x80c8, hq->pp_i2f + 1, 0, 0x10, cv->taps_addr, 0, cv->cap, cv->cap, rw,
      0, 1, 0, 0, 0, 0, cv->lb_var
   };

   emit_block(s, true, cv->ctl, ctl, 16, 0x1c0);
   if (tables) {
      if (cv->move) {
         const uint32_t mv[3] = { cv->move_n, cv->taps_addr, cv->move_var };

         emit_op(s, 0x85, mv, 3);
      }
      emit_block(s, true, cv->taps_addr, cv->taps, cv->ntaps, 0);
   }
   if (g->pc_sb) {
      uint32_t v[29];

      v[0] = cv->cap; v[1] = 0; v[2] = cv->cap; v[3] = co / 24; v[4] = co % 24;
      memcpy(v + 5, g->pc_sbv, 24 * 4);
      emit_block(s, false, g->pc_sb_addr, v, 29, IMP_PPZ_SB);
   }
}

/* The stage parameters of one GE line format: wpl words, rows_per source
 * rows per line (negative for flipped Y), lbytes host bytes per line; LUT
 * tables and table words only with the first column chunk [T:
 * px-map-rgba-all-draw128].  A convolution: wpl input columns, rw output
 * columns (0: none), every stage at the class's line capacity, the stages
 * after it with the output's components, lbytes 4 rw
 */
static void
emit_pix_stages_ge(struct pp_sink *s, const struct impact_hq *hq,
                   const struct impact_pix_draw *d, unsigned wpl, unsigned comps,
                   int rows_per, unsigned lbytes, bool tables, unsigned rw)
{
   const bool conv = d->img && d->img->conv;
   const uint32_t pw = conv ? d->img->cv.cap : hq->pp_word;
   const uint32_t i2f_rgba = hq->i2f_host[IMPACT_HQ_HOST_RGBA];
   const unsigned c = comps, c24 = c / 24, m24 = c % 24;
   const unsigned co = conv ? 4 * rw : c, co24 = co / 24, mo24 = co % 24;
   const unsigned wo = conv ? rw : wpl;
   const uint32_t w0 = 4 * (wpl | 1);
   const bool yz = zoom_y(d), xf = zoom_x_frac(d) && fabsf(d->zx) > 1.0f;
   const uint32_t cleanup[7] = {
      (lbytes % 8) ? 0x42000000 : 0, 0x42010000, w0, 1, 0x34000, 0,
      (uint32_t) rows_per
   };
   const uint32_t store[1] = { hq->ent234 }, ystore[1] = { hq->ent235 };
   uint32_t v[29];
   const uint32_t *pack;
   unsigned i;

   switch (d->type) {
   case IMPACT_PIX_RGBA_UB: {
      const uint32_t i2f[6] = { w0, i2f_rgba, pw, c24, m24, F_1_255 };
      const uint32_t cmat[5] = { (4 * wo) / 8, (4 * wo) % 8, 0, pw, pw };

      emit_block(s, false, hq->pp_i2f, i2f, 6, IMP_PPZ_I2F);
      if (d->scale_bias) {
         v[0] = pw; v[1] = 0; v[2] = pw; v[3] = c24; v[4] = m24;
         memcpy(v + 5, d->sb, 24 * 4);
         emit_block(s, false, hq->pp_scale_bias, v, 29, IMP_PPZ_SB);
      }
      if (d->lut) {
         const uint32_t lut[14] = {
            pw, 0, pw, c24, m24, 0xc, d->lut_base, 0, 0x100, 0, 0x100,
            0, 0x100, 0x4b000000
         };
         const uint32_t i2f16[6] = { pw, 0, pw, c24, m24, F_1_65535 };

         v[0] = pw; v[1] = 0; v[2] = pw; v[3] = c24; v[4] = m24;
         for (i = 0; i < 12; i++)
            memcpy(&v[5 + i], &d->lut_scale[i % 4], 4);
         emit_block(s, false, hq->pp_map_clamp, v, 17, IMP_PPZ_I2F);
         if (tables) {
            emit_lut_table(s, d->lut_base, 0, d->lut_n[0], d->lut_tab[0]);
            emit_lut_table(s, d->lut_base, 0x100, d->lut_n[1], d->lut_tab[1]);
         }
         emit_block(s, false, hq->pp_lut, lut, tables ? 14 : 5, IMP_PPZ_I2F);
         emit_block(s, false, hq->pp_i2f2, i2f16, 6, IMP_PPZ_I2F);
      }
      for (i = 0; d->img && i < d->img->npre; i++) {
         if (conv && i == d->img->nct)
            emit_conv_stage(s, hq, d->img, rw, co, tables);
         if (conv && i >= d->img->nct)
            emit_img_lut(s, pw, &d->img->lut[i], co24, mo24, tables);
         else
            emit_img_lut(s, pw, &d->img->lut[i], c24, m24, tables);
      }
      if (conv && d->img->npre <= d->img->nct)
         emit_conv_stage(s, hq, d->img, rw, co, tables);
      emit_block(s, true, hq->pp_cmat, cmat, 5, IMP_PPZ_CMAT);
      if (d->img && d->img->cm_sb) {
         v[0] = pw; v[1] = 0; v[2] = pw; v[3] = co24; v[4] = mo24;
         memcpy(v + 5, d->img->cm_sbv, 24 * 4);
         emit_block(s, false, d->img->cm_sb_addr, v, 29, IMP_PPZ_SB);
      }
      for (i = d->img ? d->img->npre : 0; d->img && i < d->img->nlut; i++)
         emit_img_lut(s, pw, &d->img->lut[i], co24, mo24, tables);
      /* histogram {var, 4, 0x100, w - 1 x2, pw, line components, 4},
       * minmax {pw, line pixels / 3, 4 (pixels mod 3), 4, 0, 0, 1.0}; idle
       * GE: words 5, 6 / 0..2 cleared [T: hist-*, mm-*, mm-dp-*,
       * combo-c2-hist 0x38; mod 3 = 2 I]
       */
      if (d->img && d->img->hist) {
         const uint32_t f = impact_fui(d->img->hist_scale);
         const uint32_t h[8] = { d->img->hist_var, 4, 0x100, f, f, pw, co, 4 };

         emit_block(s, true, d->img->hist_addr, h, 8, 0x60);
      }
      if (d->img && d->img->mm) {
         const uint32_t m[7] = { pw, co / 4 / 3, 4 * ((co / 4) % 3), 4, 0, 0, F_ONE };

         emit_block(s, true, d->img->mm_addr, m, 7, 0x7);
      }
      v[0] = pw; v[1] = (yz || xf) ? 0 : 0x1a000; v[2] = pw;
      v[3] = co24; v[4] = mo24;
      for (i = 5; i < 17; i++)
         v[i] = F_255;
      emit_block(s, false, hq->pp_clamp, v, 17, IMP_PPZ_I2F);
      pack = pack_rgba8;
      break;
   }
   case IMPACT_PIX_DEPTH_UI: {
      /* line components / 8, % 8 [T: 128 -> 0x10/0, 60 -> 7/4, 63 -> 7/7] */
      const uint32_t sa[7] = { w0, i2f_rgba, pw, c / 8, c % 8, 0xffffffff, 0 };
      const uint32_t i2f[6] = { pw, 0, pw, c24, m24, 0x30000001 };

      emit_block(s, true, hq->pp_shift_add, sa, 7, IMP_PPZ_I2F);
      emit_block(s, false, hq->pp_i2f, i2f, 6, IMP_PPZ_I2F);
      if (d->scale_bias) {
         v[0] = pw; v[1] = 0; v[2] = pw; v[3] = c24; v[4] = m24;
         memcpy(v + 5, d->sb, 24 * 4);
         emit_block(s, false, hq->pp_scale_bias, v, 29, IMP_PPZ_SB);
      }
   }
      /* fallthrough */
   case IMPACT_PIX_DEPTH_F:
      v[0] = d->type == IMPACT_PIX_DEPTH_F ? w0 : pw;
      v[1] = 0x1a000; v[2] = pw; v[3] = c24; v[4] = m24;
      for (i = 5; i < 17; i++)
         v[i] = 0x4f7fffff;	/* 4294967040.0 */
      emit_block(s, false, hq->pp_map_clamp, v, 17, IMP_PPZ_I2F);
      pack = pack_z32;
      break;
   case IMPACT_PIX_DEPTH_US:
   case IMPACT_PIX_DEPTH_UB: {
      const bool us = d->type == IMPACT_PIX_DEPTH_US;
      const uint32_t i2f[6] = {
         w0, i2f_rgba, pw, c24, m24, us ? F_1_65535 : F_1_255
      };

      emit_block(s, false, hq->pp_i2f, i2f, 6, IMP_PPZ_I2F);
      v[0] = pw; v[1] = 0x1a000; v[2] = pw; v[3] = c24; v[4] = m24;
      for (i = 5; i < 17; i++)
         v[i] = us ? 0x477fff00 : F_255;	/* 65535.0 / 255.0 */
      emit_block(s, false, hq->pp_map_clamp, v, 17, IMP_PPZ_I2F);
      pack = us ? pack_z16 : pack_rgba8;
      break;
   }
   case IMPACT_PIX_STENCIL_F: {
      const uint32_t i2f[6] = { w0, i2f_rgba, pw, c24, m24, F_ONE };
      const uint32_t mask[6] = { pw, 0x1a000, pw, c24, m24, 0x1ff };

      emit_block(s, true, hq->pp_ci_head, i2f, 6, IMP_PPZ_I2F);
      emit_block(s, true, hq->pp_ci_tail, mask, 6, IMP_PPZ_I2F);
      pack = pack_s8;
      break;
   }
   default: {
      const uint32_t mask[6] = {
         w0, 0x1a000, 0, wpl / 24, wpl % 24, 0xffffffff
      };

      emit_block(s, true, hq->pp_ci_tail, mask, 6, IMP_PPZ_I2F);
      pack = pack_s8;
      break;
   }
   }

   if (xf) {
      /* __glMgrInitXZoomState [T]: b = line components % 24 / 2 */
      for (i = 0; i < 19; i++)
         v[i] = 0;
      v[0] = yz ? 0 : 0x1a000; v[1] = pw; v[2] = pw; v[3] = c24;
      v[4] = m24 / 2; v[5] = 4; v[6] = 0x60;
      for (i = 1; i < 6; i++)
         v[7 + 2 * i] = v[8 + 2 * i] = 0x10 * i;
      if (!yz)
         emit_block(s, false, hq->pp_xzoom, v, 19, IMP_PPZ_XZOOM);
   }
   emit_block(s, true, hq->pp_cleanup, cleanup, 7, IMP_PPZ_CLEANUP);
   emit_block(s, true, hq->pp_store, conv ? &d->img->cv.store : store, 1, 0);
   if (yz) {
      const float rz = 1.0f / fabsf(d->zy);
      const uint32_t z18e[5] = { pw, c / 16, c % 16, 0, impact_fui(rz) };

      emit_block(s, true, hq->pp_yzoom, z18e, 5, IMP_PPZ_YZOOM);
      emit_block(s, true, hq->pp_store, ystore, 1, 0);
      if (xf) {
         static const uint32_t e1c0[1] = { 0x1a000 };

         uint32_t cleanup2[7];

         /* the second cleanup has word 0 cleared [T: pz-1.5-17, -128] */
         memcpy(cleanup2, cleanup, sizeof(cleanup2));
         cleanup2[0] = 0;
         emit_block(s, false, hq->pp_xzoom, v, 19, IMP_PPZ_XZOOM);
         emit_block(s, true, hq->pp_cleanup, cleanup2, 7, IMP_PPZ_CLEANUP);
         emit_block(s, true, hq->pp_store, store, 1, 0);
         emit_block(s, false, hq->pp_xzoom, e1c0, 1, IMP_PPZ_XZOOM);
         emit_block(s, true, hq->pp_store, ystore, 1, 0);
      }
   }
   emit_block(s, true, hq->pp_pack, pack, 8, 0);
}

/* the recorded blocks of both GEs, a GE op once */
static void
pp_emit_recs(struct impact_cmdbuf *cb, const struct pp_sink *a, const struct pp_sink *b)
{
   unsigned i;

   assert(a->nrec == b->nrec);
   for (i = 0; i < a->nrec; i++) {
      const struct pp_rec *ra = &a->rec[i], *rb = &b->rec[i];

      if (ra->op)
         impact_opv(cb, ra->op, ra->n, ra->w);
      else if (ra->lut)
         emit_lut_raw(cb, ra->addr, ra->off, ra->n, ra->e);
      else
         impact_gemem(cb, ra->cram, ra->addr, ra->e ? ra->e : ra->w, ra->n,
                      rb->e ? rb->e : rb->w, rb->n);
   }
}

/* The stage blocks of a line: one set for both GEs, or with an uneven
 * two-GE split each GE's own (wpl_b words, lbytes_b bytes) in the second-GE
 * lists [T: depth 123 -> {0xf4, 7, 4} / {0xfc, 7, 7}, m24 0xc / 0xf,
 * cleanup 0 / 0x42000000]
 */
static void
emit_pix_stages(struct impact_cmdbuf *cb, const struct impact_hq *hq,
                const struct impact_pix_draw *d, unsigned wpl, unsigned wpl_b,
                int rows_per, unsigned lbytes, unsigned lbytes_b, bool idle,
                bool tables)
{
   const struct impact_pix_type *t = &pix_types[d->type];
   struct pp_sink a = { .cb = cb, .idle = idle }, b = { .cb = cb, .record = true };

   if (!wpl_b || (wpl_b == wpl && lbytes_b == lbytes)) {
      emit_pix_stages_ge(&a, hq, d, wpl, wpl * t->cpw, rows_per, lbytes, tables, 0);
      return;
   }
   /* GE 1's line ends inside its last word: the components of its bytes, not
    * words x cpw [T: depth us 123 -> 63, RGBA ub 123 -> 252 (c24 10, m24 12)]
    */
   a.record = true;
   emit_pix_stages_ge(&a, hq, d, wpl, wpl * t->cpw, rows_per, lbytes, tables, 0);
   emit_pix_stages_ge(&b, hq, d, wpl_b, lbytes_b * t->cpw / 4, rows_per, lbytes_b, tables, 0);
   pp_emit_recs(cb, &a, &b);
}

/* A convolution line: GE 0 in_a input / rw_a output columns, GE 1 in_b /
 * rw_b (0: idle), one source row per line [T: cw-*]
 */
static void
emit_conv_stages(struct impact_cmdbuf *cb, const struct impact_hq *hq,
                 const struct impact_pix_draw *d, unsigned in_a, unsigned rw_a,
                 unsigned in_b, unsigned rw_b, bool idle, bool tables)
{
   struct pp_sink a = { .cb = cb, .idle = idle }, b = { .cb = cb, .record = true };

   if (!in_b || (in_a == in_b && rw_a == rw_b)) {
      emit_pix_stages_ge(&a, hq, d, in_a, 4 * in_a, 1, 4 * rw_a, tables, rw_a);
      return;
   }
   a.record = true;
   emit_pix_stages_ge(&a, hq, d, in_a, 4 * in_a, 1, 4 * rw_a, tables, rw_a);
   emit_pix_stages_ge(&b, hq, d, in_b, 4 * in_b, 1, 4 * rw_b, tables, rw_b);
   pp_emit_recs(cb, &a, &b);
}

/*
 * The chain of an RGBA ub transfer with imaging stages, no zoom: pairs
 * (entry of the next stage, parameter of this one), the source first, the
 * store entry last [T: every imgscene chain, §5.12.2]
 */
static void
emit_img_chain(struct impact_context *imp, const struct impact_pix_draw *d)
{
   const struct impact_hq *hq = imp->hq;
   const struct impact_img_draw *g = d->img;
   uint32_t st[2 * 24], c[2 * 24];
   unsigned n = 0, i;

#define ST(e, p) do { st[2 * n] = (e); st[2 * n + 1] = (p); n++; } while (0)
#define ST_LUT(l) do { ST(hq->ent222, (l)->clamp); ST(hq->ent219, (l)->lut); \
                       ST(hq->ent229, (l)->i2f); } while (0)
   /* the convolution, its post scale/bias [T: combo-ct-c2, c2-post-scale-bias] */
#define ST_CONV(g) do { ST((g)->cv.entry, (g)->cv.ctl); \
                        if ((g)->pc_sb) ST(hq->ent232, (g)->pc_sb_addr); } while (0)
   ST(0, 0);
   ST(hq->ent229, hq->pp_i2f);
   if (d->scale_bias)
      ST(hq->ent232, hq->pp_scale_bias);
   if (d->lut) {
      ST(hq->ent222, hq->pp_map_clamp);
      ST(hq->ent219, hq->pp_lut);
      ST(hq->ent229, hq->pp_i2f2);
   }
   for (i = 0; i < g->npre; i++) {
      if (g->conv && i == g->nct)
         ST_CONV(g);
      ST_LUT(&g->lut[i]);
   }
   if (g->conv && g->npre <= g->nct)
      ST_CONV(g);
   ST(hq->ent223, hq->pp_cmat);
   if (g->cm_sb)
      ST(hq->ent232, g->cm_sb_addr);
   for (; i < g->nlut; i++)
      ST_LUT(&g->lut[i]);
   if (g->hist)
      ST(g->hist_entry, g->hist_addr);
   if (g->mm)
      ST(g->mm_entry, g->mm_addr);
   ST(hq->ent222, hq->pp_clamp);
#undef ST_CONV
#undef ST_LUT
#undef ST
   for (i = 0; i + 1 < n; i++) {
      c[2 * i] = st[2 * (i + 1)];
      c[2 * i + 1] = st[2 * i + 1];
   }
   c[2 * i] = hq->ent234;
   c[2 * i + 1] = st[2 * i + 1];
   /* longer chains run on the host (impact_imaging_board_possible) */
   assert(n <= 13);
   impact_emit_chain(imp, c, 2 * n);
}

/* The pixel-path program of a draw [T: chains of pz-*, pt-*, pm-*, zd-*] */
static void
emit_pix_chain(struct impact_context *imp, const struct impact_pix_draw *d)
{
   const struct impact_hq *hq = imp->hq;
   const bool xf = zoom_x_frac(d) && fabsf(d->zx) > 1.0f;

   switch (d->type) {
   case IMPACT_PIX_RGBA_UB:
      if (d->img) {
         emit_img_chain(imp, d);
      } else if (d->scale_bias) {
         const uint32_t c[10] = {
            hq->ent229, 0, hq->ent232, hq->pp_i2f, hq->ent223,
            hq->pp_scale_bias, hq->ent222, hq->pp_cmat, hq->ent234, hq->pp_clamp
         };

         impact_emit_chain(imp, c, 10);
      } else if (d->lut) {
         const uint32_t c[14] = {
            hq->ent229, 0, hq->ent222, hq->pp_i2f, hq->ent219, hq->pp_map_clamp,
            hq->ent229, hq->pp_lut, hq->ent223, hq->pp_i2f2, hq->ent222,
            hq->pp_cmat, hq->ent234, hq->pp_clamp
         };

         impact_emit_chain(imp, c, 14);
      } else if (xf && zoom_y(d)) {
         const uint32_t c[12] = {
            hq->ent229, 0, hq->ent223, hq->pp_i2f, hq->ent222, hq->pp_cmat,
            hq->ent286, hq->pp_clamp, hq->ent277, hq->pp_yzoom, hq->ent287,
            hq->pp_xzoom
         };

         impact_emit_chain(imp, c, 12);
      } else if (xf) {
         const uint32_t c[10] = {
            hq->ent229, 0, hq->ent223, hq->pp_i2f, hq->ent222, hq->pp_cmat,
            hq->ent277, hq->pp_clamp, hq->ent234, hq->pp_xzoom
         };

         impact_emit_chain(imp, c, 10);
      } else {
         const uint32_t c[8] = {
            hq->ent229, 0, hq->ent223, hq->pp_i2f, hq->ent222, hq->pp_cmat,
            zoom_y(d) ? hq->ent235 : hq->ent234, hq->pp_clamp
         };

         impact_emit_chain(imp, c, 8);
      }
      break;
   case IMPACT_PIX_DEPTH_UI:
      if (d->scale_bias) {
         const uint32_t c[10] = {
            hq->ent233, 0, hq->ent229, hq->pp_shift_add, hq->ent232,
            hq->pp_i2f, hq->ent222, hq->pp_scale_bias, hq->ent234,
            hq->pp_map_clamp
         };

         impact_emit_chain(imp, c, 10);
      } else {
         const uint32_t c[8] = {
            hq->ent233, 0, hq->ent229, hq->pp_shift_add, hq->ent222,
            hq->pp_i2f, hq->ent234, hq->pp_map_clamp
         };

         impact_emit_chain(imp, c, 8);
      }
      break;
   case IMPACT_PIX_DEPTH_F: {
      const uint32_t c[4] = { hq->ent222, 0, hq->ent234, hq->pp_map_clamp };

      impact_emit_chain(imp, c, 4);
      break;
   }
   case IMPACT_PIX_DEPTH_US:
   case IMPACT_PIX_DEPTH_UB: {
      const uint32_t c[6] = {
         hq->ent229, 0, hq->ent222, hq->pp_i2f, hq->ent234, hq->pp_map_clamp
      };

      impact_emit_chain(imp, c, 6);
      break;
   }
   case IMPACT_PIX_STENCIL_F: {
      const uint32_t c[6] = {
         hq->ent227, 0, hq->ent230, hq->pp_ci_head, hq->ent234, hq->pp_ci_tail
      };

      impact_emit_chain(imp, c, 6);
      break;
   }
   default: {
      const uint32_t c[4] = { hq->ent230, 0, hq->ent234, hq->pp_ci_tail };

      impact_emit_chain(imp, c, 4);
      break;
   }
   }
}

/* X zoom step registers 0x155/0x154: integer zoom 0x100 |z|, fractional
 * floor(K src / dst) with K 256 below 1, 512 above [T: 0.5, 1.5]; at zoom 1
 * they are unused (stale in the traces): the integer step 0x100 [I]
 */
static uint32_t
zoom_step(const struct impact_pix_draw *d, unsigned src, unsigned dst)
{
   const float z = fabsf(d->zx);

   if (z == floorf(z))
      return 0x100 * (uint32_t) z;
   return (z < 1.0f ? 256 : 512) * src / MAX2(dst, 1);
}

/*
 * DrawPixels / CopyPixels through a convolution (§5.12.3) [T: cs-*, cw-*,
 * c2-op-*, octane-si 1 GE, octane-mxi-hw 2 GE]: column chunks overlapping
 * by fw - 1 input columns; a 1-GE line of cv.chunk columns, on two GEs one
 * column less per GE.  Two GEs from 32 columns or above that line: GE 0
 * (columns / 2) & ~1 of its own, the fw - 1 after them to both, GE 1 the
 * rest; from two GE lines (line - fw + 1 own columns each) on chunks of
 * those two [T: 7x7 36 -> 18/12, 38 -> 16/16, 40 -> 16/16 + 2]; 0x8d20 {own
 * 0, own 1, shared, ...} flags
 * bit 0 own 0 + shared odd, 1 own 1 + fw - 1 odd, 2/3/4 a zero word.
 * One source row per line, the reduced rectangle in e34, PIO for
 * DrawPixels, DMA for CopyPixels, 0x8600 after taps moved to ERAM.  An
 * empty result draws nothing.  The stage set of a chunk is left out when
 * equal to the last one without the taps.
 */
static bool
draw_pixels_conv(struct impact_context *imp, const struct impact_pix_draw *d,
                 struct impact_bo *src)
{
   struct impact_cmdbuf *cb = &imp->cmd;
   const struct impact_hq *hq = imp->hq;
   const struct impact_img_conv *cv = &d->img->cv;
   const struct impact_pix_type *t = &pix_types[d->type];
   static const uint32_t texoff[4] = { 1, 0, 0, 0 };
   const uint32_t save_rss[5] = { 0x01e03929, 0x01400000, t->save2, t->save3, 3 };
   static const uint32_t e31e[1] = { 0x18d };
   static const uint32_t r156[1][2] = { { 0x156, 0xffffffff } };
   static const uint32_t r191[2] = { 0, 0x3f800000 };
   const uint32_t r155[2][3] = {
      { 0x155, 0x100, hq->tag_155 }, { 0x154, 0x100, hq->tag_154 }
   };
   const unsigned b = cv->fw - 1, rh = d->h - (cv->fh - 1);
   const bool ge2 = cb->num_ge > 1;
   const unsigned cap2 = cv->chunk - 1, own = cap2 - b;
   unsigned ix, cw;
   int sel = -1;

   if (d->w < cv->fw || d->h < cv->fh)
      return true;
   if (d->dma) {
      sel = impact_dma_bo(imp, src, IMPACT_SUBMIT_BO_READ);
      if (sel < 0)
         return false;
   }
   /* the taps load with the chain, as a table [T: cs-* every draw] */
   cb->pp[IMPACT_PP_CHAIN].len = 0;
   emit_pix_chain(imp, d);
   impact_opv(cb, IMP_OP_TEXMODE_SAVE, 4, texoff);
   imp->tex_on = false;
   impact_state_clobber(imp, IMPACT_ST_TEXTURE);
   impact_opv(cb, IMP_OP_RSS_SAVE, 5, save_rss);
   impact_gemem(cb, false, hq->pix_mode, e31e, 1, NULL, 0);

   for (ix = 0; ix + b < d->w; ix += cw - b) {
      const unsigned rem = d->w - ix;
      const bool split = ge2 && (rem >= 32 || rem > cap2);
      unsigned x0, x1 = 0, x2 = 0, rw, start;
      uint32_t x[8], r159v;

      if (split && rem >= 2 * own + b) {
         x0 = x1 = own;
         x2 = b;
         cw = 2 * own + b;
      } else if (split) {
         x0 = (rem / 2) & ~1u;
         x1 = rem - x0 - b;
         x2 = b;
         cw = rem;
      } else {
         cw = MIN2(rem, ge2 ? cap2 : cv->chunk);
         x0 = cw;
      }
      rw = cw - b;

      /* the first chunk's set always, with the taps */
      if (!ix)
         cb->pp[IMPACT_PP_STAGES].len = 0;
      start = cb->used;
      emit_conv_stages(cb, hq, d, split ? x0 + b : cw, split ? x0 : rw,
                       split ? x1 + b : 0, split ? x1 : 0, ge2 && !split, !ix);
      impact_pp_end(cb, IMPACT_PP_STAGES, start);
      if (!ix) {
         start = cb->used;
         emit_conv_stages(cb, hq, d, split ? x0 + b : cw, split ? x0 : rw,
                          split ? x1 + b : 0, split ? x1 : 0, ge2 && !split, false);
         impact_pp_end(cb, IMPACT_PP_STAGES, start);
         cb->used = start;
      }

      impact_gemem(cb, true, hq->pp_host_zoom, r191, 2, NULL, 0);
      impact_reglist(cb, r155, 2);
      /* bit 16: an odd output width [T: c10080 / c00080] */
      r159v = 0x00c00000 | t->desc | ((rw & 1) << 16);
      {
         const uint32_t r159[1][2] = { { 0x159, r159v } };

         impact_reglist_b(cb, r159, 1);
      }
      impact_op0(cb, IMP_OP_DRAW_PIX_D7);
      {
         const uint32_t e34[6] = {
            ix, 0, ix + rw - 1, rh - 1, (rh << 16) | rw, 1
         };
         const uint32_t e43[6] = {
            (uint32_t) cv->e43, (0x80c8 + 3 * cv->cap) >> 1, 0x80c8 >> 1,
            (0x80c8 + 6 * cv->cap) >> 1, t->e43, 0
         };

         memcpy(imp->pp_send, e43, sizeof(imp->pp_send));
         impact_gemem(cb, false, hq->pp_rect, e34, 6, NULL, 0);
         impact_gemem(cb, false, hq->pp_send, e43, 6, NULL, 0);
      }
      x[0] = x0;
      x[1] = x1;
      x[2] = x2;
      x[3] = d->h % 3;
      x[4] = d->h / 3;
      x[5] = 1;
      x[6] = hq->xfer_draw;
      x[7] = ((x0 + x2) & 1) | (((x1 + b) & 1) << 1) | (!x0 << 2) | (!x2 << 3) |
             (!x1 << 4) | (d->dma ? 0x80 : 0);
      impact_opv(cb, IMP_OP_PIXEL_XFER, 8, x);
      imp->tx_valid = false;
      if (d->dma) {
         if (cw == d->w && d->pitch == 4 * cw && !(cw & 1))
            impact_emit_dma_rows(imp, sel, d->off, d->h, 4 * cw);
         else
            impact_emit_dma_write(imp, sel, d->pitch, d->off + 4 * ix, d->h, 4 * cw);
      } else {
         const GLubyte *row = (const GLubyte *) src->map + d->off + 4 * ix;
         unsigned y;

         for (y = 0; y < d->h; y++, row += d->pitch)
            memcpy(impact_raw(cb, cw), row, 4 * cw);
      }
      impact_reglist_b(cb, r156, 1);
   }
   if (cv->move)
      impact_op0(cb, 0x86);
   impact_op0(cb, IMP_OP_RSS_RESTORE);
   impact_op0(cb, IMP_OP_DRAW_PIX_END);
   return true;
}

/* Host->board pixels at the GE raster position (DrawPixels, CopyPixels
 * draw, mapped buffer write-back) in column chunks of the line capacity
 * [T 128 -> 69 + 59 HQ4, 79 + 49 hq3.u]; the e34 rectangle is relative to
 * the raster position, zoomed, negative zoom running from raster - 1
 * downwards (§5.10 item 7, 8)
 */
bool
impact_draw_pixels(struct impact_context *imp, const struct impact_pix_draw *d,
                   struct impact_bo *src)
{
   struct impact_cmdbuf *cb = &imp->cmd;
   const struct impact_hq *hq = imp->hq;
   const struct impact_pix_type *t = &pix_types[d->type];
   const bool dma = pix_dma(d), yz = zoom_y(d);
   const bool fast = dma && t->fast;
   static const uint32_t texoff[4] = { 1, 0, 0, 0 };
   const uint32_t save_rss[5] = { 0x01e03929, 0x01400000, t->save2, t->save3, 3 };
   static const uint32_t e31e[1] = { 0x18d };
   static const uint32_t r156[1][2] = { { 0x156, 0xffffffff } };
   const unsigned dst_h = zext(d->h, d->zy);
   const uint32_t r191[2] = {
      (d->h * fabsf(d->zy) != (float) dst_h) ? impact_fui(-1.0f / d->zy) : 0,
      impact_fui(1.0f / fabsf(d->zy))
   };
   const bool ge2 = cb->num_ge > 1;
   /* two GEs: one pixel less per GE [T: 128, 256, 640x1], RGBA ub 136 [T:
    * 160 -> 136 + 24]; 2- and 4-byte depth/stencil pixels in columns of
    * twice the GE line [T: depth ui/f 400 -> 380 + 20, 640 -> 380 + 260,
    * us 760 -> 552 + 208, 1000 -> 552 + 448]
    */
   const bool zs2 = ge2 && t->cpp >= 2 && d->type != IMPACT_PIX_RGBA_UB;
   const unsigned chunk = fast ? d->w :
                          zs2 ? 2 * zs2_cap(t->cpp) :
                          ge2 ? 2 * (hq->draw_chunk - 1) : hq->draw_chunk;
   unsigned cx, cw;
   int sel = -1;

   if (d->img && d->img->conv)
      return draw_pixels_conv(imp, d, src);
   if (dma) {
      sel = impact_dma_bo(imp, src, IMPACT_SUBMIT_BO_READ);
      if (sel < 0)
         return false;
   }

   emit_pix_chain(imp, d);
   impact_opv(cb, IMP_OP_TEXMODE_SAVE, 4, texoff);
   imp->tex_on = false;
   impact_state_clobber(imp, IMPACT_ST_TEXTURE);
   impact_opv(cb, IMP_OP_RSS_SAVE, 5, save_rss);
   impact_gemem(cb, false, hq->pix_mode, e31e, 1, NULL, 0);

   for (cx = 0; cx < d->w; cx += cw) {
      bool split = false, odd_split = false;
      unsigned rowbytes, row_words, total, wpl, wpl_b, gewords, gebytes, lines, rows_per;
      unsigned lbytes, lbytes_b;
      unsigned x0, x1;
      bool whole;
      uint32_t r159v;

      cw = MIN2(d->w - cx, chunk);
      if (ge2 && !fast && t->cpp >= 2) {
         /* 2- and 4-byte pixels: the whole row in one transfer from 32 words
          * on, the first GE half the row's words rounded down to even, the
          * second the rest [T: depth ui 61/62/63/120/122/123/126 -> 30/31,
          * 30/32, 30/33, 60/60, 60/62, 60/63, 62/64; depth us 123 -> 30/32]
          */
         split = DIV_ROUND_UP(cw * t->cpp, 4) >= 32;
      } else if (ge2 && !fast) {
         /* two GEs take half a chunk row each from 32 words on, in whole
          * words [T: even halves]; the rest of an odd chunk goes alone
          */
         const unsigned unit = 2 * 4 / t->cpp, even = cw - cw % unit;

         if (even * t->cpp >= 4 * 32) {
            split = true;
            cw = even;
         }
      }
      rowbytes = cw * t->cpp;
      row_words = DIV_ROUND_UP(rowbytes, 4);
      total = row_words * d->h;
      whole = cw == d->w && d->pitch == rowbytes && !(rowbytes % 8);
      wpl = MIN2(total, t->cap);
      x0 = zext(cx, d->zx);
      x1 = zext(cx + cw, d->zx);
      if (split && t->cpp >= 2) {
         /* GE 1 at most a line of the chunk: GE 0 takes the rest [T: RGBA ub
          * 135 -> 68/67]
          */
         const unsigned capw = zs2 ? zs2_cap(t->cpp) / t->cpw : chunk / 2;

         gewords = (row_words / 2) & ~1u;
         if (row_words - gewords > capw)
            gewords = capw;
         odd_split = 2 * gewords != row_words || 4 * row_words != rowbytes;
      } else {
         gewords = split ? row_words / 2 : row_words;
      }
      gebytes = split && t->cpp >= 2 ? 4 * gewords : split ? rowbytes / 2 : rowbytes;
      wpl_b = split ? row_words - gewords : 0;

      lbytes = gebytes;
      lbytes_b = odd_split ? rowbytes - gebytes : 0;
      if (split && zs2) {
         /* lines of k contiguous rows, k the largest divisor of the height
          * whose GE 1 share fits the GE line, GE 0 k times its row share [T:
          * depth ui 62x40 -> 150/160 x8, 120/122/126x40 -> 120/120, 120/124,
          * 124/128 x20, 136x8 -> 136/136 x4, 200x8 -> 100/100 x8; us 136x8
          * -> 136/136 x2, 160x8 -> 80/80 x4]
          */
         const unsigned share_b = (row_words - gewords) * t->cpw;
         unsigned k = 1;

         if (!yz && whole)
            for (k = MIN2(zs2_cap(t->cpp) / MAX2(share_b, 1), d->h);
                 k > 1 && d->h % k; k--)
               ;
         k = MAX2(k, 1);
         wpl = k * gewords;
         wpl_b = k * row_words - wpl;
         rows_per = k;
         lines = d->h / k;
         lbytes = 4 * wpl;
         lbytes_b = k * rowbytes - 4 * wpl;
      } else if (!yz && whole && !odd_split && !(wpl % row_words) && !(total % wpl) &&
                 (!split || !((total / wpl) & 1))) {
         /* lines of whole rows only while both GEs take equal halves */
         rows_per = wpl / row_words;
         lines = total / wpl;
         if (split) {
            lines /= 2;
            rows_per *= 2;
         }
         wpl_b = split ? wpl : 0;
         lbytes = 4 * wpl;
      } else {
         wpl = gewords;
         rows_per = 1;
         lines = d->h;
      }

      if (!fast) {
         const unsigned start = cb->used;

         /* an uneven split: GE 1's line of wpl_b words, rowbytes - gebytes bytes */
         emit_pix_stages(cb, hq, d, wpl, odd_split ? wpl_b : 0,
                         d->zy < 0 ? -(int) rows_per : (int) rows_per,
                         lbytes, lbytes_b, ge2 && !split, cx == 0);
         impact_pp_end(cb, IMPACT_PP_STAGES, start);
      }
      impact_gemem(cb, true, hq->pp_host_zoom, r191, 2, NULL, 0);
      {
         const uint32_t step = zoom_step(d, cw, x1 - x0);
         const uint32_t r155[2][3] = {
            { 0x155, step, hq->tag_155 }, { 0x154, step, hq->tag_154 }
         };

         impact_reglist(cb, r155, 2);
      }
      /* an odd word count per line (bit 16), the end pad bytes (15:14); a
       * row split by the vendor rule: the row's [T: c10023, c08021]
       */
      r159v = 0x00c00000 | t->desc |
              (odd_split ? ((row_words & 1) << 16) | ((4 * row_words - rowbytes) << 14) :
                           ((wpl & 1) << 16) | ((4 * gewords - gebytes) << 14));
      if (fabsf(d->zx) != 1.0f)
         r159v |= zoom_x_frac(d) ? 1u << 20 : 1u << 19;
      {
         const uint32_t r159[1][2] = { { 0x159, r159v } };

         impact_reglist_b(cb, r159, 1);
      }
      impact_op0(cb, IMP_OP_DRAW_PIX_D7);
      {
         const uint32_t e34[6] = {
            d->zx < 0 ? -1 - (int) x0 : x0, d->zy < 0 ? (uint32_t) -1 : 0,
            d->zx < 0 ? -(int) x1 : x1 - 1,
            d->zy < 0 ? -(int) dst_h : dst_h - 1,
            /* source width doubled with the X-zoom stage [T: pz-1.5-*] */
            (dst_h << 16) | (zoom_x_frac(d) && fabsf(d->zx) > 1.0f ? 2 * cw : cw),
            1
         };

         impact_gemem(cb, false, hq->pp_rect, e34, 6, NULL, 0);
      }
      if (fast) {
         /* __glMgrFastSendPixels: 0x000c0004 0x600 | t, 0x9d10 {0, a, b,
          * xfer_draw} with a/b = bytes / 2048, bytes % 2048 / 4 [T values, I]
          */
         /* the HQ pads each DMA row to a doubleword: the GE counts padded
          * rows [T: stencil 123x123 {7, 0x160} = 123 * 128]
          */
         const uint32_t bytes = ALIGN(rowbytes, 8) * d->h;
         const uint32_t fsp[4] = {
            0, bytes / 2048, (bytes % 2048) / 4, hq->xfer_draw
         };

         impact_unit1(cb, IMP_HQ_0C, 0x600 | t->fast);
         impact_opv(cb, 0x9d, 4, fsp);
         if (d->pitch == rowbytes && !(rowbytes % 8))
            impact_emit_dma_rows(imp, sel, d->off, d->h, rowbytes);
         else
            impact_emit_dma_write(imp, sel, d->pitch, d->off, d->h, rowbytes);
         impact_unit1(cb, IMP_HQ_0C, 0xe00);
         impact_reglist_b(cb, r156, 1);
         {
            static const uint32_t zero1[1] = { 0 };

            impact_gemem(cb, true, hq->pp_fast, zero1, 1, NULL, 0);
         }
         continue;
      }
      {
         uint32_t e43[6] = { 0, 0, 0, 0, t->e43, 0 };

         /* with histogram / minmax: {~0, line memory at 6 t, 0, 12 t} of
          * the tile geometry, t = (0x7ce - split) / 3 [T HQ4 0x43b2, 0x4064,
          * 0x4700: hist-32, mm; I other sets]; else the last such words
          */
         if (d->img && (d->img->hist || d->img->mm)) {
            const uint32_t tg = (0x7ce - hq->pp_split) / 3;

            imp->pp_send[0] = 0xffffffff;
            imp->pp_send[1] = (0x80c8 + 6 * tg) >> 1;
            imp->pp_send[2] = 0x80c8 >> 1;
            imp->pp_send[3] = (0x80c8 + 12 * tg) >> 1;
         }
         memcpy(e43, imp->pp_send, sizeof(imp->pp_send));
         impact_gemem(cb, false, hq->pp_send, e43, 6, NULL, 0);
      }
      impact_emit_xfer(imp, wpl, wpl_b, lines, 1, hq->xfer_draw, dma && !yz);
      if (dma) {
         if (whole)
            impact_emit_dma_rows(imp, sel, d->off, d->h, rowbytes);
         else
            impact_emit_dma_write(imp, sel, d->pitch, d->off + cx * t->cpp, d->h, rowbytes);
      } else {
         const GLubyte *row = (const GLubyte *) src->map + d->off + cx * t->cpp;
         unsigned y;

         for (y = 0; y < d->h; y++, row += d->pitch) {
            uint32_t *p = impact_raw(cb, row_words);

            p[row_words - 1] = 0;
            memcpy(p, row, rowbytes);
         }
      }
      impact_reglist_b(cb, r156, 1);
   }
   impact_op0(cb, IMP_OP_RSS_RESTORE);
   impact_op0(cb, IMP_OP_DRAW_PIX_END);
   return true;
}

/* GE raster position at window (x, y, z): identity modelview, ortho over
 * the window with depth 0..1, then RasterPos3f (eye z = -z); the GL groups
 * are re-sent at the next validation [T tokens]
 */
static void
emit_raster_window(struct impact_context *imp, float x, float y, float z)
{
   struct gl_context *ctx = &imp->glCtx;
   struct impact_cmdbuf *cb = &imp->cmd;
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   const float W = MAX2(fb->Width, 1), H = MAX2(fb->Height, 1);
   const float ortho[6] = { 0.0f, W, 0.0f, H, 0.0f, 1.0f };
   const uint32_t vp[4] = { 0, 0, (uint32_t) W, (uint32_t) H };
   const float dr[2] = { 0.0f, 1.0f };
   const float *c = ctx->Current.RasterColor;
   unsigned i;
   uint32_t *p;

   imp->bm.valid = false;
   impact_op1(cb, IMP_OP_MATRIX_MODE, GL_PROJECTION);
   impact_op0(cb, IMP_OP_LOAD_IDENTITY);
   impact_opf(cb, IMP_OP_ORTHO, 6, ortho);
   impact_op1(cb, IMP_OP_MATRIX_MODE, GL_MODELVIEW);
   impact_op0(cb, IMP_OP_LOAD_IDENTITY);
   impact_opv(cb, IMP_OP_VIEWPORT, 4, vp);
   impact_opf(cb, IMP_OP_DEPTH_RANGE, 2, dr);
   impact_op0(cb, IMP_OP_LIGHTING_OFF);
   for (i = 0; i < 6; i++)
      impact_op1(cb, IMP_OP_CLIP_DISABLE, 0x3000 + i);

   p = impact_cmd_space(cb, 9);
   cb->cur_color_ok = false;
   p[0] = IMP_COLOR4F;
   p[1] = impact_fui(c[0]);
   p[2] = impact_fui(c[1]);
   p[3] = impact_fui(c[2]);
   p[4] = impact_fui(c[3]);
   p[5] = IMP_RASTERPOS3F;
   p[6] = impact_fui(x);
   p[7] = impact_fui(y);
   p[8] = impact_fui(-z);

   impact_state_clobber(imp, IMPACT_ST_MATRIX | IMPACT_ST_VIEWPORT | IMPACT_ST_LIGHT |
                        IMPACT_ST_MATERIAL | IMPACT_ST_TRANSFORM);
}

/*
 * Selection: points at window (x, y) and depths z0, z1 under the window
 * projection of emit_raster_window, which the GE records as hits of the
 * current names (a raster position's hit made by Mesa's RasterPos)
 */
void
impact_select_window_points(struct impact_context *imp, float x, float y,
                            float z0, float z1)
{
   struct impact_cmdbuf *cb = &imp->cmd;
   uint32_t *p;

   impact_validate_state(imp);
   emit_raster_window(imp, x, y, z0);
   p = impact_cmd_space(cb, 10);
   p[0] = IMP_HDR(IMP_OP_BEGIN + GL_POINTS, 0);
   p[1] = IMP_VERTEX3F;
   p[2] = impact_fui(x);
   p[3] = impact_fui(y);
   p[4] = impact_fui(-z0);
   p[5] = IMP_VERTEX3F;
   p[6] = impact_fui(x);
   p[7] = impact_fui(y);
   p[8] = impact_fui(-z1);
   p[9] = IMP_HDR(IMP_OP_END + GL_POINTS, 0);
}

void
impact_set_raster_window(struct impact_context *imp, float x, float y, float z)
{
   impact_validate_state(imp);
   emit_raster_window(imp, x, y, z);
}

static GLenum
rb_buffer(struct impact_renderbuffer *irb)
{
   return irb->buffer == GL_BACK ? GL_BACK : GL_FRONT;
}

static unsigned
rb_plane(const struct gl_renderbuffer *rb)
{
   switch (rb->_BaseFormat) {
   case GL_DEPTH_COMPONENT:
      return IMPACT_PLANE_DEPTH;
   case GL_STENCIL_INDEX:
      return IMPACT_PLANE_STENCIL;
   default:
      return IMPACT_PLANE_RGBA;
   }
}

static GLenum
read_buffer_of(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
   struct impact_renderbuffer *irb = impact_renderbuffer(rb);

   if (irb && irb->buffer != GL_NONE)
      return rb_buffer(irb);
   /* depth/stencil planes belong to the drawing bank */
   return ctx->DrawBuffer->ColorDrawBuffer[0] == GL_FRONT ||
          ctx->DrawBuffer->ColorDrawBuffer[0] == GL_FRONT_LEFT ?
          GL_FRONT : GL_BACK;
}

/* attachments that can hold a host copy, by GL buffer bit */
static const gl_buffer_index sh_index[] = {
   BUFFER_FRONT_LEFT, BUFFER_BACK_LEFT, BUFFER_DEPTH, BUFFER_STENCIL
};

static struct impact_renderbuffer *
fb_irb(struct gl_framebuffer *fb, gl_buffer_index i)
{
   return fb ? impact_renderbuffer(fb->Attachment[i].Renderbuffer) : NULL;
}

/* the host copy no longer reaches the DMA engine once its submission ran */
static void
sh_idle(struct impact_context *imp, struct impact_bo *bo)
{
   unsigned i;

   for (i = 0; i < imp->cmd.nr_bos; i++)
      if (imp->cmd.bo_refs[i] == bo) {
         impact_flush_cmds(imp);
         break;
      }
   impact_cmd_wait_seq(&imp->cmd, bo->last_seq, false);
}

static bool
sh_alloc(struct impact_context *imp, struct impact_renderbuffer *irb)
{
   struct gl_renderbuffer *rb = &irb->base.Base;
   const GLint stride = rb->Width * _mesa_get_format_bytes(rb->Format);

   if (irb->sh_bo && irb->sh_w == (GLint) rb->Width && irb->sh_h == (GLint) rb->Height)
      return true;
   impact_sw_drop(irb);
   irb->sh_bo = impact_bo_create_host(&imp->screen->bom, MAX2((uint64_t) stride * rb->Height, 4096));
   if (irb->sh_bo && !impact_bo_map(irb->sh_bo)) {
      impact_bo_unref(irb->sh_bo);
      irb->sh_bo = NULL;
   }
   if (!irb->sh_bo)
      return false;
   irb->sh_w = rb->Width;
   irb->sh_h = rb->Height;
   irb->sh_stride = stride;
   return true;
}

void
impact_sw_drop(struct impact_renderbuffer *irb)
{
   impact_bo_unref(irb->sh_bo);
   irb->sh_bo = NULL;
   irb->sh_valid = irb->sh_dirty = false;
}

/* rows y0 .. y1 - 1 of the host copy newer than the board */
static void
sh_mark(struct impact_renderbuffer *irb, GLint y0, GLint y1)
{
   y0 = MAX2(y0, 0);
   y1 = MIN2(y1, irb->sh_h);
   if (y0 >= y1)
      return;
   if (!irb->sh_dirty) {
      irb->sh_y0 = y0;
      irb->sh_y1 = y1;
   } else {
      irb->sh_y0 = MIN2(irb->sh_y0, y0);
      irb->sh_y1 = MAX2(irb->sh_y1, y1);
   }
   irb->sh_dirty = true;
}

/* raw write-back of host pixels: fragment operations off except the written
 * plane, colour into the mapped bank only, depth as 32-bit and stencil as
 * byte DrawPixels (§5.10 item 8)
 */
static void
rb_write_back(struct impact_context *imp, struct impact_renderbuffer *irb,
              struct impact_bo *bo, uint32_t off, GLint x, GLint y, GLint w, GLint h,
              GLint pitch)
{
   static const enum impact_pix type[3] = {
      IMPACT_PIX_RGBA_UB, IMPACT_PIX_DEPTH_UI, IMPACT_PIX_STENCIL_UB
   };
   const unsigned plane = rb_plane(&irb->base.Base);
   const bool q = imp->sw_quiet;
   struct impact_pix_draw d;

   imp->sw_quiet = true;
   memset(&d, 0, sizeof(d));
   d.type = type[plane];
   d.w = w;
   d.h = h;
   d.pitch = pitch;
   d.off = off;
   d.zx = d.zy = 1.0f;
   impact_set_raster_window(imp, x, y, 0.0f);
   impact_emit_passthrough_fragment(imp, plane);
   if (plane == IMPACT_PLANE_RGBA) {
      const uint32_t sel[2] = { imp->hq->draw_sel, rb_buffer(irb) };
      uint32_t dw[3];

      impact_draw_buffer_words(impact_back_code(&imp->glCtx.Visual), rb_buffer(irb), dw);

      impact_opv(&imp->cmd, IMP_OP_BUFFER_SEL, 2, sel);
      impact_opv(&imp->cmd, IMP_OP_DRAW_BUFFER, 3, dw);
      impact_state_clobber(imp, IMPACT_ST_BUFFERS);
   }
   impact_draw_pixels(imp, &d, bo);
   imp->sw_quiet = q;
}

/* Host copies of the draw framebuffer named by bits: newer ones written to
 * the board; dropped (the board will change the pixels) unless keep
 */
void
impact_sw_release(struct impact_context *imp, GLbitfield bits, bool keep)
{
   struct gl_framebuffer *fb = imp->glCtx.DrawBuffer;
   unsigned i;

   if (!fb || !_mesa_is_winsys_fbo(fb))
      return;
   for (i = 0; i < ARRAY_SIZE(sh_index); i++) {
      struct impact_renderbuffer *irb = fb_irb(fb, sh_index[i]);

      if (!(bits & BITFIELD_BIT(sh_index[i])) || !irb || !irb->sh_valid || irb->sh_mapped)
         continue;
      if (irb->sh_dirty) {
         impact_prim_close(imp);
         rb_write_back(imp, irb, irb->sh_bo, irb->sh_y0 * irb->sh_stride, 0, irb->sh_y0,
                       irb->sh_w, irb->sh_y1 - irb->sh_y0, irb->sh_stride);
         irb->sh_dirty = false;
      }
      if (!keep)
         irb->sh_valid = false;
   }
}

void
impact_sw_mark_dirty(struct impact_context *imp, GLbitfield bits)
{
   unsigned i;

   for (i = 0; i < ARRAY_SIZE(sh_index); i++) {
      struct impact_renderbuffer *irb = fb_irb(imp->glCtx.DrawBuffer, sh_index[i]);

      if ((bits & BITFIELD_BIT(sh_index[i])) && irb && irb->sh_valid)
         sh_mark(irb, imp->glCtx.DrawBuffer->_Ymin, imp->glCtx.DrawBuffer->_Ymax);
   }
}

/* A clear of the whole buffer overwrites every pixel: a buffer with an
 * allocated host copy of its size takes it without reading back
 */
void
impact_sw_adopt_cleared(struct impact_context *imp, GLbitfield mask)
{
   struct gl_context *ctx = &imp->glCtx;
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   unsigned i;

   if (!fb || !_mesa_is_winsys_fbo(fb) || (IMPACT_DEBUG & IMPACT_DEBUG_NO_SW_COPY) ||
       fb->_Xmin || fb->_Ymin || fb->_Xmax != (GLint) fb->Width || fb->_Ymax != (GLint) fb->Height)
      return;
   for (i = 0; i < ARRAY_SIZE(sh_index); i++) {
      const gl_buffer_index b = sh_index[i];
      struct impact_renderbuffer *irb = fb_irb(fb, b);
      bool full;

      if (!(mask & BITFIELD_BIT(b)) || !irb || irb->sh_valid || !irb->sh_bo ||
          irb->sh_w != (GLint) irb->base.Base.Width || irb->sh_h != (GLint) irb->base.Base.Height)
         continue;
      full = b == BUFFER_DEPTH ? ctx->Depth.Mask :
             b == BUFFER_STENCIL ? (ctx->Stencil.WriteMask[0] & 0xff) == 0xff :
             GET_COLORMASK(ctx->Color.ColorMask, 0) == 0xf;
      if (!full)
         continue;
      sh_idle(imp, irb->sh_bo);
      irb->sh_valid = true;
      irb->sh_dirty = false;
      irb->sh_v0 = 0;
      irb->sh_v1 = irb->sh_h;
   }
}

/* buffers of the draw framebuffer held on the host */
GLbitfield
impact_sw_owned(struct impact_context *imp)
{
   struct gl_framebuffer *fb = imp->glCtx.DrawBuffer;
   GLbitfield bits = 0;
   unsigned i;

   if (!fb || !_mesa_is_winsys_fbo(fb))
      return 0;
   for (i = 0; i < ARRAY_SIZE(sh_index); i++) {
      struct impact_renderbuffer *irb = fb_irb(fb, sh_index[i]);

      if (irb && irb->sh_valid)
         bits |= BITFIELD_BIT(sh_index[i]);
   }
   return bits;
}

/* a board draw under the current state: its colour buffers, depth with the
 * depth test and stencil with the stencil test come back to the board
 */
void
impact_sw_release_for_draw(struct impact_context *imp)
{
   const struct gl_context *ctx = &imp->glCtx;
   GLbitfield bits = BUFFER_BIT_FRONT_LEFT | BUFFER_BIT_BACK_LEFT;

   if (imp->sw_quiet || !impact_sw_owned(imp))
      return;
   if (ctx->Depth.Test)
      bits |= BUFFER_BIT_DEPTH;
   if (_mesa_stencil_is_enabled(ctx))
      bits |= BUFFER_BIT_STENCIL;
   impact_sw_release(imp, bits, false);
}

/* the host copy of the board buffer read at (buffer, plane) written back */
static void
sw_sync_read(struct impact_context *imp, GLenum buffer, unsigned plane)
{
   struct gl_framebuffer *fb = imp->glCtx.DrawBuffer;
   gl_buffer_index i;

   if (imp->sw_quiet || !impact_sw_owned(imp))
      return;
   i = plane == IMPACT_PLANE_DEPTH ? BUFFER_DEPTH :
       plane == IMPACT_PLANE_STENCIL ? BUFFER_STENCIL :
       buffer == GL_BACK ? BUFFER_BACK_LEFT : BUFFER_FRONT_LEFT;
   if (fb_irb(fb, i))
      impact_sw_release(imp, BITFIELD_BIT(i), true);
}

/* rb is one of the draw framebuffer's attachments */
static bool
in_draw_fb(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   unsigned i;

   for (i = 0; fb && i < ARRAY_SIZE(sh_index); i++)
      if (fb->Attachment[sh_index[i]].Renderbuffer == rb)
         return true;
   return false;
}

/*
 * Rows y0 .. y1 - 1 of the host copy valid: the valid range grows to the
 * hull of both, the rows it gains are read back (all at once, one wait)
 */
static void
sh_rows(struct impact_context *imp, struct impact_renderbuffer *irb, GLint y0, GLint y1)
{
   struct gl_renderbuffer *rb = &irb->base.Base;
   GLint v0, v1, r[2][2], k;
   bool q;

   y0 = MAX2(y0, 0);
   y1 = MIN2(y1, irb->sh_h);
   if (!irb->sh_valid) {
      irb->sh_valid = true;
      irb->sh_dirty = false;
      irb->sh_v0 = irb->sh_v1 = y0;
   }
   if (y0 >= y1)
      return;
   v0 = irb->sh_v0;
   v1 = irb->sh_v1;
   if (v0 >= v1) {
      r[0][0] = y0;
      r[0][1] = y1;
      r[1][0] = r[1][1] = 0;
      v0 = y0;
      v1 = y1;
   } else {
      r[0][0] = MIN2(y0, v0);
      r[0][1] = v0;
      r[1][0] = v1;
      r[1][1] = MAX2(y1, v1);
      v0 = r[0][0];
      v1 = r[1][1];
   }
   if (r[0][0] >= r[0][1] && r[1][0] >= r[1][1]) {
      sh_idle(imp, irb->sh_bo);
      return;
   }
   q = imp->sw_quiet;
   imp->sw_quiet = true;
   for (k = 0; k < 2; k++)
      if (r[k][0] < r[k][1])
         impact_read_rect(imp, irb->sh_bo, r[k][0] * irb->sh_stride, irb->sh_stride,
                          read_buffer_of(&imp->glCtx, rb), rb_plane(rb), 0, r[k][0],
                          irb->sh_w, r[k][1] - r[k][0]);
   impact_finish(imp);
   imp->sw_quiet = q;
   irb->sh_v0 = v0;
   irb->sh_v1 = v1;
}

/*
 * Mappings of the window buffers: a mapping of the whole buffer (swrast's
 * span rendering) or of a buffer held on the host returns the host copy,
 * read back from the board only when it is not valid; the copy stays the
 * buffer's contents until a board operation needs it.  Other mappings read
 * and write back their rectangle.
 */
static void
impactMapRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb,
                      GLuint x, GLuint y, GLuint w, GLuint h, GLbitfield mode,
                      GLubyte **out_map, GLint *out_stride, bool flip_y)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   struct impact_renderbuffer *irb = impact_renderbuffer(rb);
   const unsigned cpp = _mesa_get_format_bytes(rb->Format);
   /* rows packed as libGLcore's DrawPixels / ReadPixels of an unpadded image:
    * DMA pitch = row bytes [T: depth 123 0x1ec, stencil 123 0x7b]
    */
   const GLint stride = w * cpp;
   const bool whole = !x && !y && w == rb->Width && h == rb->Height;

   if (!irb) {
      _swrast_map_soft_renderbuffer(ctx, rb, x, y, w, h, mode,
                                    out_map, out_stride, flip_y);
      return;
   }

   *out_map = NULL;
   *out_stride = 0;
   if (!w || !h)
      return;

   if ((irb->sh_valid || whole) && !(IMPACT_DEBUG & IMPACT_DEBUG_NO_SW_COPY) &&
       in_draw_fb(ctx, rb) && sh_alloc(imp, irb)) {
      /* span rendering reads and writes only the batch's rows */
      if (whole && (mode & GL_MAP_INVALIDATE_RANGE_BIT) && !irb->sh_valid) {
         sh_idle(imp, irb->sh_bo);
         irb->sh_valid = true;
         irb->sh_dirty = false;
         irb->sh_v0 = 0;
         irb->sh_v1 = irb->sh_h;
      } else if (imp->sw_rendering && whole) {
         sh_rows(imp, irb, imp->sw_need0, imp->sw_need1);
      } else {
         sh_rows(imp, irb, y, y + h);
      }
      irb->sh_mapped = true;
      irb->map_mode = mode;
      irb->map_y = y;
      irb->map_h = h;
      *out_map = (GLubyte *) irb->sh_bo->map + y * irb->sh_stride + x * cpp;
      *out_stride = irb->sh_stride;
      return;
   }

   irb->map_bo = impact_staging_get(imp, (uint64_t) stride * h);
   if (!irb->map_bo)
      return;

   if (!(mode & GL_MAP_INVALIDATE_RANGE_BIT)) {
      impact_read_rect(imp, irb->map_bo, 0, stride,
                       read_buffer_of(ctx, rb), rb_plane(rb), x, y, w, h);
      impact_finish(imp);
   }

   irb->map = irb->map_bo->map;
   irb->map_mode = mode;
   irb->map_x = x;
   irb->map_y = y;
   irb->map_w = w;
   irb->map_h = h;
   irb->map_stride = stride;
   *out_map = irb->map;
   *out_stride = stride;
}

/* written: in span rendering depth only under the depth test with depth
 * writes (swrast's only depth stores, clears are marked by impactClear)
 */
static bool
map_written(struct gl_context *ctx, struct impact_renderbuffer *irb)
{
   if (!(irb->map_mode & GL_MAP_WRITE_BIT))
      return false;
   if (IMPACT_CONTEXT(ctx)->sw_rendering && rb_plane(&irb->base.Base) == IMPACT_PLANE_DEPTH)
      return ctx->Depth.Test && ctx->Depth.Mask;
   return true;
}

static void
impactUnmapRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   struct impact_renderbuffer *irb = impact_renderbuffer(rb);

   if (!irb) {
      _swrast_unmap_soft_renderbuffer(ctx, rb);
      return;
   }
   if (irb->sh_mapped) {
      irb->sh_mapped = false;
      if (!map_written(ctx, irb))
         return;
      /* span rendering: the rows its primitives touched (pixel operations
       * mark all), other mappings their rectangle
       */
      if (imp->sw_rendering) {
         GLint box[4];

         _swrast_dirty_box(ctx, box);
         sh_mark(irb, box[1], box[3]);
      } else {
         sh_mark(irb, irb->map_y, irb->map_y + irb->map_h);
      }
      return;
   }
   if (!irb->map_bo)
      return;

   if (irb->map_mode & GL_MAP_WRITE_BIT)
      rb_write_back(imp, irb, irb->map_bo, 0, irb->map_x, irb->map_y, irb->map_w,
                    irb->map_h, irb->map_stride);

   impact_staging_put(imp, irb->map_bo);
   irb->map_bo = NULL;
   irb->map = NULL;
}

/*
 * Rows a span render batch can touch: a pixel operation (swrast marked all
 * at its start) the scissor rows, primitives the extent of tnl's window
 * positions widened by more than swrast's dirty box adds, the viewport's
 * rows when clipping can make vertices on its edges
 */
static void
batch_rows(struct gl_context *ctx, GLint *y0, GLint *y1)
{
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
   GLint box[4];
   float scale[3], translate[3], lo, hi;
   GLint r;
   GLuint i;

   *y0 = fb->_Ymin;
   *y1 = fb->_Ymax;
   _swrast_dirty_box(ctx, box);
   if (box[0] < box[2] || !VB->Count || !VB->NdcPtr || (VB->ClipOrMask & CLIP_FRUSTUM_BITS) ||
       ctx->Point._Attenuated || ctx->VertexProgram.PointSizeEnabled)
      return;
   _mesa_get_viewport_xform(ctx, 0, scale, translate);
   lo = hi = VB->NdcPtr->data[0][1];
   for (i = 1; i < VB->Count; i++) {
      const float y = *(const float *) ((const GLubyte *) VB->NdcPtr->data + i * VB->NdcPtr->stride + 4);

      lo = MIN2(lo, y);
      hi = MAX2(hi, y);
   }
   r = (GLint) (MAX2(ctx->Line.Width, ctx->Point.Size) * 0.5f) + 4;
   *y0 = MAX2(*y0, (GLint) (lo * scale[1] + translate[1]) - r);
   *y1 = MIN2(*y1, (GLint) (hi * scale[1] + translate[1]) + r);
}

static void
impact_span_render_start(struct gl_context *ctx)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);

   impact_flush_cmds(imp);
   if (ctx->RenderMode == GL_RENDER) {
      batch_rows(ctx, &imp->sw_need0, &imp->sw_need1);
      imp->sw_rendering = true;
      _swrast_span_render_start(ctx);
   }
}

static void
impact_span_render_finish(struct gl_context *ctx)
{
   _swrast_flush(ctx);
   if (ctx->RenderMode == GL_RENDER) {
      _swrast_span_render_finish(ctx);
      IMPACT_CONTEXT(ctx)->sw_rendering = false;
   }
   _swrast_dirty_reset(ctx);
}

void
impact_init_span_funcs(struct gl_context *ctx)
{
   struct swrast_device_driver *swdd = _swrast_GetDeviceDriverReference(ctx);

   swdd->SpanRenderStart = impact_span_render_start;
   swdd->SpanRenderFinish = impact_span_render_finish;
}

static bool
simple_pixelstore(const struct gl_pixelstore_attrib *p)
{
   return !p->SwapBytes && !p->LsbFirst && !p->Invert;
}

static bool
winsys_color_rb(struct gl_renderbuffer *rb)
{
   struct impact_renderbuffer *irb = impact_renderbuffer(rb);

   return irb && irb->buffer != GL_NONE && irb->bo;
}

static void
impactReadPixels(struct gl_context *ctx, GLint x, GLint y,
                 GLsizei width, GLsizei height, GLenum format, GLenum type,
                 const struct gl_pixelstore_attrib *pack, GLvoid *pixels)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   struct gl_renderbuffer *rb = ctx->ReadBuffer->_ColorReadBuffer;
   struct gl_pixelstore_attrib clip = *pack;
   struct impact_bo *bo;
   GLubyte *dst;
   GLint row;

   impact_prepare_render(imp);
   if (ctx->NewState)
      _mesa_update_state(ctx);

   if (dri_imaging_active(ctx) && _mesa_is_color_format(format) &&
       format != GL_COLOR_INDEX) {
      dri_imaging_read_pixels(ctx, x, y, width, height, format, type, pack,
                              pixels);
      return;
   }
   if (format != GL_RGBA || type != GL_UNSIGNED_BYTE ||
       ctx->_ImageTransferState || pack->BufferObj ||
       !simple_pixelstore(pack) || !winsys_color_rb(rb)) {
      _mesa_readpixels(ctx, x, y, width, height, format, type, pack, pixels);
      return;
   }

   if (!_mesa_clip_readpixels(ctx, &x, &y, &width, &height, &clip))
      return;

   bo = impact_staging_get(imp, (uint64_t) width * height * 4);
   if (!bo) {
      _mesa_readpixels(ctx, x, y, width, height, format, type, pack, pixels);
      return;
   }

   impact_read_rect(imp, bo, 0, width * 4, rb_buffer(impact_renderbuffer(rb)),
                    IMPACT_PLANE_RGBA, x, y, width, height);
   impact_finish(imp);

   /* colour buffers have no alpha planes in these visuals */
   for (row = 0; row < height; row++) {
      GLubyte *s = (GLubyte *) bo->map + row * width * 4;
      GLint i;

      dst = _mesa_image_address2d(&clip, pixels, width, height, format, type,
                                  row, 0);
      memcpy(dst, s, width * 4);
      if (!ctx->ReadBuffer->Visual.alphaBits)
         for (i = 0; i < width; i++)
            dst[i * 4 + 3] = 0xff;
   }
   impact_staging_put(imp, bo);
}

/* Board pixel type of a DrawPixels format/type [T: zd-*] */
static bool
pix_type(GLenum format, GLenum type, enum impact_pix *out)
{
   static const struct { GLenum format, type; enum impact_pix pix; } t[] = {
      { GL_RGBA, GL_UNSIGNED_BYTE, IMPACT_PIX_RGBA_UB },
      { GL_DEPTH_COMPONENT, GL_UNSIGNED_BYTE, IMPACT_PIX_DEPTH_UB },
      { GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, IMPACT_PIX_DEPTH_US },
      { GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, IMPACT_PIX_DEPTH_UI },
      { GL_DEPTH_COMPONENT, GL_FLOAT, IMPACT_PIX_DEPTH_F },
      { GL_STENCIL_INDEX, GL_UNSIGNED_BYTE, IMPACT_PIX_STENCIL_UB },
      { GL_STENCIL_INDEX, GL_UNSIGNED_SHORT, IMPACT_PIX_STENCIL_US },
      { GL_STENCIL_INDEX, GL_UNSIGNED_INT, IMPACT_PIX_STENCIL_UI },
      { GL_STENCIL_INDEX, GL_FLOAT, IMPACT_PIX_STENCIL_F },
   };
   unsigned i;

   for (i = 0; i < ARRAY_SIZE(t); i++) {
      if (t[i].format == format && t[i].type == type) {
         *out = t[i].pix;
         return true;
      }
   }
   return false;
}

/* Traced zoom factors (pz-*, pz2-*): x +-1, 0.5, 1.5, 2, 3, 4 (mirror -1
 * only), y +-1, 0.5, 1.5, 2, 3, 4, -2; zoomany takes every factor of the
 * same rules (fractional x below 2, integer x, negative y integer) [I]
 */
static bool
zoom_ok(float zx, float zy)
{
   static const float traced[] = { 0.5f, 1.0f, 1.5f, 2.0f, 3.0f, 4.0f };
   const float ax = fabsf(zx), ay = fabsf(zy);
   bool tx = false, ty = false;
   unsigned i;

   if (zx == 0.0f || zy == 0.0f || (zx < 0.0f && zx != -1.0f) ||
       (zy < 0.0f && zy != floorf(zy)) || (ax != floorf(ax) && ax > 2.0f))
      return false;
   for (i = 0; i < ARRAY_SIZE(traced); i++) {
      tx |= ax == traced[i];
      ty |= ay == traced[i];
   }
   return (tx && ty && (zy > 0.0f || ay <= 2.0f)) ||
          (IMPACT_DEBUG & IMPACT_DEBUG_ZOOM_ANY);
}

static uint32_t
lut16(const struct gl_pixelmap *m, unsigned i)
{
   return i < (unsigned) m->Size ?
          (uint32_t)(CLAMP(m->Map[i], 0.0f, 1.0f) * 65535.0f) : 0xffff;
}

/* RGBA pixel maps as the board LUT: table 0 R << 16 | G, table 1 B | A
 * with n = the larger map of the pair, 0xffff past a map's end; ERAM
 * released and allocated again whenever the maps change, as IRIX does
 * per PixelMap call [T: pm-*]
 */
static bool
lut_prepare(struct impact_context *imp, struct impact_pix_draw *d)
{
   struct gl_context *ctx = &imp->glCtx;
   const struct gl_pixelmap *m[4] = {
      &ctx->PixelMaps.RtoR, &ctx->PixelMaps.GtoG, &ctx->PixelMaps.BtoB,
      &ctx->PixelMaps.AtoA
   };
   const unsigned n0 = MAX2(m[0]->Size, m[1]->Size);
   const unsigned n1 = MAX2(m[2]->Size, m[3]->Size);
   uint32_t *w;
   unsigned i;

   if (imp->lut_max < n0 + n1) {
      w = realloc(imp->lut_words, 4 * (n0 + n1));
      if (!w)
         return false;
      imp->lut_words = w;
      imp->lut_max = n0 + n1;
   }
   w = imp->lut_words;
   {
      bool same = imp->lut_valid && imp->lut_len == n0 + n1;

      for (i = 0; i < n0 + n1; i++) {
         const uint32_t v = i < n0 ? lut16(m[0], i) << 16 | lut16(m[1], i) :
                            lut16(m[2], i - n0) << 16 | lut16(m[3], i - n0);

         same = same && w[i] == v;
         w[i] = v;
      }
      imp->lut_len = n0 + n1;

      if (!same) {
         const int fd = imp->screen->sPriv->fd;
         struct drm_impact_eram_alloc req;

         if (imp->lut_valid) {
            struct drm_impact_eram_free fr = {
               .ctx = imp->hw_ctx, .index = imp->lut_index
            };

            impact_flush_cmds(imp);
            drmIoctl(fd, DRM_IOCTL_IMPACT_ERAM_FREE, &fr);
            imp->lut_valid = false;
         }
         memset(&req, 0, sizeof(req));
         req.ctx = imp->hw_ctx;
         req.size = 0x200;	/* pixel map block of the vendor client [T] */
         if (drmIoctl(fd, DRM_IOCTL_IMPACT_ERAM_ALLOC, &req))
            return false;
         imp->lut_index = req.index;
         /* the GE reads the block address from the resource variable
          * emh + index the kernel wrote [T: pm-*, px-map-* 0xc99 + i]
          */
         imp->lut_addr = imp->screen->ge_sym[IMPACT_SYM_EMH] + req.index;
         imp->lut_valid = true;
      }
   }
   d->lut = true;
   d->lut_base = imp->lut_addr;
   d->lut_n[0] = n0;
   d->lut_n[1] = n1;
   d->lut_tab[0] = w;
   d->lut_tab[1] = w + n0;
   for (i = 0; i < 4; i++)
      d->lut_scale[i] = m[i]->Size - 1;
   return true;
}

/* Pixel transfer of the board: RGBA scale/bias, RGBA maps (LUT),
 * depth scale/bias for 32-bit depth; zoom only without transfer; stencil
 * shift/offset and maps stay in meta/swrast [T: pt-*, pm-*]
 */
static bool
pix_transfer(struct impact_context *imp, struct impact_pix_draw *d)
{
   struct gl_context *ctx = &imp->glCtx;
   const struct gl_pixel_attrib *p = &ctx->Pixel;
   const bool zoom = p->ZoomX != 1.0f || p->ZoomY != 1.0f;
   unsigned i;

   d->zx = p->ZoomX;
   d->zy = p->ZoomY;
   switch (d->type) {
   case IMPACT_PIX_RGBA_UB:
      if (!zoom_ok(d->zx, d->zy))
         return false;
      if (ctx->_ImageTransferState == IMAGE_SCALE_BIAS_BIT && !zoom) {
         const GLfloat sb[8] = {
            p->RedBias, p->RedScale, p->GreenBias, p->GreenScale,
            p->BlueBias, p->BlueScale, p->AlphaBias, p->AlphaScale
         };

         d->scale_bias = true;
         for (i = 0; i < 24; i++)
            d->sb[i] = sb[i % 8];
         return true;
      }
      if (ctx->_ImageTransferState == IMAGE_MAP_COLOR_BIT && !zoom)
         return lut_prepare(imp, d);
      return !ctx->_ImageTransferState;
   case IMPACT_PIX_DEPTH_UB:
   case IMPACT_PIX_DEPTH_US:
   case IMPACT_PIX_DEPTH_UI:
   case IMPACT_PIX_DEPTH_F:
      if (zoom)
         return false;
      if (p->DepthScale != 1.0f || p->DepthBias != 0.0f) {
         if (d->type != IMPACT_PIX_DEPTH_UI)
            return false;
         d->scale_bias = true;
         for (i = 0; i < 24; i++)
            d->sb[i] = (i & 1) ? p->DepthScale : p->DepthBias;
      }
      return true;
   default:
      return !zoom && !p->IndexShift && !p->IndexOffset && !p->MapStencilFlag;
   }
}

/* Fragments the board pixel path cannot produce: libGLcore draws pixel
 * rectangles with texturing off (__glMgrSaveTexmode(1, 0, 0, 0) in
 * __glMgrim_DrawPixels and __glMgrSlowCopyPixels [S, T: pgdrawtex]) and
 * depth pixels into the depth buffer only (0xd214 clears the PP1 colour
 * buffer field [T: pgdrawz, I]); GL gives them the raster texture
 * coordinates and the raster colour: swrast takes those
 */
static bool
pix_needs_swrast(struct gl_context *ctx, bool depth, bool stencil)
{
   if (stencil)
      return false;
   if (ctx->Texture._EnabledCoordUnits)
      return true;
   return depth && ctx->DrawBuffer->ColorDrawBuffer[0] != GL_NONE &&
          GET_COLORMASK(ctx->Color.ColorMask, 0);
}

/* DrawPixels of RGBA ub (zoom, scale/bias, maps), depth and stencil on the
 * board (§5.10 items 7, 8); everything else through meta (and swrast,
 * which writes depth/stencil through the mapped buffers)
 */
/* a board convolution clips nothing: its reduced w x h output at (x, y)
 * inside the draw bounds, else the host (the source taps of clipped
 * columns would be lost)
 */
static bool
conv_unclipped(struct gl_context *ctx, GLint x, GLint y, GLsizei w, GLsizei h)
{
   const struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct dri_imaging_conv cv;

   if (!(dri_imaging_stages(ctx) & DRI_IMAGING_CONV) || !dri_imaging_conv(ctx, &cv))
      return true;
   w -= cv.w - 1;
   h -= cv.h - 1;
   return w <= 0 || h <= 0 ||
          (x >= fb->_Xmin && y >= fb->_Ymin && x + w <= fb->_Xmax && y + h <= fb->_Ymax);
}

static void
impactDrawPixels(struct gl_context *ctx, GLint x, GLint y,
                 GLsizei width, GLsizei height, GLenum format, GLenum type,
                 const struct gl_pixelstore_attrib *unpack,
                 const GLvoid *pixels)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   struct gl_pixelstore_attrib clip = *unpack;
   struct impact_pix_draw d;
   struct impact_img_draw ig;
   struct impact_bo *bo;
   const GLint x0 = x, y0 = y;
   const GLsizei w0 = width, h0 = height;
   bool img_board = false;
   unsigned cpp;
   GLint row;

   impact_prepare_render(imp);
   if (ctx->NewState)
      _mesa_update_state(ctx);

   memset(&d, 0, sizeof(d));
   /* imaging: RGBA ub without zoom on the board's stages, the rest on the
    * host and the result drawn (§5.12)
    */
   if (dri_imaging_active(ctx) && _mesa_is_color_format(format)) {
      d.type = IMPACT_PIX_RGBA_UB;
      if (format != GL_RGBA || type != GL_UNSIGNED_BYTE || unpack->BufferObj ||
          !simple_pixelstore(unpack) || ctx->Fog.Enabled ||
          (IMPACT_DEBUG & IMPACT_DEBUG_META_PIXELS) ||
          !_mesa_is_winsys_fbo(ctx->DrawBuffer) ||
          pix_needs_swrast(ctx, false, false) ||
          ctx->Pixel.ZoomX != 1.0f || ctx->Pixel.ZoomY != 1.0f ||
          !impact_imaging_board_possible(imp) || !pix_transfer(imp, &d) ||
          !conv_unclipped(ctx, x, y, width, height)) {
         dri_imaging_draw_pixels(ctx, x, y, width, height, format, type,
                                 unpack, pixels);
         return;
      }
      img_board = true;
   }
   if (!img_board && _mesa_is_winsys_fbo(ctx->DrawBuffer) &&
       pix_needs_swrast(ctx, format == GL_DEPTH_COMPONENT ||
                             format == GL_DEPTH_STENCIL,
                        format == GL_STENCIL_INDEX)) {
      _swrast_DrawPixels(ctx, x, y, width, height, format, type, unpack,
                         pixels);
      return;
   }
   if (!img_board &&
       ((IMPACT_DEBUG & IMPACT_DEBUG_META_PIXELS) ||
        !pix_type(format, type, &d.type) || unpack->BufferObj ||
        !simple_pixelstore(unpack) || ctx->Fog.Enabled ||
        !_mesa_is_winsys_fbo(ctx->DrawBuffer) || !pix_transfer(imp, &d))) {
      _mesa_meta_DrawPixels(ctx, x, y, width, height, format, type, unpack,
                            pixels);
      return;
   }
   /* a convolution's source stays whole (conv_unclipped) */
   if (d.zx == 1.0f && d.zy == 1.0f &&
       !(img_board && (dri_imaging_stages(ctx) & DRI_IMAGING_CONV)) &&
       !_mesa_clip_drawpixels(ctx, &x, &y, &width, &height, &clip))
      return;
   if (width <= 0 || height <= 0)
      return;

   cpp = _mesa_bytes_per_pixel(format, type);
   bo = impact_staging_get(imp, (uint64_t) width * height * cpp);
   if (!bo)
      return;
   for (row = 0; row < height; row++)
      memcpy((GLubyte *) bo->map + row * width * cpp,
             _mesa_image_address2d(&clip, pixels, width, height, format, type,
                                   row, 0), width * cpp);

   d.w = width;
   d.h = height;
   d.pitch = width * cpp;
   if (img_board) {
      if (!impact_imaging_board(imp, &ig)) {
         impact_staging_put(imp, bo);
         dri_imaging_draw_pixels(ctx, x0, y0, w0, h0, format, type, unpack,
                                 pixels);
         return;
      }
      d.img = &ig;
   }
   impact_set_raster_window(imp, x, y, ctx->Current.RasterPos[2]);
   impact_validate_state(imp);
   impact_draw_pixels(imp, &d, bo);
   impact_staging_put(imp, bo);
   if (img_board)
      impact_imaging_board_done(imp);
}

/* CopyPixels: readback by DMA into host memory, then a DMA draw of the
 * same plane [T §5.5, pz-copy-*, zt-copy-*]: colour, 32-bit depth, byte
 * stencil (fast path)
 */
static void
impactCopyPixels(struct gl_context *ctx, GLint srcx, GLint srcy,
                 GLsizei width, GLsizei height, GLint dstx, GLint dsty,
                 GLenum type)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   struct gl_renderbuffer *rb;
   struct impact_pix_draw d;
   struct impact_img_draw ig;
   struct impact_bo *bo;
   const bool imaging = type == GL_COLOR && dri_imaging_active(ctx);
   unsigned plane;
   GLenum buffer;

   impact_prepare_render(imp);
   if (ctx->NewState)
      _mesa_update_state(ctx);

   memset(&d, 0, sizeof(d));
   if (imaging && (pix_needs_swrast(ctx, false, false) ||
                   ctx->Pixel.ZoomX != 1.0f || ctx->Pixel.ZoomY != 1.0f ||
                   !impact_imaging_board_possible(imp) ||
                   !conv_unclipped(ctx, dstx, dsty, width, height) ||
                   ((dri_imaging_stages(ctx) & DRI_IMAGING_CONV) &&
                    (srcx < 0 || srcy < 0 || srcx + width > (GLint) ctx->ReadBuffer->Width ||
                     srcy + height > (GLint) ctx->ReadBuffer->Height)))) {
      dri_imaging_copy_pixels(ctx, srcx, srcy, width, height, dstx, dsty);
      return;
   }
   /* depth and stencil together: swrast's copy of both planes */
   if (_mesa_is_winsys_fbo(ctx->DrawBuffer) &&
       (type == GL_DEPTH_STENCIL ||
        pix_needs_swrast(ctx, type == GL_DEPTH, type == GL_STENCIL))) {
      _swrast_CopyPixels(ctx, srcx, srcy, width, height, dstx, dsty, type);
      return;
   }
   switch (type) {
   case GL_COLOR:
      rb = ctx->ReadBuffer->_ColorReadBuffer;
      plane = IMPACT_PLANE_RGBA;
      d.type = IMPACT_PIX_RGBA_UB;
      break;
   case GL_DEPTH:
      rb = ctx->ReadBuffer->Attachment[BUFFER_DEPTH].Renderbuffer;
      plane = IMPACT_PLANE_DEPTH;
      d.type = IMPACT_PIX_DEPTH_UI;
      break;
   default:
      rb = ctx->ReadBuffer->Attachment[BUFFER_STENCIL].Renderbuffer;
      plane = IMPACT_PLANE_STENCIL;
      d.type = IMPACT_PIX_STENCIL_UB;
      break;
   }

   if ((IMPACT_DEBUG & IMPACT_DEBUG_META_PIXELS) || ctx->Fog.Enabled ||
       !impact_renderbuffer(rb) || !_mesa_is_winsys_fbo(ctx->ReadBuffer) ||
       (plane == IMPACT_PLANE_RGBA && !winsys_color_rb(rb)) ||
       !_mesa_is_winsys_fbo(ctx->DrawBuffer) || !pix_transfer(imp, &d) ||
       (d.zx == 1.0f && d.zy == 1.0f &&
        !(imaging && (dri_imaging_stages(ctx) & DRI_IMAGING_CONV)) &&
        !_mesa_clip_copytexsubimage(ctx, &dstx, &dsty, &srcx, &srcy,
                                    &width, &height))) {
      if (imaging)
         dri_imaging_copy_pixels(ctx, srcx, srcy, width, height, dstx, dsty);
      else
         _mesa_meta_CopyPixels(ctx, srcx, srcy, width, height, dstx, dsty, type);
      return;
   }
   if (width <= 0 || height <= 0)
      return;

   d.w = width;
   d.h = height;
   d.pitch = width * pix_types[d.type].cpp;
   d.dma = true;
   bo = impact_staging_get(imp, (uint64_t) d.pitch * height);
   if (!bo)
      return;
   buffer = plane == IMPACT_PLANE_RGBA ? rb_buffer(impact_renderbuffer(rb)) :
                                         read_buffer_of(ctx, rb);
   impact_read_rect(imp, bo, 0, d.pitch, buffer, plane, srcx, srcy, width,
                    height);
   if (imaging) {
      if (!impact_imaging_board(imp, &ig)) {
         impact_staging_put(imp, bo);
         dri_imaging_copy_pixels(ctx, srcx, srcy, width, height, dstx, dsty);
         return;
      }
      d.img = &ig;
   }
   impact_set_raster_window(imp, dstx, dsty, ctx->Current.RasterPos[2]);
   impact_validate_state(imp);
   impact_draw_pixels(imp, &d, bo);
   impact_staging_put(imp, bo);
   if (imaging)
      impact_imaging_board_done(imp);
}

/* swrast's blit over the mapped buffers; core's glBlitFramebuffer leaves
 * the GL state unprocessed, so the board's read select would still be the
 * one before a glReadBuffer (piglit fbo-blit-check-limits read the front)
 */
static void
impactBlitFramebuffer(struct gl_context *ctx, struct gl_framebuffer *readFb,
                      struct gl_framebuffer *drawFb,
                      GLint srcX0, GLint srcY0, GLint srcX1, GLint srcY1,
                      GLint dstX0, GLint dstY0, GLint dstX1, GLint dstY1,
                      GLbitfield mask, GLenum filter)
{
   impact_prepare_render(IMPACT_CONTEXT(ctx));
   if (ctx->NewState)
      _mesa_update_state(ctx);
   _swrast_BlitFramebuffer(ctx, readFb, drawFb, srcX0, srcY0, srcX1, srcY1,
                           dstX0, dstY0, dstX1, dstY1, mask, filter);
}

/* 0x9420 takes up to 512 words of rows [T: 128x128 alignment 1] */
#define BM_MAX_BYTES 2048

/* GE state a bitmap does not use: left dirty for the next primitive */
#define BM_KEEP_DIRTY (IMPACT_ST_VIEWPORT | IMPACT_ST_MATRIX | IMPACT_ST_LIGHT | \
                       IMPACT_ST_MATERIAL | IMPACT_ST_TRANSFORM | IMPACT_ST_TEXGEN)

/* Bitmaps meta draws: user framebuffers; texturing and fog (the anchor has
 * no raster texture coordinates or fog distance); polygon stipple
 * (libGLcore leaves it on [T], whether the RE stipples bitmaps is open
 * [I]); the RE fallbacks of the draw path
 */
static bool
bitmap_meta(struct impact_context *imp, const struct gl_pixelstore_attrib *unpack)
{
   struct gl_context *ctx = &imp->glCtx;

   if (!_mesa_is_winsys_fbo(ctx->DrawBuffer) || ctx->Texture._EnabledCoordUnits ||
       ctx->Fog.Enabled || ctx->Polygon.StippleFlag || unpack->Invert)
      return true;
   impact_check_fallback(imp);
   return imp->fallback & (IMPACT_FALLBACK_BLEND_SQUARE | IMPACT_FALLBACK_STENCIL_WRAP);
}

/* w bits from bit s of src (LSB or MSB first) as ceil(w / 8) MSB-first
 * bytes from byte pos of the words wd; reads only the bytes holding them
 */
static void
bitmap_row(uint32_t *wd, unsigned pos, const GLubyte *src, unsigned s,
           unsigned w, bool lsb)
{
   const unsigned bytes = (w + 7) / 8, last = (s + w - 1) / 8;
   unsigned i;

   for (i = 0; i < bytes; i++, pos++) {
      unsigned a = src[i], b = i < last ? src[i + 1] : 0;

      if (lsb) {
         a = util_bitreverse(a) >> 24;
         b = util_bitreverse(b) >> 24;
      }
      wd[pos >> 2] |= ((a << s | b >> (8 - s)) & 0xff) << (24 - 8 * (pos & 3));
   }
}

/* h rows at window (x, y) as one 0x9420 against the anchor, moves 0 */
static void
emit_bitmap(struct impact_context *imp, int x, int y, unsigned w, unsigned h,
            const GLubyte *row0, int stride, unsigned s, bool lsb)
{
   const unsigned bpr = (w + 7) / 8, n = DIV_ROUND_UP(bpr * h, 4);
   /* bits 16:14 the pad bytes of a row's last doubleword [T] */
   const uint32_t hdr[8] = {
      ((8 - bpr) & 7) << 14 | 0xf, w, h,
      impact_fui((float) (imp->bm.x - x)), impact_fui((float) (imp->bm.y - y)),
      0, 0, n
   };
   uint32_t *wd;
   unsigned r;

   impact_opv(&imp->cmd, IMP_OP_BITMAP, 8, hdr);
   wd = impact_raw(&imp->cmd, n);
   memset(wd, 0, 4 * n);
   for (r = 0; r < h; r++)
      bitmap_row(wd, r * bpr, row0 + r * stride, s, w, lsb);
}

/*
 * glBitmap by libGLcore's packed command (3D command reference §4.10;
 * IMPACT_DEBUG=metabitmap: meta), clipped to the window and scissor box, repacked
 * from any unpack state.  The GE raster position is set once per raster
 * colour and z at window (x + 0.25, y + 0.25); integer origins place each
 * bitmap against it.
 */
static void
impactBitmap(struct gl_context *ctx, GLint px, GLint py, GLsizei width,
             GLsizei height, const struct gl_pixelstore_attrib *unpack,
             const GLubyte *bitmap)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   const GLfloat *c = ctx->Current.RasterColor, z = ctx->Current.RasterPos[2];
   struct gl_framebuffer *fb;
   const GLubyte *bits, *row0;
   int x0, y0, stride;
   unsigned w, h, band, r;

   if (IMPACT_DEBUG & IMPACT_DEBUG_META_BITMAP) {
      _mesa_meta_Bitmap(ctx, px, py, width, height, unpack, bitmap);
      return;
   }
   impact_prepare_render(imp);
   if (ctx->NewState)
      _mesa_update_state(ctx);
   fb = ctx->DrawBuffer;

   if (bitmap_meta(imp, unpack)) {
      _mesa_meta_Bitmap(ctx, px, py, width, height, unpack, bitmap);
      return;
   }
   x0 = MAX2(px, fb->_Xmin);
   y0 = MAX2(py, fb->_Ymin);
   if ((int64_t) px + width <= x0 || (int64_t) py + height <= y0 ||
       x0 >= fb->_Xmax || y0 >= fb->_Ymax)
      return;
   w = MIN2((int64_t) px + width, fb->_Xmax) - x0;
   h = MIN2((int64_t) py + height, fb->_Ymax) - y0;
   if ((w + 7) / 8 > BM_MAX_BYTES) {
      _mesa_meta_Bitmap(ctx, px, py, width, height, unpack, bitmap);
      return;
   }

   bits = _mesa_map_pbo_source(ctx, unpack, bitmap);
   if (!bits)
      return;
   row0 = _mesa_image_address2d(unpack, bits, width, height, GL_COLOR_INDEX,
                                GL_BITMAP, y0 - py, x0 - px);
   stride = _mesa_image_row_stride(unpack, width, GL_COLOR_INDEX, GL_BITMAP);

   impact_prim_close(imp);
   {
      const GLbitfield keep = imp->dirty & BM_KEEP_DIRTY;

      imp->dirty &= ~keep;
      impact_validate_state(imp);
      imp->dirty |= keep;
   }
   if (!imp->bm.valid || imp->bm.z != z ||
       memcmp(imp->bm.color, c, sizeof(imp->bm.color)) || imp->bm.fb != fb ||
       imp->bm.fb_w != fb->Width || imp->bm.fb_h != fb->Height) {
      emit_raster_window(imp, x0 + 0.25f, y0 + 0.25f, z);
      imp->bm.valid = true;
      imp->bm.x = x0;
      imp->bm.y = y0;
      imp->bm.z = z;
      memcpy(imp->bm.color, c, sizeof(imp->bm.color));
      imp->bm.fb = fb;
      imp->bm.fb_w = fb->Width;
      imp->bm.fb_h = fb->Height;
   }
   band = BM_MAX_BYTES / ((w + 7) / 8);
   for (r = 0; r < h; r += band)
      emit_bitmap(imp, x0, y0 + r, w, MIN2(band, h - r), row0 + r * stride,
                  stride, (unpack->SkipPixels + x0 - px) & 7, unpack->LsbFirst);
   _mesa_unmap_pbo_source(ctx, unpack);
   if (imp->cmd.used > IMPACT_FLUSH_WORDS)
      impact_flush_cmds(imp);
}

void
impactInitPixelFuncs(struct dd_function_table *functions)
{
   functions->BlitFramebuffer = impactBlitFramebuffer;
   functions->MapRenderbuffer = impactMapRenderbuffer;
   functions->UnmapRenderbuffer = impactUnmapRenderbuffer;
   functions->ReadPixels = impactReadPixels;
   functions->DrawPixels = impactDrawPixels;
   functions->CopyPixels = impactCopyPixels;
   functions->Bitmap = impactBitmap;
}
