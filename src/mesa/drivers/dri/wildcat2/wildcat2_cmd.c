// SPDX-License-Identifier: MIT
/*
 * 3Dlabs Wildcat II command stream: one buffer per submit, self-contained
 * like the vendor ICD's (GA context load, rasteriser state image, GA
 * parameters, primitives, end marker), sent to the FIFO by the kernel.
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "main/context.h"
#include "main/framebuffer.h"
#include "swrast/swrast.h"
#include "util/bitscan.h"
#include "util/u_math.h"
#include "drm-uapi/wildcat2_drm.h"

#include "wildcat2_context.h"

#define WC2_CMD_WORDS	(64 * 1024)
#define WC2_CMD_TAIL	16	/* primitive end + end of submit */

/* GA context image the XP 06.04 ICD prepares at CreateContext (tools/wildcat2/icdgactx.py) */
static const uint32_t wc2_ga_ctx_xp[WC2_GA_CTX_WORDS] = {
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000, 0x3f800000,
	0x3f800000, 0x3f800000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000, 0x3f800000,
	0x3f800000, 0x3f800000, 0x00000000, 0x00000000, 0x3f800000, 0x00000001,
	0x00000000, 0x00000000, 0x00000000, 0x3f800000, 0x00000000, 0x00000000,
	0x3f800000, 0x00000001, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00000000, 0x00000000, 0x3f800000, 0x00000001, 0x00000000, 0x00000000,
	0x00000000, 0x3f800000, 0x00000000, 0x00000000, 0x3f800000, 0x00000001,
	0x00000000, 0x00000000, 0x00000000, 0x3f800000, 0x3e4ccccd, 0x3e4ccccd,
	0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd,
	0x3f4ccccd, 0x3f800000, 0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000,
	0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000, 0x3e4ccccd, 0x3e4ccccd,
	0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000,
	0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000, 0x3e4ccccd, 0x3e4ccccd,
	0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd,
	0x3f4ccccd, 0x3f800000, 0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000,
	0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00001030, 0xffffffff, 0x01ffff81, 0xffffffff, 0x01ffff81, 0xffffffff,
	0x01ffff81, 0xffffffff, 0x01ffff81, 0x0fffffff, 0x03f00000,
};

/* GA context image of the W2K 05.05 ICD (static table 0x1c195948): XP's with w = 1.0 in the
 * four records at 0x280 */
static const uint32_t wc2_ga_ctx_w2k[WC2_GA_CTX_WORDS] = {
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000, 0x3f800000,
	0x3f800000, 0x3f800000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000, 0x3f800000,
	0x3f800000, 0x3f800000, 0x00000000, 0x00000000, 0x3f800000, 0x00000001,
	0x00000000, 0x00000000, 0x00000000, 0x3f800000, 0x00000000, 0x00000000,
	0x3f800000, 0x00000001, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00000000, 0x00000000, 0x3f800000, 0x00000001, 0x00000000, 0x00000000,
	0x00000000, 0x3f800000, 0x00000000, 0x00000000, 0x3f800000, 0x00000001,
	0x00000000, 0x00000000, 0x00000000, 0x3f800000, 0x3e4ccccd, 0x3e4ccccd,
	0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd,
	0x3f4ccccd, 0x3f800000, 0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000,
	0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000, 0x3e4ccccd, 0x3e4ccccd,
	0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000,
	0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000, 0x3e4ccccd, 0x3e4ccccd,
	0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd,
	0x3f4ccccd, 0x3f800000, 0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000,
	0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x3f800000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x3f800000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00001030, 0xffffffff, 0x01ffff81, 0xffffffff, 0x01ffff81, 0xffffffff,
	0x01ffff81, 0xffffffff, 0x01ffff81, 0x0fffffff, 0x03f00000,
};

/*
 * GA words of the ICD's first buffer (probes).  Both wcgga2.img builds take the same
 * routine numbers and parameter map on the Wildcat II path (GASTATE-NOTES.md); the
 * context image follows the ICD of the build.
 */
static const struct wc2_build wc2_builds[] = {
	{ .ucode_words = 3543, .name = "XP 06.04", .ga_ctx = wc2_ga_ctx_xp },
	{ .ucode_words = 3545, .name = "W2K 05.05", .ga_ctx = wc2_ga_ctx_w2k },
};

