// SPDX-License-Identifier: MIT
/*
 * HP VISUALIZE-FX5/FX10 pixel rectangles on the 2D engine
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * CopyPixels as legoFbToFb_FullDepthBlt, DrawPixels as an XFER of the rectangle, Bitmap as
 * legoVm1ToFb_TransBgExpandBlt (x-2d.md); swrast for fragment operations the 2D engine lacks.
 */
#include <stdlib.h>
#include <string.h>

#include "main/mtypes.h"
#include "main/framebuffer.h"
#include "main/image.h"
#include "main/macros.h"
#include "main/stencil.h"
#include "swrast/swrast.h"

#include "visfx_context.h"

/*
 * fragment operations that change the pixels of a rectangle: none on the 2D engine paths; nor
 * an occlusion query, whose fragments only swrast counts there
 */
static bool visfx_pixel_frag_ok(struct gl_context *ctx, bool rop)
{
	const struct gl_framebuffer *fb = ctx->DrawBuffer;

	return ctx->RenderMode == GL_RENDER && fb && fb->_NumColorDrawBuffers == 1 &&
	       !ctx->Query.CurrentOcclusionObject &&
	       !ctx->Color.AlphaEnabled && !(ctx->Color.BlendEnabled & 1) && !ctx->Depth.Test &&
	       !_mesa_stencil_is_enabled(ctx) && !ctx->Fog.Enabled &&
	       ctx->Texture._MaxEnabledTexImageUnit < 0 && (rop || !ctx->Color.ColorLogicOpEnabled) &&
	       ctx->Pixel.ZoomX == 1.0f && ctx->Pixel.ZoomY == 1.0f;
}

static struct visfx_renderbuffer *visfx_draw_target(struct gl_context *ctx)
{
	struct visfx_renderbuffer *vrb = visfx_renderbuffer(ctx->DrawBuffer->_ColorDrawBuffers[0]);

	return visfx_rb_card(vrb) ? vrb : NULL;
}

/* the 24 bit drawable plane mask of X (top byte set) from the colour mask */
static uint32_t visfx_plane_mask(const struct gl_context *ctx)
{
	const unsigned cm = GET_COLORMASK(ctx->Color.ColorMask, 0);

	return VISFX_PMASK_24 | (cm & 1 ? 0x00ff0000 : 0) | (cm & 2 ? 0x0000ff00 : 0) |
	       (cm & 4 ? 0x000000ff : 0);
}

/* the drawn rectangle intersected with the draw bounds (scissor included); false: empty */
static bool visfx_clip_rect(const struct gl_framebuffer *fb, int *x, int *y, int *w, int *h,
			    int *sx, int *sy)
{
	const int x0 = MAX2(*x, fb->_Xmin), y0 = MAX2(*y, fb->_Ymin);
	const int x1 = MIN2(*x + *w, fb->_Xmax), y1 = MIN2(*y + *h, fb->_Ymax);

	if (x1 <= x0 || y1 <= y0)
		return false;
	*sx += x0 - *x;
	*sy += y0 - *y;
	*x = x0;
	*y = y0;
	*w = x1 - x0;
	*h = y1 - y0;
	return true;
}

static void visfx_target_written(struct gl_context *ctx, struct visfx_renderbuffer *vrb)
{
	visfx_rb_card_drawn(vrb);
	if (vrb->winsys && ctx->DrawBuffer->_ColorDrawBufferIndexes[0] == BUFFER_FRONT_LEFT)
		visfx_context(ctx)->front_dirty = true;
}

#define VISFX_COPY_DW	(18 * 2 + 3)

