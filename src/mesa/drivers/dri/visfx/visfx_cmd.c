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
#include "util/hash_table.h"
#include "visfx_context.h"

#define VISFX_CMD_INITIAL	1024
#define VISFX_CMD_DEFAULT_MAX	(64 * 1024)
/* about a FIFO drain (2048 entries) of card time is built faster than the card takes it */
#define VISFX_VERT_BATCH_DW	2048
/* room kept beyond max_dw: the 2D restore of visfx_3d_end, 0x9211d8, 0x9211e8, 0x92113c */
#define VISFX_CMD_TAIL_DW	(VISFX_3D_END_DW + 6)

struct visfx_shadow_ent {
	uint32_t hdr;		/* count, flags, register; 0: forgotten */
	uint32_t off;		/* data words in vctx->sh_w */
};

#define VISFX_SHX_EMPTY		0
#define VISFX_SHX_DELETED	1

static inline unsigned visfx_shx_slot(const struct visfx_context *vctx, uint32_t reg)
{
	return ((reg >> 2) * 2654435761u) & (vctx->shx_size - 1);
}

/* the slot of reg, or of the empty key ending its probe run */
static unsigned visfx_shx_probe(const struct visfx_context *vctx, uint32_t reg)
{
	unsigned i = visfx_shx_slot(vctx, reg);

	while (vctx->shx_key[i] != reg + 4 && vctx->shx_key[i] != VISFX_SHX_EMPTY)
		i = (i + 1) & (vctx->shx_size - 1);
	return i;
}

static bool visfx_shx_resize(struct visfx_context *vctx, unsigned size)
{
	uint32_t *key = calloc(size, sizeof(*key)), *val = malloc(size * sizeof(*val));
	uint32_t *okey = vctx->shx_key, *oval = vctx->shx_val;
	const unsigned osize = vctx->shx_size;
	unsigned i, j;

	if (!key || !val) {
		free(key);
		free(val);
		return false;
	}
	vctx->shx_key = key;
	vctx->shx_val = val;
	vctx->shx_size = size;
	vctx->shx_used = 0;
	for (i = 0; i < osize; i++) {
		if (okey[i] <= VISFX_SHX_DELETED)
			continue;
		j = visfx_shx_probe(vctx, okey[i] - 4);
		key[j] = okey[i];
		val[j] = oval[i];
		vctx->shx_used++;
	}
	free(okey);
	free(oval);
	return true;
}

static void visfx_shx_insert(struct visfx_context *vctx, uint32_t reg, uint32_t v)
{
	unsigned i, slot;

	if ((vctx->shx_used + 1) * 4 > vctx->shx_size * 3) {
		unsigned live = 0, size = vctx->shx_size;

		for (i = 0; i < vctx->shx_size; i++)
			live += vctx->shx_key[i] > VISFX_SHX_DELETED;
		/* deleted slots dropped; doubled only when the live entries need it */
		if ((live + 1) * 2 > size)
			size *= 2;
		if (!visfx_shx_resize(vctx, MAX2(256, size)))
			return;
	}
	/* the key's slot, else the first deleted slot of its probe run */
	i = slot = visfx_shx_slot(vctx, reg);
	while (vctx->shx_key[i] != reg + 4 && vctx->shx_key[i] != VISFX_SHX_EMPTY) {
		if (vctx->shx_key[i] == VISFX_SHX_DELETED && vctx->shx_key[slot] != VISFX_SHX_DELETED)
			slot = i;
		i = (i + 1) & (vctx->shx_size - 1);
	}
	if (vctx->shx_key[i] == VISFX_SHX_EMPTY) {
		if (vctx->shx_key[slot] != VISFX_SHX_DELETED) {
			slot = i;
			vctx->shx_used++;
		}
	} else {
		slot = i;
	}
	vctx->shx_key[slot] = reg + 4;
	vctx->shx_val[slot] = v;
}

