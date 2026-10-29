/* SPDX-License-Identifier: MIT */
/*
 * Command-stream accumulation and submission for the Trident classic DRI
 * driver.  Records are {reg, value} pairs (see trident_cmd.h) flushed to the
 * trident DRM via DRM_IOCTL_TRIDENT_SUBMIT.
 *
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#ifndef TRIDENT_CMDBUF_H
#define TRIDENT_CMDBUF_H

#include <stdint.h>
#include "trident_bo.h"
#include "trident_cmd.h"

struct trident_cmdbuf {
	struct trident_bo_manager *bom;
	uint32_t *buf;			/* records: 2 u32 per record	*/
	unsigned used;			/* records emitted		*/
	unsigned size;			/* record capacity		*/
	struct trident_bo **bos;	/* referenced BOs (for residency) */
	unsigned nr_bos, max_bos;
};

void trident_cmdbuf_init(struct trident_cmdbuf *cb, struct trident_bo_manager *bom);
void trident_cmdbuf_fini(struct trident_cmdbuf *cb);
void trident_cmdbuf_emit(struct trident_cmdbuf *cb, uint32_t reg, uint32_t val);
void trident_cmdbuf_append(struct trident_cmdbuf *cb, const struct tr_cmd *tc);
int trident_cmdbuf_add_bo(struct trident_cmdbuf *cb, struct trident_bo *bo);
int trident_cmdbuf_flush(struct trident_cmdbuf *cb);

#endif
