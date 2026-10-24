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
 * \file s3v_cmdbuf.h
 * Packet stream accumulation and submission.
 */

#ifndef S3V_CMDBUF_H
#define S3V_CMDBUF_H

#include <stdint.h>
#include <stdbool.h>
#include "drm-uapi/s3virge_drm.h"
#include "s3v_bo.h"

/* Soft limit of one submission, the stream itself grows on demand */
#define S3V_CMDBUF_FLUSH_DWORDS	(256 * 1024 / 4)

struct s3v_cmdbuf {
   uint32_t *buf;
   unsigned used;		/* dwords */
   unsigned size;		/* dwords */

   struct drm_s3virge_submit_bo *bo_list;
   struct s3v_bo **bos;
   unsigned nr_bos;
   unsigned max_bos;
   uint64_t bo_size;		/* video memory referenced by the batch */
};

void s3v_cmdbuf_init(struct s3v_cmdbuf *cb);
void s3v_cmdbuf_fini(struct s3v_cmdbuf *cb);
uint32_t *s3v_cmdbuf_packet(struct s3v_cmdbuf *cb, unsigned type,
                            unsigned ndw);
int s3v_cmdbuf_add_bo(struct s3v_cmdbuf *cb, struct s3v_bo *bo,
                      uint32_t flags);
bool s3v_cmdbuf_references(const struct s3v_cmdbuf *cb,
                           const struct s3v_bo *bo);
uint64_t s3v_cmdbuf_extra_size(const struct s3v_cmdbuf *cb,
                               struct s3v_bo *const *bos, unsigned n);
int s3v_cmdbuf_submit(struct s3v_cmdbuf *cb, int fd);

#endif
