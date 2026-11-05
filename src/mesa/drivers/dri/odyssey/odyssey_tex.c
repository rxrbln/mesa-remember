// SPDX-License-Identifier: MIT
/*
 * SGI VPro (Odyssey) textures
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * Texture images live in host memory (swrast samples them in fallbacks)
 * and every level of a texture on the board in its own BOARD object
 * (IRIX: one PMM group per texture, the levels as indices).  Levels are
 * sent by the traced PIO packets (3D 12 "Texture PIO", 12b, T) before the
 * draw that uses them.  Hardware texturing is limited to what the traces
 * cover: one unit, 2D (and 1D as one row), levels up to 32 texels wide and
 * 64 rows (64 texel wide levels add a board-generated second entry, 3D 12b,
 * whose semantics are open), the internal formats of the coverage table.
 * Larger textures are box filtered down into those limits by default
 * (driconf odyssey_tex_downscale), compressed ones decompressed on the CPU.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/formats.h"
#include "main/glformats.h"
#include "main/macros.h"
#include "main/mipmap.h"
#include "main/samplerobj.h"
#include "main/teximage.h"
#include "main/texobj.h"
#include "main/texstore.h"
#include "main/texformat.h"
#include "main/texcompress.h"
#include "util/u_memory.h"
#include "swrast/swrast.h"
#include "swrast/s_context.h"
#include "drm-uapi/odyssey_drm.h"

#include "odyssey_context.h"

/* the largest level the traced level tables describe (3D 12b) */
static const struct {
	unsigned max_w, max_h;
} ody_tex_limit = { 32, 64 };

#define ODY_TEX_LEVELS	7	/* log2(64) + 1 */

/* board storage of a level (3D 12b level table, 3D 12 upload words, T) */
struct ody_storage {
	uint32_t buf_mode;	/* 0x11017 w2 of the upload */
	uint32_t level_fmt;	/* 0x10e80+i w1 bits 31..16 */
	uint32_t comps;		/* 0x11c16 w4 bits 25..23 */
	uint32_t cpp;		/* board element bytes */
	bool alpha8;		/* host bytes through 0x15010 */
};

enum {
	ODY_ST_RGBA8, ODY_ST_RGB8, ODY_ST_L8, ODY_ST_A8, ODY_ST_I8, ODY_ST_LA8, ODY_ST_RGBA4,
	ODY_ST_RGB5A1, ODY_ST_COUNT
};

static const struct ody_storage ody_storages[ODY_ST_COUNT] = {
	[ODY_ST_RGBA8] = { 0x080024d0, 0x4110, 6, 4, false },
	[ODY_ST_RGB8] = { 0x080024d0, 0x4110, 5, 4, false },
	[ODY_ST_L8] = { 0x08000020, 0x0040, 2, 2, false },
	[ODY_ST_A8] = { 0x08000020, 0x0000, 1, 2, true },
	[ODY_ST_I8] = { 0x08000020, 0x0020, 4, 2, false },
	[ODY_ST_LA8] = { 0x08000030, 0x00b0, 3, 2, false },
	[ODY_ST_RGBA4] = { 0x08000050, 0x00c0, 6, 2, false },
	[ODY_ST_RGB5A1] = { 0x08000060, 0x00d0, 6, 2, false },
};

struct ody_tex_obj {
	struct gl_texture_object base;
	struct ody_bo *level[ODY_TEX_LEVELS];
	unsigned lw[ODY_TEX_LEVELS], lh[ODY_TEX_LEVELS];	/* sizes of the level objects */
	int lst[ODY_TEX_LEVELS];				/* their storage */
	bool loaded;		/* the board levels hold the current images */
	unsigned shift;		/* board level i is GL level i + shift */
	unsigned up_last;	/* last board level loaded */
	int storage;		/* board storage of the loaded chain */
};

/* texels handed to the PIO upload */
enum ody_texel_out {
	ODY_OUT_RGBA,		/* R, G, B, A bytes */
	ODY_OUT_A,		/* alpha bytes */
	ODY_OUT_WHITE_A,	/* 255, 255, 255, A: alpha textures as luminance alpha */
};

