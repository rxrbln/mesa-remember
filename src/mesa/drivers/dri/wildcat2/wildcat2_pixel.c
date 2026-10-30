// SPDX-License-Identifier: MIT
/*
 * 3Dlabs Wildcat II pixel paths on the engine (docs/wildcat2/FEATURES-NOTES.md
 * section 7): glDrawPixels of 32 bit colour through the GA image packet and
 * glBitmap through the rasteriser's 1 bpp expansion.  Positions are window
 * coordinates relative to the viewport origin + 4226; the rasteriser keeps
 * the GL fragment state.  Everything else takes swrast.
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#include "main/context.h"
#include "main/image.h"
#include "main/macros.h"
#include "main/pbo.h"
#include "main/state.h"
#include "swrast/swrast.h"

#include "wildcat2_context.h"

#define WC2_PIXEL_BIAS	4226.0f
#define WC2_IMAGE_CHUNK	64		/* words per line chunk (FEATURES-NOTES 7) */
#define WC2_IMAGE_BATCH	0x10000		/* pixels per image packet, as wcgdd */

/* the engine draws: no fallback, the back buffer, no state the packets leave out */
static bool wc2_pixel_hw(struct gl_context *ctx)
{
	struct wc2_context *wctx = wc2_context(ctx);

	wc2_validate(ctx);
	return !wctx->fallback && wctx->target >= 0 && !wctx->hw.tex && !wctx->hw.fog_table &&
	       ctx->RenderMode == GL_RENDER && ctx->Pixel.ZoomX == 1.0f && ctx->Pixel.ZoomY == 1.0f;
}

static uint32_t wc2_raster_z(struct gl_context *ctx)
{
	return (uint32_t)(CLAMP(ctx->Current.RasterPos[2], 0.0f, 1.0f) * 4294967040.0) & 0xffffff00;
}

/* raster z and the image's g1[0] (bit 18 off, ICD 0x1c008dc0) */
static void wc2_pixel_open(struct wc2_context *wctx, uint32_t z, uint32_t g10, uint32_t g119)
{
	wc2_out(wctx, WC2_RAST(2));
	wc2_out(wctx, 0x5b000002);
	wc2_out(wctx, 0x5a000000);
	wc2_out(wctx, WC2_RAST(3));
	wc2_out(wctx, 0x61401000);
	wc2_out(wctx, z);
	wc2_out(wctx, 0);
	wc2_out(wctx, WC2_RAST(5));
	wc2_out(wctx, 0x61080001);
	wc2_out(wctx, g10);
	wc2_out(wctx, g119);
	wc2_out(wctx, 0x5a000001);
	wc2_out(wctx, 0x5b000001);
}

/* g1[0] and g1[18] of the GL state again */
static void wc2_pixel_close(struct wc2_context *wctx)
{
	wc2_out(wctx, WC2_RAST(7));
	wc2_out(wctx, 0x5b000002);
	wc2_out(wctx, 0x5a000000);
	wc2_out(wctx, 0x61040001);
	wc2_out(wctx, wctx->hw.g1[0]);
	wc2_out(wctx, wctx->hw.g1[18]);
	wc2_out(wctx, 0x5a000001);
	wc2_out(wctx, 0x5b000001);
}

/* one image packet: w <= 64 pixels of 4 bytes per row, rows bottom first */
static void wc2_draw_rect(struct wc2_context *wctx, GLfloat x, GLfloat y, GLsizei w, GLsizei h,
			  uint32_t op, const GLubyte *src, GLint stride)
{
	GLsizei i, j;

	wc2_out(wctx, 0x1c9f8003);
	wc2_out(wctx, fui(2.0f));
	wc2_out(wctx, fui(-1.0f));
	wc2_out(wctx, op);
	wc2_out(wctx, 0x109f4007);
	wc2_out(wctx, fui(x));
	wc2_out(wctx, fui(y));
	wc2_out(wctx, fui((GLfloat)w));
	wc2_out(wctx, fui(1.0f));
	wc2_out(wctx, 1 << 16 | w);
	wc2_out(wctx, 0);
	wc2_out(wctx, fui((GLfloat)h));
	wc2_out(wctx, 0xbf800000 | w);
	wc2_out(wctx, (uint32_t)(h - 1) << 16);
	for (j = 0; j < h; j++) {
		const GLubyte *p = src + (size_t)j * stride;

		for (i = 0; i < w; i++, p += 4)
			wc2_out(wctx, p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24);
	}
}

