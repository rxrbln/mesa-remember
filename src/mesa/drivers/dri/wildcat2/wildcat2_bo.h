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
	uint64_t map_delta;	/* the buffer starts this far into the mapping */
	void *map;
	int refcount;
	uint32_t region;	/* WILDCAT2_GEM_SCREEN_A/B, _DEPTH or 0 */
	struct wc2_bo **slot;	/* cleared when the object goes away */
};

struct wc2_bo *wc2_bo_create(int fd, uint64_t size);
struct wc2_bo *wc2_bo_create_region(int fd, uint32_t region);
struct wc2_bo *wc2_bo_open(int fd, uint32_t name);
void *wc2_bo_map(struct wc2_bo *bo);
void wc2_bo_reference(struct wc2_bo **dst, struct wc2_bo *src);

#endif
