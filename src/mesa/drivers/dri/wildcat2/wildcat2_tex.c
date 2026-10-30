// SPDX-License-Identifier: MIT
/*
 * 3Dlabs Wildcat II textures (docs/wildcat2/TEXTURE-NOTES.md, W2K form):
 * levels in texture memory, 2 KiB pages per level with consecutive levels in
 * alternating banks; uploads with the display driver's packet (36 texture
 * write, no GA); binds with the level addresses in g2[3 + k] and g2[0],
 * g2[1], g2[2], g2[23].  Mesa keeps every image in system memory for swrast,
 * so evicted levels are uploaded again from there.
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "main/context.h"
#include "main/format_unpack.h"
#include "main/mipmap.h"
#include "main/teximage.h"
#include "main/texobj.h"
#include "main/texstore.h"
#include "drivers/common/meta.h"
#include "util/u_math.h"
#include "drm-uapi/wildcat2_drm.h"

#include "wildcat2_context.h"

#define WC2_TEX_LEVELS	16

struct wc2_tex_obj {
	struct gl_texture_object base;
	struct wc2_bo *level[WC2_TEX_LEVELS];
	bool dirty;		/* images changed since the upload */
	struct wc2_tex_obj *next_resident;
};

static inline struct wc2_tex_obj *wc2_tex_obj(struct gl_texture_object *t)
{
	return (struct wc2_tex_obj *)t;
}

static struct gl_texture_object *wc2_new_texture_object(struct gl_context *ctx, GLuint name,
							GLenum target)
{
	struct wc2_tex_obj *t = calloc(1, sizeof(*t));

	if (!t)
		return NULL;
	_mesa_initialize_texture_object(ctx, &t->base, name, target);
	t->dirty = true;
	return &t->base;
}

static void wc2_tex_release(struct wc2_context *wctx, struct wc2_tex_obj *t)
{
	struct wc2_tex_obj **p;
	int i;

	for (i = 0; i < WC2_TEX_LEVELS; i++)
		wc2_bo_reference(&t->level[i], NULL);
	for (p = &wctx->screen->resident; *p; p = &(*p)->next_resident)
		if (*p == t) {
			*p = t->next_resident;
			break;
		}
	t->next_resident = NULL;
	t->dirty = true;
}

/* earlier stream words that use the memory run before any later upload: FIFO order */
static void wc2_delete_texture(struct gl_context *ctx, struct gl_texture_object *texObj)
{
	wc2_tex_release(wc2_context(ctx), wc2_tex_obj(texObj));
	_mesa_delete_texture_object(ctx, texObj);
}

static void wc2_tex_image(struct gl_context *ctx, GLuint dims, struct gl_texture_image *img,
			  GLenum format, GLenum type, const GLvoid *pixels,
			  const struct gl_pixelstore_attrib *packing)
{
	_mesa_store_teximage(ctx, dims, img, format, type, pixels, packing);
	wc2_tex_obj(img->TexObject)->dirty = true;
}

static void wc2_tex_sub_image(struct gl_context *ctx, GLuint dims, struct gl_texture_image *img,
			      GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d,
			      GLenum format, GLenum type, const GLvoid *pixels,
			      const struct gl_pixelstore_attrib *packing)
{
	_mesa_store_texsubimage(ctx, dims, img, x, y, z, w, h, d, format, type, pixels, packing);
	wc2_tex_obj(img->TexObject)->dirty = true;
}

static unsigned wc2_tex_store(const struct gl_texture_image *img);

/*
 * glCopyTexSubImage2D on the engine (docs/wildcat2/RTT-NOTES.md 2): the
 * level's registers as the upload sets them, the vendor's 37 copy from the
 * back buffer, then the level read back as RGBA8 (42f08000) into Mesa's
 * image, so system memory stays the texture's master copy.  The level
 * must be resident and current.
 */
