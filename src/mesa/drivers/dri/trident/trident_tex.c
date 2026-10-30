// SPDX-License-Identifier: MIT
/*
 * Texture support of the Trident classic DRI driver.
 * Copyright 2026 René Rebe <rene@exactco.de>  (after the s3v driver)
 *
 * The engine samples 2^n x 2^m textures with their mipmaps from video
 * memory, the levels one after the other (0x2180 + 4i).  No register
 * selects a texel format (SETUP-NOTES), texels are stored in the render
 * target's format.  At 16 bpp textures with alpha are kept as 8888 and
 * converted on upload, the texels failing the alpha test (or below half
 * alpha when blended) written as a colour key the engine does not draw,
 * as the vendor driver converts 1555 and 4444 textures.  Textures below 16
 * texels are enlarged, like the vendor driver does.
 */
#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "main/formats.h"
#include "main/glformats.h"
#include "main/mipmap.h"
#include "main/samplerobj.h"
#include "main/texstate.h"
#include "main/teximage.h"
#include "main/texobj.h"
#include "swrast/swrast.h"
#include "util/u_math.h"
#include "util/u_memory.h"

#include "drm-uapi/trident_drm.h"
#include "trident_context.h"
#include "trident_ioctl.h"
#include "trident_swap.h"
#include "trident_tex.h"

#define TRIDENT_MIN_TEX_LOG2	4	/* of the larger side */

/* Texels in the render target format, with alpha 8888 for the key */
static mesa_format
tridentChooseTextureFormat(struct gl_context *ctx, GLenum target,
			   GLint internalFormat, GLenum format, GLenum type)
{
	const GLenum base = _mesa_base_tex_format(ctx, internalFormat);

	if (TRIDENT_CONTEXT(ctx)->cpp == 4 ||
	    (base > 0 && _mesa_base_format_has_channel(base, GL_TEXTURE_ALPHA_TYPE)))
		return MESA_FORMAT_B8G8R8A8_UNORM;
	return MESA_FORMAT_B5G6R5_UNORM;
}

static struct gl_texture_object *
tridentNewTextureObject(struct gl_context *ctx, GLuint name, GLenum target)
{
	struct trident_texture_object *t = CALLOC_STRUCT(trident_texture_object);

	if (!t)
		return NULL;
	_mesa_initialize_texture_object(ctx, &t->base, name, target);
	t->dirty = GL_TRUE;
	return &t->base;
}

static void
tridentDeleteTexture(struct gl_context *ctx, struct gl_texture_object *tObj)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	struct trident_texture_object *t = trident_tex_obj(tObj);

	FLUSH_BATCH(tmesa);
	if (tmesa->CurrentTexObj == t) {
		tmesa->CurrentTexObj = NULL;
		tmesa->tex_bo = NULL;
	}
	/* pending submissions hold their own reference */
	trident_bo_reference(&t->bo, NULL);
	_mesa_delete_texture_object(ctx, tObj);
}

/* Every write to a texture image goes through here */
static void
tridentMapTextureImage(struct gl_context *ctx,
		       struct gl_texture_image *texImage, GLuint slice,
		       GLuint x, GLuint y, GLuint w, GLuint h, GLbitfield mode,
		       GLubyte **map, GLint *stride)
{
	if (mode & GL_MAP_WRITE_BIT) {
		trident_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
		trident_tex_obj(texImage->TexObject)->scanned = GL_FALSE;
		TRIDENT_CONTEXT(ctx)->NewGLState |= _NEW_TEXTURE;
	}
	_swrast_map_teximage(ctx, texImage, slice, x, y, w, h, mode, map,
			     stride);
}

static GLboolean
tridentAllocTextureImageBuffer(struct gl_context *ctx,
			       struct gl_texture_image *texImage)
{
	trident_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
	trident_tex_obj(texImage->TexObject)->scanned = GL_FALSE;
	TRIDENT_CONTEXT(ctx)->NewGLState |= _NEW_TEXTURE;
	return _swrast_alloc_texture_image_buffer(ctx, texImage);
}

