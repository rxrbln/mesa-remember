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
 * \file myst_bo.h
 * GEM buffer objects of the mga DRI2 kernel interface (Mystique).
 */

#ifndef MYST_BO_H
#define MYST_BO_H

#include <stdint.h>
#include <stdbool.h>
#include "util/hash_table.h"
#include "util/simple_mtx.h"

struct myst_bo_manager {
   int fd;
   simple_mtx_t lock;
   struct hash_table *names;	/* flink name -> struct myst_bo */
};

struct myst_bo {
   struct myst_bo_manager *bom;
   int refcount;
   uint32_t handle;
   uint32_t name;		/* flink name, 0 for local objects */
   uint64_t size;
   void *map;
};

bool myst_bo_manager_init(struct myst_bo_manager *bom, int fd);
void myst_bo_manager_fini(struct myst_bo_manager *bom);

struct myst_bo *myst_bo_create(struct myst_bo_manager *bom, uint64_t size,
                             uint32_t domain);
struct myst_bo *myst_bo_open_name(struct myst_bo_manager *bom, uint32_t name);
void myst_bo_ref(struct myst_bo *bo);
void myst_bo_unref(struct myst_bo *bo);
void *myst_bo_map(struct myst_bo *bo);
int myst_bo_wait(struct myst_bo *bo, uint32_t flags);
bool myst_bo_busy(struct myst_bo *bo);

static inline void
myst_bo_reference(struct myst_bo **dst, struct myst_bo *src)
{
   if (src)
      myst_bo_ref(src);
   if (*dst)
      myst_bo_unref(*dst);
   *dst = src;
}

#endif
