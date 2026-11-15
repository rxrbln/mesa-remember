/* SPDX-License-Identifier: MIT */
/*
 * HP VISUALIZE-FX5/FX10 GEM objects
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#ifndef VISFX_BO_H
#define VISFX_BO_H

#include <stdbool.h>
#include <stdint.h>

struct visfx_bo {
	int fd;
	uint32_t handle;
	uint32_t name;		/* flink name it was opened by, 0: own object */
	uint32_t domain;	/* VISFX_GEM_SYSTEM / VISFX_GEM_CARD */
	uint64_t size;
	uint32_t bmap, fmt;	/* CARD: buffer map descriptor and 2D format code */
	uint32_t width, height, depth;	/* own CARD objects, 0 when opened by name */
	void *map;
	int refcount;
};

struct visfx_bo *visfx_bo_create_system(int fd, uint64_t size);
struct visfx_bo *visfx_bo_create_card(int fd, uint32_t kind, uint32_t width, uint32_t height,
				      uint32_t cpp);
struct visfx_bo *visfx_bo_create_card3d(int fd, uint32_t width, uint32_t height, uint32_t depth,
					uint32_t cpp);
struct visfx_bo *visfx_bo_open_name(int fd, uint32_t name);
void *visfx_bo_map(struct visfx_bo *bo);
void visfx_bo_reference(struct visfx_bo **dst, struct visfx_bo *src);

int visfx_getparam(int fd, uint32_t param, uint64_t *value);
int visfx_wait_idle(int fd);
int visfx_read_regs(int fd, const uint32_t *regs, uint32_t *values, unsigned count);
int visfx_xfer(int fd, uint32_t direction, const struct visfx_bo *card, const struct visfx_bo *host,
	       uint64_t host_offset, uint32_t host_pitch, unsigned x, unsigned y, unsigned w,
	       unsigned h);

#endif
