// SPDX-License-Identifier: MIT
/*
 * HP VISUALIZE-FX5/FX10 command batches and the register shadow
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * State packets go out only when they change the shadow; the shadow at the start of a batch
 * is its restore stream, replayed by the kernel after other clients used the card.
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

struct visfx_shadow_ent {
	uint32_t hdr;		/* count, flags, register */
	uint32_t off;		/* data words in vctx->sh_w */
};

static bool visfx_grow(uint32_t **buf, unsigned *size, unsigned need, unsigned max)
{
	unsigned n = *size ? *size : VISFX_CMD_INITIAL;
	uint32_t *p;

	while (n < need)
		n *= 2;
	n = MIN2(n, max);
	if (n < need)
		return false;
	p = realloc(*buf, n * sizeof(*p));
	if (!p)
		return false;
	*buf = p;
	*size = n;
	return true;
}

bool visfx_cmd_init(struct visfx_context *vctx)
{
	vctx->rt_next = 0;
	memset(vctx->rt_owner, 0xff, sizeof(vctx->rt_owner));
	vctx->max_dw = vctx->screen->max_submit_dw ? (unsigned)MIN2(vctx->screen->max_submit_dw, 1u << 24)
						   : VISFX_CMD_DEFAULT_MAX;
	vctx->cmd_count = 0;
	return visfx_grow(&vctx->cmd, &vctx->cmd_size, MIN2(VISFX_CMD_INITIAL, vctx->max_dw),
			  vctx->max_dw);
}

void visfx_cmd_fini(struct visfx_context *vctx)
{
	if (vctx->screen->last_ctx == vctx)
		vctx->screen->last_ctx = NULL;
	free(vctx->cmd);
	free(vctx->sh);
	free(vctx->sh_w);
	free(vctx->rst);
	vctx->cmd = vctx->sh_w = vctx->rst = NULL;
	vctx->sh = NULL;
	vctx->cmd_size = vctx->cmd_count = vctx->nsh = vctx->sh_size = 0;
	vctx->nsh_w = vctx->sh_w_size = vctx->rst_count = vctx->rst_size = 0;
}

/* the shadow as packets: the state the batch starts from */
static void visfx_restore_snapshot(struct visfx_context *vctx)
{
	unsigned i, need = 0;

	vctx->rst_count = 0;
	for (i = 0; i < vctx->nsh; i++)
		need += 1 + VISFX_PKT_COUNT(vctx->sh[i].hdr);
	if (!need || need > vctx->max_dw ||
	    !visfx_grow(&vctx->rst, &vctx->rst_size, need, vctx->max_dw))
		return;
	for (i = 0; i < vctx->nsh; i++) {
		const unsigned n = VISFX_PKT_COUNT(vctx->sh[i].hdr);

		vctx->rst[vctx->rst_count++] = vctx->sh[i].hdr;
		memcpy(vctx->rst + vctx->rst_count, vctx->sh_w + vctx->sh[i].off, n * sizeof(uint32_t));
		vctx->rst_count += n;
	}
}

/* room for ndw words in the open batch; false: no hardware path for this sequence */
bool visfx_cmd_space(struct visfx_context *vctx, unsigned ndw)
{
	if (vctx->hw_dead || !vctx->cmd || ndw > vctx->max_dw)
		return false;
	if (vctx->cmd_count + ndw > vctx->max_dw)
		visfx_cmd_flush(vctx, 0);
	if (vctx->cmd_count + ndw > vctx->cmd_size &&
	    !visfx_grow(&vctx->cmd, &vctx->cmd_size, vctx->cmd_count + ndw, vctx->max_dw)) {
		visfx_cmd_flush(vctx, 0);
		if (ndw > vctx->cmd_size)
			return false;
	}
	if (!vctx->cmd_count)
		visfx_restore_snapshot(vctx);
	return !vctx->hw_dead;
}

static struct visfx_shadow_ent *visfx_shadow_find(struct visfx_context *vctx, uint32_t reg)
{
	unsigned i;

	for (i = 0; i < vctx->nsh; i++)
		if (VISFX_PKT_REG(vctx->sh[i].hdr) == reg)
			return &vctx->sh[i];
	return NULL;
}

void visfx_shadow_forget(struct visfx_context *vctx, uint32_t reg)
{
	struct visfx_shadow_ent *e = visfx_shadow_find(vctx, reg);

	if (!e)
		return;
	memmove(e, e + 1, (vctx->nsh - (e - vctx->sh) - 1) * sizeof(*e));
	vctx->nsh--;
}

/* the state packet differs from the card's (shadowed) registers */
bool visfx_state_changed(struct visfx_context *vctx, uint32_t hdr, const uint32_t *w)
{
	const struct visfx_shadow_ent *e = visfx_shadow_find(vctx, VISFX_PKT_REG(hdr));

	return !e || e->hdr != hdr ||
	       memcmp(vctx->sh_w + e->off, w, VISFX_PKT_COUNT(hdr) * sizeof(uint32_t));
}

