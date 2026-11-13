/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file lynx3d_bo.h
 * GEM buffer objects of the lynx3d kernel driver.
 */

#ifndef LYNX3D_BO_H
#define LYNX3D_BO_H

#include <stdint.h>
#include <stdbool.h>
#include "util/hash_table.h"
#include "util/simple_mtx.h"

struct lynx3d_bo_manager {
   int fd;
   simple_mtx_t lock;
   struct hash_table *names;	/* flink name -> struct lynx3d_bo */
};

struct lynx3d_bo {
   struct lynx3d_bo_manager *bom;
   int refcount;
   uint32_t handle;
   uint32_t name;		/* flink name, 0 for local objects */
   uint64_t size;
   void *map;
};

bool lynx3d_bo_manager_init(struct lynx3d_bo_manager *bom, int fd);
void lynx3d_bo_manager_fini(struct lynx3d_bo_manager *bom);

struct lynx3d_bo *lynx3d_bo_create(struct lynx3d_bo_manager *bom, uint64_t size,
                             uint32_t domain);
struct lynx3d_bo *lynx3d_bo_open_name(struct lynx3d_bo_manager *bom, uint32_t name);
void lynx3d_bo_ref(struct lynx3d_bo *bo);
void lynx3d_bo_unref(struct lynx3d_bo *bo);
void *lynx3d_bo_map(struct lynx3d_bo *bo);
int lynx3d_bo_wait(struct lynx3d_bo *bo, uint32_t flags);
bool lynx3d_bo_busy(struct lynx3d_bo *bo);

static inline void
lynx3d_bo_reference(struct lynx3d_bo **dst, struct lynx3d_bo *src)
{
   if (src)
      lynx3d_bo_ref(src);
   if (*dst)
      lynx3d_bo_unref(*dst);
   *dst = src;
}

#endif
