// SPDX-License-Identifier: MIT
/*
 * SGI VPro (Odyssey) textures
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * Texture images live in host memory (swrast samples them in fallbacks);
 * on the board a texture is one TEXTURE object with its levels contiguous
 * (texture reference 1.1: tiles · 256 · bytes per texel each, one-byte
 * texels in two bytes).  Levels go up by DMA from 16384 texels and by the
 * PIO strips of at most 48 texels below (1.4), the level table 0x10e80+i
 * carries address and format | tile columns (1.2), non-mipmapped textures
 * wider or taller than 32 get the board-rendered reduced levels (1.3).
 * Texture state words as 2.1..2.4.  One unit; 1-D, 2-D and 3-D (level 0,
 * level table w2 the slice pitch).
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
#include "main/texgetimage.h"
#include "main/texcompress.h"
#include "main/format_unpack.h"
#include "drivers/common/meta.h"
#include "util/u_atomic.h"
#include "util/u_memory.h"
#include "swrast/swrast.h"
#include "swrast/s_context.h"
#include "drm-uapi/odyssey_drm.h"

#include "odyssey_context.h"

#define ODY_TEX_MAX_LEVELS	16	/* log2(32768) + 1 */
#define ODY_TEX_REDUCE_ENTRY	60	/* level table entry of the reduction source (1.2) */
#define ODY_TEX_REDUCE_CUTOFF	5	/* GL_ODY_AUTO_MIPMAP_LEVELS_CUTOFF default: 32 */
#define ODY_TEX_DMA_TEXELS	65536	/* PIO below (the vendor DMAs from 16384): a DMA idles the board, queued behind the stream */
/* PIO strip width (1.4): 48 texels on Buzz A, 112 on Buzz B (variants reference 4, T) */
#define ODY_TEX_STRIP(os)	(ody_buzz_b(os) ? 112u : 48u)
#define ODY_TEX_PIECE_DW	16384	/* PIO words of one rectangle */
/* odyssey_tex_downscale (opt-in approximation): levels box filtered into this */
#define ODY_TEX_DOWNSCALE_MAX	256

/* board storage of a level (texture reference 1.6, T) */
struct ody_storage {
	uint32_t level_fmt;	/* level table w1 bits 31..16 */
	uint32_t comps;		/* 0x11c16 w4 bits 25..23 */
	uint32_t cpp;		/* board bytes per texel */
	uint32_t buf_mode;	/* 0x11017 w2 of the upload / reduction destination */
	bool alpha8;		/* host bytes through 0x15010 */
	uint32_t dma;		/* ODYSSEY_TEX_* of the DMA from RGBA8888, 0: PIO only */
};

enum {
	ODY_ST_RGBA8, ODY_ST_RGB8, ODY_ST_RGB10A2, ODY_ST_RGBA4, ODY_ST_RGB4, ODY_ST_RGB5A1,
	ODY_ST_RGB5, ODY_ST_L8, ODY_ST_A8, ODY_ST_I8, ODY_ST_LA8, ODY_ST_COUNT
};

static const struct ody_storage ody_storages[ODY_ST_COUNT] = {
	[ODY_ST_RGBA8] = { 0x4110, 6, 4, 0x080024d0, false, ODYSSEY_TEX_RGBA8 },
	[ODY_ST_RGB8] = { 0x4110, 5, 4, 0x080024d0, false, ODYSSEY_TEX_RGBA8 },
	[ODY_ST_RGB10A2] = { 0x4120, 6, 4, 0x080024e0, false, ODYSSEY_TEX_RGB10_A2 },
	[ODY_ST_RGBA4] = { 0x00c0, 6, 2, 0x08000050, false, ODYSSEY_TEX_16BIT },
	[ODY_ST_RGB4] = { 0x00c0, 5, 2, 0x08000050, false, ODYSSEY_TEX_16BIT },
	[ODY_ST_RGB5A1] = { 0x00d0, 6, 2, 0x08000060, false, ODYSSEY_TEX_16BIT },
	[ODY_ST_RGB5] = { 0x00d0, 5, 2, 0x08000060, false, ODYSSEY_TEX_16BIT },
	[ODY_ST_L8] = { 0x0040, 2, 2, 0x08000020, false, ODYSSEY_TEX_16BIT },
	[ODY_ST_A8] = { 0x0000, 1, 2, 0x08000020, true, 0 },
	[ODY_ST_I8] = { 0x0020, 4, 2, 0x08000020, false, ODYSSEY_TEX_16BIT },
	[ODY_ST_LA8] = { 0x00b0, 3, 2, 0x08000030, false, ODYSSEY_TEX_16BIT },
};

/* the board copy of a texture: levels (GL levels from the base, or reductions) */
struct ody_tex_obj {
	struct gl_texture_object base;
	struct ody_bo *bo;
	int storage;				/* board storage of the chain, -1 none */
	unsigned w, h, d, nlevels, nreduced;	/* layout of bo */
	uint32_t off[ODY_TEX_MAX_LEVELS];	/* level starts in 16-byte units */
	unsigned base_level, shift;		/* GL level of board level 0, downscale */
	uint32_t dirty;				/* board levels to load, bit per level */
	uint32_t stale;				/* GL levels whose host image the board holds newer */
	uint32_t gen;				/* GL levels the board generates from the one above */
	struct list_head lru;			/* screen eviction order, while on the board */
	bool on_lru;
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

static void ody_tex_refresh_all(struct gl_context *ctx, struct ody_tex_obj *t);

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
		if (img->InternalFormat == GL_RGB4 || img->InternalFormat == GL_R3_G3_B2)
			return ODY_ST_RGB4;
		if (img->InternalFormat == GL_RGB5)
			return ODY_ST_RGB5;
		return ODY_ST_RGB8;
	case GL_RGBA:
		if (img->InternalFormat == GL_RGBA4 || img->InternalFormat == GL_RGBA2)
			return ODY_ST_RGBA4;
		if (img->InternalFormat == GL_RGB5_A1)
			return ODY_ST_RGB5A1;
		if (img->InternalFormat == GL_RGB10_A2)
			return ODY_ST_RGB10A2;
		return ODY_ST_RGBA8;
	default:
		return -1;
	}
}

static const uint32_t ody_texsetup_off[7] = { 0x08000000, 0, 0, 0, 0x82, 0, 0 };

static void ody_tex_lru_remove(struct ody_context *octx, struct ody_tex_obj *t);

static void ody_tex_release(struct ody_context *octx, struct ody_tex_obj *t)
{
	ody_tex_lru_remove(octx, t);
	/* the current batch names the object by handle */
	if (t->bo)
		ody_cmd_flush(octx);
	ody_bo_reference(&t->bo, NULL);
	t->storage = -1;
	t->dirty = ~0u;
	/* the restore stream must not name the freed levels */
	if (octx->tex_bound == &t->base && octx->hw.textured) {
		ody_hw_oob(octx);
		memset(octx->hw.texlevel, 0, sizeof(octx->hw.texlevel));
		memcpy(octx->hw.texsetup, ody_texsetup_off, sizeof(octx->hw.texsetup));
		octx->hw.textured = false;
	}
}

static struct gl_texture_object *ody_new_texture_object(struct gl_context *ctx, GLuint name,
							 GLenum target)
{
	struct ody_tex_obj *t = CALLOC_STRUCT(ody_tex_obj);

	if (!t)
		return NULL;
	_mesa_initialize_texture_object(ctx, &t->base, name, target);
	t->storage = -1;
	t->dirty = ~0u;
	return &t->base;
}

static void ody_delete_texture(struct gl_context *ctx, struct gl_texture_object *tObj)
{
	ody_tex_release(ody_context(ctx), ody_tex_obj(tObj));
	_mesa_delete_texture_object(ctx, tObj);
}

/* a GL level changed: its board level (and every reduction, a downscaled chain) reload */
static void ody_tex_dirty(struct gl_context *ctx, struct gl_texture_image *img)
{
	struct ody_tex_obj *t = ody_tex_obj(img->TexObject);
	const int i = (int)img->Level - (int)t->base_level;

	/* the upload goes with the next validation */
	ody_context(ctx)->state_dirty = true;
	if (t->shift || t->nreduced || i < 0 || i >= ODY_TEX_MAX_LEVELS)
		t->dirty = ~0u;
	else
		t->dirty |= 1u << i;
}

/* host layout: bytes R, G, B, A, alpha textures one byte, S3TC compressed */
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
	ody_tex_obj(img->TexObject)->stale &= ~(1u << img->Level);
	ody_tex_obj(img->TexObject)->gen &= ~(1u << img->Level);
	_mesa_store_teximage(ctx, dims, img, format, type, pixels, packing);
	ody_tex_dirty(ctx, img);
}

