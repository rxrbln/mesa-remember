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
 * \file mga_bo.h
 * GEM buffer objects of the MGA DRI2 kernel interface.
 */

#ifndef MGA_BO_H
#define MGA_BO_H

#include <stdint.h>
#include <stdbool.h>
#include "util/hash_table.h"
#include "util/simple_mtx.h"

struct mga_bo_manager {
   int fd;
   simple_mtx_t lock;
   struct hash_table *names;	/* flink name -> struct mga_bo */
};

struct mga_bo {
   struct mga_bo_manager *bom;
   int refcount;
   uint32_t handle;
   uint32_t name;		/* flink name, 0 for local objects */
   uint64_t size;
   void *map;
};

bool mga_bo_manager_init(struct mga_bo_manager *bom, int fd);
void mga_bo_manager_fini(struct mga_bo_manager *bom);

struct mga_bo *mga_bo_create(struct mga_bo_manager *bom, uint64_t size,
                             uint32_t domain);
struct mga_bo *mga_bo_create_quiet(struct mga_bo_manager *bom, uint64_t size,
                                   uint32_t domain);
struct mga_bo *mga_bo_open_name(struct mga_bo_manager *bom, uint32_t name);
void mga_bo_ref(struct mga_bo *bo);
void mga_bo_unref(struct mga_bo *bo);
void *mga_bo_map(struct mga_bo *bo);
int mga_bo_wait(struct mga_bo *bo, uint32_t flags);
bool mga_bo_busy(struct mga_bo *bo);

static inline void
mga_bo_reference(struct mga_bo **dst, struct mga_bo *src)
{
   if (src)
      mga_bo_ref(src);
   if (*dst)
      mga_bo_unref(*dst);
   *dst = src;
}

#endif
