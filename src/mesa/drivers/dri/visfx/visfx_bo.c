// SPDX-License-Identifier: MIT
/*
 * HP VISUALIZE-FX5/FX10 GEM objects: SYSTEM objects (shmem, CPU mapped
 * through MODE_MAP_DUMB, host side of DRM_VISFX_XFER) and CARD surfaces
 * in card memory, addressed by their buffer map descriptor only
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <xf86drm.h>

#include "drm-uapi/drm.h"
#include "drm-uapi/drm_mode.h"
#include "drm-uapi/visfx_drm.h"
#include "visfx_bo.h"

/* GEM fake offsets of a 64 bit kernel need a 64 bit off_t (meson's _FILE_OFFSET_BITS=64) */
_Static_assert(sizeof(off_t) == sizeof(uint64_t), "visfx needs a 64 bit off_t for mmap");

static void visfx_gem_close(int fd, uint32_t handle)
{
	struct drm_gem_close cl = { .handle = handle };

	drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &cl);
}

static struct visfx_bo *visfx_bo_wrap(int fd, uint32_t handle, uint32_t name)
{
	struct drm_visfx_gem_info gi = { .handle = handle };
	struct visfx_bo *bo;

	if (drmIoctl(fd, DRM_IOCTL_VISFX_GEM_INFO, &gi))
		goto fail;
	bo = calloc(1, sizeof(*bo));
	if (!bo)
		goto fail;
	bo->fd = fd;
	bo->handle = handle;
	bo->name = name;
	bo->domain = gi.domain;
	bo->size = gi.size;
	bo->bmap = gi.bmap;
	bo->fmt = gi.fmt;
	bo->refcount = 1;
	return bo;
fail:
	visfx_gem_close(fd, handle);
	return NULL;
}

struct visfx_bo *visfx_bo_create_system(int fd, uint64_t size)
{
	struct drm_visfx_gem_create gc = {
		.domain = VISFX_GEM_SYSTEM,
		.size = size,
	};

	if (drmIoctl(fd, DRM_IOCTL_VISFX_GEM_CREATE, &gc))
		return NULL;
	return visfx_bo_wrap(fd, gc.handle, 0);
}

/* cpp: bytes per texel of VISFX_SURF_TEXTURE levels, else 0; NULL while the kernel has no
 * layout or card memory for the kind */
struct visfx_bo *visfx_bo_create_card(int fd, uint32_t kind, uint32_t width, uint32_t height,
				      uint32_t cpp)
{
	struct drm_visfx_gem_create gc = {
		.domain = VISFX_GEM_CARD,
		.kind = kind,
		.width = width,
		.height = height,
		.cpp = cpp,
	};
	struct visfx_bo *bo;

	if (drmIoctl(fd, DRM_IOCTL_VISFX_GEM_CREATE, &gc))
		return NULL;
	bo = visfx_bo_wrap(fd, gc.handle, 0);
	if (bo) {
		bo->width = width;
		bo->height = height;
	}
	return bo;
}

/* a 3D texture level of depth slices, two side by side per band (kernel layout, inferred) */
struct visfx_bo *visfx_bo_create_card3d(int fd, uint32_t width, uint32_t height, uint32_t depth,
					uint32_t cpp)
{
	struct drm_visfx_gem_create gc = {
		.domain = VISFX_GEM_CARD,
		.kind = VISFX_SURF_TEXTURE3D,
		.width = width,
		.height = height,
		.cpp = cpp,
		.depth = depth,
	};
	struct visfx_bo *bo;

	if (drmIoctl(fd, DRM_IOCTL_VISFX_GEM_CREATE, &gc))
		return NULL;
	bo = visfx_bo_wrap(fd, gc.handle, 0);
	if (bo) {
		bo->width = width;
		bo->height = height;
		bo->depth = depth;
	}
	return bo;
}

/* DRI2 buffers of the X server */
struct visfx_bo *visfx_bo_open_name(int fd, uint32_t name)
{
	struct drm_gem_open op = { .name = name };

	if (drmIoctl(fd, DRM_IOCTL_GEM_OPEN, &op)) {
		fprintf(stderr, "visfx: GEM_OPEN of name %u failed: %s\n", name, strerror(errno));
		return NULL;
	}
	return visfx_bo_wrap(fd, op.handle, name);
}

void *visfx_bo_map(struct visfx_bo *bo)
{
	struct drm_mode_map_dumb md = { .handle = bo->handle };
	void *map;

	if (bo->map)
		return bo->map;
	if (bo->domain != VISFX_GEM_SYSTEM)
		return NULL;
	if (drmIoctl(bo->fd, DRM_IOCTL_MODE_MAP_DUMB, &md))
		return NULL;
	map = mmap(NULL, bo->size, PROT_READ | PROT_WRITE, MAP_SHARED, bo->fd, md.offset);
	if (map == MAP_FAILED)
		return NULL;
	bo->map = map;
	return map;
}

static void visfx_bo_destroy(struct visfx_bo *bo)
{
	if (bo->map)
		munmap(bo->map, bo->size);
	visfx_gem_close(bo->fd, bo->handle);
	free(bo);
}

void visfx_bo_reference(struct visfx_bo **dst, struct visfx_bo *src)
{
	if (src)
		src->refcount++;
	if (*dst && --(*dst)->refcount == 0)
		visfx_bo_destroy(*dst);
	*dst = src;
}

int visfx_getparam(int fd, uint32_t param, uint64_t *value)
{
	struct drm_visfx_getparam gp = { .param = param };

	if (drmIoctl(fd, DRM_IOCTL_VISFX_GETPARAM, &gp))
		return -errno;
	*value = gp.value;
	return 0;
}

int visfx_wait_idle(int fd)
{
	return drmIoctl(fd, DRM_IOCTL_VISFX_WAIT_IDLE, NULL) ? -errno : 0;
}

/* result registers once the stream is drained and idle, at most VISFX_READ_REGS_MAX */
int visfx_read_regs(int fd, const uint32_t *regs, uint32_t *values, unsigned count)
{
	struct drm_visfx_read_regs rr = {
		.regs = (uintptr_t)regs,
		.values = (uintptr_t)values,
		.count = count,
	};

	if (!count || count > VISFX_READ_REGS_MAX)
		return -EINVAL;
	return drmIoctl(fd, DRM_IOCTL_VISFX_READ_REGS, &rr) ? -errno : 0;
}

/* card NULL: the visible screen; host rows are 32 bpp 0x00RRGGBB words, card row y first */
int visfx_xfer(int fd, uint32_t direction, const struct visfx_bo *card, const struct visfx_bo *host,
	       uint64_t host_offset, uint32_t host_pitch, unsigned x, unsigned y, unsigned w,
	       unsigned h)
{
	struct drm_visfx_xfer xf = {
		.direction = direction,
		.card_handle = card ? card->handle : 0,
		.host_handle = host->handle,
		.host_pitch = host_pitch,
		.host_offset = host_offset,
		.x = x,
		.y = y,
		.width = w,
		.height = h,
	};

	if (!w || !h)
		return 0;
	if (x > 0xffff || y > 0xffff || w > 0xffff || h > 0xffff)
		return -EINVAL;
	return drmIoctl(fd, DRM_IOCTL_VISFX_XFER, &xf) ? -errno : 0;
}
