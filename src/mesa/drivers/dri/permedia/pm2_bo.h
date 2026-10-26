/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * on the rights to use, copy, modify, merge, publish, distribute, sub
 * license, and/or sell copies of the Software, and to permit persons to whom
 * the Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

/**
 * \file pm2_bo.h
 * GEM buffer objects of the glint kernel driver (Permedia 2).
 */

#ifndef PM2_BO_H
#define PM2_BO_H

#include <stdint.h>
#include <stdbool.h>
#include "util/hash_table.h"
#include "util/simple_mtx.h"

struct pm2_bo_manager {
   int fd;
   simple_mtx_t lock;
   struct hash_table *names;	/* flink name -> struct pm2_bo */
};

struct pm2_bo {
   struct pm2_bo_manager *bom;
   int refcount;
   uint32_t handle;
   uint32_t name;		/* flink name, 0 for local objects */
   uint64_t size;
   uint32_t domain;		/* GLINT_GEM_DOMAIN_VRAM */
   void *map;
};

bool pm2_bo_manager_init(struct pm2_bo_manager *bom, int fd);
void pm2_bo_manager_fini(struct pm2_bo_manager *bom);

struct pm2_bo *pm2_bo_create(struct pm2_bo_manager *bom, uint64_t size,
                             uint32_t domain);
struct pm2_bo *pm2_bo_open_name(struct pm2_bo_manager *bom, uint32_t name);
void pm2_bo_ref(struct pm2_bo *bo);
void pm2_bo_unref(struct pm2_bo *bo);
void *pm2_bo_map(struct pm2_bo *bo);
int pm2_bo_wait(struct pm2_bo *bo, uint32_t flags);
bool pm2_bo_busy(struct pm2_bo *bo);

static inline void
pm2_bo_reference(struct pm2_bo **dst, struct pm2_bo *src)
{
   if (src)
      pm2_bo_ref(src);
   if (*dst)
      pm2_bo_unref(*dst);
   *dst = src;
}

#endif