/* Alpha of the 8888 levels: all opaque, or all 0 / 1 */
static GLboolean
tridentScanAlpha(struct gl_context *ctx, struct trident_texture_object *t,
		 GLuint levels)
{
	struct gl_texture_object *tObj = &t->base;
	const GLuint base = t->first_level;
	GLboolean opaque = GL_TRUE, binary = GL_TRUE;
	GLuint i, x, y;

	if (t->scanned && t->scan_base == base &&
	    t->scan_levels == levels)
		return GL_TRUE;

	for (i = 0; i < levels; i++) {
		struct gl_texture_image *li = tObj->Image[0][base + i];
		GLubyte *src;
		GLint stride;

		ctx->Driver.MapTextureImage(ctx, li, 0, 0, 0, li->Width,
					    li->Height, GL_MAP_READ_BIT, &src,
					    &stride);
		if (!src)
			return GL_FALSE;
		for (y = 0; y < li->Height; y++) {
			const GLubyte *p = src + y * stride;

			/* B, G, R, A bytes */
			for (x = 0; x < li->Width; x++) {
				const GLubyte a = p[4 * x + 3];

				opaque &= a == 0xff;
				binary &= a == 0xff || a == 0;
			}
		}
		ctx->Driver.UnmapTextureImage(ctx, li, 0);
	}
	t->alpha_opaque = opaque;
	t->alpha_binary = binary;
	t->scan_base = base;
	t->scan_levels = levels;
	t->scanned = GL_TRUE;
	return GL_TRUE;
}

static GLboolean
trident_alpha_pass(GLenum func, GLfloat ref, GLfloat a)
{
	switch (func) {
	case GL_NEVER:
		return GL_FALSE;
	case GL_LESS:
		return a < ref;
	case GL_EQUAL:
		return a == ref;
	case GL_LEQUAL:
		return a <= ref;
	case GL_GREATER:
		return a > ref;
	case GL_NOTEQUAL:
		return a != ref;
	case GL_GEQUAL:
		return a >= ref;
	default:
		return GL_TRUE;
	}
}

/* Is a texel of this alpha drawn under the key request? */
static GLboolean
trident_key_pass(const struct trident_key_req *k, GLubyte a)
{
	return trident_alpha_pass(k->func, k->ref, a / 255.0f) &&
	       (!k->cut || a >= 0x80);
}

static GLuint
trident_pack565(const GLubyte *bgra)
{
	return ((bgra[2] * 31 + 127) / 255) << 11 |
	       ((bgra[1] * 63 + 127) / 255) << 5 |
	       ((bgra[0] * 31 + 127) / 255);
}

static GLboolean
trident_key_same(const struct trident_key_req *a, const struct trident_key_req *b)
{
	return a->on == b->on && (!a->on || (a->func == b->func &&
		a->ref == b->ref && a->cut == b->cut));
}

/*
 * The key: the colour of the first texel not drawn (the vendor's choice),
 * moved to a colour no drawn texel has.  Returns 1 with a key, 0 when
 * every texel is drawn, -1 when all colours are taken.
 */
static int
tridentChooseKey(struct gl_context *ctx, struct trident_texture_object *t,
		 GLuint levels, const struct trident_key_req *k, GLuint *key)
{
	struct gl_texture_object *tObj = &t->base;
	const GLuint base = t->first_level;
	const GLboolean alpha_only = tObj->Image[0][base]->_BaseFormat == GL_ALPHA;
	GLuint *used = calloc(65536 / 32, sizeof(GLuint));
	GLint first = -1;
	GLuint i, x, y, c;

	if (!used)
		return -1;
	for (i = 0; i < levels; i++) {
		struct gl_texture_image *li = tObj->Image[0][base + i];
		GLubyte *src;
		GLint stride;

		ctx->Driver.MapTextureImage(ctx, li, 0, 0, 0, li->Width,
					    li->Height, GL_MAP_READ_BIT, &src,
					    &stride);
		if (!src) {
			free(used);
			return -1;
		}
		for (y = 0; y < li->Height; y++) {
			const GLubyte *p = src + y * stride;

			for (x = 0; x < li->Width; x++, p += 4) {
				c = alpha_only ? 0xffff : trident_pack565(p);
				if (trident_key_pass(k, p[3]))
					used[c / 32] |= 1u << (c % 32);
				else if (first < 0)
					first = c;
			}
		}
		ctx->Driver.UnmapTextureImage(ctx, li, 0);
	}

	for (i = 0; first >= 0 && i < 65536; i++) {
		c = (first + i) & 0xffff;
		if (!(used[c / 32] & (1u << (c % 32)))) {
			*key = c;
			break;
		}
	}
	free(used);
	if (first < 0)
		return 0;
	return i < 65536 ? 1 : -1;
}

