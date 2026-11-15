// SPDX-License-Identifier: MIT
/*
 * HP VISUALIZE-FX5/FX10 clears
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * Card colour buffers: the X solid fill (legoSolid_PolyFillRect) on clearBufferRects' 0xb2c800
 * port; depth / stencil by swrast (doFastZClear values and the Z layout are open).
 */
#include "main/framebuffer.h"
#include "main/macros.h"
#include "swrast/swrast.h"

#include "visfx_context.h"

/* clearBufferRects' trailing run time 0x921124 word is open; the X fill does not write it */
#define VISFX_FILL_DW	(10 * 2 + 2 * 3)

/* the clear colour as a 32 bpp image pixel 0x00RRGGBB */
static uint32_t visfx_clear_pixel(const struct gl_context *ctx)
{
	GLubyte c[3];

	UNCLAMPED_FLOAT_TO_UBYTE(c[0], ctx->Color.ClearColor.f[0]);
	UNCLAMPED_FLOAT_TO_UBYTE(c[1], ctx->Color.ClearColor.f[1]);
	UNCLAMPED_FLOAT_TO_UBYTE(c[2], ctx->Color.ClearColor.f[2]);
	return (uint32_t)c[0] << 16 | (uint32_t)c[1] << 8 | c[2];
}

/* x, y, w, h in GL window coordinates of the buffer */
static bool visfx_fill(struct visfx_context *vctx, struct visfx_renderbuffer *vrb, int x, int y,
		       int w, int h, uint32_t pixel, uint32_t pmask)
{
	struct gl_renderbuffer *rb = &vrb->base.Base;
	const bool whole = !x && !y && w == (int)rb->Width && h == (int)rb->Height &&
			   pmask == 0xffffffff;
	const int cy = visfx_rb_flipped(vrb) ? (int)rb->Height - (y + h) : y;

	if (whole)
		vrb->host_dirty = false;
	else
		visfx_rb_push(vctx, vrb);
	if (!visfx_cmd_space(vctx, VISFX_FILL_DW))
		return false;
	visfx_2d_begin(vctx);
	visfx_reg(vctx, VISFX_OP_MARK, VISFX_OP_BEGIN);
	visfx_reg(vctx, VISFX_PMASK, pmask);
	visfx_reg(vctx, VISFX_FG, pixel);
	visfx_reg(vctx, VISFX_REG_9211E8, 0);
	visfx_reg(vctx, VISFX_DST_BMAP, vrb->bo->bmap);
	visfx_reg(vctx, VISFX_CMD, VISFX_CMD_SOLID);
	visfx_reg(vctx, VISFX_ENGINE_CTRL, 0);
	visfx_reg(vctx, VISFX_PIX_OFFSET, 0);
	/* clip extents to the rectangle; whether the second corner is inclusive is open */
	visfx_out(vctx, VISFX_PKT(2, VISFX_CLIP_MIN));
	visfx_out(vctx, VISFX_XY(x, cy));
	visfx_out(vctx, VISFX_XY(x + w, cy + h));
	visfx_reg(vctx, VISFX_CLIP_REC, 0);
	visfx_out(vctx, VISFX_PKT(2, VISFX_RECT_FILL));
	visfx_out(vctx, VISFX_XY(x, cy));
	visfx_out(vctx, VISFX_XY(w, h));
	visfx_reg(vctx, VISFX_OP_MARK, VISFX_OP_END);
	visfx_rb_card_drawn(vrb);
	return true;
}

/* the colour buffers of mask cleared on the card, the rest left in the returned mask */
static GLbitfield visfx_clear_color_hw(struct gl_context *ctx, GLbitfield mask)
{
	struct visfx_context *vctx = visfx_context(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	const int x = fb->_Xmin, y = fb->_Ymin, w = fb->_Xmax - fb->_Xmin, h = fb->_Ymax - fb->_Ymin;
	const uint32_t pixel = visfx_clear_pixel(ctx);
	unsigned i;

	if (!visfx_has(vctx, VISFX_F_CLEAR))
		return mask;
	for (i = 0; i < fb->_NumColorDrawBuffers; i++) {
		const gl_buffer_index b = fb->_ColorDrawBufferIndexes[i];
		struct visfx_renderbuffer *vrb;
		const unsigned cm = GET_COLORMASK(ctx->Color.ColorMask, i);
		uint32_t pmask = VISFX_PMASK_24;

		if (b == BUFFER_NONE || !(mask & BITFIELD_BIT(b)))
			continue;
		vrb = visfx_renderbuffer(fb->_ColorDrawBuffers[i]);
		if (!visfx_rb_card(vrb))
			continue;
		pmask |= (cm & 1 ? 0x00ff0000 : 0) | (cm & 2 ? 0x0000ff00 : 0) | (cm & 4 ? 0x000000ff : 0);
		/* nothing to write, or nothing inside the scissor */
		if (!(cm & 7) || w <= 0 || h <= 0 || visfx_fill(vctx, vrb, x, y, w, h, pixel, pmask)) {
			mask &= ~BITFIELD_BIT(b);
			if (vrb->winsys && b == BUFFER_FRONT_LEFT)
				vctx->front_dirty = true;
		}
	}
	return mask;
}

void visfx_clear(struct gl_context *ctx, GLbitfield mask)
{
	struct visfx_context *vctx = visfx_context(ctx);

	/* new DRI2 buffers may resize the framebuffer: bounds again */
	visfx_prepare_render(vctx);
	_mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);
	if (mask & BUFFER_BITS_COLOR)
		mask = visfx_clear_color_hw(ctx, mask);
	if (mask)
		_swrast_Clear(ctx, mask);
}
