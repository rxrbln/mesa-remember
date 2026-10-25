/*
 * Copyright 1998-2003 VIA Technologies, Inc. All Rights Reserved.
 * Copyright 2001-2003 S3 Graphics, Inc. All Rights Reserved.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sub license,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
 * VIA, S3 GRAPHICS, AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */


/**
 * \file savagetex.c
 * Texture state, tiled texture layout and upload into buffer objects.
 */

#include <stdlib.h>
#include <string.h>

#include "main/context.h"
#include "main/macros.h"
#include "main/mipmap.h"
#include "main/samplerobj.h"
#include "main/texformat.h"
#include "main/texobj.h"
#include "main/teximage.h"
#include "main/colormac.h"
#include "main/enums.h"
#include "swrast/swrast.h"
#include "util/u_memory.h"

#include "savagecontext.h"
#include "savagetex.h"
#include "savagetris.h"
#include "savageioctl.h"
#include "savage_bci.h"
#include "savage_swap.h"

#define TILE_INDEX_DXT1 0
#define TILE_INDEX_8    1
#define TILE_INDEX_16   2
#define TILE_INDEX_DXTn 3
#define TILE_INDEX_32   4

/* The Savage4 LOD grows faster than log2 of the scale factor: at 1:1 it
 * is about 0.2 low at level 1 and 0.5 high at level 4 (measured with
 * tools/savage-gl-probe.c), within the GL scale factor approximation of at
 * most one level.  A bias of -0.125 (S4.4) selects levels 1 to 4 exactly.
 */
#define SAVAGE4_LOD_OFFSET (-2)

/* Tile info for S3TC formats counts in 4x4 blocks instead of texels.
 * In DXT1 each block is encoded in 64 bits. In DXT3 and 5 each block is
 * encoded in 128 bits. */

/* Size 1, 2 and 4 images are packed into the last subtile. Each image
 * is repeated to fill a 4x4 pixel area. The figure below shows the
 * layout of those 4x4 pixel areas in the 8x8 subtile.
 *
 *    4 2
 *    x 1
 *
 * Yuck! 8-bit texture formats use 4x8 subtiles. See below.
 */
static const savageTileInfo tileInfo_pro[5] = {
    {16, 16, 16, 8, 1, 2, {0x18, 0x10}}, /* DXT1 */
    {64, 32, 16, 4, 4, 8, {0x30, 0x20}}, /* 8-bit */
    {64, 16,  8, 2, 8, 8, {0x48, 0x08}}, /* 16-bit */
    {16,  8, 16, 4, 1, 2, {0x30, 0x20}}, /* DXT3, DXT5 */
    {32, 16,  4, 2, 8, 8, {0x90, 0x10}}, /* 32-bit */
};

/* Size 1, 2 and 4 images are packed into the last two subtiles. Each
 * image is repeated to fill a 4x4 pixel area. The figures below show
 * the layout of those 4x4 pixel areas in the two 4x8 subtiles.
 *
 * second last subtile: 4   last subtile: 2
 *                      x                 1
 */
static const savageTileInfo tileInfo_s3d_s4[5] = {
    {16, 16, 16, 8, 1, 2, {0x18, 0x10}}, /* DXT1 */
    {64, 32, 16, 4, 4, 8, {0x30, 0x20}}, /* 8-bit */
    {64, 16, 16, 2, 4, 8, {0x60, 0x40}}, /* 16-bit */
    {16,  8, 16, 4, 1, 2, {0x30, 0x20}}, /* DXT3, DXT5 */
    {32, 16,  8, 2, 4, 8, {0xc0, 0x80}}, /* 32-bit */
};

/** \brief Template for subtile uploads.
 * \param h   height in pixels
 * \param w   width in bytes
 */
#define SUBTILE_FUNC(w,h)					\
static inline GLubyte *savageUploadSubtile_##w##x##h		\
(GLubyte *dest, GLubyte *src, GLuint srcStride)			\
{								\
    GLuint y;							\
    for (y = 0; y < h; ++y) {					\
	memcpy (dest, src, w);					\
	src += srcStride;					\
	dest += w;						\
    }								\
    return dest;						\
}

SUBTILE_FUNC(2, 8) /* 4 bits per pixel, 4 pixels wide */
SUBTILE_FUNC(4, 8)
SUBTILE_FUNC(8, 8)
SUBTILE_FUNC(16, 8)
SUBTILE_FUNC(32, 8) /* 4 bytes per pixel, 8 pixels wide */

SUBTILE_FUNC(8, 2) /* DXT1 */
SUBTILE_FUNC(16, 2) /* DXT3 and DXT5 */

/** \brief Upload a complete tile from src (srcStride) to dest
 *
 * \param tileInfo     Pointer to tiling information
 * \param wInSub       Width of source/dest image in subtiles
 * \param hInSub       Height of source/dest image in subtiles
 * \param bpp          Bytes per pixel
 * \param src          Pointer to source data
 * \param srcStride    Byte stride of rows in the source data
 * \param dest         Pointer to destination
 *
 * Writes linearly to the destination memory in order to exploit write
 * combining.
 *
 * For a complete tile wInSub and hInSub are set to the same values as
 * in tileInfo. If the source image is smaller than a whole tile in
 * one or both dimensions then they are set to the values of the
 * source image. This only works as long as the source image is bigger
 * than 8x8 pixels.
 */
static void savageUploadTile (const savageTileInfo *tileInfo,
			      GLuint wInSub, GLuint hInSub, GLuint bpp,
			      GLubyte *src, GLuint srcStride, GLubyte *dest) {
    GLuint subStride = tileInfo->subWidth * bpp;
    GLubyte *srcSRow = src, *srcSTile = src;
    GLubyte *(*subtileFunc) (GLubyte *, GLubyte *, GLuint);
    GLuint sx, sy;
    switch (subStride) {
    case  2: subtileFunc = savageUploadSubtile_2x8; break;
    case  4: subtileFunc = savageUploadSubtile_4x8; break;
    case  8: subtileFunc = tileInfo->subHeight == 8 ?
		 savageUploadSubtile_8x8 : savageUploadSubtile_8x2; break;
    case 16: subtileFunc = tileInfo->subHeight == 8 ?
		 savageUploadSubtile_16x8 : savageUploadSubtile_16x2; break;
    case 32: subtileFunc = savageUploadSubtile_32x8; break;
    default: unreachable("bad subtile width");
    }
    for (sy = 0; sy < hInSub; ++sy) {
	srcSTile = srcSRow;
	for (sx = 0; sx < wInSub; ++sx) {
	    src = srcSTile;
	    dest = subtileFunc (dest, src, srcStride);
	    srcSTile += subStride;
	}
	srcSRow += srcStride * tileInfo->subHeight;
    }
}

/** \brief Upload a image that is smaller than 8 pixels in either dimension.
 *
 * \param tileInfo    Pointer to tiling information
 * \param width       Width of the image
 * \param height      Height of the image
 * \param bpp         Bytes per pixel
 * \param src         Pointer to source data
 * \param dest        Pointer to destination
 *
 * This function handles all the special cases that need to be taken
 * care off. The caller may need to call this function multiple times
 * with the destination offset in different ways since small texture
 * images must be repeated in order to fill a whole tile (or 4x4 for
 * the last 3 levels).
 *
 * FIXME: Repeating inside this function would be more efficient.
 */