/*
 * Copy the levels into video memory, one after the other, if they or the
 * key request changed.  8888 levels at 16 bpp are converted to 565 with the
 * texels the key request rejects set to the key.
 */
static GLboolean
tridentUploadTexture(tridentContextPtr tmesa, struct trident_texture_object *t,
		     GLuint levels)
{
	struct gl_context *ctx = &tmesa->glCtx;
	struct gl_texture_object *tObj = &t->base;
	const GLuint base = t->first_level;
	struct gl_texture_image *img = tObj->Image[0][base];
	const GLuint scpp = _mesa_get_format_bytes(img->TexFormat);
	const GLuint cpp = tmesa->cpp;
	const GLboolean convert = scpp == 4 && cpp == 2;
	/* GL_ALPHA has no colour: white texels, the fragment colour passes */
	const GLboolean alpha_only = img->_BaseFormat == GL_ALPHA;
	const GLuint big = MAX2(util_logbase2(img->Width),
				util_logbase2(img->Height));
	/* small textures enlarged, as the vendor does: every level 2^scale
	 * times, the chain halving from the enlarged base (setup lod_shift) */
	const GLuint scale = big < TRIDENT_MIN_TEX_LOG2 ?
			     TRIDENT_MIN_TEX_LOG2 - big : 0;
	const GLuint ew0 = img->Width << scale, eh0 = img->Height << scale;
	struct trident_key_req k = tmesa->key_req;
	GLboolean keyed = GL_FALSE;
	uint64_t size = 0, off = 0;
	GLuint key = 0, i;
	GLubyte *dst;

	if (!convert)
		k.on = GL_FALSE;
	if (t->bo && !t->dirty && t->base_level == base &&
	    t->levels == levels && t->cpp == cpp &&
	    trident_key_same(&t->key_req, &k)) {
		tmesa->tex_levels = levels;
		return GL_TRUE;
	}

	if (k.on) {
		const int ret = tridentChooseKey(ctx, t, levels, &k, &key);

		if (ret < 0)
			return GL_FALSE;
		keyed = ret > 0;
	}

	for (i = 0; i < levels; i++)
		size = ALIGN(size, TRIDENT_TEX_LEVEL_ALIGN) +
		       (uint64_t)cpp * MAX2(ew0 >> i, 1) * MAX2(eh0 >> i, 1);

	/* the pending batch samples the old contents */
	if (!t->bo || t->bo->size < size ||
	    trident_cmdbuf_references(&tmesa->cmdbuf, t->bo)) {
		struct trident_bo *bo = trident_bo_create(&tmesa->screen->bom,
			ALIGN(size, 4096), TRIDENT_GEM_DOMAIN_VRAM);
		if (!bo)
			return GL_FALSE;
		trident_bo_reference(&t->bo, NULL);
		t->bo = bo;
	}

	dst = trident_bo_map(t->bo);
	if (!dst)
		return GL_FALSE;
	trident_bo_wait(t->bo, 0);

	for (i = 0; i < levels; i++) {
		struct gl_texture_image *li = tObj->Image[0][base + i];
		const GLuint w = MAX2(ew0 >> i, 1), h = MAX2(eh0 >> i, 1);
		const GLuint pitch = w * cpp;
		GLubyte *src;
		GLint sstride;
		GLuint row, x;

		ctx->Driver.MapTextureImage(ctx, li, 0, 0, 0, li->Width,
					    li->Height, GL_MAP_READ_BIT, &src,
					    &sstride);
		if (!src)
			return GL_FALSE;
		for (row = 0; row < h; row++) {
			const GLubyte *s = src + row * li->Height / h * sstride;
			GLubyte *d = dst + off + row * pitch;

			if (convert) {
				/* little endian texels for the engine */
				for (x = 0; x < w; x++) {
					const GLubyte *p = s + 4 * (x * li->Width / w);
					const GLuint c = keyed &&
						!trident_key_pass(&k, p[3]) ?
						key : alpha_only ? 0xffff :
						trident_pack565(p);

					d[2 * x] = c;
					d[2 * x + 1] = c >> 8;
				}
			} else if (w != li->Width) {
				for (x = 0; x < w; x++)
					trident_copy_swapped(d + x * cpp,
						s + x * li->Width / w * cpp, cpp, cpp);
			} else {
				trident_copy_swapped(d, s, w * cpp, cpp);
			}
			/* 8888: little endian B, G, R, A bytes */
			if (alpha_only && !convert)
				for (x = 0; x < w; x++)
					memset(d + x * 4, 0xff, 3);
		}
		ctx->Driver.UnmapTextureImage(ctx, li, 0);
		off = ALIGN(off + (uint64_t)pitch * h, TRIDENT_TEX_LEVEL_ALIGN);
	}
	/* the texels leave the write combining buffers before the buffer is
	 * moved or sampled */
	__sync_synchronize();

	t->cpp = cpp;
	t->log2w = util_logbase2(img->Width) + scale;
	t->log2h = util_logbase2(img->Height) + scale;
	t->scale = scale;
	t->base_level = base;
	t->levels = levels;
	t->key_req = k;
	t->keyed = keyed;
	t->key = key;
	t->dirty = GL_FALSE;
	tmesa->tex_levels = levels;
	return GL_TRUE;
}

