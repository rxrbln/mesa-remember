// SPDX-License-Identifier: MIT
/*
 * GEM buffer objects for the DEC TGA / TGA2 classic DRI driver.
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
#include "drm-uapi/tga_drm.h"
#include "tga_bo.h"

#if defined(__GLIBC__)
#define tga_mmap mmap64
#else
#define tga_mmap mmap
#endif

bool
tga_bo_manager_init(struct tga_bo_manager *bom, int fd)
{
	bom->fd = fd;
	simple_mtx_init(&bom->lock, mtx_plain);
	bom->names = _mesa_hash_table_create_u32_keys(NULL);
	return bom->names != NULL;
}

void
tga_bo_manager_fini(struct tga_bo_manager *bom)
{
	_mesa_hash_table_destroy(bom->names, NULL);
	simple_mtx_destroy(&bom->lock);
}

struct tga_bo *
tga_bo_create(struct tga_bo_manager *bom, uint64_t size, uint32_t domain)
{
	struct drm_tga_gem_create req;
	struct tga_bo *bo;

	bo = calloc(1, sizeof(*bo));
	if (!bo)
		return NULL;

	memset(&req, 0, sizeof(req));
	req.size = size;
	req.flags = domain;
	if (drmIoctl(bom->fd, DRM_IOCTL_TGA_GEM_CREATE, &req)) {
		fprintf(stderr, "tga: GEM_CREATE of %llu bytes failed: %s\n",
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

struct tga_bo *
tga_bo_open_name(struct tga_bo_manager *bom, uint32_t name)
{
	struct drm_gem_open req;
	struct hash_entry *entry;
	struct tga_bo *bo;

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
		fprintf(stderr, "tga: GEM_OPEN of name %u failed: %s\n",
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
tga_bo_ref(struct tga_bo *bo)
{
	p_atomic_inc(&bo->refcount);
}

void
tga_bo_unref(struct tga_bo *bo)
{
	struct tga_bo_manager *bom;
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
tga_bo_map(struct tga_bo *bo)
{
	struct drm_tga_gem_mmap req;
	void *map;

	if (bo->map)
		return bo->map;

	memset(&req, 0, sizeof(req));
	req.handle = bo->handle;
	if (drmIoctl(bo->bom->fd, DRM_IOCTL_TGA_GEM_MMAP, &req)) {
		fprintf(stderr, "tga: GEM_MMAP failed: %s\n", strerror(errno));
		return NULL;
	}

	map = tga_mmap(NULL, bo->size, PROT_READ | PROT_WRITE, MAP_SHARED,
			   bo->bom->fd, req.offset);
	if (map == MAP_FAILED) {
		fprintf(stderr, "tga: mmap failed: %s\n", strerror(errno));
		return NULL;
	}

	if (p_atomic_cmpxchg(&bo->map, NULL, map) != NULL)
		munmap(map, bo->size);

	return bo->map;
}

int
tga_bo_wait(struct tga_bo *bo, uint32_t flags)
{
	struct drm_tga_gem_wait req;

	memset(&req, 0, sizeof(req));
	req.handle = bo->handle;
	req.flags = flags;
	if (drmIoctl(bo->bom->fd, DRM_IOCTL_TGA_GEM_WAIT, &req))
		return -errno;
	return 0;
}

bool
tga_bo_busy(struct tga_bo *bo)
{
	return tga_bo_wait(bo, TGA_GEM_WAIT_NOWAIT) == -EBUSY;
}