static bool wc2_copy_tex_engine(struct gl_context *ctx, struct gl_texture_image *img, GLint x,
				GLint y, struct gl_renderbuffer *rb, GLint sx, GLint sy, GLsizei w,
				GLsizei h)
{
	struct wc2_context *wctx = wc2_context(ctx);
	struct wc2_tex_obj *t = wc2_tex_obj(img->TexObject);
	struct gl_framebuffer *fb = ctx->ReadBuffer;
	unsigned W = img->Width, H = img->Height, i;
	struct drm_wildcat2_read rd = { 0 };
	struct gl_pixelstore_attrib pk = ctx->DefaultPacking;
	uint32_t words[64], *texels, g2_0, addr, g4_9, n = 0;
	GLubyte *rgba, *map;
	GLint stride;
	bool ok;

	wc2_validate(ctx);
	if (t->base.Target != GL_TEXTURE_2D || img->Border || img->Level >= WC2_TEX_LEVELS ||
	    !t->level[img->Level] || t->dirty || wctx->fallback || wctx->target < 0 ||
	    fb != ctx->DrawBuffer || rb != fb->_ColorReadBuffer ||
	    fb->_ColorReadBufferIndex != BUFFER_BACK_LEFT || ctx->_ImageTransferState)
		return false;
	g2_0 = util_logbase2(img->Width2) | util_logbase2(img->Height2) << 4 |
	       wc2_tex_store(img) << 28;
	addr = (uint32_t)t->level[img->Level]->bus;
	g4_9 = wctx->hw.g4[9];
	words[n++] = WC2_RAST(2);
	words[n++] = 0x5b000002;
	words[n++] = 0x5a000000;
	words[n++] = WC2_RAST(9);
	words[n++] = 0x54ff00ff;
	words[n++] = 0x61000001;
	words[n++] = 0;
	words[n++] = 0x62800009;
	words[n++] = g2_0;
	words[n++] = addr;
	words[n++] = 0x1000;
	words[n++] = 0x64000200;
	words[n++] = g4_9;
	/* source: the bottom row and left column on the screen */
	words[n++] = WC2_RAST(0xa);
	words[n++] = 0x540101ff;
	words[n++] = 0x51000000;
	words[n++] = 0x64080200;
	words[n++] = g4_9;
	words[n++] = 0;
	words[n++] = 0x37000008;
	words[n++] = (uint32_t)w << 16 | x;
	words[n++] = (uint32_t)h << 16 | y;
	words[n++] = 0x00010000;
	words[n++] = (uint32_t)(wctx->oy + fb->Height - 1 - sy) << 16 | (wctx->ox + sx);
	words[n++] = WC2_RAST(2);
	words[n++] = 0x5a000001;
	words[n++] = 0x5b000001;
	/* the level back as RGBA8 (TEXTURE-NOTES 3.3) */
	words[n++] = WC2_RAST(0xf);
	words[n++] = 0x54ff01ff;
	words[n++] = 0x61000001;
	words[n++] = 0;
	words[n++] = 0x62800009;
	words[n++] = g2_0;
	words[n++] = addr;
	words[n++] = 0x1000;
	words[n++] = 0x42f08000;
	words[n++] = W << 16;
	words[n++] = H << 16;
	words[n++] = 1 << 16;
	for (i = 0; i < 4; i++)
		words[n++] = 0x51000000;

	texels = malloc((size_t)W * H * 4);
	rgba = malloc((size_t)W * H * 4);
	ok = texels && rgba;
	if (ok) {
		wc2_cmd_flush(wctx);
		rd.words = (uintptr_t)words;
		rd.count = n;
		rd.nread = W * H;
		rd.data = (uintptr_t)texels;
		ok = !drmIoctl(wctx->screen->fd, DRM_IOCTL_WILDCAT2_READ, &rd);
		wctx->hw_dirty = true;
	}
	if (ok) {
		for (i = 0; i < W * H; i++) {
			rgba[4 * i] = texels[i];
			rgba[4 * i + 1] = texels[i] >> 8;
			rgba[4 * i + 2] = texels[i] >> 16;
			rgba[4 * i + 3] = texels[i] >> 24;
		}
		pk.RowLength = W;
		pk.SkipPixels = x;
		pk.SkipRows = y;
		ctx->Driver.MapTextureImage(ctx, img, 0, x, y, w, h, GL_MAP_WRITE_BIT, &map, &stride);
		ok = map && _mesa_texstore(ctx, 2, img->_BaseFormat, img->TexFormat, stride, &map,
					   w, h, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba, &pk);
		if (map)
			ctx->Driver.UnmapTextureImage(ctx, img, 0);
	}
	free(texels);
	free(rgba);
	/* a failed read leaves the board newer than system memory: upload it again */
	if (!ok)
		t->dirty = true;
	return ok;
}

