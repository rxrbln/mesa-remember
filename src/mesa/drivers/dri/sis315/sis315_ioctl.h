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
/* ndw dwords of one native strip / fan / line strip in a burst of its own */
uint32_t *sis315AllocNative(struct sis315_context *smesa, enum sis315_topo topo,
                            unsigned ndw);
void sis315WaitRenderbuffer(struct sis315_context *smesa,
                            struct sis315_renderbuffer *rb, GLbitfield mode);
bool sis315Fill(struct sis315_context *smesa, struct sis315_renderbuffer *rb,
                unsigned x, unsigned y, unsigned w, unsigned h, uint32_t value);
bool sis315Clear3D(struct sis315_context *smesa, bool color, uint32_t zmask,
                   unsigned x, unsigned y, unsigned w, unsigned h);
void sis315InitIoctlFuncs(struct dd_function_table *functions);

/* Vertex dwords in the open list burst of the current primitive class */
static inline uint32_t *
sis315AllocVerts(struct sis315_context *smesa, unsigned ndw)
{
   struct sis315_stream *s = &smesa->cmdbuf.s;

   if (smesa->burst != SIS315_BURST_CLOSED &&
       smesa->tnl_burst == smesa->tnl_emit &&
       smesa->burst_topo == SIS315_TOPO_LIST && !smesa->vbuf.open &&
       s->used + ndw + 64 <= smesa->stream_limit &&
       s->used + ndw <= s->size) {
      uint32_t *p = s->buf + s->used;

      s->used += ndw;
      return p;
   }
   return sis315AllocVertsSlow(smesa, ndw);
}

/*
 * Room for n more indices in an index burst on the vertices of the draw
 * (smesa->vbuf), opened or split as needed; false drops them.  Lists
 * ask for whole primitives.
 */
bool sis315AllocIdxSlow(struct sis315_context *smesa, unsigned n);

static inline bool
sis315AllocIdx(struct sis315_context *smesa, unsigned n)
{
   const struct sis315_stream *s = &smesa->cmdbuf.s;

   if (smesa->vbuf.open && smesa->tnl_burst == smesa->tnl_emit &&
       smesa->vbuf.n + n <= SIS315_IDX_MAX &&
       s->used + n / 2 + 65 <= smesa->stream_limit &&
       s->used + n / 2 + 1 <= s->size)
      return true;
   return sis315AllocIdxSlow(smesa, n);
}

static inline void
sis315PutIdx(struct sis315_context *smesa, uint32_t i)
{
   sis315_idx_put(&smesa->cmdbuf.s, smesa->vbuf.n++, i);
}

/* Stream dwords a native primitive costs over lists: its burst and the
 * next list burst after it */
static inline unsigned
sis315NativeOverhead(const struct sis315_context *smesa)
{
   const unsigned next = sis315_burst_next_dwords(smesa->chip);

   return smesa->burst != SIS315_BURST_CLOSED &&
          smesa->burst_topo == SIS315_TOPO_LIST ? 2 * next : next;
}

#define SIS315_STATECHANGE(smesa, flag) do {	\
   sis315FlushVertices(smesa);			\
   (smesa)->dirty |= (flag);			\
} while (0)

#endif
