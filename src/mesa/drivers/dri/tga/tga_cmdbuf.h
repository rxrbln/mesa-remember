/* SPDX-License-Identifier: MIT */
/*
 * Packet stream and buffer list of a TGA command submission.
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#ifndef TGA_CMDBUF_H
#define TGA_CMDBUF_H

#include <stdbool.h>
#include <stdint.h>
#include "drm-uapi/tga_drm.h"
#include "tga_bo.h"

/* Soft limit of one submission, the stream itself grows on demand */
#define TGA_CMDBUF_FLUSH_DWORDS	(256 * 1024 / 4)
/* one packet's dword count is 16 bits */
#define TGA_PKT_MAX_DWORDS	0xffff

struct tga_cmdbuf {
	uint32_t *buf;
	unsigned used;			/* dwords */
	unsigned size;			/* dwords */

	struct drm_tga_submit_bo *bo_list;
	struct tga_bo **bos;
	unsigned nr_bos;
	unsigned max_bos;
	uint64_t bo_size;		/* video memory referenced by the batch */
	unsigned pkt_count[16];		/* packets per type, TGA_DEBUG_STATS */
	struct tga_bo *last_bo;	/* of the last submission, for finish */
};

void tga_cmdbuf_init(struct tga_cmdbuf *cb);
void tga_cmdbuf_fini(struct tga_cmdbuf *cb);
void tga_cmdbuf_finish(struct tga_cmdbuf *cb);
uint32_t *tga_cmdbuf_packet(struct tga_cmdbuf *cb, unsigned type,
				unsigned ndw);
void tga_cmdbuf_shrink(struct tga_cmdbuf *cb, uint32_t *payload, unsigned ndw);
int tga_cmdbuf_add_bo(struct tga_cmdbuf *cb, struct tga_bo *bo,
			  uint32_t flags);
bool tga_cmdbuf_references(const struct tga_cmdbuf *cb,
			       const struct tga_bo *bo);
uint64_t tga_cmdbuf_extra_size(const struct tga_cmdbuf *cb,
				   struct tga_bo *const *bos, unsigned n);
int tga_cmdbuf_submit(struct tga_cmdbuf *cb, int fd);

#endif