/* a freed image (CopyTexImage reallocation) has no board level to read back */
static void ody_free_teximage_buffer(struct gl_context *ctx, struct gl_texture_image *img)
{
	if (img->TexObject && !img->Face && img->Level < 32) {
		ody_tex_obj(img->TexObject)->stale &= ~(1u << img->Level);
		ody_tex_obj(img->TexObject)->gen &= ~(1u << img->Level);
	}
	_swrast_free_texture_image_buffer(ctx, img);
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
	ody_tex_obj(img->TexObject)->stale &= ~(1u << img->Level);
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

/* pending board generation on the host: a host consumer needs the levels now */
static void ody_tex_gen_host(struct gl_context *ctx, struct ody_tex_obj *t)
{
	if (!t->gen)
		return;
	t->gen = 0;
	_mesa_generate_mipmap(ctx, t->base.Target, &t->base);
	t->dirty = ~0u;
	ody_context(ctx)->state_dirty = true;
}

/*
 * GENERATE_MIPMAP / glGenerateMipmap: the levels below the base of a 2-D
 * RGBA8 / RGB8 texture are drawn on the board from the level above at the
 * next validation (the reduction draw of 1.3), the host images allocated
 * without texels and read back when a host consumer maps them.
 * ODYSSEY_GENMIPMAP: 0 Mesa's host box filter, 1 the board as libGLcore
 * draws reductions (NEAREST), 2 the board with LINEAR at the corners of
 * each 2x2 source block (default: box within 1 of exact on a V6).
 */
static void ody_generate_mipmap(struct gl_context *ctx, GLenum target,
				struct gl_texture_object *tObj)
{
	struct ody_context *octx = ody_context(ctx);
	struct ody_tex_obj *t = ody_tex_obj(tObj);
	const unsigned b = tObj->Attrib.BaseLevel;
	struct gl_texture_image *base = tObj->Image[0][b];
	const int storage = base ? ody_storage_of(base) : -1;
	unsigned max, l;

	if (!octx->gen_mipmap || target != GL_TEXTURE_2D || !base || base->Border ||
	    _mesa_is_format_compressed(base->TexFormat) || octx->tex_downscale ||
	    (storage != ODY_ST_RGBA8 && storage != ODY_ST_RGB8)) {
		ody_tex_gen_host(ctx, t);
		_mesa_generate_mipmap(ctx, target, tObj);
		t->dirty = ~0u;
		return;
	}
	/* pending levels follow the new base too */
	max = MIN2((unsigned)_mesa_max_texture_levels(ctx, target) - 1, tObj->Attrib.MaxLevel);
	max = MIN2(max, 31u);
	_mesa_prepare_mipmap_levels(ctx, tObj, b, max);
	for (l = b + 1; l <= max && tObj->Image[0][l]; l++) {
		t->gen |= 1u << l;
		t->stale &= ~(1u << l);
		if (l - b < ODY_TEX_MAX_LEVELS)
			t->dirty |= 1u << (l - b);
	}
	octx->state_dirty = true;
}

static bool ody_copy_tex_board(struct gl_context *ctx, struct gl_texture_image *img, GLint x,
			       GLint y, GLint z, struct gl_renderbuffer *rb, GLint sx, GLint sy,
			       GLsizei w, GLsizei h);

/*
 * glCopyTex(Sub)Image: a level on the board gets the framebuffer copy
 * (coverage 5.2) and its host image goes stale, read back from the board
 * when a host consumer maps it; otherwise the read buffer region through
 * its host copy (one transfer of the rows) into the image, uploaded at
 * the next validation.
 */
static void ody_copy_tex_sub_image(struct gl_context *ctx, GLuint dims,
				   struct gl_texture_image *img, GLint x, GLint y, GLint z,
				   struct gl_renderbuffer *rb, GLint sx, GLint sy, GLsizei w, GLsizei h)
{
	const bool depth = _mesa_get_format_base_format(rb->Format) == GL_DEPTH_COMPONENT;
	const unsigned comps = depth ? 1 : 4;
	float *buf;
	GLubyte *map;
	GLint stride, r;

	ody_mark(ody_context(ctx), "copytexsubimage %dx%d", w, h);
	if (_mesa_is_format_compressed(img->TexFormat) ||
	    (depth != (img->_BaseFormat == GL_DEPTH_COMPONENT)) ||
	    _mesa_get_format_base_format(rb->Format) == GL_DEPTH_STENCIL ||
	    _mesa_get_format_base_format(rb->Format) == GL_STENCIL_INDEX) {
		_mesa_meta_CopyTexSubImage(ctx, dims, img, x, y, z, rb, sx, sy, w, h);
		return;
	}
	ody_prepare_render(ody_context(ctx));
	if (!depth && ody_copy_tex_board(ctx, img, x, y, z, rb, sx, sy, w, h)) {
		ody_tex_obj(img->TexObject)->stale |= 1u << img->Level;
		return;
	}
	if (!ody_context(ctx)->warned_copytex && getenv("ODYSSEY_DEBUG")) {
		fprintf(stderr, "odyssey: CopyTexSubImage %dx%d through the host (%s from %s)\n", w, h,
			_mesa_get_format_name(img->TexFormat), _mesa_get_format_name(rb->Format));
		ody_context(ctx)->warned_copytex = true;
	}
	buf = malloc((size_t)w * h * comps * sizeof(float));
	if (!buf) {
		_mesa_error(ctx, GL_OUT_OF_MEMORY, "glCopyTexSubImage");
		return;
	}
	ctx->Driver.MapRenderbuffer(ctx, rb, sx, sy, w, h, GL_MAP_READ_BIT, &map, &stride, false);
	if (!map) {
		free(buf);
		_mesa_error(ctx, GL_OUT_OF_MEMORY, "glCopyTexSubImage");
		return;
	}
	for (r = 0; r < h; r++) {
		if (depth)
			_mesa_unpack_float_z_row(rb->Format, w, map + r * stride, buf + (size_t)r * w);
		else
			_mesa_unpack_rgba_row(rb->Format, w, map + r * stride,
					      (GLfloat (*)[4])(buf + (size_t)r * w * 4));
	}
	ctx->Driver.UnmapRenderbuffer(ctx, rb);
	ctx->Driver.TexSubImage(ctx, dims, img, x, y, z, w, h, 1,
				depth ? GL_DEPTH_COMPONENT : GL_RGBA, GL_FLOAT, buf,
				&ctx->DefaultPacking);
	free(buf);
}

/* the image changed outside TexImage (render to texture readback, swrast) */
void ody_tex_image_changed(struct gl_context *ctx, struct gl_texture_image *img)
{
	ody_tex_dirty(ctx, img);
}

/*
 * A rendered FBO colour buffer into its texture level on the board (the
 * pbuffer CopyTexSubImage of memory reference 2c.4); false: the level is
 * not on the board as it is, the caller reads the buffer back
 */
bool ody_tex_copy_from_rb(struct gl_context *ctx, struct gl_texture_image *img,
			  struct gl_renderbuffer *rb)
{
	ody_prepare_render(ody_context(ctx));
	if (!ody_copy_tex_board(ctx, img, 0, 0, 0, rb, 0, 0, rb->Width, rb->Height))
		return false;
	ody_tex_obj(img->TexObject)->stale |= 1u << img->Level;
	return true;
}

static uint32_t ody_tex_word(uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
	return r << 24 | g << 16 | b << 8 | a;
}

static unsigned ody_tex_cols(unsigned w)
{
	return MAX2(2, w / 16);
}

/* 16-byte units of a level: tiles · 256 · bytes per texel (1.1) */
static uint32_t ody_level_units(unsigned w, unsigned h, unsigned d, unsigned cpp)
{
	return ody_tex_cols(w) * ((h + 15) / 16) * d * 16 * cpp;
}

/*
 * The texels of a Mesa image as RGBA or alpha bytes, rows bottom up:
 * compressed images decompressed (main/texcompress), the host formats of
 * ody_choose_texture_format copied.  NULL: a format without a path.
 */
static GLubyte *ody_image_bytes(struct gl_context *ctx, struct gl_texture_image *img,
				unsigned slice, enum ody_texel_out out)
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
	ctx->Driver.MapTextureImage(ctx, img, slice, 0, 0, w, h, GL_MAP_READ_BIT, &map, &stride);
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
		ctx->Driver.UnmapTextureImage(ctx, img, slice);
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
	ctx->Driver.UnmapTextureImage(ctx, img, slice);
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


/*
 * The pixel path state of a PIO upload into texture memory (1.4, T); sc:
 * a framebuffer copy into the level, with the scissor on the destination
 * rectangle and the CopyPixels pixel mode (coverage 5.2, T)
 */
static void ody_tex_pio_state(struct ody_context *octx, int storage, uint32_t addr,
			      unsigned cols, unsigned w, unsigned h, const uint32_t *sc)
{
	const struct ody_storage *st = &ody_storages[storage];
	struct ody_hw *s = ody_hw_oob(octx);
	unsigned x;

	/*
	 * the primitives before drained first (the flush preamble of the
	 * readback paths): without it the board locks up when a texture load
	 * follows drawing in one batch at full port speed (decal, Quake)
	 */
	ody_emit_read_drain(octx);
	/* three separators before the image mode word (x-teximage-*, T) */
	ody_cmd_space(octx, 9);
	for (x = 0; x < 3; x++)
		ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_R_PIXMODE);
	ody_out(octx, st->alpha8 ? 1 : 2);
	for (x = 0; x < 4; x++)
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
	s->buffer[0] = addr;
	s->buffer[1] = cols;
	s->buffer[2] = st->buf_mode;
	s->buffer[3] = 0;
	ody_out(octx, ODY_R_BUFFER);
	for (x = 0; x < 4; x++)
		ody_out(octx, s->buffer[x]);
	ody_emit_sync_after(octx);

	ody_cmd_space(octx, 8 + 4 + 6 + 4 + 9 + 17);
	ody_out(octx, ODY_R_TEXSETUP);
	memset(s->texsetup, 0, sizeof(s->texsetup));
	s->texsetup[4] = st->alpha8 || sc ? 0x03640000 : 0x03644000;
	for (x = 0; x < 7; x++)
		ody_out(octx, s->texsetup[x]);
	memset(s->blend, 0, sizeof(s->blend));
	ody_out(octx, ODY_R_BLEND);
	for (x = 0; x < 3; x++)
		ody_out(octx, 0);
	memset(s->texenv, 0, sizeof(s->texenv));
	s->texenv[0] = 1;
	ody_out(octx, ODY_R_TEXENV);
	for (x = 0; x < 5; x++)
		ody_out(octx, s->texenv[x]);
	ody_out(octx, ODY_R_3E);
	for (x = 0; x < 3; x++)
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

	ody_cmd_space(octx, 2 + 3 + 2 + 2 + 1);
	s->masks = 0x01ffffff;
	ody_out(octx, ODY_R_MASKS);
	ody_out(octx, s->masks);
	/* uploads: the level size, not inclusive bounds; copies: the inclusive rectangle (T) */
	s->scissor[0] = sc ? sc[0] : w;
	s->scissor[1] = sc ? sc[1] : h;
	ody_out(octx, ODY_R_SCISSOR);
	ody_out(octx, s->scissor[0]);
	ody_out(octx, s->scissor[1]);
	ody_out(octx, ODY_R_51);
	ody_out(octx, 1);
	s->polymode = 0xa;
	ody_out(octx, ODY_R_POLYMODE);
	ody_out(octx, s->polymode);
	ody_out(octx, 0x2900812f);
}

/* the end of x-teximage-*: sync, program section, sync, separators, image mode 0, sync (T) */
static void ody_tex_pio_end(struct ody_context *octx)
{
	ody_emit_pixel_end_kind(octx, ODY_END_TEX, false);
}

/* data words of one rectangle row piece */
static unsigned ody_tex_row_words(const struct ody_storage *st, unsigned sw)
{
	if (st->alpha8)
		return sw / 16 * 5;
	return sw >= 16 ? sw / 16 * 17 : 4 + sw;
}

/*
 * PIO upload of a level (1.4): vertical strips of at most 48 texels, each
 * a rectangle with its rows in host order, 16 texels per packet; rows
 * narrower than 16 one packet per row.  Long strips are cut into row
 * pieces (TexSubImage rectangles); a batch may end between rectangles,
 * the state goes again then.
 */
