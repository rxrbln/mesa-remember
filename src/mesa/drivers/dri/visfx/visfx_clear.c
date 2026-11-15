// SPDX-License-Identifier: MIT
/*
 * HP VISUALIZE-FX5/FX10 clears
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * Card buffers: the X solid fill (legoSolid_PolyFillRect) on clearBufferRects' 0xb2c800 port,
 * Z surfaces as 32 bpp pixels depth << 8 | stencil; doFastZClear behind the fastclear feature.
 */
#include "main/framebuffer.h"
#include "main/macros.h"
#include "swrast/swrast.h"

#include "visfx_context.h"

/* clearBufferRects' trailing run time 0x921124 word is open; the X fill does not write it */
#define VISFX_FILL_DW	(11 * 2 + 2 * 3)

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
	/* the clip plane gate only for the screen; private buffers and Z fill ungated */
	visfx_reg(vctx, VISFX_OP_MARK, vrb->bo->bmap == vctx->screen->screen_bmap ? VISFX_OP_BEGIN : 0);
	/* the X fill expects GXcopy in the ROP word, which GL blend state shares (0xd21110 alias) */
	visfx_reg(vctx, VISFX_ROP, 0);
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

/*
 * makeZPixelsReal: a rectangle engine self copy in the resolve mode (gl-buffers.md); the
 * caller's mode, clear word and Z binding are inferred
 */
void visfx_rb_make_real(struct visfx_context *vctx, struct visfx_renderbuffer *vrb)
{
	if (!vrb || !vrb->fast_cleared)
		return;
	vrb->fast_cleared = false;
	if (!visfx_cmd_space(vctx, 11 * 2))
		return;
	visfx_2d_begin(vctx);
	visfx_reg(vctx, VISFX_ROP, 0);
	visfx_reg(vctx, VISFX_FC_MODE, VISFX_FC_RESOLVE);
	visfx_reg(vctx, VISFX_ZBUF(0), vrb->fc_word);
	visfx_reg(vctx, VISFX_CMD, vrb->bo->fmt << 24);
	visfx_reg(vctx, VISFX_SRC_FMT, vrb->bo->fmt << 24);
	visfx_reg(vctx, VISFX_SRC_BMAP, vrb->bo->bmap);
	visfx_reg(vctx, VISFX_DST_BMAP, vrb->bo->bmap);
	visfx_reg(vctx, VISFX_RECT_SIZE2, VISFX_XY(vrb->fc_w, vrb->fc_h));
	visfx_reg(vctx, VISFX_RECT_ORIGIN2, VISFX_XY(vrb->fc_x, vrb->fc_y));
	visfx_reg(vctx, VISFX_RECT_SRC_START, VISFX_XY(vrb->fc_x, vrb->fc_y));
	visfx_reg(vctx, VISFX_FC_MODE, 0);
	visfx_rb_card_drawn(vrb);
}

/* a new Z surface: gate bit 7 and the far plane over all of it before its first binding */
void visfx_rb_z_paint(struct visfx_context *vctx, struct visfx_renderbuffer *vrb)
{
	if (!vrb || vrb->z_painted)
		return;
	vrb->z_painted = visfx_fill(vctx, vrb, 0, 0, vrb->base.Base.Width, vrb->base.Base.Height,
				    VISFX_ZWORD(0xffffff, 0) | VISFX_Z_GATE, 0xffffffff);
}

/* doFastZClear: 0x9211c4 / 0x9211c8 / 0x921108 take the clear word, made real before the next use */
static bool visfx_fast_z_clear(struct visfx_context *vctx, struct visfx_renderbuffer *vrb, int x,
			       int y, int w, int h, uint32_t word)
{
	const int cy = (int)vrb->base.Base.Height - (y + h);

	if (vrb->fast_cleared && (vrb->fc_x != x || vrb->fc_y != cy || vrb->fc_w != w || vrb->fc_h != h))
		visfx_rb_make_real(vctx, vrb);
	if (!visfx_cmd_space(vctx, 3 + 2 + VISFX_FILL_DW))
		return false;
	visfx_2d_begin(vctx);
	/* inferred: the clear word replacing the Z descriptor tags the cleared buffer */
	visfx_out(vctx, VISFX_PKT(2, VISFX_ZBUF(0)));
	visfx_out(vctx, word);
	visfx_out(vctx, word);
	visfx_reg(vctx, VISFX_ZCLEAR, word);
	visfx_shadow_forget(vctx, VISFX_ZCLEAR);
	if (!visfx_fill(vctx, vrb, x, y, w, h, word, 0xffffffff))
		return false;
	vrb->fast_cleared = true;
	vrb->fc_x = x;
	vrb->fc_y = cy;
	vrb->fc_w = w;
	vrb->fc_h = h;
	vrb->fc_word = word;
	return true;
}

