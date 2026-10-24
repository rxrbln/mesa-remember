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
 * \file gamma_bo.h
 * GEM buffer objects of the GLINT DRI2 kernel interface.
 */

#ifndef GAMMA_BO_H
#define GAMMA_BO_H

#include <stdint.h>
#include <stdbool.h>
#include "util/hash_table.h"
#include "util/simple_mtx.h"

struct gamma_bo_manager {
   int fd;
   simple_mtx_t lock;
   struct hash_table *names;	/* flink name -> struct gamma_bo */
};

struct gamma_bo {
   struct gamma_bo_manager *bom;
   int refcount;
   uint32_t handle;
   uint32_t name;		/* flink name, 0 for local objects */
   uint64_t size;
   uint32_t domain;		/* GLINT_GEM_DOMAIN_*, FB for opened names */
   void *map;
};

bool gamma_bo_manager_init(struct gamma_bo_manager *bom, int fd);
void gamma_bo_manager_fini(struct gamma_bo_manager *bom);

struct gamma_bo *gamma_bo_create(struct gamma_bo_manager *bom, uint64_t size,
                             uint32_t domain);
struct gamma_bo *gamma_bo_open_name(struct gamma_bo_manager *bom, uint32_t name);
void gamma_bo_ref(struct gamma_bo *bo);
void gamma_bo_unref(struct gamma_bo *bo);
void *gamma_bo_map(struct gamma_bo *bo);
int gamma_bo_wait(struct gamma_bo *bo, uint32_t flags);
bool gamma_bo_busy(struct gamma_bo *bo);

static inline void
gamma_bo_reference(struct gamma_bo **dst, struct gamma_bo *src)
{
   if (src)
      gamma_bo_ref(src);
   if (*dst)
      gamma_bo_unref(*dst);
   *dst = src;
}

#endif