/* GL_REPEAT or clamping on both axes, the engine has one address mode */
static GLboolean
trident_tex_clamp(const struct gl_sampler_object *samp, GLboolean *clamp)
{
	const GLenum s = samp->Attrib.WrapS, t = samp->Attrib.WrapT;
	const GLboolean cs = s == GL_CLAMP || s == GL_CLAMP_TO_EDGE;
	const GLboolean ct = t == GL_CLAMP || t == GL_CLAMP_TO_EDGE;

	if ((s != GL_REPEAT && !cs) || (t != GL_REPEAT && !ct) || cs != ct)
		return GL_FALSE;
	*clamp = cs;
	return GL_TRUE;
}

/*
 * The levels a state samples: GL clamps the LOD to [MIN_LOD, MAX_LOD], so
 * with mipmapping no level finer than base + MIN_LOD or coarser than
 * base + MAX_LOD is used.  The engine derives its LOD from the gradients
 * of the first level sent, so a chain starting later selects the same
 * levels; exact for integer clamps, the nearest level otherwise.
 */
static void
trident_lod_range(struct trident_texture_object *t,
		  const struct gl_sampler_object *samp, GLboolean mip,
		  GLuint *first, GLuint *last)
{
	const struct gl_texture_object *tObj = &t->base;
	const GLint base = tObj->Attrib.BaseLevel, max = tObj->_MaxLevel;
	GLint f = base, l = max;

	if (mip) {
		if (samp->Attrib.MinLod > 0.0f)
			f = base + (GLint)floorf(MIN2(samp->Attrib.MinLod, 1000.0f) +
						 0.5f);
		if (samp->Attrib.MaxLod < (GLfloat)(max - base))
			l = base + (GLint)floorf(MAX2(samp->Attrib.MaxLod, 0.0f) +
						 0.5f);
		f = MIN2(f, max);
		l = CLAMP(l, f, max);
	}
	*first = t->first_level = f;
	*last = l;
}

/* Texture environment: returns the TRIDENT_CTX_* bits or ~0 for swrast */
static GLuint
trident_tex_env(GLenum mode, GLenum base_format)
{
	switch (mode) {
	case GL_REPLACE:
		/* an alpha texture keeps the fragment colour: white texels */
		return base_format == GL_ALPHA ? TRIDENT_CTX_MODULATE : 0;
	case GL_MODULATE:
		return TRIDENT_CTX_MODULATE;
	case GL_DECAL:
		return base_format == GL_RGB ? 0 : ~0u;
	default:
		return ~0u;
	}
}

/*
 * Validate texture unit 0, the only one of the hardware.  Returns the
 * texture bits of the context packet and sets CurrentTexObj and tex_levels;
 * tridentUploadCurrentTexture() follows once the key request is known.
 */
