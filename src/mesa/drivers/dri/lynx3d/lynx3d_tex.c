/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file lynx3d_tex.c
 * Texture objects, formats, the tiled upload into video memory and the
 * texture state (filter, address mode, combine).
 *
 * Formats as the vendor HAL keeps them (D3D-NOTES section 5): ARGB4444,
 * ARGB1555 (bit 15 forced without alpha), RGB565, ARGB8888 on request,
 * CI8 through a grey 565 palette for luminance and DXT1 / DXT3 on the
 * 0720; DXT5 is decoded to 16 bit at upload.  Levels below 8 texels are
 * stored as the 8 x 8 the engine reads, filled by the address mode.
 */

#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/formats.h"
#include "main/macros.h"
#include "main/mipmap.h"
#include "main/samplerobj.h"
#include "main/texformat.h"
#include "main/teximage.h"
#include "main/texobj.h"
#include "swrast/swrast.h"
#include "util/format/u_format_s3tc.h"
#include "util/u_endian.h"
#include "util/u_memory.h"

#include "lynx3d_context.h"
#include "lynx3d_ioctl.h"
#include "lynx3d_state.h"
#include "lynx3d_tex.h"
#include "lynx3d_texlayout.h"

/* Hardware format of a Mesa texture format, ~0u for none */
static uint32_t
lynx3d_hwfmt(mesa_format f)
{
   switch (f) {
   case MESA_FORMAT_B8G8R8A8_UNORM:  return LYNX3D_TEXFMT_ARGB8888;
   case MESA_FORMAT_B4G4R4A4_UNORM:  return LYNX3D_TEXFMT_ARGB4444;
   case MESA_FORMAT_B5G5R5A1_UNORM:
   case MESA_FORMAT_B5G5R5X1_UNORM:  return LYNX3D_TEXFMT_ARGB1555;
   case MESA_FORMAT_B5G6R5_UNORM:    return LYNX3D_TEXFMT_RGB565;
   case MESA_FORMAT_L_UNORM8:        return LYNX3D_TEXFMT_CI8;
   case MESA_FORMAT_RGB_DXT1:
   case MESA_FORMAT_RGBA_DXT1:       return LYNX3D_TEXFMT_DXT1;
   case MESA_FORMAT_RGBA_DXT3:       return LYNX3D_TEXFMT_DXT23;
   case MESA_FORMAT_RGBA_DXT5:       return LYNX3D_TEXFMT_ARGB4444;
   default:                          return ~0u;
   }
}

/* Linear texels or blocks of one level */
struct lynx3d_img {
   unsigned w, h;		/* blocks */
   unsigned bbytes;
   const uint8_t *data;
   unsigned stride;		/* bytes */
};

/* Packed channel layout of the uncompressed formats: shift, bits per channel */
struct lynx3d_chan {
   uint8_t shift[4], bits[4];
};

static const struct lynx3d_chan lynx3d_chans[5] = {
   { { 0, 8, 16, 24 }, { 8, 8, 8, 8 } },	/* 8888 */
   { { 0, 4, 8, 12 }, { 4, 4, 4, 4 } },		/* 4444 */
   { { 0, 5, 10, 15 }, { 5, 5, 5, 1 } },	/* 1555 */
   { { 0, 5, 11, 0 }, { 5, 6, 5, 0 } },		/* 565 */
   { { 0, 0, 0, 0 }, { 8, 0, 0, 0 } },		/* CI8 grey index */
};

static inline uint32_t
lynx3d_ld(const uint8_t *p, unsigned bytes)
{
   if (bytes == 4)
      return *(const uint32_t *) p;
   if (bytes == 2)
      return *(const uint16_t *) p;
   return *p;
}

static inline void
lynx3d_st(uint8_t *p, unsigned bytes, uint32_t v)
{
   if (bytes == 4)
      *(uint32_t *) p = v;
   else if (bytes == 2)
      *(uint16_t *) p = v;
   else
      *p = v;
}

/* Next level by a 2x2 box filter of the packed texels (Caps3D bit 19) */
static uint8_t *
lynx3d_box_level(const struct lynx3d_img *src, uint32_t hwfmt,
                 struct lynx3d_img *dst)
{
   const struct lynx3d_chan *c = &lynx3d_chans[hwfmt];
   const unsigned b = src->bbytes;
   unsigned x, y, k;
   uint8_t *out;

   dst->w = MAX2(src->w / 2, 1);
   dst->h = MAX2(src->h / 2, 1);
   dst->bbytes = b;
   dst->stride = dst->w * b;
   out = malloc((size_t) dst->stride * dst->h);
   if (!out)
      return NULL;

   for (y = 0; y < dst->h; y++) {
      const unsigned y0 = MIN2(2 * y, src->h - 1), y1 = MIN2(2 * y + 1, src->h - 1);

      for (x = 0; x < dst->w; x++) {
         const unsigned x0 = MIN2(2 * x, src->w - 1), x1 = MIN2(2 * x + 1, src->w - 1);
         const uint32_t t[4] = {
            lynx3d_ld(src->data + y0 * src->stride + x0 * b, b),
            lynx3d_ld(src->data + y0 * src->stride + x1 * b, b),
            lynx3d_ld(src->data + y1 * src->stride + x0 * b, b),
            lynx3d_ld(src->data + y1 * src->stride + x1 * b, b),
         };
         uint32_t v = 0;

         for (k = 0; k < 4; k++) {
            const uint32_t m = (1u << c->bits[k]) - 1;

            if (!c->bits[k])
               continue;
            v |= ((((t[0] >> c->shift[k]) & m) + ((t[1] >> c->shift[k]) & m) +
                   ((t[2] >> c->shift[k]) & m) + ((t[3] >> c->shift[k]) & m) + 2) >> 2)
                 << c->shift[k];
         }
         lynx3d_st(out + y * dst->stride + x * b, b, v);
      }
   }
   dst->data = out;
   return out;
}

