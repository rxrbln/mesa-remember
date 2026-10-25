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
 * \file r128_cmdbuf.h
 * Packet stream accumulation and submission.
 */

#ifndef R128_CMDBUF_H
#define R128_CMDBUF_H

#include <stdint.h>
#include <stdbool.h>
#include "drm-uapi/r128_drm.h"
#include "r128_bo.h"

/* Soft limit of one submission, the stream itself grows on demand */
#define R128_CMDBUF_FLUSH_DWORDS	(256 * 1024 / 4)

struct r128_cmdbuf {
   uint32_t *buf;
   unsigned used;		/* dwords */
   unsigned size;		/* dwords */

   struct drm_r128_submit_bo *bo_list;
   struct r128_bo **bos;
   bool *bo_tex;		/* only used as texture, may live in the GART */
   unsigned nr_bos;
   unsigned max_bos;
   uint64_t rt_size;		/* sizes of buffers needing video memory */
   uint64_t tex_size;		/* sizes of texture only buffers */
};

void r128_cmdbuf_init(struct r128_cmdbuf *cb);
void r128_cmdbuf_fini(struct r128_cmdbuf *cb);
uint32_t *r128_cmdbuf_packet(struct r128_cmdbuf *cb, unsigned type,
                            unsigned ndw);
int r128_cmdbuf_add_bo(struct r128_cmdbuf *cb, struct r128_bo *bo,
                      uint32_t flags, bool texture);
bool r128_cmdbuf_references(const struct r128_cmdbuf *cb,
                           const struct r128_bo *bo);
uint32_t r128_cmdbuf_bo_flags(const struct r128_cmdbuf *cb,
                             const struct r128_bo *bo);
void r128_cmdbuf_extra_size(const struct r128_cmdbuf *cb,
                           struct r128_bo *const *bos, const bool *texture,
                           unsigned n, uint64_t *rt, uint64_t *tex);
int r128_cmdbuf_submit(struct r128_cmdbuf *cb, int fd);

#endif
