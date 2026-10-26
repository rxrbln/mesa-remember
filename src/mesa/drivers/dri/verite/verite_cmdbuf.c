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
 * \file verite_cmdbuf.c
 * Packet stream accumulation and submission.
 */

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "util/macros.h"
#include "verite_cmdbuf.h"

void
verite_cmdbuf_init(struct verite_cmdbuf *cb)
{
   memset(cb, 0, sizeof(*cb));
}

static void
verite_cmdbuf_reset(struct verite_cmdbuf *cb)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++)
      verite_bo_unref(cb->bos[i]);

   cb->used = 0;
   cb->nr_bos = 0;
   cb->vram_size = 0;
}

void
verite_cmdbuf_fini(struct verite_cmdbuf *cb)
{
   verite_cmdbuf_reset(cb);
   free(cb->buf);
   free(cb->bo_list);
   free(cb->bos);
   memset(cb, 0, sizeof(*cb));
}

static bool
verite_cmdbuf_grow(struct verite_cmdbuf *cb, unsigned ndw)
{
   if (cb->used + ndw > cb->size) {
      unsigned size = MAX2(cb->size * 2, cb->used + ndw);
      uint32_t *buf = realloc(cb->buf, size * sizeof(uint32_t));

      if (!buf)
         return false;
      cb->buf = buf;
      cb->size = size;
   }
   return true;
}

/* Returns the payload of a new packet with ndw dwords. */
uint32_t *
verite_cmdbuf_packet(struct verite_cmdbuf *cb, unsigned type, unsigned ndw)
{
   uint32_t *pkt;

   if (!verite_cmdbuf_grow(cb, 1 + ndw))
      return NULL;

   pkt = cb->buf + cb->used;
   pkt[0] = VERITE_PKT(type, ndw);
   cb->used += 1 + ndw;
   return pkt + 1;
}

/* Appends ndw dwords to the last packet, whose header is at dword hdr. */
uint32_t *
verite_cmdbuf_extend(struct verite_cmdbuf *cb, unsigned hdr, unsigned ndw)
{
   uint32_t *p;

   assert(hdr + 1 + VERITE_PKT_NDW(cb->buf[hdr]) == cb->used);
   if (!verite_cmdbuf_grow(cb, ndw))
      return NULL;

   cb->buf[hdr] += ndw << 16;
   p = cb->buf + cb->used;
   cb->used += ndw;
   return p;
}

/* Returns the bo list index of bo, adding it if necessary. */
int
verite_cmdbuf_add_bo(struct verite_cmdbuf *cb, struct verite_bo *bo,
                     uint32_t flags)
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
      struct drm_verite_submit_bo *list;
      struct verite_bo **bos;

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

   verite_bo_ref(bo);
   cb->bos[i] = bo;
   cb->bo_list[i].handle = bo->handle;
   cb->bo_list[i].flags = flags;
   cb->nr_bos++;
   if (!bo->pinned)
      cb->vram_size += bo->size;
   return i;
}

bool
verite_cmdbuf_references(const struct verite_cmdbuf *cb,
                         const struct verite_bo *bo)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++)
      if (cb->bos[i] == bo)
         return true;
   return false;
}

/* Video memory the given buffers would add to the batch. */
uint64_t
verite_cmdbuf_extra_size(const struct verite_cmdbuf *cb,
                         struct verite_bo *const *bos, unsigned n)
{
   uint64_t size = 0;
   unsigned i, j;

   for (i = 0; i < n; i++) {
      if (!bos[i] || bos[i]->pinned || verite_cmdbuf_references(cb, bos[i]))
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
verite_cmdbuf_submit(struct verite_cmdbuf *cb, int fd)
{
   struct drm_verite_submit req;
   int ret = 0;

   if (cb->used) {
      memset(&req, 0, sizeof(req));
      req.bos = (uintptr_t) cb->bo_list;
      req.cmds = (uintptr_t) cb->buf;
      req.nr_bos = cb->nr_bos;
      req.cmds_size = cb->used * sizeof(uint32_t);

      if (drmIoctl(fd, DRM_IOCTL_VERITE_SUBMIT, &req)) {
         ret = -errno;
         fprintf(stderr, "verite: command submission failed: %s\n",
                 strerror(errno));
      }
   }

   verite_cmdbuf_reset(cb);
   return ret;
}
