/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_pixel.c
 * glBitmap through the engine like the vendor ICD's SiSBitmap: the bitmap
 * becomes an A1R5G5B5 mask texture in a ring buffer object, drawn as two
 * triangles in the raster colour with the current fragment state
 * (3D-NOTES "Bitmaps").  Software pixel paths get the bounds of the pixels
 * they touch, so only those are converted (sis315_span.c).
 */

#include <math.h>
#include <stdlib.h>

#include "main/mtypes.h"
#include "main/macros.h"
#include "main/colormac.h"
#include "main/condrender.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/image.h"
#include "main/pbo.h"
#include "main/state.h"
#include "swrast/swrast.h"
#include "swrast/s_fog.h"
#include "util/u_math.h"

#include "sis315_context.h"
#include "sis315_ioctl.h"
#include "sis315_pixel.h"
#include "sis315_span.h"
#include "sis315_state.h"
#include "sis315_xtex.h"

/* The ICD keeps a 512x512 16 bpp ring; tiles keep one texture below it */
#define SIS315_BITMAP_RING	(256 * 1024)
#define SIS315_BITMAP_TILE	256

/* Ring space for size bytes, a new buffer when the old one is in use */
static bool
sis315_bitmap_space(struct sis315_context *smesa, uint32_t size,
                    uint32_t *offset)
{
   struct sis315_bo *bo = smesa->bitmap_bo;

   if (bo && smesa->bitmap_offset + size <= bo->size) {
      *offset = smesa->bitmap_offset;
      smesa->bitmap_offset += size;
      return true;
   }

   if (!bo || bo->size < size ||
       sis315_cmdbuf_references(&smesa->cmdbuf, bo) || sis315_bo_busy(bo)) {
      bo = sis315_bo_create(&smesa->screen->bom,
                            MAX2(SIS315_BITMAP_RING, ALIGN(size, 4096)),
                            SIS315_GEM_DOMAIN_VRAM);
      if (!bo)
         return false;
      sis315_bo_reference(&smesa->bitmap_bo, NULL);
      smesa->bitmap_bo = bo;
   }
   *offset = 0;
   smesa->bitmap_offset = size;
   return true;
}

/*
 * SiSCreateBitmapTexture: texel 0xffff for a set bit, 0 elsewhere, rows
 * bottom-up.  Returns false when no bit of the tile is set.
 */
static bool
sis315_bitmap_texels(uint16_t *t, unsigned texw, unsigned texh,
                     int tx, int ty, int tw, int th, int width, int height,
                     const struct gl_pixelstore_attrib *unpack,
                     const GLubyte *bitmap)
{
   const unsigned skip = unpack->SkipPixels & 7;
   bool any = false;
   int r, c;

   memset(t, 0, (size_t) texw * texh * 2);
   for (r = 0; r < th; r++, t += texw) {
      const GLubyte *src = (const GLubyte *)
         _mesa_image_address2d(unpack, bitmap, width, height,
                               GL_COLOR_INDEX, GL_BITMAP, ty + r, 0);

      for (c = 0; c < tw; c++) {
         const unsigned bit = skip + tx + c;
         const GLubyte mask = unpack->LsbFirst ? 1u << (bit & 7) :
                                                 0x80u >> (bit & 7);

         if (src[bit >> 3] & mask) {
            t[c] = 0xffff;
            any = true;
         }
      }
   }
   return any;
}