static void savageUploadTiny (const savageTileInfo *tileInfo,
			      GLuint pixWidth, GLuint pixHeight,
			      GLuint width, GLuint height, GLuint bpp,
			      GLubyte *src, GLubyte *dest) {
    GLuint size = MAX2(pixWidth, pixHeight);

    if (width > tileInfo->subWidth) { /* assert: height <= subtile height */
	GLuint wInSub = width / tileInfo->subWidth;
	GLuint srcStride = width * bpp;
	GLuint subStride = tileInfo->subWidth * bpp;
	GLuint subSkip = (tileInfo->subHeight - height) * subStride;
	GLubyte *srcSTile = src;
	GLuint sx, y;
	for (sx = 0; sx < wInSub; ++sx) {
	    src = srcSTile;
	    for (y = 0; y < height; ++y) {
		memcpy (dest, src, subStride);
		src += srcStride;
		dest += subStride;
	    }
	    dest += subSkip;
	    srcSTile += subStride;
	}
    } else if (size > 4) { /* a tile or less wide, except the last 3 levels */
	GLuint srcStride = width * bpp;
	GLuint subStride = tileInfo->subWidth * bpp;
	/* if the subtile width is 4 we have to skip every other subtile */
	GLuint subSkip = tileInfo->subWidth <= 4 ?
	    subStride * tileInfo->subHeight : 0;
	GLuint skipRemainder = tileInfo->subHeight - 1;
	GLuint y;
	for (y = 0; y < height; ++y) {
	    memcpy (dest, src, srcStride);
	    src += srcStride;
	    dest += subStride;
	    if ((y & skipRemainder) == skipRemainder)
		dest += subSkip;
	}
    } else { /* the last 3 mipmap levels */
	GLuint offset = (size <= 2 ? tileInfo->tinyOffset[size-1] : 0);
	GLuint subStride = tileInfo->subWidth * bpp;
	GLuint y;
	dest += offset;
	for (y = 0; y < height; ++y) {
	    memcpy (dest, src, bpp*width);
	    src += width * bpp;
	    dest += subStride;
	}
    }
}

/** \brief Upload an image from a packed copy of mesa's image.
 */
static void savageUploadTexLevel( savageContextPtr imesa, savageTexObjPtr t,
				  int level, GLubyte *data, GLubyte *map )
{
    const struct gl_texture_image *image = t->base.Image[0][level];
    const savageTileInfo *tileInfo = t->tileInfo;
    GLuint pixWidth = image->Width, pixHeight = image->Height;
    GLuint bpp = t->texelBytes;
    GLuint width, height;
    GLubyte *base = map + t->offsets[level - t->firstLevel];

    if (t->hwFormat == TFT_S3TC4A4Bit || t->hwFormat == TFT_S3TC4CA4Bit ||
	t->hwFormat == TFT_S3TC4Bit) {
	width = (pixWidth+3) / 4;
	height = (pixHeight+3) / 4;
    } else {
	width = pixWidth;
	height = pixHeight;
    }

    if (pixWidth >= 8 && pixHeight >= 8) {
	if (width >= tileInfo->width && height >= tileInfo->height) {
	    GLuint wInTiles = width / tileInfo->width;
	    GLuint hInTiles = height / tileInfo->height;
	    GLubyte *srcTRow = data, *src;
	    GLubyte *dest = base;
	    GLuint x, y;
	    for (y = 0; y < hInTiles; ++y) {
		src = srcTRow;
		for (x = 0; x < wInTiles; ++x) {
		    savageUploadTile (tileInfo,
				      tileInfo->wInSub, tileInfo->hInSub,
				      bpp, src, width * bpp, dest);
		    src += tileInfo->width * bpp;
		    dest += 2048; /* tile size is always 2k */
		}
		srcTRow += width * tileInfo->height * bpp;
	    }
	} else if (width >= tileInfo->width) {
	    GLuint wInTiles = width / tileInfo->width;
	    GLubyte *src = data;
	    GLubyte *dest = base;
	    GLuint tileStride = tileInfo->width * bpp * height;
	    GLuint x;
	    /* Savage3D-based chips seem so use a constant tile stride
	     * of 2048 for vertically incomplete tiles, but only if
	     * the color depth is 32bpp. Nobody said this was supposed
	     * to be logical!
	     */
	    if (bpp == 4 && imesa->isS3D)
		tileStride = 2048;
	    for (x = 0; x < wInTiles; ++x) {
		savageUploadTile (tileInfo,
				  tileInfo->wInSub,
				  height / tileInfo->subHeight,
				  bpp, src, width * bpp, dest);
		src += tileInfo->width * bpp;
		dest += tileStride;
	    }
	} else {
	    savageUploadTile (tileInfo, width / tileInfo->subWidth,
			      height / tileInfo->subHeight, bpp,
			      data, width * bpp, base);
	}
    } else {
	GLuint minHeight, minWidth, hRepeat, vRepeat, x, y;
	if (t->hwFormat == TFT_S3TC4A4Bit || t->hwFormat == TFT_S3TC4CA4Bit ||
	    t->hwFormat == TFT_S3TC4Bit)
	    minWidth = minHeight = 1;
	else
	    minWidth = minHeight = 4;
	if (width > minWidth || height > minHeight) {
	    minWidth = tileInfo->subWidth;
	    minHeight = tileInfo->subHeight;
	}
	hRepeat = width  >= minWidth  ? 1 : minWidth  / width;
	vRepeat = height >= minHeight ? 1 : minHeight / height;
	for (y = 0; y < vRepeat; ++y) {
	    GLuint offset = y * tileInfo->subWidth*height * bpp;
	    for (x = 0; x < hRepeat; ++x) {
		savageUploadTiny (tileInfo, pixWidth, pixHeight,
				  width, height, bpp, data, base + offset);
		offset += width * bpp;
	    }
	}
    }
}

/** \brief Compute the destination size of a texture image
 */
static GLuint savageTexImageSize (GLuint width, GLuint height, GLuint bpp) {
    /* full subtiles */
    if (width >= 8 && height >= 8)
	return width * height * bpp;
    /* special case for the last three mipmap levels: the hardware computes
     * the offset internally */
    else if (width <= 4 && height <= 4)
	return 0;
    /* partially filled sub tiles waste memory
     * on Savage3D and Savage4 with subtile width 4 every other subtile is
     * skipped if width < 8 so we can assume a uniform subtile width of 8 */
    else if (width >= 8)
	return width * 8 * bpp;
    else if (height >= 8)
	return 8 * height * bpp;
    else
	return 64 * bpp;
}

/** \brief Compute the destination size of a compressed texture image
 */
static GLuint savageCompressedTexImageSize (GLuint width, GLuint height,
					    GLuint bpp) {
    width = (width+3) / 4;
    height = (height+3) / 4;
    /* full subtiles */
    if (width >= 2 && height >= 2)
	return width * height * bpp;
    /* special case for the last three mipmap levels: the hardware computes
     * the offset internally */
    else if (width <= 1 && height <= 1)
	return 0;
    /* partially filled sub tiles waste memory
     * on Savage3D and Savage4 with subtile width 4 every other subtile is
     * skipped if width < 8 so we can assume a uniform subtile width of 8 */
    else if (width >= 2)
	return width * 2 * bpp;
    else if (height >= 2)
	return 2 * height * bpp;
    else
	return 4 * bpp;
}

