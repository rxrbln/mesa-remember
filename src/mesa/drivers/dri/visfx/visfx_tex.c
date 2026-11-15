// SPDX-License-Identifier: MIT
/*
 * HP VISUALIZE-FX5/FX10 textures
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * swrast holds every texture image; with VISFX_HWTEX=1 the levels of 2D
 * RGBA textures also go to CARD texture surfaces (experimental, gl-texture.md).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "main/mtypes.h"
#include "main/macros.h"
#include "main/samplerobj.h"
#include "main/texformat.h"
#include "main/texobj.h"
#include "swrast/swrast.h"
#include "util/u_math.h"

#include "visfx_context.h"

struct visfx_tex_level {
	struct visfx_bo *bo;
	bool dirty;
};

struct visfx_texture_object {
	struct gl_texture_object base;
	struct visfx_tex_level *lv;	/* per mip level, grown on demand */
	unsigned nlv;
};

static struct visfx_tex_level *visfx_tex_level(struct visfx_texture_object *vt, unsigned level)
{
	struct visfx_tex_level *p;

	if (level < vt->nlv)
		return &vt->lv[level];
	p = realloc(vt->lv, (level + 1) * sizeof(*p));
	if (!p)
		return NULL;
	memset(p + vt->nlv, 0, (level + 1 - vt->nlv) * sizeof(*p));
	vt->lv = p;
	vt->nlv = level + 1;
	return &vt->lv[level];
}

/* format code 1 internal formats of legoGetInternalFormatAndSize */
static bool visfx_tex_rgba_format(GLint internal_format)
{
	return internal_format == GL_RGBA || internal_format == 4 ||
	       (internal_format >= GL_RGBA2 && internal_format <= GL_RGBA16);
}

/* RGBA texels as bytes R, G, B, A, the HP storage order (inferred) */
static mesa_format visfx_choose_tex_format(struct gl_context *ctx, GLenum target,
					   GLint internal_format, GLenum format, GLenum type)
{
	if (visfx_tex_rgba_format(internal_format))
		return MESA_FORMAT_RGBA_UNORM8;
	return _mesa_choose_tex_format(ctx, target, internal_format, format, type);
}

static struct gl_texture_object *visfx_new_texture_object(struct gl_context *ctx, GLuint name,
							  GLenum target)
{
	struct visfx_texture_object *vt = calloc(1, sizeof(*vt));

	if (!vt)
		return NULL;
	_mesa_initialize_texture_object(ctx, &vt->base, name, target);
	return &vt->base;
}

static void visfx_delete_texture(struct gl_context *ctx, struct gl_texture_object *t)
{
	struct visfx_texture_object *vt = (struct visfx_texture_object *)t;
	unsigned i;

	for (i = 0; i < vt->nlv; i++)
		visfx_bo_reference(&vt->lv[i].bo, NULL);
	free(vt->lv);
	vt->lv = NULL;
	vt->nlv = 0;
	_mesa_delete_texture_object(ctx, t);
}

/* every CPU write of a level (TexImage, CopyTex, mipmap generation, render to texture) */
static void visfx_map_teximage(struct gl_context *ctx, struct gl_texture_image *img, GLuint slice,
			       GLuint x, GLuint y, GLuint w, GLuint h, GLbitfield mode,
			       GLubyte **map, GLint *stride)
{
	if ((mode & GL_MAP_WRITE_BIT) && img->TexObject && !img->Face) {
		struct visfx_tex_level *lv =
			visfx_tex_level((struct visfx_texture_object *)img->TexObject, img->Level);

		if (lv)
			lv->dirty = true;
	}
	_swrast_map_teximage(ctx, img, slice, x, y, w, h, mode, map, stride);
}

static int visfx_wrap_code(GLenum wrap)
{
	switch (wrap) {
	case GL_REPEAT:
		return 2;
	case GL_CLAMP_TO_BORDER:
		return 4;
	case GL_CLAMP:
		return 5;
	case GL_CLAMP_TO_EDGE:
		return 6;
	default:
		return -1;
	}
}

