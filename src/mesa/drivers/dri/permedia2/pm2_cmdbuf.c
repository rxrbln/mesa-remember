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
 * \file pm2_cmdbuf.c
 * Packet stream accumulation and submission.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "util/macros.h"
#include "pm2_cmdbuf.h"

#define PM2_PKT_MAX_NDW	0xffff

void
pm2_cmdbuf_init(struct pm2_cmdbuf *cb)
{
   memset(cb, 0, sizeof(*cb));
   cb->regs_hdr = ~0u;
}

static void
pm2_cmdbuf_reset(struct pm2_cmdbuf *cb)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++)
      pm2_bo_unref(cb->bos[i]);

   cb->used = 0;
   cb->regs_hdr = ~0u;
   cb->nr_bos = 0;
   cb->fb_size = 0;
}

void
pm2_cmdbuf_fini(struct pm2_cmdbuf *cb)
{
   pm2_cmdbuf_reset(cb);
   free(cb->buf);
   free(cb->bo_list);
   free(cb->bos);
   memset(cb, 0, sizeof(*cb));
   cb->regs_hdr = ~0u;
}

static bool
pm2_cmdbuf_space(struct pm2_cmdbuf *cb, unsigned ndw)
{
   unsigned size;
   uint32_t *buf;

   if (cb->used + ndw <= cb->size)
      return true;

   size = MAX2(cb->size * 2, cb->used + ndw);
   buf = realloc(cb->buf, size * sizeof(uint32_t));
   if (!buf) {
      fprintf(stderr, "permedia2: out of memory for the command stream\n");
      return false;
   }
   cb->buf = buf;
   cb->size = size;
   return true;
}

/* Returns the payload of a new packet with ndw dwords. */
uint32_t *
pm2_cmdbuf_packet(struct pm2_cmdbuf *cb, unsigned type, unsigned ndw)
{
   uint32_t *pkt;

   cb->regs_hdr = ~0u;
   if (ndw > PM2_PKT_MAX_NDW || !pm2_cmdbuf_space(cb, 1 + ndw))
      return NULL;

   pkt = cb->buf + cb->used;
   pkt[0] = GLINT_PKT(type, ndw);
   cb->used += 1 + ndw;
   return pkt + 1;
}

/* Returns room for up to max_ndw dwords of GLINT commands, appended to the
 * open REGS packet if possible.  pm2_cmdbuf_regs_end() commits them.
 */
uint32_t *
pm2_cmdbuf_regs_begin(struct pm2_cmdbuf *cb, unsigned max_ndw)
{
   if (max_ndw > PM2_PKT_MAX_NDW)
      return NULL;

   if (cb->regs_hdr == ~0u ||
       GLINT_PKT_NDW(cb->buf[cb->regs_hdr]) + max_ndw > PM2_PKT_MAX_NDW) {
      if (!pm2_cmdbuf_space(cb, 1 + max_ndw))
         return NULL;
      cb->regs_hdr = cb->used;
      cb->buf[cb->used++] = GLINT_PKT(GLINT_PKT_REGS, 0);
   } else if (!pm2_cmdbuf_space(cb, max_ndw)) {
      return NULL;
   }

   return cb->buf + cb->used;
}

void
pm2_cmdbuf_regs_end(struct pm2_cmdbuf *cb, const uint32_t *end)
{
   unsigned n = end - (cb->buf + cb->used);
   unsigned ndw = GLINT_PKT_NDW(cb->buf[cb->regs_hdr]) + n;

   /* Drop a packet opened without commands */
   if (!ndw) {
      cb->used = cb->regs_hdr;
      cb->regs_hdr = ~0u;
      return;
   }

   cb->buf[cb->regs_hdr] = GLINT_PKT(GLINT_PKT_REGS, ndw);
   cb->used += n;
}

/* Returns the bo list index of bo, adding it if necessary. */
int
pm2_cmdbuf_add_bo(struct pm2_cmdbuf *cb, struct pm2_bo *bo,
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
      struct drm_glint_submit_bo *list;
      struct pm2_bo **bos;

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

   pm2_bo_ref(bo);
   cb->bos[i] = bo;
   cb->bo_list[i].handle = bo->handle;
   cb->bo_list[i].flags = flags;
   cb->nr_bos++;
   if (bo->domain == GLINT_GEM_DOMAIN_FB)
      cb->fb_size += bo->size;
   return i;
}

bool
pm2_cmdbuf_references(const struct pm2_cmdbuf *cb,
                        const struct pm2_bo *bo)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++)
      if (cb->bos[i] == bo)
         return true;
   return false;
}

int
pm2_cmdbuf_submit(struct pm2_cmdbuf *cb, int fd)
{
   struct drm_glint_submit req;
   int ret = 0;

   if (cb->used) {
      memset(&req, 0, sizeof(req));
      req.bos = (uintptr_t) cb->bo_list;
      req.cmds = (uintptr_t) cb->buf;
      req.nr_bos = cb->nr_bos;
      req.cmds_size = cb->used * sizeof(uint32_t);

      if (drmIoctl(fd, DRM_IOCTL_GLINT_SUBMIT, &req)) {
         ret = -errno;
         fprintf(stderr, "permedia2: command submission failed: %s\n",
                 strerror(errno));
      }
   }

   pm2_cmdbuf_reset(cb);
   return ret;
}
