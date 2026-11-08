// SPDX-License-Identifier: MIT
/*
 * SGI VPro (Odyssey) GEM objects: SYSTEM objects in host memory (CPU
 * mapped, DMA source and destination of DRM_ODYSSEY_XFER) and BOARD
 * objects in board memory, addressed by the command stream only
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <xf86drm.h>

#include "util/u_atomic.h"
#include "drm-uapi/odyssey_drm.h"
#include "odyssey_bo.h"

static struct ody_bo *ody_bo_wrap(int fd, uint32_t handle, uint32_t name)
{
	struct drm_odyssey_gem_info gi = { .handle = handle };
	struct ody_bo *bo;

	if (drmIoctl(fd, DRM_IOCTL_ODYSSEY_GEM_INFO, &gi))
		goto fail;
	bo = calloc(1, sizeof(*bo));
	if (!bo)
		goto fail;
	bo->fd = fd;
	bo->handle = handle;
	bo->name = name;
	bo->domain = gi.domain;
	bo->size = gi.size;
	bo->board_base = gi.board_base;
	bo->pitch16 = gi.pitch16;
	bo->width = gi.width;
	bo->height = gi.height;
	bo->refcount = 1;
	return bo;
fail:
	{
		struct drm_gem_close cl = { .handle = handle };

		drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &cl);
	}
	return NULL;
}

struct ody_bo *ody_bo_create_system(int fd, uint64_t size)
{
	struct drm_odyssey_gem_create gc = {
		.size = size,
		.domain = ODYSSEY_GEM_DOMAIN_SYSTEM,
	};

	if (drmIoctl(fd, DRM_IOCTL_ODYSSEY_GEM_CREATE, &gc))
		return NULL;
	return ody_bo_wrap(fd, gc.handle, 0);
}

/* size: TEXTURE objects holding all levels (0: derived from level 0) */
struct ody_bo *ody_bo_create_texture(int fd, uint32_t type, uint32_t width, uint32_t height,
				     uint32_t cpp, uint64_t size)
{
	struct drm_odyssey_gem_create gc = {
		.size = size,
		.domain = ODYSSEY_GEM_DOMAIN_BOARD,
		.type = type,
		.width = width,
		.height = height,
		.cpp = cpp,
	};

	if (drmIoctl(fd, DRM_IOCTL_ODYSSEY_GEM_CREATE, &gc))
		return NULL;
	return ody_bo_wrap(fd, gc.handle, 0);
}

/* DRI2 buffers of the X server */
struct ody_bo *ody_bo_open_name(int fd, uint32_t name)
{
	struct drm_gem_open op = { .name = name };

	if (drmIoctl(fd, DRM_IOCTL_GEM_OPEN, &op)) {
		fprintf(stderr, "odyssey: GEM_OPEN of name %u failed: %s\n", name,
			strerror(errno));
		return NULL;
	}
	return ody_bo_wrap(fd, op.handle, name);
}

void *ody_bo_map(struct ody_bo *bo)
{
	struct drm_odyssey_gem_mmap_offset mo = { .handle = bo->handle };
	void *map;

	if (bo->map)
		return bo->map;
	if (bo->domain != ODYSSEY_GEM_DOMAIN_SYSTEM)
		return NULL;
	if (drmIoctl(bo->fd, DRM_IOCTL_ODYSSEY_GEM_MMAP_OFFSET, &mo))
		return NULL;
	map = mmap(NULL, bo->size, PROT_READ | PROT_WRITE, MAP_SHARED, bo->fd, mo.offset);
	if (map == MAP_FAILED)
		return NULL;
	bo->map = map;
	return map;
}

static void ody_bo_destroy(struct ody_bo *bo)
{
	struct drm_gem_close cl = { .handle = bo->handle };

	if (bo->map)
		munmap(bo->map, bo->size);
	/* the kernel frees the board range after the board's last use */
	drmIoctl(bo->fd, DRM_IOCTL_GEM_CLOSE, &cl);
	if (bo->pool_used)
		p_atomic_add(bo->pool_used, -(int64_t)bo->size);
	free(bo);
}

void ody_bo_reference(struct ody_bo **dst, struct ody_bo *src)
{
	if (src)
		src->refcount++;
	if (*dst && --(*dst)->refcount == 0)
		ody_bo_destroy(*dst);
	*dst = src;
}

int ody_fence_wait(int fd, uint64_t fence)
{
	struct drm_odyssey_wait w = { .fence = fence, .timeout_ns = -1 };

	if (!fence)
		return 0;
	return drmIoctl(fd, DRM_IOCTL_ODYSSEY_WAIT, &w) ? -errno : 0;
}

/* last use of the object by any client */
int ody_bo_wait(struct ody_bo *bo)
{
	struct drm_odyssey_wait w = { .handle = bo->handle, .timeout_ns = -1 };

	return drmIoctl(bo->fd, DRM_IOCTL_ODYSSEY_WAIT, &w) ? -errno : 0;
}

int ody_xfer(int fd, uint32_t direction, uint32_t format, uint32_t board_handle,
	     struct ody_bo *host, uint64_t host_offset, uint32_t host_pitch,
	     uint32_t x, uint32_t y, uint32_t width, uint32_t height, uint32_t flags,
	     uint64_t *fence)
{
	return ody_xfer_tex(fd, direction, format, board_handle, host, host_offset, host_pitch,
			    x, y, width, height, flags, 0, 0, 0, fence);
}

/* GL draw through the fragment pipeline: strips in pixel rectangles at depth raster_z */
int ody_xfer_fragment(int fd, uint32_t format, uint32_t board_handle, struct ody_bo *host,
		      uint32_t host_pitch, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
		      uint32_t flags, uint32_t raster_z)
{
	struct drm_odyssey_xfer xf = {
		.direction = ODYSSEY_XFER_TO_BOARD,
		.format = format,
		.board_handle = board_handle,
		.host_handle = host->handle,
		.host_pitch = host_pitch,
		.x = x,
		.y = y,
		.width = width,
		.height = height,
		.flags = flags | ODYSSEY_XFER_FLAG_FRAGMENT,
		.raster_z = raster_z,
	};

	if (drmIoctl(fd, DRM_IOCTL_ODYSSEY_XFER, &xf))
		return -errno;
	host->last_fence = xf.fence;
	return 0;
}

/* texture DMA: storage tex_format of the level at level_offset (16-byte units) */
int ody_xfer_tex(int fd, uint32_t direction, uint32_t format, uint32_t board_handle,
		 struct ody_bo *host, uint64_t host_offset, uint32_t host_pitch, uint32_t x,
		 uint32_t y, uint32_t width, uint32_t height, uint32_t flags, uint32_t tex_format,
		 uint32_t level_offset, uint32_t level_pitch16, uint64_t *fence)
{
	struct drm_odyssey_xfer xf = {
		.direction = direction,
		.format = format,
		.board_handle = board_handle,
		.host_handle = host->handle,
		.host_offset = host_offset,
		.host_pitch = host_pitch,
		.x = x,
		.y = y,
		.width = width,
		.height = height,
		.flags = flags,
		.tex_format = tex_format,
		.level_offset = level_offset,
		.level_pitch16 = level_pitch16,
	};

	if (drmIoctl(fd, DRM_IOCTL_ODYSSEY_XFER, &xf))
		return -errno;
	host->last_fence = xf.fence;
	if (fence)
		*fence = xf.fence;
	return 0;
}