static void wc2_copy_tex_sub_image(struct gl_context *ctx, GLuint dims,
				   struct gl_texture_image *img, GLint x, GLint y, GLint z,
				   struct gl_renderbuffer *rb, GLint sx, GLint sy, GLsizei w, GLsizei h)
{
	if (dims == 2 && !z && w > 0 && h > 0 &&
	    wc2_copy_tex_engine(ctx, img, x, y, rb, sx, sy, w, h))
		return;
	_mesa_meta_CopyTexSubImage(ctx, dims, img, x, y, z, rb, sx, sy, w, h);
	wc2_tex_obj(img->TexObject)->dirty = true;
}

static void wc2_generate_mipmap(struct gl_context *ctx, GLenum target,
				struct gl_texture_object *texObj)
{
	_mesa_generate_mipmap(ctx, target, texObj);
	wc2_tex_obj(texObj)->dirty = true;
}

static void wc2_finish_render_texture(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
	if (rb->TexImage)
		wc2_tex_obj(rb->TexImage->TexObject)->dirty = true;
}

void wc2_init_texture_funcs(struct dd_function_table *functions)
{
	functions->NewTextureObject = wc2_new_texture_object;
	functions->DeleteTexture = wc2_delete_texture;
	functions->TexImage = wc2_tex_image;
	functions->TexSubImage = wc2_tex_sub_image;
	functions->CopyTexSubImage = wc2_copy_tex_sub_image;
	functions->GenerateMipmap = wc2_generate_mipmap;
	functions->FinishRenderTexture = wc2_finish_render_texture;
}

/*
 * Stored format, g2[0] bits 28..30 (TEXTURE-NOTES 4): 0 RGBA8, 1 5551, 2 4444,
 * 3 L/A, 4 I.  The upload is RGBA8 for every store: the hardware converts.
 */
static unsigned wc2_tex_store(const struct gl_texture_image *img)
{
	switch (img->InternalFormat) {
	case GL_RGB5_A1:
	case GL_RGB5:
		return 1;
	case GL_RGBA4:
	case GL_RGBA2:
	case GL_RGB4:
	case GL_R3_G3_B2:
		return 2;
	}
	switch (img->_BaseFormat) {
	case GL_ALPHA:
	case GL_LUMINANCE:
	case GL_LUMINANCE_ALPHA:
		return 3;
	case GL_INTENSITY:
		return 4;
	default:
		return 0;
	}
}

/*
 * 2 KiB pages of a level (TEXTURE-NOTES 4, FEATURES-NOTES 8): 32 bit texels in
 * 512, 16x32, 8x8x8 tiles, 16 bit texels in 1024, 32x32, 16x8x8 tiles
 */
static uint64_t wc2_level_bytes(GLenum target, unsigned w, unsigned h, unsigned d, bool half)
{
	unsigned pages;

	switch (target) {
	case GL_TEXTURE_1D:
		pages = DIV_ROUND_UP(w, half ? 1024 : 512);
		break;
	case GL_TEXTURE_3D:
		pages = DIV_ROUND_UP(w, half ? 16 : 8) * DIV_ROUND_UP(h, 8) * DIV_ROUND_UP(d, 8);
		break;
	default:
		pages = DIV_ROUND_UP(w, half ? 32 : 16) * DIV_ROUND_UP(h, 32);
		break;
	}
	return (uint64_t)pages * 2048;
}

static struct wc2_bo *wc2_tex_alloc(struct wc2_context *wctx, uint64_t size, int bank)
{
	struct drm_wildcat2_gem_create gc = {
		.size = size, .flags = WILDCAT2_GEM_TEXTURE | WILDCAT2_GEM_BANK(bank),
	};
	struct wc2_bo *bo;

	if (drmIoctl(wctx->screen->fd, DRM_IOCTL_WILDCAT2_GEM_CREATE, &gc))
		return NULL;
	bo = calloc(1, sizeof(*bo));
	if (!bo) {
		struct drm_gem_close cl = { .handle = gc.handle };

		drmIoctl(wctx->screen->fd, DRM_IOCTL_GEM_CLOSE, &cl);
		return NULL;
	}
	bo->fd = wctx->screen->fd;
	bo->handle = gc.handle;
	bo->size = gc.size;
	bo->bus = gc.bus;
	bo->region = WILDCAT2_GEM_TEXTURE;
	bo->refcount = 1;
	return bo;
}

/*
 * The display driver's upload (W2K 0x9116e): g1[0] = 0 and g1[19] = opaque
 * alpha, the level's layout in g2[0]/g2[23], its address in g2[3], then the
 * 36 texture write of RGBA8 words (R in bits 0..7) in GL row and slice order.
 */