/* Texture of the tile at tx, ty of the bitmap and its quad */
static bool
sis315_bitmap_tile(struct sis315_context *smesa, GLint px, GLint py,
                   int tx, int ty, int tw, int th, int width, int height,
                   const struct gl_pixelstore_attrib *unpack,
                   const GLubyte *bitmap)
{
   struct gl_context *ctx = &smesa->glCtx;
   struct sis315_cmdbuf *cb = &smesa->cmdbuf;
   const unsigned texw = util_next_power_of_two(ALIGN(tw, 8));
   const unsigned texh = util_next_power_of_two(th);
   const uint32_t pitch = texw * 2;
   /* The kernel checks max(pitch, 4 * width) for the last row */
   const uint32_t size = ALIGN(pitch * (texh + 1), 16);
   struct sis315_bo *bos[3 + SIS315_MAX_TEXTURES];
   struct sis315_bitmap b;
   unsigned nr_bos = 0, frames, i;
   uint32_t offset;
   GLubyte *map;
   GLubyte c[4];
   int bo;

   if (smesa->bitmap_texels_size < (size_t) pitch * texh) {
      free(smesa->bitmap_texels);
      smesa->bitmap_texels = malloc((size_t) pitch * texh);
      smesa->bitmap_texels_size = smesa->bitmap_texels ? (size_t) pitch * texh : 0;
      if (!smesa->bitmap_texels)
         return false;
   }
   if (!sis315_bitmap_texels(smesa->bitmap_texels, texw, texh, tx, ty, tw, th,
                             width, height, unpack, bitmap))
      return true;

   if (!sis315_bitmap_space(smesa, size, &offset))
      return false;
   map = sis315_bo_map(smesa->bitmap_bo);
   if (!map)
      return false;
   memcpy(map + offset, smesa->bitmap_texels, (size_t) pitch * texh);

   bos[nr_bos++] = smesa->draw_rb->bo;
   if (smesa->depth_rb)
      bos[nr_bos++] = smesa->depth_rb->bo;
   for (i = 0; i < smesa->nstages; i++)
      bos[nr_bos++] = smesa->tex[i]->bo;
   bos[nr_bos++] = smesa->bitmap_bo;
   if (!sis315BeginBatch(smesa, bos, nr_bos, 600))
      return false;

   /* Consecutive bitmaps keep their stage 0 state, ResetRenderState else */
   smesa->bitmap_regs = false;
   frames = smesa->frame_emits;
   if (!sis315EmitState(smesa, 200))
      return true;
   if (frames != smesa->frame_emits) {
      struct sis315_vtxfmt fmt;

      sis315_vtxfmt_init(smesa->chip, smesa->ntex, smesa->spec, &fmt);
      sis315_emit_vtxfmt(&cb->s, smesa->chip,
                         sis315_prim_word(smesa->chip, SIS315_PRIM_TRIANGLES,
                                          smesa->flat_shade, smesa->cull_bit),
                         &fmt);
      sis315_emit_clear_cache(&cb->s, smesa->chip, smesa->frame.en0,
                              smesa->frame.en1);
   }

   bo = sis315_cmdbuf_add_bo(cb, smesa->bitmap_bo, SIS315_SUBMIT_BO_READ);
   if (bo < 0)
      return false;
   /* SetBitmapTex turns coarse Z off for the quads */
   if (smesa->frame.cz && smesa->frame.cz_zwrite) {
      sis315CoarseZStale(smesa->depth_rb);
      smesa->frame.cz = false;
   }

   memset(&b, 0, sizeof(b));
   b.bo = bo;
   b.offset = offset;
   b.texw = texw;
   b.texh = texh;
   b.x0 = px + tx - 0.5f;
   b.x1 = b.x0 + tw;
   b.ybot = (float) ctx->DrawBuffer->Height - (py + ty) - 0.5f;
   b.ytop = b.ybot - th;
   b.s1 = (float) tw / texw;
   b.t1 = (float) th / texh;
   b.z = ctx->Current.RasterPos[2];
   for (i = 0; i < 4; i++)
      UNCLAMPED_FLOAT_TO_UBYTE(c[i], ctx->Current.RasterColor[i]);
   b.color = SIS315_PACK8888(c[3], c[0], c[1], c[2]);

   /* Fog factor and secondary colour of the raster position */
   b.spec = ctx->Fog.Enabled || (smesa->frame.en1 & SIS315_EN1_SPECULAR);
   if (b.spec) {
      GLubyte f = 0xff, sc[3] = { 0, 0, 0 };

      if (ctx->Fog.Enabled)
         UNCLAMPED_FLOAT_TO_UBYTE(f, _swrast_z_to_fogfactor(ctx,
                                            ctx->Current.RasterDistance));
      if (smesa->frame.en1 & SIS315_EN1_SPECULAR)
         for (i = 0; i < 3; i++)
            UNCLAMPED_FLOAT_TO_UBYTE(sc[i], ctx->Current.RasterSecondaryColor[i]);
      b.specular = SIS315_PACK8888(f, sc[0], sc[1], sc[2]);
   }

   sis315_emit_bitmap(&cb->s, smesa->chip, &smesa->frame, &b);
   smesa->bitmap_regs = true;
   return !cb->s.oom;
}

