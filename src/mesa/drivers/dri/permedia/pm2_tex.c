/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * on the rights to use, copy, modify, merge, publish, distribute, sub
 * license, and/or sell copies of the Software, and to permit persons to whom
 * the Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

/**
 * \file pm2_tex.c
 * Textures: formats, the level layout in buffer objects, the texture
 * environment and the level selection per primitive.
 *
 * The texture unit samples one map with one filter for minification and
 * magnification (PRM p.89-90, TextureReadMode p.267), there is no
 * mipmapping.  All levels are kept in the buffer object; each primitive
 * binds the level its level of detail selects, computed on the CPU from
 * the texel and pixel lengths of its edges, with the minification or
 * magnification filter.  Within a primitive the level does not change,
 * trilinear filtering samples the nearest level.
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/formats.h"
#include "main/macros.h"
#include "main/mipmap.h"
#include "main/samplerobj.h"
#include "main/texformat.h"
#include "main/teximage.h"
#include "main/texobj.h"
#include "util/u_endian.h"
#include "util/u_math.h"
#include "util/u_memory.h"
#include "swrast/swrast.h"

#include "drm-uapi/glint_drm.h"
#include "pm2_context.h"
#include "pm2_regs.h"

#define PM2_TEX_MAX_LOG2	11	/* 2048 texels (PRM p.267, p.283) */
#define PM2_TEX_ALIGN		64

/* Widths of the partial products (PRM Appendix C, p.283) */
static const GLushort pm2_pp_widths[] = {
   32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 384, 416, 448, 512, 544,
   576, 640, 768, 800, 832, 896, 1024, 1056, 1088, 1152, 1280, 1536, 1568,
   1600, 1664, 1792, 2048,
};

/* Smallest partial product width of at least w, 0 if none */
GLuint
pm2_pp_width(GLuint w)
{
   GLuint i;

   for (i = 0; i < ARRAY_SIZE(pm2_pp_widths); i++)
      if (pm2_pp_widths[i] >= w)
         return pm2_pp_widths[i];
   return 0;
}


/* ================================================================
 * Formats
 */

static mesa_format
pm2_choose_format(struct gl_context *ctx, GLenum target,
                  GLint internalFormat, GLenum srcFormat, GLenum srcType)
{
   const GLint depth = PM2_CONTEXT(ctx)->texture_depth;
   const GLboolean pm3 = PM2_CONTEXT(ctx)->pm3;

   switch (internalFormat) {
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
   case GL_LUMINANCE4_ALPHA4:
      if (pm3)
         return MESA_FORMAT_L4A4_UNORM;
      FALLTHROUGH;
   case 2:
   case GL_LUMINANCE_ALPHA:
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
   case 3:
   case GL_RGB:
   case GL_COMPRESSED_RGB:
      return depth == DRI_CONF_TEXTURE_DEPTH_32 ?
             MESA_FORMAT_B8G8R8X8_UNORM : MESA_FORMAT_B5G6R5_UNORM;
   case GL_R3_G3_B2:
      if (pm3)
         return MESA_FORMAT_B2G3R3_UNORM;
      FALLTHROUGH;
   case GL_RGB4:
   case GL_RGB5:
      return MESA_FORMAT_B5G6R5_UNORM;
   case GL_RGB8:
   case GL_RGB10:
   case GL_RGB12:
   case GL_RGB16:
      return depth == DRI_CONF_TEXTURE_DEPTH_FORCE_16 ?
             MESA_FORMAT_B5G6R5_UNORM : MESA_FORMAT_B8G8R8X8_UNORM;
   case 4:
   case GL_RGBA:
   case GL_COMPRESSED_RGBA:
      /* unsized RGBA in 16 bits at 16 bpp: half the memory and texel reads */
      if (srcFormat == GL_BGRA && srcType == GL_UNSIGNED_SHORT_1_5_5_5_REV)
         return MESA_FORMAT_B5G5R5A1_UNORM;
      return depth == DRI_CONF_TEXTURE_DEPTH_32 ?
             MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;
   case GL_RGBA2:
   case GL_RGBA4:
      return MESA_FORMAT_B4G4R4A4_UNORM;
   case GL_RGB5_A1:
      return MESA_FORMAT_B5G5R5A1_UNORM;
   case GL_RGBA8:
   case GL_RGB10_A2:
   case GL_RGBA12:
   case GL_RGBA16:
      return depth == DRI_CONF_TEXTURE_DEPTH_FORCE_16 ?
             MESA_FORMAT_B4G4R4A4_UNORM : MESA_FORMAT_B8G8R8A8_UNORM;
   default:
      /* sampled by swrast */
      return _mesa_choose_tex_format(ctx, target, internalFormat,
                                     srcFormat, srcType);
   }
}

/* The Permedia 3 adds 8 bit L4A4 and B2G3R3 */
static mesa_format
pm2ChooseTextureFormat(struct gl_context *ctx, GLenum target,
                       GLint internalFormat, GLenum srcFormat, GLenum srcType)
{
   return pm2_choose_format(ctx, target, internalFormat, srcFormat, srcType);
}

