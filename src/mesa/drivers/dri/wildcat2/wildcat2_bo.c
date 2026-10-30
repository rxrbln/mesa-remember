// SPDX-License-Identifier: MIT
/*
 * wildcat2 buffer objects: GEM buffers in the frame buffer aperture,
 * mapped write combined by the kernel
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <xf86drm.h>

#include "drm-uapi/wildcat2_drm.h"
#include "wildcat2_bo.h"

static struct wc2_bo *wc2_bo_new(int fd, uint64_t size, uint32_t region)
{
	struct drm_wildcat2_gem_create gc = { .size = size, .flags = region };
	struct wc2_bo *bo;

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT2_GEM_CREATE, &gc))
		return NULL;
	bo = calloc(1, sizeof(*bo));
	if (!bo) {
		struct drm_gem_close cl = { .handle = gc.handle };

		drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &cl);
		return NULL;
	}
	bo->fd = fd;
	bo->handle = gc.handle;
	bo->size = gc.size;
	bo->bus = gc.bus;
	bo->mmap_offset = gc.mmap_offset;
	bo->map_delta = gc.map_delta;
	bo->refcount = 1;
	bo->region = region;
	return bo;
}

struct wc2_bo *wc2_bo_create(int fd, uint64_t size)
{
	return wc2_bo_new(fd, size, 0);
}

/* a buffer of the frame buffer layout: a screen or the depth/stencil buffer */
struct wc2_bo *wc2_bo_create_region(int fd, uint32_t region)
{
	return wc2_bo_new(fd, 0, region);
}

/* an object shared by flink name (DRI2 buffers of the X server) */
struct wc2_bo *wc2_bo_open(int fd, uint32_t name)
{
	struct drm_gem_open op = { .name = name };
	struct drm_wildcat2_gem_info gi = { 0 };
	struct wc2_bo *bo;

	if (drmIoctl(fd, DRM_IOCTL_GEM_OPEN, &op))
		return NULL;
	gi.handle = op.handle;
	bo = calloc(1, sizeof(*bo));
	if (!bo || drmIoctl(fd, DRM_IOCTL_WILDCAT2_GEM_INFO, &gi)) {
		struct drm_gem_close cl = { .handle = op.handle };

		drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &cl);
		free(bo);
		return NULL;
	}
	bo->fd = fd;
	bo->handle = op.handle;
	bo->size = gi.size;
	bo->bus = gi.bus;
	bo->mmap_offset = gi.mmap_offset;
	bo->map_delta = gi.map_delta;
	bo->region = gi.region;
	bo->refcount = 1;
	return bo;
}

void *wc2_bo_map(struct wc2_bo *bo)
{
	void *map;

	if (bo->map)
		return (char *)bo->map + bo->map_delta;
	map = mmap(NULL, bo->size, PROT_READ | PROT_WRITE, MAP_SHARED, bo->fd,
		   bo->mmap_offset);
	if (map == MAP_FAILED)
		return NULL;
	bo->map = map;
	return (char *)map + bo->map_delta;
}

static void wc2_bo_destroy(struct wc2_bo *bo)
{
	struct drm_gem_close cl = { .handle = bo->handle };

	if (bo->slot)
		*bo->slot = NULL;
	if (bo->map)
		munmap(bo->map, bo->size);
	drmIoctl(bo->fd, DRM_IOCTL_GEM_CLOSE, &cl);
	free(bo);
}

void wc2_bo_reference(struct wc2_bo **dst, struct wc2_bo *src)
{
	if (src)
		src->refcount++;
	if (*dst && --(*dst)->refcount == 0)
		wc2_bo_destroy(*dst);
	*dst = src;
}
