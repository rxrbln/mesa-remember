// SPDX-License-Identifier: MIT
/*
 * GEM buffer objects for the Trident 3DImage classic DRI driver.
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <xf86drm.h>

#include "util/u_atomic.h"
#include "drm-uapi/drm.h"
#include "drm-uapi/trident_drm.h"
#include "trident_bo.h"

#if defined(__GLIBC__)
#define trident_mmap mmap64
#else
#define trident_mmap mmap
#endif

bool
trident_bo_manager_init(struct trident_bo_manager *bom, int fd)
{
	bom->fd = fd;
	simple_mtx_init(&bom->lock, mtx_plain);
	bom->names = _mesa_hash_table_create_u32_keys(NULL);
	return bom->names != NULL;
}

void
trident_bo_manager_fini(struct trident_bo_manager *bom)
{
	_mesa_hash_table_destroy(bom->names, NULL);
	simple_mtx_destroy(&bom->lock);
}

struct trident_bo *
trident_bo_create(struct trident_bo_manager *bom, uint64_t size, uint32_t domain)
{
	struct drm_trident_gem_create req;
	struct trident_bo *bo;

	bo = calloc(1, sizeof(*bo));
	if (!bo)
		return NULL;

	memset(&req, 0, sizeof(req));
	req.size = size;
	req.flags = domain;
	if (drmIoctl(bom->fd, DRM_IOCTL_TRIDENT_GEM_CREATE, &req)) {
		fprintf(stderr, "trident: GEM_CREATE of %llu bytes failed: %s\n",
			(unsigned long long)size, strerror(errno));
		free(bo);
		return NULL;
	}

	bo->bom = bom;
	bo->refcount = 1;
	bo->handle = req.handle;
	bo->size = size;
	return bo;
}

struct trident_bo *
trident_bo_open_name(struct trident_bo_manager *bom, uint32_t name)
{
	struct drm_gem_open req;
	struct hash_entry *entry;
	struct trident_bo *bo;

	simple_mtx_lock(&bom->lock);
	entry = _mesa_hash_table_search(bom->names, (void *)(uintptr_t)name);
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
		fprintf(stderr, "trident: GEM_OPEN of name %u failed: %s\n",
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

	_mesa_hash_table_insert(bom->names, (void *)(uintptr_t)name, bo);
out:
	simple_mtx_unlock(&bom->lock);
	return bo;
}

void
trident_bo_ref(struct trident_bo *bo)
{
	p_atomic_inc(&bo->refcount);
}

void
trident_bo_unref(struct trident_bo *bo)
{
	struct trident_bo_manager *bom;
	struct drm_gem_close req;

	if (!bo)
		return;

	bom = bo->bom;
	if (bo->name) {
		simple_mtx_lock(&bom->lock);
		if (p_atomic_dec_zero(&bo->refcount)) {
			struct hash_entry *entry =
				_mesa_hash_table_search(bom->names,
							(void *)(uintptr_t)bo->name);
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
trident_bo_map(struct trident_bo *bo)
{
	struct drm_trident_gem_mmap req;
	void *map;

	if (bo->map)
		return bo->map;

	memset(&req, 0, sizeof(req));
	req.handle = bo->handle;
	if (drmIoctl(bo->bom->fd, DRM_IOCTL_TRIDENT_GEM_MMAP, &req)) {
		fprintf(stderr, "trident: GEM_MMAP failed: %s\n", strerror(errno));
		return NULL;
	}

	map = trident_mmap(NULL, bo->size, PROT_READ | PROT_WRITE, MAP_SHARED,
			   bo->bom->fd, req.offset);
	if (map == MAP_FAILED) {
		fprintf(stderr, "trident: mmap failed: %s\n", strerror(errno));
		return NULL;
	}

	if (p_atomic_cmpxchg(&bo->map, NULL, map) != NULL)
		munmap(map, bo->size);

	return bo->map;
}

int
trident_bo_wait(struct trident_bo *bo, uint32_t flags)
{
	struct drm_trident_gem_wait req;

	memset(&req, 0, sizeof(req));
	req.handle = bo->handle;
	req.flags = flags;
	if (drmIoctl(bo->bom->fd, DRM_IOCTL_TRIDENT_GEM_WAIT, &req))
		return -errno;
	return 0;
}

bool
trident_bo_busy(struct trident_bo *bo)
{
	return trident_bo_wait(bo, TRIDENT_GEM_WAIT_NOWAIT) == -EBUSY;
}