/* a state packet in reserved room: sent when changed (or always), kept for restores */
void visfx_state(struct visfx_context *vctx, uint32_t hdr, const uint32_t *w, bool always)
{
	const unsigned n = VISFX_PKT_COUNT(hdr);
	struct visfx_shadow_ent *e;
	unsigned i;

	if (!always && !visfx_state_changed(vctx, hdr, w))
		return;
	visfx_out(vctx, hdr);
	for (i = 0; i < n; i++)
		visfx_out(vctx, w[i]);
	e = visfx_shadow_find(vctx, VISFX_PKT_REG(hdr));
	if (!e || VISFX_PKT_COUNT(e->hdr) != n) {
		if (e)
			visfx_shadow_forget(vctx, VISFX_PKT_REG(hdr));
		/* dropped and replaced words are reclaimed when the pool is rebuilt */
		if (vctx->nsh_w + n > vctx->sh_w_size) {
			uint32_t *pool = NULL;
			unsigned size = 0, used = 0;

			for (i = 0; i < vctx->nsh; i++)
				used += VISFX_PKT_COUNT(vctx->sh[i].hdr);
			if (!visfx_grow(&pool, &size, used + n + 64, 1u << 24))
				return;
			for (used = 0, i = 0; i < vctx->nsh; i++) {
				const unsigned m = VISFX_PKT_COUNT(vctx->sh[i].hdr);

				memcpy(pool + used, vctx->sh_w + vctx->sh[i].off, m * sizeof(uint32_t));
				vctx->sh[i].off = used;
				used += m;
			}
			free(vctx->sh_w);
			vctx->sh_w = pool;
			vctx->sh_w_size = size;
			vctx->nsh_w = used;
		}
		if (vctx->nsh == vctx->sh_size) {
			const unsigned size = MAX2(64, 2 * vctx->sh_size);
			struct visfx_shadow_ent *p = realloc(vctx->sh, size * sizeof(*p));

			if (!p)
				return;
			vctx->sh = p;
			vctx->sh_size = size;
		}
		e = &vctx->sh[vctx->nsh++];
		e->off = vctx->nsh_w;
		vctx->nsh_w += n;
	}
	e->hdr = hdr;
	memcpy(vctx->sh_w + e->off, w, n * sizeof(uint32_t));
}

static void visfx_cmd_dump(const char *what, const uint32_t *w, unsigned count)
{
	unsigned i = 0, j;

	fprintf(stderr, "visfx: %s of %u words\n", what, count);
	while (i < count) {
		const uint32_t h = w[i];
		const unsigned n = VISFX_PKT_COUNT(h);

		fprintf(stderr, "  %06x x%u%s:", VISFX_PKT_REG(h), n,
			VISFX_PKT_FLAGS(h) == 2 ? " repeat" : "");
		for (j = 1; j <= n && i + j < count; j++)
			fprintf(stderr, " %08x", w[i + j]);
		fputc('\n', stderr);
		i += 1 + n;
	}
}

static int visfx_submit(struct visfx_context *vctx, const uint32_t *w, unsigned ndw,
			const uint32_t *rst, unsigned rst_ndw, uint32_t flags)
{
	struct drm_visfx_submit sub;

	memset(&sub, 0, sizeof(sub));
	sub.words = (uintptr_t)w;
	sub.ndw = ndw;
	sub.restore = (uintptr_t)rst;
	sub.restore_ndw = rst_ndw;
	sub.flags = flags;
	return drmIoctl(vctx->screen->fd, DRM_IOCTL_VISFX_SUBMIT, &sub) ? -errno : 0;
}

void visfx_cmd_flush(struct visfx_context *vctx, uint32_t flags)
{
	struct visfx_screen *vs = vctx->screen;
	int ret = 0;

	if (!vctx->cmd_count)
		return;
	if (vctx->dump) {
		visfx_cmd_dump("restore", vctx->rst, vctx->rst_count);
		visfx_cmd_dump("batch", vctx->cmd, vctx->cmd_count);
	}
	if (vctx->hw_dead) {
		vctx->cmd_count = 0;
		return;
	}
	simple_mtx_lock(&vs->submit_lock);
	/* the kernel restores per file: contexts sharing the fd replay their state themselves */
	if (vs->last_ctx && vs->last_ctx != vctx && vctx->rst_count)
		ret = visfx_submit(vctx, vctx->rst, vctx->rst_count, NULL, 0, 0);
	if (!ret)
		ret = visfx_submit(vctx, vctx->cmd, vctx->cmd_count, vctx->rst, vctx->rst_count, flags);
	vs->last_ctx = vctx;
	simple_mtx_unlock(&vs->submit_lock);
	vctx->cmd_count = 0;
	if (!ret && vctx->sync)
		ret = visfx_wait_idle(vs->fd);
	if (ret)
		visfx_hw_failed(vctx, "SUBMIT", ret);
}