/* entries keep the order of their first send; the index maps a register to entry + 1 */
static struct visfx_shadow_ent *visfx_shadow_find(struct visfx_context *vctx, uint32_t reg)
{
	unsigned i;

	if (!vctx->shx_size)
		return NULL;
	i = visfx_shx_probe(vctx, reg);
	return vctx->shx_key[i] == reg + 4 ? &vctx->sh[vctx->shx_val[i] - 1] : NULL;
}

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
	vctx->max_dw = (vctx->screen->max_submit_dw ? (unsigned)MIN2(vctx->screen->max_submit_dw, 1u << 24)
						    : VISFX_CMD_DEFAULT_MAX) - VISFX_CMD_TAIL_DW;
	vctx->vert_dw = MIN2(vctx->max_dw, getenv("VISFX_BATCH_DW") ? (unsigned)atoi(getenv("VISFX_BATCH_DW")) :
							       VISFX_VERT_BATCH_DW);
	if (vctx->vert_dw < 256)
		vctx->vert_dw = MIN2(vctx->max_dw, 256);
	vctx->cmd_count = 0;
	return visfx_shx_resize(vctx, 256) &&
	       visfx_grow(&vctx->cmd, &vctx->cmd_size, MIN2(VISFX_CMD_INITIAL, vctx->max_dw),
			  vctx->max_dw);
}

