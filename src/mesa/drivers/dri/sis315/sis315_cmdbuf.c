/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_cmdbuf.c
 * Command stream of one submission with its buffer list.
 */

#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "util/macros.h"
#include "sis315_cmdbuf.h"

/* The stream relocations are passed to the kernel as they are */
static_assert(sizeof(struct sis315_reloc) == sizeof(struct drm_sis315_reloc),
              "reloc layout");
static_assert(offsetof(struct sis315_reloc, dw) ==
              offsetof(struct drm_sis315_reloc, dword), "reloc dword");
static_assert(offsetof(struct sis315_reloc, bo) ==
              offsetof(struct drm_sis315_reloc, bo), "reloc bo");
static_assert(offsetof(struct sis315_reloc, offset) ==
              offsetof(struct drm_sis315_reloc, offset), "reloc offset");
static_assert(SIS315_RELOC_NO_BO == SIS315_NO_BO, "no bo index");
static_assert(SIS315_PKT_VERTEX == SIS315_VERTICES, "vertex header");
static_assert(SIS315_PKT_NIL == SIS315_NIL, "nil");

void
sis315_cmdbuf_init(struct sis315_cmdbuf *cb)
{
   memset(cb, 0, sizeof(*cb));
   sis315_stream_init(&cb->s);
}

static void
sis315_cmdbuf_reset(struct sis315_cmdbuf *cb)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++)
      sis315_bo_unref(cb->bos[i]);
   cb->nr_bos = 0;
   cb->bo_size = 0;
   sis315_stream_reset(&cb->s);
}

void
sis315_cmdbuf_fini(struct sis315_cmdbuf *cb)
{
   sis315_cmdbuf_reset(cb);
   sis315_stream_fini(&cb->s);
   free(cb->bo_list);
   free(cb->bos);
   memset(cb, 0, sizeof(*cb));
}

/* Returns the buffer list index of bo, adding it if necessary */
int
sis315_cmdbuf_add_bo(struct sis315_cmdbuf *cb, struct sis315_bo *bo,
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
      struct drm_sis315_submit_bo *list;
      struct sis315_bo **bos;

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

   sis315_bo_ref(bo);
   cb->bos[i] = bo;
   cb->bo_list[i].handle = bo->handle;
   cb->bo_list[i].flags = flags;
   cb->nr_bos++;
   cb->bo_size += bo->size;
   return i;
}

bool
sis315_cmdbuf_references(const struct sis315_cmdbuf *cb,
                         const struct sis315_bo *bo)
{
   unsigned i;

   for (i = 0; i < cb->nr_bos; i++)
      if (cb->bos[i] == bo)
         return true;
   return false;
}

/* Video memory the given buffers would add to the submission */
uint64_t
sis315_cmdbuf_extra_size(const struct sis315_cmdbuf *cb,
                         struct sis315_bo *const *bos, unsigned n)
{
   uint64_t size = 0;
   unsigned i, j;

   for (i = 0; i < n; i++) {
      if (!bos[i] || sis315_cmdbuf_references(cb, bos[i]))
         continue;
      for (j = 0; j < i; j++)
         if (bos[j] == bos[i])
            break;
      if (j == i)
         size += bos[i]->size;
   }
   return size;
}

/* Kernel packet payload of ndw dwords, padded to 64 bit like the bursts */
uint32_t *
sis315_cmdbuf_kpkt(struct sis315_cmdbuf *cb, unsigned type, unsigned ndw)
{
   struct sis315_stream *s = &cb->s;
   uint32_t *p;

   if (!sis315_stream_reserve(s, 2 + ndw))
      return NULL;
   s->buf[s->used++] = SIS315_KPKT(type, ndw);
   p = s->buf + s->used;
   memset(p, 0, ndw * sizeof(uint32_t));
   s->used += ndw;
   sis315_pad(s, 2);
   return p;
}

/* SIS315_DEBUG=dump: buffers, relocations and the stream */
void
sis315_cmdbuf_dump(const struct sis315_cmdbuf *cb)
{
   const struct sis315_stream *s = &cb->s;
   unsigned i;

   fprintf(stderr, "sis315 submit %u dwords %u bos %u relocs\n", s->used,
           cb->nr_bos, s->nr_relocs);
   for (i = 0; i < cb->nr_bos; i++)
      fprintf(stderr, "  bo %u handle %u size %llu flags %x\n", i,
              cb->bo_list[i].handle, (unsigned long long) cb->bos[i]->size,
              cb->bo_list[i].flags);
   for (i = 0; i < s->nr_relocs; i++)
      fprintf(stderr, "  reloc dw %u bo %d offset %x\n", s->relocs[i].dw,
              (int) s->relocs[i].bo, s->relocs[i].offset);
   for (i = 0; i < s->used; i++)
      fprintf(stderr, "  %5u %08x\n", i, s->buf[i]);
}

int
sis315_cmdbuf_submit(struct sis315_cmdbuf *cb, int fd, uint64_t *seqno)
{
   struct drm_sis315_submit req;
   int ret = 0;

   if (cb->s.oom) {
      fprintf(stderr, "sis315: out of memory building the command stream\n");
      ret = -ENOMEM;
   } else if (cb->s.used) {
      memset(&req, 0, sizeof(req));
      req.bos = (uintptr_t) cb->bo_list;
      req.relocs = (uintptr_t) cb->s.relocs;
      req.cmds = (uintptr_t) cb->s.buf;
      req.nr_bos = cb->nr_bos;
      req.nr_relocs = cb->s.nr_relocs;
      req.cmds_size = cb->s.used * sizeof(uint32_t);

      if (drmIoctl(fd, DRM_IOCTL_SIS315_SUBMIT, &req)) {
         ret = -errno;
         fprintf(stderr, "sis315: command submission failed: %s\n",
                 strerror(errno));
      } else if (seqno) {
         *seqno = req.seqno;
      }
   }

   sis315_cmdbuf_reset(cb);
   return ret;
}