static void ody_tex_pio(struct ody_context *octx, int storage, uint32_t addr, unsigned cols,
			const GLubyte *texels, unsigned w, unsigned h)
{
	const struct ody_storage *st = &ody_storages[storage];
	const unsigned bpp = st->alpha8 ? 1 : 4;
	unsigned x0, y0, x, y, i;

	ody_tex_pio_state(octx, storage, addr, cols, w, h, NULL);
	for (x0 = 0; x0 < w; x0 += ODY_TEX_STRIP(octx->screen)) {
		const unsigned sw = MIN2(ODY_TEX_STRIP(octx->screen), w - x0);
		const unsigned rw = ody_tex_row_words(st, sw);
		const unsigned piece = MIN2(ODY_TEX_PIECE_DW, octx->max_dw / 2);
		const unsigned rows = MAX2(1, MIN2(h, piece / rw));

		for (y0 = 0; y0 < h; y0 += rows) {
			const unsigned sh = MIN2(rows, h - y0);

			if (!ody_cmd_fits(octx, 24 + sh * rw)) {
				ody_cmd_flush(octx);
				ody_tex_pio_state(octx, storage, addr, cols, w, h, NULL);
			}
			ody_cmd_space(octx, 24 + sh * rw);
			ody_prim_begin(octx, ODY_PRIM_RECT);
			ody_out(octx, ODY_PIXEL_RECT);
			for (i = 0; i < 4; i++)
				ody_outf(octx, 1.0f);
			ody_outf(octx, (float)x0);
			ody_outf(octx, (float)y0);
			ody_outf(octx, 0.0f);
			ody_outf(octx, (float)(x0 + sw));
			ody_outf(octx, (float)(y0 + sh));
			ody_outf(octx, 0.0f);
			ody_out(octx, ODY_VERTEX2I_RP);
			ody_outf(octx, 0.0f);
			ody_outf(octx, 0.0f);
			/* the rectangle's row word, also before rows narrower than 16 (tx-chain-64, T) */
			ody_out(octx, ODY_R_ROW);
			ody_out(octx, st->alpha8 ? 0x0f001042 : 0x0f00104b);
			ody_out(octx, ODY_ROW_START);
			for (y = y0; y < y0 + sh; y++) {
				const GLubyte *row = texels + ((size_t)y * w + x0) * bpp;

				if (st->alpha8) {
					for (x = 0; x < sw; x += 16) {
						ody_out(octx, 0x00015010);
						for (i = 0; i < 16; i += 4)
							ody_out(octx, ody_tex_word(row[x + i], row[x + i + 1],
										   row[x + i + 2],
										   row[x + i + 3]));
					}
				} else if (sw >= 16) {
					for (x = 0; x < sw; x += 16) {
						ody_out(octx, ODY_PIXDATA(16));
						for (i = 0; i < 16; i++) {
							const GLubyte *p = row + 4 * (x + i);

							ody_out(octx, ody_tex_word(p[0], p[1], p[2], p[3]));
						}
					}
				} else {
					/* rows of 8, 4, 2, 1 texels: 0x0f?1104b, count in bits 23..20 */
					ody_out(octx, ODY_R_ROW);
					ody_out(octx, 0x0f01104b | (sw << 20));
					ody_out(octx, ODY_ROW_START);
					ody_out(octx, ODY_PIXDATA(sw));
					for (x = 0; x < sw; x++) {
						const GLubyte *p = row + 4 * x;

						ody_out(octx, ody_tex_word(p[0], p[1], p[2], p[3]));
					}
				}
			}
			ody_prim_end(octx);
		}
	}
	ody_tex_pio_end(octx);
}

/* DMA upload of RGBA host texels into a level (1.4, 1.6; kernel descriptors) */
static bool ody_tex_dma(struct ody_context *octx, struct ody_tex_obj *t, int storage,
			uint32_t off, unsigned cols, const GLubyte *texels, unsigned w, unsigned h)
{
	struct ody_bo *stage;
	bool ok;

	if (!ody_storages[storage].dma)
		return false;
	stage = ody_bo_create_system(octx->screen->fd, (uint64_t)w * h * 4);
	if (!stage || !ody_bo_map(stage)) {
		ody_bo_reference(&stage, NULL);
		return false;
	}
	memcpy(stage->map, texels, (size_t)w * h * 4);
	/*
	 * the upload pixel state first: the column strip DMAs are pixel
	 * rectangles into the 0x11017 destination (tx-fmt128-*, T); the board
	 * takes the level after the commands before it
	 */
	ody_cmd_use_bo(octx, t->bo);
	ody_tex_pio_state(octx, storage, t->bo->board_base + off, cols, w, h, NULL);
	if (octx->async) {
		/* queued after the state batch: the GL thread goes on (submit thread order) */
		const struct drm_odyssey_xfer xf = {
			.direction = ODYSSEY_XFER_TO_BOARD,
			.format = ODYSSEY_FMT_RGBA8888,
			.board_handle = t->bo->handle,
			.host_handle = stage->handle,
			.host_pitch = w * 4,
			.width = w,
			.height = h,
			.tex_format = ody_storages[storage].dma,
			.level_offset = off,
			.level_pitch16 = cols,
		};

		ody_cmd_flush_xfer(octx, ODY_END_TEX, &xf, stage);
		ok = true;
	} else {
		ody_cmd_finish_hold(octx, ODY_END_TEX);
		ok = !ody_xfer_tex(octx->screen->fd, ODYSSEY_XFER_TO_BOARD, ODYSSEY_FMT_RGBA8888,
				   t->bo->handle, stage, 0, w * 4, 0, 0, w, h, ODYSSEY_XFER_FLAG_WAIT,
				   ody_storages[storage].dma, off, cols, NULL);
	}
	ody_bo_reference(&stage, NULL);
	ody_tex_pio_end(octx);
	ody_cmd_flush(octx);
	return ok;
}

static void ody_tex_upload(struct ody_context *octx, struct ody_tex_obj *t, int storage,
			   uint32_t off, unsigned cols, const GLubyte *texels, unsigned w,
			   unsigned h)
{
	if (w * h >= ODY_TEX_DMA_TEXELS && !ody_storages[storage].alpha8 &&
	    ody_tex_dma(octx, t, storage, off, cols, texels, w, h))
		return;
	ody_tex_pio(octx, storage, t->bo->board_base + off, cols, texels, w, h);
}

/*
 * The reduced levels of a non-mipmapped texture (1.3, T): level n + 1 is
 * drawn from level n through level table entry 60 as a textured rectangle
 * 0x8f80b968, with the textured GE program.
 */
static uint32_t ody_min_filter(GLenum f);

static void ody_tex_reduce_levels(struct ody_context *octx, struct ody_tex_obj *t, int storage,
				  unsigned first, unsigned last, bool box)
{
	const struct ody_storage *st = &ody_storages[storage];
	static const uint32_t prologue[] = {
		0x28008000, 0x60808037, 0x28008001, 0x60008203, 0x28008002, 0x60808062,
	};
	struct ody_hw *s = ody_hw_oob(octx);
	unsigned j, i;

	/* the sync before the GE program words (tx-sq-64, T) */
	ody_emit_sync(octx);
	ody_cmd_space(octx, ARRAY_SIZE(prologue));
	memcpy(octx->cmd + octx->cmd_count, prologue, sizeof(prologue));
	octx->cmd_count += ARRAY_SIZE(prologue);
	for (j = first; j <= last; j++) {
		const unsigned sw = MAX2(t->w >> (j - 1), 1), sh = MAX2(t->h >> (j - 1), 1);
		const unsigned dw = MAX2(t->w >> j, 1), dh = MAX2(t->h >> j, 1);
		unsigned l2w = 0, l2h = 0;

		while ((1u << l2w) < sw)
			l2w++;
		while ((1u << l2h) < sh)
			l2h++;
		/*
		 * one level per batch unit, the groups with the PIO path's syncs;
		 * a sync on both sides of every entry 60 change, later levels only
		 * the words libGLcore sends again (tx-max-16384x16, T)
		 */
		ody_cmd_space(octx, 200);
		ody_out(octx, ODY_R_TEXLEVEL(ODY_TEX_REDUCE_ENTRY));
		ody_out(octx, t->bo->board_base + t->off[j - 1]);
		ody_out(octx, st->level_fmt << 16 | ody_tex_cols(sw));
		ody_out(octx, 0);
		ody_emit_sync(octx);
		s->enables = 0;
		s->enables2 = 0x00002410;
		if (j == first) {
			ody_out(octx, ODY_R_ENABLES);
			ody_out(octx, s->enables);
		}
		ody_out(octx, ODY_R_ENABLES2);
		ody_out(octx, s->enables2);
		ody_emit_sync_long(octx);
		octx->clip_clobbered = ody_rb_window(octx->target);
		ody_out(octx, ODY_R_CLIPCTL);
		ody_out(octx, 0);
		ody_out(octx, 0);
		ody_out(octx, ODY_R_CLIPRECTS);
		ody_out(octx, 0);
		ody_out(octx, 0x00ffffff);
		for (i = 0; i < 6; i++)
			ody_out(octx, 0);
		ody_out(octx, ODY_R_CLIPBASE);
		ody_out(octx, 0);
		ody_out(octx, 0);
		s->buffer[0] = t->bo->board_base + t->off[j];
		s->buffer[1] = ody_tex_cols(dw);
		s->buffer[2] = st->buf_mode;
		s->buffer[3] = 0;
		ody_out(octx, ODY_R_BUFFER);
		for (i = 0; i < 4; i++)
			ody_out(octx, s->buffer[i]);
		ody_emit_sync_after(octx);
		memset(s->texsetup, 0, sizeof(s->texsetup));
		s->texsetup[0] = l2w << 10 | l2h << 5;
		s->texsetup[1] = sw;
		s->texsetup[2] = sh;
		/* box: LINEAR at the corner of each 2x2 source block (ODYSSEY_GENMIPMAP=2, V6 verified) */
		s->texsetup[4] = 0x13640000 | (box ? (ody_min_filter(GL_LINEAR) << 5) | (1u << 1) : 0);
		ody_out(octx, ODY_R_TEXSETUP);
		for (i = 0; i < 7; i++)
			ody_out(octx, s->texsetup[i]);
		if (j == first) {
			memset(s->blend, 0, sizeof(s->blend));
			ody_out(octx, ODY_R_BLEND);
			for (i = 0; i < 3; i++)
				ody_out(octx, 0);
			memset(s->texenv, 0, sizeof(s->texenv));
			s->texenv[0] = 1;
			ody_out(octx, ODY_R_TEXENV);
			for (i = 0; i < 5; i++)
				ody_out(octx, s->texenv[i]);
			ody_out(octx, ODY_R_3E);
			for (i = 0; i < 3; i++)
				ody_out(octx, 0);
			ody_out(octx, ODY_R_3B);
			for (i = 0; i < 4; i++) {
				ody_out(octx, 0x1000);
				ody_out(octx, 0);
			}
			ody_out(octx, ODY_R_38);
			for (i = 0; i < 16; i++)
				ody_out(octx, 0);
		}
		ody_out(octx, ODY_R_06);
		ody_out(octx, ODY_TEX_REDUCE_ENTRY);
		ody_emit_sync(octx);
		ody_out(octx, ODY_R_18);
		ody_emit_sync(octx);
		s->masks = 0x01ffffff;
		if (j == first) {
			ody_out(octx, ODY_R_MASKS);
			ody_out(octx, s->masks);
		}
		s->scissor[0] = dw;
		s->scissor[1] = dh;
		ody_out(octx, ODY_R_SCISSOR);
		ody_out(octx, s->scissor[0]);
		ody_out(octx, s->scissor[1]);
		s->polymode = 0xa;
		if (j == first) {
			ody_out(octx, ODY_R_51);
			ody_out(octx, 1);
			ody_out(octx, ODY_R_POLYMODE);
			ody_out(octx, s->polymode);
		}
		ody_prim_begin(octx, GL_QUADS);
		ody_out(octx, ODY_TEX_RECT);
		for (i = 0; i < 7; i++)
			ody_outf(octx, 0.0f);
		ody_outf(octx, (float)dw);
		ody_outf(octx, (float)dh);
		ody_outf(octx, 0.0f);
		ody_outf(octx, 0.0f);
		ody_outf(octx, 0.0f);
		/*
		 * the last source texel centre; 0.5 for a source dimension of 1
		 * (T); box: the whole source, each destination centre between
		 * its four source texels
		 */
		ody_outf(octx, box ? 1.0f : sw > 1 ? 1.0f - 1.0f / sw : 0.5f);
		ody_outf(octx, box ? 1.0f : sh > 1 ? 1.0f - 1.0f / sh : 0.5f);
		ody_prim_end(octx);
		/* the rectangle done before the source entry goes (0x10406 again with the validation) */
		ody_emit_sync(octx);
		ody_cmd_space(octx, 4);
		ody_out(octx, ODY_R_TEXLEVEL(ODY_TEX_REDUCE_ENTRY));
		ody_out(octx, 0);
		ody_out(octx, 0);
		ody_out(octx, 0);
		ody_emit_sync(octx);
	}
	memset(s->texlevel[ODY_TEX_REDUCE_ENTRY], 0, sizeof(s->texlevel[0]));
	/* the draw's own GE program list follows from the validation */
	s->ge.nprog = 0;
}