/* False for the states SiSBitmap does not handle either */
static bool
sis315_bitmap_hw(struct gl_context *ctx, GLint px, GLint py,
                 GLsizei width, GLsizei height,
                 const struct gl_pixelstore_attrib *unpack,
                 const GLubyte *bitmap)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   const struct gl_framebuffer *fb = ctx->DrawBuffer;
   int x0, y0, x1, y1, tx, ty;
   bool ok = true;

   sis315PrepareRender(smesa);
   if (smesa->NewGLState)
      sis315ValidateState(ctx);
   sis315FlushVertices(smesa);
   sis315XtexNone(smesa);

   /* Texturing does not apply to the ICD's bitmaps */
   if ((smesa->Fallback & ~SIS315_FALLBACK_TEXTURE) || !smesa->draw_rb ||
       !smesa->draw_rb->bo || !_mesa_is_winsys_fbo(fb) ||
       _mesa_arb_fragment_program_enabled(ctx) ||
       _mesa_ati_fragment_shader_enabled(ctx))
      return false;

   if (!_mesa_check_conditional_render(ctx) || smesa->clip_empty)
      return true;

   x0 = MAX2(px, fb->_Xmin);
   y0 = MAX2(py, fb->_Ymin);
   x1 = MIN2(px + width, fb->_Xmax);
   y1 = MIN2(py + height, fb->_Ymax);
   if (x0 >= x1 || y0 >= y1)
      return true;

   bitmap = _mesa_map_pbo_source(ctx, unpack, bitmap);
   if (!bitmap)
      return true;

   for (ty = y0 - py; ok && ty < y1 - py; ty += SIS315_BITMAP_TILE)
      for (tx = x0 - px; ok && tx < x1 - px; tx += SIS315_BITMAP_TILE)
         ok = sis315_bitmap_tile(smesa, px, py, tx, ty,
                                 MIN2(SIS315_BITMAP_TILE, x1 - px - tx),
                                 MIN2(SIS315_BITMAP_TILE, y1 - py - ty),
                                 width, height, unpack, bitmap);

   _mesa_unmap_pbo_source(ctx, unpack);

   if (!ok)
      fprintf(stderr, "sis315: glBitmap %dx%d not drawn\n", width, height);
   if (_mesa_is_front_buffer_drawing(fb))
      smesa->front_buffer_dirty = true;
   return true;
}

static void
sis315Bitmap(struct gl_context *ctx, GLint px, GLint py,
             GLsizei width, GLsizei height,
             const struct gl_pixelstore_attrib *unpack, const GLubyte *bitmap)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);

   if (sis315_bitmap_hw(ctx, px, py, width, height, unpack, bitmap))
      return;

   if (SIS315_DEBUG & DEBUG_FALLBACKS)
      fprintf(stderr, "sis315: glBitmap in software, fallback 0x%x\n",
              smesa->Fallback);
   sis315SpanAddBounds(smesa, px, py, width, height, false);
   _swrast_Bitmap(ctx, px, py, width, height, unpack, bitmap);
   sis315SpanClearBounds(smesa);
}

/* Destination rectangle of a zoomed pixel rectangle, one pixel margin */
void
sis315PixelBounds(struct sis315_context *smesa, int x, int y,
                  int width, int height, bool zs)
{
   const struct gl_context *ctx = &smesa->glCtx;
   const float ex = x + width * ctx->Pixel.ZoomX;
   const float ey = y + height * ctx->Pixel.ZoomY;
   const int x0 = (int) floorf(MIN2((float) x, ex)) - 1;
   const int y0 = (int) floorf(MIN2((float) y, ey)) - 1;
   const int x1 = (int) ceilf(MAX2((float) x, ex)) + 1;
   const int y1 = (int) ceilf(MAX2((float) y, ey)) + 1;

   sis315SpanAddBounds(smesa, x0, y0, x1 - x0, y1 - y0, zs);
}

static void
sis315DrawPixels(struct gl_context *ctx, GLint x, GLint y,
                 GLsizei width, GLsizei height, GLenum format, GLenum type,
                 const struct gl_pixelstore_attrib *unpack,
                 const GLvoid *pixels)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   const bool zs = format == GL_STENCIL_INDEX ||
                   format == GL_DEPTH_COMPONENT || format == GL_DEPTH_STENCIL;

   sis315PixelBounds(smesa, x, y, width, height, zs);
   _swrast_DrawPixels(ctx, x, y, width, height, format, type, unpack, pixels);
   sis315SpanClearBounds(smesa);
}

void
sis315InitPixelFuncs(struct dd_function_table *functions)
{
   functions->Bitmap = sis315Bitmap;
   functions->DrawPixels = sis315DrawPixels;
}
