// SPDX-License-Identifier: MIT
/*
 * HP VISUALIZE-FX5/FX10 textures
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * swrast holds every texture image; the tex feature puts the levels of 1D / 2D textures of
 * every format code also on CARD texture surfaces (gl-texture.md, gl-left.md).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "main/mtypes.h"
#include "main/enums.h"
#include "main/macros.h"
#include "main/samplerobj.h"
#include "main/texformat.h"
#include "main/texobj.h"
#include "drivers/common/meta.h"
#include "swrast/swrast.h"
#include "util/u_endian.h"
#include "util/u_math.h"

#include "visfx_context.h"
#include "visfx_env_tables.h"

/* RGB texels padded to 4 bytes R, G, B, X in memory */
#if UTIL_ARCH_BIG_ENDIAN
#define VISFX_TEX_FORMAT_RGBX	MESA_FORMAT_X8B8G8R8_UNORM
#else
#define VISFX_TEX_FORMAT_RGBX	MESA_FORMAT_R8G8B8X8_UNORM
#endif

struct visfx_tex_level {
	struct visfx_bo *bo;
	bool dirty;		/* swrast's image newer than the card's level */
	unsigned rx0, ry0, rx1, ry1;	/* its rectangle (texels, end exclusive) */
	bool card_newer;	/* the card's level newer (on-card copies) */
};

struct visfx_texture_object {
	struct gl_texture_object base;
	struct visfx_tex_level *lv;	/* per mip level, grown on demand */
	unsigned nlv;
};

/* a written rectangle of the level, merged into the one to upload */
static void visfx_lv_dirty(struct visfx_tex_level *lv, unsigned x, unsigned y, unsigned w,
			   unsigned h)
{
	if (!lv->dirty) {
		lv->rx0 = x;
		lv->ry0 = y;
		lv->rx1 = x + w;
		lv->ry1 = y + h;
	} else {
		lv->rx0 = MIN2(lv->rx0, x);
		lv->ry0 = MIN2(lv->ry0, y);
		lv->rx1 = MAX2(lv->rx1, x + w);
		lv->ry1 = MAX2(lv->ry1, y + h);
	}
	lv->dirty = true;
}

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

/* format code of legoGetInternalFormatAndSize, 0 not on the card (depth: no GL 1.2 textures) */
static unsigned visfx_tex_code(GLint f)
{
	if (f == GL_RGBA || f == 4 || (f >= GL_RGBA2 && f <= GL_RGBA16))
		return VISFX_TEX_CODE_RGBA;
	if (f == GL_RGB || f == 3 || f == GL_R3_G3_B2 || (f >= GL_RGB4 && f <= GL_RGB16))
		return VISFX_TEX_CODE_RGB;
	if (f == GL_LUMINANCE_ALPHA || f == 2 || (f >= GL_LUMINANCE4_ALPHA4 && f <= GL_LUMINANCE16_ALPHA16))
		return 4;
	if (f == GL_LUMINANCE || f == 1 || (f >= GL_LUMINANCE4 && f <= GL_LUMINANCE16))
		return 6;
	if (f == GL_ALPHA || (f >= GL_ALPHA4 && f <= GL_ALPHA16))
		return 8;
	if (f == GL_INTENSITY || (f >= GL_INTENSITY4 && f <= GL_INTENSITY16))
		return 10;
	return 0;
}

/*
 * kdsmTexelWritePrep per code: storage, command and byte lane (gl-texture.md, verified);
 * RGB as padded RGBA (gl-left.md); 2 / 4 texels per word, first in the MSB (inferred)
 */
struct visfx_tex_fmt {
	mesa_format format;
	unsigned cpp;
	uint32_t cmd, lane;
};

static const struct visfx_tex_fmt *visfx_tex_fmt(unsigned code)
{
	static const struct visfx_tex_fmt rgba = { MESA_FORMAT_RGBA_UNORM8, 4, 0x40000000, 0xc6c6c6c6 };
	static const struct visfx_tex_fmt rgbx = { VISFX_TEX_FORMAT_RGBX, 4, 0x40000000, 0xc6c6c6c6 };
	static const struct visfx_tex_fmt la = { MESA_FORMAT_LA_UNORM8, 2, 0x41000000, 0xb1b1b1b1 };
	static const struct visfx_tex_fmt l = { MESA_FORMAT_L_UNORM8, 1, 0x42000000, 0xe4e4e4e4 };
	static const struct visfx_tex_fmt a = { MESA_FORMAT_A_UNORM8, 1, 0x42000000, 0xe4e4e4e4 };
	static const struct visfx_tex_fmt i = { MESA_FORMAT_I_UNORM8, 1, 0x42000000, 0xe4e4e4e4 };

	switch (code) {
	case VISFX_TEX_CODE_RGBA: return &rgba;
	case VISFX_TEX_CODE_RGB: return &rgbx;
	case 4: return &la;
	case 6: return &l;
	case 8: return &a;
	case 10: return &i;
	default: return NULL;
	}
}

/* 0xce5810 bits 14..12 of legoUpdateTextureState: 5 RGBA, 4 RGB, 3 LA, 2 L, 1 A, 0 I */
static unsigned visfx_tex_class(unsigned code)
{
	switch (code) {
	case VISFX_TEX_CODE_RGBA: return 5;
	case VISFX_TEX_CODE_RGB: return 4;
	case 4: return 3;
	case 6: return 2;
	case 8: return 1;
	default: return 0;
	}
}