/* Block index of a hardware block for a source of n blocks: the address mode fills */
static inline unsigned
lynx3d_wrap_index(unsigned x, unsigned n, unsigned wrap)
{
   unsigned m;

   if (x < n)
      return x;
   switch (wrap) {
   case LYNX3D_WRAP_REPEAT:
      return x % n;
   case LYNX3D_WRAP_MIRROR:
      m = x % (2 * n);
      return m < n ? m : 2 * n - 1 - m;
   default:
      return n - 1;
   }
}

/*
 * Block rows [y0, y1) of one level, tiled (or linear with Caps3D bit 9),
 * to dst holding the level's bytes from base on
 */
static void
lynx3d_store_blocks(const struct lynx3d_context *lmesa, const struct lynx3d_tex_obj *t,
                    const struct lynx3d_img *src, const struct lynx3d_level_layout *l,
                    unsigned y0, unsigned y1, uint8_t *dst, uint32_t base)
{
   const bool retile = lmesa->screen->q.retile;
   const unsigned b = l->bbytes;
   const uint32_t set = t->white ? (t->hwfmt == LYNX3D_TEXFMT_ARGB8888 ? 0x00ffffff : 0x0fff) :
                        t->opaque ? 0x8000 : 0;
   const bool swap = UTIL_ARCH_BIG_ENDIAN && b > 1 && t->hwfmt < LYNX3D_TEXFMT_CI8;
   unsigned x, y;

   dst -= base;
   for (y = y0; y < y1; y++) {
      const uint8_t *row = src->data +
         (size_t) lynx3d_wrap_index(y, src->h, t->wrap) * src->stride;

      for (x = 0; x < l->bx; x++) {
         const uint8_t *s = row + lynx3d_wrap_index(x, src->w, t->wrap) * b;
         uint8_t *d = dst + (retile ? lynx3d_block_offset(l, x, y) : (y * l->bx + x) * b);

         if (b > 4) {
            memcpy(d, s, b);
         } else {
            uint32_t v = lynx3d_ld(s, b) | set;

            if (swap)
               v = b == 4 ? util_bswap32(v) : util_bswap16(v);
            lynx3d_st(d, b, v);
         }
      }
   }
}

/* Contiguous unit of a level: a tile row (tiled) or a block row (linear) */
static inline unsigned
lynx3d_unit_rows(const struct lynx3d_context *lmesa, const struct lynx3d_level_layout *l)
{
   return lmesa->screen->q.retile ? l->th : 1;
}

/*
 * Texel rows [y0, y1) of a level by UPLOAD packets: whole tile rows tiled
 * into staging chunks (from the GL image, no VRAM reads)
 */
static bool
lynx3d_upload_rows(struct lynx3d_context *lmesa, const struct lynx3d_tex_obj *t,
                   const struct lynx3d_img *src, unsigned level, unsigned y0,
                   unsigned y1)
{
   const struct lynx3d_level_layout l =
      lynx3d_level_layout(t->hwfmt, t->log2w, t->log2h, level);
   const unsigned unit = lynx3d_unit_rows(lmesa, &l);
   const uint32_t unit_bytes = l.bx * unit * l.bbytes;
   const unsigned per_chunk = MAX2(LYNX3D_STAGING_SIZE / unit_bytes, 1);
   const unsigned by0 = y0 / l.bw, by1 = y1 == ~0u ? l.h / l.bw : (y1 + l.bw - 1) / l.bw;
   unsigned u = by0 / unit;
   const unsigned u1 = MIN2((by1 + unit - 1) / unit, l.h / l.bw / unit);

   while (u < u1) {
      const unsigned n = MIN2(u1 - u, per_chunk);
      unsigned staging;
      uint32_t offset;
      uint8_t *p = lynx3dStagingAlloc(lmesa, n * unit_bytes, &staging, &offset);

      if (!p)
         return false;
      lynx3d_store_blocks(lmesa, t, src, &l, u * unit, (u + n) * unit, p, u * unit_bytes);
      if (!lynx3dUpload(lmesa, staging, offset, t->bo, t->offsets[level] + u * unit_bytes,
                        n * unit_bytes))
         return false;
      u += n;
   }
   return true;
}

/* One level, direct path */
static void
lynx3d_store_level(const struct lynx3d_context *lmesa, const struct lynx3d_tex_obj *t,
                   const struct lynx3d_img *src, unsigned level, uint8_t *map)
{
   const struct lynx3d_level_layout l =
      lynx3d_level_layout(t->hwfmt, t->log2w, t->log2h, level);

   lynx3d_store_blocks(lmesa, t, src, &l, 0, l.h / l.bw, map + t->offsets[level], 0);
}

/* Grey RGB565 palette of CI8 luminance textures */
void
lynx3d_grey_palette(uint32_t *pal)
{
   unsigned i;

   for (i = 0; i < LYNX3D_PALETTE_DWORDS; i++)
      pal[i] = LYNX3D_PACK565(2 * i, 2 * i, 2 * i) |
               (uint32_t) LYNX3D_PACK565(2 * i + 1, 2 * i + 1, 2 * i + 1) << 16;
}

/* DXT5 to ARGB4444; the decoder writes whole 4x4 blocks */
static uint8_t *
lynx3d_decode_dxt5(const uint8_t *src, unsigned stride, unsigned w, unsigned h,
                   struct lynx3d_img *img)
{
   const unsigned aw = ALIGN(w, 4), ah = ALIGN(h, 4);
   uint8_t *rgba = malloc((size_t) aw * ah * 4);
   uint16_t *out = malloc((size_t) w * h * 2);
   unsigned x, y;

