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
 * \file lg_cmdbuf.c
 * Packet stream accumulation and submission.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xf86drm.h>

#include "util/macros.h"
#include "lg_cmdbuf.h"

void
lg_cmdbuf_init(struct lg_cmdbuf *cb)
{
   memset(cb, 0, sizeof(*cb));
}

static void
lg_cmdbuf_reset(struct lg_cmdbuf *cb)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++)
      lg_bo_unref(cb->bos[i]);

   cb->used = 0;
   cb->nr_bos = 0;
   cb->bo_size = 0;
   cb->gtt_size = 0;
}

void
lg_cmdbuf_fini(struct lg_cmdbuf *cb)
{
   lg_cmdbuf_reset(cb);
   free(cb->buf);
   free(cb->bo_list);
   free(cb->bos);
   memset(cb, 0, sizeof(*cb));
}

/* Returns the payload of a new packet with ndw dwords. */
uint32_t *
lg_cmdbuf_packet(struct lg_cmdbuf *cb, unsigned type, unsigned ndw)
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
   pkt[0] = LAGUNA_PKT(type, ndw);
   cb->used += 1 + ndw;
   return pkt + 1;
}

/* Returns the bo list index of bo, adding it if necessary. */
int
lg_cmdbuf_add_bo(struct lg_cmdbuf *cb, struct lg_bo *bo, uint32_t flags)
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
      struct drm_laguna_submit_bo *list;
      struct lg_bo **bos;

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

   lg_bo_ref(bo);
   cb->bos[i] = bo;
   cb->bo_list[i].handle = bo->handle;
   cb->bo_list[i].flags = flags;
   cb->nr_bos++;
   if (bo->gtt)
      cb->gtt_size += bo->size;
   else
      cb->bo_size += bo->size;
   return i;
}

bool
lg_cmdbuf_references(const struct lg_cmdbuf *cb, const struct lg_bo *bo)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++)
      if (cb->bos[i] == bo)
         return true;
   return false;
}

/* Video or AGP memory the given buffers would add to the batch. */
uint64_t
lg_cmdbuf_extra_size(const struct lg_cmdbuf *cb,
                      struct lg_bo *const *bos, unsigned n, bool gtt)
{
   uint64_t size = 0;
   unsigned i, j;

   for (i = 0; i < n; i++) {
      if (!bos[i] || bos[i]->gtt != gtt || lg_cmdbuf_references(cb, bos[i]))
         continue;
      for (j = 0; j < i; j++)
         if (bos[j] == bos[i])
            break;
      if (j == i)
         size += bos[i]->size;
   }
   return size;
}

/*
 * LG_TRACE=file: synchronous log of submissions and CPU video memory
 * accesses, the file ends at the last operation issued before a lockup.
 */
static int lg_trace_fd = -2;

bool
lg_trace_enabled(void)
{
   if (lg_trace_fd == -2) {
      const char *path = getenv("LG_TRACE");

      lg_trace_fd = path ? open(path, O_WRONLY | O_CREAT | O_APPEND | O_SYNC,
                                0644) : -1;
   }
   return lg_trace_fd >= 0;
}

void
lg_trace(const char *fmt, ...)
{
   char line[256];
   va_list ap;
   int n;

   if (!lg_trace_enabled())
      return;
   va_start(ap, fmt);
   n = vsnprintf(line, sizeof(line), fmt, ap);
   va_end(ap);
   if (n > 0 && write(lg_trace_fd, line, MIN2(n, (int) sizeof(line) - 1)) < 0)
      lg_trace_fd = -1;
}

static void
lg_trace_submit(const struct lg_cmdbuf *cb)
{
   static unsigned seq;
   size_t size = 64 + (size_t) cb->nr_bos * 24 + (size_t) cb->used * 10;
   char *buf = malloc(size), *p = buf;
   unsigned i;

   if (!buf)
      return;
   p += sprintf(p, "S %u pid %d dw %u bos", ++seq, (int) getpid(), cb->used);
   for (i = 0; i < cb->nr_bos; i++)
      p += sprintf(p, " %u/%x", cb->bo_list[i].handle, cb->bo_list[i].flags);
   for (i = 0; i < cb->used; i++)
      p += sprintf(p, "%s%08x", (i & 7) ? " " : "\n ", cb->buf[i]);
   *p++ = '\n';
   if (write(lg_trace_fd, buf, p - buf) < 0)
      lg_trace_fd = -1;
   free(buf);
}

int
lg_cmdbuf_submit(struct lg_cmdbuf *cb, int fd)
{
   struct drm_laguna_submit req;
   int ret = 0;

   if (cb->used) {
      memset(&req, 0, sizeof(req));
      req.bos = (uintptr_t) cb->bo_list;
      req.cmds = (uintptr_t) cb->buf;
      req.nr_bos = cb->nr_bos;
      req.cmds_size = cb->used * sizeof(uint32_t);

      if (lg_trace_enabled())
         lg_trace_submit(cb);
      if (drmIoctl(fd, DRM_IOCTL_LAGUNA_SUBMIT, &req)) {
         ret = -errno;
         fprintf(stderr, "laguna: command submission failed: %s\n",
                 strerror(errno));
      }
      lg_trace("D %d\n", ret);
   }

   lg_cmdbuf_reset(cb);
   return ret;
}
