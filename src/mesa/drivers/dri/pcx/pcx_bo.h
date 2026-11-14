/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pcx_bo.h
 * Buffer objects of the pcx render device: PARAM (planes), LOCAL (TSP
 * blocks, textures), CONTIG (targets) and PRIME imported targets of the
 * display card.
 */

#ifndef PCX_BO_H
#define PCX_BO_H

#include <stdbool.h>
#include <stdint.h>
#include "util/hash_table.h"
#include "util/simple_mtx.h"

struct pcx_bo_manager {
   int fd;			/* pcx device */
   int dri2_fd;			/* display card: DRI2 buffer names */
   simple_mtx_t lock;
   struct hash_table *names;	/* DRI2 name -> struct pcx_bo */
};

struct pcx_bo {
   struct pcx_bo_manager *bom;
   int refcount;
   uint32_t handle;		/* on the pcx device */
   uint32_t name;		/* DRI2 name of an imported target, 0 else */
   uint32_t domain;		/* PCX_GEM_DOMAIN_* */
   uint32_t flags;		/* PCX_GEM_LOCAL_* of the creation */
   uint64_t size;
   uint64_t offset;		/* LOCAL: byte offset in local memory */
   int dmabuf;			/* imported target: CPU mapping, -1 else */
   void *map;
   uint64_t seqno;		/* last submission reading or writing it */
};

bool pcx_bo_manager_init(struct pcx_bo_manager *bom, int fd, int dri2_fd);
void pcx_bo_manager_fini(struct pcx_bo_manager *bom);

struct pcx_bo *pcx_bo_create(struct pcx_bo_manager *bom, uint64_t size,
                             uint32_t domain, uint32_t flags,
                             uint32_t region_size);
struct pcx_bo *pcx_bo_open_name(struct pcx_bo_manager *bom, uint32_t name);
void pcx_bo_ref(struct pcx_bo *bo);
void pcx_bo_unref(struct pcx_bo *bo);
void *pcx_bo_map(struct pcx_bo *bo);
int pcx_bo_wait(struct pcx_bo *bo, uint32_t flags);
bool pcx_bo_busy(struct pcx_bo *bo);
/* CPU access to an imported target begins / ends (DMA_BUF_IOCTL_SYNC) */
void pcx_bo_cpu_sync(struct pcx_bo *bo, bool begin, bool write);

static inline void
pcx_bo_reference(struct pcx_bo **dst, struct pcx_bo *src)
{
   if (src)
      pcx_bo_ref(src);
   if (*dst)
      pcx_bo_unref(*dst);
   *dst = src;
}

#endif
