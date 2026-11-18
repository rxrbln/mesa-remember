// SPDX-License-Identifier: MIT
/*
 * Packet stream and buffer list of a TGA command submission.
 * Copyright 2026 René Rebe <rene@exactco.de>  (after the trident driver)
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "util/macros.h"
#include "tga_cmdbuf.h"

void
tga_cmdbuf_init(struct tga_cmdbuf *cb)
{
	memset(cb, 0, sizeof(*cb));
}

static void
tga_cmdbuf_reset(struct tga_cmdbuf *cb)
{
	unsigned i;

	for (i = 0; i < cb->nr_bos; i++)
		tga_bo_unref(cb->bos[i]);

	cb->used = 0;
	cb->nr_bos = 0;
	cb->bo_size = 0;
}

void
tga_cmdbuf_fini(struct tga_cmdbuf *cb)
{
	tga_cmdbuf_reset(cb);
	tga_bo_reference(&cb->last_bo, NULL);
	free(cb->buf);
	free(cb->bo_list);
	free(cb->bos);
	memset(cb, 0, sizeof(*cb));
}

/* Returns the payload of a new packet with ndw dwords */
uint32_t *
tga_cmdbuf_packet(struct tga_cmdbuf *cb, unsigned type, unsigned ndw)
{
	uint32_t *pkt;

	if (cb->used + 1 + ndw > cb->size) {
		unsigned size = MAX2(cb->size * 2, cb->used + 1 + ndw);
		uint32_t *buf = realloc(cb->buf, size * sizeof(uint32_t));

		if (!buf)
			return NULL;
		cb->buf = buf;
		cb->size = size;
	}

	pkt = cb->buf + cb->used;
	pkt[0] = TGA_PKT(type, ndw);
	cb->pkt_count[type & 15]++;
	cb->used += 1 + ndw;
	return pkt + 1;
}

/* The last packet holds only its first ndw dwords */
void
tga_cmdbuf_shrink(struct tga_cmdbuf *cb, uint32_t *payload, unsigned ndw)
{
	payload[-1] = TGA_PKT(TGA_PKT_TYPE(payload[-1]), ndw);
	cb->used = (payload - cb->buf) + ndw;
}

/* Returns the bo list index of bo, adding it if necessary */
int
tga_cmdbuf_add_bo(struct tga_cmdbuf *cb, struct tga_bo *bo,
		      uint32_t flags)
{
	unsigned i;

	for (i = 0; i < cb->nr_bos; i++) {
		if (cb->bos[i] == bo) {
			cb->bo_list[i].flags |= flags;
			return i;
		}
	}

	if (cb->nr_bos == cb->max_bos) {
		unsigned max = MAX2(cb->max_bos * 2, 16);
		struct drm_tga_submit_bo *list;
		struct tga_bo **bos;

		list = realloc(cb->bo_list, max * sizeof(*list));
		if (!list)
			return -ENOMEM;
		cb->bo_list = list;

		bos = realloc(cb->bos, max * sizeof(*bos));
		if (!bos)
			return -ENOMEM;
		cb->bos = bos;
		cb->max_bos = max;
	}

	tga_bo_ref(bo);
	cb->bos[i] = bo;
	cb->bo_list[i].handle = bo->handle;
	cb->bo_list[i].flags = flags;
	cb->nr_bos++;
	cb->bo_size += bo->size;
	return i;
}

bool
tga_cmdbuf_references(const struct tga_cmdbuf *cb,
			  const struct tga_bo *bo)
{
	unsigned i;

	for (i = 0; i < cb->nr_bos; i++)
		if (cb->bos[i] == bo)
			return true;
	return false;
}

/* Size the given buffers would add to the batch */
uint64_t
tga_cmdbuf_extra_size(const struct tga_cmdbuf *cb,
			  struct tga_bo *const *bos, unsigned n)
{
	uint64_t size = 0;
	unsigned i, j;

	for (i = 0; i < n; i++) {
		if (!bos[i] || tga_cmdbuf_references(cb, bos[i]))
			continue;
		for (j = 0; j < i; j++)
			if (bos[j] == bos[i])
				break;
		if (j == i)
			size += bos[i]->size;
	}
	return size;
}

/* The engine runs submissions in order: the last one's buffer is enough */
void
tga_cmdbuf_finish(struct tga_cmdbuf *cb)
{
	if (cb->last_bo) {
		tga_bo_wait(cb->last_bo, 0);
		tga_bo_reference(&cb->last_bo, NULL);
	}
}

int
tga_cmdbuf_submit(struct tga_cmdbuf *cb, int fd)
{
	struct drm_tga_submit req;
	int ret = 0;

	if (cb->used) {
		memset(&req, 0, sizeof(req));
		req.bos = (uintptr_t)cb->bo_list;
		req.cmds = (uintptr_t)cb->buf;
		req.nr_bos = cb->nr_bos;
		req.cmds_size = cb->used * sizeof(uint32_t);

		if (drmIoctl(fd, DRM_IOCTL_TGA_SUBMIT, &req)) {
			ret = -errno;
			fprintf(stderr, "tga: command submission failed: %s\n",
				strerror(errno));
		} else if (cb->nr_bos) {
			tga_bo_reference(&cb->last_bo, cb->bos[0]);
		}
	}

	tga_cmdbuf_reset(cb);
	return ret;
}