static inline struct ody_tex_obj *ody_tex_obj(struct gl_texture_object *t)
{
	return (struct ody_tex_obj *)t;
}

static int ody_storage_of(const struct gl_texture_image *img)
{
	switch (img->_BaseFormat) {
	case GL_ALPHA:
		return ODY_ST_A8;
	case GL_LUMINANCE:
		return ODY_ST_L8;
	case GL_INTENSITY:
		return ODY_ST_I8;
	case GL_LUMINANCE_ALPHA:
		return ODY_ST_LA8;
	case GL_RGB:
		return ODY_ST_RGB8;
	case GL_RGBA:
		if (img->InternalFormat == GL_RGBA4 || img->InternalFormat == GL_RGBA2)
			return ODY_ST_RGBA4;
		if (img->InternalFormat == GL_RGB5_A1)
			return ODY_ST_RGB5A1;
		return ODY_ST_RGBA8;
	default:
		return -1;
	}
}

static void ody_tex_release(struct ody_context *octx, struct ody_tex_obj *t)
{
	unsigned i;

	/* the current batch names the objects by handle */
	ody_cmd_flush(octx);
	for (i = 0; i < ODY_TEX_LEVELS; i++)
		ody_bo_reference(&t->level[i], NULL);
	t->loaded = false;
	if (octx->tex_bound == &t->base)
		octx->tex_bound = NULL;
}

static struct gl_texture_object *ody_new_texture_object(struct gl_context *ctx, GLuint name,
							 GLenum target)
{
	struct ody_tex_obj *t = CALLOC_STRUCT(ody_tex_obj);

	if (!t)
		return NULL;
	_mesa_initialize_texture_object(ctx, &t->base, name, target);
	t->storage = -1;
	return &t->base;
}

static void ody_delete_texture(struct gl_context *ctx, struct gl_texture_object *tObj)
{
	ody_tex_release(ody_context(ctx), ody_tex_obj(tObj));
	_mesa_delete_texture_object(ctx, tObj);
}

/* board chains are small (within the level limits): any change reloads all */
static void ody_tex_dirty(struct gl_context *ctx, struct gl_texture_image *img)
{
	ody_tex_obj(img->TexObject)->loaded = false;
}

/* host layout: bytes R, G, B, A, alpha textures one byte */
static mesa_format ody_choose_texture_format(struct gl_context *ctx, GLenum target,
					     GLint internalFormat, GLenum format, GLenum type)
{
	switch (internalFormat) {
	case GL_ALPHA:
	case GL_ALPHA4:
	case GL_ALPHA8:
	case GL_ALPHA12:
	case GL_ALPHA16:
		return MESA_FORMAT_A_UNORM8;
	case GL_DEPTH_COMPONENT:
	case GL_DEPTH_COMPONENT16:
	case GL_DEPTH_COMPONENT24:
	case GL_DEPTH_COMPONENT32:
		return _mesa_choose_tex_format(ctx, target, internalFormat, format, type);
	default:
		/* S3TC keeps Mesa's compressed storage (GetCompressedTexImage) */
		if (_mesa_is_compressed_format(ctx, internalFormat) &&
		    _mesa_is_format_compressed(_mesa_choose_tex_format(ctx, target, internalFormat,
								       format, type)))
			return _mesa_choose_tex_format(ctx, target, internalFormat, format, type);
		return ODY_FORMAT_RGBA;
	}
}

static void ody_teximage(struct gl_context *ctx, GLuint dims, struct gl_texture_image *img,
			 GLenum format, GLenum type, const GLvoid *pixels,
			 const struct gl_pixelstore_attrib *packing)
{
	ody_mark(ody_context(ctx), "teximage %ux%u 0x%x", img->Width, img->Height,
		 img->InternalFormat);
	_mesa_store_teximage(ctx, dims, img, format, type, pixels, packing);
	ody_tex_dirty(ctx, img);
}