/*
 * A colour-table DrawPixels on the board as libGLcore draws it
 * (irixemu c-colortable-draw, c-ct-*, T): the image staged in texture
 * memory, then drawn into the window as a textured rectangle through level
 * table entry 60 with the LUT on (0x11c16 w4 bit 0).  libGLcore stages
 * through the pixel path into an 8-byte object (format 0x8210); here the
 * stage is an RGBA8 level of 512x64 loaded by the texture PIO path (the
 * LUT on an RGBA8 source is I).  rgba: w x h RGBA bytes, rows bottom up;
 * (x, y) the window position of the bottom left pixel.
 */
static uint32_t ody_log2(unsigned v);

#define ODY_LUT_STAGE_W		512
#define ODY_LUT_STAGE_H		64

bool ody_tex_lut_draw(struct ody_context *octx, int x, int y, unsigned w, unsigned h,
		      const GLubyte *rgba, const GLfloat lut[256][4])
{
	static const uint32_t prologue[] = {
		0x28008000, 0x60808037, 0x28008001, 0x60008203, 0x28008002, 0x60808062,
	};
	const struct ody_storage *st = &ody_storages[ODY_ST_RGBA8];
	const unsigned cols = ody_tex_cols(ODY_LUT_STAGE_W);
	struct ody_renderbuffer *t = octx->target;
	uint32_t words[2][256], buffer[4];
	unsigned cx, cy, i, j, c;
	GLubyte *chunk;
	int ox, oy, H;

	if (!t || !t->bo || !ody_rb_window(t))
		return false;
	if (!octx->lut_stage) {
		octx->lut_stage = ody_board_alloc(octx, ODYSSEY_GEM_TYPE_TEXTURE, ODY_LUT_STAGE_W,
						  ODY_LUT_STAGE_H, st->cpp,
						  (uint64_t)ody_level_units(ODY_LUT_STAGE_W, ODY_LUT_STAGE_H, 1,
									    st->cpp) * 16);
		if (!octx->lut_stage)
			return false;
	}
	chunk = malloc((size_t)ODY_LUT_STAGE_W * ODY_LUT_STAGE_H * 4);
	if (!chunk)
		return false;
	/* 12-bit components, two per word (c-ct-*, T) */
	for (i = 0; i < 256; i++) {
		uint32_t v[4];

		for (c = 0; c < 4; c++)
			v[c] = (uint32_t)(CLAMP(lut[i][c], 0.0f, 1.0f) * 4095.0f + 0.5f);
		words[0][i] = v[0] << 12 | v[1];
		words[1][i] = v[2] << 12 | v[3];
	}
	ody_window_origin(octx, t, &ox, &oy);
	H = (int)t->base.Base.Height;
	for (cy = 0; cy < h; cy += ODY_LUT_STAGE_H) {
		const unsigned ch = MIN2(ODY_LUT_STAGE_H, h - cy);

		for (cx = 0; cx < w; cx += ODY_LUT_STAGE_W) {
			const unsigned cw = MIN2(ODY_LUT_STAGE_W, w - cx);
			const float x0 = (float)(x + ox + (int)cx), x1 = x0 + cw;
			/* board rows from the top, the sample offset as libGLcore (479.996 for row 0 of 480) */
			const float y0 = (float)(H - y - (int)cy + oy) - 1.0f / 256.0f;
			const float y1 = y0 - ch;
			struct ody_hw *s;

			for (j = 0; j < ch; j++)
				memcpy(chunk + (size_t)j * cw * 4, rgba + ((size_t)(cy + j) * w + cx) * 4,
				       (size_t)cw * 4);
			ody_cmd_use_bo(octx, octx->lut_stage);
			ody_tex_pio(octx, ODY_ST_RGBA8, octx->lut_stage->board_base, cols, chunk, cw, ch);
			/* a new batch: the kernel puts the window clip back */
			ody_cmd_flush(octx);
			ody_validate(&octx->ctx);
			memcpy(buffer, octx->hw.buffer, sizeof(buffer));
			s = ody_hw_oob(octx);
			ody_cmd_use_bo(octx, octx->lut_stage);
			ody_cmd_space(octx, 160 + 2 * 16 * 17);
			ody_emit_sync(octx);
			memcpy(octx->cmd + octx->cmd_count, prologue, sizeof(prologue));
			octx->cmd_count += ARRAY_SIZE(prologue);
			ody_out(octx, ODY_R_TEXLEVEL(ODY_TEX_REDUCE_ENTRY));
			ody_out(octx, octx->lut_stage->board_base);
			ody_out(octx, st->level_fmt << 16 | cols);
			ody_out(octx, 0);
			ody_emit_sync(octx);
			s->enables = ody_pixel_enables(s->enables);
			s->enables2 = 0x00002410;
			ody_out(octx, ODY_R_ENABLES);
			ody_out(octx, s->enables);
			ody_out(octx, ODY_R_ENABLES2);
			ody_out(octx, s->enables2);
			ody_emit_sync_long(octx);
			ody_out(octx, ODY_R_BUFFER);
			for (i = 0; i < 4; i++)
				ody_out(octx, buffer[i]);
			ody_emit_sync_after(octx);
			memset(s->texsetup, 0, sizeof(s->texsetup));
			s->texsetup[0] = ody_log2(ODY_LUT_STAGE_W) << 10 | ody_log2(ODY_LUT_STAGE_H) << 5;
			s->texsetup[1] = ODY_LUT_STAGE_W;
			s->texsetup[2] = ODY_LUT_STAGE_H;
			s->texsetup[4] = 0x03640001;
			ody_out(octx, ODY_R_TEXSETUP);
			for (i = 0; i < 7; i++)
				ody_out(octx, s->texsetup[i]);
			s->blend[0] = 0x200;
			s->blend[1] = s->blend[2] = 0;
			ody_out(octx, ODY_R_BLEND);
			for (i = 0; i < 3; i++)
				ody_out(octx, s->blend[i]);
			memset(s->texenv, 0, sizeof(s->texenv));
			s->texenv[0] = 1;
			ody_out(octx, ODY_R_TEXENV);
			for (i = 0; i < 5; i++)
				ody_out(octx, s->texenv[i]);
			ody_out(octx, ODY_R_3E);
			for (i = 0; i < 3; i++)
				ody_out(octx, 0);
			ody_out(octx, ODY_R_3B);
			for (i = 0; i < 4; i++) {
				ody_out(octx, 0x1000);
				ody_out(octx, 0);
			}
			ody_out(octx, ODY_R_38);
			for (i = 0; i < 16; i++)
				ody_out(octx, 0);
			ody_out(octx, ODY_R_06);
			ody_out(octx, ODY_TEX_REDUCE_ENTRY);
			ody_emit_sync(octx);
			ody_out(octx, ODY_R_18);
			ody_emit_sync(octx);
			ody_out(octx, ODY_R_MASKS);
			ody_out(octx, s->masks);
			ody_out(octx, ODY_R_SCISSOR);
			ody_out(octx, octx->px_scissor[0]);
			ody_out(octx, octx->px_scissor[1]);
			ody_out(octx, ODY_R_51);
			ody_out(octx, 1);
			s->polymode = 0xa;
			ody_out(octx, ODY_R_POLYMODE);
			ody_out(octx, s->polymode);
			/* the LUT right before the rectangle, R|G and B|A per 16 entries */
			for (i = 0; i < 16; i++) {
				ody_out(octx, ODY_R_LUT_RG(i));
				memcpy(octx->cmd + octx->cmd_count, words[0] + 16 * i, 16 * sizeof(uint32_t));
				octx->cmd_count += 16;
				ody_out(octx, ODY_R_LUT_BA(i));
				memcpy(octx->cmd + octx->cmd_count, words[1] + 16 * i, 16 * sizeof(uint32_t));
				octx->cmd_count += 16;
			}
			ody_prim_begin(octx, GL_QUADS);
			ody_out(octx, ODY_TEX_RECT);
			for (i = 0; i < 3; i++)
				ody_outf(octx, 0.0f);
			ody_outf(octx, 1.0f);
			ody_outf(octx, x0);
			ody_outf(octx, y0);
			ody_outf(octx, 0.0f);
			ody_outf(octx, x1);
			ody_outf(octx, y1);
			ody_outf(octx, 0.0f);
			ody_outf(octx, 0.0f);
			ody_outf(octx, 0.0f);
			ody_outf(octx, (float)cw / ODY_LUT_STAGE_W);
			ody_outf(octx, (float)ch / ODY_LUT_STAGE_H);
			ody_prim_end(octx);
			ody_emit_sync(octx);
			ody_cmd_space(octx, 4);
			ody_out(octx, ODY_R_TEXLEVEL(ODY_TEX_REDUCE_ENTRY));
			ody_out(octx, 0);
			ody_out(octx, 0);
			ody_out(octx, 0);
			ody_emit_sync(octx);
			memset(s->texlevel[ODY_TEX_REDUCE_ENTRY], 0, sizeof(s->texlevel[0]));
			s->ge.nprog = 0;
		}
	}
	free(chunk);
	ody_target_drawn(octx);
	return true;
}