static mesa_format
savageChooseTextureFormat( struct gl_context *ctx, GLenum target,
			   GLint internalFormat, GLenum format, GLenum type )
{
   savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
   const GLboolean do32bpt =
       ( imesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_32 );
   const GLboolean force16bpt =
       ( imesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_FORCE_16 );
   const GLboolean isSavage4 = !imesa->isS3D;
   (void) format;

   switch ( internalFormat ) {
   case 4:
   case GL_RGBA:
   case GL_COMPRESSED_RGBA:
      switch ( type ) {
      case GL_UNSIGNED_INT_10_10_10_2:
      case GL_UNSIGNED_INT_2_10_10_10_REV:
	 return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G5R5A1_UNORM;
      case GL_UNSIGNED_SHORT_4_4_4_4:
      case GL_UNSIGNED_SHORT_4_4_4_4_REV:
	 return MESA_FORMAT_B4G4R4A4_UNORM;
      case GL_UNSIGNED_SHORT_5_5_5_1:
      case GL_UNSIGNED_SHORT_1_5_5_5_REV:
	 return MESA_FORMAT_B5G5R5A1_UNORM;
      default:
         return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;
      }

   case 3:
   case GL_RGB:
   case GL_COMPRESSED_RGB:
      switch ( type ) {
      case GL_UNSIGNED_SHORT_4_4_4_4:
      case GL_UNSIGNED_SHORT_4_4_4_4_REV:
	 return MESA_FORMAT_B4G4R4A4_UNORM;
      case GL_UNSIGNED_SHORT_5_5_5_1:
      case GL_UNSIGNED_SHORT_1_5_5_5_REV:
	 return MESA_FORMAT_B5G5R5A1_UNORM;
      case GL_UNSIGNED_SHORT_5_6_5:
      case GL_UNSIGNED_SHORT_5_6_5_REV:
	 return MESA_FORMAT_B5G6R5_UNORM;
      default:
         return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G6R5_UNORM;
      }

   case GL_RGBA8:
   case GL_RGBA12:
   case GL_RGBA16:
      return !force16bpt ?
	  MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;

   case GL_RGB10_A2:
      return !force16bpt ?
	  MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G5R5A1_UNORM;

   case GL_RGBA4:
   case GL_RGBA2:
      return MESA_FORMAT_B4G4R4A4_UNORM;

   case GL_RGB5_A1:
      return MESA_FORMAT_B5G5R5A1_UNORM;

   case GL_RGB8:
   case GL_RGB10:
   case GL_RGB12:
   case GL_RGB16:
      return !force16bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G6R5_UNORM;

   case GL_RGB5:
   case GL_RGB4:
   case GL_R3_G3_B2:
      return MESA_FORMAT_B5G6R5_UNORM;

   case GL_ALPHA:
   case GL_COMPRESSED_ALPHA:
      if (isSavage4)
         return MESA_FORMAT_A_UNORM8;
      else if (do32bpt)
         return MESA_FORMAT_B8G8R8A8_UNORM;
      else
         return MESA_FORMAT_B4G4R4A4_UNORM;
   case GL_ALPHA4:
      if (isSavage4)
         return MESA_FORMAT_A_UNORM8;
      else
         return MESA_FORMAT_B4G4R4A4_UNORM;
   case GL_ALPHA8:
   case GL_ALPHA12:
   case GL_ALPHA16:
      if (isSavage4)
         return MESA_FORMAT_A_UNORM8;
      else if (force16bpt)
         return MESA_FORMAT_B4G4R4A4_UNORM;
      else
         return MESA_FORMAT_B8G8R8A8_UNORM;
   case 1:
   case GL_LUMINANCE:
   case GL_COMPRESSED_LUMINANCE:
      /* no alpha, but use argb1555 in 16bit case to get pure grey values */
      return isSavage4 ? MESA_FORMAT_L_UNORM8 : (
	 do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G5R5A1_UNORM);
   case GL_LUMINANCE4:
      return isSavage4 ? MESA_FORMAT_L_UNORM8 : MESA_FORMAT_B5G5R5A1_UNORM;
   case GL_LUMINANCE8:
   case GL_LUMINANCE12:
   case GL_LUMINANCE16:
      return isSavage4 ? MESA_FORMAT_L_UNORM8 : (
	 !force16bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G5R5A1_UNORM);

   case 2:
   case GL_LUMINANCE_ALPHA:
   case GL_COMPRESSED_LUMINANCE_ALPHA:
      /* Savage4 has a al44 texture format. But it's not supported by Mesa. */
      return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;
   case GL_LUMINANCE4_ALPHA4:
   case GL_LUMINANCE6_ALPHA2:
      return MESA_FORMAT_B4G4R4A4_UNORM;
   case GL_LUMINANCE8_ALPHA8:
   case GL_LUMINANCE12_ALPHA4:
   case GL_LUMINANCE12_ALPHA12:
   case GL_LUMINANCE16_ALPHA16:
      return !force16bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;
   case GL_INTENSITY:
   case GL_COMPRESSED_INTENSITY:
      return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;
   case GL_INTENSITY4:
      return MESA_FORMAT_B4G4R4A4_UNORM;
   case GL_INTENSITY8:
   case GL_INTENSITY12:
   case GL_INTENSITY16:
      return !force16bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;

   case GL_RGB_S3TC:
   case GL_RGB4_S3TC:
   case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
      return MESA_FORMAT_RGB_DXT1;
   case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
      return MESA_FORMAT_RGBA_DXT1;

   case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
      return MESA_FORMAT_RGBA_DXT3;

   case GL_RGBA_S3TC:
   case GL_RGBA4_S3TC:
      if (!isSavage4)
	 /* Not the best choice but Savage3D/MX/IX don't support DXT3 or DXT5. */
	 return MESA_FORMAT_RGBA_DXT1;
      /* fall through */
   case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
      return MESA_FORMAT_RGBA_DXT5;

   default:
      return _mesa_choose_tex_format( ctx, target, internalFormat,
				      format, type );
   }
}

static GLboolean savageIsMipmapFilter( GLenum filter )
{
   return filter != GL_NEAREST && filter != GL_LINEAR;
}

/* There are no LOD clamp registers: integer LOD clamps select the stored
 * levels, the hardware computes the LOD relative to the first one.
 */
GLboolean savageTexLevels( const struct gl_texture_object *tObj,
			   const struct gl_sampler_object *samp,
			   GLint *first, GLint *last )
{
   GLint firstLevel = tObj->Attrib.BaseLevel, lastLevel = firstLevel;

   if (!tObj->Image[0][firstLevel])
      return GL_FALSE;

   if (savageIsMipmapFilter(samp->Attrib.MinFilter)) {
      const GLfloat minLod = samp->Attrib.MinLod, maxLod = samp->Attrib.MaxLod;

      /* Fractional clamps inside the mipmap chain need software */
      if ((minLod > 0.0f && minLod != floorf(minLod)) ||
	  (maxLod < (GLfloat) (tObj->_MaxLevel - firstLevel) &&
	   maxLod >= 0.0f && maxLod != floorf(maxLod)))
	 return GL_FALSE;

      firstLevel += MAX2((GLint) samp->Attrib.MinLod, 0);
      firstLevel = MIN2(firstLevel, tObj->Attrib.MaxLevel);
      if (!tObj->Image[0][firstLevel])
	 firstLevel = tObj->Attrib.BaseLevel;
      lastLevel = tObj->Attrib.BaseLevel + (GLint) (samp->Attrib.MaxLod + 0.5f);
      lastLevel = MIN2(lastLevel, tObj->Attrib.MaxLevel);
      lastLevel = MIN2(lastLevel, firstLevel +
		       tObj->Image[0][firstLevel]->MaxNumLevels - 1);
      lastLevel = MAX2(lastLevel, firstLevel);
   }

   *first = firstLevel;
   *last = lastLevel;
   return GL_TRUE;
}

/* Wrap modes the hardware can not express */
static GLboolean savageWrapOK( savageContextPtr imesa, GLenum wrap )
{
   switch (wrap) {
   case GL_REPEAT:
   case GL_CLAMP:
   case GL_CLAMP_TO_EDGE:
      return GL_TRUE;
   case GL_MIRRORED_REPEAT:
      return !imesa->isS3D;
   default:
      return GL_FALSE;
   }
}

/**
 * Lay out the mipmap levels of a texture in the tiled hardware format and
 * make sure its buffer object is current.  A buffer object still in use by
 * the GPU is replaced instead of waiting for it.  Returns GL_FALSE if the
 * texture needs software rendering.
 */