   if (!rgba || !out) {
      free(rgba);
      free(out);
      return NULL;
   }
   util_format_dxt5_rgba_unpack_rgba_8unorm(rgba, aw * 4, src, stride, aw, ah);
   for (y = 0; y < h; y++)
      for (x = 0; x < w; x++) {
         const uint8_t *p = rgba + 4 * (y * aw + x);

         out[y * w + x] = (p[3] >> 4) << 12 | (p[0] >> 4) << 8 | (p[1] >> 4) << 4 |
                          (p[2] >> 4);
      }
   free(rgba);
   img->w = w;
   img->h = h;
   img->bbytes = 2;
   img->stride = w * 2;
   img->data = (const uint8_t *) out;
   return (uint8_t *) out;
}

/* DXT levels below the supplied ones: every other block of the level above */
static uint8_t *
lynx3d_block_level(const struct lynx3d_img *src, struct lynx3d_img *dst)
{
   const unsigned b = src->bbytes;
   unsigned x, y;
   uint8_t *out;

   dst->w = MAX2(src->w / 2, 1);
   dst->h = MAX2(src->h / 2, 1);
   dst->bbytes = b;
   dst->stride = dst->w * b;
   out = malloc((size_t) dst->stride * dst->h);
   if (!out)
      return NULL;
   for (y = 0; y < dst->h; y++)
      for (x = 0; x < dst->w; x++)
         memcpy(out + y * dst->stride + x * b,
                src->data + (size_t) MIN2(2 * y, src->h - 1) * src->stride +
                MIN2(2 * x, src->w - 1) * b, b);
   dst->data = out;
   return out;
}

/*
 * The levels of the chain: the GL images where the state uses them,
 * below the last one (and every level of the halved textures of Caps3D
 * bit 16) box filtered from the level above (Caps3D bit 19), DXT block
 * sampled
 */
static bool
lynx3d_upload_levels(struct lynx3d_context *lmesa, struct lynx3d_tex_obj *t,
                     uint8_t *map, int last)
{
   const bool dma = map == NULL;
   bool changed = false;		/* a level above changed: the generated ones follow */
   struct gl_context *ctx = &lmesa->glCtx;
   const bool half = t->base.Image[0][t->first_level]->WidthLog2 != t->log2w;
   const bool dxt = t->hwfmt >= LYNX3D_TEXFMT_DXT1;
   struct gl_texture_image *mapped = NULL;
   struct lynx3d_img img = { 0 };
   uint8_t *own = NULL;
   bool ok = true;
   unsigned i;

   for (i = 0; i < t->levels && ok; i++) {
      const int gl_level = t->first_level + i;
      struct gl_texture_image *image = NULL, *nmapped = NULL;
      struct lynx3d_img next = { 0 };
      uint8_t *nown = NULL;

      if (i == 0)
         image = t->base.Image[0][gl_level];
      else if (!half && !lmesa->screen->q.half_tex && gl_level <= last)
         image = t->base.Image[0][gl_level];
      /* upload DMA: unchanged levels stay, generated ones unless a source changed */
      bool full = !dma || t->dirty || (!image && changed) || (image && half);
      unsigned y0 = 0, y1 = 0;

      if (dma && !full && image && gl_level < LYNX3D_MAX_LEVELS) {
         y0 = t->sub_y0[gl_level];
         y1 = t->sub_y1[gl_level];
      }
      /* generated levels below unchanged ones stay */
      if (dma && !full && y0 >= y1 && !image)
         break;
      if (full || y0 < y1)
         changed = true;

      if (image) {
         GLubyte *src = NULL;
         GLint stride = 0;
         unsigned bw, bh;

         ctx->Driver.MapTextureImage(ctx, image, 0, 0, 0, image->Width,
                                     image->Height, GL_MAP_READ_BIT, &src, &stride);
         nmapped = image;
         if (!src) {
            ok = false;
         } else if (image->TexFormat == MESA_FORMAT_RGBA_DXT5) {
            nown = lynx3d_decode_dxt5(src, stride, image->Width, image->Height, &next);
            ok = nown != NULL;
         } else {
            _mesa_get_format_block_size(image->TexFormat, &bw, &bh);
            next.w = (image->Width + bw - 1) / bw;
            next.h = (image->Height + bh - 1) / bh;
            next.bbytes = _mesa_get_format_bytes(image->TexFormat);
            next.stride = stride;
            next.data = src;
         }
         if (ok && i == 0 && half) {
            struct lynx3d_img full = next;
            uint8_t *boxed = lynx3d_box_level(&full, t->hwfmt, &next);

            free(nown);
            nown = boxed;
            ok = boxed != NULL;
         }
      } else if (img.data) {
         nown = dxt ? lynx3d_block_level(&img, &next) :
                      lynx3d_box_level(&img, t->hwfmt, &next);
         ok = nown != NULL;
      } else {
         ok = false;
      }

      if (ok && !dma) {
         lynx3d_store_level(lmesa, t, &next, i, map);
      } else if (ok && (full || y0 < y1)) {
         /* levels below 8 rows are replicated: whole */
         if (full || (1u << MAX2((int) t->log2h - (int) i, 0)) < 8) {
            y0 = 0;
            y1 = ~0u;
         }
         ok = lynx3d_upload_rows(lmesa, t, &next, i, y0, y1);
      }

      if (mapped)
         ctx->Driver.UnmapTextureImage(ctx, mapped, 0);
      free(own);
      mapped = nmapped;
      own = nown;
      img = next;
   }
   if (mapped)
      ctx->Driver.UnmapTextureImage(ctx, mapped, 0);
   free(own);
   return ok;
}

/*
 * Bring the video memory copy up to date.  A buffer object still in use
 * by the engine or this batch is replaced instead of waiting for it.
 */