const struct wc2_build *wc2_find_build(unsigned ucode_words)
{
	unsigned i;

	for (i = 0; i < ARRAY_SIZE(wc2_builds); i++)
		if (wc2_builds[i].ucode_words == ucode_words)
			return &wc2_builds[i];
	return NULL;
}

bool wc2_cmd_init(struct wc2_context *wctx)
{
	wctx->cmd_size = WC2_CMD_WORDS;
	wctx->cmd = malloc(WC2_CMD_WORDS * sizeof(uint32_t));
	wctx->cmd_count = 0;
	wctx->prim = 0;
	wctx->vtx_hdr = -1;
	return wctx->cmd != NULL;
}

void wc2_cmd_fini(struct wc2_context *wctx)
{
	free(wctx->cmd);
	wctx->cmd = NULL;
}

/* rasteriser state image (the ICD's 0040002c block) */
static void wc2_emit_image(struct wc2_context *wctx)
{
	const struct wc2_hwstate *hw = &wctx->hw;
	static const uint8_t g1i[] = { 0, 1, 2, 3, 4, 5, 6, 7, 13, 14, 18 };
	static const uint8_t g3i[] = { 0, 1, 2, 3, 4, 7, 8, 9, 10, 11, 14, 15, 16 };
	static const uint8_t g4i[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 11, 19 };
	unsigned i;

	wc2_out(wctx, WC2_RAST(0x2c));
	wc2_out(wctx, 0x5b000002);
	wc2_out(wctx, 0x5a000000);
	wc2_out(wctx, 0x54ff00ff);
	wc2_out(wctx, 0x610460ff);
	for (i = 0; i < ARRAY_SIZE(g1i); i++)
		wc2_out(wctx, hw->g1[g1i[i]]);
	wc2_out(wctx, 0x6301cf9f);
	/* the ICD's images carry g3[7] bits 20..23; with an alpha or depth function its
	 * register value comes from an explicit write without them */
	for (i = 0; i < ARRAY_SIZE(g3i); i++)
		wc2_out(wctx, hw->g3[g3i[i]] |
			      (g3i[i] == 7 && !(hw->g3[7] & 0x000fffff) ? WC2_G3_7_IMAGE : 0));
	wc2_out(wctx, 0x64080bff);
	for (i = 0; i < ARRAY_SIZE(g4i); i++)
		wc2_out(wctx, hw->g4[g4i[i]]);
	wc2_out(wctx, 0x5a000001);
	wc2_out(wctx, 0x5b000001);
	/* polygon stipple pattern while g1[7] bit 30 is set (0x1c17983d) */
	if (hw->g1[7] & 0x40000000) {
		wc2_out(wctx, WC2_RAST(0x25));
		wc2_out(wctx, 0x5b000002);
		wc2_out(wctx, 0x5a000000);
		wc2_out(wctx, 0x67000000);
		for (i = 0; i < 32; i++)
			wc2_out(wctx, hw->stipple[i]);
		wc2_out(wctx, 0x5a000001);
		wc2_out(wctx, 0x5b000001);
	}
	/* fog table block as the ICD sends it on a mode change (0x1c17b4b4) */
	if (hw->fog_table) {
		wc2_out(wctx, WC2_RAST(0x25));
		wc2_out(wctx, 0x5b000002);
		wc2_out(wctx, 0x5a000000);
		wc2_out(wctx, 0x68000000);
		for (i = 0; i < 32; i++)
			wc2_out(wctx, hw->fog_table[i]);
		wc2_out(wctx, 0x5a000001);
		wc2_out(wctx, 0x5b000001);
	}
}

