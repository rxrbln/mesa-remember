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
 * \file via_tex.c
 * Texture objects.  The images are kept by swrast and uploaded into one
 * buffer object per texture before use; a buffer still in use by the
 * engine is replaced instead of waited for.
 */

#include <stdlib.h>
#include <stdio.h>

#include "main/glheader.h"
#include "main/macros.h"
#include "main/mtypes.h"
#include "main/enums.h"
#include "main/formats.h"
#include "main/samplerobj.h"
#include "main/teximage.h"
#include "main/texobj.h"
#include "main/texstore.h"
#include "main/texformat.h"
#include "main/mipmap.h"
#include "swrast/swrast.h"
#include "util/u_memory.h"

#include "via_context.h"
#include "via_ioctl.h"
#include "via_swap.h"
#include "via_tex.h"
#include "via_3d_reg.h"

static mesa_format
viaChooseTexFormat( struct gl_context *ctx, GLenum target,
                    GLint internalFormat, GLenum format, GLenum type )
{
   struct via_context *vmesa = VIA_CONTEXT(ctx);
   const GLboolean do32bpt = vmesa->glCtx.Visual.rgbBits >= 24;

   switch ( internalFormat ) {
   case 4:
   case GL_RGBA:
   case GL_COMPRESSED_RGBA:
      if ( format == GL_BGRA ) {
	 if ( type == GL_UNSIGNED_INT_8_8_8_8_REV ||
	      type == GL_UNSIGNED_BYTE ) {
	    return MESA_FORMAT_B8G8R8A8_UNORM;
	 }
         else if ( type == GL_UNSIGNED_SHORT_4_4_4_4_REV ) {
            return MESA_FORMAT_B4G4R4A4_UNORM;
	 }
         else if ( type == GL_UNSIGNED_SHORT_1_5_5_5_REV ) {
	    return MESA_FORMAT_B5G5R5A1_UNORM;
	 }
      }
      else if ( type == GL_UNSIGNED_BYTE ||
		type == GL_UNSIGNED_INT_8_8_8_8_REV ||
		type == GL_UNSIGNED_INT_8_8_8_8 ) {
	 return MESA_FORMAT_B8G8R8A8_UNORM;
      }
      return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;

   case 3:
   case GL_RGB:
   case GL_COMPRESSED_RGB:
      if ( format == GL_RGB && type == GL_UNSIGNED_SHORT_5_6_5 ) {
	 return MESA_FORMAT_B5G6R5_UNORM;
      }
      else if ( type == GL_UNSIGNED_BYTE ) {
	 return MESA_FORMAT_B8G8R8A8_UNORM;
      }
      return do32bpt ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G6R5_UNORM;

   case GL_RGBA8:
   case GL_RGB10_A2:
   case GL_RGBA12:
   case GL_RGBA16:
      return MESA_FORMAT_B8G8R8A8_UNORM;

   case GL_RGBA4:
   case GL_RGBA2:
      return MESA_FORMAT_B4G4R4A4_UNORM;

   case GL_RGB5_A1:
      return MESA_FORMAT_B5G5R5A1_UNORM;

   case GL_RGB8:
   case GL_RGB10:
   case GL_RGB12:
   case GL_RGB16:
      return MESA_FORMAT_B8G8R8A8_UNORM;

   case GL_RGB5:
   case GL_RGB4:
   case GL_R3_G3_B2:
      return MESA_FORMAT_B5G6R5_UNORM;

   case GL_ALPHA:
   case GL_ALPHA4:
   case GL_ALPHA8:
   case GL_ALPHA12:
   case GL_ALPHA16:
   case GL_COMPRESSED_ALPHA:
      return MESA_FORMAT_A_UNORM8;

   case 1:
   case GL_LUMINANCE:
   case GL_LUMINANCE4:
   case GL_LUMINANCE8:
   case GL_LUMINANCE12:
   case GL_LUMINANCE16:
   case GL_COMPRESSED_LUMINANCE:
      return MESA_FORMAT_L_UNORM8;

   case 2:
   case GL_LUMINANCE_ALPHA:
   case GL_LUMINANCE4_ALPHA4:
   case GL_LUMINANCE6_ALPHA2:
   case GL_LUMINANCE8_ALPHA8:
   case GL_LUMINANCE12_ALPHA4:
   case GL_LUMINANCE12_ALPHA12:
   case GL_LUMINANCE16_ALPHA16:
   case GL_COMPRESSED_LUMINANCE_ALPHA:
      return MESA_FORMAT_LA_UNORM8;

   case GL_INTENSITY:
   case GL_INTENSITY4:
   case GL_INTENSITY8:
   case GL_INTENSITY12:
   case GL_INTENSITY16:
   case GL_COMPRESSED_INTENSITY:
      return MESA_FORMAT_I_UNORM8;

   default:
      /* Other formats are sampled by the software rasterizer */
      return _mesa_choose_tex_format( ctx, target, internalFormat,
                                      format, type );
   }
}

