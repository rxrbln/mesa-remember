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
 * \file impact_cmd.c
 * Submission buffer: FIFO words, object list with DMA selectors, SUBMIT,
 * WAIT; generic packet builders of the GE grammar.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <xf86drm.h>

#include "impact_cmd.h"

#define IMPACT_CMD_INITIAL_WORDS 16384

static unsigned impact_sel_first(const struct impact_cmdbuf *cb);

bool
impact_cmd_init(struct impact_cmdbuf *cb, int fd, unsigned max_sel,
                unsigned num_ge)
{
   memset(cb, 0, sizeof(*cb));
   cb->fd = fd;
   cb->num_ge = num_ge;
   cb->max_sel = max_sel;
   cb->next_sel = impact_sel_first(cb);
   cb->size = IMPACT_CMD_INITIAL_WORDS;
   cb->words = malloc(cb->size * sizeof(uint32_t));
   return cb->words != NULL;
}

void
impact_cmd_fini(struct impact_cmdbuf *cb)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++)
      impact_bo_unref(cb->bo_refs[i]);
   for (i = 0; i < IMPACT_PP_NUM; i++)
      free(cb->pp[i].words);
   free(cb->words);
   free(cb->bos);
   free(cb->bo_refs);
   memset(cb, 0, sizeof(*cb));
}

uint32_t *
impact_cmd_grow(struct impact_cmdbuf *cb, unsigned n)
{
   unsigned size = cb->size;
   uint32_t *words, *p;

   while (cb->used + n > size)
      size *= 2;
   words = realloc(cb->words, size * sizeof(uint32_t));
   if (!words) {
      fprintf(stderr, "impact: out of memory for %u FIFO words\n", size);
      abort();
   }
   cb->words = words;
   cb->size = size;
   p = cb->words + cb->used;
   cb->used += n;
   return p;
}

/* Data selectors 1 and 3: IRIX keeps selector 2 for the kernel's texture
 * backing and its user DMA wrappers refuse it (mgras_dma.o [S])
 */
/* libGLcore loads every texture through selector 3 (0xa7) and the IRIX X
 * server's copies use 3 for both directions (irixemu reload, texstrip,
 * decal, lightmap, xcopy [T]): one host object per submission, a second
 * one flushes first (impact_dma_bo); the board hung and 100% of decal /
 * lightmap pixels differed where a second load took selector 1.
 * max_sel + 1: none left.
 */
static unsigned
impact_sel_first(const struct impact_cmdbuf *cb)
{
   return cb->max_sel >= 3 ? 3 : 1;
}

static unsigned
impact_sel_next(const struct impact_cmdbuf *cb, unsigned sel)
{
   (void) sel;
   return cb->max_sel + 1;
}

bool
impact_cmd_selectors_left(const struct impact_cmdbuf *cb, unsigned n)
{
   unsigned sel = cb->next_sel;

   while (n--) {
      if (sel > cb->max_sel)
         return false;
      sel = impact_sel_next(cb, sel);
   }
   return true;
}

/* Lists an object; host objects get the next free data selector, board
 * objects selector 0.  Returns the selector or -1 when none is left.
 */
int
impact_cmd_add_bo(struct impact_cmdbuf *cb, struct impact_bo *bo,
                  uint32_t flags)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++) {
      if (cb->bo_refs[i] == bo) {
         cb->bos[i].flags |= flags;
         return cb->bos[i].selector;
      }
   }

   if (bo->flags == IMPACT_BO_HOST && cb->next_sel > cb->max_sel)
      return -1;

   if (cb->nr_bos == cb->max_bos) {
      unsigned max = cb->max_bos ? cb->max_bos * 2 : 8;
      struct drm_impact_submit_bo *bos =
         realloc(cb->bos, max * sizeof(*bos));
      struct impact_bo **refs;

      if (!bos)
         return -1;
      cb->bos = bos;
      refs = realloc(cb->bo_refs, max * sizeof(*refs));
      if (!refs)
         return -1;
      cb->bo_refs = refs;
      cb->max_bos = max;
   }

   memset(&cb->bos[cb->nr_bos], 0, sizeof(cb->bos[0]));
   cb->bos[cb->nr_bos].handle = bo->handle;
   cb->bos[cb->nr_bos].flags = flags;
   cb->bos[cb->nr_bos].selector = bo->flags == IMPACT_BO_HOST ? cb->next_sel : 0;
   if (bo->flags == IMPACT_BO_HOST)
      cb->next_sel = impact_sel_next(cb, cb->next_sel);
   impact_bo_ref(bo);
   cb->bo_refs[cb->nr_bos] = bo;
   return cb->bos[cb->nr_bos++].selector;
}

int
impact_cmd_submit(struct impact_cmdbuf *cb)
{
   struct drm_impact_submit req;
   unsigned i;
   int ret = 0;

   cb->nanswers = 0;
   if (cb->used && !cb->no_submit) {
      memset(&req, 0, sizeof(req));
      req.cmds = (uintptr_t) cb->words;
      req.ndw = cb->used;
      req.bos = (uintptr_t) cb->bos;
      req.nr_bos = cb->nr_bos;
      req.ctx = cb->hw_ctx;
      req.flags = cb->flags;
      req.answers = (uintptr_t) cb->answers;
      req.nr_answers = cb->answers ? cb->nr_answers : 0;
      if (cb->used > IMPACT_SUBMIT_MAX_DW)
         fprintf(stderr, "impact: submission of %u words above the limit\n",
                 cb->used);
      if (drmIoctl(cb->fd, DRM_IOCTL_IMPACT_SUBMIT, &req)) {
         ret = -errno;
         fprintf(stderr, "impact: SUBMIT of %u words failed: %s\n",
                 cb->used, strerror(errno));
      } else {
         cb->last_seq = req.seq;
      }
      cb->nanswers = req.nanswers;
   }
   cb->answers = NULL;
   cb->nr_answers = 0;

   for (i = 0; i < cb->nr_bos; i++) {
      cb->bo_refs[i]->last_seq = cb->last_seq;
      impact_bo_unref(cb->bo_refs[i]);
   }
   cb->nr_bos = 0;
   cb->flags = 0;
   cb->next_sel = impact_sel_first(cb);
   cb->used = 0;
   cb->cur_color_ok = cb->cur_normal_ok = false;
   return ret;
}