/*
 * doFastImageClear (gl-buffers.md round 2): colour descriptor in 0xa008a0 / 0xa008a8, the
 * clear value in 0x9211c4 / 0x9211c8 (inferred, branch choice open), then the fill
 */
static bool visfx_fast_image_clear(struct visfx_context *vctx, struct visfx_renderbuffer *vrb,
				   int x, int y, int w, int h, uint32_t pixel)
{
	const int cy = (int)vrb->base.Base.Height - (y + h);

	if (vrb->fast_cleared && (vrb->fc_x != x || vrb->fc_y != cy || vrb->fc_w != w || vrb->fc_h != h))
		visfx_rb_make_real(vctx, vrb);
	if (!visfx_cmd_space(vctx, 3 + 3 * 2 + VISFX_FILL_DW))
		return false;
	visfx_2d_begin(vctx);
	visfx_out(vctx, VISFX_PKT(2, VISFX_ZBUF(0)));
	visfx_out(vctx, pixel);
	visfx_out(vctx, pixel);
	visfx_reg(vctx, VISFX_DST_DESC, vrb->bo->bmap);
	visfx_reg(vctx, VISFX_SRC_BMAP, vrb->bo->bmap);
	/* the 0x0082ff82 template ORed into 0xa0083c is not applied: its fields are open */
	visfx_reg(vctx, VISFX_FG, pixel);
	if (!visfx_fill(vctx, vrb, x, y, w, h, pixel, 0xffffffff))
		return false;
	vrb->fast_cleared = true;
	vrb->fc_x = x;
	vrb->fc_y = cy;
	vrb->fc_w = w;
	vrb->fc_h = h;
	vrb->fc_word = pixel;
	return true;
}

/* depth / stencil of a Z surface on the card: one fill under the depth / stencil plane masks */
static GLbitfield visfx_clear_ds_hw(struct gl_context *ctx, GLbitfield mask)
{
	struct visfx_context *vctx = visfx_context(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	struct visfx_renderbuffer *ds = visfx_fb_card_ds(vctx, fb);
	const int x = fb->_Xmin, y = fb->_Ymin, w = fb->_Xmax - fb->_Xmin, h = fb->_Ymax - fb->_Ymin;
	const uint32_t word = VISFX_ZWORD((uint32_t)(ctx->Depth.Clear * 16777215.0 + 0.5),
					  ctx->Stencil.Clear & 0xf) | VISFX_Z_GATE;
	uint32_t pmask = VISFX_Z_GATE;
	bool ok;

	if (!ds || !ds->ds)
		return mask;
	if ((mask & BUFFER_BIT_DEPTH) && ctx->Depth.Mask)
		pmask |= 0xffffff00;
	if ((mask & BUFFER_BIT_STENCIL) && fb->Visual.stencilBits)
		pmask |= ctx->Stencil.WriteMask[0] & 0xf;
	if (w <= 0 || h <= 0 || pmask == VISFX_Z_GATE)
		ok = true;
	else if (visfx_has(vctx, VISFX_F_FASTCLEAR) && (pmask & ~VISFX_Z_GATE) == (fb->Visual.stencilBits ? 0xffffff0f : 0xffffff00))
		ok = visfx_fast_z_clear(vctx, ds, x, y, w, h, word);
	else
		ok = visfx_fill(vctx, ds, x, y, w, h, word, pmask);
	return ok ? mask & ~(BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL) : mask;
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
		if (!(cm & 7) || w <= 0 || h <= 0 ||
		    (visfx_has(vctx, VISFX_F_FASTCLEAR) && (cm & 7) == 7 ?
		     visfx_fast_image_clear(vctx, vrb, x, y, w, h, pixel) :
		     visfx_fill(vctx, vrb, x, y, w, h, pixel, pmask))) {
			mask &= ~BITFIELD_BIT(b);
			if (vrb->winsys && visfx_is_front(b))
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
	if (mask & (BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL))
		mask = visfx_clear_ds_hw(ctx, mask);
	if (mask)
		_swrast_Clear(ctx, mask);
}