/* Hardware format of a texture image, ~0 if not supported */
static GLuint
viaTexFormat(mesa_format format)
{
   switch (format) {
   case MESA_FORMAT_B8G8R8A8_UNORM:
      return HC_HTXnFM_ARGB8888;
   case MESA_FORMAT_B8G8R8X8_UNORM:
      return HC_HTXnFM_ARGB0888;
   case MESA_FORMAT_B4G4R4A4_UNORM:
      return HC_HTXnFM_ARGB4444;
   case MESA_FORMAT_B5G6R5_UNORM:
      return HC_HTXnFM_RGB565;
   case MESA_FORMAT_B5G5R5A1_UNORM:
      return HC_HTXnFM_ARGB1555;
   case MESA_FORMAT_L_UNORM8:
      return HC_HTXnFM_L8;
   case MESA_FORMAT_I_UNORM8:
      return HC_HTXnFM_T8;
   case MESA_FORMAT_LA_UNORM8:
      return HC_HTXnFM_AL88;
   case MESA_FORMAT_A_UNORM8:
      return HC_HTXnFM_A8;
   default:
      return ~0u;
   }
}


static GLboolean
viaIsMipmapFilter(GLenum minf)
{
   return minf != GL_NEAREST && minf != GL_LINEAR;
}

/**
 * Compute the levels sent to the hardware and their layout in the buffer
 * object.  The levels first..last become hardware levels 0..n-1, each
 * stored with a power of two pitch of at least 32 bytes.
 */
