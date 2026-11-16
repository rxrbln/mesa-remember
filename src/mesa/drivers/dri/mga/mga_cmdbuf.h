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
 * \file mga_cmdbuf.h
 * Packet stream accumulation and submission.
 */

#ifndef MGA_CMDBUF_H
#define MGA_CMDBUF_H

#include <stdint.h>
#include <stdbool.h>
#include "drm-uapi/mga_drm.h"
#include "mga_bo.h"

/* Soft limit of one submission, the stream itself grows on demand */
#define MGA_CMDBUF_FLUSH_DWORDS	(256 * 1024 / 4)

struct mga_cmdbuf {
   uint32_t *buf;
   unsigned used;		/* dwords */
   unsigned size;		/* dwords */

   struct drm_mga_submit_bo *bo_list;
   struct mga_bo **bos;
   bool *bo_tex;		/* only used as texture, may live in AGP */
   unsigned nr_bos;
   unsigned max_bos;
   uint64_t rt_size;		/* sizes of buffers needing video memory */
   uint64_t tex_size;		/* sizes of texture only buffers */
};

void mga_cmdbuf_init(struct mga_cmdbuf *cb);
void mga_cmdbuf_fini(struct mga_cmdbuf *cb);
uint32_t *mga_cmdbuf_packet(struct mga_cmdbuf *cb, unsigned type,
                            unsigned ndw);
int mga_cmdbuf_add_bo(struct mga_cmdbuf *cb, struct mga_bo *bo,
                      uint32_t flags, bool texture);
int mga_cmdbuf_add_vertex_bo(struct mga_cmdbuf *cb, struct mga_bo *bo);
bool mga_cmdbuf_references(const struct mga_cmdbuf *cb,
                           const struct mga_bo *bo);
void mga_cmdbuf_extra_size(const struct mga_cmdbuf *cb,
                           struct mga_bo *const *bos, const bool *texture,
                           unsigned n, uint64_t *rt, uint64_t *tex);
int mga_cmdbuf_submit(struct mga_cmdbuf *cb, int fd);

#endif
