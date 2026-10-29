/* SPDX-License-Identifier: MIT */
/*
 * GEM buffer objects for the Trident 3DImage classic DRI driver, over the
 * trident render-only DRM (drm/trident).
 *
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#ifndef TRIDENT_BO_H
#define TRIDENT_BO_H

#include <stdint.h>
#include <stdbool.h>
#include "util/hash_table.h"
#include "util/simple_mtx.h"

struct trident_bo_manager {
	int fd;
	simple_mtx_t lock;
	struct hash_table *names;	/* flink name -> struct trident_bo */
};

struct trident_bo {
	struct trident_bo_manager *bom;
	int refcount;
	uint32_t handle;
	uint32_t name;			/* flink name, 0 for local objects */
	uint64_t size;
	void *map;
};

bool trident_bo_manager_init(struct trident_bo_manager *bom, int fd);
void trident_bo_manager_fini(struct trident_bo_manager *bom);

struct trident_bo *trident_bo_create(struct trident_bo_manager *bom,
				     uint64_t size, uint32_t domain);
struct trident_bo *trident_bo_open_name(struct trident_bo_manager *bom,
					uint32_t name);
void trident_bo_ref(struct trident_bo *bo);
void trident_bo_unref(struct trident_bo *bo);
void *trident_bo_map(struct trident_bo *bo);
int trident_bo_wait(struct trident_bo *bo, uint32_t flags);
bool trident_bo_busy(struct trident_bo *bo);

static inline void
trident_bo_reference(struct trident_bo **dst, struct trident_bo *src)
{
	if (src)
		trident_bo_ref(src);
	if (*dst)
		trident_bo_unref(*dst);
	*dst = src;
}

#endif