/* Hardware layout of a Mesa format, GL_FALSE if the hardware can not sample it */
static GLboolean
pm2_tex_format(pm2TexObj *t, mesa_format format)
{
   t->no_alpha = GL_FALSE;
   switch (format) {
   case MESA_FORMAT_B5G6R5_UNORM:
      t->hw_format = PM2_FMT_565;
      t->no_alpha = GL_TRUE;
      t->cpp = 2;
      break;
   case MESA_FORMAT_B4G4R4A4_UNORM:
      t->hw_format = PM2_FMT_4444;
      t->cpp = 2;
      break;
   case MESA_FORMAT_B5G5R5A1_UNORM:
      t->hw_format = PM2_FMT_5551;
      t->cpp = 2;
      break;
   case MESA_FORMAT_B8G8R8X8_UNORM:
      t->no_alpha = GL_TRUE;
      FALLTHROUGH;
   case MESA_FORMAT_B8G8R8A8_UNORM:
   case MESA_FORMAT_A_UNORM8:
   case MESA_FORMAT_L_UNORM8:
   case MESA_FORMAT_LA_UNORM8:
   case MESA_FORMAT_I_UNORM8:
      t->hw_format = PM2_FMT_8888;
      t->cpp = 4;
      break;
   default:
      return GL_FALSE;
   }
   t->texel_size = t->cpp == 2 ? PM2_TEXEL_16 : PM2_TEXEL_32;
   return GL_TRUE;
}

/* One row in the little-endian hardware layout */
static void
pm2_tex_convert_row(GLubyte *dst, const GLubyte *src, GLuint n,
                    mesa_format format, GLboolean pm3)
{
   GLuint i;

   /* Permedia 3: luminance, intensity, alpha texels as stored by Mesa,
    * the x888 byte is read as alpha (Windows driver writes 0xff)
    */
   if (pm3 && format == MESA_FORMAT_B8G8R8X8_UNORM) {
      for (i = 0; i < n; i++) {
         uint32_t v;

         memcpy(&v, src + 4 * i, 4);
         v = util_cpu_to_le32(util_le32_to_cpu(v) | 0xff000000);
         memcpy(dst + 4 * i, &v, 4);
      }
      return;
   }
   if (pm3 && _mesa_get_format_bytes(format) <= 2 && !UTIL_ARCH_BIG_ENDIAN) {
      memcpy(dst, src, (size_t) n * _mesa_get_format_bytes(format));
      return;
   }

   switch (format) {
   case MESA_FORMAT_A_UNORM8:
   case MESA_FORMAT_L_UNORM8:
   case MESA_FORMAT_I_UNORM8:
   case MESA_FORMAT_LA_UNORM8:
      for (i = 0; i < n; i++) {
         GLuint l, a, v;

         switch (format) {
         case MESA_FORMAT_A_UNORM8:
            /* the color is 1 so modulate and decal see the fragment color */
            l = 0xff;
            a = src[i];
            break;
         case MESA_FORMAT_L_UNORM8:
            l = src[i];
            a = 0xff;
            break;
         case MESA_FORMAT_I_UNORM8:
            l = a = src[i];
            break;
         default:
            l = src[2 * i];
            a = src[2 * i + 1];
            break;
         }
         v = util_cpu_to_le32((a << 24) | (l << 16) | (l << 8) | l);
         memcpy(dst + 4 * i, &v, 4);
      }
      break;
   default:
      if (UTIL_ARCH_BIG_ENDIAN) {
         const GLuint cpp = _mesa_get_format_bytes(format);

         for (i = 0; i < n; i++) {
            if (cpp == 1) {
               dst[i] = src[i];
            } else if (cpp == 2) {
               uint16_t v;

               memcpy(&v, src + 2 * i, 2);
               v = util_bswap16(v);
               memcpy(dst + 2 * i, &v, 2);
            } else {
               uint32_t v;

               memcpy(&v, src + 4 * i, 4);
               v = util_bswap32(v);
               memcpy(dst + 4 * i, &v, 4);
            }
         }
      } else {
         memcpy(dst, src, (size_t) n * _mesa_get_format_bytes(format));
      }
      break;
   }
}


/* ================================================================
 * Level layout and upload
 */

/*
 * Permedia 3 3D texture: the base level in linear slices plus the slice
 * read after the last one (glint_drm.h), each dimension at least 2 texels
 * by repetition, which samples the same
 */
