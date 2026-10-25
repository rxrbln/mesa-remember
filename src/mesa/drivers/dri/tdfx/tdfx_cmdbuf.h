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
 * \file tdfx_cmdbuf.h
 * Command stream accumulation and submission.
 */

#ifndef TDFX_CMDBUF_H
#define TDFX_CMDBUF_H

#include <stdint.h>
#include <stdbool.h>
#include "drm-uapi/tdfx_drm.h"
#include "tdfx_bo.h"

struct tdfx_cmdbuf {
   uint32_t *buf;
   unsigned used;		/* dwords */
   unsigned size;		/* dwords */
   unsigned limit;		/* dwords of one submission */
   int hw_pkt;			/* header index of the open TDFX_PKT_HW, or -1 */

   struct drm_tdfx_reloc *relocs;
   unsigned nr_relocs;
   unsigned max_relocs;

   struct drm_tdfx_submit_bo *bo_list;
   struct tdfx_bo **bos;
   unsigned nr_bos;
   unsigned max_bos;
   uint64_t bo_size;		/* sum of the referenced buffer sizes */
};

void tdfx_cmdbuf_init(struct tdfx_cmdbuf *cb, unsigned max_bytes);
void tdfx_cmdbuf_fini(struct tdfx_cmdbuf *cb);
bool tdfx_cmdbuf_reserve(struct tdfx_cmdbuf *cb, unsigned ndw);
uint32_t *tdfx_cmdbuf_packet(struct tdfx_cmdbuf *cb, unsigned type,
                             unsigned ndw);
uint32_t *tdfx_cmdbuf_hw(struct tdfx_cmdbuf *cb, unsigned ndw);
int tdfx_cmdbuf_add_bo(struct tdfx_cmdbuf *cb, struct tdfx_bo *bo,
                       uint32_t flags);
bool tdfx_cmdbuf_reloc(struct tdfx_cmdbuf *cb, const uint32_t *dw,
                       struct tdfx_bo *bo, uint32_t flags);
bool tdfx_cmdbuf_references(const struct tdfx_cmdbuf *cb,
                            const struct tdfx_bo *bo);
uint64_t tdfx_cmdbuf_extra_size(const struct tdfx_cmdbuf *cb,
                                struct tdfx_bo *const *bos, unsigned n);
int tdfx_cmdbuf_submit(struct tdfx_cmdbuf *cb, int fd);

#endif
