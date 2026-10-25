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
 * \file i128_cmdbuf.c
 * Packet stream accumulation and submission.
 */

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "util/macros.h"
#include "i128_cmdbuf.h"

void
i128_cmdbuf_init(struct i128_cmdbuf *cb)
{
   memset(cb, 0, sizeof(*cb));
}

static void
i128_cmdbuf_reset(struct i128_cmdbuf *cb)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++)
      i128_bo_unref(cb->bos[i]);

   cb->used = 0;
   cb->nr_bos = 0;
   cb->rt_size = 0;
   cb->tex_size = 0;
}

void
i128_cmdbuf_fini(struct i128_cmdbuf *cb)
{
   i128_cmdbuf_reset(cb);
   free(cb->buf);
   free(cb->bo_list);
   free(cb->bos);
   free(cb->bo_tex);
   memset(cb, 0, sizeof(*cb));
}

static bool
i128_cmdbuf_grow(struct i128_cmdbuf *cb, unsigned ndw)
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
i128_cmdbuf_packet(struct i128_cmdbuf *cb, unsigned type, unsigned ndw)
{
   uint32_t *pkt;

   if (!i128_cmdbuf_grow(cb, 1 + ndw))
      return NULL;

   pkt = cb->buf + cb->used;
   pkt[0] = I128_PKT(type, ndw);
   cb->used += 1 + ndw;
   return pkt + 1;
}

/* Appends ndw dwords to the last packet, whose header is at dword hdr. */
uint32_t *
i128_cmdbuf_extend(struct i128_cmdbuf *cb, unsigned hdr, unsigned ndw)
{
   uint32_t *p;

   assert(hdr + 1 + I128_PKT_NDW(cb->buf[hdr]) == cb->used);
   if (!i128_cmdbuf_grow(cb, ndw))
      return NULL;

   cb->buf[hdr] += ndw << 16;
   p = cb->buf + cb->used;
   cb->used += ndw;
   return p;
}

/* Returns the bo list index of bo, adding it if necessary. */
int
i128_cmdbuf_add_bo(struct i128_cmdbuf *cb, struct i128_bo *bo, uint32_t flags,
                  bool texture)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++) {
      if (cb->bos[i] == bo) {
         cb->bo_list[i].flags |= flags;
         if (cb->bo_tex[i] && !texture) {
            cb->bo_tex[i] = false;
            if (!bo->pinned) {
               cb->tex_size -= bo->size;
               cb->rt_size += bo->size;
            }
         }
         return i;
      }
   }

   if (cb->nr_bos == cb->max_bos) {
      unsigned max = MAX2(cb->max_bos * 2, 16);
      struct drm_i128_submit_bo *list;
      struct i128_bo **bos;
      bool *tex;

      list = realloc(cb->bo_list, max * sizeof(*list));
      if (!list)
         return -ENOMEM;
      cb->bo_list = list;

      bos = realloc(cb->bos, max * sizeof(*bos));
      if (!bos)
         return -ENOMEM;
      cb->bos = bos;

      tex = realloc(cb->bo_tex, max * sizeof(*tex));
      if (!tex)
         return -ENOMEM;
      cb->bo_tex = tex;
      cb->max_bos = max;
   }

   i128_bo_ref(bo);
   cb->bos[i] = bo;
   cb->bo_tex[i] = texture;
   cb->bo_list[i].handle = bo->handle;
   cb->bo_list[i].flags = flags;
   cb->nr_bos++;
   if (bo->pinned)
      ;
   else if (texture)
      cb->tex_size += bo->size;
   else
      cb->rt_size += bo->size;
   return i;
}

bool
i128_cmdbuf_references(const struct i128_cmdbuf *cb, const struct i128_bo *bo)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++)
      if (cb->bos[i] == bo)
         return true;
   return false;
}

/* Sizes the given buffers would add to the batch. */
void
i128_cmdbuf_extra_size(const struct i128_cmdbuf *cb,
                      struct i128_bo *const *bos, const bool *texture,
                      unsigned n, uint64_t *rt, uint64_t *tex)
{
   unsigned i, j;

   *rt = 0;
   *tex = 0;
   for (i = 0; i < n; i++) {
      if (!bos[i] || bos[i]->pinned || i128_cmdbuf_references(cb, bos[i]))
         continue;
      for (j = 0; j < i; j++)
         if (bos[j] == bos[i])
            break;
      if (j < i)
         continue;
      if (texture[i])
         *tex += bos[i]->size;
      else
         *rt += bos[i]->size;
   }
}

int
i128_cmdbuf_submit(struct i128_cmdbuf *cb, int fd)
{
   struct drm_i128_submit req;
   int ret = 0;

   if (cb->used) {
      memset(&req, 0, sizeof(req));
      req.bos = (uintptr_t) cb->bo_list;
      req.cmds = (uintptr_t) cb->buf;
      req.nr_bos = cb->nr_bos;
      req.cmds_size = cb->used * sizeof(uint32_t);

      if (drmIoctl(fd, DRM_IOCTL_I128_SUBMIT, &req)) {
         ret = -errno;
         fprintf(stderr, "i128: command submission failed: %s\n",
                 strerror(errno));
      }
   }

   i128_cmdbuf_reset(cb);
   return ret;
}