static GLboolean
pm3_tex_layout3d(pm2TexObj *t, const struct gl_texture_image *img,
                 GLuint wl, GLuint hl)
{
   struct pm2_tex_level *l = &t->level[0];
   GLuint dl;

   if (t->hw_type || !util_is_power_of_two_nonzero(img->Depth) ||
       img->Depth > (1u << PM2_TEX_MAX_LOG2))
      return GL_FALSE;
   dl = util_logbase2(img->Depth);
   t->chain_levels = MIN2(t->base.Attrib.MaxLevel - t->base.Attrib.BaseLevel,
                          (GLint) MAX3(wl, hl, dl)) + 1;
   l->width_log2 = MAX2(wl, 1);
   l->height_log2 = MAX2(hl, 1);
   t->depth_log2 = MAX2(dl, 1);
   l->pitch = 1u << l->width_log2;
   l->subpatch = GL_FALSE;
   l->offset = 0;
   t->first_level = t->base.Attrib.BaseLevel;
   t->num_levels = 1;
   t->size = ALIGN(((1u << t->depth_log2) + 1) * l->pitch *
                   (1u << l->height_log2) * t->cpp, PM2_TEX_ALIGN);
   /* YCbCr samples as RGB */
   t->base_format = t->hw_type ? GL_RGB : img->_BaseFormat;
   return GL_TRUE;
}

/*
 * Lay the levels out from the base level down, each at a partial product
 * pitch.  Returns GL_FALSE if the hardware can not sample the texture.
 */
static GLboolean
pm2_tex_layout(struct gl_context *ctx, pm2TexObj *t)
{
   struct gl_texture_object *tObj = &t->base;
   const GLint base = tObj->Attrib.BaseLevel;
   struct gl_texture_image *img = tObj->Image[0][base];
   GLuint offset = 0, n, wl, hl;
   GLint last;

   const GLboolean pm3 = PM2_CONTEXT(ctx)->pm3;

   t->is3d = pm3 && tObj->Target == GL_TEXTURE_3D;
   if (!img || img->Border || (tObj->Target != GL_TEXTURE_1D &&
                               tObj->Target != GL_TEXTURE_2D && !t->is3d) ||
       !util_is_power_of_two_nonzero(img->Width) ||
       !util_is_power_of_two_nonzero(img->Height) ||
       img->Width > (1u << PM2_TEX_MAX_LOG2) ||
       img->Height > (1u << PM2_TEX_MAX_LOG2) ||
       !(pm3 ? pm3_tex_format(t, img->TexFormat) :
               pm2_tex_format(t, img->TexFormat)))
      return GL_FALSE;

   wl = util_logbase2(img->Width);
   hl = util_logbase2(img->Height);
   if (t->is3d)
      return pm3_tex_layout3d(t, img, wl, hl);
   last = MIN2(tObj->Attrib.MaxLevel, base + (GLint) MAX2(wl, hl));
   last = MIN2(last, base + PM2_MAX_TEXTURE_LEVELS - 1);

   for (n = 0; base + (GLint) n <= last; n++) {
      struct gl_texture_image *li = tObj->Image[0][base + n];
      struct pm2_tex_level *l = &t->level[n];
      const GLuint w = 1u << (wl > n ? wl - n : 0);
      const GLuint h = 1u << (hl > n ? hl - n : 0);

      /* incomplete chains end at the last level of matching size */
      if (!li || li->Width != w || li->Height != h || li->TexFormat != img->TexFormat)
         break;
      l->width_log2 = util_logbase2(w);
      l->height_log2 = util_logbase2(h);
      /* Permedia 3: patch2 map widths are taken down to 8 (8 bit) or 4 texels */
      l->pitch = pm3 ? ALIGN(w, t->cpp == 1 ? 8 : 4) : pm2_pp_width(w);
      /* whole patches only: smaller levels would pad to 32x32 texels */
      l->subpatch = !pm3 && PM2_CONTEXT(ctx)->subpatch && w >= 32 && h >= 32;
      l->offset = offset;
      /* Permedia 3: levels are read as at least 2x2 texels */
      offset = ALIGN(offset + l->pitch * (pm3 ? MAX2(h, 2) : h) * t->cpp,
                     PM2_TEX_ALIGN);
   }

   t->first_level = base;
   t->num_levels = n;
   t->size = offset;
   /* YCbCr samples as RGB */
   t->base_format = t->hw_type ? GL_RGB : img->_BaseFormat;
   return n > 0;
}

/* Index bits of a coordinate inside a patch: s in the even, t in the odd bits */
static GLuint
pm2_morton5(GLuint v)
{
   return (v & 1) | (v & 2) << 1 | (v & 4) << 2 | (v & 8) << 3 | (v & 16) << 4;
}

/*
 * Scatter a converted row into a subpatched level (measured layout, see
 * glint_drm.h): 32x32 texel patches row by row, Morton order inside.
 */
static void
pm2_tex_subpatch_row(GLubyte *level, const GLubyte *row, GLuint y, GLuint w,
                     GLuint pitch, GLuint cpp)
{
   const GLubyte *src = row;
   GLubyte *rowbase = level + ((size_t) (y >> 5) * 32 * pitch +
                               (pm2_morton5(y & 31) << 1)) * cpp;
   GLuint x;

   for (x = 0; x < w; x++, src += cpp)
      memcpy(rowbase + ((size_t) (x >> 5) * 1024 + pm2_morton5(x & 31)) * cpp,
             src, cpp);
}