static void wc2_draw_pixels(struct gl_context *ctx, GLint x, GLint y, GLsizei width,
			    GLsizei height, GLenum format, GLenum type,
			    const struct gl_pixelstore_attrib *unpack, const GLvoid *pixels)
{
	struct wc2_context *wctx = wc2_context(ctx);
	const struct gl_viewport_attrib *vp = &ctx->ViewportArray[0];
	uint32_t op;
	GLint stride;
	GLsizei cx, cy;
	const GLubyte *base;

	/* RGBA and BGRA bytes (source ops 31f08300, 31f88300); two or more pixels per row */
	if (type != GL_UNSIGNED_BYTE || (format != GL_RGBA && format != GL_BGRA) ||
	    ctx->_ImageTransferState || ctx->Fog.Enabled || width < 2 || !wc2_pixel_hw(ctx)) {
		_swrast_DrawPixels(ctx, x, y, width, height, format, type, unpack, pixels);
		return;
	}
	op = format == GL_RGBA ? 0x31f08300 : 0x31f88300;
	pixels = _mesa_map_pbo_source(ctx, unpack, pixels);
	if (!pixels)
		return;
	base = _mesa_image_address2d(unpack, pixels, width, height, format, type, 0, 0);
	stride = _mesa_image_row_stride(unpack, width, format, type);
	wc2_cmd_flush(wctx);
	for (cy = 0; cy < height; ) {
		GLsizei rows = MIN2(height - cy, WC2_IMAGE_BATCH / WC2_IMAGE_CHUNK);

		/* the command buffer holds the strips of these rows */
		rows = MIN2(rows, (GLsizei)(wctx->cmd_size / 2 / (WC2_IMAGE_CHUNK + 16)));
		for (cx = 0; cx < width; ) {
			GLsizei w = MIN2(width - cx, WC2_IMAGE_CHUNK);

			/* a single pixel wide strip has its own packet form: avoid it */
			if (width - cx - w == 1)
				w--;

			wc2_cmd_space(wctx, (size_t)w * rows + 64);
			wc2_prim_end(wctx);
			wc2_pixel_open(wctx, wc2_raster_z(ctx), wctx->hw.g1[0] & ~0x40000u, 0xff000000);
			wc2_draw_rect(wctx, x + cx - vp->X + WC2_PIXEL_BIAS, y + cy - vp->Y + WC2_PIXEL_BIAS,
				      w, rows, op, base + (size_t)cy * stride + cx * 4, stride);
			wc2_pixel_close(wctx);
			cx += w;
		}
		cy += rows;
	}
	_mesa_unmap_pbo_source(ctx, unpack);
	wctx->color_valid = false;
	wctx->tc_valid = false;
}

/*
 * 1 bpp expansion in the raster colour (wcgdd ICD 0x1c009100): rows bottom
 * first, each padded to words, bytes MSB first (op 32000780).
 */
static void wc2_bitmap(struct gl_context *ctx, GLint x, GLint y, GLsizei width, GLsizei height,
		       const struct gl_pixelstore_attrib *unpack, const GLubyte *bitmap)
{
	struct wc2_context *wctx = wc2_context(ctx);
	const struct gl_viewport_attrib *vp = &ctx->ViewportArray[0];
	GLsizei words = DIV_ROUND_UP(width, 32), j, rows, cy;
	GLubyte c[4];
	uint32_t colour;
	int i;

	if (!wc2_pixel_hw(ctx) || ctx->Fog.Enabled || width > 0xffff || unpack->SkipPixels & 7) {
		_swrast_Bitmap(ctx, x, y, width, height, unpack, bitmap);
		return;
	}
	bitmap = _mesa_map_pbo_source(ctx, unpack, bitmap);
	if (!bitmap)
		return;
	for (i = 0; i < 4; i++)
		UNCLAMPED_FLOAT_TO_UBYTE(c[i], ctx->Current.RasterColor[i]);
	colour = c[0] | c[1] << 8 | c[2] << 16 | (uint32_t)c[3] << 24;
	wc2_cmd_flush(wctx);
	for (cy = 0; cy < height; cy += rows) {
		rows = MIN2(height - cy, (GLsizei)(wctx->cmd_size / 2 / (words + 1)));
		wc2_cmd_space(wctx, (size_t)words * rows + 48);
		wc2_prim_end(wctx);
		wc2_out(wctx, WC2_RAST(2));
		wc2_out(wctx, 0x5b000002);
		wc2_out(wctx, 0x5a000000);
		wc2_out(wctx, WC2_RAST(3));
		wc2_out(wctx, 0x61401000);
		wc2_out(wctx, wc2_raster_z(ctx));
		wc2_out(wctx, 0);
		wc2_out(wctx, WC2_RAST(8));
		wc2_out(wctx, 0x61180001);
		wc2_out(wctx, wctx->hw.g1[0] & 0xfffbdfff);
		wc2_out(wctx, colour);
		wc2_out(wctx, 0);
		wc2_out(wctx, unpack->LsbFirst ? 0x32000380 : 0x32000780);
		wc2_out(wctx, fui(x - vp->X + WC2_PIXEL_BIAS));
		wc2_out(wctx, fui(y + cy - vp->Y + WC2_PIXEL_BIAS));
		wc2_out(wctx, (uint32_t)rows << 16 | width);
		wc2_out(wctx, WC2_RAST(words * rows));
		for (j = 0; j < rows; j++) {
			const GLubyte *row = _mesa_image_address2d(unpack, bitmap, width, height,
								   GL_COLOR_INDEX, GL_BITMAP, cy + j, 0);
			GLsizei k;

			/* bytes in stream order: the first byte in bits 0..7 */
			for (k = 0; k < words; k++) {
				uint32_t w = 0;
				int b;

				for (b = 0; b < 4 && k * 4 + b < DIV_ROUND_UP(width, 8); b++)
					w |= (uint32_t)row[k * 4 + b] << (8 * b);
				wc2_out(wctx, w);
			}
		}
		/* the bitmap block keeps the bracket open: g1[0], g1[18], then close */
		wc2_out(wctx, WC2_RAST(5));
		wc2_out(wctx, 0x61040001);
		wc2_out(wctx, wctx->hw.g1[0]);
		wc2_out(wctx, wctx->hw.g1[18]);
		wc2_out(wctx, 0x5a000001);
		wc2_out(wctx, 0x5b000001);
	}
	_mesa_unmap_pbo_source(ctx, unpack);
	wctx->color_valid = false;
	wctx->tc_valid = false;
}