static uint32_t visfx_min_code(GLenum f)
{
	switch (f) {
	case GL_LINEAR:
		return 1;
	case GL_NEAREST_MIPMAP_NEAREST:
		return 2;
	case GL_LINEAR_MIPMAP_NEAREST:
		return 3;
	case GL_NEAREST_MIPMAP_LINEAR:
		return 4;
	case GL_LINEAR_MIPMAP_LINEAR:
		return 5;
	default:
		return 0;
	}
}

/* 0xd20420 fields of format code 1 per env mode (updateMTB, data/gl-tex-envmode.txt) */
static bool visfx_env_fields(GLenum mode, uint32_t *mask, uint32_t *value)
{
	const uint32_t m5 = (3u << 28) | (3u << 24) | (3u << 20) | (3u << 12) | (3u << 8);

	switch (mode) {
	case GL_REPLACE:
		*mask = (3u << 28) | (3u << 24);
		*value = 1u << 24;
		return true;
	case GL_MODULATE:
		*mask = m5;
		*value = (1u << 28) | (3u << 24) | (1u << 20) | (1u << 12) | (3u << 8);
		return true;
	case GL_BLEND:
		*mask = m5;
		*value = (1u << 28) | (3u << 24) | (1u << 20) | (3u << 12) | (2u << 8);
		return true;
	case GL_DECAL:
		*mask = (3u << 28) | (3u << 24) | (7u << 4);
		*value = 5u << 4;
		return true;
	default:
		return false;
	}
}

static struct gl_texture_object *visfx_tex_current(struct gl_context *ctx)
{
	return ctx->Texture._MaxEnabledTexImageUnit == 0 ? ctx->Texture.Unit[0]._Current : NULL;
}

/*
 * The card's texture path for the current state (VISFX_HWTEX=1): unit 0,
 * 2D, RGBA, no border; GL_CLAMP needs the code 1 border packing (open).
 */
bool visfx_tex_hw_ok(struct gl_context *ctx)
{
	struct visfx_context *vctx = visfx_context(ctx);
	struct gl_texture_object *t = visfx_tex_current(ctx);
	const struct gl_sampler_object *samp;
	const struct gl_texture_image *img;
	uint32_t mask, value;

	if (!vctx->hw_tex || !t || t->Target != GL_TEXTURE_2D)
		return false;
	img = t->Image[0][t->Attrib.BaseLevel];
	if (!img || img->Border || img->TexFormat != MESA_FORMAT_RGBA_UNORM8 ||
	    !visfx_tex_rgba_format(img->InternalFormat))
		return false;
	samp = _mesa_get_samplerobj(ctx, 0);
	/* no LOD clamp or bias register is known */
	if ((samp->Attrib.WrapS != GL_REPEAT && samp->Attrib.WrapS != GL_CLAMP_TO_EDGE) ||
	    (samp->Attrib.WrapT != GL_REPEAT && samp->Attrib.WrapT != GL_CLAMP_TO_EDGE) ||
	    samp->Attrib.MinLod != -1000.0f || samp->Attrib.MaxLod != 1000.0f ||
	    samp->Attrib.LodBias != 0.0f || ctx->Texture.Unit[0].LodBias != 0.0f)
		return false;
	return visfx_env_fields(ctx->Texture.FixedFuncUnit[0].EnvMode, &mask, &value);
}

/* levels sent (all only for mipmap filters) and k0 = log2 of the largest base dimension */
static unsigned visfx_tex_levels(const struct gl_texture_object *t, unsigned *k0)
{
	const struct gl_texture_image *img = t->Image[0][t->Attrib.BaseLevel];

	*k0 = util_logbase2(MAX2(img->Width, img->Height));
	return _mesa_is_mipmap_filter(&t->Sampler) ? t->_MaxLevel - t->Attrib.BaseLevel + 1 : 1;
}