/*
 * Permedia 3 2x2 texel patches (TextureMapWidth layout 3, the Windows
 * OpenGL driver's patch2 writer): texel (x, y) of a pitch texels wide
 * level at (y & ~1) * pitch + (y & 1) * 2 + (x & ~1) * 2 + (x & 1).
 * 1 texel wide or high levels are repeated into the 2x2 texels read.
 */
static void
pm3_tex_patch2_level(GLubyte *dst, GLubyte *lin, GLuint w, GLuint h,
                     GLuint pitch, GLuint cpp)
{
   const size_t rowb = (size_t) pitch * cpp;
   GLuint x, y;

   if (w == 1)
      for (y = 0; y < h; y++)
         memcpy(lin + y * rowb + cpp, lin + y * rowb, cpp);
   if (h == 1)
      memcpy(lin + rowb, lin, rowb);
   w = MAX2(w, 2);
   h = MAX2(h, 2);
   for (y = 0; y < h; y++)
      for (x = 0; x < w; x += 2)
         memcpy(dst + ((size_t) (y & ~1u) * pitch + (y & 1) * 2 + x * 2) * cpp,
                lin + y * rowb + (size_t) x * cpp, 2 * cpp);
}

/*
 * 3D base level into linear slices: 1 texel wide, high or deep images
 * repeated to the stored 2, slice 0 again after the last
 */
static GLboolean
pm3_tex_upload3d(struct gl_context *ctx, pm2TexObj *t, GLubyte *map)
{
   struct gl_texture_image *img = t->base.Image[0][t->first_level];
   const struct pm2_tex_level *l = &t->level[0];
   const GLuint h = 1u << l->height_log2, d = 1u << t->depth_log2;
   const size_t rowb = (size_t) l->pitch * t->cpp, sliceb = rowb * h;
   GLuint x, y, z;

   for (z = 0; z <= d; z++) {
      GLubyte *dst = map + z * sliceb, *src;
      GLint stride;

      ctx->Driver.MapTextureImage(ctx, img, z % img->Depth, 0, 0, img->Width,
                                  img->Height, GL_MAP_READ_BIT, &src, &stride);
      if (!src)
         return GL_FALSE;
      for (y = 0; y < h; y++) {
         GLubyte *row = dst + y * rowb;

         pm2_tex_convert_row(row, src + (size_t) (y % img->Height) * stride,
                             img->Width, img->TexFormat, GL_TRUE);
         for (x = img->Width; x < l->pitch; x++)
            memcpy(row + x * t->cpp, row, t->cpp);
      }
      ctx->Driver.UnmapTextureImage(ctx, img, z % img->Depth);
   }
   return GL_TRUE;
}

/*
 * Permedia 3: bytes of the staged texture at offset into the buffer by
 * TEXUPLOAD packets, written by the engine in stream order (90 MB/s by
 * bus master DMA against 80 MB/s of CPU writes at full load,
 * tools/pm3-drm-test 27, tools/gl-texupload-bench)
 */
static GLboolean
pm3_tex_upload_dma(pm2ContextPtr pm2, pm2TexObj *t, const GLubyte *staging,
                   GLuint offset, GLuint bytes)
{
   const GLuint hdr = sizeof(struct drm_glint_pkt_texupload) / 4;
   const GLubyte *src = staging + offset;
   GLuint left = bytes / 4;

   while (left) {
      const GLuint n = MIN2(left, PM2_PKT_MAX_NDW - hdr);
      struct drm_glint_pkt_texupload *up;
      uint32_t *p;
      int bi;

      if (pm2->cmdbuf.used + 1 + hdr + n > PM2_CMDBUF_FLUSH_DWORDS)
         pm2FlushCmdBuf(pm2);
      bi = pm2AddBo(pm2, t->bo, GLINT_SUBMIT_BO_WRITE);
      p = bi < 0 ? NULL : pm2_cmdbuf_packet(&pm2->cmdbuf, GLINT_PKT_TEXUPLOAD, hdr + n);
      if (!p)
         return GL_FALSE;
      up = (struct drm_glint_pkt_texupload *) p;
      memset(up, 0, sizeof(*up));
      up->bo = bi;
      up->offset = offset;
      memcpy(p + hdr, src, n * 4);
      src += n * 4;
      offset += n * 4;
      left -= n;
   }
   /* the kernel leaves the engine reset, the texture packet invalidates the cache */
   pm2->dirty = PM2_UPLOAD_ALL;
   pm2->tex_level = -1;
   pm2->slot_gen++;
   return GL_TRUE;
}