static void ody_texsubimage(struct gl_context *ctx, GLuint dims, struct gl_texture_image *img,
			    GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d,
			    GLenum format, GLenum type, const GLvoid *pixels,
			    const struct gl_pixelstore_attrib *packing)
{
	ody_mark(ody_context(ctx), "texsubimage %dx%d 0x%x", w, h, format);
	_mesa_store_texsubimage(ctx, dims, img, x, y, z, w, h, d, format, type, pixels, packing);
	ody_tex_dirty(ctx, img);
}

static void ody_compressed_teximage(struct gl_context *ctx, GLuint dims,
				    struct gl_texture_image *img, GLsizei size, const GLvoid *data)
{
	ody_mark(ody_context(ctx), "compressedteximage %ux%u 0x%x", img->Width, img->Height,
		 img->InternalFormat);
	_mesa_store_compressed_teximage(ctx, dims, img, size, data);
	ody_tex_dirty(ctx, img);
}

static void ody_compressed_texsubimage(struct gl_context *ctx, GLuint dims,
				       struct gl_texture_image *img, GLint x, GLint y, GLint z,
				       GLsizei w, GLsizei h, GLsizei d, GLenum format,
				       GLsizei size, const GLvoid *data)
{
	ody_mark(ody_context(ctx), "compressedtexsubimage %dx%d 0x%x", w, h, format);
	_mesa_store_compressed_texsubimage(ctx, dims, img, x, y, z, w, h, d, format, size, data);
	ody_tex_dirty(ctx, img);
}

static void ody_generate_mipmap(struct gl_context *ctx, GLenum target,
				struct gl_texture_object *tObj)
{
	_mesa_generate_mipmap(ctx, target, tObj);
	ody_tex_obj(tObj)->loaded = false;
}

/* the image changed outside TexImage (render to texture readback, swrast) */
void ody_tex_image_changed(struct gl_context *ctx, struct gl_texture_image *img)
{
	ody_tex_dirty(ctx, img);
}

static uint32_t ody_tex_word(uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
	return r << 24 | g << 16 | b << 8 | a;
}

/*
 * The texels of a Mesa image as RGBA or alpha bytes, rows bottom up:
 * compressed images decompressed (main/texcompress), the host formats of
 * ody_choose_texture_format copied.  NULL: a format without a path.
 */
static GLubyte *ody_image_bytes(struct gl_context *ctx, struct gl_texture_image *img,
				enum ody_texel_out out)
{
	const unsigned w = img->Width, h = img->Height, bpp = out == ODY_OUT_A ? 1 : 4;
	const mesa_format fmt = img->TexFormat;
	GLubyte *bytes, *map;
	GLint stride;
	unsigned x, y;

	if (fmt != ODY_FORMAT_RGBA && fmt != MESA_FORMAT_A_UNORM8 &&
	    !_mesa_is_format_compressed(fmt))
		return NULL;
	bytes = malloc((size_t)w * h * bpp);
	if (!bytes)
		return NULL;
	ctx->Driver.MapTextureImage(ctx, img, 0, 0, 0, w, h, GL_MAP_READ_BIT, &map, &stride);
	if (!map) {
		free(bytes);
		return NULL;
	}
	if (_mesa_is_format_compressed(fmt)) {
		GLfloat *f = malloc((size_t)w * h * 4 * sizeof(GLfloat));

		if (f) {
			_mesa_decompress_image(fmt, w, h, map, stride, f);
			for (y = 0; y < (size_t)w * h; y++) {
				GLubyte c[4];
				unsigned k;

				for (k = 0; k < 4; k++)
					c[k] = (GLubyte)(CLAMP(f[4 * y + k], 0.0f, 1.0f) * 255.0f + 0.5f);
				if (bpp == 1)
					bytes[y] = c[3];
				else
					memcpy(bytes + 4 * y, c, 4);
			}
			free(f);
		}
		ctx->Driver.UnmapTextureImage(ctx, img, 0);
		if (!f) {
			free(bytes);
			return NULL;
		}
		return bytes;
	}
	for (y = 0; y < h; y++) {
		const GLubyte *row = map + (GLint)y * stride;
		GLubyte *d = bytes + (size_t)y * w * bpp;

		if (fmt == MESA_FORMAT_A_UNORM8) {
			for (x = 0; x < w; x++) {
				if (bpp == 1) {
					d[x] = row[x];
				} else {
					d[4 * x] = d[4 * x + 1] = d[4 * x + 2] =
						out == ODY_OUT_WHITE_A ? 255 : 0;
					d[4 * x + 3] = row[x];
				}
			}
		} else if (bpp == 1) {
			for (x = 0; x < w; x++)
				d[x] = row[4 * x + 3];
		} else {
			memcpy(d, row, (size_t)w * 4);
		}
	}
	ctx->Driver.UnmapTextureImage(ctx, img, 0);
	return bytes;
}