static GLboolean
viaSetTexImages(struct gl_texture_object *tObj,
                const struct gl_sampler_object *samp)
{
   struct via_texture_object *t = via_tex_obj(tObj);
   struct gl_texture_image *baseImage;
   GLint firstLevel, lastLevel, numLevels, i;
   GLuint totalSize = 0, texFormat;

   firstLevel = tObj->Attrib.BaseLevel;
   lastLevel = firstLevel;
   if (viaIsMipmapFilter(samp->Attrib.MinFilter)) {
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

   baseImage = tObj->Image[0][firstLevel];
   if (!baseImage || baseImage->Border)
      return GL_FALSE;

   texFormat = viaTexFormat(baseImage->TexFormat);
   if (texFormat == ~0u)
      return GL_FALSE;

   /* The hardware supports ten levels, higher ones are dropped */
   numLevels = MIN2(lastLevel - firstLevel + 1, VIA_MAX_TEXLEVELS);

   for (i = 0; i < numLevels; i++) {
      const struct gl_texture_image *texImage = tObj->Image[0][firstLevel + i];
      GLuint rowBytes, pitchLog2;

      if (!texImage || texImage->TexFormat != baseImage->TexFormat ||
          texImage->WidthLog2 > 11 || texImage->HeightLog2 > 11)
         break;

      rowBytes = _mesa_format_row_stride(texImage->TexFormat,
                                         1 << texImage->WidthLog2);
      pitchLog2 = util_logbase2(MAX2(rowBytes, 32));
      if ((1u << pitchLog2) < rowBytes)
         pitchLog2++;

      if (t->level[i].offset != totalSize ||
          t->level[i].pitch_log2 != pitchLog2 ||
          t->level[i].width_log2 != texImage->WidthLog2 ||
          t->level[i].height_log2 != texImage->HeightLog2)
         t->dirty = GL_TRUE;

      t->level[i].offset = totalSize;
      t->level[i].pitch_log2 = pitchLog2;
      t->level[i].width_log2 = texImage->WidthLog2;
      t->level[i].height_log2 = texImage->HeightLog2;
      totalSize += 1u << (pitchLog2 + texImage->HeightLog2);
   }

   if (i == 0)
      return GL_FALSE;
   numLevels = i;

   if (t->firstLevel != (GLuint) firstLevel ||
       t->lastLevel != (GLuint) (firstLevel + numLevels - 1) ||
       t->totalSize != totalSize || t->texFormat != texFormat)
      t->dirty = GL_TRUE;
   t->firstLevel = firstLevel;
   t->lastLevel = firstLevel + numLevels - 1;
   t->totalSize = totalSize;
   t->texFormat = texFormat;
   return GL_TRUE;
}


/**
 * Copy one level from the system memory image into the buffer object.
 */
static void
viaUploadLevel(struct via_context *vmesa, struct via_texture_object *t,
               GLubyte *map, GLint hwlevel)
{
   struct gl_context *ctx = &vmesa->glCtx;
   struct gl_texture_image *texImage =
      t->obj.Image[0][hwlevel + t->firstLevel];
   const struct drm_via_tex_level *l = &t->level[hwlevel];
   const GLuint pitch = 1u << l->pitch_log2;
   GLubyte *src, *dst;
   GLint srcStride, row, rowBytes;
   unsigned elem;

   if (texImage == NULL)
      return;

   rowBytes = _mesa_format_row_stride(texImage->TexFormat, texImage->Width);
   elem = via_format_elem_size(texImage->TexFormat);

   ctx->Driver.MapTextureImage(ctx, texImage, 0, 0, 0,
                               texImage->Width, texImage->Height,
                               GL_MAP_READ_BIT, &src, &srcStride);
   if (!src)
      return;

   dst = map + l->offset;
   for (row = 0; row < (GLint) texImage->Height; row++) {
      via_copy_swapped(dst, src, rowBytes, elem);
      dst += pitch;
      src += srcStride;
   }

   ctx->Driver.UnmapTextureImage(ctx, texImage, 0);
}

/**
 * Make sure the texture images are current in their buffer object.
 */
static GLboolean
viaUploadTexImages(struct via_context *vmesa, struct via_texture_object *t)
{
   const GLuint numLevels = t->lastLevel - t->firstLevel + 1;
   GLubyte *map;
   GLuint i;

   if (!t->totalSize)
      return GL_FALSE;

   if (t->bo && !t->dirty && t->bo->size >= t->totalSize)
      return GL_TRUE;

   if (!t->bo || t->bo->size < t->totalSize ||
       via_cmdbuf_references(&vmesa->cmdbuf, t->bo) ||
       via_bo_busy(t->bo)) {
      struct via_bo *bo = via_bo_create(&vmesa->viaScreen->bom,
                                        ALIGN(t->totalSize, 4096),
                                        VIA_GEM_DOMAIN_VRAM);
      if (!bo)
         return GL_FALSE;

      via_bo_reference(&t->bo, NULL);
      t->bo = bo;
   }

   map = via_bo_map(t->bo);
   if (!map)
      return GL_FALSE;

   if (VIA_DEBUG & DEBUG_TEXTURE)
      fprintf(stderr, "%s: %u levels, %u bytes\n", __func__, numLevels,
              t->totalSize);

   for (i = 0; i < numLevels; i++)
      viaUploadLevel(vmesa, t, map, i);

   t->dirty = GL_FALSE;
   return GL_TRUE;
}


GLboolean viaUpdateTextureState( struct gl_context *ctx )
{
   struct via_context *vmesa = VIA_CONTEXT(ctx);
   GLuint i;

   for (i = 0; i < 2; i++) {
      struct gl_texture_object *tObj = ctx->Texture.Unit[i]._Current;

      if (!tObj)
         continue;

      if (tObj->Target != GL_TEXTURE_2D && tObj->Target != GL_TEXTURE_1D)
         return GL_FALSE;

      if (!viaSetTexImages(tObj, _mesa_get_samplerobj(ctx, i)) ||
          !viaUploadTexImages(vmesa, via_tex_obj(tObj)))
         return GL_FALSE;
   }

   return GL_TRUE;
}

/**
 * Texture packet of GL unit glunit as hardware unit hwunit.  Returns
 * GL_FALSE if the texture is not resident.
 */
GLboolean
viaEmitTexture(struct via_context *vmesa, GLuint glunit, GLuint hwunit)
{
   struct gl_texture_object *tObj = vmesa->glCtx.Texture.Unit[glunit]._Current;
   struct via_texture_object *t;
   struct drm_via_pkt_texture *pkt;
   GLuint i;

   if (!tObj)
      return GL_FALSE;

   t = via_tex_obj(tObj);
   if (!t->bo || t->dirty)
      return GL_FALSE;

   pkt = (struct drm_via_pkt_texture *)
      via_cmdbuf_packet(&vmesa->cmdbuf, VIA_PKT_TEXTURE, sizeof(*pkt) / 4);
   if (!pkt)
      return GL_FALSE;

   memset(pkt, 0, sizeof(*pkt));
   pkt->unit = hwunit;
   pkt->bo = via_cmdbuf_add_bo(&vmesa->cmdbuf, t->bo, VIA_SUBMIT_BO_READ,
                               true);
   pkt->format = t->texFormat;
   pkt->levels = t->lastLevel - t->firstLevel + 1;
   pkt->l0os = 0;
   for (i = 0; i < pkt->levels; i++)
      pkt->level[i] = t->level[i];
   return GL_TRUE;
}


static struct gl_texture_object *
viaNewTextureObject( struct gl_context *ctx, GLuint name, GLenum target )
{
   struct via_texture_object *obj = CALLOC_STRUCT(via_texture_object);

   if (!obj)
      return NULL;

   _mesa_initialize_texture_object(ctx, &obj->obj, name, target);
   obj->dirty = GL_TRUE;

   return &obj->obj;
}


static void
viaDeleteTexture( struct gl_context *ctx, struct gl_texture_object *tObj )
{
   struct via_context *vmesa = VIA_CONTEXT(ctx);

   VIA_FLUSH_DMA(vmesa);

   /* Pending submissions hold their own reference */
   via_bo_reference(&via_tex_obj(tObj)->bo, NULL);

   _mesa_delete_texture_object(ctx, tObj);
}


/* Every write to a texture image goes through here, the buffer object
 * copy is refreshed before the texture is used next.
 */
static void
viaMapTextureImage( struct gl_context *ctx, struct gl_texture_image *texImage,
                    GLuint slice, GLuint x, GLuint y, GLuint w, GLuint h,
                    GLbitfield mode, GLubyte **map, GLint *stride )
{
   if (mode & GL_MAP_WRITE_BIT) {
      via_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
      VIA_CONTEXT(ctx)->newState |= _NEW_TEXTURE;
   }

   _swrast_map_teximage(ctx, texImage, slice, x, y, w, h, mode, map, stride);
}


static GLboolean
viaAllocTextureImageBuffer( struct gl_context *ctx,
                            struct gl_texture_image *texImage )
{
   via_tex_obj(texImage->TexObject)->dirty = GL_TRUE;
   VIA_CONTEXT(ctx)->newState |= _NEW_TEXTURE;

   return _swrast_alloc_texture_image_buffer(ctx, texImage);
}


void viaInitTextureFuncs(struct dd_function_table * functions)
{
   functions->ChooseTextureFormat = viaChooseTexFormat;
   functions->NewTextureObject = viaNewTextureObject;
   functions->DeleteTexture = viaDeleteTexture;
   functions->MapTextureImage = viaMapTextureImage;
   functions->AllocTextureImageBuffer = viaAllocTextureImageBuffer;
   functions->GenerateMipmap = _mesa_generate_mipmap;
}