static GLboolean
pm2_tex_upload(pm2ContextPtr pm2, pm2TexObj *t)
{
   struct gl_context *ctx = &pm2->glCtx;
   GLubyte *map, *row = NULL;
   GLuint n, y;

   /* Permedia 3 uploads by the engine after earlier reads: no busy wait */
   if (!t->bo || t->bo->size < t->size ||
       (!pm2->pm3 && (pm2_cmdbuf_references(&pm2->cmdbuf, t->bo) ||
                      pm2_bo_busy(t->bo)))) {
      struct pm2_bo *bo = pm2_bo_create(&pm2->screen->bom,
                                        ALIGN(t->size, 4096),
                                        GLINT_GEM_DOMAIN_VRAM);
      if (!bo)
         return GL_FALSE;
      pm2_bo_reference(&t->bo, NULL);
      t->bo = bo;
   }

   /* Permedia 3: the levels are laid out in system memory, then uploaded */
   map = pm2->pm3 ? malloc(t->size) : pm2_bo_map(t->bo);
   if (!map)
      return GL_FALSE;
   if (t->is3d) {
      const struct pm2_tex_level *l = &t->level[0];
      GLboolean ok = pm3_tex_upload3d(ctx, t, map) &&
                     pm3_tex_upload_dma(pm2, t, map, 0, ((1u << t->depth_log2) + 1) *
                                        l->pitch * (1u << l->height_log2) * t->cpp);

      free(map);
      t->dirty = !ok;
      return ok;
   }

   for (n = 0; n < t->num_levels; n++) {
      struct gl_texture_image *img = t->base.Image[0][t->first_level + n];
      const struct pm2_tex_level *l = &t->level[n];
      GLubyte *src;
      GLint stride;

      ctx->Driver.MapTextureImage(ctx, img, 0, 0, 0, img->Width, img->Height,
                                  GL_MAP_READ_BIT, &src, &stride);
      if (!src) {
         free(row);
         if (pm2->pm3)
            free(map);
         return GL_FALSE;
      }
      if (l->subpatch && !row) {
         row = malloc((size_t) img->Width * t->cpp);
         if (!row) {
            ctx->Driver.UnmapTextureImage(ctx, img, 0);
            return GL_FALSE;
         }
      }
      /* Permedia 3: linear rows in system memory, patched below */
      if (pm2->pm3) {
         free(row);
         row = malloc((size_t) l->pitch * MAX2(img->Height, 2) * t->cpp);
         if (!row) {
            ctx->Driver.UnmapTextureImage(ctx, img, 0);
            free(map);
            return GL_FALSE;
         }
      }
      for (y = 0; y < img->Height; y++) {
         if (pm2->pm3) {
            pm2_tex_convert_row(row + (size_t) y * l->pitch * t->cpp,
                                src + (size_t) y * stride, img->Width,
                                img->TexFormat, GL_TRUE);
         } else if (l->subpatch) {
            pm2_tex_convert_row(row, src + (size_t) y * stride, img->Width,
                                img->TexFormat, GL_FALSE);
            pm2_tex_subpatch_row(map + l->offset, row, y, img->Width,
                                 l->pitch, t->cpp);
         } else {
            pm2_tex_convert_row(map + l->offset + (size_t) y * l->pitch * t->cpp,
                                src + (size_t) y * stride, img->Width,
                                img->TexFormat, GL_FALSE);
         }
      }
      ctx->Driver.UnmapTextureImage(ctx, img, 0);
      if (pm2->pm3)
         pm3_tex_patch2_level(map + l->offset, row, img->Width, img->Height,
                              l->pitch, t->cpp);
   }
   free(row);
   if (pm2->pm3) {
      GLboolean ok = GL_TRUE;

      for (n = 0; n < t->num_levels && ok; n++) {
         const struct pm2_tex_level *l = &t->level[n];

         ok = pm3_tex_upload_dma(pm2, t, map, l->offset, l->pitch *
                                 MAX2(1u << l->height_log2, 2) * t->cpp);
      }
      free(map);
      if (!ok)
         return GL_FALSE;
   }

   if (PM2_DEBUG & DEBUG_TEX) {
      GLuint sp = 0;

      for (n = 0; n < t->num_levels; n++)
         sp += t->level[n].subpatch;
      fprintf(stderr, "permedia: uploaded %u levels (%u subpatched), %u bytes\n",
              t->num_levels, sp, t->size);
   }
   t->dirty = GL_FALSE;
   return GL_TRUE;
}


/* ================================================================
 * Texture state
 */

static GLboolean
pm2_tex_env(const struct gl_context *ctx, const pm2TexObj *t, GLuint *tcm)
{
   switch (ctx->Texture.FixedFuncUnit[0].EnvMode) {
   case GL_MODULATE:
      *tcm = PM2_TCM_ENABLE | PM2_TCM_MODULATE;
      return GL_TRUE;
   case GL_REPLACE:
      switch (t->base_format) {
      case GL_RGB:
      case GL_LUMINANCE:
         /* the texel alpha is 1: decal gives the texel color, vertex alpha */
         *tcm = PM2_TCM_ENABLE | PM2_TCM_DECAL;
         return GL_TRUE;
      case GL_RGBA:
      case GL_LUMINANCE_ALPHA:
      case GL_INTENSITY:
         *tcm = PM2_TCM_ENABLE | PM2_TCM_COPY;
         return GL_TRUE;
      default:
         return GL_FALSE;
      }
   case GL_DECAL:
      *tcm = PM2_TCM_ENABLE | PM2_TCM_DECAL;
      return GL_TRUE;
   default:
      return GL_FALSE;
   }
}

