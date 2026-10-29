/* SPDX-License-Identifier: MIT */
/*
 * Packet stream and buffer list of a Trident command submission.
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#ifndef TRIDENT_CMDBUF_H
#define TRIDENT_CMDBUF_H

#include <stdbool.h>
#include <stdint.h>
#include "drm-uapi/trident_drm.h"
#include "trident_bo.h"

/* Soft limit of one submission, the stream itself grows on demand */
#define TRIDENT_CMDBUF_FLUSH_DWORDS	(256 * 1024 / 4)

struct trident_cmdbuf {
	uint32_t *buf;
	unsigned used;			/* dwords */
	unsigned size;			/* dwords */

	struct drm_trident_submit_bo *bo_list;
	struct trident_bo **bos;
	unsigned nr_bos;
	unsigned max_bos;
	uint64_t bo_size;		/* video memory referenced by the batch */
	unsigned pkt_count[16];		/* packets per type, TRIDENT_DEBUG_STATS */
	struct trident_bo *last_bo;	/* of the last submission, for finish */
};

void trident_cmdbuf_init(struct trident_cmdbuf *cb);
void trident_cmdbuf_fini(struct trident_cmdbuf *cb);
void trident_cmdbuf_finish(struct trident_cmdbuf *cb);
uint32_t *trident_cmdbuf_packet(struct trident_cmdbuf *cb, unsigned type,
				unsigned ndw);
int trident_cmdbuf_add_bo(struct trident_cmdbuf *cb, struct trident_bo *bo,
			  uint32_t flags);
bool trident_cmdbuf_references(const struct trident_cmdbuf *cb,
			       const struct trident_bo *bo);
uint64_t trident_cmdbuf_extra_size(const struct trident_cmdbuf *cb,
				   struct trident_bo *const *bos, unsigned n);
int trident_cmdbuf_submit(struct trident_cmdbuf *cb, int fd);

#endif
