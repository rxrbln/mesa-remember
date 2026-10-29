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
 * \file lg_cmdbuf.h
 * Packet stream accumulation and submission.
 */

#ifndef LG_CMDBUF_H
#define LG_CMDBUF_H

#include <stdint.h>
#include <stdbool.h>
#include "util/macros.h"
#include "drm-uapi/laguna_drm.h"
#include "lg_bo.h"

/* Soft limit of one submission, the stream itself grows on demand */
#define LG_CMDBUF_FLUSH_DWORDS	(256 * 1024 / 4)

struct lg_cmdbuf {
   uint32_t *buf;
   unsigned used;		/* dwords */
   unsigned size;		/* dwords */

   struct drm_laguna_submit_bo *bo_list;
   struct lg_bo **bos;
   unsigned nr_bos;
   unsigned max_bos;
   uint64_t bo_size;		/* video memory referenced by the batch */
   uint64_t gtt_size;		/* AGP memory referenced by the batch */
};

void lg_cmdbuf_init(struct lg_cmdbuf *cb);
void lg_cmdbuf_fini(struct lg_cmdbuf *cb);
uint32_t *lg_cmdbuf_packet(struct lg_cmdbuf *cb, unsigned type,
                            unsigned ndw);
int lg_cmdbuf_add_bo(struct lg_cmdbuf *cb, struct lg_bo *bo,
                      uint32_t flags);
bool lg_cmdbuf_references(const struct lg_cmdbuf *cb,
                           const struct lg_bo *bo);
uint64_t lg_cmdbuf_extra_size(const struct lg_cmdbuf *cb,
                               struct lg_bo *const *bos, unsigned n,
                               bool gtt);
int lg_cmdbuf_submit(struct lg_cmdbuf *cb, int fd);
bool lg_trace_enabled(void);
void lg_trace(const char *fmt, ...) PRINTFLIKE(1, 2);

#endif