/* legoFbToFb_FullDepthBlt; overlap inside one rectangle is the hardware's (inferred) */
static bool visfx_copy_hw(struct gl_context *ctx, int srcx, int srcy, int w, int h, int dstx,
			  int dsty)
{
	struct visfx_context *vctx = visfx_context(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	struct visfx_renderbuffer *dst = visfx_draw_target(ctx);
	struct visfx_renderbuffer *src =
		ctx->ReadBuffer ? visfx_renderbuffer(ctx->ReadBuffer->_ColorReadBuffer) : NULL;
	int sw, sh, dh, scy, dcy;

	if (!dst || !visfx_rb_card(src))
		return false;
	sw = src->base.Base.Width;
	sh = src->base.Base.Height;
	dh = dst->base.Base.Height;
	/* the source inside its buffer, the destination inside the draw bounds */
	if (srcx < 0) {
		dstx -= srcx;
		w += srcx;
		srcx = 0;
	}
	if (srcy < 0) {
		dsty -= srcy;
		h += srcy;
		srcy = 0;
	}
	w = MIN2(w, sw - srcx);
	h = MIN2(h, sh - srcy);
	if (w <= 0 || h <= 0 || !visfx_clip_rect(fb, &dstx, &dsty, &w, &h, &srcx, &srcy))
		return true;
	scy = sh - (srcy + h);
	dcy = dh - (dsty + h);
	visfx_rb_make_real(vctx, src);
	visfx_rb_make_real(vctx, dst);
	visfx_rb_push(vctx, src);
	visfx_rb_push(vctx, dst);
	if (!visfx_cmd_space(vctx, VISFX_COPY_DW))
		return false;
	visfx_2d_begin(vctx);
	visfx_reg(vctx, VISFX_OP_MARK, VISFX_OP_BEGIN);
	visfx_out(vctx, VISFX_PKT(2, VISFX_CLIP_MIN));
	visfx_out(vctx, VISFX_XY(dstx, dcy));
	visfx_out(vctx, VISFX_XY(dstx + w, dcy + h));
	visfx_reg(vctx, VISFX_PIX_OFFSET, 0);
	visfx_reg(vctx, VISFX_CLIP_REC, 0);
	visfx_reg(vctx, VISFX_PMASK, visfx_plane_mask(ctx));
	/* GL logic ops and X GX functions share the 0..15 order */
	visfx_reg(vctx, VISFX_ROP, ctx->Color.ColorLogicOpEnabled ?
				   VISFX_ROP_ENABLE | (ctx->Color.LogicOp & 0xf) : 0);
	visfx_reg(vctx, VISFX_ENGINE_CTRL, 0);
	visfx_reg(vctx, VISFX_COPY_MASK, 0xffffffff);
	visfx_reg(vctx, VISFX_SRC_FMT, src->bo->fmt << 24);
	visfx_reg(vctx, VISFX_CMD, src->bo->fmt << 24);
	visfx_reg(vctx, VISFX_SRC_BMAP, src->bo->bmap);
	visfx_reg(vctx, VISFX_REG_9211E8, 0);
	visfx_reg(vctx, VISFX_DST_BMAP, dst->bo->bmap);
	visfx_reg(vctx, VISFX_RECT_SRC, VISFX_XY(srcx, scy));
	visfx_reg(vctx, VISFX_RECT_DST, VISFX_XY(dstx, dcy));
	visfx_reg(vctx, VISFX_RECT_SIZE_START, VISFX_XY(w, h));
	visfx_reg(vctx, VISFX_ROP, 0);
	visfx_reg(vctx, VISFX_OP_MARK, VISFX_OP_END);
	visfx_target_written(ctx, dst);
	return true;
}

static void visfx_copy_pixels(struct gl_context *ctx, GLint srcx, GLint srcy, GLsizei w,
			      GLsizei h, GLint dstx, GLint dsty, GLenum type)
{
	struct visfx_context *vctx = visfx_context(ctx);

	visfx_prepare_render(vctx);
	_mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);
	if (type == GL_COLOR && visfx_has(vctx, VISFX_F_COPYPIX) && !ctx->_ImageTransferState &&
	    visfx_pixel_frag_ok(ctx, true) && visfx_copy_hw(ctx, srcx, srcy, w, h, dstx, dsty))
		return;
	_swrast_CopyPixels(ctx, srcx, srcy, w, h, dstx, dsty, type);
}

