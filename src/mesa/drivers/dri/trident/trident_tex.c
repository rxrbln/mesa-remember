// SPDX-License-Identifier: MIT
/*
 * Texture support of the Trident classic DRI driver.
 * Copyright 2026 René Rebe <rene@exactco.de>  (after the s3v driver)
 *
 * The engine samples 2^n x 2^m textures with their mipmaps from video
 * memory, the levels one after the other (0x2180 + 4i).  No register
 * selects an RGB texel format (SETUP-NOTES), texels are stored in the
 * render target's format.
 */
#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "main/formats.h"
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

#define TRIDENT_MAX_TEX_LOG2	10

/* Texels in the render target format of the context */
static mesa_format
tridentChooseTextureFormat(struct gl_context *ctx, GLenum target,
			   GLint internalFormat, GLenum format, GLenum type)
{
	return TRIDENT_CONTEXT(ctx)->cpp == 4 ? MESA_FORMAT_B8G8R8A8_UNORM :
						MESA_FORMAT_B5G6R5_UNORM;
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
	TRIDENT_CONTEXT(ctx)->NewGLState |= _NEW_TEXTURE;
	return _swrast_alloc_texture_image_buffer(ctx, texImage);
}

/* Copy the levels into video memory, one after the other, if they changed */
static GLboolean
tridentUploadTexture(tridentContextPtr tmesa, struct trident_texture_object *t,
		     GLuint levels)
{
	struct gl_context *ctx = &tmesa->glCtx;
	struct gl_texture_object *tObj = &t->base;
	const GLuint base = tObj->Attrib.BaseLevel;
	struct gl_texture_image *img = tObj->Image[0][base];
	const GLuint cpp = _mesa_get_format_bytes(img->TexFormat);
	uint64_t size = 0, off = 0;
	GLubyte *dst;
	GLuint i;

	if (t->bo && !t->dirty && t->levels == levels)
		return GL_TRUE;

	for (i = 0; i < levels; i++)
		size += (uint64_t)cpp * MAX2(img->Width >> i, 1) *
			MAX2(img->Height >> i, 1);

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
		const GLuint pitch = li->Width * cpp;
		GLubyte *src;
		GLint sstride;
		GLuint row;

		ctx->Driver.MapTextureImage(ctx, li, 0, 0, 0, li->Width,
					    li->Height, GL_MAP_READ_BIT, &src,
					    &sstride);
		if (!src)
			return GL_FALSE;
		for (row = 0; row < li->Height; row++)
			trident_copy_swapped(dst + off + row * pitch,
					     src + row * sstride, pitch, cpp);
		ctx->Driver.UnmapTextureImage(ctx, li, 0);
		off += (uint64_t)pitch * li->Height;
	}

	t->cpp = cpp;
	t->log2w = util_logbase2(img->Width);
	t->log2h = util_logbase2(img->Height);
	t->levels = levels;
	t->dirty = GL_FALSE;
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

/* Texture environment: returns the TRIDENT_CTX_* bits or ~0 for swrast */
static GLuint
trident_tex_env(GLenum mode, GLenum base_format)
{
	switch (mode) {
	case GL_REPLACE:
		return 0;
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
 * texture bits of the context packet, called with no triangles pending and
 * the blend and alpha test bits already in tmesa->ctx_flags.
 */
GLuint
tridentUpdateTextureState(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	struct gl_texture_object *tObj = ctx->Texture.Unit[0]._Current;
	const struct gl_sampler_object *samp;
	struct gl_texture_image *img;
	struct trident_texture_object *t;
	GLuint env, flags, levels = 1;
	GLboolean ok, clamp = GL_FALSE, mip;
	GLenum min;

	tmesa->CurrentTexObj = NULL;
	tmesa->tex_bo = NULL;
	tmesa->modulate_white = GL_FALSE;

	if (!ctx->Texture._EnabledCoordUnits) {
		FALLBACK(tmesa, TRIDENT_FALLBACK_TEXTURE, GL_FALSE);
		return 0;
	}

	t = tObj ? trident_tex_obj(tObj) : NULL;
	img = tObj ? tObj->Image[0][tObj->Attrib.BaseLevel] : NULL;
	samp = tObj ? _mesa_get_samplerobj(ctx, 0) : NULL;
	env = img ? trident_tex_env(ctx->Texture.FixedFuncUnit[0].EnvMode,
				    img->_BaseFormat) : ~0u;
	min = samp ? samp->Attrib.MinFilter : GL_NEAREST;
	mip = min != GL_NEAREST && min != GL_LINEAR;

	ok = ctx->Texture._EnabledCoordUnits == 0x1 && img &&
	     tObj->Target == GL_TEXTURE_2D && env != ~0u && !img->Border &&
	     util_is_power_of_two_nonzero(img->Width) &&
	     util_is_power_of_two_nonzero(img->Height) &&
	     util_logbase2(img->Width) <= TRIDENT_MAX_TEX_LOG2 &&
	     util_logbase2(img->Height) <= TRIDENT_MAX_TEX_LOG2 &&
	     tmesa->draw_rb && img->TexFormat == tmesa->draw_rb->base.Base.Format &&
	     trident_tex_clamp(samp, &clamp);

	/* the complete chain down to 1 x 1, else the base level only */
	if (ok && mip && tObj->_MipmapComplete)
		levels = MIN2(tObj->_MaxLevel - tObj->Attrib.BaseLevel + 1,
			      MAX2(util_logbase2(img->Width),
				   util_logbase2(img->Height)) + 1);
	ok = ok && tridentUploadTexture(tmesa, t, levels);

	FALLBACK(tmesa, TRIDENT_FALLBACK_TEXTURE, !ok);
	if (!ok)
		return 0;

	tmesa->CurrentTexObj = t;
	tmesa->tex_bo = t->bo;
	tmesa->tex_levels = levels;

	/* the combine shares its word with blending and alpha test: modulate
	 * then only works as replace, for white vertex colours */
	flags = env;
	if ((env & TRIDENT_CTX_MODULATE) &&
	    (tmesa->ctx_flags & (TRIDENT_CTX_BLEND | TRIDENT_CTX_ALPHA_TEST))) {
		flags &= ~TRIDENT_CTX_MODULATE;
		tmesa->modulate_white = GL_TRUE;
	}
	if (ctx->Hint.PerspectiveCorrection != GL_FASTEST || levels > 1)
		flags |= TRIDENT_CTX_PERSPECTIVE;
	if (levels > 1)
		flags |= TRIDENT_CTX_MIPMAP;
	if (min != GL_NEAREST && min != GL_NEAREST_MIPMAP_NEAREST)
		flags |= TRIDENT_CTX_BILINEAR;
	if (clamp)
		flags |= TRIDENT_CTX_CLAMP;
	return flags;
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
