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
 * \file r128_cmdbuf.c
 * Packet stream accumulation and submission.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "util/macros.h"
#include "r128_cmdbuf.h"

void
r128_cmdbuf_init(struct r128_cmdbuf *cb)
{
   memset(cb, 0, sizeof(*cb));
}

static void
r128_cmdbuf_reset(struct r128_cmdbuf *cb)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++)
      r128_bo_unref(cb->bos[i]);

   cb->used = 0;
   cb->nr_bos = 0;
   cb->rt_size = 0;
   cb->tex_size = 0;
}

void
r128_cmdbuf_fini(struct r128_cmdbuf *cb)
{
   r128_cmdbuf_reset(cb);
   free(cb->buf);
   free(cb->bo_list);
   free(cb->bos);
   free(cb->bo_tex);
   memset(cb, 0, sizeof(*cb));
}

/* Returns the payload of a new packet with ndw dwords. */
uint32_t *
r128_cmdbuf_packet(struct r128_cmdbuf *cb, unsigned type, unsigned ndw)
{
   uint32_t *pkt;

   if (cb->used + 1 + ndw > cb->size) {
      unsigned size = MAX2(cb->size * 2, cb->used + 1 + ndw);
      uint32_t *buf = realloc(cb->buf, size * sizeof(uint32_t));

      if (!buf)
         return NULL;
      cb->buf = buf;
      cb->size = size;
   }

   pkt = cb->buf + cb->used;
   pkt[0] = R128_PKT(type, ndw);
   cb->used += 1 + ndw;
   return pkt + 1;
}

/* Returns the bo list index of bo, adding it if necessary. */
int
r128_cmdbuf_add_bo(struct r128_cmdbuf *cb, struct r128_bo *bo, uint32_t flags,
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
      struct drm_r128_submit_bo *list;
      struct r128_bo **bos;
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

   r128_bo_ref(bo);
   cb->bos[i] = bo;
   cb->bo_tex[i] = texture;
   cb->bo_list[i].handle = bo->handle;
   cb->bo_list[i].flags = flags;
   cb->nr_bos++;
   /* Pinned scanout buffers need no room in the batch */
   if (bo->pinned)
      ;
   else if (texture)
      cb->tex_size += bo->size;
   else
      cb->rt_size += bo->size;
   return i;
}

bool
r128_cmdbuf_references(const struct r128_cmdbuf *cb, const struct r128_bo *bo)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++)
      if (cb->bos[i] == bo)
         return true;
   return false;
}

/* Submission flags of bo in the batch, 0 if it is not referenced. */
uint32_t
r128_cmdbuf_bo_flags(const struct r128_cmdbuf *cb, const struct r128_bo *bo)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++)
      if (cb->bos[i] == bo)
         return cb->bo_list[i].flags;
   return 0;
}

/* Sizes the given buffers would add to the batch. */
void
r128_cmdbuf_extra_size(const struct r128_cmdbuf *cb,
                      struct r128_bo *const *bos, const bool *texture,
                      unsigned n, uint64_t *rt, uint64_t *tex)
{
   unsigned i, j;

   *rt = 0;
   *tex = 0;
   for (i = 0; i < n; i++) {
      if (!bos[i] || bos[i]->pinned || r128_cmdbuf_references(cb, bos[i]))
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
r128_cmdbuf_submit(struct r128_cmdbuf *cb, int fd)
{
   struct drm_r128_submit req;
   int ret = 0;

   if (cb->used) {
      memset(&req, 0, sizeof(req));
      req.bos = (uintptr_t) cb->bo_list;
      req.cmds = (uintptr_t) cb->buf;
      req.nr_bos = cb->nr_bos;
      req.cmds_size = cb->used * sizeof(uint32_t);

      if (drmIoctl(fd, DRM_IOCTL_R128_SUBMIT, &req)) {
         ret = -errno;
         fprintf(stderr, "r128: command submission failed: %s\n",
                 strerror(errno));
      }
   }

   r128_cmdbuf_reset(cb);
   return ret;
}
