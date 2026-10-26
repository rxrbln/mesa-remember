/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

/**
 * \file ffb_bo.h
 * Views of the frame buffer planes, the buffer objects of the ffb kernel
 * driver.  They are created by the X server and opened by GEM name.
 */

#ifndef FFB_BO_H
#define FFB_BO_H

#include <stdint.h>
#include <stdbool.h>
#include "util/hash_table.h"
#include "util/simple_mtx.h"

struct ffb_bo_manager {
   int fd;
   simple_mtx_t lock;
   struct hash_table *names;	/* flink name -> struct ffb_bo */
};

struct ffb_bo {
   struct ffb_bo_manager *bom;
   int refcount;
   uint32_t handle;
   uint32_t name;

   /* Last geometry from the kernel, see ffb_bo_query */
   uint32_t plane;
   int32_t x, y;
   uint32_t width, height;
   uint32_t seq;
};

bool ffb_bo_manager_init(struct ffb_bo_manager *bom, int fd);
void ffb_bo_manager_fini(struct ffb_bo_manager *bom);

struct ffb_bo *ffb_bo_open_name(struct ffb_bo_manager *bom, uint32_t name);
void ffb_bo_ref(struct ffb_bo *bo);
void ffb_bo_unref(struct ffb_bo *bo);
int ffb_bo_query(struct ffb_bo *bo);
int ffb_bo_pixels(struct ffb_bo *bo, uint32_t op, uint32_t flags, int x, int y,
                  unsigned width, unsigned height, void *data,
                  unsigned stride);

static inline void
ffb_bo_reference(struct ffb_bo **dst, struct ffb_bo *src)
{
   if (src)
      ffb_bo_ref(src);
   if (*dst)
      ffb_bo_unref(*dst);
   *dst = src;
}

#endif