bool
lynx3dUploadTexImages(struct lynx3d_context *lmesa, struct lynx3d_tex_obj *t)
{
   const struct gl_texture_object *tObj = &t->base;
   uint8_t *map;

   const uint32_t size = MAX2(t->total_size, t->min_size);

   if (lmesa->screen->q.upload_dma) {
      bool ok;

      if (t->bo && !t->dirty && !t->sub_dirty)
         return true;
      /* the engine orders the UPLOAD packets after the draws before them */
      if (!t->bo || t->bo->size < size) {
         struct lynx3d_bo *bo = lynx3d_bo_create(&lmesa->screen->bom, ALIGN(size, 4096),
                                                 LYNX3D_GEM_DOMAIN_VRAM);
         if (!bo)
            return false;
         lynx3d_bo_reference(&t->bo, NULL);
         t->bo = bo;
         t->dirty = true;
      }
      ok = lynx3d_upload_levels(lmesa, t, NULL, tObj->_MaxLevel);
      t->dirty = !ok;
      t->sub_dirty = false;
      memset(t->sub_y0, 0, sizeof(t->sub_y0));
      memset(t->sub_y1, 0, sizeof(t->sub_y1));
      return ok;
   }

   if (t->bo && !t->dirty && !t->sub_dirty)
      return true;

   if (!t->bo || t->bo->size < size ||
       lynx3d_cmdbuf_references(&lmesa->cmdbuf, t->bo) ||
       lynx3d_bo_busy(t->bo)) {
      struct lynx3d_bo *bo = lynx3d_bo_create(&lmesa->screen->bom,
                                              ALIGN(size, 4096),
                                              LYNX3D_GEM_DOMAIN_VRAM);
      if (!bo)
         return false;
      lynx3d_bo_reference(&t->bo, NULL);
      t->bo = bo;
   }

   map = lynx3d_bo_map(t->bo);
   if (!map)
      return false;
   memset(map, 0, t->total_size);
   if (!lynx3d_upload_levels(lmesa, t, map, tObj->_MaxLevel))
      return false;

   t->dirty = false;
   t->sub_dirty = false;
   return true;
}

static mesa_format
lynx3dChooseTextureFormat(struct gl_context *ctx, GLenum target,
                          GLint internalFormat, GLenum format, GLenum type)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);
   const struct lynx3d_quirks *q = &lmesa->screen->q;
   const bool do32 = lmesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_32;
   const bool force16 = lmesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_FORCE_16;
   const mesa_format argb = do32 ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B4G4R4A4_UNORM;
   const mesa_format rgb = do32 ? MESA_FORMAT_B8G8R8A8_UNORM : MESA_FORMAT_B5G6R5_UNORM;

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
         return argb;
      }

   case GL_RGBA8:
   case GL_RGB10_A2:
   case GL_RGBA12:
   case GL_RGBA16:
      return force16 ? MESA_FORMAT_B4G4R4A4_UNORM : argb;

   case GL_RGB5_A1:
      return MESA_FORMAT_B5G5R5A1_UNORM;

   case GL_RGBA4:
   case GL_RGBA2:
      return MESA_FORMAT_B4G4R4A4_UNORM;

   case 3:
   case GL_RGB:
   case GL_COMPRESSED_RGB:
   case GL_RGB8:
   case GL_RGB10:
   case GL_RGB12:
   case GL_RGB16:
      return force16 ? MESA_FORMAT_B5G6R5_UNORM : rgb;

   case GL_RGB5:
      return MESA_FORMAT_B5G5R5X1_UNORM;
   case GL_RGB4:
   case GL_R3_G3_B2:
      return MESA_FORMAT_B5G6R5_UNORM;

   /* Luminance through the grey palette on the 0720 */
   case 1:
   case GL_LUMINANCE:
   case GL_LUMINANCE4:
   case GL_LUMINANCE8:
   case GL_LUMINANCE12:
   case GL_LUMINANCE16:
   case GL_COMPRESSED_LUMINANCE:
      return q->ci8 ? MESA_FORMAT_L_UNORM8 : rgb;

   case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
      return q->dxt ? MESA_FORMAT_RGB_DXT1 : rgb;
   case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
      return q->dxt ? MESA_FORMAT_RGBA_DXT1 : argb;
   case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
      return q->dxt ? MESA_FORMAT_RGBA_DXT3 : argb;
   case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
      return q->dxt ? MESA_FORMAT_RGBA_DXT5 : argb;

   default:
      return argb;
   }
}

static struct gl_texture_object *
lynx3dNewTextureObject(struct gl_context *ctx, GLuint name, GLenum target)
{
   struct lynx3d_tex_obj *t = CALLOC_STRUCT(lynx3d_tex_obj);

   if (t == NULL)
      return NULL;

   _mesa_initialize_texture_object(ctx, &t->base, name, target);
   t->dirty = true;
   t->wrap = LYNX3D_WRAP_REPEAT;
   return &t->base;
}

static void
lynx3dDeleteTexture(struct gl_context *ctx, struct gl_texture_object *texObj)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);
   struct lynx3d_tex_obj *t = lynx3d_tex_obj(texObj);

   if (lmesa->tex == t)
      lmesa->tex = NULL;
   /* Pending submissions hold their own reference */
   lynx3d_bo_reference(&t->bo, NULL);
   _mesa_delete_texture_object(ctx, texObj);
}

