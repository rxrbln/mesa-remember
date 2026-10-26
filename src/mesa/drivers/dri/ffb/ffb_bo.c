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

#include "util/u_atomic.h"
#include "drm-uapi/drm.h"
#include "drm-uapi/ffb_drm.h"
#include "ffb_bo.h"

bool
ffb_bo_manager_init(struct ffb_bo_manager *bom, int fd)
{
   bom->fd = fd;
   simple_mtx_init(&bom->lock, mtx_plain);
   bom->names = _mesa_hash_table_create_u32_keys(NULL);
   return bom->names != NULL;
}

void
ffb_bo_manager_fini(struct ffb_bo_manager *bom)
{
   _mesa_hash_table_destroy(bom->names, NULL);
   simple_mtx_destroy(&bom->lock);
}

struct ffb_bo *
ffb_bo_open_name(struct ffb_bo_manager *bom, uint32_t name)
{
   struct drm_gem_open req;
   struct hash_entry *entry;
   struct ffb_bo *bo;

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
      fprintf(stderr, "ffb: GEM_OPEN of name %u failed: %s\n",
              name, strerror(errno));
      free(bo);
      bo = NULL;
      goto out;
   }

   bo->bom = bom;
   bo->refcount = 1;
   bo->handle = req.handle;
   bo->name = name;
   _mesa_hash_table_insert(bom->names, (void *)(uintptr_t) name, bo);
out:
   simple_mtx_unlock(&bom->lock);
   return bo;
}

void
ffb_bo_ref(struct ffb_bo *bo)
{
   p_atomic_inc(&bo->refcount);
}

void
ffb_bo_unref(struct ffb_bo *bo)
{
   struct ffb_bo_manager *bom;
   struct drm_gem_close req;
   struct hash_entry *entry;

   if (!bo)
      return;

   /* Named objects may be revived by a concurrent open */
   bom = bo->bom;
   simple_mtx_lock(&bom->lock);
   if (!p_atomic_dec_zero(&bo->refcount)) {
      simple_mtx_unlock(&bom->lock);
      return;
   }
   entry = _mesa_hash_table_search(bom->names, (void *)(uintptr_t) bo->name);
   if (entry)
      _mesa_hash_table_remove(bom->names, entry);
   simple_mtx_unlock(&bom->lock);

   memset(&req, 0, sizeof(req));
   req.handle = bo->handle;
   drmIoctl(bom->fd, DRM_IOCTL_GEM_CLOSE, &req);
   free(bo);
}

/* Fetch the current position, size and plane of the view */
int
ffb_bo_query(struct ffb_bo *bo)
{
   struct drm_ffb_view_info req;

   memset(&req, 0, sizeof(req));
   req.handle = bo->handle;
   if (drmIoctl(bo->bom->fd, DRM_IOCTL_FFB_VIEW_INFO, &req))
      return -errno;

   bo->plane = req.plane;
   bo->x = req.x;
   bo->y = req.y;
   bo->width = req.width;
   bo->height = req.height;
   bo->seq = req.seq;
   return 0;
}

int
ffb_bo_pixels(struct ffb_bo *bo, uint32_t op, uint32_t flags, int x, int y,
              unsigned width, unsigned height, void *data, unsigned stride)
{
   struct drm_ffb_pixels req;

   memset(&req, 0, sizeof(req));
   req.handle = bo->handle;
   req.op = op;
   req.x = x;
   req.y = y;
   req.width = width;
   req.height = height;
   req.data = (uintptr_t) data;
   req.stride = stride;
   req.flags = flags;
   if (drmIoctl(bo->bom->fd, DRM_IOCTL_FFB_PIXELS, &req))
      return -errno;
   return 0;
}
