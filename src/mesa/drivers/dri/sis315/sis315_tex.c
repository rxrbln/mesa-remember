/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_tex.c
 * Texture objects, formats and upload into video memory.
 *
 * Like the vendor ICD the texels are written by the CPU (DDraw Lock);
 * the formats are the ones the ICD stores every GL format in (TRACE-NOTES
 * "Texture stage registers"): ARGB8888, XRGB8888, ARGB4444, XRGB1555 and
 * DXT1/3/5, plus the D3D HAL's ARGB1555 for RGB5_A1.
 */

#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/formats.h"
#include "main/macros.h"
#include "main/mipmap.h"
#include "main/texformat.h"
#include "main/teximage.h"
#include "main/texobj.h"
#include "swrast/swrast.h"
#include "util/u_memory.h"

#include "sis315_context.h"
#include "sis315_ioctl.h"
#include "sis315_swap.h"
#include "sis315_tex.h"
#include "sis315_texlayout.h"

void
sis315DestroyTexObj(struct sis315_context *smesa, struct sis315_tex_obj *t)
{
   unsigned i;

   if (smesa) {
      for (i = 0; i < SIS315_MAX_TEXTURES; i++)
         if (t == smesa->tex[i])
            smesa->tex[i] = NULL;
   }

   /* Pending submissions hold their own reference */
   sis315_bo_reference(&t->bo, NULL);
}

/*
 * One level into the buffer object, block rows for DXT; Morton order of
 * texels or 4x4 blocks inside the linear level footprint when swizzled
 */
static void
sis315UploadLevel(struct sis315_context *smesa, struct sis315_tex_obj *t,
                  GLubyte *map, int hwlevel)
{
   struct gl_context *ctx = &smesa->glCtx;
   struct gl_texture_image *img = t->base.Image[0][hwlevel + t->first_level];
   GLubyte *src, *dst;
   GLint srcStride, row, rows, rowBytes;
   unsigned elem, bw, bh;

   if (img == NULL)
      return;

   _mesa_get_format_block_size(img->TexFormat, &bw, &bh);
   rowBytes = _mesa_format_row_stride(img->TexFormat, img->Width);
   rows = (img->Height + bh - 1) / bh;
   elem = sis315_format_elem_size(img->TexFormat);

   ctx->Driver.MapTextureImage(ctx, img, 0, 0, 0, img->Width, img->Height,
                               GL_MAP_READ_BIT, &src, &srcStride);
   if (!src)
      return;

   dst = map + t->offsets[hwlevel];
   if (t->swizzled) {
      const unsigned cols = (img->Width + bw - 1) / bw;
      const unsigned size = _mesa_get_format_bytes(img->TexFormat);

      sis315_swizzle_level(dst, src, srcStride, cols, rows, size,
                           bw == 1 && sis315_swap_needed(elem) ? elem : 0);
   } else {
      for (row = 0; row < rows; row++) {
         sis315_copy_swapped(dst, src, rowBytes, bw > 1 ? 1 : elem);
         dst += t->pitches[hwlevel];
         src += srcStride;
      }
   }

   ctx->Driver.UnmapTextureImage(ctx, img, 0);
}

/*
 * Bring the video memory copy up to date.  A buffer object still in use
 * by the engine is replaced instead of waiting for it.
 */
bool
sis315UploadTexImages(struct sis315_context *smesa, struct sis315_tex_obj *t)
{
   const int levels = t->last_level - t->first_level + 1;
   GLubyte *map;
   int i;

   if (t->total_size == 0)
      return false;
   if (t->bo && !t->dirty)
      return true;

   /* The kernel checks max(pitch, 4 * width) for the last row */
   const uint64_t size = t->total_size +
      4 * (uint64_t) t->base.Image[0][t->first_level]->Width;

   if (!t->bo || t->bo->size < size ||
       sis315_cmdbuf_references(&smesa->cmdbuf, t->bo) ||
       sis315_bo_busy(t->bo)) {
      struct sis315_bo *bo = sis315_bo_create(&smesa->screen->bom,
                                              ALIGN(size, 4096),
                                              SIS315_GEM_DOMAIN_VRAM);
      if (!bo)
         return false;
      sis315_bo_reference(&t->bo, NULL);
      t->bo = bo;
   }

   map = sis315_bo_map(t->bo);
   if (!map)
      return false;

   for (i = 0; i < levels; i++)
      sis315UploadLevel(smesa, t, map, i);

   t->dirty = false;
   return true;
}