/* Every write of a texture image comes through here */
static void
lynx3dMapTextureImage(struct gl_context *ctx, struct gl_texture_image *texImage,
                      GLuint slice, GLuint x, GLuint y, GLuint w, GLuint h,
                      GLbitfield mode, GLubyte **map, GLint *stride)
{
   if (mode & GL_MAP_WRITE_BIT) {
      struct lynx3d_tex_obj *t = lynx3d_tex_obj(texImage->TexObject);
      const unsigned l = texImage->Level;

      /* upload DMA re-tiles the touched tile rows only */
      if (!t->dirty && l < LYNX3D_MAX_LEVELS && texImage->Face == 0) {
         if (t->sub_y0[l] >= t->sub_y1[l]) {
            t->sub_y0[l] = y;
            t->sub_y1[l] = y + h;
         } else {
            t->sub_y0[l] = MIN2(t->sub_y0[l], y);
            t->sub_y1[l] = MAX2(t->sub_y1[l], y + h);
         }
         t->sub_dirty = true;
      } else {
         t->dirty = true;
      }
      LYNX3D_CONTEXT(ctx)->NewGLState |= _NEW_TEXTURE;
   }

   _swrast_map_teximage(ctx, texImage, slice, x, y, w, h, mode, map, stride);
}

static GLboolean
lynx3dAllocTextureImageBuffer(struct gl_context *ctx,
                              struct gl_texture_image *texImage)
{
   lynx3d_tex_obj(texImage->TexObject)->dirty = true;
   LYNX3D_CONTEXT(ctx)->NewGLState |= _NEW_TEXTURE;

   return _swrast_alloc_texture_image_buffer(ctx, texImage);
}

/***********************************************************************
 *                         Texture state                               *
 ***********************************************************************/

static bool
lynx3d_is_mipmap_filter(GLenum f)
{
   return f != GL_NEAREST && f != GL_LINEAR;
}

/* CMD0 [13:11] of the GL filters, bilinear where either filter asks for it */
static uint32_t
lynx3d_filter(const struct lynx3d_quirks *q, GLenum min, GLenum mag, bool mip)
{
   uint32_t f;

   switch (min) {
   case GL_NEAREST_MIPMAP_NEAREST: f = LYNX3D_FILTER_MIP_NEAREST; break;
   case GL_LINEAR_MIPMAP_NEAREST:  f = LYNX3D_FILTER_LINEAR_MIP_NEAREST; break;
   case GL_NEAREST_MIPMAP_LINEAR:  f = LYNX3D_FILTER_MIP_LINEAR; break;
   case GL_LINEAR_MIPMAP_LINEAR:   f = LYNX3D_FILTER_TRILINEAR; break;
   case GL_LINEAR:                 f = LYNX3D_FILTER_LINEAR; break;
   default:                        f = LYNX3D_FILTER_NEAREST; break;
   }
   if (!mip)
      f &= 1;
   if (mag == GL_LINEAR)
      f |= 1;
   /* Caps3D bit 15: nearest; bit 17: the mip bits 13:12 off */
   if (!q->bilinear)
      f &= ~1u;
   if (!q->mipmap)
      f &= 1;
   return f;
}

static unsigned
lynx3d_wrap1(GLenum w)
{
   switch (w) {
   case GL_REPEAT:          return LYNX3D_WRAP_REPEAT;
   case GL_MIRRORED_REPEAT: return LYNX3D_WRAP_MIRROR;
   default:                 return LYNX3D_WRAP_CLAMP;
   }
}

/* One mode for both axes: a repeating axis wins, its seams are minor */
static unsigned
lynx3d_wrap(GLenum s, GLenum t)
{
   const unsigned ws = lynx3d_wrap1(s), wt = lynx3d_wrap1(t);

   if (ws == wt)
      return ws;
   return ws != LYNX3D_WRAP_CLAMP ? ws : wt;
}

#define TB(cop, c1, c2, aop, a1, a2) \
   (LYNX3D_TB_COLOR_OP(cop) | LYNX3D_TB_COLOR_ARG1(c1) | LYNX3D_TB_COLOR_ARG2(c2) | \
    LYNX3D_TB_ALPHA_OP(aop) | LYNX3D_TB_ALPHA_ARG1(a1) | LYNX3D_TB_ALPHA_ARG2(a2))

#define T LYNX3D_TA_TEXTURE
#define D LYNX3D_TA_DIFFUSE
#define F LYNX3D_TA_FACTOR

/* One combiner channel of ARB_texture_env_combine, false where DPRC8 lacks it */
static bool
lynx3d_combine1(const struct gl_tex_env_combine_state *c, bool alpha,
                const GLfloat *env, uint32_t *op, uint32_t *a1, uint32_t *a2,
                int *morph)
{
   const GLenum mode = alpha ? c->ModeA : c->ModeRGB;
   const GLenum16 *src = alpha ? c->SourceA : c->SourceRGB;
   const GLenum16 *opd = alpha ? c->OperandA : c->OperandRGB;
   const unsigned shift = alpha ? c->ScaleShiftA : c->ScaleShiftRGB;
   uint32_t arg[3];
   unsigned i, n;

   n = mode == GL_REPLACE ? 1 : mode == GL_INTERPOLATE ? 3 : 2;
   for (i = 0; i < n; i++) {
      switch (src[i]) {
      case GL_TEXTURE:
      case GL_TEXTURE0:
         arg[i] = T;
         break;
      case GL_PRIMARY_COLOR:
      case GL_PREVIOUS:
         arg[i] = D;
         break;
      case GL_CONSTANT: {
         /* the morph alpha replicated: grey constants, one value per stage */
         const int m = (int) (CLAMP(alpha ? env[3] : env[0], 0.0f, 1.0f) * 255.0f + 0.5f);

         if (!alpha && (env[0] != env[1] || env[1] != env[2]))
            return false;
         if (*morph >= 0 && *morph != m)
            return false;
         *morph = m;
         arg[i] = F | (alpha ? 0 : LYNX3D_TA_REPLICATE);
         break;
      }
      default:
         return false;
      }
      switch (opd[i]) {
      case GL_SRC_COLOR:
         break;
      case GL_ONE_MINUS_SRC_COLOR:
         arg[i] |= LYNX3D_TA_COMPLEMENT;
         break;
      case GL_SRC_ALPHA:
         if (!alpha)
            arg[i] |= LYNX3D_TA_REPLICATE;
         break;
      case GL_ONE_MINUS_SRC_ALPHA:
         arg[i] |= LYNX3D_TA_COMPLEMENT | (alpha ? 0 : LYNX3D_TA_REPLICATE);
         break;
      default:
         return false;
      }
   }

   *a1 = arg[0];
   *a2 = n > 1 ? arg[1] : D;
   switch (mode) {
   case GL_REPLACE:
      *op = LYNX3D_TOP_SELECT1;
      return shift == 0;
   case GL_MODULATE:
      *op = LYNX3D_TOP_MODULATE + shift;
      return true;
   case GL_ADD:
      *op = LYNX3D_TOP_ADD;
      return shift == 0;
   case GL_ADD_SIGNED:
      *op = LYNX3D_TOP_ADDSIGNED;
      return shift == 0;
   case GL_INTERPOLATE: {
      /* a0 * a2 + a1 * (1 - a2) with a2 an alpha the blend ops know */
      const uint32_t sel = arg[2] & ~(LYNX3D_TA_COMPLEMENT | LYNX3D_TA_REPLICATE);
      const bool inv = opd[2] == GL_ONE_MINUS_SRC_ALPHA;

      if (shift || (opd[2] != GL_SRC_ALPHA && opd[2] != GL_ONE_MINUS_SRC_ALPHA))
         return false;
      *op = sel == T ? LYNX3D_TOP_BLEND_TEXTURE_ALPHA :
            sel == D ? LYNX3D_TOP_BLEND_DIFFUSE_ALPHA : LYNX3D_TOP_BLEND_FACTOR_ALPHA;
      if (inv) {
         *a1 = arg[1];
         *a2 = arg[0];
      }
      return true;
   }
   default:
      return false;
   }
}