static void wc2_emit_ga(struct wc2_context *wctx)
{
	const struct wc2_hwstate *hw = &wctx->hw;
	unsigned i;

	wc2_out(wctx, 0x10808006);
	for (i = 0; i < 6; i++)
		wc2_out(wctx, hw->viewport[i]);
	wc2_out(wctx, 0x1c010001);
	wc2_out(wctx, hw->sel100);
	wc2_out(wctx, 0x1c012801);
	wc2_out(wctx, hw->sel128);
	wc2_out(wctx, 0x1c811003);
	for (i = 0; i < 3; i++)
		wc2_out(wctx, hw->sel110[i]);
	/* light model ambient, + the light ambients */
	wc2_out(wctx, 0x1c815003);
	for (i = 0; i < 3; i++)
		wc2_out(wctx, hw->amb150[i]);
	wc2_out(wctx, 0x1c817003);
	for (i = 0; i < 3; i++)
		wc2_out(wctx, hw->amb170[i]);
	wc2_out(wctx, 0x1c01d001);
	wc2_out(wctx, hw->offset);
	/* 0x1c0 word 1 follows g1[7] (stipple, polygon smooth) */
	wc2_out(wctx, 0x1c41c002);
	wc2_out(wctx, 0);
	wc2_out(wctx, hw->g1[7]);
	wc2_out(wctx, 0x1c421002);
	wc2_out(wctx, hw->point);
	wc2_out(wctx, 0x0000000c);
	wc2_out(wctx, 0x10837004);
	for (i = 0; i < 4; i++)
		wc2_out(wctx, hw->sel370[i]);
	wc2_out(wctx, 0x1c019801);
	wc2_out(wctx, hw->sel198);
	wc2_out(wctx, 0x1080b005);
	for (i = 0; i < 5; i++)
		wc2_out(wctx, hw->route[i]);
	wc2_out(wctx, 0x1c016801);
	wc2_out(wctx, hw->sel168);
	wc2_out(wctx, 0x1c40e002);
	wc2_out(wctx, hw->sel0e0[0]);
	wc2_out(wctx, hw->sel0e0[1]);
	wc2_out(wctx, 0x1c40f002);
	wc2_out(wctx, hw->sel0f0[0]);
	wc2_out(wctx, hw->sel0f0[1]);
	wc2_out(wctx, 0x1c019001);
	wc2_out(wctx, hw->sel190);
	/* fog distance terms; the eye matrix 0x220 is a TCL block */
	if (hw->fog_table) {
		wc2_out(wctx, 0x1c41a002);
		wc2_out(wctx, hw->fog_terms[0]);
		wc2_out(wctx, hw->fog_terms[1]);
		wc2_out(wctx, 0x1c41b002);
		wc2_out(wctx, hw->fog_terms[2]);
		wc2_out(wctx, hw->fog_terms[3]);
	}
	wc2_out(wctx, 0x1c413002);
	wc2_out(wctx, hw->sel130[0]);
	wc2_out(wctx, hw->sel130[1]);
	wc2_out(wctx, 0x1c00d801);
	wc2_out(wctx, hw->sel0d8);
	/* colour material select, sent with each state image */
	if (hw->tcl_model) {
		wc2_out(wctx, hw->cm);
		wc2_out(wctx, 0);
	}
	wc2_tcl_emit_blocks(wctx, &wctx->ga, true);
}

/*
 * The W2K bind record's stream (TEXTURE-NOTES sections 2, 8): the level
 * addresses into g2[3 + k], then g2[0], g2[1], g2[2], g2[23]
 */
static void wc2_emit_tex(struct wc2_context *wctx)
{
	const struct wc2_hwstate *hw = &wctx->hw;
	unsigned k, n = util_bitcount(hw->tex_levels);

	if (!hw->tex)
		return;
	wc2_out(wctx, WC2_RAST(1 + 1 + n + 1 + 5));
	wc2_out(wctx, 0x54010001);
	wc2_out(wctx, 0x62000000 | hw->tex_levels << 3);
	for (k = 0; k < 16; k++)
		if (hw->tex_levels & 1u << k)
			wc2_out(wctx, hw->tex_addr[k]);
	wc2_out(wctx, 0x54ff00ff);
	wc2_out(wctx, 0x62800007);
	for (k = 0; k < 4; k++)
		wc2_out(wctx, hw->g2[k]);
}

#define WC2_IMAGE_WORDS	(1 + 0x2c + 2 * (1 + 0x25))
#define WC2_GA_WORDS	(74 + 2 + 23 + 2 + WC2_TCL_WORDS)
#define WC2_TEX_WORDS	25