static bool wc2_upload_level(struct wc2_context *wctx, struct gl_texture_image *img,
			     uint32_t addr, uint32_t dims)
{
	struct gl_context *ctx = &wctx->ctx;
	unsigned w = img->Width, h = img->Height, d = img->Depth, x, y, z;
	size_t texels = (size_t)w * h * d;
	uint32_t *words = malloc((texels + 16) * sizeof(uint32_t)), *p;
	uint8_t (*rgba)[4] = malloc((size_t)w * 4);
	struct drm_wildcat2_submit s;
	GLubyte *map;
	GLint stride;
	bool ok;

	if (!words || !rgba) {
		free(words);
		free(rgba);
		return false;
	}
	p = words;
	*p++ = WC2_RAST(15 + texels);
	*p++ = 0x54ff00ff;
	*p++ = 0x61080001;
	*p++ = 0;
	*p++ = 0xff000000;
	*p++ = 0x62800001;
	/* inner sizes; a border sets bit 31 and is uploaded with the image (FEATURES-NOTES 8) */
	*p++ = util_logbase2(img->Width2) | util_logbase2(img->Height2) << 4 |
	       util_logbase2(img->Depth2) << 8 | wc2_tex_store(img) << 28 |
	       (img->Border ? 0x80000000 : 0);
	*p++ = dims;
	*p++ = 0x54ff00ff;
	*p++ = 0x62000008;
	*p++ = addr;
	*p++ = 0x54ff00ff;
	*p++ = 0x36f08000;
	*p++ = w << 16;
	*p++ = h << 16;
	*p++ = d << 16;
	ok = true;
	for (z = 0; ok && z < d; z++) {
		ctx->Driver.MapTextureImage(ctx, img, z, 0, 0, w, h, GL_MAP_READ_BIT, &map, &stride);
		ok = map != NULL;
		for (y = 0; map && y < h; y++) {
			_mesa_unpack_ubyte_rgba_row(img->TexFormat, w, map + (GLint)y * stride, rgba);
			for (x = 0; x < w; x++)
				*p++ = rgba[x][0] | rgba[x][1] << 8 | rgba[x][2] << 16 |
				       (uint32_t)rgba[x][3] << 24;
		}
		if (map)
			ctx->Driver.UnmapTextureImage(ctx, img, z);
	}
	free(rgba);
	if (ok) {
		/* its own submit, between the command buffers */
		wc2_cmd_flush(wctx);
		s = (struct drm_wildcat2_submit) { .words = (uintptr_t)words, .count = p - words };
		ok = !drmIoctl(wctx->screen->fd, DRM_IOCTL_WILDCAT2_SUBMIT, &s);
		wctx->hw_pending = true;
	}
	free(words);
	return ok;
}

/* levels base..last in texture memory, uploaded when the images changed */
static bool wc2_tex_resident(struct wc2_context *wctx, struct wc2_tex_obj *t, GLuint base,
			     GLuint last, uint32_t dims)
{
	struct wc2_screen *ws = wctx->screen;
	GLenum target = t->base.Target;
	int bank = -1;
	GLuint k;
	bool evicted = false;

	if (!t->dirty) {
		for (k = base; k <= last; k++)
			if (!t->level[k])
				break;
		if (k > last)
			return true;
	}
	for (k = 0; k < WC2_TEX_LEVELS; k++)
		wc2_bo_reference(&t->level[k], NULL);
	for (k = base; k <= last; k++) {
		struct gl_texture_image *img = t->base.Image[0][k];
		uint64_t size = wc2_level_bytes(target, img->Width, img->Height, img->Depth,
						wc2_tex_store(img) != 0);

		/* consecutive levels in alternating banks (W2K 0x90374) */
		t->level[k] = wc2_tex_alloc(wctx, size, bank < 0 ? 2 : bank ^ ((k - base) & 1));
		while (!t->level[k] && ws->resident && !evicted) {
			struct wc2_tex_obj *o, *n;

			for (o = ws->resident; o; o = n) {
				n = o->next_resident;
				if (o != t)
					wc2_tex_release(wctx, o);
			}
			evicted = true;
			t->level[k] = wc2_tex_alloc(wctx, size, bank < 0 ? 2 : bank ^ ((k - base) & 1));
		}
		if (!t->level[k])
			goto fail;
		if (bank < 0)
			bank = t->level[k]->bus >> 31;
		if (!wc2_upload_level(wctx, img, (uint32_t)t->level[k]->bus, dims))
			goto fail;
	}
	t->dirty = false;
	if (!t->next_resident && ws->resident != t) {
		t->next_resident = ws->resident;
		ws->resident = t;
	}
	return true;
fail:
	wc2_tex_release(wctx, t);
	return false;
}

