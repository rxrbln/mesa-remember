/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_vbuf.h
 * Indexed buffer mode (docs/sis315 3D-NOTES "Vertex buffer and indexed
 * buffer mode"): the vertices of a draw go once into a video memory
 * vertex buffer, the stream carries 16 bit indices instead of repeated
 * vertices.  Buffer objects of the pool are reused once their fence
 * retired, in place of the vendor's 0x8b60 / 0x8ac0 progress readback.
 */

#ifndef SIS315_VBUF_H
#define SIS315_VBUF_H

#include <stdbool.h>
#include <stdint.h>
#include "util/u_dynarray.h"

struct sis315_context;
struct sis315_bo;

/* sis315_vbuf driconf values */
#define SIS315_VBUF_OFF		0
#define SIS315_VBUF_INDEXED	1
#define SIS315_VBUF_VCACHE	2	/* also 0x8ae8 bit 15 */

/* Bytes of one pool buffer object, the largest draw sent indexed */
#define SIS315_VBUF_BO_SIZE	(256u * 1024)

enum sis315_vbuf_vb {
   SIS315_VBUF_UNDECIDED,
   SIS315_VBUF_USE,
   SIS315_VBUF_INLINE,
};

struct sis315_vbuf {
   unsigned mode;		/* SIS315_VBUF_*, OFF without kernel support */
   struct util_dynarray bos;	/* struct sis315_bo *, the pool */
   unsigned max_bos;
   unsigned cur;		/* pool index being filled */
   uint32_t used;		/* bytes of it handed out */

   /* Vertices of the draw being rendered */
   struct sis315_bo *bo;
   uint32_t offset;
   unsigned vdw;		/* dwords per vertex */
   enum sis315_vbuf_vb vb;	/* software T&L vertex buffer decision */
   uint32_t *stage;		/* big endian hosts: host order copy */
   unsigned stage_size;		/* dwords */
   unsigned stage_used;

   /* Open index burst: 0x8ae0 value dword, indices so far */
   bool open;
   unsigned count_dw;
   unsigned n;
   uint32_t stride;		/* 0x8ae0 of the group without the count */
};

void sis315VbufInit(struct sis315_context *smesa);
void sis315VbufDestroy(struct sis315_context *smesa);

/*
 * Room for n vertices of vdw dwords of the next draw in the pool, NULL
 * when the draw goes inline; indices of the draw then count from the
 * returned vertex 0.
 */
void *sis315VbufVertices(struct sis315_context *smesa, unsigned n, unsigned vdw);
/* The vertices are written: little endian into the buffer object */
void sis315VbufDone(struct sis315_context *smesa);

/* Indices of a triangle class GL primitive as lists (t_vb_rendertmp.h) */
unsigned sis315_vbuf_tri_indices(unsigned mode, unsigned count);
/* Vertices it costs inline: lists, native strips / fans where shorter */
unsigned sis315_vbuf_inline_vertices(unsigned mode, unsigned count,
                                     unsigned strips);

/* Indexed sends beat inline vertices: nverts uploaded, nidx indices, inline_verts */
static inline bool
sis315_vbuf_worth(unsigned nverts, unsigned nidx, unsigned inline_verts,
                  unsigned vdw)
{
   /* group overhead: format, addresses, mode switch, end of list */
   return 4ull * vdw * nverts + 2ull * nidx + 4 * 40 <
          4ull * vdw * inline_verts;
}

#endif