/*
 * DPRC8 (0720) of the texture environment; GL_BLEND is exact for black
 * constants and grey ones on intensity textures, else approximated.
 * Returns false where swrast has to combine.
 */
static bool
lynx3d_texenv_0720(struct lynx3d_context *lmesa, unsigned unit, GLenum base,
                   uint32_t *tb)
{
   struct gl_context *ctx = &lmesa->glCtx;
   const struct gl_fixedfunc_texture_unit *u = &ctx->Texture.FixedFuncUnit[unit];
   const bool rgb = base != GL_ALPHA;
   const bool alpha = base == GL_RGBA || base == GL_ALPHA ||
                      base == GL_LUMINANCE_ALPHA || base == GL_INTENSITY;
   const uint32_t cr = rgb ? T : D, ar = alpha ? T : D;
   const GLfloat *env = u->EnvColor;
   int morph = -1;

   switch (u->EnvMode) {
   case GL_REPLACE:
      *tb = TB(LYNX3D_TOP_SELECT1, cr, D, LYNX3D_TOP_SELECT1, ar, D);
      break;
   case GL_MODULATE:
      *tb = TB(rgb ? LYNX3D_TOP_MODULATE : LYNX3D_TOP_SELECT1, cr, D,
               alpha ? LYNX3D_TOP_MODULATE : LYNX3D_TOP_SELECT1, ar, D);
      break;
   case GL_DECAL:
      *tb = TB(base == GL_RGBA ? LYNX3D_TOP_BLEND_TEXTURE_ALPHA : LYNX3D_TOP_SELECT1,
               T, D, LYNX3D_TOP_SELECT1, D, D);
      break;
   case GL_ADD:
      *tb = TB(rgb ? LYNX3D_TOP_ADD : LYNX3D_TOP_SELECT1, cr, D,
               base == GL_INTENSITY ? LYNX3D_TOP_ADD :
               alpha ? LYNX3D_TOP_MODULATE : LYNX3D_TOP_SELECT1, ar, D);
      break;
   case GL_BLEND: {
      const bool grey = env[0] == env[1] && env[1] == env[2];
      uint32_t cop, c1, aop = alpha ? LYNX3D_TOP_MODULATE : LYNX3D_TOP_SELECT1;
      uint32_t a1 = ar;

      if (!rgb) {
         cop = LYNX3D_TOP_SELECT1;
         c1 = D;
      } else if (env[0] == 0.0f && env[1] == 0.0f && env[2] == 0.0f) {
         cop = LYNX3D_TOP_MODULATE;
         c1 = T | LYNX3D_TA_COMPLEMENT;
      } else if (base == GL_INTENSITY && grey) {
         cop = LYNX3D_TOP_BLEND_TEXTURE_ALPHA;
         c1 = F | LYNX3D_TA_REPLICATE;
         morph = (int) (CLAMP(env[0], 0.0f, 1.0f) * 255.0f + 0.5f);
      } else {
         cop = (env[0] + env[1] + env[2]) >= 1.5f ? LYNX3D_TOP_ADD : LYNX3D_TOP_MODULATE;
         c1 = cop == LYNX3D_TOP_ADD ? T : T | LYNX3D_TA_COMPLEMENT;
      }
      if (base == GL_INTENSITY) {
         const int m = (int) (CLAMP(env[3], 0.0f, 1.0f) * 255.0f + 0.5f);

         if (morph < 0 || morph == m) {
            aop = LYNX3D_TOP_BLEND_TEXTURE_ALPHA;
            a1 = F;
            morph = m;
         } else {
            a1 = T | LYNX3D_TA_COMPLEMENT;
         }
      }
      *tb = TB(cop, c1, D, aop, a1, D);
      break;
   }
   case GL_COMBINE: {
      uint32_t cop, c1, c2, aop, a1, a2;

      if (!lynx3d_combine1(&u->Combine, false, env, &cop, &c1, &c2, &morph) ||
          !lynx3d_combine1(&u->Combine, true, env, &aop, &a1, &a2, &morph))
         return false;
      *tb = TB(cop, c1, c2, aop, a1, a2);
      break;
   }
   default:
      return false;
   }
   lmesa->morph = morph > 0 ? morph : 0;
   return true;
}

