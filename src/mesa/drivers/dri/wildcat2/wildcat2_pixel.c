// SPDX-License-Identifier: MIT
/*
 * 3Dlabs Wildcat II pixel paths on the engine (docs/wildcat2/FEATURES-NOTES.md
 * section 7): glDrawPixels of 32 bit colour through the GA image packet and
 * glBitmap through the rasteriser's 1 bpp expansion.  Positions are window
 * coordinates relative to the viewport origin + 4226; the rasteriser keeps
 * the GL fragment state.  Everything else takes swrast.
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#include <math.h>

#include <stdlib.h>
#include <xf86drm.h>

#include "main/context.h"
#include "main/readpix.h"
#include "drm-uapi/wildcat2_drm.h"
#include "main/image.h"
#include "main/macros.h"
#include "main/pbo.h"
#include "main/state.h"
#include "main/format_utils.h"
#include "main/glformats.h"
#include "swrast/swrast.h"
#include "dri_imaging.h"

#include "wildcat2_context.h"

#define WC2_PIXEL_BIAS	4226.0f
#define WC2_IMAGE_CHUNK	64		/* words per line chunk (FEATURES-NOTES 7) */

/* the engine draws: no fallback, the back buffer, no state the packets leave out */
static bool wc2_pixel_hw(struct gl_context *ctx)
{
	struct wc2_context *wctx = wc2_context(ctx);

	wc2_validate(ctx);
	return !wctx->fallback && wctx->target >= 0 && !wctx->hw.tex && !wctx->hw.fog_table &&
	       ctx->RenderMode == GL_RENDER && ctx->Pixel.ZoomX == 1.0f && ctx->Pixel.ZoomY == 1.0f;
}

/* raster z x 0xffffff00 (0.5 -> 7fffff80 [obs icdprobe, convprobe]) */
static uint32_t wc2_raster_z(struct gl_context *ctx)
{
	return (uint32_t)(CLAMP(ctx->Current.RasterPos[2], 0.0f, 1.0f) * 4294967040.0);
}