/* box filter of a power of two reduction (the level downscale approximation) */
static GLubyte *ody_box_filter(const GLubyte *src, unsigned sw, unsigned sh, unsigned dw,
			       unsigned dh, unsigned bpp)
{
	const unsigned fx = sw / dw, fy = sh / dh, n = fx * fy;
	GLubyte *dst = malloc((size_t)dw * dh * bpp);
	unsigned x, y, i, j, k;

	if (!dst)
		return NULL;
	for (y = 0; y < dh; y++) {
		for (x = 0; x < dw; x++) {
			for (k = 0; k < bpp; k++) {
				unsigned sum = n / 2;

				for (j = 0; j < fy; j++)
					for (i = 0; i < fx; i++)
						sum += src[((size_t)(y * fy + j) * sw + x * fx + i) * bpp + k];
				dst[((size_t)y * dw + x) * bpp + k] = sum / n;
			}
		}
	}
	return dst;
}

/* 3D 12 "Texture PIO" (t-base-16, x-teximage-rgba8-32, mip levels; T) */
static bool ody_upload_level(struct ody_context *octx, struct ody_tex_obj *t, int storage,
			     const GLubyte *texels, unsigned w, unsigned h, unsigned level)
{
	const struct ody_storage *st = &ody_storages[storage];
	struct ody_hw *s = &octx->hw;
	unsigned x, y;

	if (t->level[level] && (t->lw[level] != w || t->lh[level] != h ||
				t->lst[level] != storage)) {
		/* the batch names the old object */
		ody_cmd_flush(octx);
		ody_bo_reference(&t->level[level], NULL);
	}
	if (!t->level[level]) {
		t->level[level] = ody_bo_create_board(octx->screen->fd, ODYSSEY_GEM_TYPE_TEXTURE,
						      w, h, st->cpp);
		if (!t->level[level])
			return false;
		t->lw[level] = w;
		t->lh[level] = h;
		t->lst[level] = storage;
	}
	/* a PIO transfer never spans two batches: the setup words and the rows */
	ody_cmd_space(octx, 192 + (st->alpha8 ? h * (w / 16) * 5 :
				   w >= 16 ? h * (w / 16) * 17 : h * (4 + w)));

	ody_cmd_space(octx, 6);
	ody_out(octx, ODY_R_PIXMODE);
	ody_out(octx, st->alpha8 ? 1 : 2);
	ody_out(octx, 0);
	ody_out(octx, 0);
	ody_out(octx, 0);
	ody_out(octx, 0);
	ody_emit_sync(octx);
	ody_cmd_space(octx, 6);
	ody_out(octx, ODY_R_PIXFMT);
	ody_out(octx, st->alpha8 ? 0x00013c10 : 0x00013c11);
	s->enables = 0;
	s->enables2 = 0x00002400;
	ody_out(octx, ODY_R_ENABLES);
	ody_out(octx, s->enables);
	ody_out(octx, ODY_R_ENABLES2);
	ody_out(octx, s->enables2);
	ody_emit_sync_long(octx);
	ody_cmd_space(octx, 15 + 5);
	/* the null clip libGLcore sends before a destination word with w2 bit 27 (2b.1, S + T) */
	octx->clip_clobbered = ody_rb_window(octx->target);
	ody_out(octx, ODY_R_CLIPCTL);
	ody_out(octx, 0);
	ody_out(octx, 0);
	ody_out(octx, ODY_R_CLIPRECTS);
	ody_out(octx, 0);
	ody_out(octx, 0x00ffffff);
	for (x = 0; x < 6; x++)
		ody_out(octx, 0);
	ody_out(octx, ODY_R_CLIPBASE);
	ody_out(octx, 0);
	ody_out(octx, 0);
	s->buffer[0] = t->level[level]->board_base;
	s->buffer[1] = t->level[level]->pitch16;
	s->buffer[2] = st->buf_mode;
	s->buffer[3] = 0;
	ody_out(octx, ODY_R_BUFFER);
	ody_out(octx, s->buffer[0]);
	ody_out(octx, s->buffer[1]);
	ody_out(octx, s->buffer[2]);
	ody_out(octx, s->buffer[3]);
	ody_emit_sync_after(octx);

	ody_cmd_space(octx, 8 + 4 + 6 + 4 + 9 + 17);
	ody_out(octx, ODY_R_TEXSETUP);
	memset(s->texsetup, 0, sizeof(s->texsetup));
	s->texsetup[4] = st->alpha8 ? 0x03640000 : 0x03644000;
	for (x = 0; x < 7; x++)
		ody_out(octx, s->texsetup[x]);
	memset(s->blend, 0, sizeof(s->blend));
	ody_out(octx, ODY_R_BLEND);
	ody_out(octx, 0);
	ody_out(octx, 0);
	ody_out(octx, 0);
	memset(s->texenv, 0, sizeof(s->texenv));
	s->texenv[0] = 1;
	ody_out(octx, ODY_R_TEXENV);
	for (x = 0; x < 5; x++)
		ody_out(octx, s->texenv[x]);
	ody_out(octx, ODY_R_3E);
	ody_out(octx, 0);
	ody_out(octx, 0);
	ody_out(octx, 0);
	ody_out(octx, ODY_R_3B);
	for (x = 0; x < 4; x++) {
		ody_out(octx, 0x1000);
		ody_out(octx, 0);
	}
	ody_out(octx, ODY_R_38);
	for (x = 0; x < 16; x++)
		ody_out(octx, 0);
	ody_emit_sync(octx);
	ody_cmd_space(octx, 1);
	ody_out(octx, ODY_R_18);
	ody_emit_sync(octx);

	ody_cmd_space(octx, 2 + 3 + 2 + 2 + 1 + 2 + 11 + 3 + 2);
	s->masks = 0x01ffffff;
	ody_out(octx, ODY_R_MASKS);
	ody_out(octx, s->masks);
	/* the destination size, not inclusive bounds (T) */
	s->scissor[0] = w;
	s->scissor[1] = h;
	ody_out(octx, ODY_R_SCISSOR);
	ody_out(octx, s->scissor[0]);
	ody_out(octx, s->scissor[1]);
	ody_out(octx, ODY_R_51);
	ody_out(octx, 1);
	s->polymode = 0xa;
	ody_out(octx, ODY_R_POLYMODE);
	ody_out(octx, s->polymode);
	ody_out(octx, 0x2900812f);
	ody_prim_begin(octx, ODY_PRIM_RECT);
	ody_out(octx, ODY_PIXEL_RECT);
	for (x = 0; x < 4; x++)
		ody_outf(octx, 1.0f);
	ody_outf(octx, 0.0f);
	ody_outf(octx, 0.0f);
	ody_outf(octx, 0.0f);
	ody_outf(octx, (float)w);
	ody_outf(octx, (float)h);
	ody_outf(octx, 0.0f);
	ody_out(octx, ODY_VERTEX2F_RP);
	ody_outf(octx, 0.0f);
	ody_outf(octx, 0.0f);
	ody_out(octx, ODY_R_ROW);
	ody_out(octx, st->alpha8 ? 0x0f001042 : 0x0f00104b);
	ody_out(octx, ODY_ROW_START);

	if (st->alpha8) {
		/* 16 one byte texels per packet; widths below 16 are rejected in validation */
		for (y = 0; y < h; y++) {
			const GLubyte *row = texels + (size_t)y * w;

			for (x = 0; x < w; x += 16) {
				unsigned i;

				ody_cmd_space(octx, 5);
				ody_out(octx, 0x00015010);
				for (i = 0; i < 16; i += 4)
					ody_out(octx, ody_tex_word(row[x + i], row[x + i + 1],
								   row[x + i + 2], row[x + i + 3]));
			}
		}
	} else if (w >= 16) {
		for (y = 0; y < h; y++) {
			const GLubyte *row = texels + (size_t)y * w * 4;

			for (x = 0; x < w; x += 16) {
				unsigned i;

				ody_cmd_space(octx, 17);
				ody_out(octx, ODY_PIXDATA(16));
				for (i = 0; i < 16; i++) {
					const GLubyte *p = row + 4 * (x + i);

					ody_out(octx, ody_tex_word(p[0], p[1], p[2], p[3]));
				}
			}
		}
	} else {
		/* rows of 8, 4, 2 and 1 texels: 0x0f?1104b with the count in bits 23..20 */
		for (y = 0; y < h; y++) {
			const GLubyte *row = texels + (size_t)y * w * 4;

			ody_cmd_space(octx, 3 + 1 + w);
			ody_out(octx, ODY_R_ROW);
			ody_out(octx, 0x0f01104b | (w << 20));
			ody_out(octx, ODY_ROW_START);
			ody_out(octx, ODY_PIXDATA(w));
			for (x = 0; x < w; x++) {
				const GLubyte *p = row + 4 * x;

				ody_out(octx, ody_tex_word(p[0], p[1], p[2], p[3]));
			}
		}
	}
	ody_prim_end(octx);

	ody_emit_sync(octx);
	ody_cmd_space(octx, 7);
	ody_out(octx, s->textured ? 0x290080f3 : 0x290080d6);
	ody_out(octx, ODY_R_PIXMODE);
	ody_out(octx, 0);
	ody_out(octx, 0);
	ody_out(octx, 0);
	ody_out(octx, 0);
	ody_out(octx, 0);
	ody_cmd_use_bo(octx, t->level[level]);
	return true;
}