GLboolean savageSetupTexture( savageContextPtr imesa,
			      struct gl_texture_object *tObj,
			      const struct gl_sampler_object *samp )
{
   struct gl_context *ctx = &imesa->glCtx;
   savageTexObjPtr t = savage_tex_obj(tObj);
   const struct gl_texture_image *image;
   GLuint offset, size, textureFormat, tileIndex, texelBytes;
   GLuint i, l, wl, hl, levels;
   GLint firstLevel, lastLevel, numLevels;
   uint64_t bound = 0;
   GLubyte *map;

   if (tObj->Target != GL_TEXTURE_1D && tObj->Target != GL_TEXTURE_2D)
      return GL_FALSE;

   if (!savageWrapOK(imesa, samp->Attrib.WrapS) ||
       !savageWrapOK(imesa, samp->Attrib.WrapT))
      return GL_FALSE;

   if (!savageTexLevels(tObj, samp, &firstLevel, &lastLevel))
      return GL_FALSE;

   image = tObj->Image[0][firstLevel];
   if (!image || image->Border || !image->Width || !image->Height ||
       image->WidthLog2 > SAVAGE_TEX_MAX_LOG2 ||
       image->HeightLog2 > SAVAGE_TEX_MAX_LOG2)
      return GL_FALSE;

   switch (image->TexFormat) {
   case MESA_FORMAT_B8G8R8A8_UNORM:
      textureFormat = TFT_ARGB8888;
      texelBytes = tileIndex = 4;
      break;
   case MESA_FORMAT_B5G5R5A1_UNORM:
      textureFormat = TFT_ARGB1555;
      texelBytes = tileIndex = 2;
      break;
   case MESA_FORMAT_B4G4R4A4_UNORM:
      textureFormat = TFT_ARGB4444;
      texelBytes = tileIndex = 2;
      break;
   case MESA_FORMAT_B5G6R5_UNORM:
      textureFormat = TFT_RGB565;
      texelBytes = tileIndex = 2;
      break;
   case MESA_FORMAT_L_UNORM8:
      textureFormat = TFT_L8;
      texelBytes = tileIndex = 1;
      break;
   case MESA_FORMAT_I_UNORM8:
      textureFormat = TFT_I8;
      texelBytes = tileIndex = 1;
      break;
   case MESA_FORMAT_A_UNORM8:
      textureFormat = TFT_A8;
      texelBytes = tileIndex = 1;
      break;
   case MESA_FORMAT_RGB_DXT1:
   case MESA_FORMAT_RGBA_DXT1:
      textureFormat = TFT_S3TC4Bit;
      tileIndex = TILE_INDEX_DXT1;
      texelBytes = 8;
      break;
   case MESA_FORMAT_RGBA_DXT3:
      textureFormat =  TFT_S3TC4A4Bit;
      tileIndex = TILE_INDEX_DXTn;
      texelBytes = 16;
      break;
   case MESA_FORMAT_RGBA_DXT5:
      textureFormat = TFT_S3TC4CA4Bit;
      tileIndex = TILE_INDEX_DXTn;
      texelBytes = 16;
      break;
   default:
      return GL_FALSE;
   }

   /* Savage3D supports only the first 8 texture formats */
   if (imesa->isS3D && textureFormat > TFT_Pal8Bit4444)
      return GL_FALSE;

   if (t->hwFormat != textureFormat)
      t->dirty = GL_TRUE;
   t->hwFormat = textureFormat;
   t->texelBytes = texelBytes;

   /* Select tiling format depending on the chipset and texture format */
   if (imesa->savageScreen->family <= SAVAGE_FAMILY_SAVAGE4)
       t->tileInfo = &tileInfo_s3d_s4[tileIndex];
   else
       t->tileInfo = &tileInfo_pro[tileIndex];

   numLevels = MIN2(lastLevel - firstLevel + 1, SAVAGE_TEX_MAXLEVELS);

   /* The hardware computes the level offsets from the base level size */
   offset = 0;
   size = 1;
   for ( i = 0 ; i < (GLuint) numLevels ; i++ ) {
      const struct gl_texture_image *img = tObj->Image[0][firstLevel + i];

      if (!img || img->TexFormat != image->TexFormat)
	 break;

      t->offsets[i] = offset;
      if (t->texelBytes >= 8)
	 size = savageCompressedTexImageSize (img->Width, img->Height,
					      t->texelBytes);
      else
	 size = savageTexImageSize (img->Width, img->Height,
				    t->texelBytes);
      offset += size;
   }
   numLevels = i;

   /* The Savage3D has no maximum level, it samples the whole chain */
   if (imesa->isS3D && savageIsMipmapFilter(samp->Attrib.MinFilter) &&
       (GLuint) numLevels < MAX2(image->WidthLog2, image->HeightLog2) + 1)
      return GL_FALSE;

   /* the last three mipmap levels don't add to the offset. They are packed
    * into 64 pixels. */
   if (size == 0)
       offset += (t->texelBytes >= 8 ? 4 : 64) * t->texelBytes;
   offset = ALIGN(offset, 2048);

   /* The kernel checks the whole mip map chain the texture registers may
    * describe with mipmapping enabled, the base level without, the same
    * image also serves unit 1 for GL_BLEND
    */
   wl = image->WidthLog2;
   hl = image->HeightLog2;
   levels = savageIsMipmapFilter(samp->Attrib.MinFilter) ?
	    MAX2(wl, hl) + 1 : 1;
   for (l = 0; l < levels; l++)
      bound += SAVAGE_TEX_LEVEL_BOUND(textureFormat,
				      MAX2(1u, (1u << wl) >> l),
				      MAX2(1u, (1u << hl) >> l));
   offset = MAX2(offset, (GLuint) bound);

   if (t->firstLevel != firstLevel ||
       t->lastLevel != firstLevel + numLevels - 1 ||
       t->totalSize != offset)
      t->dirty = GL_TRUE;
   t->firstLevel = firstLevel;
   t->lastLevel = firstLevel + numLevels - 1;
   t->totalSize = offset;

   if (t->bo && !t->dirty && t->bo->size >= t->totalSize)
      return GL_TRUE;

   if (!t->bo || t->bo->size < t->totalSize ||
       savage_cmdbuf_references(&imesa->cmdbuf, t->bo) ||
       savage_bo_busy(t->bo)) {
      struct savage_bo *bo = savage_bo_create(&imesa->savageScreen->bom,
					      ALIGN(t->totalSize, 4096),
					      SAVAGE_GEM_DOMAIN_VRAM);
      if (!bo)
	 return GL_FALSE;

      savage_bo_reference(&t->bo, NULL);
      t->bo = bo;
   }

   map = savage_bo_map(t->bo);
   if (!map)
      return GL_FALSE;

   if (SAVAGE_DEBUG & DEBUG_VERBOSE_TEX)
      fprintf(stderr, "%s: %d levels, %u bytes\n", __func__, numLevels,
	      t->totalSize);

   for (i = 0; i < (GLuint) numLevels; i++) {
      struct gl_texture_image *img = tObj->Image[0][firstLevel + i];
      const GLuint rowBytes = _mesa_format_row_stride(img->TexFormat,
						      img->Width);
      const GLuint rows = t->texelBytes >= 8 ? (img->Height + 3) / 4 :
					       img->Height;
      const unsigned elem = savage_format_elem_size(img->TexFormat);
      const unsigned swap = imesa->savageScreen->aperture_swap;
      GLubyte *src, *tmp = NULL;
      GLint srcStride;
      GLuint row;

      ctx->Driver.MapTextureImage(ctx, img, 0, 0, 0, img->Width, img->Height,
				  GL_MAP_READ_BIT, &src, &srcStride);
      if (!src)
	 continue;

      /* The tile upload takes packed rows in the byte order of the GPU */
      if (srcStride != (GLint) rowBytes || savage_swap_needed(elem, swap)) {
	 tmp = malloc((size_t) rowBytes * rows);
	 if (!tmp) {
	    ctx->Driver.UnmapTextureImage(ctx, img, 0);
	    return GL_FALSE;
	 }
	 for (row = 0; row < rows; row++)
	    savage_copy_swapped(tmp + (size_t) row * rowBytes,
				src + (size_t) row * srcStride,
				rowBytes, elem, swap);
	 src = tmp;
      }

      savageUploadTexLevel(imesa, t, firstLevel + i, src, map);

      free(tmp);
      ctx->Driver.UnmapTextureImage(ctx, img, 0);
   }

   t->dirty = GL_FALSE;
   return GL_TRUE;
}

