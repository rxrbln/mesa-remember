/* SPDX-License-Identifier: MIT */
/*
 * wildcat2 buffer objects: GEM buffers in the frame buffer aperture
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#ifndef WILDCAT2_BO_H
#define WILDCAT2_BO_H

#include <stdint.h>

struct wc2_bo {
	int fd;
	uint32_t handle;
	uint64_t size;
	uint64_t bus;		/* address for the engine and the display */
	uint64_t mmap_offset;
	void *map;
	int refcount;
};

struct wc2_bo *wc2_bo_create(int fd, uint64_t size);
void *wc2_bo_map(struct wc2_bo *bo);
void wc2_bo_reference(struct wc2_bo **dst, struct wc2_bo *src);

#endif
