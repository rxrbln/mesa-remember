/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_cmdbuf.h
 * Command stream of one submission with its buffer list.
 */

#ifndef SIS315_CMDBUF_H
#define SIS315_CMDBUF_H

#include <stdbool.h>
#include <stdint.h>
#include "drm-uapi/sis315_drm.h"
#include "sis315_bo.h"
#include "sis315_stream.h"

struct sis315_cmdbuf {
   struct sis315_stream s;

   struct drm_sis315_submit_bo *bo_list;
   struct sis315_bo **bos;
   unsigned nr_bos;
   unsigned max_bos;
   uint64_t bo_size;		/* video memory referenced */
};

void sis315_cmdbuf_init(struct sis315_cmdbuf *cb);
void sis315_cmdbuf_fini(struct sis315_cmdbuf *cb);
int sis315_cmdbuf_add_bo(struct sis315_cmdbuf *cb, struct sis315_bo *bo,
                         uint32_t flags);
bool sis315_cmdbuf_references(const struct sis315_cmdbuf *cb,
                              const struct sis315_bo *bo);
uint64_t sis315_cmdbuf_extra_size(const struct sis315_cmdbuf *cb,
                                  struct sis315_bo *const *bos, unsigned n);
uint32_t *sis315_cmdbuf_kpkt(struct sis315_cmdbuf *cb, unsigned type,
                             unsigned ndw);
int sis315_cmdbuf_submit(struct sis315_cmdbuf *cb, int fd, uint64_t *seqno);
void sis315_cmdbuf_dump(const struct sis315_cmdbuf *cb);

#endif