/* the reduced levels of a non-mipmapped texture (1.3, T) */
static void ody_tex_reduce(struct ody_context *octx, struct ody_tex_obj *t, int storage)
{
	ody_tex_reduce_levels(octx, t, storage, 1, t->nreduced, false);
}

/* (re)allocate the texture object for this layout */
/* board bytes of a level chain as ody_tex_layout places it */
static uint64_t ody_tex_bytes(int storage, unsigned w, unsigned h, unsigned d, unsigned nlevels)
{
	const unsigned cpp = ody_storages[storage].cpp;
	uint64_t units = 0;
	unsigned i;

	for (i = 0; i < nlevels; i++)
		units += ody_level_units(MAX2(w >> i, 1), MAX2(h >> i, 1), i ? 1 : d, cpp);
	return units * 16;
}

/* the texture was used: last in the eviction order */
static void ody_tex_touch(struct ody_context *octx, struct ody_tex_obj *t)
{
	struct ody_screen *os = octx->screen;

	simple_mtx_lock(&os->lru_lock);
	if (t->on_lru)
		list_del(&t->lru);
	list_addtail(&t->lru, &os->lru);
	t->on_lru = true;
	simple_mtx_unlock(&os->lru_lock);
}

static void ody_tex_lru_remove(struct ody_context *octx, struct ody_tex_obj *t)
{
	struct ody_screen *os = octx->screen;

	simple_mtx_lock(&os->lru_lock);
	if (t->on_lru)
		list_del(&t->lru);
	t->on_lru = false;
	simple_mtx_unlock(&os->lru_lock);
}

/*
 * Free the board copy of the least recently used texture no pending
 * batch names (the own batch is submitted first; a batch's references
 * keep its objects): the host image is the master again (stale levels
 * read back first) and the texture reloads at its next use.
 */
static bool ody_tex_evict_one(struct ody_context *octx)
{
	struct ody_screen *os = octx->screen;
	struct ody_tex_obj *t, *victim = NULL;

	ody_prim_end(octx);
	ody_cmd_flush(octx);
	simple_mtx_lock(&os->lru_lock);
	LIST_FOR_EACH_ENTRY(t, &os->lru, lru) {
		if (t->bo && t->bo->refcount == 1) {
			victim = t;
			break;
		}
	}
	if (victim) {
		list_del(&victim->lru);
		victim->on_lru = false;
	}
	simple_mtx_unlock(&os->lru_lock);
	if (!victim)
		return false;
	ody_mark(octx, "evict texture %u, %llu bytes", victim->base.Name,
		 (unsigned long long)victim->bo->size);
	ody_tex_refresh_all(&octx->ctx, victim);
	ody_tex_release(octx, victim);
	return true;
}

/*
 * A BOARD object from the pool of ODYSSEY_PARAM_TEX_MEM bytes: textures
 * are evicted while our objects would exceed it, and again after each
 * refused allocation (other clients share the pool); NULL when nothing
 * is left to evict, the caller falls back then.
 */
struct ody_bo *ody_board_alloc(struct ody_context *octx, uint32_t type, uint32_t w, uint32_t h,
			       uint32_t cpp, uint64_t size)
{
	struct ody_screen *os = octx->screen;
	const uint64_t need = size ? size : (uint64_t)MAX2(2u, (w + 15) / 16) * ((h + 15) / 16) *
					    256 * cpp;
	struct ody_bo *bo;

	if (os->tex_mem && need > os->tex_mem)
		return NULL;
	while (os->tex_mem && p_atomic_read(&os->board_used) + need > os->tex_mem &&
	       ody_tex_evict_one(octx))
		;
	for (;;) {
		bo = ody_bo_create_texture(os->fd, type, w, h, cpp, size);
		if (bo) {
			bo->pool_used = &os->board_used;
			p_atomic_add(&os->board_used, bo->size);
			return bo;
		}
		if (!ody_tex_evict_one(octx))
			return NULL;
	}
}

static bool ody_tex_layout(struct ody_context *octx, struct ody_tex_obj *t, int storage,
			   unsigned w, unsigned h, unsigned d, unsigned nlevels, unsigned nreduced)
{
	const unsigned cpp = ody_storages[storage].cpp;
	uint32_t units = 0;
	unsigned i;

	if (t->bo && t->storage == storage && t->w == w && t->h == h && t->d == d &&
	    t->nlevels == nlevels && t->nreduced == nreduced)
		return true;
	ody_tex_refresh_all(&octx->ctx, t);
	ody_tex_release(octx, t);
	for (i = 0; i < nlevels; i++) {
		t->off[i] = units;
		units += ody_level_units(MAX2(w >> i, 1), MAX2(h >> i, 1), i ? 1 : d, cpp);
	}
	t->bo = ody_board_alloc(octx, ODYSSEY_GEM_TYPE_TEXTURE, w, h, cpp, (uint64_t)units * 16);
	if (!t->bo)
		return false;
	t->storage = storage;
	t->w = w;
	t->h = h;
	t->d = d;
	t->nlevels = nlevels;
	t->nreduced = nreduced;
	t->dirty = ~0u;
	return true;
}

/* texels of GL image level for board level i, box filtered with the downscale option */
static GLubyte *ody_level_texels(struct gl_context *ctx, struct gl_texture_object *tObj,
				 struct gl_texture_image *base, unsigned gl_level, unsigned slice,
				 unsigned lw, unsigned lh, int storage, enum ody_texel_out out)
{
	struct gl_texture_image *img = gl_level < MAX_TEXTURE_LEVELS ?
				       tObj->Image[0][gl_level] : NULL;
	GLubyte *b, *f;

	if (img && img->Width == lw && img->Height == lh && ody_storage_of(img) == storage)
		return ody_image_bytes(ctx, img, slice, out);
	b = ody_image_bytes(ctx, base, slice, out);
	if (!b)
		return NULL;
	f = ody_box_filter(b, base->Width, base->Height, lw, lh, out == ODY_OUT_A ? 1 : 4);
	free(b);
	return f;
}

static uint32_t ody_s58(float v)
{
	return (uint32_t)(int)(CLAMP(v, -15.0f, 15.0f) * 256.0f) & 0x3fff;
}

