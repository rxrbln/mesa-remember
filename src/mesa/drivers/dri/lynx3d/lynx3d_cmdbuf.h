/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file lynx3d_cmdbuf.h
 * Command stream of one submission: mask / data packets, relocations of
 * the address registers and the buffer list.
 */

#ifndef LYNX3D_CMDBUF_H
#define LYNX3D_CMDBUF_H

#include <stdbool.h>
#include <stdint.h>
#include "drm-uapi/lynx3d_drm.h"
#include "lynx3d_bo.h"

struct lynx3d_cmdbuf {
   uint32_t *buf;
   unsigned used;		/* dwords */
   unsigned size;
   struct drm_lynx3d_reloc *relocs;
   unsigned nr_relocs, max_relocs;

   struct drm_lynx3d_submit_bo *bo_list;
   struct lynx3d_bo **bos;
   unsigned nr_bos, max_bos;
   uint64_t bo_size;		/* video memory referenced */
   bool oom;
};

void lynx3d_cmdbuf_init(struct lynx3d_cmdbuf *cb);
void lynx3d_cmdbuf_fini(struct lynx3d_cmdbuf *cb);
bool lynx3d_cmdbuf_grow(struct lynx3d_cmdbuf *cb, unsigned ndw);
int lynx3d_cmdbuf_add_bo(struct lynx3d_cmdbuf *cb, struct lynx3d_bo *bo,
                         uint32_t flags);
bool lynx3d_cmdbuf_references(const struct lynx3d_cmdbuf *cb,
                              const struct lynx3d_bo *bo);
uint64_t lynx3d_cmdbuf_extra_size(const struct lynx3d_cmdbuf *cb,
                                  struct lynx3d_bo *const *bos, unsigned n);
/* Address value dword: flags, the kernel adds bo (index or LYNX3D_NO_BO) + offset */
void lynx3d_cmdbuf_reloc(struct lynx3d_cmdbuf *cb, uint32_t bo, uint32_t offset,
                         uint32_t flags);
/* Kernel packet payload of ndw dwords, zeroed */
void *lynx3d_cmdbuf_kpkt(struct lynx3d_cmdbuf *cb, unsigned type, unsigned ndw);
int lynx3d_cmdbuf_submit(struct lynx3d_cmdbuf *cb, int fd, uint64_t *seqno);
void lynx3d_cmdbuf_dump(const struct lynx3d_cmdbuf *cb);

/* Room for ndw more dwords */
static inline bool
lynx3d_cmdbuf_reserve(struct lynx3d_cmdbuf *cb, unsigned ndw)
{
   return cb->used + ndw <= cb->size || lynx3d_cmdbuf_grow(cb, ndw);
}

static inline void
lynx3d_out(struct lynx3d_cmdbuf *cb, uint32_t v)
{
   if (lynx3d_cmdbuf_reserve(cb, 1))
      cb->buf[cb->used++] = v;
}

/* REGS packet header for n registers from reg on */
static inline void
lynx3d_regs(struct lynx3d_cmdbuf *cb, uint32_t reg, unsigned n)
{
   lynx3d_out(cb, LYNX3D_REGS(reg, n));
}

static inline void
lynx3d_reg(struct lynx3d_cmdbuf *cb, uint32_t reg, uint32_t val)
{
   if (lynx3d_cmdbuf_reserve(cb, 2)) {
      cb->buf[cb->used++] = LYNX3D_REGS(reg, 1);
      cb->buf[cb->used++] = val;
   }
}

#endif