/* the border switch of legoUpdateTextureState: 8 bit channels x 255, truncated */
static uint32_t visfx_border_word(unsigned code, const GLfloat *c)
{
	uint32_t v[4];
	unsigned k;

	for (k = 0; k < 4; k++)
		v[k] = (uint32_t)(CLAMP(c[k], 0.0f, 1.0f) * 255.0f);
	switch (code) {
	case 4:
		return v[0] << 8 | v[3];
	case 6:
	case 10:
		return v[0];
	case 8:
		return v[3];
	default:
		/* inferred: case $00060116 of codes 1 / 2 is not decoded, packed as the env colour */
		return v[3] << 24 | v[0] << 16 | v[1] << 8 | v[2];
	}
}

/* texels as the bytes the HP writers stream (inferred storage order) */
static mesa_format visfx_choose_tex_format(struct gl_context *ctx, GLenum target,
					   GLint internal_format, GLenum format, GLenum type)
{
	const struct visfx_tex_fmt *tf = visfx_tex_fmt(visfx_tex_code(internal_format));

	return tf ? tf->format : _mesa_choose_tex_format(ctx, target, internal_format, format, type);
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

/* a level copied on the card back into swrast's image: image words 0x00RRGGBB as R, G, B, X */
static void visfx_tex_readback(struct gl_context *ctx, struct gl_texture_image *img,
			       struct visfx_tex_level *lv)
{
	struct visfx_context *vctx = visfx_context(ctx);
	const unsigned w = img->Width, h = img->Height;
	const uint32_t *src;
	GLubyte *map;
	GLint stride;
	unsigned i, j;

	lv->card_newer = false;
	if (!visfx_scratch(vctx, (uint64_t)w * h * 4))
		return;
	visfx_cmd_flush(vctx, 0);
	if (visfx_xfer(vctx->screen->fd, VISFX_XFER_TO_HOST, lv->bo, vctx->scratch, 0, w * 4, 0, 0, w, h))
		return;
	_swrast_map_teximage(ctx, img, 0, 0, 0, w, h, GL_MAP_WRITE_BIT, &map, &stride);
	if (!map)
		return;
	src = vctx->scratch->map;
	for (j = 0; j < h; j++) {
		GLubyte *d = map + (GLint)j * stride;

		for (i = 0; i < w; i++) {
			const uint32_t v = src[j * w + i];

			d[4 * i] = v >> 16;
			d[4 * i + 1] = v >> 8;
			d[4 * i + 2] = v;
			d[4 * i + 3] = 0xff;
		}
	}
	_swrast_unmap_teximage(ctx, img, 0);
}

/* swrast samples its images without MapTextureImage: levels copied on the card read back first */
void visfx_tex_sync_sw(struct gl_context *ctx)
{
	int u;

	for (u = 0; u <= ctx->Texture._MaxEnabledTexImageUnit; u++) {
		struct visfx_texture_object *vt =
			(struct visfx_texture_object *)ctx->Texture.Unit[u]._Current;
		unsigned level;

		for (level = 0; vt && level < vt->nlv && level < MAX_TEXTURE_LEVELS; level++)
			if (vt->lv[level].card_newer && vt->base.Image[0][level])
				visfx_tex_readback(ctx, vt->base.Image[0][level], &vt->lv[level]);
	}
}

/* every CPU access of a level (TexImage, CopyTex, mipmap generation, render to texture) */
static void visfx_map_teximage(struct gl_context *ctx, struct gl_texture_image *img, GLuint slice,
			       GLuint x, GLuint y, GLuint w, GLuint h, GLbitfield mode,
			       GLubyte **map, GLint *stride)
{
	if (img->TexObject && !img->Face) {
		struct visfx_tex_level *lv =
			visfx_tex_level((struct visfx_texture_object *)img->TexObject, img->Level);

		if (lv && lv->card_newer)
			visfx_tex_readback(ctx, img, lv);
		if (lv && (mode & GL_MAP_WRITE_BIT))
			visfx_lv_dirty(lv, x, y, w, h);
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

static struct gl_texture_object *visfx_tex_current(struct gl_context *ctx)
{
	return ctx->Texture._MaxEnabledTexImageUnit == 0 ? ctx->Texture.Unit[0]._Current : NULL;
}

/* 0xd20420 fields of the env mode and format code, NULL without a case */
static const struct visfx_env_fields *visfx_env(GLenum mode, unsigned code)
{
	static const GLenum modes[] = { GL_REPLACE, GL_MODULATE, GL_BLEND, GL_DECAL };
	unsigned m;

	for (m = 0; m < ARRAY_SIZE(modes); m++)
		if (modes[m] == mode)
			return visfx_env_table[m][code].mask ? &visfx_env_table[m][code] : NULL;
	return NULL;
}

static unsigned visfx_tex_obj_code(const struct gl_texture_object *t)
{
	const struct gl_texture_image *img = t->Image[0][t->Attrib.BaseLevel];

	return img ? visfx_tex_code(img->InternalFormat) : 0;
}

static bool visfx_tex_lod_exact(struct gl_context *ctx, const struct gl_texture_object *t);

/*
 * The card's texture path for the current state (VISFX_HWTEX=1): unit 0,
 * 2D, RGB / RGBA, no border; GL_CLAMP needs the border colour packing (open).
 */
/* why the current texture state needs the software path, NULL: the card can sample it */
static const char *visfx_tex_hw_reason(struct gl_context *ctx)
{
	struct visfx_context *vctx = visfx_context(ctx);
	struct gl_texture_object *t = visfx_tex_current(ctx);
	const struct gl_sampler_object *samp;
	const struct gl_texture_image *img;
	unsigned code;

	if (!visfx_has(vctx, VISFX_F_TEX))
		return "feature tex off";
	if (ctx->Texture._MaxEnabledTexImageUnit > 0)
		return "texture unit above 0 enabled";
	if (!t)
		return "unit 0 without a current texture";
	/* 1D as 2D levels of height 1 */
	if (t->Target != GL_TEXTURE_2D && t->Target != GL_TEXTURE_1D &&
	    (t->Target != GL_TEXTURE_3D || !visfx_has(vctx, VISFX_F_TEX3D)))
		return "target";
	img = t->Image[0][t->Attrib.BaseLevel];
	code = visfx_tex_obj_code(t);
	if (!img)
		return "no base image";
	if (img->Border)
		return "border";
	if (!visfx_tex_fmt(code))
		return "internal format";
	if (img->TexFormat != visfx_tex_fmt(code)->format)
		return "storage format";
	/* the 3D pair interleave is known for 4 byte texels (gl-tex3.md section 3) */
	if (t->Target == GL_TEXTURE_3D && visfx_tex_fmt(code)->cpp != 4)
		return "3D texels other than 4 bytes";
	samp = _mesa_get_samplerobj(ctx, 0);
	if (visfx_wrap_code(samp->Attrib.WrapS) < 0 ||
	    (t->Target != GL_TEXTURE_1D && visfx_wrap_code(samp->Attrib.WrapT) < 0) ||
	    (t->Target == GL_TEXTURE_3D && visfx_wrap_code(samp->Attrib.WrapR) < 0))
		return "wrap mode";
	/* no LOD bias on the card (gl-tex3.md); MIN / MAX_LOD only by the levels sent */
	if ((samp->Attrib.MinLod != -1000.0f || samp->Attrib.MaxLod != 1000.0f) &&
	    !visfx_tex_lod_exact(ctx, t))
		return "LOD clamp";
	if (samp->Attrib.LodBias != 0.0f || ctx->Texture.Unit[0].LodBias != 0.0f)
		return "LOD bias";
	if (!visfx_env(ctx->Texture.FixedFuncUnit[0].EnvMode, code)) {
		snprintf(vctx->tex_why_buf, sizeof(vctx->tex_why_buf), "env mode %s for format code %u",
			 _mesa_enum_to_string(ctx->Texture.FixedFuncUnit[0].EnvMode), code);
		return vctx->tex_why_buf;
	}
	return NULL;
}

bool visfx_tex_hw_ok(struct gl_context *ctx)
{
	const char *why = visfx_tex_hw_reason(ctx);
	struct visfx_context *vctx = visfx_context(ctx);

	if (why && vctx->debug && (why != vctx->tex_why || why == vctx->tex_why_buf)) {
		fprintf(stderr, "visfx: texture software path: %s\n", why);
		vctx->tex_why = why;
	}
	return !why;
}

/* texgen on the card: planes on object coordinates, eye or object linear */
bool visfx_texgen_hw_ok(struct gl_context *ctx)
{
	const struct gl_fixedfunc_texture_unit *u = &ctx->Texture.FixedFuncUnit[0];
	const struct gl_texgen *gen[4] = { &u->GenS, &u->GenT, &u->GenR, &u->GenQ };
	unsigned j;

	/* sphere map for S / T from the normal matrix 0xc80380 (inferred inverse modelview) */
	for (j = 0; j < 4; j++)
		if ((u->TexGenEnabled & (1u << j)) && gen[j]->Mode != GL_OBJECT_LINEAR &&
		    gen[j]->Mode != GL_EYE_LINEAR && (gen[j]->Mode != GL_SPHERE_MAP || j > 1))
			return false;
	return true;
}

/* S_BIT / T_BIT of the card's coordinates generated by sphere map */
unsigned visfx_tex_sphere_bits(struct gl_context *ctx)
{
	const struct gl_fixedfunc_texture_unit *u = &ctx->Texture.FixedFuncUnit[0];
	const unsigned g = visfx_context(ctx)->texgen_hw;

	return ((g & S_BIT) && u->GenS.Mode == GL_SPHERE_MAP ? S_BIT : 0) |
	       ((g & T_BIT) && u->GenT.Mode == GL_SPHERE_MAP ? T_BIT : 0);
}

/* 0xcb0018 sphere map bits 28 (S) / 27 (T) */
uint32_t visfx_tex_rast_bits(struct gl_context *ctx)
{
	const unsigned s = visfx_tex_sphere_bits(ctx);

	return (s & S_BIT ? 1u << 28 : 0) | (s & T_BIT ? 1u << 27 : 0);
}

/*
 * Levels sent from *first: [BASE, MAX_LEVEL] for mipmap filters, MIN / MAX_LOD rounded into
 * that range; k0 = log2 of the first level's largest dimension
 */
static unsigned visfx_tex_levels(struct gl_context *ctx, const struct gl_texture_object *t,
				 unsigned *first, unsigned *k0)
{
	const struct gl_sampler_object *samp = _mesa_get_samplerobj(ctx, 0);
	const int base = t->Attrib.BaseLevel;
	const struct gl_texture_image *img;
	int lo = base, hi = base;

	if (_mesa_is_mipmap_filter(samp)) {
		hi = t->_MaxLevel;
		lo = CLAMP(base + util_iround(CLAMP(samp->Attrib.MinLod, -32.0f, 32.0f)), base, hi);
		hi = CLAMP(base + util_iround(CLAMP(samp->Attrib.MaxLod, -32.0f, 32.0f)), lo, hi);
	}
	img = t->Image[0][lo];
	*first = lo;
	*k0 = util_logbase2(MAX3(img->Width, img->Height, img->Depth));
	return hi - lo + 1;
}

/*
 * MIN / MAX_LOD exactly as whole levels: integral clamps select [lo, hi] (gl-tex-lod.md: level lo
 * presented as level 0); the card magnifies below a rebased lo where GL minifies at lo, equal
 * only when the mag filter is the min filter's filter within a level
 */
static bool visfx_tex_lod_exact(struct gl_context *ctx, const struct gl_texture_object *t)
{
	const struct gl_sampler_object *samp = _mesa_get_samplerobj(ctx, 0);
	const GLfloat mn = samp->Attrib.MinLod, mx = samp->Attrib.MaxLod;
	const GLenum minf = samp->Attrib.MinFilter;

	if (!visfx_has(visfx_context(ctx), VISFX_F_LODCLAMP))
		return false;
	if (!_mesa_is_mipmap_filter(samp))
		return true;
	if ((mn > 0.0f && floorf(mn) != mn) || (mx < t->_MaxLevel - t->Attrib.BaseLevel && floorf(mx) != mx))
		return false;
	if (mn > 0.0f)
		return (minf == GL_LINEAR_MIPMAP_NEAREST || minf == GL_LINEAR_MIPMAP_LINEAR) ?
		       samp->Attrib.MagFilter == GL_LINEAR : samp->Attrib.MagFilter == GL_NEAREST;
	return true;
}

/* one slice of a level at card x0, rows from ybase */
static bool visfx_tex_upload_slice(struct visfx_context *vctx, struct gl_texture_image *img,
				   const struct visfx_bo *bo, unsigned z, unsigned x0, unsigned ybase,
				   const struct visfx_tex_level *lv)
{
	struct gl_context *ctx = &vctx->ctx;
	const struct visfx_tex_fmt *tf = visfx_tex_fmt(visfx_tex_code(img->InternalFormat));
	/* the dirty columns, whole host words for 1 / 2 byte texels */
	const unsigned tpw = 4 / tf->cpp;
	const unsigned xs = lv->rx0 - lv->rx0 % tpw, xe = MIN2(img->Width, ALIGN(lv->rx1, tpw));
	const unsigned w = xe - xs, ys = lv->ry0, h = lv->ry1;
	const unsigned words = DIV_ROUND_UP(w * tf->cpp, 4);
	const unsigned row_dw = words + DIV_ROUND_UP(words, VISFX_TEX_BURST) + 2;
	const unsigned setup_dw = 10 * 2 + 3, end_dw = 2;
	unsigned rows, y, y0, x, b;
	GLubyte *map;
	GLint stride;

	if (setup_dw + end_dw + row_dw > vctx->max_dw)
		return false;
	rows = (vctx->max_dw - setup_dw - end_dw) / row_dw;
	ctx->Driver.MapTextureImage(ctx, img, z, 0, 0, img->Width, img->Height, GL_MAP_READ_BIT,
				    &map, &stride);
	if (!map)
		return false;
	for (y0 = ys; y0 < h; y0 += rows) {
		const unsigned n = MIN2(rows, h - y0);

		if (!visfx_cmd_space(vctx, setup_dw + end_dw + n * row_dw)) {
			ctx->Driver.UnmapTextureImage(ctx, img, z);
			return false;
		}
		visfx_2d_begin(vctx);
		visfx_reg(vctx, VISFX_ROP, 0);
		/* all planes: the previous operation's mask stays otherwise */
		visfx_reg(vctx, VISFX_PMASK, 0xffffffff);
		/*
		 * legoSetupHardwareAccess(0x200000): host data positions are relative to the origin,
		 * which a 3D draw leaves at the window's bottom row (gl-min-draw.md)
		 */
		visfx_reg(vctx, VISFX_PIX_OFFSET, 0);
		visfx_reg(vctx, VISFX_ORIGIN3D, 0);
		visfx_reg(vctx, VISFX_CLIP_REC, 0);
		visfx_reg(vctx, VISFX_OP_MARK, 0);
		visfx_reg(vctx, VISFX_CMD, tf->cmd);
		visfx_reg(vctx, VISFX_BYTE_LANE_W, tf->lane);
		/* the level as 2D destination (inferred) */
		visfx_reg(vctx, VISFX_DST_BMAP, bo->bmap);
		visfx_out(vctx, VISFX_PKT(2, VISFX_CLIP_MIN));
		visfx_out(vctx, 0);
		visfx_out(vctx, VISFX_CLIP_TEXEL_MAX);
		visfx_reg(vctx, VISFX_HOST_START, (uint32_t)(ybase + y0) << 16 | (x0 + xs));
		for (y = y0; y < y0 + n; y++) {
			const GLubyte *s = map + (GLint)y * stride + xs * tf->cpp;

			for (x = 0; x < words; x++) {
				const unsigned nb = MIN2(4, w * tf->cpp - 4 * x);
				uint32_t v = 0;

				if (!(x % VISFX_TEX_BURST))
					visfx_out(vctx, VISFX_PKT(MIN2(VISFX_TEX_BURST, words - x),
								  VISFX_HOST_DATA));
				for (b = 0; b < nb; b++)
					v |= (uint32_t)s[4 * x + b] << (24 - 8 * b);
				visfx_out(vctx, v);
			}
			visfx_reg(vctx, VISFX_HOST_START, (uint32_t)(ybase + y + 1) << 16 | (x0 + xs));
		}
		visfx_reg(vctx, VISFX_BYTE_LANE_W, VISFX_LANE_DEFAULT);
	}
	ctx->Driver.UnmapTextureImage(ctx, img, z);
	return true;
}

/*
 * downloadTexels3D / kdsmTexelWriteRGBA3D (gl-tex3.md section 3): slices in pairs (z, z + 1),
 * texels interleaved (z, z + 1) along each row of 2 w words, a pair per band of max(32, h)
 * rows; the command word carries the pair's first slice; the last pair of an odd depth repeats
 */
static bool visfx_tex_upload_pair(struct visfx_context *vctx, struct gl_texture_image *img,
				  const struct visfx_bo *bo, unsigned z)
{
	struct gl_context *ctx = &vctx->ctx;
	const struct visfx_tex_fmt *tf = visfx_tex_fmt(visfx_tex_code(img->InternalFormat));
	const unsigned w = img->Width, h = img->Height, z1 = MIN2(z + 1, img->Depth - 1);
	const unsigned words = 2 * w, band = (z / 2) * MAX2(32, h);
	const unsigned row_dw = words + DIV_ROUND_UP(words, VISFX_TEX_BURST) + 2;
	const unsigned setup_dw = 11 * 2 + 3, end_dw = 2 * 2;
	unsigned rows, y, y0, x;
	GLubyte *m0, *m1;
	GLint st0, st1;

	if (tf->cpp != 4 || setup_dw + end_dw + row_dw > vctx->max_dw)
		return false;
	rows = (vctx->max_dw - setup_dw - end_dw) / row_dw;
	ctx->Driver.MapTextureImage(ctx, img, z, 0, 0, w, h, GL_MAP_READ_BIT, &m0, &st0);
	if (!m0)
		return false;
	m1 = m0;
	st1 = st0;
	if (z1 != z) {
		ctx->Driver.MapTextureImage(ctx, img, z1, 0, 0, w, h, GL_MAP_READ_BIT, &m1, &st1);
		if (!m1) {
			ctx->Driver.UnmapTextureImage(ctx, img, z);
			return false;
		}
	}
	for (y0 = 0; y0 < h; y0 += rows) {
		const unsigned n = MIN2(rows, h - y0);

		if (!visfx_cmd_space(vctx, setup_dw + end_dw + n * row_dw))
			break;
		visfx_2d_begin(vctx);
		visfx_reg(vctx, VISFX_ROP, 0);
		visfx_reg(vctx, VISFX_PMASK, 0xffffffff);
		visfx_reg(vctx, VISFX_PIX_OFFSET, 0);
		visfx_reg(vctx, VISFX_ORIGIN3D, 0);
		visfx_reg(vctx, VISFX_CLIP_REC, 0);
		visfx_reg(vctx, VISFX_OP_MARK, 0);
		visfx_reg(vctx, VISFX_CMD, tf->cmd);
		visfx_reg(vctx, VISFX_BYTE_LANE_W, tf->lane);
		visfx_reg(vctx, VISFX_DST_BMAP, bo->bmap);
		visfx_out(vctx, VISFX_PKT(2, VISFX_CLIP_MIN));
		visfx_out(vctx, 0);
		visfx_out(vctx, VISFX_CLIP_TEXEL_MAX);
		visfx_reg(vctx, VISFX_HOST_START, (uint32_t)(band + y0) << 16);
		visfx_reg(vctx, VISFX_CMD, tf->cmd | (z & 0x1f));
		for (y = y0; y < y0 + n; y++) {
			const uint32_t *s0 = (const uint32_t *)(m0 + (GLint)y * st0);
			const uint32_t *s1 = (const uint32_t *)(m1 + (GLint)y * st1);

			for (x = 0; x < words; x++) {
				const GLubyte *t = (const GLubyte *)(x & 1 ? &s1[x / 2] : &s0[x / 2]);

				if (!(x % VISFX_TEX_BURST))
					visfx_out(vctx, VISFX_PKT(MIN2(VISFX_TEX_BURST, words - x),
								  VISFX_HOST_DATA));
				visfx_out(vctx, (uint32_t)t[0] << 24 | (uint32_t)t[1] << 16 |
						(uint32_t)t[2] << 8 | t[3]);
			}
			visfx_reg(vctx, VISFX_HOST_START, (uint32_t)(band + y + 1) << 16);
		}
		visfx_reg(vctx, VISFX_CMD, tf->cmd);
		visfx_reg(vctx, VISFX_BYTE_LANE_W, VISFX_LANE_DEFAULT);
	}
	if (z1 != z)
		ctx->Driver.UnmapTextureImage(ctx, img, z1);
	ctx->Driver.UnmapTextureImage(ctx, img, z);
	return y0 >= h;
}

/* kdsmTexelWrite*: 30 word bursts to the host port, then the next row's start */
static bool visfx_tex_upload(struct visfx_context *vctx, struct gl_texture_image *img,
			     const struct visfx_bo *bo, struct visfx_tex_level *lv)
{
	unsigned z;

	/* 3D levels whole; 2D levels the written rectangle */
	if (img->Depth > 1 || lv->rx1 > img->Width || lv->ry1 > img->Height) {
		lv->rx0 = lv->ry0 = 0;
		lv->rx1 = img->Width;
		lv->ry1 = img->Height;
	}
	vctx->st_uploads++;
	vctx->st_up_dw += (uint64_t)(lv->rx1 - lv->rx0) * (lv->ry1 - lv->ry0) * img->Depth;

	if (bo->depth) {
		for (z = 0; z < img->Depth; z += 2)
			if (!visfx_tex_upload_pair(vctx, img, bo, z))
				return false;
		return true;
	}
	for (z = 0; z < img->Depth; z++)
		if (!visfx_tex_upload_slice(vctx, img, bo, z, 0, 0, lv))
			return false;
	return true;
}

/* CARD surfaces of the levels drawn, written where swrast's copy changed; false: software */
bool visfx_tex_prepare(struct visfx_context *vctx)
{
	struct gl_context *ctx = &vctx->ctx;
	struct gl_texture_object *t = visfx_tex_current(ctx);
	struct visfx_texture_object *vt = (struct visfx_texture_object *)t;
	unsigned i, k0, n, first;

	if (!t)
		return true;
	n = visfx_tex_levels(ctx, t, &first, &k0);
	for (i = 0; i < n; i++) {
		const unsigned level = first + i;
		struct gl_texture_image *img = t->Image[0][level];
		struct visfx_tex_level *lv = visfx_tex_level(vt, level);

		if (!img || !lv)
			return false;
		if (!lv->bo || lv->bo->width != img->Width || lv->bo->height != img->Height ||
		    lv->bo->depth != (t->Target == GL_TEXTURE_3D ? img->Depth : 0)) {
			const unsigned cpp = visfx_tex_fmt(visfx_tex_code(img->InternalFormat))->cpp;

			visfx_bo_reference(&lv->bo, NULL);
			lv->bo = t->Target == GL_TEXTURE_3D ?
				 visfx_bo_create_card3d(vctx->screen->fd, img->Width, img->Height,
							img->Depth, cpp) :
				 visfx_bo_create_card(vctx->screen->fd, VISFX_SURF_TEXTURE, img->Width,
						      img->Height, cpp);
			if (!lv->bo)
				return false;
			lv->dirty = false;
			visfx_lv_dirty(lv, 0, 0, img->Width, img->Height);
		}
		if (lv->dirty) {
			if (!visfx_tex_upload(vctx, img, lv->bo, lv))
				return false;
			vctx->tex_commit_needed = true;
		}
		lv->dirty = false;
	}
	return true;
}

/* 0xcb0008 texture fields: coordinates, min != mag, texgen enables of the card's coordinates */
uint32_t visfx_tex_poly_bits(struct gl_context *ctx)
{
	struct visfx_context *vctx = visfx_context(ctx);
	struct gl_texture_object *t = visfx_tex_current(ctx);
	const struct gl_sampler_object *samp;
	uint32_t v;
	unsigned j;

	if (!t)
		return 0;
	samp = _mesa_get_samplerobj(ctx, 0);
	v = VISFX_POLY_TEX_COORDS(t->Target == GL_TEXTURE_3D ? 3 : 2) | VISFX_POLY_TEXSTATE;
	if (ctx->Texture._TexMatEnabled & ENABLE_TEXMAT(0))
		v |= VISFX_POLY_TEXMAT;
	if (samp->Attrib.MinFilter != samp->Attrib.MagFilter)
		v |= VISFX_POLY_TEX_MINMAG;
	for (j = 0; j < 4; j++)
		if (vctx->texgen_hw & (1u << j))
			v |= VISFX_POLY_TEXGEN(j);
	return v;
}

unsigned visfx_tex_emit_dw(struct gl_context *ctx)
{
	struct gl_texture_object *t = visfx_tex_current(ctx);
	unsigned k0, first;

	return t ? 17 + 14 * 2 + 2 * visfx_tex_levels(ctx, t, &first, &k0) +
		   2 * 4 * util_bitcount(visfx_context(ctx)->texgen_hw) : 2;
}

/* the base level's dimensions, depth 0 for 1D / 2D as HP's texture object */
/* the level presented as level 0 (gl-tex-lod.md): 0xce5850 and the coordinate scale follow it */
static void visfx_tex_dims(struct gl_context *ctx, const struct gl_texture_object *t, unsigned *w,
			   unsigned *h, unsigned *d)
{
	unsigned first, k0;
	const struct gl_texture_image *img;

	visfx_tex_levels(ctx, t, &first, &k0);
	img = t->Image[0][first];

	*w = img->Width;
	*h = img->Height;
	*d = t->Target == GL_TEXTURE_3D ? img->Depth : 0;
}

/* ctx+0x158 of legoUpdateTextureState for the current texture (gl-min-draw.md section 7) */
uint32_t visfx_tex_frag_word(struct gl_context *ctx)
{
	static const uint8_t cpp_code[8] = { 3, 0, 1, 0, 2, 0, 0, 0 };
	struct gl_texture_object *t = visfx_tex_current(ctx);
	const struct gl_sampler_object *samp = _mesa_get_samplerobj(ctx, 0);
	const struct visfx_tex_fmt *tf;
	unsigned w, h, d;
	uint32_t v;

	if (!t || !(tf = visfx_tex_fmt(visfx_tex_obj_code(t))))
		return VISFX_FRAG_SRC_DEFAULT;
	visfx_tex_dims(ctx, t, &w, &h, &d);
	v = VISFX_TEXF_CPP(cpp_code[tf->cpp & 7]) |
	    VISFX_TEXF_LOG2(util_logbase2(w), util_logbase2(h), d ? util_logbase2(d) : 0);
	if (samp->Attrib.MinFilter == samp->Attrib.MagFilter)
		v |= VISFX_TEXF_LOG2MAX(util_logbase2(MAX3(w, h, MAX2(d, 1))));
	if (w >= 1024)
		v |= VISFX_TEXF_WIDE;
	return v;
}

/* eye planes (Mesa stores them times the inverse modelview of glTexGen) times the current one */
static void visfx_texgen_emit(struct visfx_context *vctx)
{
	struct gl_context *ctx = &vctx->ctx;
	const struct gl_fixedfunc_texture_unit *u = &ctx->Texture.FixedFuncUnit[0];
	const struct gl_texgen *gen[4] = { &u->GenS, &u->GenT, &u->GenR, &u->GenQ };
	const GLfloat *mv = ctx->ModelviewMatrixStack.Top->m;
	unsigned j, k, r;

	for (j = 0; j < 4; j++) {
		GLfloat p[4];

		if (!(vctx->texgen_hw & (1u << j)) || gen[j]->Mode == GL_SPHERE_MAP)
			continue;
		for (k = 0; k < 4; k++) {
			if (gen[j]->Mode == GL_EYE_LINEAR)
				for (p[k] = 0.0f, r = 0; r < 4; r++)
					p[k] += u->EyePlane[j][r] * mv[4 * k + r];
			else
				p[k] = u->ObjectPlane[j][k];
			visfx_state1(vctx, VISFX_GA_TEXGEN(j, k), visfx_fui(p[k]));
		}
	}
}

/*
 * Texture matrix (identity after Mesa's transform), texgen planes, parameters, env, level
 * table; fields HP keeps stay in our shadows (init values of legoInitTextureState open).
 */
void visfx_tex_emit(struct visfx_context *vctx, const GLfloat *texm)
{
	struct gl_context *ctx = &vctx->ctx;
	struct gl_texture_object *t = visfx_tex_current(ctx);
	struct visfx_texture_object *vt = (struct visfx_texture_object *)t;
	const struct gl_fixedfunc_texture_unit *u = &ctx->Texture.FixedFuncUnit[0];
	const struct gl_sampler_object *samp;
	const unsigned code = t ? visfx_tex_obj_code(t) : 0;
	const struct visfx_env_fields *env;
	uint32_t param, c[4];
	unsigned i, k0, n, first;
	int wr;

	/* bit 22, set by every HP texture update, taken as the texture enable (inferred) */
	if (!t) {
		if (vctx->tex_param & VISFX_TEXP_BIT22) {
			vctx->tex_param &= ~VISFX_TEXP_BIT22;
			visfx_state1(vctx, VISFX_TEX_PARAM, vctx->tex_param);
		}
		return;
	}
	samp = _mesa_get_samplerobj(ctx, 0);
	{
		uint32_t m[16];

		for (i = 0; i < 16; i++)
			m[i] = visfx_fui(texm[i]);
		visfx_state(vctx, VISFX_PKT(16, VISFX_GA_TEX_MATRIX), m, false);
	}
	visfx_texgen_emit(vctx);

	param = VISFX_TEXP_TARGET(t->Target == GL_TEXTURE_3D ? 2 : 1) | VISFX_TEXP_BIT22 |
		VISFX_TEXP_MIN(visfx_min_code(samp->Attrib.MinFilter)) |
		(samp->Attrib.MagFilter == GL_LINEAR ? VISFX_TEXP_MAG_LINEAR : 0) |
		VISFX_TEXP_FMT_HI(1) | VISFX_TEXP_WRAP_S(visfx_wrap_code(samp->Attrib.WrapS)) |
		VISFX_TEXP_WRAP_T(t->Target == GL_TEXTURE_1D ? 2 : visfx_wrap_code(samp->Attrib.WrapT));
	wr = visfx_wrap_code(samp->Attrib.WrapR);
	param |= wr >= 0 ? VISFX_TEXP_WRAP_R(wr) : vctx->tex_param & VISFX_TEXP_WRAP_R(7);
	vctx->tex_param = (vctx->tex_param & ~VISFX_TEXP_FIELDS) | param;
	/* bits 14..12: texel expansion class per format code (gl-min-draw.md section 9) */
	vctx->tex_param = (vctx->tex_param & ~VISFX_TEXP_FMT_LO_MASK) | VISFX_TEXP_FMT_LO(visfx_tex_class(code));
	visfx_state1(vctx, VISFX_TEX_PARAM, vctx->tex_param);

	env = visfx_env(u->EnvMode, code);
	vctx->tex_env = (vctx->tex_env & ~env->mask) | env->value;
	visfx_state1(vctx, VISFX_TEX_ENV, vctx->tex_env);
	for (i = 0; i < 4; i++)
		c[i] = (uint32_t)(CLAMP(u->EnvColor[i], 0.0f, 1.0f) * 255.0f);
	visfx_state1(vctx, VISFX_TEX_ENV_COLOR, c[3] << 24 | c[0] << 16 | c[1] << 8 | c[2]);
	visfx_state1(vctx, VISFX_TEX_BORDER, visfx_border_word(code, samp->Attrib.state.border_color.f));

	/* texture coordinate scale: dimensions over the largest (legoUpdateTextureState) */
	{
		unsigned w, h, d, k;
		GLfloat mx;

		visfx_tex_dims(ctx, t, &w, &h, &d);
		mx = MAX3(w, h, d);
		visfx_state1(vctx, VISFX_GA_TEX_SCALE, visfx_fui(w / mx));
		visfx_state1(vctx, VISFX_GA_TEX_SCALE + 4, visfx_fui(h / mx));
		visfx_state1(vctx, VISFX_GA_TEX_SCALE + 8, visfx_fui(d / mx));
		for (k = 0; k < 3; k++)
			visfx_state1(vctx, VISFX_GA_TEX_OFFSET + 4 * k, 0);
	}
	/* sent on every update as HP does: with an unchanged word the sampler kept stale texels */
	visfx_state(vctx, VISFX_PKT(1, VISFX_TEX_FRAG), &vctx->frag_src, true);
	n = visfx_tex_levels(ctx, t, &first, &k0);
	vctx->tex_levels = (vctx->tex_levels & ~VISFX_TEXL_COUNT_MASK) | VISFX_TEXL_COUNT(n);
	visfx_state1(vctx, VISFX_TEX_LEVELS, vctx->tex_levels);
	for (i = 0; i < n; i++)
		visfx_state1(vctx, VISFX_TEX_LEVEL(k0 - i), vt->lv[first + i].bo->bmap);
	/* the commit after a change of the texture, its levels or texels, or its enables */
	if (vctx->tex_commit_needed || vctx->tex_bound != t ||
	    vctx->tex_bound_bmap != vt->lv[first].bo->bmap) {
		visfx_reg(vctx, VISFX_TEX_COMMIT0, 0);
		visfx_reg(vctx, VISFX_TEX_COMMIT1, 1);
		vctx->tex_commit_needed = false;
		vctx->tex_bound = t;
		vctx->tex_bound_bmap = vt->lv[first].bo->bmap;
	}
}

/*
 * legoCopyTexels (gl-copytex.md): the read buffer bound as source, the level as destination,
 * one row per copy from the buffer's bottom row up; RGB levels only, the copied alpha byte of
 * colour buffers without alpha planes is unknown
 */
static bool visfx_copy_tex_hw(struct gl_context *ctx, GLuint dims, struct gl_texture_image *img,
			      GLint xoffset, GLint yoffset, struct gl_renderbuffer *rb, GLint x,
			      GLint y, GLsizei w, GLsizei h)
{
	struct visfx_context *vctx = visfx_context(ctx);
	struct visfx_renderbuffer *src = visfx_renderbuffer(rb);
	struct visfx_texture_object *vt = (struct visfx_texture_object *)img->TexObject;
	struct visfx_tex_level *lv;
	const unsigned dw = 10 * 2 + 3 + 6 * (unsigned)MAX2(h, 0);
	uint32_t d;
	GLint j, sh;

	if (!visfx_has(vctx, VISFX_F_COPYTEX) || dims > 2 || img->Face || !vt || !visfx_rb_card(src) ||
	    visfx_tex_code(img->InternalFormat) != VISFX_TEX_CODE_RGB || dw > vctx->max_dw)
		return false;
	lv = visfx_tex_level(vt, img->Level);
	if (!lv || !lv->bo || lv->dirty || lv->bo->depth || lv->bo->width != img->Width ||
	    lv->bo->height != img->Height)
		return false;
	if (w <= 0 || h <= 0)
		return true;
	sh = src->base.Base.Height;
	visfx_rb_make_real(vctx, src);
	visfx_rb_push(vctx, src);
	if (!visfx_cmd_space(vctx, dw))
		return false;
	visfx_2d_begin(vctx);
	d = lv->bo->bmap;
	visfx_reg(vctx, VISFX_OP_MARK, VISFX_OP_BEGIN);
	visfx_reg(vctx, VISFX_ROP, 0);
	/* inferred: legoSetupHardwareAccess(0x40000000) puts the argument in the command word */
	visfx_reg(vctx, VISFX_CMD, 0x40000000);
	visfx_reg(vctx, VISFX_SRC_FMT, src->bo->fmt << 24);
	visfx_reg(vctx, VISFX_SRC_BMAP, src->bo->bmap);
	visfx_reg(vctx, VISFX_REG_9211E8, 0);
	visfx_reg(vctx, VISFX_PMASK, 0xffffffff);
	visfx_out(vctx, VISFX_PKT(2, VISFX_CLIP_MIN));
	visfx_out(vctx, 0);
	visfx_out(vctx, VISFX_CLIP_OPEN_MAX);
	visfx_reg(vctx, VISFX_DST_BMAP, (d >> 2) & 7 ? d : d & ~3u);
	visfx_reg(vctx, VISFX_DST_DESC, d);
	for (j = 0; j < h; j++) {
		visfx_reg(vctx, VISFX_RECT_SRC, VISFX_XY(x, sh - 1 - (y + j)));
		visfx_reg(vctx, VISFX_RECT_SIZE, VISFX_XY(w, 1));
		visfx_reg(vctx, VISFX_RECT_DST_START, VISFX_XY(xoffset, yoffset + j));
	}
	visfx_reg(vctx, VISFX_OP_MARK, VISFX_OP_END);
	lv->card_newer = true;
	return true;
}

static void visfx_copy_tex_sub_image(struct gl_context *ctx, GLuint dims,
				     struct gl_texture_image *img, GLint xoffset, GLint yoffset,
				     GLint slice, struct gl_renderbuffer *rb, GLint x, GLint y,
				     GLsizei w, GLsizei h)
{
	visfx_prepare_render(visfx_context(ctx));
	if (!visfx_copy_tex_hw(ctx, dims, img, xoffset, yoffset, rb, x, y, w, h))
		_mesa_meta_CopyTexSubImage(ctx, dims, img, xoffset, yoffset, slice, rb, x, y, w, h);
}

void visfx_init_texture_funcs(struct dd_function_table *functions)
{
	functions->CopyTexSubImage = visfx_copy_tex_sub_image;
	functions->ChooseTextureFormat = visfx_choose_tex_format;
	functions->NewTextureObject = visfx_new_texture_object;
	functions->DeleteTexture = visfx_delete_texture;
	functions->MapTextureImage = visfx_map_teximage;
}