/* Buffer object of the image fetched by a texture unit */
struct savage_bo *savageTexUnitBO( savageContextPtr imesa, GLuint unit )
{
   if (unit == 0)
      return imesa->CurrentTexObj[0] ? imesa->CurrentTexObj[0]->bo : NULL;
   if (imesa->isS3D)
      return NULL;
   if (imesa->bTexEn1)
      return imesa->CurrentTexObj[0] ? imesa->CurrentTexObj[0]->bo : NULL;
   return imesa->CurrentTexObj[1] ? imesa->CurrentTexObj[1]->bo : NULL;
}

static void
savage4_set_wrap_mode( savageContextPtr imesa, unsigned unit,
		      GLenum s_mode, GLenum t_mode )
{
    switch( s_mode ) {
    case GL_REPEAT:
	imesa->regs.s4.texCtrl[ unit ].ni.uMode = TAM_Wrap;
	break;
    case GL_CLAMP:
    case GL_CLAMP_TO_EDGE:
	imesa->regs.s4.texCtrl[ unit ].ni.uMode = TAM_Clamp;
	break;
    case GL_MIRRORED_REPEAT:
	imesa->regs.s4.texCtrl[ unit ].ni.uMode = TAM_Mirror;
	break;
    }

    switch( t_mode ) {
    case GL_REPEAT:
	imesa->regs.s4.texCtrl[ unit ].ni.vMode = TAM_Wrap;
	break;
    case GL_CLAMP:
    case GL_CLAMP_TO_EDGE:
	imesa->regs.s4.texCtrl[ unit ].ni.vMode = TAM_Clamp;
	break;
    case GL_MIRRORED_REPEAT:
	imesa->regs.s4.texCtrl[ unit ].ni.vMode = TAM_Mirror;
	break;
    }
}


/**
 * Sets the hardware bits for the specified GL texture filter modes.
 * 
 * \todo
 * Does the Savage4 have the ability to select the magnification filter?
 */
static void
savage4_set_filter_mode( savageContextPtr imesa, unsigned unit,
			 GLenum minFilter, GLenum magFilter )
{
    (void) magFilter;

    switch (minFilter) {
    case GL_NEAREST:
	imesa->regs.s4.texCtrl[ unit ].ni.filterMode   = TFM_Point;
	imesa->regs.s4.texCtrl[ unit ].ni.mipmapEnable = GL_FALSE;
	break;

    case GL_LINEAR:
	imesa->regs.s4.texCtrl[ unit ].ni.filterMode   = TFM_Bilin;
	imesa->regs.s4.texCtrl[ unit ].ni.mipmapEnable = GL_FALSE;
	break;

    case GL_NEAREST_MIPMAP_NEAREST:
	imesa->regs.s4.texCtrl[ unit ].ni.filterMode   = TFM_Point;
	imesa->regs.s4.texCtrl[ unit ].ni.mipmapEnable = GL_TRUE;
	break;

    case GL_LINEAR_MIPMAP_NEAREST:
	imesa->regs.s4.texCtrl[ unit ].ni.filterMode   = TFM_Bilin;
	imesa->regs.s4.texCtrl[ unit ].ni.mipmapEnable = GL_TRUE;
	break;

    case GL_NEAREST_MIPMAP_LINEAR:
    case GL_LINEAR_MIPMAP_LINEAR:
	imesa->regs.s4.texCtrl[ unit ].ni.filterMode   = TFM_Trilin;
	imesa->regs.s4.texCtrl[ unit ].ni.mipmapEnable = GL_TRUE;
	break;
    }
}


