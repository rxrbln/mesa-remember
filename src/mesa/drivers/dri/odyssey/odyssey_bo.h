/* SPDX-License-Identifier: MIT */
/*
 * SGI VPro (Odyssey) GEM objects
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#ifndef ODYSSEY_BO_H
#define ODYSSEY_BO_H

#include <stdbool.h>
#include <stdint.h>

struct ody_bo {
	int fd;
	uint32_t handle;
	uint32_t name;		/* flink name it was opened by, 0 own */
	uint32_t domain;	/* ODYSSEY_GEM_DOMAIN_* */
	uint64_t size;
	uint32_t board_base;	/* BOARD: 16 byte units */
	uint32_t pitch16;	/* BOARD: pitch in 16 pixel units */
	uint32_t width, height;
	uint64_t last_fence;	/* last submission that used it */
	void *map;
	int refcount;
	uint64_t *pool_used;	/* board bytes accounted to this client, released with it */
};

struct ody_bo *ody_bo_create_system(int fd, uint64_t size);
struct ody_bo *ody_bo_create_texture(int fd, uint32_t type, uint32_t width, uint32_t height,
				     uint32_t cpp, uint64_t size);
struct ody_bo *ody_bo_open_name(int fd, uint32_t name);
void *ody_bo_map(struct ody_bo *bo);
void ody_bo_reference(struct ody_bo **dst, struct ody_bo *src);
int ody_bo_wait(struct ody_bo *bo);

int ody_fence_wait(int fd, uint64_t fence);
int ody_xfer(int fd, uint32_t direction, uint32_t format, uint32_t board_handle,
	     struct ody_bo *host, uint64_t host_offset, uint32_t host_pitch,
	     uint32_t x, uint32_t y, uint32_t width, uint32_t height, uint32_t flags,
	     uint64_t *fence);
int ody_xfer_fragment(int fd, uint32_t format, uint32_t board_handle, struct ody_bo *host,
		      uint32_t host_pitch, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
		      uint32_t flags, uint32_t raster_z);
int ody_xfer_tex(int fd, uint32_t direction, uint32_t format, uint32_t board_handle,
		 struct ody_bo *host, uint64_t host_offset, uint32_t host_pitch, uint32_t x,
		 uint32_t y, uint32_t width, uint32_t height, uint32_t flags, uint32_t tex_format,
		 uint32_t level_offset, uint32_t level_pitch16, uint64_t *fence);

#endif