static uint32_t ody_c12_4096(float c)
{
	return c <= 0.0f ? 0 : MIN2(4095u, (uint32_t)(c * 4096.0f));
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

static bool ody_wrap_ok(GLenum wrap)
{
	return wrap == GL_REPEAT || wrap == GL_CLAMP || wrap == GL_CLAMP_TO_EDGE ||
	       wrap == GL_CLAMP_TO_BORDER;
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
 * textured); loads levels that changed.  false: the software fallback.
 */
/*
 * The board level of a GL image as an unscaled RGBA8 / RGB8 level of the
 * current layout with the host format bytes R, G, B, A; -1 none
 */
static int ody_tex_board_level(const struct ody_tex_obj *t, const struct gl_texture_image *img)
{
	const int i = (int)img->Level - (int)t->base_level;
	const GLenum target = img->TexObject->Target;

	if (!t->bo || t->shift || i < 0 || i >= (int)t->nlevels || (i && t->nreduced) ||
	    (t->storage != ODY_ST_RGBA8 && t->storage != ODY_ST_RGB8) ||
	    ody_storage_of(img) != t->storage || img->TexFormat != ODY_FORMAT_RGBA ||
	    img->Border || img->Face ||
	    (target != GL_TEXTURE_1D && target != GL_TEXTURE_2D && target != GL_TEXTURE_3D) ||
	    img->Width != MAX2(t->w >> i, 1) || img->Height != MAX2(t->h >> i, 1) ||
	    img->Depth != (i ? 1 : t->d))
		return -1;
	return i;
}

/*
 * Host image from its board level: texture -> host DMA of RGBA8 storage
 * (texture reference 5.7, kernel DRM_ODYSSEY_XFER TO_HOST), one per
 * slice, rows from GL row 0 as the uploads; RGB levels get alpha 1
 */
static bool ody_tex_read_board(struct gl_context *ctx, struct ody_tex_obj *t,
			       struct gl_texture_image *img)
{
	struct ody_context *octx = ody_context(ctx);
	const int i = ody_tex_board_level(t, img);
	const unsigned w = img->Width, h = img->Height;
	struct ody_bo *stage;
	unsigned k, r, x;
	bool ok = true;

	if (i < 0 || (t->dirty & (1u << i)))
		return false;
	stage = ody_bo_create_system(octx->screen->fd, (uint64_t)w * h * 4);
	if (!stage || !ody_bo_map(stage)) {
		ody_bo_reference(&stage, NULL);
		return false;
	}
	/* a board copy's pixel state lost the transfer's first page (gl-copytex-rgb-probe): GL state first */
	if (octx->state_dirty && octx->target)
		ody_validate(ctx);
	ody_cmd_finish(octx);
	for (k = 0; ok && k < img->Depth; k++) {
		GLubyte *map;
		GLint stride;

		if (ody_xfer_tex(octx->screen->fd, ODYSSEY_XFER_TO_HOST, ODYSSEY_FMT_RGBA8888,
				 t->bo->handle, stage, 0, w * 4, 0, 0, w, h, ODYSSEY_XFER_FLAG_WAIT,
				 ODYSSEY_TEX_RGBA8,
				 t->off[i] + k * ody_level_units(w, h, 1, ody_storages[t->storage].cpp),
				 ody_tex_cols(w), NULL)) {
			ok = false;
			break;
		}
		_swrast_map_teximage(ctx, img, k, 0, 0, w, h, GL_MAP_WRITE_BIT, &map, &stride);
		if (!map) {
			ok = false;
			break;
		}
		for (r = 0; r < h; r++) {
			GLubyte *dst = map + (size_t)r * stride;

			memcpy(dst, (const GLubyte *)stage->map + (size_t)r * w * 4, (size_t)w * 4);
			if (img->_BaseFormat == GL_RGB)
				for (x = 0; x < w; x++)
					dst[4 * x + 3] = 0xff;
		}
		_swrast_unmap_teximage(ctx, img, k);
	}
	ody_bo_reference(&stage, NULL);
	return ok;
}

/* a stale host image is read back before a host consumer touches it */
static void ody_tex_refresh(struct gl_context *ctx, struct gl_texture_image *img)
{
	struct ody_tex_obj *t = ody_tex_obj(img->TexObject);

	ody_rtt_flush_image(ctx, img);
	if (img->Level >= 32 || !(t->stale & (1u << img->Level)))
		return;
	t->stale &= ~(1u << img->Level);
	if (!ody_tex_read_board(ctx, t, img))
		fprintf(stderr, "odyssey: texture level %u read-back failed\n", img->Level);
}

/* every stale level, before the board layout or its level mapping changes */
static void ody_tex_refresh_all(struct gl_context *ctx, struct ody_tex_obj *t)
{
	unsigned l;

	for (l = 0; t->stale && l < MAX_TEXTURE_LEVELS && l < 32; l++)
		if (t->base.Image[0][l])
			ody_tex_refresh(ctx, t->base.Image[0][l]);
	t->stale = 0;
}

static void ody_map_teximage(struct gl_context *ctx, struct gl_texture_image *img, GLuint slice,
			     GLuint x, GLuint y, GLuint w, GLuint h, GLbitfield mode,
			     GLubyte **map, GLint *stride)
{
	if (img->TexObject && img->Level < 32 &&
	    (ody_tex_obj(img->TexObject)->gen & (1u << img->Level)))
		ody_tex_gen_host(ctx, ody_tex_obj(img->TexObject));
	ody_tex_refresh(ctx, img);
	_swrast_map_teximage(ctx, img, slice, x, y, w, h, mode, map, stride);
}

/* GetTexImage: RGBA8 / RGB8 levels from the board (texture reference 5.7), converted on the host */
static void ody_get_tex_sub_image(struct gl_context *ctx, GLint x, GLint y, GLint z, GLsizei w,
				  GLsizei h, GLsizei d, GLenum format, GLenum type, GLvoid *pixels,
				  struct gl_texture_image *img)
{
	struct ody_tex_obj *t = ody_tex_obj(img->TexObject);
	const int i = ody_tex_board_level(t, img);

	if (img->Level < 32 && (t->stale & (1u << img->Level)))
		ody_tex_refresh(ctx, img);
	else if (i >= 0 && !(t->dirty & (1u << i)) && !ody_tex_read_board(ctx, t, img))
		fprintf(stderr, "odyssey: GetTexImage read-back failed, host copy used\n");
	_mesa_GetTexSubImage_sw(ctx, x, y, z, w, h, d, format, type, pixels, img);
}

/*
 * CopyTex(Sub)Image into a level on the board (coverage 5.2, texture
 * reference 1.4, T for RGBA8 levels from a double-buffered window): the
 * upload pixel state with the copy mode and the destination scissor,
 * then per copy tile (ody_copy_tile), from the top and from the right for a copy to the
 * left, a pixel rectangle with one 0x2031 from the read buffer: w1 source
 * row from the top << 16 | x, w2 texture | level columns << 16 | source
 * pitch, w4 the source format as CopyPixels, w5 the level (3-D: slice)
 * address, w6 texel row << 16 | x, w7 bit 31 for a destination x not left
 * of the source (I).  false: the level is not on the board as it is.
 */
static bool ody_copy_tex_board(struct gl_context *ctx, struct gl_texture_image *img, GLint x,
			       GLint y, GLint z, struct gl_renderbuffer *rb, GLint sx, GLint sy,
			       GLsizei w, GLsizei h)
{
	struct ody_context *octx = ody_context(ctx);
	struct ody_tex_obj *t = ody_tex_obj(img->TexObject);
	struct ody_renderbuffer *r = ody_renderbuffer(rb);
	const int i = ody_tex_board_level(t, img);
	const bool rtl = x >= sx;
	const unsigned tile = ody_copy_tile(octx->screen);
	unsigned lw, lh, cols, tx, ty, nx, ny, k;
	uint32_t sc[2], w2, w4, w7, addr;
	int rox, roy, top;

	/* a stale host image would be merged into a sub-rectangle: board only; not traced at 8 B */
	if (!ody_rb_board_target(r) || octx->screen->main_depth == 8 || !ody_copy_src_fmt(octx, r) ||
	    r->bo->pitch16 > 0xff ||
	    ctx->_ImageTransferState || i < 0 ||
	    (t->dirty & (1u << i)) || z < 0 || (unsigned)z >= img->Depth)
		return false;
	/* without framebuffer alpha only into RGB levels: their stored alpha is not sampled (gl-copytex-rgb-probe) */
	if (_mesa_get_format_base_format(rb->Format) != GL_RGBA &&
	    (_mesa_get_format_base_format(rb->Format) != GL_RGB || img->_BaseFormat != GL_RGB))
		return false;
	lw = img->Width;
	lh = img->Height;
	ody_update_fallbacks(ctx);
	if (octx->fallback & ODY_FALLBACK_NO_BOARD)
		return false;

	ody_rb_sync_board(octx, r);
	/* the source eye by the select (I, coverage 9.7 item 11): the read buffer's */
	ody_cmd_select(octx, octx->draw_bo, r->bo, r->logical);
	ody_window_origin(octx, r, &rox, &roy);
	cols = ody_tex_cols(lw);
	addr = t->bo->board_base + t->off[i] +
	       z * ody_level_units(lw, lh, 1, ody_storages[t->storage].cpp);
	w2 = ODY_COPY_TEX | cols << 16 | r->bo->pitch16;
	w4 = ody_copy_src_fmt(octx, r);
	w7 = ODY_COPY_TEX_DST | (rtl ? ODY_COPY_RTL : 0);
	sc[0] = ody_scissor_word(x, x + w - 1);
	sc[1] = ody_scissor_word(y, y + h - 1);
	/* source rows from the top of the window */
	top = (int)r->base.Base.Height - sy - h + roy;
	nx = (w + tile - 1) / tile;
	ny = (h + tile - 1) / tile;

	ody_cmd_use_bo(octx, t->bo);
	ody_cmd_space(octx, 2);
	ody_out(octx, ODY_R_UNIT);
	ody_out(octx, 0x00120000);
	ody_tex_pio_state(octx, t->storage, addr, cols, lw, lh, sc);
	for (ty = 0; ty < ny; ty++) {
		/* tiles from the top: GL rows from the last tile row down */
		const unsigned y0 = (ny - 1 - ty) * tile;
		const unsigned th = MIN2(tile, (unsigned)h - y0);

		for (tx = 0; tx < nx; tx++) {
			const unsigned x0 = (rtl ? nx - 1 - tx : tx) * tile;
			const unsigned tw = MIN2(tile, (unsigned)w - x0);
			const float l = (float)(x + x0), rr = (float)(x + x0 + tw);

			if (!ody_cmd_fits(octx, 40)) {
				ody_cmd_flush(octx);
				ody_cmd_use_bo(octx, t->bo);
				ody_tex_pio_state(octx, t->storage, addr, cols, lw, lh, sc);
			}
			ody_cmd_space(octx, 6);
			ody_out(octx, ODY_R_PIXMODE);
			ody_out(octx, 2);
			for (k = 0; k < 4; k++)
				ody_out(octx, 0);
			ody_emit_sync(octx);
			ody_cmd_space(octx, 30);
			ody_prim_begin(octx, ODY_PRIM_RECT);
			ody_out(octx, ODY_PIXEL_RECT);
			for (k = 0; k < 4; k++)
				ody_out(octx, 0);
			ody_outf(octx, rtl ? rr : l);
			ody_outf(octx, (float)(y + y0 + th));
			ody_outf(octx, 0.0f);
			ody_outf(octx, rtl ? l : rr);
			ody_outf(octx, (float)(y + y0));
			ody_outf(octx, 0.0f);
			ody_out(octx, ODY_VERTEX2I_RP);
			ody_out(octx, 0);
			ody_out(octx, 0);
			ody_out(octx, ODY_COPY);
			ody_out(octx, ODY_COPY_READ_BUF);
			ody_out(octx, (uint32_t)(top + (h - (int)(y0 + th))) << 16 |
				      (uint32_t)(sx + rox + (int)x0));
			ody_out(octx, w2);
			ody_out(octx, th << 16 | tw);
			ody_out(octx, w4);
			ody_out(octx, addr);
			ody_out(octx, (uint32_t)(y + y0) << 16 | (uint32_t)(x + x0));
			ody_out(octx, w7);
			ody_prim_end(octx);
		}
	}
	ody_emit_sync(octx);
	ody_cmd_space(octx, 7);
	ody_out(octx, ODY_GE_CTL(ODY_GE_OP_SECTION, octx->hw.ge.entry[0]));
	ody_out(octx, ODY_R_PIXMODE);
	for (k = 0; k < 5; k++)
		ody_out(octx, 0);
	if (!i && t->nreduced)
		ody_tex_reduce(octx, t, t->storage);
	return true;
}

#define ODY_RGBA4_STAGE_W	512	/* staging level pitch 0x20 at every read size (T) */

/*
 * Rows y0..y0+h-1 (GL) of a 4/4/4/4 window into host rows bottom first as
 * RGBA8888, as libGLcore's ReadPixels (variants reference 5c, gl-pix /
 * gl-scene readpixels-rgba-* of 0x200017, T): per band of one copy tile
 * from the bottom, per 512-pixel pass, the upload pixel state on a
 * 512-wide RGBA8 level, tiles from the right (copy to the left: w7 bit 31
 * for a destination x not left of the source, I) with 0x2031 w4 as
 * CopyPixels and w7 380100cb, then the level by the texture DMA.
 */
bool ody_rgba4_read(struct ody_context *octx, struct ody_renderbuffer *orb, unsigned y0,
		    unsigned h, struct ody_bo *host, uint64_t host_offset)
{
	const unsigned tile = ody_copy_tile(octx->screen), W = orb->base.Base.Width;
	const unsigned H = orb->base.Base.Height, cols = ODY_RGBA4_STAGE_W / 16;
	struct ody_bo *pass_host = NULL;
	unsigned yb, xp, k;
	int rox, roy;
	bool ok = true;

	if (!octx->rgba4_stage)
		octx->rgba4_stage = ody_board_alloc(octx, ODYSSEY_GEM_TYPE_TEXTURE,
						    ODY_RGBA4_STAGE_W, tile, 4, 0);
	if (!octx->rgba4_stage)
		return false;
	/* passes narrower than the window: whole staged rows, the vendor reads without a host gap */
	if (W > ODY_RGBA4_STAGE_W) {
		pass_host = ody_bo_create_system(octx->screen->fd,
						 (uint64_t)ODY_RGBA4_STAGE_W * tile * 4);
		if (!pass_host || !ody_bo_map(pass_host) || !ody_bo_map(host)) {
			ody_bo_reference(&pass_host, NULL);
			return false;
		}
	}
	ody_window_origin(octx, orb, &rox, &roy);
	for (yb = y0; ok && yb < y0 + h; yb += tile) {
		const unsigned th = MIN2(tile, y0 + h - yb);
		const unsigned top = H - yb - th + roy;

		for (xp = 0; ok && xp < W; xp += ODY_RGBA4_STAGE_W) {
			const unsigned pw = MIN2(ODY_RGBA4_STAGE_W, W - xp);
			const unsigned nx = (pw + tile - 1) / tile;
			const bool rtl = xp == 0;
			const uint32_t addr = octx->rgba4_stage->board_base;
			const uint32_t w2 = ODY_COPY_TEX | cols << 16 | orb->bo->pitch16;
			const uint32_t w4 = ody_copy_src_fmt(octx, orb);
			const uint32_t w7 = ODY_COPY_TEX_DST_RGBA4 | (rtl ? ODY_COPY_RTL : 0);
			const uint32_t sc[2] = { ody_scissor_word(0, pw - 1), ody_scissor_word(0, th - 1) };
			unsigned tx;

			ody_cmd_select(octx, octx->draw_bo, orb->bo, orb->logical);
			ody_cmd_use_bo(octx, octx->rgba4_stage);
			/* the copies follow the drawing in the user stream, the DMA waits (T) */
			ody_emit_read_drain(octx);
			ody_cmd_space(octx, 3);
			for (k = 0; k < 3; k++)
				ody_out(octx, ODY_SEP);
			ody_tex_pio_state(octx, ODY_ST_RGBA8, addr, cols, ODY_RGBA4_STAGE_W, tile, sc);
			for (tx = 0; tx < nx; tx++) {
				const unsigned x1 = (rtl ? nx - 1 - tx : tx) * tile;
				const unsigned tw = MIN2(tile, pw - x1);
				const float l = (float)x1, rr = (float)(x1 + tw);

				if (!ody_cmd_fits(octx, 40)) {
					ody_cmd_flush(octx);
					ody_cmd_use_bo(octx, octx->rgba4_stage);
					ody_tex_pio_state(octx, ODY_ST_RGBA8, addr, cols,
							  ODY_RGBA4_STAGE_W, tile, sc);
				}
				/* between tiles the flush preamble and unit select again (T) */
				if (tx) {
					ody_emit_sync(octx);
					ody_emit_read_drain(octx);
				}
				ody_cmd_space(octx, 9);
				for (k = 0; k < 3; k++)
					ody_out(octx, ODY_SEP);
				ody_out(octx, ODY_R_PIXMODE);
				ody_out(octx, 2);
				for (k = 0; k < 4; k++)
					ody_out(octx, 0);
				ody_emit_sync(octx);
				ody_cmd_space(octx, 30);
				ody_prim_begin(octx, ODY_PRIM_RECT);
				ody_out(octx, ODY_PIXEL_RECT);
				for (k = 0; k < 4; k++)
					ody_outf(octx, 1.0f);
				ody_outf(octx, rtl ? rr : l);
				ody_outf(octx, (float)th);
				ody_outf(octx, 0.0f);
				ody_outf(octx, rtl ? l : rr);
				ody_outf(octx, 0.0f);
				ody_outf(octx, 0.0f);
				ody_out(octx, ODY_VERTEX2I_RP);
				ody_out(octx, 0);
				ody_out(octx, 0);
				ody_out(octx, ODY_COPY);
				ody_out(octx, ODY_COPY_READ_BUF);
				ody_out(octx, top << 16 | (xp + x1 + rox));
				ody_out(octx, w2);
				ody_out(octx, th << 16 | tw);
				ody_out(octx, w4);
				ody_out(octx, addr);
				ody_out(octx, x1);
				ody_out(octx, w7);
				ody_prim_end(octx);
			}
			/* band end as readpixels-rgba-128 (T); its user-port tokens are the SUBMIT's */
			ody_emit_sync(octx);
			ody_emit_read_drain(octx);
			ody_cmd_space(octx, 10);
			ody_out(octx, ODY_GE_CTL(ODY_GE_OP_SECTION, octx->hw.ge.entry[0]));
			for (k = 0; k < 3; k++)
				ody_out(octx, ODY_SEP);
			ody_out(octx, ODY_R_PIXMODE);
			for (k = 0; k < 5; k++)
				ody_out(octx, 0);
			ody_emit_sync(octx);
			ody_emit_read_drain(octx);
			ody_cmd_finish(octx);
			if (!pass_host) {
				ok = !ody_xfer_tex(octx->screen->fd, ODYSSEY_XFER_TO_HOST,
						   ODYSSEY_FMT_RGBA8888, octx->rgba4_stage->handle, host,
						   host_offset + (uint64_t)(yb - y0) * W * 4, W * 4, 0, 0,
						   pw, th, ODYSSEY_XFER_FLAG_WAIT, ODYSSEY_TEX_RGBA8, 0,
						   cols, NULL);
				continue;
			}
			ok = !ody_xfer_tex(octx->screen->fd, ODYSSEY_XFER_TO_HOST, ODYSSEY_FMT_RGBA8888,
					   octx->rgba4_stage->handle, pass_host, 0, pw * 4, 0, 0, pw, th,
					   ODYSSEY_XFER_FLAG_WAIT, ODYSSEY_TEX_RGBA8, 0, cols, NULL);
			for (k = 0; ok && k < th; k++)
				memcpy((uint8_t *)host->map + host_offset +
				       ((uint64_t)(yb - y0 + k) * W + xp) * 4,
				       (const uint8_t *)pass_host->map + (size_t)k * pw * 4,
				       (size_t)pw * 4);
		}
	}
	ody_bo_reference(&pass_host, NULL);
	return ok;
}

/* one combiner term: source and operand */
static bool ody_cterm(const struct gl_tex_env_combine_state *c, bool alpha, unsigned i, GLenum src)
{
	const GLenum s = alpha ? c->SourceA[i] : c->SourceRGB[i];
	const GLenum o = alpha ? c->OperandA[i] : c->OperandRGB[i];

	/* unit 0: PREVIOUS is the primary colour */
	return (s == src || (src == GL_PRIMARY_COLOR && s == GL_PREVIOUS)) &&
	       o == (alpha ? GL_SRC_ALPHA : GL_SRC_COLOR);
}

/* the two terms texture and primary colour, in either order */
static bool ody_cpair(const struct gl_tex_env_combine_state *c, bool alpha)
{
	return (ody_cterm(c, alpha, 0, GL_TEXTURE) && ody_cterm(c, alpha, 1, GL_PRIMARY_COLOR)) ||
	       (ody_cterm(c, alpha, 0, GL_PRIMARY_COLOR) && ody_cterm(c, alpha, 1, GL_TEXTURE));
}

/*
 * GL_COMBINE of unit 0 that equals one of the board's environments for
 * the texture's base format (GL 1.3 combine source table: an ALPHA
 * texture's colour is 0, a texture without alpha has alpha 1): the
 * environment code, 0 none.
 */
static uint32_t ody_combine_env(const struct gl_fixedfunc_texture_unit *fu, GLenum base)
{
	const struct gl_tex_env_combine_state *c = &fu->Combine;
	const bool talpha = base == GL_RGBA || base == GL_LUMINANCE_ALPHA || base == GL_INTENSITY;

	if (c->ScaleShiftRGB || c->ScaleShiftA || base == GL_ALPHA)
		return 0;
	/* MODULATE: colour and alpha texture x primary, every format but ALPHA */
	if (c->ModeRGB == GL_MODULATE && c->ModeA == GL_MODULATE && ody_cpair(c, false) &&
	    ody_cpair(c, true))
		return 2;
	/* REPLACE: the texture's colour and alpha, formats with alpha */
	if (c->ModeRGB == GL_REPLACE && c->ModeA == GL_REPLACE && talpha &&
	    ody_cterm(c, false, 0, GL_TEXTURE) && ody_cterm(c, true, 0, GL_TEXTURE))
		return 1;
	/* REPLACE colour, primary alpha: legacy REPLACE of a format without alpha */
	if (c->ModeRGB == GL_REPLACE && c->ModeA == GL_REPLACE && !talpha &&
	    ody_cterm(c, false, 0, GL_TEXTURE) && ody_cterm(c, true, 0, GL_PRIMARY_COLOR))
		return 1;
	/* ADD colour, MODULATE alpha: legacy ADD (INTENSITY adds its alpha) */
	if (c->ModeRGB == GL_ADD && c->ModeA == GL_MODULATE && base != GL_INTENSITY &&
	    ody_cpair(c, false) && ody_cpair(c, true))
		return 5;
	return 0;
}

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
	bool mipmap, is3d;
	unsigned i, w, h, d, nlevels, nreduced = 0, shift = 0, b, maxw;
	int storage, st;
	uint32_t env;
	const GLfloat *ec = fu->EnvColor;
	float lod;

	hw->textured = false;
	memcpy(hw->texsetup, ody_texsetup_off, sizeof(hw->texsetup));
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
	if (tObj->Target != GL_TEXTURE_2D && tObj->Target != GL_TEXTURE_1D &&
	    tObj->Target != GL_TEXTURE_3D)
		return false;
	is3d = tObj->Target == GL_TEXTURE_3D;
	b = tObj->Attrib.BaseLevel;
	base = tObj->Image[0][b];
	if (!base || base->Border)
		return false;
	samp = _mesa_get_samplerobj(ctx, 0);
	/* no mirrored repeat in the texture unit (2.1) */
	if (!ody_wrap_ok(samp->Attrib.WrapS) || !ody_wrap_ok(samp->Attrib.WrapT) ||
	    (is3d && !ody_wrap_ok(samp->Attrib.WrapR)))
		return false;
	t = ody_tex_obj(tObj);
	storage = ody_storage_of(base);
	if (storage < 0)
		return false;
	mipmap = samp->Attrib.MinFilter != GL_NEAREST && samp->Attrib.MinFilter != GL_LINEAR;
	/* 3-D: level 0 only in the table; mipmapping open (2.3) */
	if (is3d && mipmap)
		return false;
	/* opt-in approximation: smaller levels for faster uploads */
	if (octx->tex_downscale && !is3d)
		while ((base->Width >> shift) > ODY_TEX_DOWNSCALE_MAX ||
		       (base->Height >> shift) > ODY_TEX_DOWNSCALE_MAX)
			shift++;
	for (;;) {
		w = MAX2(base->Width >> shift, 1);
		h = MAX2(base->Height >> shift, 1);
		d = is3d ? base->Depth : 1;
		maxw = MAX2(w, h);
		nreduced = 0;
		if (mipmap) {
			if (!tObj->_MipmapComplete && !shift)
				return false;
			nlevels = 1;
			while (nlevels < ODY_TEX_MAX_LEVELS && (maxw >> nlevels) &&
			       (shift || b + nlevels <= (unsigned)tObj->_MaxLevel))
				nlevels++;
		} else {
			/*
			 * reduced levels until both sizes are at most 2^cutoff (1.3): an
			 * optimisation of libGLcore's, opt-in (the vendor runs without
			 * them at cutoff 16; GL samples level 0 of these textures)
			 */
			while (octx->tex_reduce && !is3d &&
			       ((w >> nreduced) > (1u << ODY_TEX_REDUCE_CUTOFF) ||
					 (h >> nreduced) > (1u << ODY_TEX_REDUCE_CUTOFF)))
				nreduced++;
			nlevels = 1 + nreduced;
		}
		/* larger than the whole board pool: the opt-in downscale, else swrast */
		if (!octx->screen->tex_mem ||
		    ody_tex_bytes(storage, w, h, d, nlevels) <= octx->screen->tex_mem)
			break;
		if (!octx->tex_downscale || is3d || maxw == 1)
			return false;
		shift++;
	}

	switch (fu->EnvMode) {
	case GL_REPLACE: env = 1; break;
	case GL_MODULATE: env = 2; break;
	case GL_DECAL: env = 3; break;
	case GL_BLEND: env = 4; break;
	case GL_ADD: env = 5; break;
	case GL_COMBINE:
		env = ody_combine_env(fu, base->_BaseFormat);
		if (!env)
			return false;
		break;
	default: return false;
	}
	/*
	 * one-byte alpha PIO rows of 16 texels at least (1.4), narrower loaded
	 * levels as luminance alpha with white: exact for MODULATE
	 */
	st = storage;
	out = ODY_OUT_RGBA;
	if (storage == ODY_ST_A8) {
		if (MAX2(w >> (mipmap ? nlevels - 1 : 0), 1) >= 16) {
			out = ODY_OUT_A;
		} else if (env == 2 || octx->tex_downscale) {
			st = ODY_ST_LA8;
			out = ODY_OUT_WHITE_A;
		} else {
			return false;
		}
	}

	/* the level mapping changes: stale host images from the old one first */
	if (t->stale && (t->base_level != b || t->shift != shift))
		ody_tex_refresh_all(ctx, t);
	t->base_level = b;
	t->shift = shift;
	if (!ody_tex_layout(octx, t, st, w, h, d, nlevels, nreduced))
		return false;
	if (t->dirty) {
		const unsigned loaded = mipmap ? nlevels : 1;
		bool reload0 = t->dirty & 1;

		for (i = 0; i < loaded; i++) {
			const unsigned lw = MAX2(w >> i, 1), lh = MAX2(h >> i, 1);
			unsigned k;

			if (!(t->dirty & (1u << i)))
				continue;
			/* drawn from the level above after the uploads */
			if (i && !shift && b + i < 32 && (t->gen & (1u << (b + i))))
				continue;
			for (k = 0; k < (i ? 1 : d); k++) {
				GLubyte *texels = ody_level_texels(ctx, tObj, base, b + shift + i, k,
								   lw, lh, storage, out);

				if (!texels) {
					t->dirty = ~0u;
					return false;
				}
				ody_tex_upload(octx, t, st,
					       t->off[i] + k * ody_level_units(lw, lh, 1,
									ody_storages[st].cpp),
					       ody_tex_cols(lw), texels, lw, lh);
				free(texels);
			}
		}
		if (nreduced && reload0)
			ody_tex_reduce(octx, t, st);
		/* pending GENERATE_MIPMAP levels on the board, runs of consecutive levels */
		for (i = 1; mipmap && !shift && i < loaded && b + i < 32; i++) {
			unsigned e = i;

			if (!(t->gen & (1u << (b + i))))
				continue;
			while (e + 1 < loaded && b + e + 1 < 32 && (t->gen & (1u << (b + e + 1))))
				e++;
			ody_tex_reduce_levels(octx, t, st, i, e, octx->gen_mipmap == 2);
			for (; i <= e; i++) {
				t->gen &= ~(1u << (b + i));
				t->stale |= 1u << (b + i);
			}
		}
		t->dirty = 0;
	}
	ody_cmd_use_bo(octx, t->bo);
	ody_tex_touch(octx, t);

	hw->textured = true;
	hw->texenv[0] = env;
	if (env == 5) {
		/* ADD: libGLcore sends white instead of the env colour (2.2) */
		hw->texenv[1] = 0x00ffffff;
		hw->texenv[2] = 0x00ffffff;
	}
	hw->texsetup[0] = (1u << 27) | (ody_log2(w) << 10) | (ody_log2(h) << 5) |
			  (is3d ? ody_log2(d) : 0);
	hw->texsetup[1] = w | (ody_inset(samp->Attrib.WrapS) << 16);
	hw->texsetup[2] = h | (ody_inset(samp->Attrib.WrapT) << 16);
	hw->texsetup[3] = is3d ? d | (ody_inset(samp->Attrib.WrapR) << 16) : 1;
	hw->texsetup[4] = (1u << 28) | (ody_storages[st].comps << 23) |
			  (ody_wrap(samp->Attrib.WrapS) << 12) |
			  (ody_wrap(samp->Attrib.WrapT) << 10) |
			  (is3d ? ody_wrap(samp->Attrib.WrapR) << 8 : 0) |
			  (ody_min_filter(samp->Attrib.MinFilter) << 5) |
			  (samp->Attrib.MagFilter == GL_LINEAR ? 1u << 1 : 0);
	/* border colour, sent with every wrap mode (2.1); LA8 / I8 storage takes it unconverted */
	{
		const float *b = samp->Attrib.state.border_color.f;
		float bc[4] = { b[0], b[1], b[2], b[3] };

		if (st == ODY_ST_LA8)
			bc[0] = bc[1] = bc[2] = base->_BaseFormat == GL_ALPHA ? 1.0f : b[0];
		else if (st == ODY_ST_I8)
			bc[1] = bc[2] = bc[3] = b[0];
		hw->texsetup[5] = ody_c12_4096(bc[0]) << 12 | ody_c12_4096(bc[1]);
		hw->texsetup[6] = ody_c12_4096(bc[2]) << 12 | ody_c12_4096(bc[3]);
	}
	/* LOD bias S/T, min LOD s5.8, max LOD u4.8 or the reduced level count (2.4) */
	lod = samp->Attrib.LodBias + unit->LodBias;
	hw->tex13[0] = ody_s58(lod);
	hw->tex13[1] = ody_s58(lod);
	hw->tex13[2] = ody_s58(samp->Attrib.MinLod);
	if (is3d) {
		/*
		 * libGLcore sends 0xf00 (ts-3d-*, T), but the board then
		 * minifies into the absent levels (black, gl-texfmt-probe sweep):
		 * level 0 is the only one, max LOD 0 as a 2-D texture without
		 * reduced levels
		 */
		hw->tex13[3] = 0;
	} else if (mipmap) {
		float maxlod = CLAMP(samp->Attrib.MaxLod, 0.0f, 15.0f);

		maxlod = MIN2(maxlod, (float)(nlevels - 1));
		hw->tex13[3] = (uint32_t)(maxlod * 256.0f) & 0xfff;
	} else {
		hw->tex13[3] = nreduced << 8;
	}
	/*
	 * all 64 entries (1.2, T tx-sq-64): present levels with address and
	 * format, absent ones up to log2 of the size with the format only,
	 * the rest 0 (a fresh group page)
	 */
	const uint32_t lmax = ody_log2(maxw);

	for (i = 0; i < ODY_TEXLEVELS; i++) {
		memset(hw->texlevel[i], 0, sizeof(hw->texlevel[i]));
		if (i < nlevels && !(is3d && i)) {
			hw->texlevel[i][0] = t->bo->board_base + t->off[i];
			hw->texlevel[i][1] = ody_storages[st].level_fmt << 16 |
					     ody_tex_cols(MAX2(w >> i, 1));
			/* 3-D: log2 of the tiles of one slice, the slice pitch (ts-3d-*, T) */
			if (is3d)
				hw->texlevel[i][2] = ody_log2(ody_tex_cols(w) * ((h + 15) / 16));
		} else if (i <= lmax) {
			hw->texlevel[i][1] = ody_storages[st].level_fmt << 16;
		}
	}
	hw->texlevels = ODY_TEXLEVELS;
	_mesa_reference_texobj(&octx->tex_bound, tObj);
	return true;
}

/* a new batch names the texture the board samples */
void ody_tex_use_bos(struct ody_context *octx)
{
	if (octx->hw.textured && octx->tex_bound)
		ody_cmd_use_bo(octx, ody_tex_obj(octx->tex_bound)->bo);
}

void ody_init_texture_funcs(struct dd_function_table *functions)
{
	functions->ChooseTextureFormat = ody_choose_texture_format;
	functions->NewTextureObject = ody_new_texture_object;
	functions->DeleteTexture = ody_delete_texture;
	functions->TexImage = ody_teximage;
	functions->TexSubImage = ody_texsubimage;
	functions->FreeTextureImageBuffer = ody_free_teximage_buffer;
	functions->CompressedTexImage = ody_compressed_teximage;
	functions->CompressedTexSubImage = ody_compressed_texsubimage;
	functions->GenerateMipmap = ody_generate_mipmap;
	functions->CopyTexSubImage = ody_copy_tex_sub_image;
	functions->MapTextureImage = ody_map_teximage;
	functions->GetTexSubImage = ody_get_tex_sub_image;
	functions->RenderTexture = ody_render_texture;
	functions->FinishRenderTexture = ody_finish_render_texture;
	functions->NewRenderbuffer = ody_new_renderbuffer;
}