static GLuint
pm2_tex_wrap(GLenum wrap)
{
   switch (wrap) {
   case GL_REPEAT:		return PM2_TRM_REPEAT;
   case GL_MIRRORED_REPEAT:	return PM2_TRM_MIRROR;
   default:			return PM2_TRM_CLAMP;
   }
}

/*
 * Validate and upload the texture of unit 0 and derive its state.  Returns
 * GL_FALSE if texturing needs software rasterization.
 */
GLboolean
pm2UpdateTexture(pm2ContextPtr pm2)
{
   struct gl_context *ctx = &pm2->glCtx;
   struct gl_texture_object *tObj = ctx->Texture.Unit[0]._Current;
   const struct pm2_bo *old_bo = pm2->tex ? pm2->tex->bo : NULL;
   const GLuint old_wrap = pm2->tex_wrap;
   const struct gl_sampler_object *samp;
   GLuint tcm = 0;
   pm2TexObj *t;

   pm2->tex_enabled = GL_FALSE;
   pm2->hw.texture_address_mode = 0;
   pm2->hw.texture_color_mode = 0;
   pm2->hw.texture_data_format = 0;
   FALLBACK(pm2, PM2_FALLBACK_TEXENV, GL_FALSE);
   FALLBACK(pm2, PM2_FALLBACK_TEXLOD, GL_FALSE);

   if (pm2->pm3)
      return pm3UpdateTextures(pm2);

   if (!tObj || !(ctx->Texture._EnabledCoordUnits & 1)) {
      pm2->tex = NULL;
      return GL_TRUE;
   }

   t = pm2_texture(tObj);
   pm2->tex = t;

   if (t->dirty || !t->bo)
      t->hw_ok = pm2_tex_layout(ctx, t) && pm2_tex_upload(pm2, t);
   if (!t->hw_ok)
      return GL_FALSE;

   if (!pm2_tex_env(ctx, t, &tcm)) {
      FALLBACK(pm2, PM2_FALLBACK_TEXENV, GL_TRUE);
      return GL_TRUE;
   }

   samp = _mesa_get_samplerobj(ctx, 0);
   pm2->tex_min_linear = samp->Attrib.MinFilter == GL_LINEAR ||
                         samp->Attrib.MinFilter == GL_LINEAR_MIPMAP_NEAREST ||
                         samp->Attrib.MinFilter == GL_LINEAR_MIPMAP_LINEAR;
   pm2->tex_mag_linear = samp->Attrib.MagFilter == GL_LINEAR;
   pm2->tex_mipmap = samp->Attrib.MinFilter != GL_NEAREST &&
                     samp->Attrib.MinFilter != GL_LINEAR && t->num_levels > 1;
   pm2->tex_min_lod = samp->Attrib.MinLod;
   pm2->tex_max_lod = samp->Attrib.MaxLod;
   pm2->tex_lod_bias = samp->Attrib.LodBias +
                       ctx->Texture.Unit[0].LodBias;
   pm2->tex_lod = pm2->tex_mipmap ||
                  pm2->tex_min_linear != pm2->tex_mag_linear;

   /*
    * One level per primitive approximates the interpolation between levels,
    * a fractional LOD clamp asks for the blend itself (GL 1.2 3.8.8)
    */
   if (pm2->tex_mipmap &&
       (samp->Attrib.MinFilter == GL_LINEAR_MIPMAP_LINEAR ||
        samp->Attrib.MinFilter == GL_NEAREST_MIPMAP_LINEAR) &&
       (samp->Attrib.MinLod != floorf(samp->Attrib.MinLod) ||
        samp->Attrib.MaxLod != floorf(samp->Attrib.MaxLod)))
      FALLBACK(pm2, PM2_FALLBACK_TEXLOD, GL_TRUE);
   pm2->tex_wrap = (pm2_tex_wrap(samp->Attrib.WrapS) << PM2_TRM_SWRAP_SHIFT) |
                   (pm2_tex_wrap(samp->Attrib.WrapT) << PM2_TRM_TWRAP_SHIFT);
   pm2->tex_period_s = samp->Attrib.WrapS == GL_REPEAT ? 1.0f : 0.0f;
   pm2->tex_period_t = samp->Attrib.WrapT == GL_REPEAT ? 1.0f : 0.0f;
   pm2->tex_level0_w = 1u << t->level[0].width_log2;
   pm2->tex_level0_h = 1u << t->level[0].height_log2;

   /* without LOD the base level with the magnification filter */
   if (!pm2->tex_lod) {
      pm2->tex_want_level = 0;
      pm2->tex_want_bilinear = pm2->tex_mag_linear;
   } else if (pm2->tex_want_level >= (GLint) t->num_levels) {
      pm2->tex_want_level = 0;
   }

   pm2->tex_enabled = GL_TRUE;
   pm2->hw.texture_address_mode = PM2_TAM_ENABLE | PM2_TAM_PERSPECTIVE;
   pm2->hw.texture_color_mode = tcm;
   pm2->hw.texture_data_format = PM2_TDF_FORMAT(t->hw_format) | PM2_TDF_RGB |
                                 (t->no_alpha ? PM2_TDF_NOALPHA : 0);

   /* a new buffer, sampler state or filter reaches the TEXTURE packet */
   if (t->bo != old_bo || pm2->tex_wrap != old_wrap ||
       pm2->tex_want_level != pm2->tex_level ||
       pm2->tex_want_bilinear != pm2->tex_bilinear)
      pm2->dirty |= PM2_UPLOAD_TEX;
   return GL_TRUE;
}