int
impact_cmd_wait_seq(struct impact_cmdbuf *cb, uint64_t seq, bool nowait)
{
   struct drm_impact_wait req;

   if (!seq)
      return 0;
   memset(&req, 0, sizeof(req));
   req.seq = seq;
   req.flags = nowait ? IMPACT_WAIT_NOWAIT : 0;
   if (drmIoctl(cb->fd, DRM_IOCTL_IMPACT_WAIT, &req))
      return -errno;
   return 0;
}

/* 0x7c08 {n, words} + raw block of n (index, value, tag) triples */
void
impact_reglist(struct impact_cmdbuf *cb, const uint32_t (*trip)[3],
               unsigned n)
{
   uint32_t *p = impact_cmd_space(cb, 3);
   unsigned i;

   /* 3n words padded to even, count field included [T: n = 1, 2, 3, 5,
    * 33]; the pad word holds stale vendor data, 0 here
    */
   p[0] = IMP_HDR(IMP_OP_REGLIST, 8);
   p[1] = n;
   p[2] = (3 * n + 1) & ~1u;
   p = impact_raw(cb, (3 * n + 1) & ~1u);
   for (i = 0; i < n; i++) {
      p[3 * i + 0] = trip[i][0];
      p[3 * i + 1] = trip[i][1];
      p[3 * i + 2] = trip[i][2];
   }
   if (n & 1)
      p[3 * n] = 0;
}

/* 0x7f08 {n, 2n} + raw block of n (index, value) pairs [T] */
void
impact_reglist_b(struct impact_cmdbuf *cb, const uint32_t (*pair)[2],
                 unsigned n)
{
   uint32_t *p = impact_cmd_space(cb, 3);
   unsigned i;

   p[0] = IMP_HDR(IMP_OP_REGLIST_B, 8);
   p[1] = n;
   p[2] = 2 * n;
   p = impact_raw(cb, 2 * n);
   for (i = 0; i < n; i++) {
      p[2 * i + 0] = pair[i][0];
      p[2 * i + 1] = pair[i][1];
   }
}

/* GE memory write: ERAM 0xcd / CRAM 0x80 packet, layout of
 * __glMgrInitPixelStateERAM/CRAM [S layout, T values] (3D §6c); list B is
 * the second GE's, a copy of list A unless given [T: 2 GE]
 */
uint32_t *
impact_gemem(struct impact_cmdbuf *cb, bool cram, uint32_t addr,
             const uint32_t *a, unsigned na, const uint32_t *b, unsigned nb)
{
   const unsigned op = cram ? IMP_OP_CRAM : IMP_OP_ERAM;
   const unsigned div = cram ? 5 : 4;
   unsigned bytes;
   uint32_t *p;

   if (cb->num_ge > 1 && !b) {
      b = a;
      nb = na;
   }
   bytes = 4 * (na + nb) + 0x20;

   if (bytes >= 0x100) {
      impact_op0(cb, op);
      p = impact_raw(cb, bytes / 4);
   } else {
      p = impact_cmd_space(cb, 1 + bytes / 4);
      *p++ = IMP_HDR(op, bytes);
   }
   p[0] = na / div;
   p[1] = na % div;
   p[2] = 4 * na;
   p[3] = addr;
   p[4] = 0;
   p[5] = (na == 0) | ((nb == 0) << 1);
   p[6] = na;
   memcpy(p + 7, a, 4 * na);
   p[7 + na] = nb;
   if (nb)
      memcpy(p + 8 + na, b, 4 * nb);
   return p + 8 + na;
}

/* Stage block of a GE line; a second GE without data gets the block with
 * the line words of zmask cleared [T: 2-GE captures]
 */
void
impact_gemem_pp(struct impact_cmdbuf *cb, bool cram, uint32_t addr,
                const uint32_t *a, unsigned n, uint32_t zmask, bool idle)
{
   uint32_t *b = impact_gemem(cb, cram, addr, a, n, NULL, 0);
   unsigned i;

   if (cb->num_ge < 2 || !idle)
      return;
   for (i = 0; i < n && i < 32; i++)
      if ((zmask >> i) & 1)
         b[i] = 0;
}

/* A pixel-path block emitted from start on; equal to the last block of its
 * slot it is taken out of the stream again
 */
void
impact_pp_end(struct impact_cmdbuf *cb, unsigned slot, unsigned start)
{
   struct impact_pp_cache *c = &cb->pp[slot];
   const unsigned n = cb->used - start;
   const uint32_t *w = cb->words + start;

   if (!cb->pp_off && c->len == n && !memcmp(c->words, w, 4 * n)) {
      cb->used = start;
      return;
   }
   if (n > c->max) {
      uint32_t *nw = realloc(c->words, 4 * n);

      if (!nw) {
         c->len = 0;
         return;
      }
      c->words = nw;
      c->max = n;
   }
   memcpy(c->words, w, 4 * n);
   c->len = n;
}

void
impact_pp_invalidate(struct impact_cmdbuf *cb)
{
   unsigned i;

   for (i = 0; i < IMPACT_PP_NUM; i++)
      cb->pp[i].len = 0;
}
