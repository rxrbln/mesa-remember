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
 * \file verite_cmdbuf.h
 * Packet stream accumulation and submission.
 */

#ifndef VERITE_CMDBUF_H
#define VERITE_CMDBUF_H

#include <stdint.h>
#include <stdbool.h>
#include "drm-uapi/verite_drm.h"
#include "verite_bo.h"

/* Soft limit of one submission, the stream itself grows on demand */
#define VERITE_CMDBUF_FLUSH_DWORDS	(256 * 1024 / 4)

struct verite_cmdbuf {
   uint32_t *buf;
   unsigned used;		/* dwords */
   unsigned size;		/* dwords */

   struct drm_verite_submit_bo *bo_list;
   struct verite_bo **bos;
   unsigned nr_bos;
   unsigned max_bos;
   uint64_t vram_size;		/* buffers placed in video memory together */
};

void verite_cmdbuf_init(struct verite_cmdbuf *cb);
void verite_cmdbuf_fini(struct verite_cmdbuf *cb);
uint32_t *verite_cmdbuf_packet(struct verite_cmdbuf *cb, unsigned type,
                               unsigned ndw);
uint32_t *verite_cmdbuf_extend(struct verite_cmdbuf *cb, unsigned hdr,
                             unsigned ndw);
int verite_cmdbuf_add_bo(struct verite_cmdbuf *cb, struct verite_bo *bo,
                         uint32_t flags);
bool verite_cmdbuf_references(const struct verite_cmdbuf *cb,
                              const struct verite_bo *bo);
uint64_t verite_cmdbuf_extra_size(const struct verite_cmdbuf *cb,
                                  struct verite_bo *const *bos, unsigned n);
int verite_cmdbuf_submit(struct verite_cmdbuf *cb, int fd);

#endif
