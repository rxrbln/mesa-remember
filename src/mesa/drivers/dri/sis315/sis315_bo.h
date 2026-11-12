/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_bo.h
 * GEM buffer objects of the sis315 kernel driver.
 */

#ifndef SIS315_BO_H
#define SIS315_BO_H

#include <stdint.h>
#include <stdbool.h>
#include "util/hash_table.h"
#include "util/simple_mtx.h"

struct sis315_bo_manager {
   int fd;
   simple_mtx_t lock;
   struct hash_table *names;	/* flink name -> struct sis315_bo */
};

struct sis315_bo {
   struct sis315_bo_manager *bom;
   int refcount;
   uint32_t handle;
   uint32_t name;		/* flink name, 0 for local objects */
   uint64_t size;
   void *map;
};

bool sis315_bo_manager_init(struct sis315_bo_manager *bom, int fd);
void sis315_bo_manager_fini(struct sis315_bo_manager *bom);

struct sis315_bo *sis315_bo_create(struct sis315_bo_manager *bom, uint64_t size,
                             uint32_t domain);
struct sis315_bo *sis315_bo_open_name(struct sis315_bo_manager *bom, uint32_t name);
void sis315_bo_ref(struct sis315_bo *bo);
void sis315_bo_unref(struct sis315_bo *bo);
void *sis315_bo_map(struct sis315_bo *bo);
int sis315_bo_wait(struct sis315_bo *bo, uint32_t flags);
bool sis315_bo_busy(struct sis315_bo *bo);

static inline void
sis315_bo_reference(struct sis315_bo **dst, struct sis315_bo *src)
{
   if (src)
      sis315_bo_ref(src);
   if (*dst)
      sis315_bo_unref(*dst);
   *dst = src;
}

#endif
