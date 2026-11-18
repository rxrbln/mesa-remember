/* SPDX-License-Identifier: MIT */
/*
 * GEM buffer objects for the DEC TGA / TGA2 classic DRI driver, over the
 * tga render-only DRM (drm/tga).
 *
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#ifndef TGA_BO_H
#define TGA_BO_H

#include <stdint.h>
#include <stdbool.h>
#include "util/hash_table.h"
#include "util/simple_mtx.h"

struct tga_bo_manager {
	int fd;
	simple_mtx_t lock;
	struct hash_table *names;	/* flink name -> struct tga_bo */
};

struct tga_bo {
	struct tga_bo_manager *bom;
	int refcount;
	uint32_t handle;
	uint32_t name;			/* flink name, 0 for local objects */
	uint64_t size;
	void *map;
};

bool tga_bo_manager_init(struct tga_bo_manager *bom, int fd);
void tga_bo_manager_fini(struct tga_bo_manager *bom);

struct tga_bo *tga_bo_create(struct tga_bo_manager *bom,
				     uint64_t size, uint32_t domain);
struct tga_bo *tga_bo_open_name(struct tga_bo_manager *bom,
					uint32_t name);
void tga_bo_ref(struct tga_bo *bo);
void tga_bo_unref(struct tga_bo *bo);
void *tga_bo_map(struct tga_bo *bo);
int tga_bo_wait(struct tga_bo *bo, uint32_t flags);
bool tga_bo_busy(struct tga_bo *bo);

static inline void
tga_bo_reference(struct tga_bo **dst, struct tga_bo *src)
{
	if (src)
		tga_bo_ref(src);
	if (*dst)
		tga_bo_unref(*dst);
	*dst = src;
}

#endif