static mesa_format
sis315ChooseTextureFormat(struct gl_context *ctx, GLenum target,
                          GLint internalFormat, GLenum format, GLenum type)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   const bool do32 = smesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_32;
   const bool force16 = smesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_FORCE_16;

   switch (internalFormat) {
   case 4:
   case GL_RGBA:
   case GL_COMPRESSED_RGBA:
      switch (type) {
      case GL_UNSIGNED_SHORT_4_4_4_4:
      case GL_UNSIGNED_SHORT_4_4_4_4_REV:
         return MESA_FORMAT_B4G4R4A4_UNORM;
      case GL_UNSIGNED_SHORT_5_5_5_1:
      case GL_UNSIGNED_SHORT_1_5_5_5_REV:
         return MESA_FORMAT_B5G5R5A1_UNORM;
      default:
         return do32 ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;
      }

   case 3:
   case GL_RGB:
   case GL_COMPRESSED_RGB:
      switch (type) {
      case GL_UNSIGNED_SHORT_5_6_5:
      case GL_UNSIGNED_SHORT_5_6_5_REV:
      case GL_UNSIGNED_SHORT_5_5_5_1:
      case GL_UNSIGNED_SHORT_1_5_5_5_REV:
         return MESA_FORMAT_B5G5R5X1_UNORM;
      default:
         return do32 ? MESA_FORMAT_B8G8R8X8_UNORM : MESA_FORMAT_B5G5R5X1_UNORM;
      }

   case GL_RGBA8:
   case GL_RGB10_A2:
   case GL_RGBA12:
   case GL_RGBA16:
      return force16 ? MESA_FORMAT_B4G4R4A4_UNORM : MESA_FORMAT_B8G8R8A8_UNORM;

   /* 0x62, the D3D HAL's A1R5G5B5 (TRACE-NOTES "Texture stage registers") */
   case GL_RGB5_A1:
      return MESA_FORMAT_B5G5R5A1_UNORM;

   case GL_RGBA4:
   case GL_RGBA2:
      return MESA_FORMAT_B4G4R4A4_UNORM;

   case GL_RGB8:
   case GL_RGB10:
   case GL_RGB12:
   case GL_RGB16:
      return force16 ? MESA_FORMAT_B5G5R5X1_UNORM : MESA_FORMAT_B8G8R8X8_UNORM;

   case GL_RGB5:
   case GL_RGB4:
   case GL_R3_G3_B2:
      return MESA_FORMAT_B5G5R5X1_UNORM;

   /* Luminance in XRGB8888, alpha and intensity in ARGB8888 like the ICD */
   case 1:
   case GL_LUMINANCE:
   case GL_LUMINANCE4:
   case GL_LUMINANCE8:
   case GL_LUMINANCE12:
   case GL_LUMINANCE16:
   case GL_COMPRESSED_LUMINANCE:
      return MESA_FORMAT_B8G8R8X8_UNORM;

   case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
      if (smesa->dxt)
         return MESA_FORMAT_RGB_DXT1;
      return MESA_FORMAT_B8G8R8X8_UNORM;
   case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
      if (smesa->dxt)
         return MESA_FORMAT_RGBA_DXT1;
      return MESA_FORMAT_B8G8R8A8_UNORM;
   case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
      if (smesa->dxt)
         return MESA_FORMAT_RGBA_DXT3;
      return MESA_FORMAT_B8G8R8A8_UNORM;
   case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
      if (smesa->dxt)
         return MESA_FORMAT_RGBA_DXT5;
      return MESA_FORMAT_B8G8R8A8_UNORM;

   default:
      return MESA_FORMAT_B8G8R8A8_UNORM;
   }
}

static struct gl_texture_object *
sis315NewTextureObject(struct gl_context *ctx, GLuint name, GLenum target)
{
   struct sis315_tex_obj *t = CALLOC_STRUCT(sis315_tex_obj);

   if (t == NULL)
      return NULL;

   _mesa_initialize_texture_object(ctx, &t->base, name, target);
   t->dirty = true;
   return &t->base;
}

static void
sis315DeleteTexture(struct gl_context *ctx, struct gl_texture_object *texObj)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);

   sis315FlushVertices(smesa);
   sis315DestroyTexObj(smesa, sis315_tex_obj(texObj));
   _mesa_delete_texture_object(ctx, texObj);
}

/* Every write of a texture image comes through here */
static void
sis315MapTextureImage(struct gl_context *ctx, struct gl_texture_image *texImage,
                      GLuint slice, GLuint x, GLuint y, GLuint w, GLuint h,
                      GLbitfield mode, GLubyte **map, GLint *stride)
{
   if (mode & GL_MAP_WRITE_BIT) {
      sis315_tex_obj(texImage->TexObject)->dirty = true;
      SIS315_CONTEXT(ctx)->NewGLState |= _NEW_TEXTURE;
   }

   _swrast_map_teximage(ctx, texImage, slice, x, y, w, h, mode, map, stride);
}

static GLboolean
sis315AllocTextureImageBuffer(struct gl_context *ctx,
                              struct gl_texture_image *texImage)
{
   sis315_tex_obj(texImage->TexObject)->dirty = true;
   SIS315_CONTEXT(ctx)->NewGLState |= _NEW_TEXTURE;

   return _swrast_alloc_texture_image_buffer(ctx, texImage);
}

void
sis315InitTextureFuncs(struct dd_function_table *functions)
{
   functions->ChooseTextureFormat = sis315ChooseTextureFormat;
   functions->NewTextureObject = sis315NewTextureObject;
   functions->DeleteTexture = sis315DeleteTexture;
   functions->MapTextureImage = sis315MapTextureImage;
   functions->AllocTextureImageBuffer = sis315AllocTextureImageBuffer;
   functions->GenerateMipmap = _mesa_generate_mipmap;
}
