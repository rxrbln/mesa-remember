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
 * \file gamma_cmdbuf.h
 * Packet stream accumulation and submission.
 */

#ifndef GAMMA_CMDBUF_H
#define GAMMA_CMDBUF_H

#include <stdint.h>
#include <stdbool.h>
#include "drm-uapi/glint_drm.h"
#include "gamma_bo.h"

/* Soft limit of one submission, the stream itself grows on demand */
#define GAMMA_CMDBUF_FLUSH_DWORDS	(256 * 1024 / 4)

struct gamma_cmdbuf {
   uint32_t *buf;
   unsigned used;		/* dwords */
   unsigned size;		/* dwords */
   unsigned regs_hdr;		/* header of the open REGS packet, ~0 if none */

   struct drm_glint_submit_bo *bo_list;
   struct gamma_bo **bos;
   unsigned nr_bos;
   unsigned max_bos;
   uint64_t fb_size;		/* sizes of the referenced FB buffers */
};

void gamma_cmdbuf_init(struct gamma_cmdbuf *cb);
void gamma_cmdbuf_fini(struct gamma_cmdbuf *cb);
uint32_t *gamma_cmdbuf_packet(struct gamma_cmdbuf *cb, unsigned type,
                              unsigned ndw);
uint32_t *gamma_cmdbuf_regs_begin(struct gamma_cmdbuf *cb, unsigned max_ndw);
void gamma_cmdbuf_regs_end(struct gamma_cmdbuf *cb, const uint32_t *end);
int gamma_cmdbuf_add_bo(struct gamma_cmdbuf *cb, struct gamma_bo *bo,
                        uint32_t flags);
bool gamma_cmdbuf_references(const struct gamma_cmdbuf *cb,
                             const struct gamma_bo *bo);
int gamma_cmdbuf_submit(struct gamma_cmdbuf *cb, int fd);

/* Single register write in a REGS packet */
static inline uint32_t *
gamma_out(uint32_t *p, unsigned tag, uint32_t value)
{
   p[0] = GLINT_CMD_HOLD(tag, 1);
   p[1] = value;
   return p + 2;
}

#endif