static void savageUpdateTex0State_s4( struct gl_context *ctx )
{
   savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
   struct gl_texture_object	*tObj;
   struct gl_texture_image *image;
   const struct gl_sampler_object *samp;
   savageTexObjPtr t;
   GLuint format;
   GLfloat lodBias;

   /* disable */
   imesa->regs.s4.texDescr.ni.tex0En = GL_FALSE;
   imesa->regs.s4.texBlendCtrl[0].ui = TBC_NoTexMap;
   imesa->regs.s4.texCtrl[0].ui = 0x20f040;
   tObj = ctx->Texture.Unit[0]._Current;
   if (!tObj)
      return;

   samp = _mesa_get_samplerobj(ctx, 0);
   if (!savageSetupTexture(imesa, tObj, samp)) {
      FALLBACK (ctx, SAVAGE_FALLBACK_TEXTURE, GL_TRUE);
      return;
   }
   t = savage_tex_obj(tObj);
   imesa->CurrentTexObj[0] = t;

   format = tObj->Image[0][t->firstLevel]->_BaseFormat;

   /* GL_BLEND copies the descriptor into unit 1 */
   image = tObj->Image[0][t->firstLevel];
   imesa->regs.s4.texDescr.ni.tex0Width  = image->WidthLog2;
   imesa->regs.s4.texDescr.ni.tex0Height = image->HeightLog2;
   imesa->regs.s4.texDescr.ni.tex0Fmt = t->hwFormat;

   switch (ctx->Texture.FixedFuncUnit[0].EnvMode) {
   case GL_REPLACE:
      imesa->regs.s4.texCtrl[0].ni.clrArg1Invert = GL_FALSE;
      switch(format)
      {
          case GL_LUMINANCE:
          case GL_RGB:
               imesa->regs.s4.texBlendCtrl[0].ui = TBC_Decal;
               break;

          case GL_LUMINANCE_ALPHA:
          case GL_RGBA:
          case GL_INTENSITY:
               imesa->regs.s4.texBlendCtrl[0].ui = TBC_Copy;
               break;

          case GL_ALPHA:
               imesa->regs.s4.texBlendCtrl[0].ui = TBC_CopyAlpha;
               break;
      }
      break;

    case GL_DECAL:
        imesa->regs.s4.texCtrl[0].ni.clrArg1Invert = GL_FALSE;
        switch (format)
        {
            case GL_RGB:
            case GL_LUMINANCE:
                imesa->regs.s4.texBlendCtrl[0].ui = TBC_Decal;
                break;

            case GL_RGBA:
            case GL_INTENSITY:
            case GL_LUMINANCE_ALPHA:
                imesa->regs.s4.texBlendCtrl[0].ui = TBC_DecalAlpha;
                break;

            /*
             GL_LUMINANCE, GL_LUMINANCE_ALPHA, GL_ALPHA, GL_INTENSITY
             are undefined with GL_DECAL
            */

            case GL_ALPHA:
                imesa->regs.s4.texBlendCtrl[0].ui = TBC_CopyAlpha;
                break;
        }
        break;

    case GL_MODULATE:
        imesa->regs.s4.texCtrl[0].ni.clrArg1Invert = GL_FALSE;
        imesa->regs.s4.texBlendCtrl[0].ui = TBC_ModulAlpha;
        break;

    case GL_BLEND:
	/* GL_BLEND needs the second unit for the image */
	if (format != GL_ALPHA && ctx->Texture.Unit[1]._Current) {
	    imesa->regs.s4.texBlendCtrl[0].ui = TBC_NoTexMap;
	    imesa->CurrentTexObj[0] = NULL;
	    FALLBACK (ctx, SAVAGE_FALLBACK_TEXTURE, GL_TRUE);
	    return;
	}
	{
	    const GLfloat *fc = ctx->Texture.FixedFuncUnit[0].EnvColor;
	    GLubyte c[4];
	    int i;

	    for (i = 0; i < 4; i++)
		CLAMPED_FLOAT_TO_UBYTE(c[i], fc[i]);
	    imesa->texEnvColor = SAVAGEPACKCOLOR8888(c[0], c[1], c[2], c[3]);
	}
	imesa->regs.s4.texBlendColor.ui = imesa->texEnvColor;

        switch (format)
        {
            case GL_ALPHA:
                imesa->regs.s4.texBlendCtrl[0].ui = TBC_ModulAlpha;
                imesa->regs.s4.texCtrl[0].ni.clrArg1Invert = GL_FALSE;
                break;

            case GL_LUMINANCE:
            case GL_RGB:
                imesa->regs.s4.texBlendCtrl[0].ui = TBC_Blend0;
                imesa->regs.s4.texDescr.ni.tex1En = GL_TRUE;
                imesa->regs.s4.texDescr.ni.texBLoopEn = GL_TRUE;
                imesa->regs.s4.texDescr.ni.tex1Width  =
		    imesa->regs.s4.texDescr.ni.tex0Width;
                imesa->regs.s4.texDescr.ni.tex1Height =
		    imesa->regs.s4.texDescr.ni.tex0Height;
                imesa->regs.s4.texDescr.ni.tex1Fmt =
		    imesa->regs.s4.texDescr.ni.tex0Fmt;

		imesa->regs.s4.texAddr[1].ui = imesa->regs.s4.texAddr[0].ui;
		imesa->regs.s4.texBlendCtrl[1].ui = TBC_Blend1;

                imesa->regs.s4.texCtrl[0].ni.clrArg1Invert = GL_TRUE;
                imesa->bTexEn1 = GL_TRUE;
                break;

            case GL_LUMINANCE_ALPHA:
            case GL_RGBA:
                imesa->regs.s4.texBlendCtrl[0].ui = TBC_BlendAlpha0;
                imesa->regs.s4.texDescr.ni.tex1En = GL_TRUE;
                imesa->regs.s4.texDescr.ni.texBLoopEn = GL_TRUE;
                imesa->regs.s4.texDescr.ni.tex1Width  =
		    imesa->regs.s4.texDescr.ni.tex0Width;
                imesa->regs.s4.texDescr.ni.tex1Height =
		    imesa->regs.s4.texDescr.ni.tex0Height;
                imesa->regs.s4.texDescr.ni.tex1Fmt =
		    imesa->regs.s4.texDescr.ni.tex0Fmt;

		imesa->regs.s4.texAddr[1].ui = imesa->regs.s4.texAddr[0].ui;
		imesa->regs.s4.texBlendCtrl[1].ui = TBC_BlendAlpha1;

                imesa->regs.s4.texCtrl[0].ni.clrArg1Invert = GL_TRUE;
                imesa->bTexEn1 = GL_TRUE;
                break;

            case GL_INTENSITY:
                imesa->regs.s4.texBlendCtrl[0].ui = TBC_BlendInt0;
                imesa->regs.s4.texDescr.ni.tex1En = GL_TRUE;
                imesa->regs.s4.texDescr.ni.texBLoopEn = GL_TRUE;
                imesa->regs.s4.texDescr.ni.tex1Width  =
		    imesa->regs.s4.texDescr.ni.tex0Width;
                imesa->regs.s4.texDescr.ni.tex1Height =
		    imesa->regs.s4.texDescr.ni.tex0Height;
                imesa->regs.s4.texDescr.ni.tex1Fmt =
		    imesa->regs.s4.texDescr.ni.tex0Fmt;

		imesa->regs.s4.texAddr[1].ui = imesa->regs.s4.texAddr[0].ui;
		imesa->regs.s4.texBlendCtrl[1].ui = TBC_BlendInt1;

                imesa->regs.s4.texCtrl[0].ni.clrArg1Invert = GL_TRUE;
                imesa->regs.s4.texCtrl[0].ni.alphaArg1Invert = GL_TRUE;
                imesa->bTexEn1 = GL_TRUE;
                break;
        }
        break;

    case GL_ADD:
        imesa->regs.s4.texCtrl[0].ni.clrArg1Invert = GL_FALSE;
        switch (format)
        {
            case GL_ALPHA:
                imesa->regs.s4.texBlendCtrl[0].ui = TBC_ModulAlpha;
		break;

            case GL_LUMINANCE:
            case GL_RGB:
		imesa->regs.s4.texBlendCtrl[0].ui = TBC_Add;
		break;

            case GL_LUMINANCE_ALPHA:
            case GL_RGBA:
		imesa->regs.s4.texBlendCtrl[0].ui = TBC_Add;
		break;

            case GL_INTENSITY:
		imesa->regs.s4.texBlendCtrl[0].ui = TBC_AddAlpha;
		break;
	}
        break;

   default:
      /* GL_COMBINE and friends */
      imesa->regs.s4.texBlendCtrl[0].ui = TBC_NoTexMap;
      imesa->CurrentTexObj[0] = NULL;
      FALLBACK (ctx, SAVAGE_FALLBACK_TEXTURE, GL_TRUE);
      return;
   }

    savage4_set_wrap_mode( imesa, 0, samp->Attrib.WrapS, samp->Attrib.WrapT );
    savage4_set_filter_mode( imesa, 0, samp->Attrib.MinFilter, samp->Attrib.MagFilter );

    /* The offset applies with a zero bias too, a bias that cancels it
     * must not stick */
    lodBias = ctx->Texture.Unit[0].LodBias + samp->Attrib.LodBias;
    {
	int bias = (int)(lodBias * 16.0) +
	    SAVAGE4_LOD_OFFSET;
	if (bias < -256)
	    bias = -256;
	else if (bias > 255)
	    bias = 255;
	imesa->regs.s4.texCtrl[0].ni.dBias = bias & 0x1ff;
    }

    imesa->regs.s4.texDescr.ni.tex0En = GL_TRUE;
    imesa->regs.s4.texCtrl[0].ni.dMax = t->lastLevel - t->firstLevel;

    /* Unit 1 samples the same image for GL_BLEND */
    if (imesa->bTexEn1) {
	savageRegTexCtrl_s4 *c1 = &imesa->regs.s4.texCtrl[1];
	const savageRegTexCtrl_s4 *c0 = &imesa->regs.s4.texCtrl[0];

	c1->ui = 0x20f040;
	c1->ni.filterMode = c0->ni.filterMode;
	c1->ni.mipmapEnable = c0->ni.mipmapEnable;
	c1->ni.dBias = c0->ni.dBias;
	c1->ni.dMax = c0->ni.dMax;
	c1->ni.uMode = c0->ni.uMode;
	c1->ni.vMode = c0->ni.vMode;
    }

    if (imesa->regs.s4.texDescr.ni.tex1En)
        imesa->regs.s4.texDescr.ni.texBLoopEn = GL_TRUE;
    
    return;
}
static void savageUpdateTex1State_s4( struct gl_context *ctx )
{
   savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
   struct gl_texture_object	*tObj;
   struct gl_texture_image *image;
   const struct gl_sampler_object *samp;
   savageTexObjPtr t;
   GLuint format;
   GLfloat lodBias;

   /* unit 1 holds the image of unit 0 for GL_BLEND */
   if(imesa->bTexEn1)
       return;

   imesa->regs.s4.texDescr.ni.tex1En = GL_FALSE;
   imesa->regs.s4.texBlendCtrl[1].ui = TBC_NoTexMap1;
   imesa->regs.s4.texCtrl[1].ui = 0x20f040;
   imesa->regs.s4.texDescr.ni.texBLoopEn = GL_FALSE;
   tObj = ctx->Texture.Unit[1]._Current;
   if (!tObj)
      return;

   samp = _mesa_get_samplerobj(ctx, 1);

   /* One texture in both units needs the same stored levels */
   if (imesa->CurrentTexObj[0] && tObj == &imesa->CurrentTexObj[0]->base) {
      GLint first, last;

      if (!savageTexLevels(tObj, samp, &first, &last) ||
	  first != imesa->CurrentTexObj[0]->firstLevel ||
	  last != imesa->CurrentTexObj[0]->lastLevel) {
	 FALLBACK (ctx, SAVAGE_FALLBACK_TEXTURE, GL_TRUE);
	 return;
      }
   }

   if (!savageSetupTexture(imesa, tObj, samp)) {
      FALLBACK (ctx, SAVAGE_FALLBACK_TEXTURE, GL_TRUE);
      return;
   }
   t = savage_tex_obj(tObj);
   imesa->CurrentTexObj[1] = t;

   format = tObj->Image[0][t->firstLevel]->_BaseFormat;

   switch (ctx->Texture.FixedFuncUnit[1].EnvMode) {
   case GL_REPLACE:
        imesa->regs.s4.texCtrl[1].ni.clrArg1Invert = GL_FALSE;
        switch (format)
        {
            case GL_LUMINANCE:
            case GL_RGB:
                imesa->regs.s4.texBlendCtrl[1].ui = TBC_Decal;
                break;

            case GL_LUMINANCE_ALPHA:
            case GL_INTENSITY:
            case GL_RGBA:
                imesa->regs.s4.texBlendCtrl[1].ui = TBC_Copy;
                break;

            case GL_ALPHA:
                imesa->regs.s4.texBlendCtrl[1].ui = TBC_CopyAlpha1;
                break;
        }
      break;
   case GL_MODULATE:
       imesa->regs.s4.texCtrl[1].ni.clrArg1Invert = GL_FALSE;
       imesa->regs.s4.texBlendCtrl[1].ui = TBC_ModulAlpha1;
       break;

    case GL_ADD:
        imesa->regs.s4.texCtrl[1].ni.clrArg1Invert = GL_FALSE;
        switch (format)
        {
            case GL_ALPHA:
                imesa->regs.s4.texBlendCtrl[1].ui = TBC_ModulAlpha1;
		break;

            case GL_LUMINANCE:
            case GL_RGB:
		imesa->regs.s4.texBlendCtrl[1].ui = TBC_Add1;
		break;

            case GL_LUMINANCE_ALPHA:
            case GL_RGBA:
		imesa->regs.s4.texBlendCtrl[1].ui = TBC_Add1;
		break;

            case GL_INTENSITY:
		imesa->regs.s4.texBlendCtrl[1].ui = TBC_AddAlpha1;
		break;
	}
        break;


   case GL_DECAL:
        imesa->regs.s4.texCtrl[1].ni.clrArg1Invert = GL_FALSE;

        switch (format)
        {
            case GL_LUMINANCE:
            case GL_RGB:
                imesa->regs.s4.texBlendCtrl[1].ui = TBC_Decal1;
                break;
            case GL_LUMINANCE_ALPHA:
            case GL_INTENSITY:
            case GL_RGBA:
                imesa->regs.s4.texBlendCtrl[1].ui = TBC_DecalAlpha1;
                break;

                /*
                // GL_LUMINANCE, GL_LUMINANCE_ALPHA, GL_ALPHA, GL_INTENSITY
                // are undefined with GL_DECAL
                */
            case GL_ALPHA:
                imesa->regs.s4.texBlendCtrl[1].ui = TBC_CopyAlpha1;
                break;
        }
        break;

   case GL_BLEND:
        if (format == GL_LUMINANCE)
        {
            /*
            // This is a hack for GLQuake, invert.
            */
            imesa->regs.s4.texCtrl[1].ni.clrArg1Invert = GL_TRUE;
            imesa->regs.s4.texBlendCtrl[1].ui = 0;
            break;
        }
        FALLTHROUGH;

   default:
      /* GL_COMBINE and friends, GL_BLEND of other formats */
      imesa->regs.s4.texBlendCtrl[1].ui = TBC_NoTexMap1;
      imesa->CurrentTexObj[1] = NULL;
      FALLBACK (ctx, SAVAGE_FALLBACK_TEXTURE, GL_TRUE);
      return;
   }

    savage4_set_wrap_mode( imesa, 1, samp->Attrib.WrapS, samp->Attrib.WrapT );
    savage4_set_filter_mode( imesa, 1, samp->Attrib.MinFilter, samp->Attrib.MagFilter );

    /* The offset applies with a zero bias too, a bias that cancels it
     * must not stick */
    lodBias = ctx->Texture.Unit[1].LodBias + samp->Attrib.LodBias;
    {
	int bias = (int)(lodBias * 16.0) +
	    SAVAGE4_LOD_OFFSET;
	if (bias < -256)
	    bias = -256;
	else if (bias > 255)
	    bias = 255;
	imesa->regs.s4.texCtrl[1].ni.dBias = bias & 0x1ff;
    }

    image = tObj->Image[0][t->firstLevel];
    imesa->regs.s4.texDescr.ni.tex1En = GL_TRUE;
    imesa->regs.s4.texDescr.ni.tex1Width  = image->WidthLog2;
    imesa->regs.s4.texDescr.ni.tex1Height = image->HeightLog2;
    imesa->regs.s4.texDescr.ni.tex1Fmt = t->hwFormat;
    imesa->regs.s4.texCtrl[1].ni.dMax = t->lastLevel - t->firstLevel;
    imesa->regs.s4.texDescr.ni.texBLoopEn = GL_TRUE;
}
static void savageUpdateTexState_s3d( struct gl_context *ctx )
{
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
    struct gl_texture_object *tObj;
    struct gl_texture_image *image;
    const struct gl_sampler_object *samp;
    savageTexObjPtr t;
    GLuint format;
    GLfloat lodBias;

    /* disable */
    imesa->regs.s3d.texCtrl.ui = 0;
    imesa->regs.s3d.texCtrl.ni.texEn = GL_FALSE;
    imesa->regs.s3d.texCtrl.ni.dBias = 0x08;
    imesa->regs.s3d.texCtrl.ni.texXprEn = GL_TRUE;
    tObj = ctx->Texture.Unit[0]._Current;
    if (!tObj)
	return;

    samp = _mesa_get_samplerobj(ctx, 0);
    if (!savageSetupTexture(imesa, tObj, samp)) {
	FALLBACK (ctx, SAVAGE_FALLBACK_TEXTURE, GL_TRUE);
	return;
    }
    t = savage_tex_obj(tObj);

    format = tObj->Image[0][t->firstLevel]->_BaseFormat;

    /* FIXME: copied from utah-glx, probably needs some tuning */
    switch (ctx->Texture.FixedFuncUnit[0].EnvMode) {
    case GL_DECAL:
	imesa->regs.s3d.drawCtrl.ni.texBlendCtrl = SAVAGETBC_DECALALPHA_S3D;
	break;
    case GL_REPLACE:
	switch (format) {
	case GL_ALPHA: /* FIXME */
	    imesa->regs.s3d.drawCtrl.ni.texBlendCtrl = 1;
	    break;
	case GL_LUMINANCE_ALPHA:
	case GL_RGBA:
	    imesa->regs.s3d.drawCtrl.ni.texBlendCtrl = 4;
	    break;
	case GL_RGB:
	case GL_LUMINANCE:
	    imesa->regs.s3d.drawCtrl.ni.texBlendCtrl = SAVAGETBC_DECAL_S3D;
	    break;
	case GL_INTENSITY:
	    imesa->regs.s3d.drawCtrl.ni.texBlendCtrl = SAVAGETBC_COPY_S3D;
	}
	break;
    case GL_BLEND: /* hardware can't do GL_BLEND */
	FALLBACK (ctx, SAVAGE_FALLBACK_TEXTURE, GL_TRUE);
	return;
    case GL_MODULATE:
	imesa->regs.s3d.drawCtrl.ni.texBlendCtrl = SAVAGETBC_MODULATEALPHA_S3D;
	break;
    default: /* GL_ADD, GL_COMBINE */
	FALLBACK (ctx, SAVAGE_FALLBACK_TEXTURE, GL_TRUE);
	return;
    }

    /* The Savage3D can't handle different wrapping modes in s and t.
     * If they are not the same, fall back to software. */
    if (samp->Attrib.WrapS != samp->Attrib.WrapT) {
	FALLBACK (ctx, SAVAGE_FALLBACK_TEXTURE, GL_TRUE);
	return;
    }
    imesa->regs.s3d.texCtrl.ni.uWrapEn = 0;
    imesa->regs.s3d.texCtrl.ni.vWrapEn = 0;
    imesa->regs.s3d.texCtrl.ni.wrapMode =
	(samp->Attrib.WrapS == GL_REPEAT) ? TAM_Wrap : TAM_Clamp;

    switch (samp->Attrib.MinFilter) {
    case GL_NEAREST:
	imesa->regs.s3d.texCtrl.ni.filterMode    = TFM_Point;
	imesa->regs.s3d.texCtrl.ni.mipmapDisable = GL_TRUE;
	break;

    case GL_LINEAR:
	imesa->regs.s3d.texCtrl.ni.filterMode    = TFM_Bilin;
	imesa->regs.s3d.texCtrl.ni.mipmapDisable = GL_TRUE;
	break;

    case GL_NEAREST_MIPMAP_NEAREST:
	imesa->regs.s3d.texCtrl.ni.filterMode    = TFM_Point;
	imesa->regs.s3d.texCtrl.ni.mipmapDisable = GL_FALSE;
	break;

    case GL_LINEAR_MIPMAP_NEAREST:
	imesa->regs.s3d.texCtrl.ni.filterMode    = TFM_Bilin;
	imesa->regs.s3d.texCtrl.ni.mipmapDisable = GL_FALSE;
	break;

    case GL_NEAREST_MIPMAP_LINEAR:
    case GL_LINEAR_MIPMAP_LINEAR:
	imesa->regs.s3d.texCtrl.ni.filterMode    = TFM_Trilin;
	imesa->regs.s3d.texCtrl.ni.mipmapDisable = GL_FALSE;
	break;
    }

    /* There is no way to specify a maximum mipmap level. We may have to
       disable mipmapping completely. */
    /*
    if (t->max_level < t->image[0].image->WidthLog2 ||
	t->max_level < t->image[0].image->HeightLog2) {
	texCtrl.ni.mipmapEnable = GL_TRUE;
	if (texCtrl.ni.filterMode == TFM_Trilin)
	    texCtrl.ni.filterMode = TFM_Bilin;
	texCtrl.ni.filterMode = TFM_Point;
    }
    */

    lodBias = ctx->Texture.Unit[0].LodBias + samp->Attrib.LodBias;
    if((lodBias !=0.0F) ||
       (imesa->regs.s3d.texCtrl.ni.dBias != 0))
    {
	int bias = (int)(lodBias * 16.0);
	if (bias < -256)
	    bias = -256;
	else if (bias > 255)
	    bias = 255;
	imesa->regs.s3d.texCtrl.ni.dBias = bias & 0x1ff;
    }

    image = tObj->Image[0][t->firstLevel];
    imesa->CurrentTexObj[0] = t;
    imesa->regs.s3d.texCtrl.ni.texEn = GL_TRUE;
    imesa->regs.s3d.texDescr.ni.texWidth  = image->WidthLog2;
    imesa->regs.s3d.texDescr.ni.texHeight = image->HeightLog2;
    assert (t->hwFormat <= 7);
    imesa->regs.s3d.texDescr.ni.texFmt = t->hwFormat;
}


