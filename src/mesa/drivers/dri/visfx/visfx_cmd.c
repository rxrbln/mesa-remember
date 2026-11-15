// SPDX-License-Identifier: MIT
/*
 * HP VISUALIZE-FX5/FX10 command batches
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * One DRM_VISFX_SUBMIT per batch.  The kernel keeps no client state: sequences relying
 * on earlier 2D / 3D state are reserved whole with visfx_cmd_space.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "main/macros.h"
#include "visfx_context.h"

#define VISFX_CMD_INITIAL	1024
#define VISFX_CMD_DEFAULT_MAX	(64 * 1024)

static bool visfx_cmd_grow(struct visfx_context *vctx, unsigned need)
{
	unsigned n = vctx->cmd_size ? vctx->cmd_size : VISFX_CMD_INITIAL;
	uint32_t *p;

	while (n < need)
		n *= 2;
	n = MIN2(n, vctx->max_dw);
	if (n < need)
		return false;
	p = realloc(vctx->cmd, n * sizeof(*p));
	if (!p)
		return false;
	vctx->cmd = p;
	vctx->cmd_size = n;
	return true;
}

bool visfx_cmd_init(struct visfx_context *vctx)
{
	vctx->rt_loaded = -1;
	vctx->max_dw = vctx->screen->max_submit_dw ? (unsigned)MIN2(vctx->screen->max_submit_dw, 1u << 24)
						   : VISFX_CMD_DEFAULT_MAX;
	vctx->cmd_count = 0;
	return visfx_cmd_grow(vctx, MIN2(VISFX_CMD_INITIAL, vctx->max_dw));
}

void visfx_cmd_fini(struct visfx_context *vctx)
{
	free(vctx->cmd);
	vctx->cmd = NULL;
	vctx->cmd_size = vctx->cmd_count = 0;
}

/* room for ndw words in the open batch; false: no hardware path for this sequence */
bool visfx_cmd_space(struct visfx_context *vctx, unsigned ndw)
{
	if (vctx->hw_dead || !vctx->cmd || ndw > vctx->max_dw)
		return false;
	if (vctx->cmd_count + ndw > vctx->max_dw)
		visfx_cmd_flush(vctx, 0);
	if (vctx->cmd_count + ndw <= vctx->cmd_size)
		return !vctx->hw_dead;
	if (visfx_cmd_grow(vctx, vctx->cmd_count + ndw))
		return true;
	visfx_cmd_flush(vctx, 0);
	return !vctx->hw_dead && ndw <= vctx->cmd_size;
}

static void visfx_cmd_dump(const struct visfx_context *vctx)
{
	unsigned i = 0, j;

	fprintf(stderr, "visfx: batch of %u words\n", vctx->cmd_count);
	while (i < vctx->cmd_count) {
		const uint32_t h = vctx->cmd[i];
		const unsigned n = VISFX_PKT_COUNT(h);

		fprintf(stderr, "  %06x x%u%s:", VISFX_PKT_REG(h), n,
			VISFX_PKT_FLAGS(h) == 2 ? " repeat" : "");
		for (j = 1; j <= n && i + j < vctx->cmd_count; j++)
			fprintf(stderr, " %08x", vctx->cmd[i + j]);
		fputc('\n', stderr);
		i += 1 + n;
	}
}

void visfx_cmd_flush(struct visfx_context *vctx, uint32_t flags)
{
	struct drm_visfx_submit sub;
	int ret;

	if (!vctx->cmd_count)
		return;
	if (vctx->dump)
		visfx_cmd_dump(vctx);
	if (vctx->hw_dead) {
		vctx->cmd_count = 0;
		vctx->rt_loaded = -1;
		return;
	}
	memset(&sub, 0, sizeof(sub));
	sub.words = (uintptr_t)vctx->cmd;
	sub.ndw = vctx->cmd_count;
	sub.flags = flags;
	ret = drmIoctl(vctx->screen->fd, DRM_IOCTL_VISFX_SUBMIT, &sub) ? -errno : 0;
	vctx->cmd_count = 0;
	/* other clients may load the retargeter between our batches */
	vctx->rt_loaded = -1;
	if (!ret && vctx->sync)
		ret = visfx_wait_idle(vctx->screen->fd);
	if (ret)
		visfx_hw_failed(vctx, "SUBMIT", ret);
}