void visfx_cmd_fini(struct visfx_context *vctx)
{
	if (vctx->screen->last_ctx == vctx)
		vctx->screen->last_ctx = NULL;
	free(vctx->shx_key);
	free(vctx->shx_val);
	vctx->shx_key = vctx->shx_val = NULL;
	vctx->shx_size = vctx->shx_used = 0;
	free(vctx->cmd);
	free(vctx->sh);
	free(vctx->sh_w);
	free(vctx->rst);
	free(vctx->fan_list);
	vctx->fan_list = NULL;
	vctx->fan_size = 0;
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
		need += vctx->sh[i].hdr ? 1 + VISFX_PKT_COUNT(vctx->sh[i].hdr) : 0;
	if (!need || need > vctx->max_dw ||
	    !visfx_grow(&vctx->rst, &vctx->rst_size, need, vctx->max_dw))
		return;
	for (i = 0; i < vctx->nsh; i++) {
		const unsigned n = VISFX_PKT_COUNT(vctx->sh[i].hdr);

		if (!vctx->sh[i].hdr)
			continue;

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
	/* plus the lazy 2D restore a following visfx_2d_begin writes into the reserved room */
	if (vctx->cmd_count + ndw + VISFX_3D_END_DW > vctx->cmd_size &&
	    !visfx_grow(&vctx->cmd, &vctx->cmd_size, vctx->cmd_count + ndw + VISFX_3D_END_DW,
			vctx->max_dw + VISFX_CMD_TAIL_DW)) {
		visfx_cmd_flush(vctx, 0);
		if (ndw > vctx->cmd_size)
			return false;
	}
	if (!vctx->cmd_count)
		visfx_restore_snapshot(vctx);
	return !vctx->hw_dead;
}

void visfx_shadow_forget(struct visfx_context *vctx, uint32_t reg)
{
	struct visfx_shadow_ent *e = visfx_shadow_find(vctx, reg);

	if (!e)
		return;
	e->hdr = 0;
	vctx->shx_key[visfx_shx_probe(vctx, reg)] = VISFX_SHX_DELETED;
	vctx->sh_dead++;
}

/* forgotten entries and their words dropped, the index rebuilt */
static bool visfx_shadow_compact(struct visfx_context *vctx, unsigned extra_words)
{
	uint32_t *pool = NULL;
	unsigned size = 0, used = 0, i, n = 0;

	for (i = 0; i < vctx->nsh; i++)
		used += VISFX_PKT_COUNT(vctx->sh[i].hdr);
	if (!visfx_grow(&pool, &size, used + extra_words + 64, 1u << 24))
		return false;
	memset(vctx->shx_key, 0, vctx->shx_size * sizeof(*vctx->shx_key));
	vctx->shx_used = 0;
	for (used = 0, i = 0; i < vctx->nsh; i++) {
		const unsigned m = VISFX_PKT_COUNT(vctx->sh[i].hdr);

		if (!vctx->sh[i].hdr)
			continue;
		memcpy(pool + used, vctx->sh_w + vctx->sh[i].off, m * sizeof(uint32_t));
		vctx->sh[n].hdr = vctx->sh[i].hdr;
		vctx->sh[n].off = used;
		visfx_shx_insert(vctx, VISFX_PKT_REG(vctx->sh[n].hdr), n + 1);
		used += m;
		n++;
	}
	free(vctx->sh_w);
	vctx->sh_w = pool;
	vctx->sh_w_size = size;
	vctx->nsh_w = used;
	vctx->nsh = n;
	vctx->sh_dead = 0;
	return true;
}

/* words in the tail room beyond the reserved command space */
bool visfx_cmd_room(struct visfx_context *vctx, unsigned ndw)
{
	return vctx->cmd_count + ndw <= vctx->cmd_size ||
	       visfx_grow(&vctx->cmd, &vctx->cmd_size, vctx->max_dw + VISFX_CMD_TAIL_DW,
			  vctx->max_dw + VISFX_CMD_TAIL_DW);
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

	e = visfx_shadow_find(vctx, VISFX_PKT_REG(hdr));
	if (!always && e && e->hdr == hdr && !memcmp(vctx->sh_w + e->off, w, n * sizeof(uint32_t)))
		return;
	visfx_out(vctx, hdr);
	for (i = 0; i < n; i++)
		visfx_out(vctx, w[i]);
	if (!e || VISFX_PKT_COUNT(e->hdr) != n) {
		if (e)
			visfx_shadow_forget(vctx, VISFX_PKT_REG(hdr));
		/* forgotten entries and replaced words are reclaimed by a compaction */
		if ((vctx->nsh_w + n > vctx->sh_w_size || vctx->sh_dead > vctx->nsh / 2 + 16) &&
		    !visfx_shadow_compact(vctx, n))
			return;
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
		visfx_shx_insert(vctx, VISFX_PKT_REG(hdr), vctx->nsh);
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
	/* X's 2D: the 3D state off, fbm 2 back in 0x92113c after a private Z */
	visfx_3d_end(vctx);
	if (vctx->fc_tags_on && visfx_cmd_room(vctx, 2)) {
		visfx_reg(vctx, VISFX_FC_MODE, 0);
		visfx_shadow_forget(vctx, VISFX_FC_MODE);
		vctx->fc_tags_on = false;
	}
	if (vctx->z_bound && visfx_cmd_room(vctx, 4)) {
		visfx_reg(vctx, VISFX_REG_9211E8, 0);
		visfx_reg(vctx, VISFX_ZBIND, (uint32_t)vs->clip_bmap);
		vctx->z_bound = false;
		visfx_shadow_forget(vctx, VISFX_REG_9211E8);
	}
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
	if (!ret) {
		const uint64_t t0 = vctx->stats ? visfx_ns() : 0;

		ret = visfx_submit(vctx, vctx->cmd, vctx->cmd_count, vctx->rst, vctx->rst_count, flags);
		if (vctx->stats)
			vctx->st_submit_ns += visfx_ns() - t0;
	}
	vctx->st_submits++;
	memset(vctx->att_hdr, 0, sizeof(vctx->att_hdr));
	vctx->st_dw += vctx->cmd_count;
	vs->last_ctx = vctx;
	simple_mtx_unlock(&vs->submit_lock);
	vctx->cmd_count = 0;
	if (!ret && vctx->sync)
		ret = visfx_wait_idle(vs->fd);
	if (ret)
		visfx_hw_failed(vctx, "SUBMIT", ret);
}
