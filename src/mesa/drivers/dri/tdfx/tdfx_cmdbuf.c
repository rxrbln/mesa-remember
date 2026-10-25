/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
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
 * \file tdfx_cmdbuf.c
 * Command stream accumulation and submission.
 *
 * Command FIFO packets are collected in TDFX_PKT_HW packets of the kernel
 * stream.  Dwords holding buffer offsets carry a relocation, which the
 * kernel requires in stream order.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "util/macros.h"
#include "tdfx_cmdbuf.h"

void
tdfx_cmdbuf_init(struct tdfx_cmdbuf *cb, unsigned max_bytes)
{
   memset(cb, 0, sizeof(*cb));
   cb->limit = max_bytes / 4;
   cb->hw_pkt = -1;
}

static void
tdfx_cmdbuf_reset(struct tdfx_cmdbuf *cb)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++)
      tdfx_bo_unref(cb->bos[i]);

   cb->used = 0;
   cb->hw_pkt = -1;
   cb->nr_relocs = 0;
   cb->nr_bos = 0;
   cb->bo_size = 0;
}

void
tdfx_cmdbuf_fini(struct tdfx_cmdbuf *cb)
{
   tdfx_cmdbuf_reset(cb);
   free(cb->buf);
   free(cb->relocs);
   free(cb->bo_list);
   free(cb->bos);
   memset(cb, 0, sizeof(*cb));
   cb->hw_pkt = -1;
}

static bool
tdfx_cmdbuf_grow(struct tdfx_cmdbuf *cb, unsigned ndw)
{
   unsigned size;
   uint32_t *buf;

   if (cb->used + ndw <= cb->size)
      return true;

   size = MAX2(cb->size * 2, cb->used + ndw);
   buf = realloc(cb->buf, size * sizeof(uint32_t));
   if (!buf)
      return false;
   cb->buf = buf;
   cb->size = size;
   return true;
}

/* Whether ndw more dwords fit into the current submission. */
bool
tdfx_cmdbuf_reserve(struct tdfx_cmdbuf *cb, unsigned ndw)
{
   /* one more header may be needed for a new hardware packet */
   return cb->used + ndw + 1 <= cb->limit;
}

/* Returns the payload of a new kernel packet with ndw dwords. */
uint32_t *
tdfx_cmdbuf_packet(struct tdfx_cmdbuf *cb, unsigned type, unsigned ndw)
{
   uint32_t *pkt;

   if (!tdfx_cmdbuf_grow(cb, 1 + ndw))
      return NULL;

   cb->hw_pkt = -1;
   pkt = cb->buf + cb->used;
   pkt[0] = TDFX_PKT(type, ndw);
   cb->used += 1 + ndw;
   return pkt + 1;
}

/* Returns room for ndw command FIFO dwords appended to the open packet. */
uint32_t *
tdfx_cmdbuf_hw(struct tdfx_cmdbuf *cb, unsigned ndw)
{
   uint32_t *dw;

   if (!tdfx_cmdbuf_grow(cb, 1 + ndw))
      return NULL;

   if (cb->hw_pkt < 0) {
      cb->hw_pkt = cb->used;
      cb->buf[cb->used++] = TDFX_PKT(TDFX_PKT_HW, 0);
   }

   dw = cb->buf + cb->used;
   cb->used += ndw;
   cb->buf[cb->hw_pkt] += ndw << 8;
   return dw;
}

/* Returns the bo list index of bo, adding it if necessary. */
int
tdfx_cmdbuf_add_bo(struct tdfx_cmdbuf *cb, struct tdfx_bo *bo, uint32_t flags)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++) {
      if (cb->bos[i] == bo) {
         cb->bo_list[i].flags |= flags;
         return i;
      }
   }

   if (cb->nr_bos == cb->max_bos) {
      unsigned max = MAX2(cb->max_bos * 2, 16);
      struct drm_tdfx_submit_bo *list;
      struct tdfx_bo **bos;

      list = realloc(cb->bo_list, max * sizeof(*list));
      if (!list)
         return -ENOMEM;
      cb->bo_list = list;

      bos = realloc(cb->bos, max * sizeof(*bos));
      if (!bos)
         return -ENOMEM;
      cb->bos = bos;
      cb->max_bos = max;
   }

   tdfx_bo_ref(bo);
   cb->bos[i] = bo;
   cb->bo_list[i].handle = bo->handle;
   cb->bo_list[i].flags = flags;
   cb->nr_bos++;
   cb->bo_size += bo->size;
   return i;
}

/* Marks the dword dw of the stream as an offset into bo. */
bool
tdfx_cmdbuf_reloc(struct tdfx_cmdbuf *cb, const uint32_t *dw,
                  struct tdfx_bo *bo, uint32_t flags)
{
   int idx = tdfx_cmdbuf_add_bo(cb, bo, flags);

   if (idx < 0)
      return false;

   if (cb->nr_relocs == cb->max_relocs) {
      unsigned max = MAX2(cb->max_relocs * 2, 64);
      struct drm_tdfx_reloc *r = realloc(cb->relocs, max * sizeof(*r));

      if (!r)
         return false;
      cb->relocs = r;
      cb->max_relocs = max;
   }

   cb->relocs[cb->nr_relocs].offset = dw - cb->buf;
   cb->relocs[cb->nr_relocs].bo = idx;
   cb->nr_relocs++;
   return true;
}

bool
tdfx_cmdbuf_references(const struct tdfx_cmdbuf *cb, const struct tdfx_bo *bo)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++)
      if (cb->bos[i] == bo)
         return true;
   return false;
}

/* Size the given buffers would add to the batch. */
uint64_t
tdfx_cmdbuf_extra_size(const struct tdfx_cmdbuf *cb,
                       struct tdfx_bo *const *bos, unsigned n)
{
   uint64_t size = 0;
   unsigned i, j;

   for (i = 0; i < n; i++) {
      if (!bos[i] || tdfx_cmdbuf_references(cb, bos[i]))
         continue;
      for (j = 0; j < i; j++)
         if (bos[j] == bos[i])
            break;
      if (j == i)
         size += bos[i]->size;
   }
   return size;
}

int
tdfx_cmdbuf_submit(struct tdfx_cmdbuf *cb, int fd)
{
   struct drm_tdfx_submit req;
   int ret = 0;

   if (cb->used) {
      memset(&req, 0, sizeof(req));
      req.bos = (uintptr_t) cb->bo_list;
      req.cmds = (uintptr_t) cb->buf;
      req.relocs = (uintptr_t) cb->relocs;
      req.nr_bos = cb->nr_bos;
      req.cmds_size = cb->used * sizeof(uint32_t);
      req.nr_relocs = cb->nr_relocs;

      if (drmIoctl(fd, DRM_IOCTL_TDFX_SUBMIT, &req)) {
         ret = -errno;
         fprintf(stderr, "tdfx: command submission failed: %s\n",
                 strerror(errno));
      }
   }

   tdfx_cmdbuf_reset(cb);
   return ret;
}