/* rows of a level through the host data port: 30 word bursts, then the next row's start */
static bool visfx_tex_upload(struct visfx_context *vctx, struct gl_texture_image *img,
			     const struct visfx_bo *bo)
{
	struct gl_context *ctx = &vctx->ctx;
	const unsigned w = img->Width, h = img->Height;
	const unsigned row_dw = w + DIV_ROUND_UP(w, VISFX_TEX_BURST) + 2;
	const unsigned setup_dw = 4 * 2 + 3, end_dw = 2;
	unsigned rows, y, y0, x;
	GLubyte *map;
	GLint stride;

	if (setup_dw + end_dw + row_dw > vctx->max_dw)
		return false;
	rows = (vctx->max_dw - setup_dw - end_dw) / row_dw;
	ctx->Driver.MapTextureImage(ctx, img, 0, 0, 0, w, h, GL_MAP_READ_BIT, &map, &stride);
	if (!map)
		return false;
	for (y0 = 0; y0 < h; y0 += rows) {
		const unsigned n = MIN2(rows, h - y0);

		if (!visfx_cmd_space(vctx, setup_dw + end_dw + n * row_dw)) {
			ctx->Driver.UnmapTextureImage(ctx, img, 0);
			return false;
		}
		visfx_reg(vctx, VISFX_CMD, VISFX_CMD_TEX_RGBA);
		visfx_reg(vctx, VISFX_BYTE_LANE_W, VISFX_LANE_TEX_RGBA);
		/* the level as 2D destination (inferred) */
		visfx_reg(vctx, VISFX_DST_BMAP, bo->bmap);
		visfx_out(vctx, VISFX_PKT(2, VISFX_CLIP_MIN));
		visfx_out(vctx, 0);
		visfx_out(vctx, VISFX_CLIP_OPEN_MAX);
		visfx_reg(vctx, VISFX_HOST_START, (uint32_t)y0 << 16);
		for (y = y0; y < y0 + n; y++) {
			const GLubyte *s = map + (GLint)y * stride;

			for (x = 0; x < w; x++) {
				if (!(x % VISFX_TEX_BURST))
					visfx_out(vctx, VISFX_PKT(MIN2(VISFX_TEX_BURST, w - x),
								  VISFX_HOST_DATA));
				visfx_out(vctx, (uint32_t)s[4 * x] << 24 | (uint32_t)s[4 * x + 1] << 16 |
						(uint32_t)s[4 * x + 2] << 8 | s[4 * x + 3]);
			}
			visfx_reg(vctx, VISFX_HOST_START, (uint32_t)(y + 1) << 16);
		}
		visfx_reg(vctx, VISFX_BYTE_LANE_W, VISFX_LANE_DEFAULT);
	}
	ctx->Driver.UnmapTextureImage(ctx, img, 0);
	return true;
}

/* CARD surfaces of the levels drawn, written where swrast's copy changed; false: software */
bool visfx_tex_prepare(struct visfx_context *vctx)
{
	struct gl_context *ctx = &vctx->ctx;
	struct gl_texture_object *t = visfx_tex_current(ctx);
	struct visfx_texture_object *vt = (struct visfx_texture_object *)t;
	unsigned i, k0, n;

	if (!t)
		return true;
	n = visfx_tex_levels(t, &k0);
	for (i = 0; i < n; i++) {
		const unsigned level = t->Attrib.BaseLevel + i;
		struct gl_texture_image *img = t->Image[0][level];
		struct visfx_tex_level *lv = visfx_tex_level(vt, level);

		if (!img || !lv)
			return false;
		if (!lv->bo || lv->bo->width != img->Width || lv->bo->height != img->Height) {
			visfx_bo_reference(&lv->bo, NULL);
			lv->bo = visfx_bo_create_card(vctx->screen->fd, VISFX_SURF_TEXTURE, img->Width,
						      img->Height, 4);
			if (!lv->bo)
				return false;
			lv->dirty = true;
		}
		if (lv->dirty && !visfx_tex_upload(vctx, img, lv->bo))
			return false;
		lv->dirty = false;
	}
	return true;
}