/* first words of a buffer: GA context, state image, GA parameters */
static void wc2_prologue(struct wc2_context *wctx)
{
	const struct wc2_build *b = wctx->screen->build;

	wc2_out(wctx, WC2_GA_CTX_LOAD);
	memcpy(wctx->cmd + wctx->cmd_count, b->ga_ctx, WC2_GA_CTX_WORDS * sizeof(uint32_t));
	wctx->cmd_count += WC2_GA_CTX_WORDS;
	wc2_emit_image(wctx);
	wc2_out(wctx, 0x51000000);
	wc2_out(wctx, 0);
	wc2_emit_tex(wctx);
	wc2_emit_ga(wctx);
	wctx->hw_dirty = false;
	wctx->color_valid = false;
	wctx->tc_valid = false;
}

static void wc2_submit(struct wc2_context *wctx, bool end_words)
{
	struct drm_wildcat2_submit s = {
		.words = (uintptr_t)wctx->cmd,
		.count = wctx->cmd_count,
	};
	static const uint32_t end[] = {
		WC2_RAST(6), WC2_RAST_OPEN, 0x63800000, 0, WC2_RAST_CLOSE,
	};

	if (end_words) {
		memcpy(wctx->cmd + wctx->cmd_count, end, sizeof(end));
		s.count += ARRAY_SIZE(end);
	}
	if (getenv("WILDCAT2_DUMP")) {
		FILE *f = fopen(getenv("WILDCAT2_DUMP"), "a");
		unsigned i;

		for (i = 0; f && i < s.count; i++)
			fprintf(f, "%08x%c", wctx->cmd[i], i % 8 == 7 ? '\n' : ' ');
		if (f) {
			fputc('\n', f);
			fclose(f);
		}
	}
	if (drmIoctl(wctx->screen->fd, DRM_IOCTL_WILDCAT2_SUBMIT, &s))
		fprintf(stderr, "wildcat2: submit of %u words failed: %s\n", s.count, strerror(errno));
	wctx->cmd_count = 0;
	wctx->vtx_hdr = -1;
	wctx->hw_dirty = true;
	wctx->hw_pending = true;
}

void wc2_cmd_flush(struct wc2_context *wctx)
{
	if (!wctx->cmd_count)
		return;
	wc2_prim_end(wctx);
	wc2_submit(wctx, true);
}

/* the buffer as the ICD hands its imaging DrawPixels to wcgdd: no end packet
 * after the image stream (CONV-NOTES "Flow")
 */
void wc2_cmd_flush_image(struct wc2_context *wctx)
{
	if (wctx->cmd_count)
		wc2_submit(wctx, false);
}

/*
 * The vendor's GL barrier (wcgdd occlusion sync, W2K 0x94292; SYNC-NOTES):
 * a 1x1 read under the unit select 54ff01ff with g1[0] = 0, its read-back
 * word collected through the READ ioctl, then the bracket closed.  The FIFO
 * and unit status alone do not cover the geometry processor; a read issued
 * under the GL state's 54ff00ff stalls the unit (bus error on 0x4010).
 */
void wc2_cmd_finish(struct wc2_context *wctx)
{
	static const uint32_t sync[] = {
		WC2_RAST(0xd), WC2_RAST_OPEN, 0x54ff01ff, 0x51000000, 0x61000001, 0,
		0x41001000, 0, 0x00010001, 0x51000000, 0x51000000, 0x51000000, 0x51000000,
	};
	static const uint32_t close[] = { WC2_RAST(2), WC2_RAST_CLOSE };
	struct drm_wildcat2_submit s = { .words = (uintptr_t)close, .count = ARRAY_SIZE(close) };
	struct drm_wildcat2_wait w = { .flags = WILDCAT2_WAIT_IDLE | WILDCAT2_WAIT_CPU, .timeout_ms = 2000 };
	uint32_t v;
	struct drm_wildcat2_read rd = {
		.words = (uintptr_t)sync, .count = ARRAY_SIZE(sync), .nread = 1, .data = (uintptr_t)&v,
	};

	wc2_cmd_flush(wctx);
	if (!wctx->hw_pending)
		return;
	/* the barrier, then the board's aperture read buffer refreshed for the CPU */
	if (drmIoctl(wctx->screen->fd, DRM_IOCTL_WILDCAT2_READ, &rd) ||
	    drmIoctl(wctx->screen->fd, DRM_IOCTL_WILDCAT2_SUBMIT, &s) ||
	    drmIoctl(wctx->screen->fd, DRM_IOCTL_WILDCAT2_WAIT, &w))
		fprintf(stderr, "wildcat2: pipeline sync failed: %s\n", strerror(errno));
	wctx->hw_pending = false;
}