static int wc2_wrap(GLenum wrap)
{
	switch (wrap) {
	case GL_REPEAT: return 0;
	case GL_CLAMP: return 1;
	case GL_CLAMP_TO_EDGE: return 2;
	case GL_CLAMP_TO_BORDER: return 3;
	default: return -1;
	}
}

/* g3[0] by base format and environment (TEXTURE-NOTES section 5), 0: not drawable */
static uint32_t wc2_env(GLenum base, GLenum mode)
{
	static const struct { GLenum base; uint8_t mod, rep, blend, decal; } t[] = {
		{ GL_RGBA, 0x12, 0x09, 0x14, 0x03 },
		{ GL_RGB, 0x02, 0x01, 0x04, 0x01 },
		{ GL_ALPHA, 0x10, 0x08, 0x10, 0 },
		{ GL_LUMINANCE, 0x02, 0x01, 0x04, 0 },
		{ GL_LUMINANCE_ALPHA, 0x12, 0x09, 0x14, 0 },
		{ GL_INTENSITY, 0x12, 0x09, 0x24, 0 },
	};
	unsigned i;

	for (i = 0; i < ARRAY_SIZE(t); i++) {
		if (t[i].base != base)
			continue;
		switch (mode) {
		case GL_MODULATE: return t[i].mod;
		case GL_REPLACE: return t[i].rep;
		case GL_BLEND: return t[i].blend;
		case GL_DECAL: return t[i].decal;
		default: return 0;
		}
	}
	return 0;
}

/* s5.10 LOD, saturated to -31 .. +31 */
static uint32_t wc2_lod(GLfloat v)
{
	int x = (int)lroundf(CLAMP(v, -31.0f, 31.0f) * 1024.0f);

	return (uint32_t)x & 0xffff;
}

static uint32_t wc2_abgr(const GLfloat *c)
{
	uint32_t v = 0;
	int i;

	for (i = 0; i < 4; i++)
		v |= (uint32_t)floorf(CLAMP(c[i], 0.0f, 1.0f) * 255.0f + 0.5f) << (8 * i);
	return v;
}

/*
 * The bind state of texture unit 0 (TEXTURE-NOTES section 5); false when the
 * texture needs swrast.  g3[0]/g3[1] and g1[0] bit 17 go to the caller's
 * registers, *flags gets the ICD's texture flag bits (gastate.py).
 */