/*
 * Accumulation buffer in the tile heap (FEATURES-NOTES 6, XP wcgdd trace,
 * W2K 0x72490 with 51000000 after each unit select): signed 16 bit
 * channels, 1.0 = 0x7fff, addressed with the screen coordinates of the back
 * buffer; g4[9] write 0x18 / read 0x600 select it, g4[10] its location.
 */
static uint32_t wc2_accum_loc(struct gl_context *ctx)
{
	struct wc2_context *wctx = wc2_context(ctx);

	wc2_validate(ctx);
	if (wctx->target < 0 || wctx->fallback || ctx->DrawBuffer != ctx->ReadBuffer)
		return 0;
	return wc2_accum_location(wctx->screen);
}

/* block head: g1[0], g3[10] and g3[16], g4 without clip rectangles, the location */
static void wc2_accum_head(struct wc2_context *wctx, uint32_t g10, uint32_t g3_10, uint32_t g4_9,
			   uint32_t loc)
{
	wc2_out(wctx, 0x5b000002);
	wc2_out(wctx, 0x5a000000);
	wc2_out(wctx, 0x54ff00ff);
	wc2_out(wctx, 0x51000000);
	wc2_out(wctx, 0x61000001);
	wc2_out(wctx, g10);
	wc2_out(wctx, 0x63010400);
	wc2_out(wctx, g3_10);
	wc2_out(wctx, 0);
	wc2_out(wctx, 0x64000703);
	wc2_out(wctx, 0);
	wc2_out(wctx, 0);
	wc2_out(wctx, 0x00030000);
	wc2_out(wctx, g4_9);
	wc2_out(wctx, loc);
}

/* the rectangle in screen coordinates, top down */
static uint32_t wc2_accum_yx(struct wc2_context *wctx, GLint x, GLint y, GLsizei h)
{
	return (uint32_t)(wctx->oy + wctx->ctx.DrawBuffer->Height - y - h) << 16 | (wctx->ox + x);
}