/* CMD0 [21:17] (0820, D3D-NOTES "Lynx3D 0820 texture combine") */
static uint32_t
lynx3d_texenv_0820(const struct gl_context *ctx, GLenum base)
{
   switch (ctx->Texture.FixedFuncUnit[0].EnvMode) {
   case GL_REPLACE:
      return base == GL_RGB || base == GL_LUMINANCE ? LYNX3D_C0820_DECALALPHA :
             base == GL_ALPHA ? LYNX3D_C0820_MODULATEALPHA : LYNX3D_C0820_DECAL;
   case GL_DECAL:
      return LYNX3D_C0820_DECALALPHA;
   default:
      /* MODULATE exact; ADD, BLEND and COMBINE approximated by it */
      return LYNX3D_C0820_MODULATEALPHA;
   }
}

#undef T
#undef D
#undef F

/* Level layout of the chain from the GL images, true when it fits */
static bool
lynx3d_set_tex_images(struct lynx3d_context *lmesa, struct lynx3d_tex_obj *t,
                      const struct gl_sampler_object *samp, bool *mip)
{
   const struct lynx3d_quirks *q = &lmesa->screen->q;
   struct gl_texture_object *tObj = &t->base;
   struct gl_texture_image *image;
   unsigned log2w, log2h, levels;
   uint32_t hwfmt;

   t->first_level = tObj->Attrib.BaseLevel;
   image = tObj->Image[0][t->first_level];
   if (!image)
      return false;
   hwfmt = lynx3d_hwfmt(image->TexFormat);
   if (hwfmt == ~0u || image->Border || image->Width > LYNX3D_MAX_TEXTURE_SIZE ||
       image->Height > LYNX3D_MAX_TEXTURE_SIZE ||
       !util_is_power_of_two_nonzero(image->Width) ||
       !util_is_power_of_two_nonzero(image->Height))
      return false;

   log2w = image->WidthLog2;
   log2h = image->HeightLog2;
   *mip = q->mipmap && lynx3d_is_mipmap_filter(samp->Attrib.MinFilter) &&
          tObj->_MaxLevel > t->first_level;
   /* Caps3D bit 16: non mipmapped textures above 8 at half size */
   if (q->half_tex && !*mip && hwfmt < LYNX3D_TEXFMT_DXT1 &&
       log2w > 3 && log2h > 3) {
      log2w--;
      log2h--;
   }
   levels = *mip ? lynx3d_tex_levels(log2w, log2h) : 1;

   if (hwfmt != t->hwfmt || log2w != t->log2w || log2h != t->log2h ||
       levels != t->levels || t->first_level != t->hw_first) {
      t->hw_first = t->first_level;
      t->hwfmt = hwfmt;
      t->log2w = log2w;
      t->log2h = log2h;
      t->levels = levels;
      t->total_size = lynx3d_tex_chain(hwfmt, log2w, log2h, levels, t->offsets);
      t->dirty = true;
   }
   t->palette = hwfmt == LYNX3D_TEXFMT_CI8;
   t->opaque = image->TexFormat == MESA_FORMAT_B5G5R5X1_UNORM;
   t->white = image->_BaseFormat == GL_ALPHA;
   return true;
}

/*
 * LOD bias, CMD2 [8:5]: a 4 bit two's complement level count (INFERRED
 * from the databook's "Hardware LOD calculation will be offset by this
 * register", the board probe decides)
 */
static uint32_t
lynx3d_lod_bias_bits(float bias)
{
   const int b = (int) floorf(CLAMP(bias, -8.0f, 7.0f) + 0.5f);

   return ((uint32_t) b & 0xf) << 5;
}

/* Texture of one unit: images, address mode, CMD0 sampling fields */
static bool
lynx3d_setup_unit(struct lynx3d_context *lmesa, unsigned unit,
                  struct lynx3d_tex_obj **tp, unsigned *wrapp, uint32_t *filterp,
                  bool *mipp)
{
   struct gl_context *ctx = &lmesa->glCtx;
   struct gl_texture_object *tObj = ctx->Texture.Unit[unit]._Current;
   const struct gl_sampler_object *samp = _mesa_get_samplerobj(ctx, unit);
   struct lynx3d_tex_obj *t = lynx3d_tex_obj(tObj);
   unsigned wrap;

   if ((tObj->Target != GL_TEXTURE_1D && tObj->Target != GL_TEXTURE_2D) ||
       !lynx3d_set_tex_images(lmesa, t, samp, mipp))
      return false;
   wrap = lynx3d_wrap(samp->Attrib.WrapS, tObj->Target == GL_TEXTURE_1D ?
                      samp->Attrib.WrapS : samp->Attrib.WrapT);
   if (wrap != t->wrap) {
      t->wrap = wrap;
      if (t->levels > 1 || t->log2w < 3 || t->log2h < 3)
         t->dirty = true;
   }
   *tp = t;
   *wrapp = wrap;
   *filterp = lynx3d_filter(&lmesa->screen->q, samp->Attrib.MinFilter,
                            samp->Attrib.MagFilter, *mipp);
   return true;
}