/* Lay out and upload a texture whose images changed, GL_FALSE if swrast samples it */
GLboolean
pm2_tex_validate(pm2ContextPtr pm2, pm2TexObj *t)
{
   if (t->dirty || !t->bo)
      t->hw_ok = pm2_tex_layout(&pm2->glCtx, t) && pm2_tex_upload(pm2, t);
   return t->hw_ok;
}

/* TEXTURE packet of the level and filter the next primitive needs */
void
pm2EmitTexture(pm2ContextPtr pm2)
{
   struct drm_glint_pkt_pm2_texture *pkt;
   pm2TexObj *t = pm2->tex;
   const struct pm2_tex_level *l;
   int bi;

   if (pm2->pm3) {
      pm3EmitTexture(pm2);
      return;
   }

   pkt = (struct drm_glint_pkt_pm2_texture *)
         pm2_cmdbuf_packet(&pm2->cmdbuf, GLINT_PKT_PM2_TEXTURE,
                           sizeof(*pkt) / 4);
   if (!pkt)
      return;
   memset(pkt, 0, sizeof(*pkt));

   if (!pm2->tex_enabled || !t || !t->bo) {
      pkt->bo = GLINT_NO_BO;
      pm2->tex_level = -1;
      return;
   }

   l = &t->level[pm2->tex_want_level];
   bi = pm2_cmdbuf_add_bo(&pm2->cmdbuf, t->bo, GLINT_SUBMIT_BO_READ);
   if (bi < 0) {
      pkt->bo = GLINT_NO_BO;
      pm2->tex_level = -1;
      return;
   }
   pkt->bo = bi;
   pkt->offset = l->offset;
   pkt->read_mode = PM2_TRM_ENABLE | pm2->tex_wrap |
                    (l->width_log2 << PM2_TRM_WIDTH_SHIFT) |
                    (l->height_log2 << PM2_TRM_HEIGHT_SHIFT) |
                    (pm2->tex_want_bilinear ? PM2_TRM_BILINEAR : 0);
   pkt->map_format = t->texel_size << PM2_TMF_TEXEL_SIZE_SHIFT |
                     (l->subpatch ? PM2_TMF_SUBPATCH : 0);
   pkt->pitch = l->pitch;

   pm2->tex_level = pm2->tex_want_level;
   pm2->tex_bilinear = pm2->tex_want_bilinear;

   /* texel units of the bound level, see PM2_DELTA_ST_UNIT */
   pm2->tex_scale_s = (GLfloat) (1u << l->width_log2);
   pm2->tex_scale_t = (GLfloat) (1u << l->height_log2);
   pm2->tex_off_s = pm2->tex_off_t = 0.0f;
   pm2->slot_gen++;
}

/*
 * Bind the level and filter of a primitive's level of detail (GL 1.2
 * 3.8.7-3.8.8, nearest level for the mipmap filters).  Returns GL_TRUE if
 * the bound level or filter changed.
 */
GLboolean
pm2SelectTexLevel(pm2ContextPtr pm2, GLfloat lod)
{
   GLboolean bilinear = pm2->tex_mag_linear;
   GLint level = 0;

   lod = CLAMP(lod + pm2->tex_lod_bias, pm2->tex_min_lod, pm2->tex_max_lod);
   if (lod > 0.0f) {
      bilinear = pm2->tex_min_linear;
      if (pm2->tex_mipmap && lod > 0.5f) {
         level = (GLint) ceilf(lod + 0.5f) - 1;
         level = MIN2(level, (GLint) pm2->tex->num_levels - 1);
      }
   }

   pm2->tex_want_level = level;
   pm2->tex_want_bilinear = bilinear;
   if (level == pm2->tex_level && bilinear == pm2->tex_bilinear)
      return GL_FALSE;

   pm2EmitTexture(pm2);
   return GL_TRUE;
}

/* Texel coordinates of the base level at a vertex */
static void
pm2_vertex_texel(const pm2ContextRec *pm2, const pm2Vertex *v, GLfloat *st)
{
   const GLfloat q = pm2->tex_has_q && v->f[PM2_V_Q] != 0.0f ?
                     v->f[PM2_V_Q] : 1.0f;

   st[0] = v->f[PM2_V_S] / q * pm2->tex_level0_w;
   st[1] = v->f[PM2_V_T] / q * pm2->tex_level0_h;
}

