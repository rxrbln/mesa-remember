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
 * \file i810_cmdbuf.h
 * Packet stream accumulation and submission.
 */

#ifndef I810_CMDBUF_H
#define I810_CMDBUF_H

#include <stdint.h>
#include <stdbool.h>
#include "drm-uapi/i810_drm.h"
#include "i810_bo.h"

/* Soft limit of one submission, the stream itself grows on demand */
#define I810_CMDBUF_FLUSH_DWORDS	(256 * 1024 / 4)

struct i810_cmdbuf {
   uint32_t *buf;
   unsigned used;		/* dwords */
   unsigned size;		/* dwords */

   struct drm_i810_submit_bo *bo_list;
   struct i810_bo **bos;
   unsigned nr_bos;
   unsigned max_bos;
   uint64_t bo_size;		/* aperture space of the listed buffers */
};

void i810_cmdbuf_init(struct i810_cmdbuf *cb);
void i810_cmdbuf_fini(struct i810_cmdbuf *cb);
uint32_t *i810_cmdbuf_packet(struct i810_cmdbuf *cb, unsigned type,
                             unsigned ndw);
int i810_cmdbuf_add_bo(struct i810_cmdbuf *cb, struct i810_bo *bo,
                       uint32_t flags);
bool i810_cmdbuf_references(const struct i810_cmdbuf *cb,
                            const struct i810_bo *bo);
uint64_t i810_cmdbuf_extra_size(const struct i810_cmdbuf *cb,
                                struct i810_bo *const *bos, unsigned n);
int i810_cmdbuf_submit(struct i810_cmdbuf *cb, int fd);

#endif
