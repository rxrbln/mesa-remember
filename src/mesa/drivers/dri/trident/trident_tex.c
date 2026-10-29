// SPDX-License-Identifier: MIT
/*
 * Texture support of the Trident classic DRI driver.
 * Copyright 2026 René Rebe <rene@exactco.de>  (after the s3v driver)
 *
 * The engine samples one 2^n x 2^m level from video memory.  RGB textures
 * carry no format selector in the vendor driver (3D-NOTES §2: control word
 * 0, descriptor without a format field), so texels are stored in the render
 * target's format.  Mipmapped textures sample their base level; the mip
 * chain registers (0x2180 + 4i) are not traced yet.
 */
#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "main/formats.h"
#include "main/mipmap.h"
#include "main/samplerobj.h"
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

/* Copy the base level into video memory if it changed */
static GLboolean
tridentUploadTexture(tridentContextPtr tmesa, struct trident_texture_object *t,
		     struct gl_texture_image *img)
{
	struct gl_context *ctx = &tmesa->glCtx;
	const GLuint cpp = _mesa_get_format_bytes(img->TexFormat);
	const GLuint pitch = img->Width * cpp;
	const uint64_t size = (uint64_t)pitch * img->Height;
	GLubyte *src, *dst;
	GLint sstride;
	GLuint row;

	if (t->bo && !t->dirty)
		return GL_TRUE;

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

	ctx->Driver.MapTextureImage(ctx, img, 0, 0, 0, img->Width, img->Height,
				    GL_MAP_READ_BIT, &src, &sstride);
	if (!src)
		return GL_FALSE;
	for (row = 0; row < img->Height; row++)
		trident_copy_swapped(dst + row * pitch, src + row * sstride,
				     pitch, cpp);
	ctx->Driver.UnmapTextureImage(ctx, img, 0);

	t->cpp = cpp;
	t->log2w = util_logbase2(img->Width);
	t->log2h = util_logbase2(img->Height);
	t->dirty = GL_FALSE;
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
 * texture bits of the context packet, called with no triangles pending.
 */
GLuint
tridentUpdateTextureState(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	struct gl_texture_object *tObj = ctx->Texture.Unit[0]._Current;
	struct gl_texture_image *img;
	struct trident_texture_object *t;
	GLuint env;
	GLboolean ok;

	tmesa->CurrentTexObj = NULL;
	tmesa->tex_bo = NULL;

	if (!ctx->Texture._EnabledCoordUnits) {
		FALLBACK(tmesa, TRIDENT_FALLBACK_TEXTURE, GL_FALSE);
		return 0;
	}

	t = tObj ? trident_tex_obj(tObj) : NULL;
	img = tObj ? tObj->Image[0][tObj->Attrib.BaseLevel] : NULL;
	env = img ? trident_tex_env(ctx->Texture.FixedFuncUnit[0].EnvMode,
				    img->_BaseFormat) : ~0u;

	ok = ctx->Texture._EnabledCoordUnits == 0x1 && img &&
	     tObj->Target == GL_TEXTURE_2D && env != ~0u && !img->Border &&
	     util_is_power_of_two_nonzero(img->Width) &&
	     util_is_power_of_two_nonzero(img->Height) &&
	     util_logbase2(img->Width) <= TRIDENT_MAX_TEX_LOG2 &&
	     util_logbase2(img->Height) <= TRIDENT_MAX_TEX_LOG2 &&
	     tmesa->draw_rb && img->TexFormat == tmesa->draw_rb->base.Base.Format &&
	     tridentUploadTexture(tmesa, t, img);

	FALLBACK(tmesa, TRIDENT_FALLBACK_TEXTURE, !ok);
	if (!ok)
		return 0;

	tmesa->CurrentTexObj = t;
	tmesa->tex_bo = t->bo;
	if (ctx->Hint.PerspectiveCorrection != GL_FASTEST)
		env |= TRIDENT_CTX_PERSPECTIVE;
	return env;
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