/* 0xcb0008 texture fields, 0 without texturing */
uint32_t visfx_tex_poly_bits(struct gl_context *ctx)
{
	struct gl_texture_object *t = visfx_tex_current(ctx);
	const struct gl_sampler_object *samp;
	uint32_t v;

	if (!t)
		return 0;
	samp = _mesa_get_samplerobj(ctx, 0);
	v = VISFX_POLY_TEX_COORDS(2);
	if (samp->Attrib.MinFilter != samp->Attrib.MagFilter)
		v |= VISFX_POLY_TEX_MINMAG;
	/* stub: bit 16 is set on HP's filter path, meaning open */
	return v | VISFX_POLY_TEX_FILTER;
}

unsigned visfx_tex_emit_dw(struct gl_context *ctx)
{
	struct gl_texture_object *t = visfx_tex_current(ctx);
	unsigned k0;

	return t ? 17 + 3 * 2 + 2 * visfx_tex_levels(t, &k0) : 0;
}

/*
 * Texture matrix (identity after Mesa's transform), parameters, env, level table;
 * fields HP keeps stay in our shadows (init values of legoInitTextureState open).
 */
void visfx_tex_emit(struct visfx_context *vctx, const GLfloat *texm)
{
	struct gl_context *ctx = &vctx->ctx;
	struct gl_texture_object *t = visfx_tex_current(ctx);
	struct visfx_texture_object *vt = (struct visfx_texture_object *)t;
	const struct gl_fixedfunc_texture_unit *u = &ctx->Texture.FixedFuncUnit[0];
	const struct gl_sampler_object *samp;
	uint32_t param, mask = 0, value = 0, c[4];
	unsigned i, k0, n;
	int wr;

	if (!t)
		return;
	samp = _mesa_get_samplerobj(ctx, 0);
	visfx_out(vctx, VISFX_PKT(16, VISFX_GA_TEX_MATRIX));
	for (i = 0; i < 16; i++)
		visfx_out(vctx, visfx_fui(texm[i]));

	param = VISFX_TEXP_TARGET(1) | VISFX_TEXP_BIT22 |
		VISFX_TEXP_MIN(visfx_min_code(samp->Attrib.MinFilter)) |
		(samp->Attrib.MagFilter == GL_LINEAR ? VISFX_TEXP_MAG_LINEAR : 0) |
		VISFX_TEXP_FMT_HI(1) | VISFX_TEXP_WRAP_S(visfx_wrap_code(samp->Attrib.WrapS)) |
		VISFX_TEXP_WRAP_T(visfx_wrap_code(samp->Attrib.WrapT));
	wr = visfx_wrap_code(samp->Attrib.WrapR);
	param |= wr >= 0 ? VISFX_TEXP_WRAP_R(wr) : vctx->tex_param & VISFX_TEXP_WRAP_R(7);
	vctx->tex_param = (vctx->tex_param & ~VISFX_TEXP_FIELDS) | param;
	visfx_reg(vctx, VISFX_TEX_PARAM, vctx->tex_param);

	visfx_env_fields(u->EnvMode, &mask, &value);
	vctx->tex_env = (vctx->tex_env & ~mask) | value;
	visfx_reg(vctx, VISFX_TEX_ENV, vctx->tex_env);
	for (i = 0; i < 4; i++)
		c[i] = (uint32_t)(CLAMP(u->EnvColor[i], 0.0f, 1.0f) * 255.0f);
	visfx_reg(vctx, VISFX_TEX_ENV_COLOR, c[3] << 24 | c[0] << 16 | c[1] << 8 | c[2]);

	/* stub: the control word 0xce5800 is open, not sent */
	n = visfx_tex_levels(t, &k0);
	for (i = 0; i < n; i++)
		visfx_reg(vctx, VISFX_TEX_LEVEL(k0 - i), vt->lv[t->Attrib.BaseLevel + i].bo->bmap);
}

void visfx_init_texture_funcs(struct dd_function_table *functions)
{
	functions->ChooseTextureFormat = visfx_choose_tex_format;
	functions->NewTextureObject = visfx_new_texture_object;
	functions->DeleteTexture = visfx_delete_texture;
	functions->MapTextureImage = visfx_map_teximage;
}
