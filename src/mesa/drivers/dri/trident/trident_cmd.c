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

/*
 * Mono-to-colour expand (text / image blit) with ROP, the VERIFIED sequence of
 * docs/trident-3d/2D-NOTES "Color-expand": bg->0x2148, fg->0x2144, the
 * 0x84000000 mono latch, dst rect, ROP, then fire 0x80400000|0x400 with the
 * source bit phase in bits 20:18.  The 1bpp source lives at src_base (0x216C);
 * the exact host-data delivery channel for that bitmap is [OPEN] in the RE
 * (verify on hw), so a caller must stage the mask in VRAM/AGP for now.
 */
void tr_2d_colorexpand(struct tr_cmd *c, uint32_t fg, uint32_t bg,
		       uint32_t src_base, int src_phase,
		       int dx, int dy, int w, int h, uint8_t rop)
{
	tr_emit(c, TGE_COLOR_BG, bg);
	tr_emit(c, TGE_COLOR_FG, fg);
	tr_emit(c, TGE_CMD, TGE_OP_MONO);
	tr_emit(c, TGE_SRC_BASE, src_base);
	tr_emit(c, TGE_DST2, ((dy + h - 1) << 16) | (dx + w - 1));
	tr_emit(c, TGE_DST1, (dy << 16) | dx);
	tr_emit(c, TGE_CMD, TGE_OP_ROP(rop));
	tr_emit(c, TGE_MODE, TGE_FIRE | TGE_FIRE_BLIT | TGE_FIRE_PHASE(src_phase));
}

/* ---------------- 3D (rasterizer only; caller performs T&L) --------------- */

void tr_3d_target(struct tr_cmd *c, uint32_t rt_base, int bpp_sel)
{
	tr_emit(c, TGE_CMD, TGE_OP_DSTBPP(bpp_sel));
	tr_emit(c, TGE_COLOR_FG, rt_base);	/* 0x2144 = render-target addr (3D) */
}

/*
 * Bind a texture.  The register order and sources are RE'd from the vendor
 * bind path (fn 0xB00C6F00): base->0x217C, control->0x2128, format->0x2120
 * (state-load), dims->0x2130; the object fields are the verified [V] §2.1-2.3
 * layout, so the caller builds struct tr_texture from the GL texture.  Trace-
 * still-needed: the mip chain (0x2180 levels), palette upload (0x2170/74/78)
 * and the 0x2110 scale - and texturing overall waits on the second-texcoord
 * feed (see tr_3d_triangle), so the Mesa driver keeps texture on swrast until
 * an on-card trace; this emitter is the ready HW path for that bring-up.
 */
void tr_3d_tex(struct tr_cmd *c, const struct tr_texture *t)
{
	tr_emit(c, TGE_TEX_BASE, t->base);
	tr_emit(c, TGE_TEX_CTRL, t->control);
	tr_emit(c, TGE_TEX_FMT, t->format_desc);	/* 0x2120 state-load */
	tr_emit(c, TGE_TEX_DIM, t->dims);
}

/*
 * CPU-push triangle, the immediate path of the verified [V] per-vertex
 * register map in docs/trident-3d/3D-NOTES §1.2/1.3.  Per-vertex writes and
 * their gates:
 *   0x21C4 Z/depth       when zenable (GL depth test)
 *   0x21C8 colour        specular when textured, diffuse on the no-texture
 *                        short path (§1.2 0xB00CD4B9: untextured emits only
 *                        0x21C8 then 0x21D4)
 *   0x21CC (V<<16)|U two 16-bit texcoords   when textured
 *   0x21D0 W/RHW         when perspective
 *   0x21D4 (Y<<16)|X     always
 *
 * 0x21CC carries BOTH texture coordinates: the vendor writer (fn 0xB00CD3BB)
 * packs word[v+0x1C] | ([v+0x20]<<16) from two separate float interpolants the
 * setup produces at v+0x18 and v+0x1C, and the chip has both WRAPU (id5) and
 * WRAPV (id6) states - so it takes two coords, and 0x21CC is where u (low) and
 * v (high) go.  Diffuse colour is always 0x21C8 ([v+0x14], the only colour
 * write on the untextured short path).  The per-coord 16-bit fixed-point scale
 * is the on-card tune (here: the low 16 of each 16.16 texcoord).
 * 0x21C0 = ([0xB0107818] & ~0xC00) | 0x300 (verified): the forced 0x300 is
 * emitted; the slope-ordering class the classifier ORs into that global
 * (§1.4) is a HW-setup refinement left for an on-card trace.
 */
void tr_3d_triangle(struct tr_cmd *c, const struct tr_vertex v[3],
		    int textured, int perspective, int zenable)
{
	int i;

	tr_emit(c, TGE_V_MODE, 0x00000300u);
	for (i = 0; i < 3; i++) {
		uint32_t xy = ((uint32_t)(v[i].y & 0xffff) << 16) |
			      (v[i].x & 0xffff);

		if (!textured) {
			/* verified short path: colour then position only */
			tr_emit(c, TGE_V_CSPEC, (uint32_t)v[i].argb);
			tr_emit(c, TGE_V_XY, xy);
			continue;
		}
		if (zenable)
			tr_emit(c, TGE_V_Z, (uint32_t)v[i].z);
		tr_emit(c, TGE_V_UV,	/* (V<<16)|U, low 16 of each 16.16 */
			((uint32_t)(v[i].v & 0xffff) << 16) | (v[i].u & 0xffff));
		if (perspective)
			tr_emit(c, TGE_V_W, (uint32_t)v[i].w);
		tr_emit(c, TGE_V_XY, xy);
	}
	tr_emit(c, TGE_MODE, TGE_FIRE_PRIM);	/* fire the primitive */
}