/* 8 bit RGBA / BGRA / RGB rows as XFER's 0x00RRGGBB words, card rows top first, then one XFER */
static bool visfx_draw_pixels_hw(struct gl_context *ctx, GLint x, GLint y, GLsizei width,
				 GLsizei height, GLenum format, GLenum type,
				 const struct gl_pixelstore_attrib *unpack, const GLvoid *pixels)
{
	struct visfx_context *vctx = visfx_context(ctx);
	struct visfx_renderbuffer *dst = visfx_draw_target(ctx);
	struct gl_pixelstore_attrib clipped = *unpack;
	const unsigned cpp = format == GL_RGB ? 3 : 4;
	const unsigned ri = format == GL_BGRA ? 2 : 0, bi = format == GL_BGRA ? 0 : 2;
	GLint w = width, h = height, j, i;
	uint32_t *rows;
	int ret;

	if (!dst || type != GL_UNSIGNED_BYTE || unpack->BufferObj ||
	    (format != GL_RGBA && format != GL_BGRA && format != GL_RGB) ||
	    GET_COLORMASK(ctx->Color.ColorMask, 0) != 0xf)
		return false;
	if (!_mesa_clip_drawpixels(ctx, &x, &y, &w, &h, &clipped))
		return true;
	if (!visfx_scratch(vctx, (uint64_t)w * h * 4))
		return false;
	rows = vctx->scratch->map;
	for (j = 0; j < h; j++) {
		const GLubyte *s = _mesa_image_address2d(&clipped, pixels, width, height, format, type,
							 j, 0);
		uint32_t *d = rows + (size_t)(h - 1 - j) * w;

		for (i = 0; i < w; i++, s += cpp)
			d[i] = (uint32_t)s[ri] << 16 | (uint32_t)s[1] << 8 | s[bi];
	}
	visfx_rb_make_real(vctx, dst);
	visfx_rb_push(vctx, dst);
	visfx_cmd_flush(vctx, 0);
	ret = visfx_xfer(vctx->screen->fd, VISFX_XFER_TO_CARD, dst->bo, vctx->scratch, 0, w * 4, x,
			 dst->base.Base.Height - (y + h), w, h);
	if (ret)
		return false;
	visfx_target_written(ctx, dst);
	return true;
}

static void visfx_draw_pixels(struct gl_context *ctx, GLint x, GLint y, GLsizei w, GLsizei h,
			      GLenum format, GLenum type, const struct gl_pixelstore_attrib *unpack,
			      const GLvoid *pixels)
{
	struct visfx_context *vctx = visfx_context(ctx);

	visfx_prepare_render(vctx);
	_mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);
	if (format == GL_DEPTH_COMPONENT &&
	    visfx_draw_depth_pixels(ctx, x, y, w, h, type, unpack, pixels))
		return;
	if (visfx_has(vctx, VISFX_F_DRAWPIX) && !ctx->_ImageTransferState &&
	    visfx_pixel_frag_ok(ctx, false) &&
	    visfx_draw_pixels_hw(ctx, x, y, w, h, format, type, unpack, pixels))
		return;
	_swrast_DrawPixels(ctx, x, y, w, h, format, type, unpack, pixels);
}

/*
 * legoVm1ToFb_TransBgExpandBlt: rows of MSB first bit words through the host data port, the
 * clip corners bound the draw rectangle; the command for 32 bpp targets is inferred
 */
#define VISFX_CMD_EXPAND_TRANS	0x05000080

