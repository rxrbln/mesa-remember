/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pcx_bo.c
 * GEM objects of the pcx device; DRI2 colour buffers of the display card
 * come in by flink name -> PRIME export on the display card -> PRIME import
 * on the pcx device, mapped for the CPU through the dma-buf.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <xf86drm.h>

#include "util/u_atomic.h"
#include "drm-uapi/pcx_drm.h"
#include <linux/dma-buf.h>
#include "pcx_bo.h"

#if defined(__GLIBC__)
#define pcx_mmap mmap64
#else
#define pcx_mmap mmap
#endif

bool
pcx_bo_manager_init(struct pcx_bo_manager *bom, int fd, int dri2_fd)
{
   bom->fd = fd;
   bom->dri2_fd = dri2_fd;
   simple_mtx_init(&bom->lock, mtx_plain);
   bom->names = _mesa_hash_table_create_u32_keys(NULL);
   return bom->names != NULL;
}

void
pcx_bo_manager_fini(struct pcx_bo_manager *bom)
{
   _mesa_hash_table_destroy(bom->names, NULL);
   simple_mtx_destroy(&bom->lock);
}

struct pcx_bo *
pcx_bo_create(struct pcx_bo_manager *bom, uint64_t size, uint32_t domain,
              uint32_t flags, uint32_t region_size)
{
   struct drm_pcx_gem_create req;
   struct pcx_bo *bo = calloc(1, sizeof(*bo));

   if (!bo)
      return NULL;
   memset(&req, 0, sizeof(req));
   req.size = size;
   req.domain = domain;
   req.flags = flags;
   req.region_size = region_size;
   if (drmIoctl(bom->fd, DRM_IOCTL_PCX_GEM_CREATE, &req)) {
      /* full local memory is the callers' business (eviction, reduced variants) */
      if (errno != ENOSPC && !(errno == ENOMEM && domain == PCX_GEM_DOMAIN_LOCAL))
         fprintf(stderr, "pcx: GEM_CREATE of %llu bytes (domain %u) failed: %s\n",
                 (unsigned long long) size, domain, strerror(errno));
      free(bo);
      return NULL;
   }
   bo->bom = bom;
   bo->refcount = 1;
   bo->handle = req.handle;
   bo->domain = domain;
   bo->flags = flags & ~PCX_GEM_LOCAL_WAIT_FREE;
   bo->size = (flags & PCX_GEM_LOCAL_MIRROR) ? 2 * size : size;
   bo->offset = req.offset;
   bo->dmabuf = -1;
   return bo;
}

static void
gem_close(int fd, uint32_t handle)
{
   struct drm_gem_close req;

   memset(&req, 0, sizeof(req));
   req.handle = handle;
   drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &req);
}

struct pcx_bo *
pcx_bo_open_name(struct pcx_bo_manager *bom, uint32_t name)
{
   struct drm_pcx_gem_info info;
   struct drm_gem_open req;
   struct hash_entry *entry;
   struct pcx_bo *bo;
   uint32_t handle;
   int dmabuf = -1;

   simple_mtx_lock(&bom->lock);
   entry = _mesa_hash_table_search(bom->names, (void *) (uintptr_t) name);
   if (entry) {
      bo = entry->data;
      p_atomic_inc(&bo->refcount);
      simple_mtx_unlock(&bom->lock);
      return bo;
   }

   bo = NULL;
   memset(&req, 0, sizeof(req));
   req.name = name;
   if (drmIoctl(bom->dri2_fd, DRM_IOCTL_GEM_OPEN, &req)) {
      fprintf(stderr, "pcx: GEM_OPEN of name %u failed: %s\n", name, strerror(errno));
      goto out;
   }
   if (bom->dri2_fd == bom->fd) {
      handle = req.handle;
   } else {
      if (drmPrimeHandleToFD(bom->dri2_fd, req.handle, DRM_CLOEXEC | DRM_RDWR,
                             &dmabuf)) {
         fprintf(stderr, "pcx: PRIME export of name %u failed: %s\n", name,
                 strerror(errno));
         gem_close(bom->dri2_fd, req.handle);
         goto out;
      }
      gem_close(bom->dri2_fd, req.handle);
      if (drmPrimeFDToHandle(bom->fd, dmabuf, &handle)) {
         fprintf(stderr, "pcx: PRIME import of name %u failed: %s\n", name,
                 strerror(errno));
         close(dmabuf);
         goto out;
      }
   }

   bo = calloc(1, sizeof(*bo));
   if (!bo) {
      gem_close(bom->fd, handle);
      if (dmabuf >= 0)
         close(dmabuf);
      goto out;
   }
   bo->bom = bom;
   bo->refcount = 1;
   bo->handle = handle;
   bo->name = name;
   bo->size = req.size;
   bo->dmabuf = dmabuf;
   bo->domain = dmabuf >= 0 ? PCX_GEM_DOMAIN_IMPORT : PCX_GEM_DOMAIN_CONTIG;
   memset(&info, 0, sizeof(info));
   info.handle = handle;
   if (drmIoctl(bom->fd, DRM_IOCTL_PCX_GEM_INFO, &info) == 0) {
      bo->domain = info.domain;
      bo->size = info.size;
   }
   _mesa_hash_table_insert(bom->names, (void *) (uintptr_t) name, bo);
out:
   simple_mtx_unlock(&bom->lock);
   return bo;
}