/* room for n words in this buffer; a full buffer is sent, the primitive reopened */
void wc2_cmd_space(struct wc2_context *wctx, unsigned n)
{
	uint32_t prim = wctx->prim;

	if (wctx->cmd_count &&
	    wctx->cmd_count + n + WC2_CMD_TAIL + WC2_IMAGE_WORDS + WC2_TEX_WORDS + WC2_GA_WORDS >
	    wctx->cmd_size) {
		wc2_cmd_flush(wctx);
	}
	if (!wctx->cmd_count)
		wc2_prologue(wctx);
	if (prim && !wctx->prim)
		wc2_prim_begin(wctx, prim);
}

/* state changes go between primitives, as the ICD sends them */
void wc2_emit_state(struct wc2_context *wctx)
{
	if (!wctx->hw_dirty)
		return;
	wc2_cmd_space(wctx, WC2_IMAGE_WORDS + WC2_TEX_WORDS + WC2_GA_WORDS);
	if (!wctx->hw_dirty)
		return;
	wc2_prim_end(wctx);
	wc2_emit_image(wctx);
	wc2_emit_tex(wctx);
	wc2_emit_ga(wctx);
	wctx->hw_dirty = false;
	wctx->edge = -1;
}

void wc2_prim_begin(struct wc2_context *wctx, uint32_t begin)
{
	if (wctx->prim == begin)
		return;
	wc2_prim_end(wctx);
	wc2_out(wctx, begin);
	wctx->prim = begin;
	/* begin bits 12..15 hold the GL mode */
	wctx->vtx_word = wctx->hw.vtx_hdr[MIN2(begin >> 12 & 0xf, GL_POLYGON)];
}

void wc2_prim_end(struct wc2_context *wctx)
{
	if (!wctx->prim)
		return;
	wc2_out(wctx, WC2_GA_END);
	wctx->prim = 0;
	wctx->vtx_hdr = -1;
}

/* colour and texture coordinates are current attributes; vertices without a change share one packet */
void wc2_emit_vertex(struct wc2_context *wctx, const GLfloat *pos, uint32_t color,
		     const GLfloat *tc)
{
	if (tc && (!wctx->tc_valid || memcmp(wctx->tc, tc, wctx->tc_size * sizeof(GLfloat)))) {
		unsigned i;

		wc2_out(wctx, WC2_ATTR_TEX(wctx->tc_size));
		for (i = 0; i < wctx->tc_size; i++)
			wc2_out(wctx, fui(tc[i]));
		memcpy(wctx->tc, tc, wctx->tc_size * sizeof(GLfloat));
		wctx->tc_valid = true;
		wctx->vtx_hdr = -1;
	}
	if (!wctx->color_valid || wctx->color != color) {
		wc2_out(wctx, WC2_ATTR_COLOR_UB);
		wc2_out(wctx, color);
		wctx->color = color;
		wctx->color_valid = true;
		wctx->vtx_hdr = -1;
	}
	if (wctx->vtx_hdr >= 0 && (wctx->cmd[wctx->vtx_hdr] & 0x1ff) < wctx->vtx_max &&
	    (wctx->cmd[wctx->vtx_hdr] & ~0x1ffu) == wctx->vtx_word) {
		wctx->cmd[wctx->vtx_hdr]++;
	} else {
		wctx->vtx_hdr = wctx->cmd_count;
		wc2_out(wctx, wctx->vtx_word | 1);
	}
	wc2_out(wctx, fui(pos[0]));
	wc2_out(wctx, fui(pos[1]));
	wc2_out(wctx, fui(pos[2]));
	wc2_out(wctx, fui(pos[3]));
}