static uint32_t ody_wrap(GLenum wrap)
{
	switch (wrap) {
	case GL_CLAMP_TO_EDGE: return 1;
	case GL_CLAMP: return 2;
	case GL_CLAMP_TO_BORDER: return 3;
	default: return 0;
	}
}

static uint32_t ody_inset(GLenum wrap)
{
	switch (wrap) {
	case GL_CLAMP_TO_EDGE: return 0x04;
	case GL_CLAMP_TO_BORDER: return 0xfc;
	default: return 0;
	}
}

static uint32_t ody_min_filter(GLenum f)
{
	switch (f) {
	case GL_LINEAR: return 1;
	case GL_NEAREST_MIPMAP_NEAREST: return 2;
	case GL_LINEAR_MIPMAP_NEAREST: return 3;
	case GL_NEAREST_MIPMAP_LINEAR: return 4;
	case GL_LINEAR_MIPMAP_LINEAR: return 5;
	default: return 0;
	}
}

static uint32_t ody_log2(unsigned v)
{
	uint32_t l = 0;

	while ((1u << l) < v)
		l++;
	return l;
}

/*
 * Texture state of unit 0 into hw (texsetup, tex13, texlevel, texenv,
 * textured); uploads levels that changed.  false: the texture needs the
 * software fallback.
 */
