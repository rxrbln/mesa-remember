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
 * \file lg_bo.c
 * GEM buffer objects of the S3 ViRGE DRI2 kernel interface.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <xf86drm.h>

#include "util/u_atomic.h"
#include "drm-uapi/drm.h"
#include "drm-uapi/laguna_drm.h"
#include "lg_bo.h"
#include "lg_cmdbuf.h"

#if defined(__GLIBC__)
#define lg_mmap mmap64
#else
#define lg_mmap mmap
#endif

bool
lg_bo_manager_init(struct lg_bo_manager *bom, int fd)
{
   bom->fd = fd;
   simple_mtx_init(&bom->lock, mtx_plain);
   bom->names = _mesa_hash_table_create_u32_keys(NULL);
   return bom->names != NULL;
}

void
lg_bo_manager_fini(struct lg_bo_manager *bom)
{
   _mesa_hash_table_destroy(bom->names, NULL);
   simple_mtx_destroy(&bom->lock);
}

struct lg_bo *
lg_bo_create(struct lg_bo_manager *bom, uint64_t size, uint32_t domain)
{
   struct drm_laguna_gem_create req;
   struct lg_bo *bo;

   bo = calloc(1, sizeof(*bo));
   if (!bo)
      return NULL;

   memset(&req, 0, sizeof(req));
   req.size = size;
   req.flags = domain;
   if (drmIoctl(bom->fd, DRM_IOCTL_LAGUNA_GEM_CREATE, &req)) {
      fprintf(stderr, "laguna: GEM_CREATE of %llu bytes failed: %s\n",
              (unsigned long long) size, strerror(errno));
      free(bo);
      return NULL;
   }

   bo->bom = bom;
   bo->refcount = 1;
   bo->handle = req.handle;
   bo->size = size;
   bo->gtt = domain & LAGUNA_GEM_DOMAIN_GTT;
   return bo;
}

struct lg_bo *
lg_bo_open_name(struct lg_bo_manager *bom, uint32_t name)
{
   struct drm_gem_open req;
   struct hash_entry *entry;
   struct lg_bo *bo;

   /* Opening a name twice yields two handles, keep one per object */
   simple_mtx_lock(&bom->lock);
   entry = _mesa_hash_table_search(bom->names, (void *)(uintptr_t) name);
   if (entry) {
      bo = entry->data;
      p_atomic_inc(&bo->refcount);
      simple_mtx_unlock(&bom->lock);
      return bo;
   }

   bo = calloc(1, sizeof(*bo));
   if (!bo)
      goto out;

   memset(&req, 0, sizeof(req));
   req.name = name;
   if (drmIoctl(bom->fd, DRM_IOCTL_GEM_OPEN, &req)) {
      fprintf(stderr, "laguna: GEM_OPEN of name %u failed: %s\n",
              name, strerror(errno));
      free(bo);
      bo = NULL;
      goto out;
   }

   bo->bom = bom;
   bo->refcount = 1;
   bo->handle = req.handle;
   bo->name = name;
   bo->size = req.size;
   _mesa_hash_table_insert(bom->names, (void *)(uintptr_t) name, bo);
out:
   simple_mtx_unlock(&bom->lock);
   return bo;
}

void
lg_bo_ref(struct lg_bo *bo)
{
   p_atomic_inc(&bo->refcount);
}

void
lg_bo_unref(struct lg_bo *bo)
{
   struct lg_bo_manager *bom;
   struct drm_gem_close req;

   if (!bo)
      return;

   bom = bo->bom;
   if (bo->name) {
      /* Named objects may be revived by a concurrent open */
      simple_mtx_lock(&bom->lock);
      if (p_atomic_dec_zero(&bo->refcount)) {
         struct hash_entry *entry =
            _mesa_hash_table_search(bom->names, (void *)(uintptr_t) bo->name);
         if (entry)
            _mesa_hash_table_remove(bom->names, entry);
      } else {
         bo = NULL;
      }
      simple_mtx_unlock(&bom->lock);
      if (!bo)
         return;
   } else if (!p_atomic_dec_zero(&bo->refcount)) {
      return;
   }

   if (bo->map)
      munmap(bo->map, bo->size);

   memset(&req, 0, sizeof(req));
   req.handle = bo->handle;
   drmIoctl(bom->fd, DRM_IOCTL_GEM_CLOSE, &req);
   free(bo);
}

void *
lg_bo_map(struct lg_bo *bo)
{
   struct drm_laguna_gem_mmap req;
   void *map;

   if (bo->map)
      return bo->map;

   memset(&req, 0, sizeof(req));
   req.handle = bo->handle;
   if (drmIoctl(bo->bom->fd, DRM_IOCTL_LAGUNA_GEM_MMAP, &req)) {
      fprintf(stderr, "laguna: GEM_MMAP failed: %s\n", strerror(errno));
      return NULL;
   }

   map = lg_mmap(NULL, bo->size, PROT_READ | PROT_WRITE, MAP_SHARED,
                  bo->bom->fd, req.offset);
   if (map == MAP_FAILED) {
      fprintf(stderr, "laguna: mmap of buffer object failed: %s\n",
              strerror(errno));
      return NULL;
   }

   if (p_atomic_cmpxchg(&bo->map, NULL, map) != NULL)
      munmap(map, bo->size);

   return bo->map;
}

int
lg_bo_wait(struct lg_bo *bo, uint32_t flags)
{
   struct drm_laguna_gem_wait req;

   memset(&req, 0, sizeof(req));
   req.handle = bo->handle;
   req.flags = flags;
   req.timeout_ns = 0;
   if (!(flags & LAGUNA_GEM_WAIT_NOWAIT))
      lg_trace("W bo %u %x\n", bo->handle, flags);
   if (drmIoctl(bo->bom->fd, DRM_IOCTL_LAGUNA_GEM_WAIT, &req))
      return -errno;
   return 0;
}

bool
lg_bo_busy(struct lg_bo *bo)
{
   return lg_bo_wait(bo, LAGUNA_GEM_WAIT_NOWAIT) == -EBUSY;
}
