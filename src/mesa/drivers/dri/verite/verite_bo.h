/*
 * Copyright 2026 René Rebe <rene@exactco.de>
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
 * \file verite_bo.h
 * GEM buffer objects of the verite DRI2 kernel interface.
 */

#ifndef VERITE_BO_H
#define VERITE_BO_H

#include <stdint.h>
#include <stdbool.h>
#include "util/hash_table.h"
#include "util/simple_mtx.h"

struct verite_bo_manager {
   int fd;
   simple_mtx_t lock;
   struct hash_table *names;	/* flink name -> struct verite_bo */
};

struct verite_bo {
   struct verite_bo_manager *bom;
   int refcount;
   uint32_t handle;
   uint32_t name;		/* flink name, 0 for local objects */
   uint64_t size;
   void *map;
   bool pinned;		/* the screen reservation, always in video memory */
};

bool verite_bo_manager_init(struct verite_bo_manager *bom, int fd);
void verite_bo_manager_fini(struct verite_bo_manager *bom);

struct verite_bo *verite_bo_create(struct verite_bo_manager *bom, uint64_t size,
                             uint32_t domain);
struct verite_bo *verite_bo_open_name(struct verite_bo_manager *bom, uint32_t name);
void verite_bo_ref(struct verite_bo *bo);
void verite_bo_unref(struct verite_bo *bo);
void *verite_bo_map(struct verite_bo *bo);
int verite_bo_wait(struct verite_bo *bo, uint32_t flags);
bool verite_bo_busy(struct verite_bo *bo);

static inline void
verite_bo_reference(struct verite_bo **dst, struct verite_bo *src)
{
   if (src)
      verite_bo_ref(src);
   if (*dst)
      verite_bo_unref(*dst);
   *dst = src;
}

#endif