bool ody_tex_validate(struct gl_context *ctx, struct ody_hw *hw)
{
	struct ody_context *octx = ody_context(ctx);
	const struct gl_texture_unit *unit = &ctx->Texture.Unit[0];
	const struct gl_fixedfunc_texture_unit *fu = &ctx->Texture.FixedFuncUnit[0];
	struct gl_texture_object *tObj = unit->_Current;
	const struct gl_sampler_object *samp;
	struct gl_texture_image *base;
	struct ody_tex_obj *t;
	enum ody_texel_out out;
	bool mipmap;
	unsigned levels, i, w, h, last, shift = 0;
	int storage, st;
	uint32_t env;
	const GLfloat *ec = fu->EnvColor;

	hw->textured = false;
	memcpy(hw->texsetup, (const uint32_t[7]){ 0x08000000, 0, 0, 0, 0x82, 0, 0 },
	       sizeof(hw->texsetup));
	memset(hw->tex13, 0, sizeof(hw->tex13));
	memset(hw->texlevel, 0, sizeof(hw->texlevel));
	hw->texlevels = 0;
	hw->texenv[0] = 2;
	hw->texenv[1] = (ody_c12(ec[0]) << 12) | ody_c12(ec[1]);
	hw->texenv[2] = (ody_c12(ec[2]) << 12) | ody_c12(ec[3]);
	hw->texenv[3] = hw->texenv[4] = 0;

	if (ctx->Texture._MaxEnabledTexImageUnit < 0 || !tObj)
		return true;
	if (ctx->Texture._MaxEnabledTexImageUnit > 0)
		return false;
	if (tObj->Target != GL_TEXTURE_2D && tObj->Target != GL_TEXTURE_1D)
		return false;
	base = tObj->Image[0][tObj->Attrib.BaseLevel];
	if (!base || tObj->Attrib.BaseLevel != 0 || base->Border)
		return false;
	samp = _mesa_get_samplerobj(ctx, 0);
	t = ody_tex_obj(tObj);
	storage = ody_storage_of(base);
	if (storage < 0)
		return false;
	/* levels above the traced limits: box filtered down (odyssey_tex_downscale) */
	while ((base->Width >> shift) > ody_tex_limit.max_w ||
	       (base->Height >> shift) > ody_tex_limit.max_h)
		shift++;
	if (shift && !octx->tex_downscale)
		return false;
	w = MAX2(base->Width >> shift, 1);
	h = MAX2(base->Height >> shift, 1);
	mipmap = samp->Attrib.MinFilter != GL_NEAREST && samp->Attrib.MinFilter != GL_LINEAR;
	levels = ody_log2(MAX2(w, h)) + 1;
	last = mipmap ? levels - 1 : 0;
	if (!octx->tex_downscale) {
		if (mipmap && (!tObj->_MipmapComplete || (unsigned)tObj->_MaxLevel < last))
			return false;
		for (i = 0; i <= last; i++)
			if (!tObj->Image[0][i] || ody_storage_of(tObj->Image[0][i]) != storage)
				return false;
	}

	switch (fu->EnvMode) {
	case GL_REPLACE: env = 1; break;
	case GL_MODULATE: env = 2; break;
	case GL_DECAL: env = 3; break;
	case GL_BLEND: env = 4; break;
	default: return false;
	}
	/* alpha levels below 16 texels: luminance alpha with white, exact for MODULATE */
	st = storage;
	out = ODY_OUT_RGBA;
	if (storage == ODY_ST_A8) {
		if (MAX2(w >> last, 1) >= 16) {
			out = ODY_OUT_A;
		} else if (env == 2 || octx->tex_downscale) {
			st = ODY_ST_LA8;
			out = ODY_OUT_WHITE_A;
		} else {
			return false;
		}
	}

	if (!t->loaded || t->shift != shift || t->storage != st || t->up_last < last) {
		const unsigned bpp = out == ODY_OUT_A ? 1 : 4;
		GLubyte *base_bytes = NULL;

		for (i = 0; i <= last; i++) {
			const unsigned lw = MAX2(w >> i, 1), lh = MAX2(h >> i, 1);
			struct gl_texture_image *img = i + shift < MAX_TEXTURE_LEVELS ?
						       tObj->Image[0][i + shift] : NULL;
			GLubyte *bytes;
			bool ok;

			if (img && img->Width == lw && img->Height == lh &&
			    ody_storage_of(img) == storage) {
				bytes = ody_image_bytes(ctx, img, out);
			} else {
				if (!base_bytes)
					base_bytes = ody_image_bytes(ctx, base, out);
				bytes = base_bytes ? ody_box_filter(base_bytes, base->Width,
								    base->Height, lw, lh, bpp)
						   : NULL;
			}
			ok = bytes && ody_upload_level(octx, t, st, bytes, lw, lh, i);
			free(bytes);
			if (!ok) {
				free(base_bytes);
				t->loaded = false;
				return false;
			}
		}
		free(base_bytes);
		t->loaded = true;
		t->shift = shift;
		t->storage = st;
		t->up_last = last;
	}
	for (i = 0; i <= last; i++)
		ody_cmd_use_bo(octx, t->level[i]);

	hw->textured = true;
	hw->texenv[0] = env;
	hw->texsetup[0] = (1u << 27) | (ody_log2(w) << 10) | (ody_log2(h) << 5);
	hw->texsetup[1] = w | (ody_inset(samp->Attrib.WrapS) << 16);
	if (tObj->Target == GL_TEXTURE_1D)
		hw->texsetup[2] = h | (ody_inset(GL_CLAMP_TO_EDGE) << 16);
	else
		hw->texsetup[2] = h | (ody_inset(samp->Attrib.WrapT) << 16);
	hw->texsetup[3] = 1;
	hw->texsetup[4] = (1u << 28) | (ody_storages[st].comps << 23) |
			  (ody_wrap(samp->Attrib.WrapS) << 12) |
			  (ody_wrap(tObj->Target == GL_TEXTURE_1D ? GL_CLAMP_TO_EDGE
								   : samp->Attrib.WrapT) << 10) |
			  (ody_min_filter(samp->Attrib.MinFilter) << 5) |
			  (samp->Attrib.MagFilter == GL_LINEAR ? 1u << 1 : 0);
	hw->texsetup[5] = hw->texsetup[6] = 0;
	hw->tex13[2] = 0x00003100;
	hw->tex13[3] = mipmap ? 0x00000f00 : 0;
	for (i = 0; i < levels; i++) {
		hw->texlevel[i][0] = i <= last ? t->level[i]->board_base : 0;
		hw->texlevel[i][1] = (ody_storages[st].level_fmt << 16) | (i <= last ? 2 : 0);
		hw->texlevel[i][2] = 0;
	}
	hw->texlevels = levels;
	octx->tex_bound = tObj;
	return true;
}

/* a new batch names the levels the board samples */
void ody_tex_use_bos(struct ody_context *octx)
{
	struct ody_tex_obj *t;
	unsigned i;

	if (!octx->hw.textured || !octx->tex_bound)
		return;
	t = ody_tex_obj(octx->tex_bound);
	for (i = 0; i < ODY_TEX_LEVELS; i++)
		ody_cmd_use_bo(octx, t->level[i]);
}

void ody_init_texture_funcs(struct dd_function_table *functions)
{
	functions->ChooseTextureFormat = ody_choose_texture_format;
	functions->NewTextureObject = ody_new_texture_object;
	functions->DeleteTexture = ody_delete_texture;
	functions->TexImage = ody_teximage;
	functions->TexSubImage = ody_texsubimage;
	functions->CompressedTexImage = ody_compressed_teximage;
	functions->CompressedTexSubImage = ody_compressed_texsubimage;
	functions->GenerateMipmap = ody_generate_mipmap;
	functions->RenderTexture = ody_render_texture;
	functions->FinishRenderTexture = ody_finish_render_texture;
	functions->NewRenderbuffer = ody_new_renderbuffer;
}
