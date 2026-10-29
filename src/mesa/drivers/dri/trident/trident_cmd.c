// SPDX-License-Identifier: MIT
/*
 * Trident 3DImage 9750/9850 graphics-engine command emission.
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * See docs/trident-3d/{2D-NOTES,3D-NOTES}.md for the register semantics.
 * The engine is a unified 2D/3D GE; all ops are a stream of latch writes
 * followed by a write to the fire register (0x2124 for 2D/prim, or a trigger).
 */
#include "trident_cmd.h"

/* ---------------- 2D (VERIFIED against the vendor .drv + tridentfb) -------- */

void tr_2d_setup(struct tr_cmd *c, uint32_t dst_base, uint32_t pitch, int bpp_sel)
{
	tr_emit(c, TGE_CMD, TGE_OP_DSTBPP(bpp_sel));
	tr_emit(c, TGE_CMD, TGE_OP_STATE);
	tr_emit(c, TGE_COLOR_FG, 0);
	tr_emit(c, TGE_COLOR_BG, 0);
	tr_emit(c, TGE_P2, 0);
	tr_emit(c, TGE_P3, 0);
	tr_emit(c, TGE_CMD, TGE_OP_FILL | (pitch << 16) | pitch);
	tr_emit(c, TGE_SRC_BASE, 0);
	tr_emit(c, TGE_DST_BASE, dst_base);
	tr_emit(c, TGE_CMD, 0x10000000u);
}

void tr_2d_fill(struct tr_cmd *c, uint32_t color, int x, int y, int w, int h,
		uint8_t rop)
{
	tr_emit(c, TGE_CMD, TGE_OP_STATE);
	if (rop != TGE_ROP_PATCOPY)
		tr_emit(c, TGE_CMD, TGE_OP_ROP(rop));
	tr_emit(c, TGE_DST2, ((y + h - 1) << 16) | (x + w - 1));
	tr_emit(c, TGE_DST1, (y << 16) | x);
	tr_emit(c, TGE_COLOR_FG, color);
	tr_emit(c, TGE_MODE, TGE_FIRE | TGE_FIRE_SOLID);
}

void tr_2d_copy(struct tr_cmd *c, uint32_t src_base, uint32_t dst_base,
		int sx, int sy, int dx, int dy, int w, int h, uint8_t rop)
{
	uint32_t cmd = TGE_FIRE | TGE_FIRE_BLIT;

	tr_emit(c, TGE_SRC_BASE, src_base);
	tr_emit(c, TGE_DST_BASE, dst_base);
	tr_emit(c, TGE_CMD, TGE_OP_STATE);

	/* overlap: run backwards when the copy moves forward in memory */
	if (dy > sy || (dy == sy && dx > sx))
		cmd |= TGE_FIRE_REVERSE;

	tr_emit(c, TGE_SRC2, ((sy + h - 1) << 16) | (sx + w - 1));
	tr_emit(c, TGE_SRC1, (sy << 16) | sx);
	tr_emit(c, TGE_DST2, ((dy + h - 1) << 16) | (dx + w - 1));
	tr_emit(c, TGE_DST1, (dy << 16) | dx);
	if (rop != TGE_ROP_SRCCOPY)
		tr_emit(c, TGE_CMD, TGE_OP_ROP(rop));
	tr_emit(c, TGE_MODE, cmd);
}

/* ---------------- 3D (rasterizer only; caller performs T&L) --------------- */

void tr_3d_target(struct tr_cmd *c, uint32_t rt_base, int bpp_sel)
{
	tr_emit(c, TGE_CMD, TGE_OP_DSTBPP(bpp_sel));
	tr_emit(c, TGE_COLOR_FG, rt_base);	/* 0x2144 = render-target addr (3D) */
}

/*
 * CPU-push triangle (<=3 vertices), the immediate path of docs/3D-NOTES.md
 * section on the 0x21C0-0x21D4 vertex record.  The per-vertex group is written
 * once per vertex; 0x21D4 = (Y<<16)|X and 0x21CC = (V<<16)|U are the always-on
 * registers.  OPEN (needs an on-hw trace, see 3D-NOTES): the exact diffuse-
 * colour vs u/v split of 0x21CC/0x21D0 and the 0x21C0 setup-mode bits for a
 * given topology.  The encoding below is the best-known layout and is expected
 * to need tuning on hardware; it is isolated here so only this function moves.
 */
void tr_3d_triangle(struct tr_cmd *c, const struct tr_vertex v[3],
		    int textured, int perspective)
{
	int i;

	tr_emit(c, TGE_V_MODE, 0x00000000u);	/* setup mode word (topology) TODO */
	for (i = 0; i < 3; i++) {
		tr_emit(c, TGE_V_P0, (uint32_t)v[i].argb);	/* z/colour param, gated */
		if (textured)
			tr_emit(c, TGE_V_P1, 0);
		tr_emit(c, TGE_V_UV,
			((uint32_t)(v[i].v & 0xffff) << 16) | (v[i].u & 0xffff));
		if (perspective)
			tr_emit(c, TGE_V_W, (uint32_t)v[i].w);
		tr_emit(c, TGE_V_XY,
			((uint32_t)(v[i].y & 0xffff) << 16) | (v[i].x & 0xffff));
	}
	tr_emit(c, TGE_MODE, TGE_FIRE_PRIM);	/* fire the primitive */
}