void
lynx3dUpdateTextureState(struct gl_context *ctx)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);
   const struct lynx3d_quirks *q = &lmesa->screen->q;
   const unsigned units = ctx->Texture._EnabledCoordUnits & (q->tex2 ? 3 : 1);
   struct lynx3d_tex_obj *t, *t2;
   uint32_t filter, filter2, cmd0, tb;
   unsigned wrap, wrap2;
   bool mip, mip2, ok = true;
   GLenum base;

   lmesa->tex = NULL;
   lmesa->tex2 = NULL;
   lmesa->tex_cmd0 = q->cmd2 ? 0 : LYNX3D_C0820_UNTEXTURED;
   lmesa->tex_cmd2 = 0;
   lmesa->tex_blend = 0;
   lmesa->tex2_blend = 0;
   lmesa->morph = 0;
   lmesa->palette_on = false;
   lmesa->dirty |= LYNX3D_UPLOAD_REGS;
   FALLBACK(lmesa, LYNX3D_FALLBACK_TEXTURE, false);
   FALLBACK(lmesa, LYNX3D_FALLBACK_TEXENV, false);

   /* Caps3D bit 12 draws untextured */
   if (!units || !q->texture)
      return;
   /* Texture 2 alone, or both without one format (CMD0 [10:8]): swrast */
   if (!(units & 1) || !lynx3d_setup_unit(lmesa, 0, &t, &wrap, &filter, &mip) ||
       ((units & 2) && (!lynx3d_setup_unit(lmesa, 1, &t2, &wrap2, &filter2, &mip2) ||
                        t2->hwfmt != t->hwfmt || mip2 != mip || t2->palette))) {
      FALLBACK(lmesa, LYNX3D_FALLBACK_TEXTURE, true);
      return;
   }

   cmd0 = LYNX3D_CMD0_TEXTURE | LYNX3D_CMD0_TEX1_WRAP(wrap) |
          LYNX3D_CMD0_FILTER(filter) | LYNX3D_CMD0_TEXFMT(t->hwfmt) |
          LYNX3D_CMD0_LOG2W(MAX2(t->log2w, LYNX3D_TEX_MIN_LOG2)) |
          LYNX3D_CMD0_LOG2H(MAX2(t->log2h, LYNX3D_TEX_MIN_LOG2));
   if (filter >= LYNX3D_FILTER_MIP_NEAREST)
      cmd0 |= LYNX3D_CMD0_MIPMAP;

   base = t->base.Image[0][t->first_level]->_BaseFormat;
   if (q->cmd2) {
      ok = lynx3d_texenv_0720(lmesa, 0, base, &tb);
      lmesa->tex_blend = tb;
      /* LOD clamp at the level whose smaller side is 8 (D3D-NOTES INFERRED) */
      if (cmd0 & LYNX3D_CMD0_MIPMAP) {
         const int side8 = MAX2((int) MIN2(t->log2w, t->log2h) - LYNX3D_TEX_MIN_LOG2, 0);
         const int last = MIN2(t->base._MaxLevel - t->first_level, side8);

         lmesa->tex_cmd2 = LYNX3D_CMD2_LOD_CLAMP | LYNX3D_CMD2_LOD_LEVEL(MIN2(last, 15));
      }
      if (q->lod_bias && (cmd0 & LYNX3D_CMD0_MIPMAP))
         lmesa->tex_cmd2 |= lynx3d_lod_bias_bits(ctx->Texture.Unit[0].LodBias +
                                                 _mesa_get_samplerobj(ctx, 0)->Attrib.LodBias);
   } else {
      cmd0 |= lynx3d_texenv_0820(ctx, base);
   }

   /*
    * Texture 2 (lynx3d_tex2): DPRC0, DPRBC, address mode CMD0 [17:16],
    * size CMD2 [23:16] (where the alpha test field would be: the 0820
    * blending approximation takes over), the format and filter of
    * texture 1; DPRBC args as DPRC8 with the diffuse code for the
    * previous stage (INFERRED)
    */
   if (units & 2) {
      base = t2->base.Image[0][t2->first_level]->_BaseFormat;
      ok = ok && lynx3d_texenv_0720(lmesa, 1, base, &tb);
      lmesa->tex2_blend = tb;
      cmd0 |= LYNX3D_CMD0_TEX2_WRAP(wrap2);
      lmesa->tex_cmd2 = (lmesa->tex_cmd2 & ~LYNX3D_CMD2_ALPHA(7)) |
                        LYNX3D_CMD2_TEX2_SIZE(MAX2(t2->log2w, LYNX3D_TEX_MIN_LOG2),
                                              MAX2(t2->log2h, LYNX3D_TEX_MIN_LOG2));
      /* the kernel counts the texture 2 chain with 4 bytes per texel */
      t2->min_size = lynx3d_tex_chain(LYNX3D_TEXFMT_ARGB8888, t2->log2w, t2->log2h,
                                      t2->levels, NULL);
      if (t2->bo && t2->bo->size < t2->min_size)
         t2->dirty = true;
      lmesa->tex2 = t2;
      lmesa->tex2_w = (float) (1u << t2->log2w);
      lmesa->tex2_h = (float) (1u << t2->log2h);
      lmesa->rebase2 = wrap2 == LYNX3D_WRAP_REPEAT || wrap2 == LYNX3D_WRAP_MIRROR;
   }
   FALLBACK(lmesa, LYNX3D_FALLBACK_TEXENV, !ok);

   lmesa->tex = t;
   lmesa->tex_cmd0 = cmd0;
   lmesa->tex_w = (float) (1u << t->log2w);
   lmesa->tex_h = (float) (1u << t->log2h);
   lmesa->texel_off = (filter & 1) ? 0.5f : 0.0f;
   lmesa->rebase = wrap == LYNX3D_WRAP_REPEAT || wrap == LYNX3D_WRAP_MIRROR;
   lmesa->palette_on = t->palette;
}

void
lynx3dInitTextureFuncs(struct dd_function_table *functions)
{
   functions->ChooseTextureFormat = lynx3dChooseTextureFormat;
   functions->NewTextureObject = lynx3dNewTextureObject;
   functions->DeleteTexture = lynx3dDeleteTexture;
   functions->MapTextureImage = lynx3dMapTextureImage;
   functions->AllocTextureImageBuffer = lynx3dAllocTextureImageBuffer;
   functions->GenerateMipmap = _mesa_generate_mipmap;
}
