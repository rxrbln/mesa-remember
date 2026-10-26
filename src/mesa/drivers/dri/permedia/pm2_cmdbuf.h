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
 * \file pm2_cmdbuf.h
 * Packet stream accumulation and submission.
 */

#ifndef PM2_CMDBUF_H
#define PM2_CMDBUF_H

#include <stdint.h>
#include <stdbool.h>
#include "drm-uapi/glint_drm.h"
#include "pm2_bo.h"

/* Soft limit of one submission, the stream itself grows on demand */
#define PM2_CMDBUF_FLUSH_DWORDS	(256 * 1024 / 4)
#define PM2_PKT_MAX_NDW	0xffff

struct pm2_cmdbuf {
   uint32_t *buf;
   unsigned used;		/* dwords */
   unsigned size;		/* dwords */
   unsigned regs_hdr;		/* header of the open REGS packet, ~0 if none */

   struct drm_glint_submit_bo *bo_list;
   struct pm2_bo **bos;
   unsigned nr_bos;
   unsigned max_bos;
   uint64_t fb_size;		/* sizes of the referenced buffers */
};

void pm2_cmdbuf_init(struct pm2_cmdbuf *cb);
void pm2_cmdbuf_fini(struct pm2_cmdbuf *cb);
uint32_t *pm2_cmdbuf_packet(struct pm2_cmdbuf *cb, unsigned type,
                              unsigned ndw);
uint32_t *pm2_cmdbuf_regs_begin(struct pm2_cmdbuf *cb, unsigned max_ndw);
void pm2_cmdbuf_regs_end(struct pm2_cmdbuf *cb, const uint32_t *end);
int pm2_cmdbuf_add_bo(struct pm2_cmdbuf *cb, struct pm2_bo *bo,
                        uint32_t flags);
bool pm2_cmdbuf_references(const struct pm2_cmdbuf *cb,
                             const struct pm2_bo *bo);
int pm2_cmdbuf_submit(struct pm2_cmdbuf *cb, int fd);

/* Single register write in a REGS packet */
static inline uint32_t *
pm2_out(uint32_t *p, unsigned tag, uint32_t value)
{
   p[0] = GLINT_CMD_HOLD(tag, 1);
   p[1] = value;
   return p + 2;
}

#endif
