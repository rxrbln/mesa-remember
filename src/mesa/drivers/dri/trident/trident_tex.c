// SPDX-License-Identifier: MIT
/*
 * Texture support for the Trident classic DRI driver.
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * Wires the RE'd HW texture path: upload the base-level image to a VRAM BO,
 * build the tr_texture descriptor from the §2 (3D-NOTES) object layout, and
 * bind it with tr_3d_tex().  The vertex texcoords go through 0x21CC (u,v) in
 * trident_tris.c.  Single-level 2D RGB565/ARGB8888 only; anything else (mip,
 * palette, projective, cube/3D, other formats) falls back to swrast.  The
 * format-descriptor low bits and the 16-bit texcoord scale are on-card tunes
 * (isolated here and in trident_cmd.c), per docs/trident-3d/3D-NOTES §2/§5.
 */
#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "main/formats.h"
#include "main/teximage.h"
#include "util/u_math.h"

#include "drm-uapi/trident_drm.h"
#include "trident_context.h"
#include "trident_tex.h"

/* HW-feedable texture formats -> (bpp bit for the 0x2128 control word) */
static int trident_tex_format_ok(mesa_format f)
{
	switch (f) {
	case MESA_FORMAT_B5G6R5_UNORM:
	case MESA_FORMAT_B5G5R5A1_UNORM:
	case MESA_FORMAT_B4G4R4A4_UNORM:
	case MESA_FORMAT_B8G8R8A8_UNORM:
		return 1;
	default:
		return 0;
	}
}

/*
 * Make the current texture of `unit` resident and build its bind descriptor.
 * Returns GL_FALSE when the texture cannot be expressed for the hardware, so
 * the caller drops that draw to swrast.
 */
GLboolean trident_update_texture(struct gl_context *ctx, GLuint unit)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	struct gl_texture_object *to = ctx->Texture.Unit[unit]._Current;
	struct trident_texture_object *tObj;
	struct gl_texture_image *img;
	mesa_format fmt;
	GLuint w, h, cpp, pitch, size, row;
	GLubyte *src, *dst;
	GLint sstride;

	if (!to || to->Target != GL_TEXTURE_2D)
		return GL_FALSE;
	tObj = trident_tex_obj(to);

	img = to->Image[0][to->Attrib.BaseLevel];
	if (!img || to->Attrib.BaseLevel != to->_MaxLevel)	/* single level */
		return GL_FALSE;

	fmt = img->TexFormat;
	if (!trident_tex_format_ok(fmt))
		return GL_FALSE;

	w = img->Width;
	h = img->Height;
	cpp = _mesa_get_format_bytes(fmt);
	pitch = w * cpp;
	size = pitch * h;
	if (!size)
		return GL_FALSE;

	if (!tObj->bo || tObj->totalSize < size) {
		struct trident_bo *bo = trident_bo_create(&tmesa->screen->bom,
			ALIGN(size, 4096), TRIDENT_GEM_DOMAIN_VRAM);
		if (!bo)
			return GL_FALSE;
		trident_bo_reference(&tObj->bo, bo);
		trident_bo_unref(bo);
		tObj->totalSize = ALIGN(size, 4096);
	}

	/* upload the texels (map Mesa's image, copy rows into the VRAM BO) */
	dst = trident_bo_map(tObj->bo);
	if (!dst)
		return GL_FALSE;
	ctx->Driver.MapTextureImage(ctx, img, 0, 0, 0, w, h, GL_MAP_READ_BIT,
				    &src, &sstride);
	for (row = 0; row < h; row++)
		memcpy(dst + row * pitch, src + row * sstride, pitch);
	ctx->Driver.UnmapTextureImage(ctx, img, 0);

	tObj->pitch = pitch;
	tObj->widthLog2 = util_logbase2(w);
	tObj->heightLog2 = util_logbase2(h);

	/* descriptor (3D-NOTES §2.1-2.3; fmt-low-bits and dims packing = tune) */
	tObj->hwdesc.base = (uint32_t)tObj->bo->gpu_addr;
	tObj->hwdesc.control = (cpp == 2 ? 0x400u : 0x800u) | 0x1000u;
	tObj->hwdesc.dims = (((MAX2(w, h) - 1) & 0xffffu) << 16);
	tObj->hwdesc.format_desc = 0xD0000000u |
		(((w - 1) & 0xffffu) << 8) | (tObj->widthLog2 & 0xff);
	return GL_TRUE;
}

void tridentInitTextureFuncs(struct dd_function_table *functions)
{
	/* texel storage stays the Mesa default (main memory); we upload to VRAM
	 * lazily at bind in trident_update_texture().
	 */
	(void)functions;
}