void
pcx_bo_ref(struct pcx_bo *bo)
{
   p_atomic_inc(&bo->refcount);
}

void
pcx_bo_unref(struct pcx_bo *bo)
{
   struct pcx_bo_manager *bom;

   if (!bo)
      return;
   bom = bo->bom;
   if (bo->name) {
      simple_mtx_lock(&bom->lock);
      if (p_atomic_dec_zero(&bo->refcount)) {
         struct hash_entry *entry =
            _mesa_hash_table_search(bom->names, (void *) (uintptr_t) bo->name);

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
   if (bo->dmabuf >= 0)
      close(bo->dmabuf);
   gem_close(bom->fd, bo->handle);
   free(bo);
}

void *
pcx_bo_map(struct pcx_bo *bo)
{
   void *map;

   if (bo->map)
      return bo->map;

   if (bo->dmabuf >= 0) {
      map = pcx_mmap(NULL, bo->size, PROT_READ | PROT_WRITE, MAP_SHARED,
                     bo->dmabuf, 0);
   } else {
      struct drm_pcx_gem_mmap req;

      memset(&req, 0, sizeof(req));
      req.handle = bo->handle;
      if (drmIoctl(bo->bom->fd, DRM_IOCTL_PCX_GEM_MMAP, &req)) {
         fprintf(stderr, "pcx: GEM_MMAP failed: %s\n", strerror(errno));
         return NULL;
      }
      map = pcx_mmap(NULL, bo->size, PROT_READ | PROT_WRITE, MAP_SHARED,
                     bo->bom->fd, req.offset);
   }
   if (map == MAP_FAILED) {
      fprintf(stderr, "pcx: mmap of a buffer object failed: %s\n", strerror(errno));
      return NULL;
   }
   if (p_atomic_cmpxchg(&bo->map, NULL, map) != NULL)
      munmap(map, bo->size);
   return bo->map;
}

int
pcx_bo_wait(struct pcx_bo *bo, uint32_t flags)
{
   struct drm_pcx_gem_wait req;

   memset(&req, 0, sizeof(req));
   req.handle = bo->handle;
   req.flags = flags;
   if (drmIoctl(bo->bom->fd, DRM_IOCTL_PCX_GEM_WAIT, &req))
      return -errno;
   return 0;
}

bool
pcx_bo_busy(struct pcx_bo *bo)
{
   return pcx_bo_wait(bo, PCX_GEM_WAIT_NOWAIT) == -EBUSY;
}

void
pcx_bo_cpu_sync(struct pcx_bo *bo, bool begin, bool write)
{
   struct dma_buf_sync sync;

   if (bo->dmabuf < 0)
      return;
   sync.flags = (begin ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END) |
                (write ? DMA_BUF_SYNC_RW : DMA_BUF_SYNC_READ);
   drmIoctl(bo->dmabuf, DMA_BUF_IOCTL_SYNC, &sync);
}