/*
 * wcgdd clear (GL3D-NOTES, 0x42466): a solid fill per rectangle writes colour,
 * depth and stencil of the same pixels under their write enables.
 */
void wc2_clear(struct gl_context *ctx, GLbitfield mask)
{
	struct wc2_context *wctx = wc2_context(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	GLbitfield hw = 0;
	uint32_t g3_7 = 0, g3_9 = 0, g3_15 = 0, colour = 0, depth = 0;
	int x0 = fb->_Xmin, x1 = fb->_Xmax, y0 = fb->_Ymin, y1 = fb->_Ymax;
	GLubyte c[4];
	int i;

	wc2_validate(ctx);
	x0 = fb->_Xmin;
	x1 = fb->_Xmax;
	y0 = fb->_Ymin;
	y1 = fb->_Ymax;
	if (!(wctx->fallback & ~(WC2_FALLBACK_TEXTURE | WC2_FALLBACK_FOG | WC2_FALLBACK_RASTER |
				 WC2_FALLBACK_POINT | WC2_FALLBACK_SPECULAR | WC2_FALLBACK_BLEND)))
		hw = mask & (BUFFER_BIT_BACK_LEFT | BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL);
	if (!fb->Visual.depthBits)
		hw &= ~BUFFER_BIT_DEPTH;
	if (!fb->Visual.stencilBits)
		hw &= ~BUFFER_BIT_STENCIL;
	if (hw && x0 < x1 && y0 < y1) {
		if (hw & BUFFER_BIT_BACK_LEFT) {
			g3_15 = wctx->hw.g3[15];
			for (i = 0; i < 4; i++)
				UNCLAMPED_FLOAT_TO_UBYTE(c[i], ctx->Color.ClearColor.f[i]);
			colour = c[0] | c[1] << 8 | c[2] << 16 | (uint32_t)c[3] << 24;
		}
		if (hw & BUFFER_BIT_DEPTH) {
			g3_7 = ctx->Depth.Mask ? WC2_G3_DEPTH_WRITE : 0;
			depth = (uint32_t)(ctx->Depth.Clear * 4294967040.0) & 0xffffff00;
		}
		if (hw & BUFFER_BIT_STENCIL)
			g3_9 = (ctx->Stencil.Clear & 0xff) | (ctx->Stencil.WriteMask[0] & 0xff) << 8;

		wc2_cmd_space(wctx, 22);
		wc2_prim_end(wctx);
		wc2_out(wctx, WC2_RAST(0x16));
		wc2_out(wctx, 0x5b000002);
		wc2_out(wctx, 0x5a000000);
		wc2_out(wctx, 0x54ff01ff);
		wc2_out(wctx, 0x61081001);
		wc2_out(wctx, 0);
		wc2_out(wctx, depth);
		wc2_out(wctx, colour);
		wc2_out(wctx, 0x6300c280);
		wc2_out(wctx, g3_7);
		wc2_out(wctx, g3_9);
		wc2_out(wctx, 0x00330000);
		wc2_out(wctx, g3_15);
		wc2_out(wctx, 0x64000303);
		wc2_out(wctx, 0);
		wc2_out(wctx, 0);
		wc2_out(wctx, 0x00030000);
		wc2_out(wctx, WC2_G4_9_CLEAR_BACK | WC2_G4_9_DISPLAYED(wctx->target ^ 1));
		/* screen coordinates, top down */
		wc2_out(wctx, 0x11000000);
		wc2_out(wctx, (uint32_t)(wctx->oy + fb->Height - y1) << 16 | (wctx->ox + x0));
		wc2_out(wctx, (uint32_t)(y1 - y0) << 16 | (x1 - x0));
		wc2_out(wctx, 0x5a000001);
		wc2_out(wctx, 0x5b000001);
		/* the fill changed g1[0], g3 and g4: the next draw sends its state again */
		wctx->hw_dirty = true;
		mask &= ~hw;
	}
	if ((mask & BUFFER_BIT_ACCUM) && wc2_accum_clear(ctx))
		mask &= ~BUFFER_BIT_ACCUM;
	if (mask)
		_swrast_Clear(ctx, mask);
}