static bool visfx_bitmap_hw(struct gl_context *ctx, GLint px, GLint py, GLsizei width,
			    GLsizei height, const struct gl_pixelstore_attrib *unpack,
			    const GLubyte *bitmap)
{
	struct visfx_context *vctx = visfx_context(ctx);
	struct visfx_renderbuffer *dst = visfx_draw_target(ctx);
	const unsigned words = DIV_ROUND_UP(width, 32);
	const unsigned row_dw = words + DIV_ROUND_UP(words, VISFX_TEX_BURST) + 2;
	int x = px, y = py, w = width, h = height, sx = 0, sy = 0, cy, top;
	GLubyte c[3];
	GLint j;
	unsigned k;

	if (!dst || unpack->BufferObj || unpack->LsbFirst || (unpack->SkipPixels & 7) ||
	    24 * 2 + (uint64_t)height * row_dw > vctx->max_dw)
		return false;
	if (!visfx_clip_rect(ctx->DrawBuffer, &x, &y, &w, &h, &sx, &sy))
		return true;
	top = dst->base.Base.Height - (py + height);
	cy = dst->base.Base.Height - (y + h);
	for (k = 0; k < 3; k++)
		UNCLAMPED_FLOAT_TO_UBYTE(c[k], ctx->Current.RasterColor[k]);
	visfx_rb_make_real(vctx, dst);
	visfx_rb_push(vctx, dst);
	if (!visfx_cmd_space(vctx, 24 * 2 + height * row_dw))
		return false;
	visfx_2d_begin(vctx);
	visfx_reg(vctx, VISFX_OP_MARK, VISFX_OP_BEGIN);
	visfx_reg(vctx, VISFX_FG, (uint32_t)c[0] << 16 | (uint32_t)c[1] << 8 | c[2]);
	visfx_reg(vctx, VISFX_PMASK, visfx_plane_mask(ctx));
	visfx_reg(vctx, VISFX_ROP, ctx->Color.ColorLogicOpEnabled ?
				   VISFX_ROP_ENABLE | (ctx->Color.LogicOp & 0xf) : 0);
	visfx_reg(vctx, VISFX_REG_9211E8, 0);
	visfx_reg(vctx, VISFX_DST_BMAP, dst->bo->bmap);
	visfx_reg(vctx, VISFX_PIX_OFFSET, VISFX_YX(px, top));
	visfx_out(vctx, VISFX_PKT(2, VISFX_CLIP_MIN));
	visfx_out(vctx, VISFX_XY(x, cy));
	visfx_out(vctx, VISFX_XY(x + w, cy + h));
	visfx_reg(vctx, VISFX_CLIP_REC, 0);
	visfx_reg(vctx, VISFX_CMD, VISFX_CMD_EXPAND_TRANS);
	for (j = 0; j < height; j++) {
		/* GL rows bottom up, card rows top first */
		const GLubyte *s = _mesa_image_address2d(unpack, bitmap, width, height, GL_COLOR_INDEX,
							 GL_BITMAP, height - 1 - j, 0);

		visfx_reg(vctx, VISFX_HOST_START, (uint32_t)j << 16);
		for (k = 0; k < words; k++) {
			const unsigned n = MIN2(4, (unsigned)DIV_ROUND_UP(width, 8) - 4 * k);
			uint32_t v = 0;
			unsigned b;

			if (!(k % VISFX_TEX_BURST))
				visfx_out(vctx, VISFX_PKT(MIN2(VISFX_TEX_BURST, words - k),
							  VISFX_HOST_DATA));
			for (b = 0; b < n; b++)
				v |= (uint32_t)s[4 * k + b] << (24 - 8 * b);
			visfx_out(vctx, v);
		}
	}
	visfx_reg(vctx, VISFX_HOST_START, 0);
	visfx_reg(vctx, VISFX_ROP, 0);
	visfx_reg(vctx, VISFX_OP_MARK, VISFX_OP_END);
	visfx_target_written(ctx, dst);
	return true;
}

static void visfx_bitmap(struct gl_context *ctx, GLint px, GLint py, GLsizei w, GLsizei h,
			 const struct gl_pixelstore_attrib *unpack, const GLubyte *bitmap)
{
	struct visfx_context *vctx = visfx_context(ctx);

	visfx_prepare_render(vctx);
	_mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);
	if (visfx_has(vctx, VISFX_F_BITMAP) && visfx_pixel_frag_ok(ctx, true) &&
	    visfx_bitmap_hw(ctx, px, py, w, h, unpack, bitmap))
		return;
	_swrast_Bitmap(ctx, px, py, w, h, unpack, bitmap);
}

void visfx_init_pixel_funcs(struct dd_function_table *functions)
{
	functions->CopyPixels = visfx_copy_pixels;
	functions->DrawPixels = visfx_draw_pixels;
	functions->Bitmap = visfx_bitmap;
}
