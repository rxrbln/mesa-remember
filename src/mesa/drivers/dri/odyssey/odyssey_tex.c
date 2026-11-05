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
 */
#include <stdio.h>
#include <string.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/formats.h"
#include "main/macros.h"
#include "main/mipmap.h"
#include "main/samplerobj.h"
#include "main/teximage.h"
#include "main/texobj.h"
#include "main/texstore.h"
#include "main/texformat.h"
#include "util/u_memory.h"
#include "swrast/swrast.h"
#include "swrast/s_context.h"
#include "drm-uapi/odyssey_drm.h"

#include "odyssey_context.h"

#define ODY_TEX_MAX_W	32
#define ODY_TEX_MAX_H	64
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
	bool loaded[ODY_TEX_LEVELS];
	int storage;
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
	for (i = 0; i < ODY_TEX_LEVELS; i++) {
		ody_bo_reference(&t->level[i], NULL);
		t->loaded[i] = false;
	}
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

static void ody_tex_dirty(struct gl_context *ctx, struct gl_texture_image *img)
{
	struct ody_tex_obj *t = ody_tex_obj(img->TexObject);

	if (img->Level < ODY_TEX_LEVELS)
		t->loaded[img->Level] = false;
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
		return ODY_FORMAT_RGBA;
	}
}

static void ody_teximage(struct gl_context *ctx, GLuint dims, struct gl_texture_image *img,
			 GLenum format, GLenum type, const GLvoid *pixels,
			 const struct gl_pixelstore_attrib *packing)
{
	struct ody_tex_obj *t = ody_tex_obj(img->TexObject);

	if (img->Level < ODY_TEX_LEVELS) {
		/* the size or format of the level may change */
		if (t->level[img->Level]) {
			ody_cmd_flush(ody_context(ctx));
			ody_bo_reference(&t->level[img->Level], NULL);
		}
	}
	_mesa_store_teximage(ctx, dims, img, format, type, pixels, packing);
	ody_tex_dirty(ctx, img);
}

static void ody_texsubimage(struct gl_context *ctx, GLuint dims, struct gl_texture_image *img,
			    GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d,
			    GLenum format, GLenum type, const GLvoid *pixels,
			    const struct gl_pixelstore_attrib *packing)
{
	_mesa_store_texsubimage(ctx, dims, img, x, y, z, w, h, d, format, type, pixels, packing);
	ody_tex_dirty(ctx, img);
}

static void ody_generate_mipmap(struct gl_context *ctx, GLenum target,
				struct gl_texture_object *tObj)
{
	struct ody_tex_obj *t = ody_tex_obj(tObj);
	unsigned i;

	_mesa_generate_mipmap(ctx, target, tObj);
	ody_cmd_flush(ody_context(ctx));
	for (i = 0; i < ODY_TEX_LEVELS; i++) {
		ody_bo_reference(&t->level[i], NULL);
		t->loaded[i] = false;
	}
}

static void ody_finish_render_texture(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
	struct gl_texture_image *img = rb->TexImage;

	_swrast_finish_render_texture(ctx, rb);
	if (img)
		ody_tex_dirty(ctx, img);
}

static uint32_t ody_tex_word(uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
	return r << 24 | g << 16 | b << 8 | a;
}

/* 3D 12 "Texture PIO" (t-base-16, x-teximage-rgba8-32, mip levels; T) */
static bool ody_upload_level(struct ody_context *octx, struct ody_tex_obj *t,
			     struct gl_texture_image *img, unsigned level)
{
	struct gl_context *ctx = &octx->ctx;
	const struct ody_storage *st = &ody_storages[t->storage];
	const unsigned w = img->Width, h = img->Height;
	struct ody_hw *s = &octx->hw;
	GLubyte *map;
	GLint stride;
	unsigned x, y;

	if (!t->level[level]) {
		t->level[level] = ody_bo_create_board(octx->screen->fd, ODYSSEY_GEM_TYPE_TEXTURE,
						      w, h, st->cpp);
		if (!t->level[level])
			return false;
	}
	ctx->Driver.MapTextureImage(ctx, img, 0, 0, 0, w, h, GL_MAP_READ_BIT, &map, &stride);
	if (!map)
		return false;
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
			const GLubyte *row = map + (GLint)y * stride;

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
			const GLubyte *row = map + (GLint)y * stride;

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
			const GLubyte *row = map + (GLint)y * stride;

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
	ctx->Driver.UnmapTextureImage(ctx, img, 0);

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
	t->loaded[level] = true;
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
	bool mipmap;
	unsigned levels, i, w, h, last;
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
	if (!base || tObj->Attrib.BaseLevel != 0)
		return false;
	samp = _mesa_get_samplerobj(ctx, 0);
	w = base->Width;
	h = base->Height;
	t = ody_tex_obj(tObj);
	t->storage = ody_storage_of(base);
	if (t->storage < 0 || w > ODY_TEX_MAX_W || h > ODY_TEX_MAX_H || base->Border)
		return false;
	mipmap = samp->Attrib.MinFilter != GL_NEAREST && samp->Attrib.MinFilter != GL_LINEAR;
	if (mipmap && !tObj->_MipmapComplete)
		return false;
	levels = ody_log2(MAX2(w, h)) + 1;
	last = mipmap ? MIN2((unsigned)tObj->_MaxLevel, levels - 1) : 0;
	if (mipmap && last != levels - 1)
		return false;
	if (ody_storages[t->storage].alpha8 && (w >> last) < 16)
		return false;

	switch (fu->EnvMode) {
	case GL_REPLACE: env = 1; break;
	case GL_MODULATE: env = 2; break;
	case GL_DECAL: env = 3; break;
	case GL_BLEND: env = 4; break;
	default: return false;
	}

	for (i = 0; i <= last; i++) {
		struct gl_texture_image *img = tObj->Image[0][i];

		if (!img || ody_storage_of(img) != t->storage)
			return false;
		if (!t->loaded[i] && !ody_upload_level(octx, t, img, i))
			return false;
		ody_cmd_use_bo(octx, t->level[i]);
	}

	hw->textured = true;
	hw->texenv[0] = env;
	hw->texsetup[0] = (1u << 27) | (ody_log2(w) << 10) | (ody_log2(h) << 5);
	hw->texsetup[1] = w | (ody_inset(samp->Attrib.WrapS) << 16);
	if (tObj->Target == GL_TEXTURE_1D)
		hw->texsetup[2] = h | (ody_inset(GL_CLAMP_TO_EDGE) << 16);
	else
		hw->texsetup[2] = h | (ody_inset(samp->Attrib.WrapT) << 16);
	hw->texsetup[3] = 1;
	hw->texsetup[4] = (1u << 28) | (ody_storages[t->storage].comps << 23) |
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
		hw->texlevel[i][1] = (ody_storages[t->storage].level_fmt << 16) | (i <= last ? 2 : 0);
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
	functions->GenerateMipmap = ody_generate_mipmap;
	functions->FinishRenderTexture = ody_finish_render_texture;
}