static void savageUpdateTextureState_s4( struct gl_context *ctx )
{
   savageContextPtr imesa = SAVAGE_CONTEXT(ctx);

   imesa->CurrentTexObj[0] = 0;
   imesa->CurrentTexObj[1] = 0;
   imesa->bTexEn1 = GL_FALSE;
   savageUpdateTex0State_s4( ctx );
   savageUpdateTex1State_s4( ctx );
   imesa->dirty |= (SAVAGE_UPLOAD_TEX0 |
		    SAVAGE_UPLOAD_TEX1);
}
static void savageUpdateTextureState_s3d( struct gl_context *ctx )
{
    savageContextPtr imesa = SAVAGE_CONTEXT(ctx);

    imesa->CurrentTexObj[0] = 0;
    savageUpdateTexState_s3d( ctx );
    imesa->dirty |= (SAVAGE_UPLOAD_TEX0);
}
void savageUpdateTextureState( struct gl_context *ctx)
{
    savageContextPtr imesa = SAVAGE_CONTEXT( ctx );
    FALLBACK (ctx, SAVAGE_FALLBACK_TEXTURE, GL_FALSE);
    FALLBACK(ctx, SAVAGE_FALLBACK_PROJ_TEXTURE, GL_FALSE);
    if (!imesa->isS3D)
	savageUpdateTextureState_s4 (ctx);
    else
	savageUpdateTextureState_s3d (ctx);
}



