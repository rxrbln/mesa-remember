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
 * \file ffb_cmdbuf.h
 * FBC register write stream, written to the hardware by the kernel.
 */

#ifndef FFB_CMDBUF_H
#define FFB_CMDBUF_H

#include <stdint.h>
#include <stdbool.h>
#include "drm-uapi/ffb_drm.h"

/* Submit once a primitive starts beyond this, the stream grows on demand */
#define FFB_CMDBUF_FLUSH_DWORDS	(64 * 1024)

#define FFB_CMDBUF_NO_RUN	(~0u)

struct ffb_cmdbuf {
   uint32_t *buf;
   unsigned used;		/* dwords */
   unsigned size;		/* dwords */
   unsigned run;		/* header of the open register run */
   uint32_t next_reg;		/* register continuing the open run */
   bool oom;

   uint32_t *handles;
   unsigned nr_bos;
   unsigned max_bos;
};

void ffb_cmdbuf_init(struct ffb_cmdbuf *cb);
void ffb_cmdbuf_fini(struct ffb_cmdbuf *cb);
bool ffb_cmdbuf_grow(struct ffb_cmdbuf *cb, unsigned ndw);
uint32_t *ffb_cmdbuf_packet(struct ffb_cmdbuf *cb, unsigned type,
                            unsigned ndw);
uint32_t ffb_cmdbuf_add_bo(struct ffb_cmdbuf *cb, uint32_t handle);
int ffb_cmdbuf_submit(struct ffb_cmdbuf *cb, int fd, uint32_t ctx_id);

/* Append a register write, consecutive registers share one header */
static inline void
ffb_cmdbuf_reg(struct ffb_cmdbuf *cb, uint32_t reg, uint32_t val)
{
   if (cb->used + 2 > cb->size && !ffb_cmdbuf_grow(cb, 2))
      return;

   if (cb->run != FFB_CMDBUF_NO_RUN && reg == cb->next_reg &&
       FFB_CMD_COUNT(cb->buf[cb->run]) < 0xffff) {
      cb->buf[cb->run] += 1u << 16;
   } else {
      cb->run = cb->used;
      cb->buf[cb->used++] = FFB_CMD_REGS(reg, 1);
   }
   cb->buf[cb->used++] = val;
   cb->next_reg = reg + 4;
}

#endif
