/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file lynx3d_ioctl.h
 * Submission, stream space for primitives, clears and buffer copies.
 */

#ifndef LYNX3D_IOCTL_H
#define LYNX3D_IOCTL_H

#include "lynx3d_context.h"

void lynx3dFlushCmdBuf(struct lynx3d_context *lmesa);
void lynx3dFlushFrame(struct lynx3d_context *lmesa);
uint32_t *lynx3dReserveSlow(struct lynx3d_context *lmesa, unsigned ndw);
void lynx3dWaitRenderbuffer(struct lynx3d_context *lmesa,
                            struct lynx3d_renderbuffer *rb, GLbitfield mode);
bool lynx3dFill(struct lynx3d_context *lmesa, struct lynx3d_renderbuffer *rb,
                unsigned x, unsigned y, unsigned w, unsigned h, uint32_t value);
void lynx3dInitIoctlFuncs(struct dd_function_table *functions);
uint8_t *lynx3dStagingAlloc(struct lynx3d_context *lmesa, uint32_t size,
                            unsigned *staging, uint32_t *offset);
bool lynx3dUpload(struct lynx3d_context *lmesa, unsigned staging, uint32_t src_offset,
                  struct lynx3d_bo *dst, uint32_t dst_offset, uint32_t size);
void lynx3dStagingFini(struct lynx3d_context *lmesa);

/*
 * Write position for ndw dwords of primitives with the current state in
 * the stream, NULL when nothing can be drawn; advance cmdbuf.used after.
 */
static inline uint32_t *
lynx3dReserve(struct lynx3d_context *lmesa, unsigned ndw)
{
   const struct lynx3d_cmdbuf *cb = &lmesa->cmdbuf;

   if (!lmesa->dirty && cb->used + ndw <= lmesa->stream_limit &&
       cb->used + ndw <= cb->size)
      return cb->buf + cb->used;
   return lynx3dReserveSlow(lmesa, ndw);
}

static inline void
lynx3dCommit(struct lynx3d_context *lmesa, const uint32_t *end)
{
   lmesa->cmdbuf.used = end - lmesa->cmdbuf.buf;
}

#define LYNX3D_STATECHANGE(lmesa, flag) ((lmesa)->dirty |= (flag))

#endif
