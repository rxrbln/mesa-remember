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

#ifndef IMPACT_BO_H
#define IMPACT_BO_H

#include <stdbool.h>
#include <stdint.h>

#include "util/hash_table.h"
#include "util/simple_mtx.h"

struct impact_bo_manager {
   int fd;
   simple_mtx_t lock;
   struct hash_table *names;
};

struct impact_bo {
   struct impact_bo_manager *bom;
   int refcount;
   uint32_t handle;
   uint32_t name;
   uint32_t flags;		/* IMPACT_BO_HOST / IMPACT_BO_BOARD */
   uint64_t size;
   void *map;
   uint64_t last_seq;		/* last submission naming the object */
};

bool impact_bo_manager_init(struct impact_bo_manager *bom, int fd);
void impact_bo_manager_fini(struct impact_bo_manager *bom);

struct impact_bo *impact_bo_create_host(struct impact_bo_manager *bom,
                                        uint64_t size);
struct impact_bo *impact_bo_open_name(struct impact_bo_manager *bom,
                                      uint32_t name);
void impact_bo_ref(struct impact_bo *bo);
void impact_bo_unref(struct impact_bo *bo);
void *impact_bo_map(struct impact_bo *bo);
int impact_bo_wait(struct impact_bo *bo, bool nowait);

static inline void
impact_bo_reference(struct impact_bo **dst, struct impact_bo *src)
{
   if (src)
      impact_bo_ref(src);
   impact_bo_unref(*dst);
   *dst = src;
}

#endif
