/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_bo.c
 * GEM buffer objects of the sis315 kernel driver.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <xf86drm.h>

#include "util/u_atomic.h"
#include "drm-uapi/drm.h"
#include "drm-uapi/sis315_drm.h"
#include "sis315_bo.h"

#if defined(__GLIBC__)
#define sis315_mmap mmap64
#else
#define sis315_mmap mmap
#endif

bool
sis315_bo_manager_init(struct sis315_bo_manager *bom, int fd)
{
   bom->fd = fd;
   simple_mtx_init(&bom->lock, mtx_plain);
   bom->names = _mesa_hash_table_create_u32_keys(NULL);
   return bom->names != NULL;
}

void
sis315_bo_manager_fini(struct sis315_bo_manager *bom)
{
   _mesa_hash_table_destroy(bom->names, NULL);
   simple_mtx_destroy(&bom->lock);
}

struct sis315_bo *
sis315_bo_create(struct sis315_bo_manager *bom, uint64_t size, uint32_t domain)
{
   struct drm_sis315_gem_create req;
   struct sis315_bo *bo;

   bo = calloc(1, sizeof(*bo));
   if (!bo)
      return NULL;

   memset(&req, 0, sizeof(req));
   req.size = size;
   req.flags = domain;
   if (drmIoctl(bom->fd, DRM_IOCTL_SIS315_GEM_CREATE, &req)) {
      fprintf(stderr, "sis315: GEM_CREATE of %llu bytes failed: %s\n",
              (unsigned long long) size, strerror(errno));
      free(bo);
      return NULL;
   }

   bo->bom = bom;
   bo->refcount = 1;
   bo->handle = req.handle;
   bo->size = size;
   return bo;
}

struct sis315_bo *
sis315_bo_open_name(struct sis315_bo_manager *bom, uint32_t name)
{
   struct drm_gem_open req;
   struct hash_entry *entry;
   struct sis315_bo *bo;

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
      fprintf(stderr, "sis315: GEM_OPEN of name %u failed: %s\n",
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
sis315_bo_ref(struct sis315_bo *bo)
{
   p_atomic_inc(&bo->refcount);
}

void
sis315_bo_unref(struct sis315_bo *bo)
{
   struct sis315_bo_manager *bom;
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
sis315_bo_map(struct sis315_bo *bo)
{
   struct drm_sis315_gem_mmap req;
   void *map;

   if (bo->map)
      return bo->map;

   memset(&req, 0, sizeof(req));
   req.handle = bo->handle;
   if (drmIoctl(bo->bom->fd, DRM_IOCTL_SIS315_GEM_MMAP, &req)) {
      fprintf(stderr, "sis315: GEM_MMAP failed: %s\n", strerror(errno));
      return NULL;
   }

   map = sis315_mmap(NULL, bo->size, PROT_READ | PROT_WRITE, MAP_SHARED,
                  bo->bom->fd, req.offset);
   if (map == MAP_FAILED) {
      fprintf(stderr, "sis315: mmap of buffer object failed: %s\n",
              strerror(errno));
      return NULL;
   }

   if (p_atomic_cmpxchg(&bo->map, NULL, map) != NULL)
      munmap(map, bo->size);

   return bo->map;
}

int
sis315_bo_wait(struct sis315_bo *bo, uint32_t flags)
{
   struct drm_sis315_gem_wait req;

   memset(&req, 0, sizeof(req));
   req.handle = bo->handle;
   req.flags = flags;
   req.timeout_ns = 0;
   if (drmIoctl(bo->bom->fd, DRM_IOCTL_SIS315_GEM_WAIT, &req))
      return -errno;
   return 0;
}

bool
sis315_bo_busy(struct sis315_bo *bo)
{
   return sis315_bo_wait(bo, SIS315_GEM_WAIT_NOWAIT) == -EBUSY;
}
