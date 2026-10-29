// SPDX-License-Identifier: MIT
/*
 * Command-stream accumulation and submission for the Trident classic DRI driver.
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "drm-uapi/trident_drm.h"
#include "trident_cmdbuf.h"

#define TRIDENT_CMDBUF_INIT_RECORDS 1024

void
trident_cmdbuf_init(struct trident_cmdbuf *cb, struct trident_bo_manager *bom)
{
	memset(cb, 0, sizeof(*cb));
	cb->bom = bom;
	cb->size = TRIDENT_CMDBUF_INIT_RECORDS;
	cb->buf = malloc(cb->size * 2 * sizeof(uint32_t));
}

void
trident_cmdbuf_fini(struct trident_cmdbuf *cb)
{
	unsigned i;

	for (i = 0; i < cb->nr_bos; i++)
		trident_bo_unref(cb->bos[i]);
	free(cb->bos);
	free(cb->buf);
	memset(cb, 0, sizeof(*cb));
}

static void
cmdbuf_grow(struct trident_cmdbuf *cb, unsigned need)
{
	if (cb->used + need <= cb->size)
		return;
	while (cb->used + need > cb->size)
		cb->size *= 2;
	cb->buf = realloc(cb->buf, cb->size * 2 * sizeof(uint32_t));
}

void
trident_cmdbuf_emit(struct trident_cmdbuf *cb, uint32_t reg, uint32_t val)
{
	cmdbuf_grow(cb, 1);
	cb->buf[cb->used * 2 + 0] = reg;
	cb->buf[cb->used * 2 + 1] = val;
	cb->used++;
}

void
trident_cmdbuf_append(struct trident_cmdbuf *cb, const struct tr_cmd *tc)
{
	cmdbuf_grow(cb, tc->n);
	memcpy(&cb->buf[cb->used * 2], tc->recs, tc->n * 2 * sizeof(uint32_t));
	cb->used += tc->n;
}

int
trident_cmdbuf_add_bo(struct trident_cmdbuf *cb, struct trident_bo *bo)
{
	unsigned i;

	for (i = 0; i < cb->nr_bos; i++)
		if (cb->bos[i] == bo)
			return 0;
	if (cb->nr_bos >= cb->max_bos) {
		cb->max_bos = cb->max_bos ? cb->max_bos * 2 : 16;
		cb->bos = realloc(cb->bos, cb->max_bos * sizeof(*cb->bos));
	}
	trident_bo_ref(bo);
	cb->bos[cb->nr_bos++] = bo;
	return 0;
}

int
trident_cmdbuf_flush(struct trident_cmdbuf *cb)
{
	struct drm_trident_submit sub;
	struct trident_bo *cmdbo;
	uint32_t *handles = NULL;
	void *map;
	unsigned i;
	int ret = 0;

	if (!cb->used)
		goto reset;

	/* stage the record stream in a VRAM command BO (SUBMIT reads it there) */
	cmdbo = trident_bo_create(cb->bom, cb->used * 2 * sizeof(uint32_t),
				  TRIDENT_GEM_DOMAIN_VRAM);
	if (!cmdbo)
		return -ENOMEM;
	map = trident_bo_map(cmdbo);
	if (!map) { ret = -ENOMEM; goto out; }
	memcpy(map, cb->buf, cb->used * 2 * sizeof(uint32_t));

	if (cb->nr_bos) {
		handles = malloc(cb->nr_bos * sizeof(uint32_t));
		for (i = 0; i < cb->nr_bos; i++)
			handles[i] = cb->bos[i]->handle;
	}

	memset(&sub, 0, sizeof(sub));
	sub.cmd_handle = cmdbo->handle;
	sub.nr_records = cb->used;
	sub.bo_count = cb->nr_bos;
	sub.bo_handles = (uintptr_t)handles;
	ret = drmIoctl(cb->bom->fd, DRM_IOCTL_TRIDENT_SUBMIT, &sub);
	free(handles);
out:
	trident_bo_unref(cmdbo);
reset:
	for (i = 0; i < cb->nr_bos; i++)
		trident_bo_unref(cb->bos[i]);
	cb->nr_bos = 0;
	cb->used = 0;
	return ret;
}