static GLboolean wc2_accum(struct gl_context *ctx, GLenum op, GLfloat value, GLint x, GLint y,
			   GLsizei width, GLsizei height)
{
	struct wc2_context *wctx = wc2_context(ctx);
	uint32_t loc = wc2_accum_loc(ctx), g4_9, g10 = 0x10, g3_10 = 0, yx;
	float scale = value, bias = 0.0f;
	int i;

	if (!loc)
		return GL_FALSE;
	if (width <= 0 || height <= 0)
		return GL_TRUE;
	g4_9 = wctx->hw.g4[9];
	switch (op) {
	case GL_ACCUM:
	case GL_LOAD:
		g10 = 0x0c000010;
		g3_10 = op == GL_ACCUM ? 0x1111 : 0x0011;
		g4_9 = (g4_9 & ~0x1cu) | 0x18;
		scale = value * 32767.0f / 65280.0f;
		break;
	case GL_RETURN:
		g4_9 = (g4_9 & ~0x700u) | 0x600;
		scale = value * 65280.0f / 32767.0f;
		break;
	case GL_MULT:
		g4_9 = (g4_9 & ~0x71cu) | 0x618;
		break;
	case GL_ADD:
		g4_9 = (g4_9 & ~0x71cu) | 0x618;
		scale = 1.0f;
		bias = value * 32767.0f / 256.0f;
		break;
	default:
		return GL_FALSE;
	}
	/* RETURN keeps g3[15] (colour mask) of the state image: send it first */
	wc2_emit_state(wctx);
	wc2_cmd_space(wctx, 48);
	wc2_prim_end(wctx);
	wc2_out(wctx, WC2_RAST(46));
	wc2_accum_head(wctx, g10, g3_10, g4_9, loc);
	/* pixel-path colour transform: diagonal matrix, bias */
	wc2_out(wctx, 0x66000001);
	for (i = 0; i < 16; i++)
		wc2_out(wctx, i % 5 ? 0 : fui(scale));
	for (i = 0; i < 4; i++)
		wc2_out(wctx, fui(bias));
	wc2_out(wctx, 0x54ff01ff);
	wc2_out(wctx, 0x51000000);
	wc2_out(wctx, 0x63004000);
	wc2_out(wctx, 0x00330000);
	yx = wc2_accum_yx(wctx, x, y, height);
	wc2_out(wctx, 0x33f01000);
	wc2_out(wctx, yx);
	wc2_out(wctx, (uint32_t)height << 16 | width);
	wc2_out(wctx, yx);
	wc2_out(wctx, 0x5a000001);
	wc2_out(wctx, 0x5b000001);
	wctx->hw_dirty = true;
	return GL_TRUE;
}

/* signed 16 bit, 1.0 = 0x7fff, -1.0 = 0x8000 (the ICD's clear words) */
static uint32_t wc2_accum_value(GLfloat c)
{
	return (uint32_t)CLAMP((int)lroundf(c * 32768.0f), -32768, 32767) & 0xffff;
}

/* glClear of the accumulation buffer; false: swrast clears it */
bool wc2_accum_clear(struct gl_context *ctx)
{
	struct wc2_context *wctx = wc2_context(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	const GLfloat *c = ctx->Accum.ClearColor;
	uint32_t loc = wc2_accum_loc(ctx);
	int x0 = fb->_Xmin, y0 = fb->_Ymin;

	if (!loc)
		return false;
	if (fb->_Xmax <= x0 || fb->_Ymax <= y0)
		return true;
	wc2_cmd_space(wctx, 32);
	wc2_prim_end(wctx);
	wc2_out(wctx, WC2_RAST(25));
	wc2_out(wctx, 0x5b000002);
	wc2_out(wctx, 0x5a000000);
	wc2_out(wctx, 0x54ff00ff);
	wc2_out(wctx, 0x51000000);
	wc2_out(wctx, 0x61081001);
	wc2_out(wctx, 0);
	wc2_out(wctx, wc2_accum_value(c[3]) << 16 | wc2_accum_value(c[2]));
	wc2_out(wctx, wc2_accum_value(c[1]) << 16 | wc2_accum_value(c[0]));
	wc2_out(wctx, 0x63010000);
	wc2_out(wctx, 0);
	wc2_out(wctx, 0x64000703);
	wc2_out(wctx, 0);
	wc2_out(wctx, 0);
	wc2_out(wctx, 0x00030000);
	wc2_out(wctx, (wctx->hw.g4[9] & ~0x1cu) | 0x18);
	wc2_out(wctx, loc);
	wc2_out(wctx, 0x54ff01ff);
	wc2_out(wctx, 0x51000000);
	wc2_out(wctx, 0x63004000);
	wc2_out(wctx, 0x00330000);
	wc2_out(wctx, 0x11000000);
	wc2_out(wctx, wc2_accum_yx(wctx, x0, y0, fb->_Ymax - y0));
	wc2_out(wctx, (uint32_t)(fb->_Ymax - y0) << 16 | (fb->_Xmax - x0));
	wc2_out(wctx, 0x5a000001);
	wc2_out(wctx, 0x5b000001);
	wctx->hw_dirty = true;
	return true;
}

void wc2_init_pixel_funcs(struct dd_function_table *functions)
{
	functions->DrawPixels = wc2_draw_pixels;
	functions->Bitmap = wc2_bitmap;
	functions->Accum = wc2_accum;
}
