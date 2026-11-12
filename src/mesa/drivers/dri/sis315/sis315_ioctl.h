/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_ioctl.h
 * Submission, primitives in the stream, clears and buffer copies.
 */

#ifndef SIS315_IOCTL_H
#define SIS315_IOCTL_H

#include "sis315_context.h"

#define SIS315_BURST_CLOSED	(~0u)

void sis315FlushVertices(struct sis315_context *smesa);
void sis315FlushCmdBuf(struct sis315_context *smesa);
void sis315FlushFrame(struct sis315_context *smesa);
bool sis315BeginBatch(struct sis315_context *smesa, struct sis315_bo *const *bos,
                      unsigned nr_bos, unsigned ndw);
uint32_t *sis315AllocVertsSlow(struct sis315_context *smesa, unsigned ndw);
void sis315WaitRenderbuffer(struct sis315_context *smesa,
                            struct sis315_renderbuffer *rb, GLbitfield mode);
void sis315InitIoctlFuncs(struct dd_function_table *functions);

/* Vertex dwords in the open burst of the current primitive class */
static inline uint32_t *
sis315AllocVerts(struct sis315_context *smesa, unsigned ndw)
{
   struct sis315_stream *s = &smesa->cmdbuf.s;

   if (smesa->burst != SIS315_BURST_CLOSED &&
       smesa->tnl_burst == smesa->tnl_emit &&
       s->used + ndw + 64 <= smesa->stream_limit &&
       s->used + ndw <= s->size) {
      uint32_t *p = s->buf + s->used;

      s->used += ndw;
      return p;
   }
   return sis315AllocVertsSlow(smesa, ndw);
}

#define SIS315_STATECHANGE(smesa, flag) do {	\
   sis315FlushVertices(smesa);			\
   (smesa)->dirty |= (flag);			\
} while (0)

#endif