bool wc2_tex_state(struct gl_context *ctx, struct wc2_hwstate *hw, uint32_t *flags)
{
	struct wc2_context *wctx = wc2_context(ctx);
	const struct gl_fixedfunc_texture_unit *fu = &ctx->Texture.FixedFuncUnit[0];
	struct gl_texture_object *obj = ctx->Texture.Unit[0]._Current;
	const struct gl_sampler_object *samp;
	struct gl_texture_image *img;
	GLuint base, last, k;
	GLenum base_fmt, min;
	int ws, wt, wr;
	uint32_t env, dims, minf;
	GLfloat bias;

	hw->tex = false;
	if (ctx->Texture._MaxEnabledTexImageUnit < 0)
		return true;
	if (ctx->Texture._MaxEnabledTexImageUnit > 0 || !obj ||
	    (obj->Target != GL_TEXTURE_2D && obj->Target != GL_TEXTURE_1D &&
	     obj->Target != GL_TEXTURE_3D) ||
	    fu->EnvMode == GL_COMBINE || fu->EnvMode == GL_ADD)
		return false;
	samp = _mesa_get_samplerobj(ctx, 0);
	base = obj->Attrib.BaseLevel;
	img = obj->Image[0][base];
	/* bordered 3D textures are not decoded */
	if (!img || (img->Border && obj->Target == GL_TEXTURE_3D) ||
	    !util_is_power_of_two_nonzero(img->Width2) ||
	    !util_is_power_of_two_nonzero(img->Height2) || !util_is_power_of_two_nonzero(img->Depth2) ||
	    base >= WC2_TEX_LEVELS)
		return false;
	base_fmt = img->_BaseFormat;
	env = wc2_env(base_fmt, fu->EnvMode);
	ws = wc2_wrap(samp->Attrib.WrapS);
	wt = wc2_wrap(samp->Attrib.WrapT);
	wr = wc2_wrap(samp->Attrib.WrapR);
	if (!env || ws < 0 || wt < 0 || wr < 0)
		return false;
	min = samp->Attrib.MinFilter;
	last = base;
	if (min != GL_NEAREST && min != GL_LINEAR)
		last = MIN2(obj->_MaxLevel, WC2_TEX_LEVELS - 1);
	for (k = base; k <= last; k++)
		if (!obj->Image[0][k])
			return false;
	/* g2[23] dimensions: 1 1D, 2 2D, 3 3D (- 1, bits 12..13) */
	dims = obj->Target == GL_TEXTURE_3D ? 0x2000 : obj->Target == GL_TEXTURE_2D ? 0x1000 : 0;
	if (!wc2_tex_resident(wctx, wc2_tex_obj(obj), base, last, dims))
		return false;

	switch (min) {
	case GL_LINEAR: minf = 0x100; break;
	case GL_NEAREST_MIPMAP_NEAREST: minf = 0x400; break;
	case GL_LINEAR_MIPMAP_NEAREST: minf = 0x500; break;
	case GL_NEAREST_MIPMAP_LINEAR: minf = 0x600; break;
	case GL_LINEAR_MIPMAP_LINEAR: minf = 0x700; break;
	default: minf = 0; break;
	}
	/* log2 size of level 0 (base level + BASE_LEVEL), wrap S/T/R, stored format 0 (32 bit) */
	hw->g2[0] = (util_logbase2(img->Width2) + base) |
		    (obj->Target != GL_TEXTURE_1D ? (util_logbase2(img->Height2) + base) << 4 : 0) |
		    (obj->Target == GL_TEXTURE_3D ? (util_logbase2(img->Depth2) + base) << 8 |
						     wr << 22 : 0) |
		    ws << 16 | wt << 19 | wc2_tex_store(img) << 28 | (img->Border ? 0x80000000 : 0);
	hw->g2[1] = wc2_abgr(samp->Attrib.state.border_color.f);
	hw->g2[2] = samp->Attrib.MinLod > samp->Attrib.MaxLod ? 0x7c008400 :
		    wc2_lod(base + samp->Attrib.MaxLod) << 16 | wc2_lod(base + samp->Attrib.MinLod);
	bias = CLAMP(ctx->Texture.Unit[0].LodBias + samp->Attrib.LodBias, -127.0f / 16, 127.0f / 16);
	hw->g2[3] = base | last << 4 | minf | (samp->Attrib.MagFilter == GL_LINEAR ? 0x800 : 0) |
		    dims | ((uint32_t)(int32_t)lroundf(bias * 16.0f) & 0xff) << 16 | 0x20000000;
	hw->tex_levels = 0;
	for (k = base; k <= last; k++) {
		hw->tex_levels |= 1u << k;
		hw->tex_addr[k] = (uint32_t)wc2_tex_obj(obj)->level[k]->bus;
	}
	hw->g1[0] |= WC2_G1_TEXTURE;
	hw->g3[0] = env;
	hw->g3[1] = wc2_abgr(fu->EnvColorUnclamped);
	hw->tex = true;

	/* the ICD's texture flags: texturing, 3D, REPLACE/DECAL without the vertex colour */
	*flags |= 0x100;
	if (obj->Target == GL_TEXTURE_3D)
		*flags |= 0x400;
	if (fu->EnvMode == GL_REPLACE) {
		if (base_fmt == GL_RGB || base_fmt == GL_LUMINANCE)
			*flags |= 0x10000;
		else if (base_fmt == GL_RGBA || base_fmt == GL_LUMINANCE_ALPHA ||
			 base_fmt == GL_INTENSITY)
			*flags |= 0x20000;
	} else if (fu->EnvMode == GL_DECAL && base_fmt == GL_RGB) {
		*flags |= 0x10000;
	}
	/* 0x0d8 bits 4..6: wrap S, T, R REPEAT */
	hw->sel0d8 = (ws == 0 ? 0x10 : 0) | (wt == 0 ? 0x20 : 0) |
		     (samp->Attrib.WrapR == GL_REPEAT ? 0x40 : 0);
	return true;
}
