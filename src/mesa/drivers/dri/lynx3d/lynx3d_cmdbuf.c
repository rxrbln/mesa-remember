/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file lynx3d_cmdbuf.c
 * Command stream of one submission with its buffer list.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "util/macros.h"
#include "lynx3d_cmdbuf.h"

void
lynx3d_cmdbuf_init(struct lynx3d_cmdbuf *cb)
{
   memset(cb, 0, sizeof(*cb));
}

static void
lynx3d_cmdbuf_reset(struct lynx3d_cmdbuf *cb)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++)
      lynx3d_bo_unref(cb->bos[i]);
   cb->nr_bos = 0;
   cb->bo_size = 0;
   cb->used = 0;
   cb->nr_relocs = 0;
   cb->oom = false;
}

void
lynx3d_cmdbuf_fini(struct lynx3d_cmdbuf *cb)
{
   lynx3d_cmdbuf_reset(cb);
   free(cb->buf);
   free(cb->relocs);
   free(cb->bo_list);
   free(cb->bos);
   memset(cb, 0, sizeof(*cb));
}

bool
lynx3d_cmdbuf_grow(struct lynx3d_cmdbuf *cb, unsigned ndw)
{
   unsigned size = MAX2(cb->size * 2, 4096);
   uint32_t *buf;

   if (cb->oom)
      return false;
   while (size < cb->used + ndw)
      size *= 2;
   buf = realloc(cb->buf, size * sizeof(uint32_t));
   if (!buf) {
      cb->oom = true;
      return false;
   }
   cb->buf = buf;
   cb->size = size;
   return true;
}

/* Returns the buffer list index of bo, adding it if necessary */
int
lynx3d_cmdbuf_add_bo(struct lynx3d_cmdbuf *cb, struct lynx3d_bo *bo,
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
      struct drm_lynx3d_submit_bo *list;
      struct lynx3d_bo **bos;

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

   lynx3d_bo_ref(bo);
   cb->bos[i] = bo;
   cb->bo_list[i].handle = bo->handle;
   cb->bo_list[i].flags = flags;
   cb->nr_bos++;
   cb->bo_size += bo->size;
   return i;
}

bool
lynx3d_cmdbuf_references(const struct lynx3d_cmdbuf *cb,
                         const struct lynx3d_bo *bo)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++)
      if (cb->bos[i] == bo)
         return true;
   return false;
}

/* Video memory the given buffers would add to the submission */
uint64_t
lynx3d_cmdbuf_extra_size(const struct lynx3d_cmdbuf *cb,
                         struct lynx3d_bo *const *bos, unsigned n)
{
   uint64_t size = 0;
   unsigned i, j;

   for (i = 0; i < n; i++) {
      if (!bos[i] || lynx3d_cmdbuf_references(cb, bos[i]))
         continue;
      for (j = 0; j < i; j++)
         if (bos[j] == bos[i])
            break;
      if (j == i)
         size += bos[i]->size;
   }
   return size;
}

void
lynx3d_cmdbuf_reloc(struct lynx3d_cmdbuf *cb, uint32_t bo, uint32_t offset,
                    uint32_t flags)
{
   struct drm_lynx3d_reloc *r;

   if (cb->nr_relocs == cb->max_relocs) {
      unsigned max = MAX2(cb->max_relocs * 2, 64);
      struct drm_lynx3d_reloc *relocs = realloc(cb->relocs, max * sizeof(*relocs));

      if (!relocs) {
         cb->oom = true;
         return;
      }
      cb->relocs = relocs;
      cb->max_relocs = max;
   }
   if (!lynx3d_cmdbuf_reserve(cb, 1))
      return;

   r = &cb->relocs[cb->nr_relocs++];
   r->dword = cb->used;
   r->bo = bo;
   r->offset = offset;
   r->pad = 0;
   cb->buf[cb->used++] = flags;
}

void *
lynx3d_cmdbuf_kpkt(struct lynx3d_cmdbuf *cb, unsigned type, unsigned ndw)
{
   uint32_t *p;

   if (!lynx3d_cmdbuf_reserve(cb, 1 + ndw))
      return NULL;
   cb->buf[cb->used++] = LYNX3D_KPKT(type, ndw);
   p = cb->buf + cb->used;
   memset(p, 0, ndw * sizeof(uint32_t));
   cb->used += ndw;
   return p;
}

/* LYNX3D_DEBUG=dump: buffers, relocations and the stream */
void
lynx3d_cmdbuf_dump(const struct lynx3d_cmdbuf *cb)
{
   unsigned i;

   fprintf(stderr, "lynx3d submit %u dwords %u bos %u relocs\n", cb->used,
           cb->nr_bos, cb->nr_relocs);
   for (i = 0; i < cb->nr_bos; i++)
      fprintf(stderr, "  bo %u handle %u size %llu flags %x\n", i,
              cb->bo_list[i].handle, (unsigned long long) cb->bos[i]->size,
              cb->bo_list[i].flags);
   for (i = 0; i < cb->nr_relocs; i++)
      fprintf(stderr, "  reloc dw %u bo %d offset %x\n", cb->relocs[i].dword,
              (int) cb->relocs[i].bo, cb->relocs[i].offset);
   for (i = 0; i < cb->used; i++)
      fprintf(stderr, "  %5u %08x\n", i, cb->buf[i]);
}

int
lynx3d_cmdbuf_submit(struct lynx3d_cmdbuf *cb, int fd, uint64_t *seqno)
{
   struct drm_lynx3d_submit req;
   int ret = 0;

   if (cb->oom) {
      fprintf(stderr, "lynx3d: out of memory building the command stream\n");
      ret = -ENOMEM;
   } else if (cb->used) {
      memset(&req, 0, sizeof(req));
      req.bos = (uintptr_t) cb->bo_list;
      req.relocs = (uintptr_t) cb->relocs;
      req.cmds = (uintptr_t) cb->buf;
      req.nr_bos = cb->nr_bos;
      req.nr_relocs = cb->nr_relocs;
      req.cmds_size = cb->used * sizeof(uint32_t);

      if (drmIoctl(fd, DRM_IOCTL_LYNX3D_SUBMIT, &req)) {
         ret = -errno;
         fprintf(stderr, "lynx3d: command submission failed: %s\n",
                 strerror(errno));
      } else if (seqno) {
         *seqno = req.seqno;
      }
   }

   lynx3d_cmdbuf_reset(cb);
   return ret;
}