/*****************************************
 * DRIVER functions
 *****************************************/

static struct gl_texture_object *
savageNewTextureObject( struct gl_context *ctx, GLuint name, GLenum target )
{
   savageTexObjPtr t = CALLOC_STRUCT( savage_texture_object_t );

   if (!t)
      return NULL;

   _mesa_initialize_texture_object( ctx, &t->base, name, target );
   t->firstLevel = -1;
   t->dirty = GL_TRUE;
   return &t->base;
}

static void savageDeleteTexture( struct gl_context *ctx,
				 struct gl_texture_object *tObj )
{
   savageContextPtr imesa = SAVAGE_CONTEXT( ctx );
   savageTexObjPtr t = savage_tex_obj( tObj );
   GLuint i;

   FLUSH_BATCH( imesa );
   for (i = 0; i < 2; i++) {
      if (imesa->CurrentTexObj[i] == t) {
	 imesa->CurrentTexObj[i] = NULL;
	 imesa->new_state |= SAVAGE_NEW_TEXTURE;
      }
   }

   /* Pending submissions hold their own reference */
   savage_bo_reference( &t->bo, NULL );

   /* Free mipmap images and the texture object itself */
   _mesa_delete_texture_object(ctx, tObj);
}

/* Every write to a texture image goes through here, the video memory
 * copy is refreshed before the texture is used next.
 */
static void
savageMapTextureImage( struct gl_context *ctx,
		       struct gl_texture_image *texImage,
		       GLuint slice, GLuint x, GLuint y, GLuint w, GLuint h,
		       GLbitfield mode, GLubyte **map, GLint *stride )
{
   if (mode & GL_MAP_WRITE_BIT) {
      savage_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
      SAVAGE_CONTEXT(ctx)->new_state |= SAVAGE_NEW_TEXTURE;
   }

   _swrast_map_teximage( ctx, texImage, slice, x, y, w, h, mode, map, stride );
}

static GLboolean
savageAllocTextureImageBuffer( struct gl_context *ctx,
			       struct gl_texture_image *texImage )
{
   savage_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
   SAVAGE_CONTEXT(ctx)->new_state |= SAVAGE_NEW_TEXTURE;

   return _swrast_alloc_texture_image_buffer( ctx, texImage );
}

void savageDDInitTextureFuncs( struct dd_function_table *functions )
{
   functions->ChooseTextureFormat = savageChooseTextureFormat;
   functions->NewTextureObject = savageNewTextureObject;
   functions->DeleteTexture = savageDeleteTexture;
   functions->MapTextureImage = savageMapTextureImage;
   functions->AllocTextureImageBuffer = savageAllocTextureImageBuffer;
   functions->GenerateMipmap = _mesa_generate_mipmap;
}
