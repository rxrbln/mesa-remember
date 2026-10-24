/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "ffb_cmdbuf.h"

void
ffb_cmdbuf_init(struct ffb_cmdbuf *cb)
{
   memset(cb, 0, sizeof(*cb));
   cb->run = FFB_CMDBUF_NO_RUN;
}

void
ffb_cmdbuf_fini(struct ffb_cmdbuf *cb)
{
   free(cb->buf);
   free(cb->handles);
   memset(cb, 0, sizeof(*cb));
   cb->run = FFB_CMDBUF_NO_RUN;
}

bool
ffb_cmdbuf_grow(struct ffb_cmdbuf *cb, unsigned ndw)
{
   unsigned size = cb->size ? cb->size : 4096;
   uint32_t *buf;

   while (size < cb->used + ndw)
      size *= 2;
   if (size == cb->size)
      return true;

   buf = realloc(cb->buf, size * sizeof(uint32_t));
   if (!buf) {
      if (!cb->oom)
         fprintf(stderr, "ffb: out of memory for the command stream\n");
      cb->oom = true;
      return false;
   }
   cb->buf = buf;
   cb->size = size;
   return true;
}

uint32_t *
ffb_cmdbuf_packet(struct ffb_cmdbuf *cb, unsigned type, unsigned ndw)
{
   uint32_t *pkt;

   if (cb->used + 1 + ndw > cb->size && !ffb_cmdbuf_grow(cb, 1 + ndw))
      return NULL;

   cb->run = FFB_CMDBUF_NO_RUN;
   cb->buf[cb->used] = FFB_CMD_PKT(type, ndw);
   pkt = &cb->buf[cb->used + 1];
   memset(pkt, 0, ndw * sizeof(uint32_t));
   cb->used += 1 + ndw;
   return pkt;
}

/* Index of a view in the buffer list of the stream */
uint32_t
ffb_cmdbuf_add_bo(struct ffb_cmdbuf *cb, uint32_t handle)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++)
      if (cb->handles[i] == handle)
         return i;

   if (cb->nr_bos == cb->max_bos) {
      unsigned max = cb->max_bos ? cb->max_bos * 2 : 8;
      uint32_t *handles = realloc(cb->handles, max * sizeof(uint32_t));

      if (!handles)
         return FFB_NO_BO;
      cb->handles = handles;
      cb->max_bos = max;
   }
   cb->handles[cb->nr_bos] = handle;
   return cb->nr_bos++;
}

int
ffb_cmdbuf_submit(struct ffb_cmdbuf *cb, int fd, uint32_t ctx_id)
{
   struct drm_ffb_submit req;
   int ret = 0;

   if (cb->used && !cb->oom) {
      memset(&req, 0, sizeof(req));
      req.bos = (uintptr_t) cb->handles;
      req.nr_bos = cb->nr_bos;
      req.cmds = (uintptr_t) cb->buf;
      req.cmds_size = cb->used * sizeof(uint32_t);
      req.ctx_id = ctx_id;
      if (drmIoctl(fd, DRM_IOCTL_FFB_SUBMIT, &req)) {
         ret = -errno;
         fprintf(stderr, "ffb: command submission failed: %s\n",
                 strerror(errno));
      }
   }

   cb->used = 0;
   cb->nr_bos = 0;
   cb->run = FFB_CMDBUF_NO_RUN;
   cb->oom = false;
   return ret;
}