/* Squared texels per pixel along an edge, -1 for a point */
static GLfloat
pm2_edge_rho2(const pm2Vertex *a, const GLfloat *sta, const pm2Vertex *b,
              const GLfloat *stb)
{
   const GLfloat dx = b->f[PM2_V_X] - a->f[PM2_V_X];
   const GLfloat dy = b->f[PM2_V_Y] - a->f[PM2_V_Y];
   const GLfloat ds = stb[0] - sta[0];
   const GLfloat dt = stb[1] - sta[1];
   const GLfloat len2 = dx * dx + dy * dy;

   return len2 > 1e-6f ? (ds * ds + dt * dt) / len2 : -1.0f;
}

/* log2 of the scale factor, from the largest edge ratio (a lower bound of
 * the largest one GL 1.2 3.8.7 allows)
 */
GLfloat
pm2TriangleLod(pm2ContextPtr pm2, const pm2Vertex *v0, const pm2Vertex *v1,
               const pm2Vertex *v2)
{
   GLfloat st0[2], st1[2], st2[2], r;

   pm2_vertex_texel(pm2, v0, st0);
   pm2_vertex_texel(pm2, v1, st1);
   pm2_vertex_texel(pm2, v2, st2);
   r = MAX3(pm2_edge_rho2(v0, st0, v1, st1), pm2_edge_rho2(v1, st1, v2, st2),
            pm2_edge_rho2(v2, st2, v0, st0));
   return r > 0.0f ? 0.5f * log2f(r) : -1.0f;
}

GLfloat
pm2LineLod(pm2ContextPtr pm2, const pm2Vertex *v0, const pm2Vertex *v1)
{
   GLfloat st0[2], st1[2], r;

   pm2_vertex_texel(pm2, v0, st0);
   pm2_vertex_texel(pm2, v1, st1);
   r = pm2_edge_rho2(v0, st0, v1, st1);
   return r > 0.0f ? 0.5f * log2f(r) : -1.0f;
}


/* ================================================================
 * Texture objects
 */

static struct gl_texture_object *
pm2NewTextureObject(struct gl_context *ctx, GLuint name, GLenum target)
{
   pm2TexObj *t = CALLOC_STRUCT(pm2_texture);

   if (!t)
      return NULL;

   _mesa_initialize_texture_object(ctx, &t->base, name, target);
   t->dirty = GL_TRUE;
   return &t->base;
}

static void
pm2DeleteTexture(struct gl_context *ctx, struct gl_texture_object *tObj)
{
   pm2ContextPtr pm2 = PM2_CONTEXT(ctx);
   pm2TexObj *t = pm2_texture(tObj);

   if (pm2->tex == t) {
      pm2->tex = NULL;
      pm2->new_gl_state |= _NEW_TEXTURE_OBJECT;
   }
   /* pending submissions hold their own reference */
   pm2_bo_reference(&t->bo, NULL);
   _mesa_delete_texture_object(ctx, tObj);
}

static void
pm2TexEnv(struct gl_context *ctx, GLenum target, GLenum pname,
          const GLfloat *param)
{
   PM2_CONTEXT(ctx)->new_gl_state |= _NEW_TEXTURE_STATE;
}

/* Every write to a texture image goes through here */
static void
pm2MapTextureImage(struct gl_context *ctx, struct gl_texture_image *texImage,
                   GLuint slice, GLuint x, GLuint y, GLuint w, GLuint h,
                   GLbitfield mode, GLubyte **map, GLint *stride)
{
   if (mode & GL_MAP_WRITE_BIT) {
      pm2_texture(texImage->TexObject)->dirty = GL_TRUE;
      PM2_CONTEXT(ctx)->new_gl_state |= _NEW_TEXTURE_OBJECT;
   }
   _swrast_map_teximage(ctx, texImage, slice, x, y, w, h, mode, map, stride);
}

static GLboolean
pm2AllocTextureImageBuffer(struct gl_context *ctx,
                           struct gl_texture_image *texImage)
{
   pm2_texture(texImage->TexObject)->dirty = GL_TRUE;
   PM2_CONTEXT(ctx)->new_gl_state |= _NEW_TEXTURE_OBJECT;
   return _swrast_alloc_texture_image_buffer(ctx, texImage);
}

static void
pm2TexParameter(struct gl_context *ctx, struct gl_texture_object *tObj,
                GLenum pname)
{
   /* the stored level range follows the base and max level */
   if (pname == GL_TEXTURE_BASE_LEVEL || pname == GL_TEXTURE_MAX_LEVEL)
      pm2_texture(tObj)->dirty = GL_TRUE;
   PM2_CONTEXT(ctx)->new_gl_state |= _NEW_TEXTURE_STATE;
}

void
pm2InitTextureFuncs(struct dd_function_table *functions)
{
   functions->ChooseTextureFormat = pm2ChooseTextureFormat;
   functions->NewTextureObject = pm2NewTextureObject;
   functions->DeleteTexture = pm2DeleteTexture;
   functions->TexEnv = pm2TexEnv;
   functions->TexParameter = pm2TexParameter;
   functions->MapTextureImage = pm2MapTextureImage;
   functions->AllocTextureImageBuffer = pm2AllocTextureImageBuffer;
   functions->GenerateMipmap = _mesa_generate_mipmap;
}