/* g1[10]/g1[11] of a zoom: |zoom| x 0x80000 */
static uint32_t wc2_zoom_word(GLfloat z)
{
	return (uint32_t)lroundf(fabsf(z) * 524288.0f);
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

/* a DrawPixels source (FEATURES-NOTES 7): op, bytes per pixel, header class, GA scale/bias */
struct wc2_image_fmt {
	uint32_t op;
	unsigned bpp, cls;
	GLfloat s, b;
	GLenum kind;		/* GL_COLOR, GL_DEPTH or GL_STENCIL */
};

static bool wc2_image_format(struct gl_context *ctx, GLenum format, GLenum type,
			     struct wc2_image_fmt *f)
{
	f->s = 2.0f;
	f->b = -1.0f;
	f->cls = 0;
	f->kind = GL_COLOR;
	if (type == GL_UNSIGNED_BYTE) {
		switch (format) {
		case GL_RGBA: f->op = 0x31f08300; f->bpp = 4; return true;
		case GL_BGRA: f->op = 0x31f88300; f->bpp = 4; return true;
		case GL_RGB: f->op = 0x31708300; f->bpp = 3; return true;
		case GL_BGR: f->op = 0x31788300; f->bpp = 3; return true;
		case GL_RED: f->op = 0x31108300; f->bpp = 1; return true;
		case GL_LUMINANCE: f->op = 0x31009300; f->bpp = 1; return true;
		case GL_ALPHA: f->op = 0x31808300; f->bpp = 1; return true;
		case GL_LUMINANCE_ALPHA: f->op = 0x31809300; f->bpp = 2; return true;
		case GL_STENCIL_INDEX:
			f->op = 0x3a00a300; f->bpp = 1; f->s = f->b = 0.0f; f->kind = GL_STENCIL;
			return true;
		}
	}
	if (format == GL_DEPTH_COMPONENT && (type == GL_UNSIGNED_INT || type == GL_FLOAT)) {
		f->op = 0x38001300;
		f->bpp = 4;
		f->kind = GL_DEPTH;
		f->s = ctx->Pixel.DepthScale * (type == GL_FLOAT ? 1099511627776.0f : 1.0f);
		f->b = ctx->Pixel.DepthBias;
		f->cls = type == GL_FLOAT ? 3 : 0;
		return true;
	}
	return false;
}

/* bytes of n rows of r bytes each into words, the first byte in bits 0..7, rows word aligned */
static void wc2_image_rows(struct wc2_context *wctx, const GLubyte *src, GLint stride, unsigned r,
			   unsigned n, bool words)
{
	unsigned j, i;

	for (j = 0; j < n; j++) {
		const GLubyte *p = src + (size_t)j * stride;

		if (words) {
			for (i = 0; i < r; i += 4) {
				uint32_t v;

				memcpy(&v, p + i, 4);
				wc2_out(wctx, v);
			}
			continue;
		}
		for (i = 0; i < r; i += 4) {
			uint32_t w = p[i];

			if (i + 1 < r)
				w |= p[i + 1] << 8;
			if (i + 2 < r)
				w |= p[i + 2] << 16;
			if (i + 3 < r)
				w |= (uint32_t)p[i + 3] << 24;
			wc2_out(wctx, w);
		}
	}
}

/* rows ≤ 4 bytes packed back to back, k per line: one byte stream per line */
static void wc2_image_packed(struct wc2_context *wctx, const GLubyte *src, GLint stride,
			     unsigned r, unsigned k)
{
	unsigned j, i, n = 0;
	uint32_t w = 0;

	for (j = 0; j < k; j++)
		for (i = 0; i < r; i++, n++) {
			w |= (uint32_t)src[(size_t)j * stride + i] << 8 * (n & 3);
			if ((n & 3) == 3) {
				wc2_out(wctx, w);
				w = 0;
			}
		}
	if (n & 3)
		wc2_out(wctx, w);
}

/* the GA image rectangle 0x1f40 and the line header of one packet */
static void wc2_image_packet(struct wc2_context *wctx, GLfloat x, GLfloat y, unsigned w,
			     unsigned k, unsigned lines, GLfloat zx, GLfloat zy, unsigned line_bytes,
			     unsigned cls)
{
	wc2_out(wctx, 0x109f4007);
	wc2_out(wctx, fui(x));
	wc2_out(wctx, fui(y));
	wc2_out(wctx, fui(w * zx));
	wc2_out(wctx, fui(k * zy));
	wc2_out(wctx, k << 16 | w);
	wc2_out(wctx, 0);
	wc2_out(wctx, fui((GLfloat)lines));
	wc2_out(wctx, 0xbf800000 | (line_bytes & 3) << 16 | cls << 11 | DIV_ROUND_UP(line_bytes, 4));
	wc2_out(wctx, (uint32_t)(lines - 1) << 16);
}

/* the imaging subset on the host (the board's convolution path: CONV-NOTES) */
static bool wc2_imaging(struct gl_context *ctx, GLenum format)
{
	return wc2_context(ctx)->imaging && _mesa_is_color_format(format) &&
	       format != GL_COLOR_INDEX && dri_imaging_active(ctx);
}

/*
 * DrawPixels through a 2-D / separable filter on the GA as the ICD and wcgdd
 * (CONV-NOTES): GA image packet 1080000a, taps 10809000 | n, post convolution
 * scale/bias 10805008, then the image header bf00c000 and the window stream:
 * per output row, 4-pixel group and filter row the fw + 3 pixels of the
 * source rows padded to max(w, fw + 3) pixels.  The stream is gathered here
 * (wcgdd's rectangle DMA does the same walk); rows of output in strips that
 * fit a buffer, each a draw of its own.  Missing filter components pass the
 * centre pixel (dri_imaging; the ICD puts a delta at tap 0).  false: host.
 */
#define WC2_CONV_TEMPLATE	0xbf00c000u
#define WC2_CONV_OP		0x31f02300u
#define WC2_CONV_RESERVE	4096	/* prologue, tail and packets of a strip buffer */

static bool wc2_conv_draw(struct gl_context *ctx, GLint x, GLint y, GLsizei w, GLsizei h,
			  GLenum format, GLenum type, const struct gl_pixelstore_attrib *unpack,
			  const GLvoid *pixels)
{
	struct wc2_context *wctx = wc2_context(ctx);
	const struct gl_viewport_attrib *vp = &ctx->ViewportArray[0];
	const unsigned st = dri_imaging_stages(ctx);
	struct dri_imaging_conv cv;
	uint32_t taps[15 * 15 * 4], g10;
	unsigned fw, fh, ow, oh, ng, B, A, words, row_words, i, c, r0, rows, max_rows;
	GLubyte *src;
	GLint stride;
	GLfloat bx, by;

	if (!wctx->imaging_board || (st & ~(DRI_IMAGING_CONV | DRI_IMAGING_PC_SB)) ||
	    !dri_imaging_conv(ctx, &cv) || type != GL_UNSIGNED_BYTE || unpack->SwapBytes ||
	    ctx->_ImageTransferState || ctx->Fog.Enabled || !_mesa_is_color_format(format) ||
	    cv.w > 15 || cv.h > 15 || !wc2_pixel_hw(ctx))
		return false;
	fw = cv.w;
	fh = cv.h;
	if (w < (GLsizei)fw || h < (GLsizei)fh)
		return true;
	ow = w - fw + 1;
	oh = h - fh + 1;
	ng = (ow + 3) >> 2;
	B = 4 * MAX2((unsigned)w, fw + 3);
	A = 4 * (fw + 3);
	words = (A / 4) * fh;
	row_words = ng * words;
	/* a strip: prologue, preamble, GA packets, header and its stream in one buffer */
	if (wctx->cmd_size < WC2_CONV_RESERVE + 4 * fw * fh + row_words)
		return false;
	max_rows = (wctx->cmd_size - WC2_CONV_RESERVE - 4 * fw * fh) / row_words;

	pixels = _mesa_map_pbo_source(ctx, unpack, pixels);
	if (!pixels)
		return true;
	/* the source as RGBA8 rows of B bytes, 3 pixels of readable slack after them */
	src = calloc(1, (size_t)B * h + 16);
	if (!src) {
		_mesa_unmap_pbo_source(ctx, unpack);
		return false;
	}
	stride = _mesa_image_row_stride(unpack, w, format, type);
	for (i = 0; i < (unsigned)h; i++)
		_mesa_format_convert(src + (size_t)i * B, RGBA8_UBYTE, B,
				     (void *)_mesa_image_address2d(unpack, pixels, w, h, format, type, i, 0),
				     _mesa_format_from_format_and_type(format, type), stride, w, 1, NULL);
	_mesa_unmap_pbo_source(ctx, unpack);

	/* taps in GL order, the missing components as the centre's delta */
	for (i = 0; i < fw * fh; i++)
		for (c = 0; c < 4; c++)
			taps[4 * i + c] = fui(cv.f[4 * i + c]);
	if (cv.base == GL_RGB || cv.base == GL_LUMINANCE || cv.base == GL_ALPHA) {
		const unsigned ctr = ((fh - 1) / 2) * fw + (fw - 1) / 2;
		const unsigned lo = cv.base == GL_ALPHA ? 0 : 3, hi = cv.base == GL_ALPHA ? 3 : 4;

		for (i = 0; i < fw * fh; i++)
			for (c = lo; c < hi; c++)
				taps[4 * i + c] = fui(i == ctr ? 1.0f : 0.0f);
	}
	g10 = wctx->hw.g1[0] & ~0x40000u;
	bx = x - vp->X + WC2_PIXEL_BIAS;
	by = y - vp->Y + WC2_PIXEL_BIAS;
	wc2_cmd_flush(wctx);
	for (r0 = 0; r0 < oh; r0 += rows) {
		const GLubyte *s0 = src + (size_t)r0 * B;
		unsigned r, g, j, k;

		rows = MIN2(oh - r0, max_rows);
		wc2_cmd_space(wctx, 64 + 4 * fw * fh + rows * row_words);
		wc2_prim_end(wctx);
		wc2_out(wctx, WC2_RAST(5));
		wc2_out(wctx, 0x5b000002);
		wc2_out(wctx, 0x5a000000);
		wc2_out(wctx, 0x61401000);
		wc2_out(wctx, wc2_raster_z(ctx));
		wc2_out(wctx, 0);
		wc2_out(wctx, WC2_RAST(5));
		wc2_out(wctx, 0x61080001);
		wc2_out(wctx, g10);
		wc2_out(wctx, 0xff000000);
		wc2_out(wctx, 0x5a000001);
		wc2_out(wctx, 0x5b000001);
		wc2_out(wctx, 0x1080000a);
		wc2_out(wctx, WC2_CONV_OP);
		wc2_out(wctx, fui(bx));
		wc2_out(wctx, fui(by + r0));
		wc2_out(wctx, fui(4.0f));
		wc2_out(wctx, fui(1.0f));
		wc2_out(wctx, ng - 1);
		wc2_out(wctx, fw);
		wc2_out(wctx, fh);
		wc2_out(wctx, 0);
		wc2_out(wctx, fui((GLfloat)(rows + fh - 1)));
		wc2_out(wctx, 0x10809000 | (4 * fw * fh));
		for (i = 0; i < 4 * fw * fh; i++)
			wc2_out(wctx, taps[i]);
		wc2_out(wctx, 0x10805008);
		for (c = 0; c < 4; c++) {
			wc2_out(wctx, fui(cv.pc_scale[c]));
			wc2_out(wctx, fui(cv.pc_bias[c]));
		}
		wc2_out(wctx, WC2_CONV_TEMPLATE | (ow & 3) << 11 | words);
		wc2_out(wctx, (rows - 1) << 16 | (ng - 1));
		/* window bytes as stream words, the first byte in bits 0..7 */
		for (r = 0; r < rows; r++)
			for (g = 0; g < ng; g++)
				for (j = 0; j < fh; j++) {
					const GLubyte *p = s0 + (size_t)(r + j) * B + 16 * g;

					for (k = 0; k < A; k += 4)
						wc2_out(wctx, p[k] | p[k + 1] << 8 | p[k + 2] << 16 |
							      (uint32_t)p[k + 3] << 24);
				}
		wc2_cmd_flush_image(wctx);
	}
	free(src);
	wctx->color_valid = false;
	wctx->tc_valid = false;
	wctx->hw_dirty = true;
	return true;
}

static void wc2_draw_pixels(struct gl_context *ctx, GLint x, GLint y, GLsizei width,
			    GLsizei height, GLenum format, GLenum type,
			    const struct gl_pixelstore_attrib *unpack, const GLvoid *pixels)
{
	struct wc2_context *wctx = wc2_context(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	const struct gl_viewport_attrib *vp = &ctx->ViewportArray[0];
	GLfloat zx = ctx->Pixel.ZoomX, zy = ctx->Pixel.ZoomY, bx, by;
	bool zoom = zx != 1.0f || zy != 1.0f;
	struct wc2_image_fmt f;
	uint32_t g10, zword[2] = { wc2_zoom_word(zx), wc2_zoom_word(zy) };
	unsigned r, maxw, maxk;
	GLint stride;
	GLsizei cx, cy;
	const GLubyte *base;

	if (wc2_imaging(ctx, format)) {
		if (!wc2_conv_draw(ctx, x, y, width, height, format, type, unpack, pixels))
			dri_imaging_draw_pixels(ctx, x, y, width, height, format, type, unpack,
						pixels);
		return;
	}
	if (!wc2_image_format(ctx, format, type, &f) || unpack->SwapBytes ||
	    (f.kind == GL_COLOR && ctx->_ImageTransferState) ||
	    (f.kind == GL_DEPTH && !fb->Visual.depthBits) ||
	    (f.kind == GL_STENCIL && (!fb->Visual.stencilBits || ctx->Pixel.MapStencilFlag ||
				      ctx->Pixel.IndexShift || ctx->Pixel.IndexOffset)) ||
	    (size_t)width * height * f.bpp <= 4 || (zword[1] & 0x7fff) || ctx->Fog.Enabled ||
	    !wc2_pixel_hw(ctx)) {
		_swrast_DrawPixels(ctx, x, y, width, height, format, type, unpack, pixels);
		return;
	}
	pixels = _mesa_map_pbo_source(ctx, unpack, pixels);
	if (!pixels)
		return;
	base = _mesa_image_address2d(unpack, pixels, width, height, format, type, 0, 0);
	stride = _mesa_image_row_stride(unpack, width, format, type);
	g10 = (wctx->hw.g1[0] & ~0x40000u) | (zoom ? 0x800 : 0);
	bx = x - vp->X + WC2_PIXEL_BIAS;
	by = y - vp->Y + WC2_PIXEL_BIAS;
	r = width * f.bpp;
	/* 64 word lines; rows of at most 4 bytes go k to a line */
	maxw = WC2_IMAGE_CHUNK * 4 / f.bpp;
	maxk = r <= 4 ? WC2_IMAGE_CHUNK * 4 / r : 1;
	wc2_cmd_flush(wctx);
	for (cy = 0; cy < height; ) {
		GLsizei rows = MIN2(height - cy, (GLsizei)(wctx->cmd_size / 2 / (WC2_IMAGE_CHUNK + 16)));

		if (r <= 4)
			rows = MIN2(height - cy, (GLsizei)(wctx->cmd_size / 4));
		for (cx = 0; cx < width; ) {
			GLsizei w = r <= 4 ? width : MIN2(width - cx, (GLsizei)maxw);
			const GLubyte *src = base + (size_t)cy * stride + (size_t)cx * f.bpp;

			/* a strip of rows over 4 bytes needs more than 4 bytes per row too */
			if (r > 4 && (unsigned)(width - cx - w) * f.bpp <= 4 && width - cx > w)
				w -= DIV_ROUND_UP(5, f.bpp);
			wc2_cmd_space(wctx, (size_t)DIV_ROUND_UP(w * f.bpp, 4) * rows + 64);
			wc2_prim_end(wctx);
			wc2_out(wctx, WC2_RAST(2));
			wc2_out(wctx, 0x5b000002);
			wc2_out(wctx, 0x5a000000);
			if (zoom) {
				wc2_out(wctx, WC2_RAST(3));
				wc2_out(wctx, 0x61000c00);
				wc2_out(wctx, zword[0]);
				wc2_out(wctx, zword[1]);
			}
			if (f.kind == GL_COLOR) {
				wc2_out(wctx, WC2_RAST(3));
				wc2_out(wctx, 0x61401000);
				wc2_out(wctx, wc2_raster_z(ctx));
				wc2_out(wctx, 0);
			} else if (f.kind == GL_DEPTH) {
				wc2_out(wctx, WC2_RAST(2));
				wc2_out(wctx, 0x61400000);
				wc2_out(wctx, 0);
			}
			if (f.kind == GL_STENCIL) {
				wc2_out(wctx, WC2_RAST(4));
				wc2_out(wctx, 0x61000001);
				wc2_out(wctx, g10);
			} else {
				wc2_out(wctx, WC2_RAST(5));
				wc2_out(wctx, 0x61080001);
				wc2_out(wctx, g10);
				wc2_out(wctx, f.kind == GL_DEPTH ? 0xffffffff : 0xff000000);
			}
			wc2_out(wctx, 0x5a000001);
			wc2_out(wctx, 0x5b000001);
			wc2_out(wctx, 0x1c9f8003);
			wc2_out(wctx, fui(f.s));
			wc2_out(wctx, fui(f.b));
			wc2_out(wctx, f.op | (zx < 0) | (zy < 0) << 1);
			if (r <= 4) {
				/* k rows per line, then the remaining rows as a second packet */
				GLsizei done = 0;

				while (done < rows) {
					unsigned k = MIN2((unsigned)(rows - done), maxk);
					unsigned lines = (rows - done) / k;

					wc2_image_packet(wctx, bx, by + (cy + done) * zy, width, k, lines,
							 zx, zy, k * r, f.cls);
					for (unsigned l = 0; l < lines; l++)
						wc2_image_packed(wctx, src + (size_t)(done + l * k) * stride,
								 stride, r, k);
					done += lines * k;
				}
			} else {
				wc2_image_packet(wctx, bx + cx * zx, by + cy * zy, w, 1, rows, zx, zy,
						 w * f.bpp, f.cls);
				wc2_image_rows(wctx, src, stride, w * f.bpp, rows,
					       f.kind == GL_DEPTH);
			}
			/* g1[0] and g1[18] again (depth and stencil: g1[0]) */
			if (f.kind == GL_COLOR) {
				wc2_pixel_close(wctx);
			} else {
				wc2_out(wctx, WC2_RAST(6));
				wc2_out(wctx, 0x5b000002);
				wc2_out(wctx, 0x5a000000);
				wc2_out(wctx, 0x61000001);
				wc2_out(wctx, wctx->hw.g1[0]);
				wc2_out(wctx, 0x5a000001);
				wc2_out(wctx, 0x5b000001);
			}
			cx += w;
		}
		cy += rows;
	}
	_mesa_unmap_pbo_source(ctx, unpack);
	wctx->color_valid = false;
	wctx->tc_valid = false;
	wctx->hw_dirty = true;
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
 * glCopyPixels on the engine (FEATURES-NOTES 7 "CopyPixels", W2K wcgdd
 * 0x78392): the ICD's fragment state, then the copy block with the
 * direction that keeps overlapping copies right.  Source and destination
 * are the context's back buffer, the source inside it.
 */
static void wc2_copy_pixels(struct gl_context *ctx, GLint srcx, GLint srcy, GLsizei w, GLsizei h,
			    GLint dstx, GLint dsty, GLenum type)
{
	struct wc2_context *wctx = wc2_context(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	const struct gl_viewport_attrib *vp = &ctx->ViewportArray[0];
	GLfloat zx = ctx->Pixel.ZoomX, zy = ctx->Pixel.ZoomY;
	float sx0 = srcx + 0.5f, sy0 = srcy + 0.5f, sx1 = sx0 + w, sy1 = sy0 + h;
	float dxa = MIN2(dstx, dstx + w * zx), dxb = MAX2(dstx, dstx + w * zx);
	float dya = MIN2(dsty, dsty + h * zy), dyb = MAX2(dsty, dsty + h * zy);
	uint32_t op, dir, g10, zoom = zx != 1.0f || zy != 1.0f, ysrc, xsrc;
	bool colour = type == GL_COLOR;
	GLubyte c[4];
	int i;

	if (colour && wc2_imaging(ctx, GL_RGBA)) {
		dri_imaging_copy_pixels(ctx, srcx, srcy, w, h, dstx, dsty);
		return;
	}
	wc2_validate(ctx);
	if (wctx->fallback || wctx->target < 0 || wctx->hw.tex || ctx->Fog.Enabled ||
	    ctx->RenderMode != GL_RENDER || ctx->ReadBuffer != fb || w <= 0 || h <= 0 ||
	    srcx < 0 || srcy < 0 || srcx + w > (GLint)fb->Width || srcy + h > (GLint)fb->Height ||
	    (colour && (ctx->_ImageTransferState || fb->_ColorReadBufferIndex != BUFFER_BACK_LEFT)) ||
	    (type == GL_DEPTH && (ctx->Pixel.DepthScale != 1.0f || ctx->Pixel.DepthBias != 0.0f ||
				  !fb->Visual.depthBits)) ||
	    (type == GL_STENCIL && (ctx->Pixel.MapStencilFlag || ctx->Pixel.IndexShift ||
				    ctx->Pixel.IndexOffset || !fb->Visual.stencilBits)) ||
	    (zoom && (fabsf(zx) > 1.0f || fabsf(zy) > 1.0f ||
		      (wc2_zoom_word(zy) & 0x7fff)))) {
		_swrast_CopyPixels(ctx, srcx, srcy, w, h, dstx, dsty, type);
		return;
	}

	/* the same buffer: the direction keeps the source ahead of the destination */
	if (!(dxa < sx1 && dxb > sx0 && dya < sy1 && dyb > sy0)) {
		dir = (zy < 0 ? 0x0a : 0x08) | (zx < 0);
	} else {
		float below = sy0 - MIN2(sy0, dya), above = MAX2(sy1, dyb) - sy1;
		float left = sx0 - MIN2(sx0, dxa), right = MAX2(sx1, dxb) - sx1;

		if (below > above)
			dir = (zy < 0 ? 0x0a : 0x08) | (zx < 0);
		else if (below < above || left > right)
			dir = (zy < 0 ? 0x00 : 0x02) | (zx < 0);
		else if (left < right)
			dir = (zy < 0 ? 0x04 : 0x06) | (zx >= 0);
		else
			return;		/* coincident: nothing moves */
	}
	op = type == GL_DEPTH ? 0x39001300 : type == GL_STENCIL ? 0x3b000300 : 0x33f01300;
	op |= (zx < 0) | (zy < 0) << 1;
	g10 = (wctx->hw.g1[0] & ~0x40000u) | (zoom ? 0x800 : 0);
	for (i = 0; i < 4; i++)
		UNCLAMPED_FLOAT_TO_UBYTE(c[i], ctx->Current.RasterColor[i]);
	/* screen rows from the top: bit 3 starts at the bottom row, bit 2 at the last column */
	ysrc = wctx->oy + fb->Height - 1 - (dir & 8 ? srcy : srcy + h - 1);
	xsrc = wctx->ox + (dir & 4 ? srcx + w - 1 : srcx);

	wc2_cmd_space(wctx, 40);
	wc2_prim_end(wctx);
	wc2_out(wctx, WC2_RAST(2));
	wc2_out(wctx, 0x5b000002);
	wc2_out(wctx, 0x5a000000);
	if (zoom) {
		wc2_out(wctx, WC2_RAST(3));
		wc2_out(wctx, 0x61000c00);
		wc2_out(wctx, wc2_zoom_word(zx));
		wc2_out(wctx, wc2_zoom_word(zy));
	}
	if (type == GL_DEPTH) {
		wc2_out(wctx, WC2_RAST(2));
		wc2_out(wctx, 0x61400000);
		wc2_out(wctx, 0);
	}
	if (type == GL_STENCIL) {
		wc2_out(wctx, WC2_RAST(4));
		wc2_out(wctx, 0x61000001);
		wc2_out(wctx, g10);
	} else {
		wc2_out(wctx, WC2_RAST(5));
		wc2_out(wctx, 0x61080001);
		wc2_out(wctx, g10);
		wc2_out(wctx, c[0] | c[1] << 8 | c[2] << 16 | (uint32_t)c[3] << 24);
	}
	wc2_out(wctx, 0x5a000001);
	wc2_out(wctx, 0x5b000001);
	wc2_out(wctx, WC2_RAST(2));
	wc2_out(wctx, 0x5b000002);
	wc2_out(wctx, 0x5a000000);
	wc2_out(wctx, WC2_RAST(0xb));
	wc2_out(wctx, 0x54ff01ff);
	wc2_out(wctx, 0x51000000);
	wc2_out(wctx, 0x64080a00);
	wc2_out(wctx, wctx->hw.g4[9]);
	wc2_out(wctx, 0);
	wc2_out(wctx, 0);
	wc2_out(wctx, op | dir);
	wc2_out(wctx, fui((dir & 1 ? dxb : dxa) - vp->X + WC2_PIXEL_BIAS));
	wc2_out(wctx, fui((dir & 2 ? dyb : dya) - vp->Y + WC2_PIXEL_BIAS));
	wc2_out(wctx, (uint32_t)h << 16 | w);
	wc2_out(wctx, ysrc << 16 | xsrc);
	wc2_out(wctx, WC2_RAST(2));
	wc2_out(wctx, 0x5a000001);
	wc2_out(wctx, 0x5b000001);
	/* the copy changed g1, g4: the state image again */
	wctx->hw_dirty = true;
}

/* read op and bytes per pixel (FEATURES-NOTES 7 "ReadPixels"), 0 when not on the engine */
static uint32_t wc2_read_op(struct gl_context *ctx, GLenum format, GLenum type, unsigned *bpp)
{
	*bpp = 1;
	if (type == GL_UNSIGNED_BYTE) {
		switch (format) {
		case GL_RGBA: *bpp = 4; return 0x41f08002;
		case GL_BGRA: *bpp = 4; return 0x41f88002;
		case GL_RGB: *bpp = 3; return 0x41708002;
		case GL_BGR: *bpp = 3; return 0x41788002;
		case GL_RED: return 0x41108002;
		case GL_GREEN: return 0x41208002;
		case GL_BLUE: return 0x41408002;
		case GL_ALPHA: return 0x41808002;
		case GL_STENCIL_INDEX:
			return ctx->Pixel.MapStencilFlag || ctx->Pixel.IndexShift ||
			       ctx->Pixel.IndexOffset ? 0 : 0x4400a002;
		}
	}
	/* the board returns depth scaled to 32 bits: GL UNSIGNED_INT as the ICD */
	if (format == GL_DEPTH_COMPONENT && type == GL_UNSIGNED_INT &&
	    ctx->Pixel.DepthScale == 1.0f && ctx->Pixel.DepthBias == 0.0f) {
		*bpp = 4;
		return 0x43001002;
	}
	return 0;
}

/*
 * glReadPixels of the back buffer through the kernel's read block: rows
 * come bottom first without padding, the pack layout is applied here.
 */
static void wc2_read_pixels(struct gl_context *ctx, GLint x, GLint y, GLsizei width,
			    GLsizei height, GLenum format, GLenum type,
			    const struct gl_pixelstore_attrib *pack, GLvoid *pixels)
{
	struct wc2_context *wctx = wc2_context(ctx);
	struct gl_framebuffer *fb = ctx->ReadBuffer;
	struct gl_pixelstore_attrib clipped = *pack;
	struct drm_wildcat2_read_pixels rp = { 0 };
	unsigned bpp;
	uint32_t op = wc2_read_op(ctx, format, type, &bpp);
	const GLint x0 = x, y0 = y;
	const GLsizei w0 = width, h0 = height;
	GLvoid *pixels0 = pixels;
	GLubyte *tmp, *dst;
	GLsizei j;

	if (wc2_imaging(ctx, format)) {
		dri_imaging_read_pixels(ctx, x, y, width, height, format, type, pack, pixels);
		return;
	}
	wc2_validate(ctx);
	/* swrast wrote what a fallback drew through the aperture: it reads it back too */
	if (!op || wctx->fallback || wctx->target < 0 || fb != ctx->DrawBuffer || pack->SwapBytes ||
	    pack->Invert ||
	    (op >> 24 == 0x41 && (ctx->_ImageTransferState ||
				   fb->_ColorReadBufferIndex != BUFFER_BACK_LEFT)) ||
	    (op >> 24 == 0x43 && !fb->Visual.depthBits) ||
	    (op >> 24 == 0x44 && !fb->Visual.stencilBits)) {
		_mesa_readpixels(ctx, x, y, width, height, format, type, pack, pixels);
		return;
	}
	if (!_mesa_clip_readpixels(ctx, &x, &y, &width, &height, &clipped))
		return;
	pixels = _mesa_map_pbo_dest(ctx, &clipped, pixels);
	if (!pixels)
		return;
	tmp = malloc((size_t)width * height * bpp + 4);
	if (tmp) {
		wc2_cmd_flush(wctx);
		rp.op = op;
		rp.g1_0 = wctx->hw.g1[0] & ~0x40000u;
		rp.g4_9 = wctx->hw.g4[9];
		rp.x = wctx->ox + x;
		rp.y = wctx->oy + fb->Height - 1 - y;
		rp.w = width;
		rp.h = height;
		rp.data = (uintptr_t)tmp;
		if (drmCommandWrite(wctx->screen->fd, DRM_WILDCAT2_READ_PIXELS, &rp, sizeof(rp))) {
			free(tmp);
			tmp = NULL;
		}
	}
	if (tmp) {
		for (j = 0; j < height; j++) {
			dst = _mesa_image_address2d(&clipped, pixels, width, height, format, type, j, 0);
			memcpy(dst, tmp + (size_t)j * width * bpp, (size_t)width * bpp);
		}
		free(tmp);
		/* the read changed g1[0] and g4[9]: the state image again */
		wctx->hw_dirty = true;
	}
	_mesa_unmap_pbo_dest(ctx, &clipped);
	if (!tmp)
		_mesa_readpixels(ctx, x0, y0, w0, h0, format, type, pack, pixels0);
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
	functions->CopyPixels = wc2_copy_pixels;
	functions->ReadPixels = wc2_read_pixels;
	functions->Accum = wc2_accum;
}