GLuint
tridentUpdateTextureState(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	struct gl_texture_object *tObj = ctx->Texture.Unit[0]._Current;
	const struct gl_sampler_object *samp;
	struct gl_texture_image *img;
	struct trident_texture_object *t;
	GLuint env, flags, levels = 1, first = 0, last = 0;
	GLboolean ok, clamp = GL_FALSE, mip;
	GLenum min;

	tmesa->CurrentTexObj = NULL;
	tmesa->tex_bo = NULL;

	if (!ctx->Texture._EnabledCoordUnits) {
		FALLBACK(tmesa, TRIDENT_FALLBACK_TEXTURE, GL_FALSE);
		return 0;
	}

	t = tObj ? trident_tex_obj(tObj) : NULL;
	samp = tObj ? _mesa_get_samplerobj(ctx, 0) : NULL;
	min = samp ? samp->Attrib.MinFilter : GL_NEAREST;
	mip = min != GL_NEAREST && min != GL_LINEAR;
	if (t)
		trident_lod_range(t, samp, mip, &first, &last);
	img = t ? tObj->Image[0][first] : NULL;
	env = img ? trident_tex_env(ctx->Texture.FixedFuncUnit[0].EnvMode,
				    img->_BaseFormat) : ~0u;

	/* target format texels, or 8888 converted for 16 bpp */
	ok = ctx->Texture._EnabledCoordUnits == 0x1 && img &&
	     tObj->Target == GL_TEXTURE_2D && env != ~0u && !img->Border &&
	     util_is_power_of_two_nonzero(img->Width) &&
	     util_is_power_of_two_nonzero(img->Height) &&
	     util_logbase2(img->Width) <= TRIDENT_MAX_TEX_LOG2 &&
	     util_logbase2(img->Height) <= TRIDENT_MAX_TEX_LOG2 &&
	     tmesa->draw_rb &&
	     (img->TexFormat == tmesa->draw_rb->base.Base.Format ||
	      img->TexFormat == MESA_FORMAT_B8G8R8A8_UNORM) &&
	     trident_tex_clamp(samp, &clamp);

	/* the complete chain (at most the engine's 8 levels), else the base
	 * level only */
	if (ok && mip && tObj->_MipmapComplete)
		levels = MIN3(last - first + 1,
			      MAX2(util_logbase2(img->Width),
				   util_logbase2(img->Height)) + 1,
			      TRIDENT_MAX_TEX_LEVELS);
	/* one texel wide levels of taller textures read only their first row
	 * (tmp/texredef.c on the 9750): the chain ends at two texels wide */
	if (levels > 1 && img->Width < img->Height)
		levels = MIN2(levels, MAX2(util_logbase2(img->Width), 1));
	if (ok && img->TexFormat == MESA_FORMAT_B8G8R8A8_UNORM)
		ok = tridentScanAlpha(ctx, t, levels);
	else if (ok)
		t->alpha_opaque = t->alpha_binary = GL_TRUE;

	FALLBACK(tmesa, TRIDENT_FALLBACK_TEXTURE, !ok);
	if (!ok)
		return 0;

	tmesa->CurrentTexObj = t;
	tmesa->tex_levels = levels;

	flags = env;
	if (ctx->Hint.PerspectiveCorrection != GL_FASTEST || levels > 1)
		flags |= TRIDENT_CTX_PERSPECTIVE;
	if (levels > 1)
		flags |= TRIDENT_CTX_MIPMAP;
	if (min != GL_NEAREST && min != GL_NEAREST_MIPMAP_NEAREST)
		flags |= TRIDENT_CTX_BILINEAR;
	tmesa->min_linear = min == GL_LINEAR || min == GL_LINEAR_MIPMAP_NEAREST ||
			    min == GL_LINEAR_MIPMAP_LINEAR;
	tmesa->mag_linear = samp && samp->Attrib.MagFilter == GL_LINEAR;
	if (clamp)
		flags |= TRIDENT_CTX_CLAMP;
	return flags;
}

/* Video memory copy of CurrentTexObj for tmesa->key_req */
GLboolean
tridentUploadCurrentTexture(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	struct trident_texture_object *t = tmesa->CurrentTexObj;

	if (!tridentUploadTexture(tmesa, t, tmesa->tex_levels))
		return GL_FALSE;
	tmesa->tex_bo = t->bo;
	tmesa->tex_keyed = t->keyed;
	tmesa->tex_key = t->key;
	/* enlarged textures lose their mipmaps */
	if (t->levels == 1)
		tmesa->ctx_flags &= ~TRIDENT_CTX_MIPMAP;
	return GL_TRUE;
}

void
tridentInitTextureFuncs(struct dd_function_table *functions)
{
	functions->ChooseTextureFormat = tridentChooseTextureFormat;
	functions->NewTextureObject = tridentNewTextureObject;
	functions->DeleteTexture = tridentDeleteTexture;
	functions->MapTextureImage = tridentMapTextureImage;
	functions->AllocTextureImageBuffer = tridentAllocTextureImageBuffer;
	functions->GenerateMipmap = _mesa_generate_mipmap;
}
