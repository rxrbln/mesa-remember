/*
 * Copyright 2026 René Rebe <rene@exactco.de>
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
 * \file impact_pixels.c
 * Pixel transfers by DMA: window readback (3D command reference §5.4, §6d)
 * and host->board draws at the GE raster position (§5.5), the renderbuffer
 * mappings swrast and the core pixel paths use, ReadPixels, DrawPixels and
 * CopyPixels (readback + draw, as the vendor client: no on-board copy).
 * The accumulation buffer is a host buffer (§5.6): Mesa's software accum
 * reads and writes the colour buffer through these mappings.
 */

#include "main/bufferobj.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "main/image.h"
#include "main/macros.h"
#include "main/pbo.h"
#include "main/readpix.h"
#include "main/state.h"
#include "swrast/swrast.h"
#include "swrast/s_context.h"
#include "swrast/s_renderbuffer.h"
#include "drivers/common/meta.h"

#include "impact_context.h"

void impact_emit_rgba_ub_path(struct impact_context *imp, unsigned bytes,
                              uint32_t cleanup_w6);
void impact_emit_xfer(struct impact_context *imp, unsigned wpl,
                      unsigned lines, uint32_t entry, uint32_t mode);
void impact_emit_dma_write(struct impact_context *imp, int sel,
                           uint32_t pitch, uint32_t offset, uint32_t rows,
                           uint32_t bytes);

/* readback chunks: single-chunk reads go up to 32 pixels [T] */
#define IMPACT_READ_CHUNK 32
/* DrawPixels column chunks of the RGBA-ub path: 69 pixels [T] */
#define IMPACT_DRAW_CHUNK 69

static void
emit_read_buffer(struct impact_cmdbuf *cb, GLenum buffer)
{
   const uint32_t sel[2] = { 0xc16, buffer };
   const uint32_t rw[3] = {
      buffer == GL_FRONT ? 0 : 2, buffer == GL_FRONT ? 2 : 0, buffer
   };

   impact_opv(cb, IMP_OP_BUFFER_SEL, 2, sel);
   impact_opv(cb, IMP_OP_READ_BUFFER, 3, rw);
}

/* Board->host DMA of a window rectangle (GL window coordinates, rows from
 * the bottom) into dst; each chunk is the traced single-chunk ReadPixels
 * (readpixels-rgba-16, p-read-pack-row-32, p-read-depth/stencil-ub).
 * The kernel waits for the transfer inside the submission.
 */
bool
impact_read_rect(struct impact_context *imp, struct impact_bo *dst,
                 uint32_t dst_offset, uint32_t dst_pitch, GLenum buffer,
                 unsigned plane, int x, int y, int w, int h)
{
   struct impact_cmdbuf *cb = &imp->cmd;
   static const uint32_t save[3][5] = {
      { 0x11e23929, 0x01000000, 0x000000ff, 0x00000000, 2 },
      { 0x11e23929, 0x01000000, 0x01e000ff, 0x01c00000, 2 },
      { 0x11e23929, 0x01000000, 0x01e000ff, 0x01800000, 2 },
   };
   /* pixel descriptor bits 7:4 format, 3:0 type; depth as 32-bit [I] */
   static const uint32_t desc[3] = { 0x00c00080, 0x00c00023, 0x00c00010 };
   static const unsigned cpp[3] = { 4, 4, 1 };
   static const uint32_t e31e[1] = { 0x18d };
   int cx, sel;

   impact_validate_state(imp);
   emit_read_buffer(cb, buffer);
   imp->dirty |= IMPACT_ST_BUFFERS;

   for (cx = 0; cx < w; cx += IMPACT_READ_CHUNK) {
      const int cw = MIN2(w - cx, IMPACT_READ_CHUNK);
      const uint32_t size = ((uint32_t) cw << 16) | h;
      const uint32_t r153[1][3] = { { 0x153, size, 0x2b2 } };
      const uint32_t r158[2][2] = { { 0x158, size }, { 0x159, desc[plane] } };
      const uint32_t rect[2][3] = {
         { 0x46, ((uint32_t)(x + cx) << 16) | y, 0x31a },
         { 0x47, ((uint32_t)(x + cx + cw - 1) << 16) | (y + h - 1), 0x31c },
      };

      sel = impact_dma_bo(imp, dst, IMPACT_SUBMIT_BO_WRITE);
      if (sel < 0)
         return false;

      impact_op0(cb, IMP_OP_READ_BEGIN);
      impact_opv(cb, IMP_OP_RSS_SAVE, 5, save[plane]);
      impact_gemem(cb, false, 0x31e, e31e, 1, NULL, 0);
      impact_reglist(cb, r153, 1);
      impact_reglist_b(cb, r158, 2);
      impact_reglist(cb, rect, 2);
      impact_op1(cb, IMP_OP_READ_DB, 0x4009);
      impact_op0(cb, IMP_OP_READ_WAIT);
      impact_unit1(cb, IMP_HQ_0C, 0x200);
      impact_unit1(cb, IMP_DMA_MODE, 0x80000000);
      impact_unit1(cb, IMP_DMA_PITCH, dst_pitch);
      impact_unit1(cb, IMP_DMA_05, 0);
      impact_unit1(cb, IMP_DMA_OFFSET, dst_offset + cx * cpp[plane]);
      impact_unit1(cb, IMP_DMA_ROWS, h);
      impact_unit1(cb, IMP_DMA_BYTES, cw * cpp[plane]);
      impact_unit1(cb, IMP_RD_BYTES, cw * cpp[plane]);
      impact_unit1(cb, IMP_RD_SIZE, size);
      impact_unit1(cb, IMP_RD_DESC, desc[plane]);
      impact_unit1(cb, IMP_RD_06, 0xa);
      impact_unit1(cb, IMP_DMA_CTRL, IMP_DMA_CTRL_READ(sel));
      impact_unit1(cb, IMP_RD_05, 0x4009);
      impact_out(cb, IMP_DMA_START);
      impact_out(cb, IMP_DMA_READY);
      impact_unit1(cb, IMP_RD_07, 0);
      impact_unit1(cb, IMP_HQ_0C, 0xe00);
      impact_op0(cb, IMP_OP_READ_DA);
      impact_op0(cb, IMP_OP_RSS_RESTORE);
      impact_op0(cb, IMP_OP_READ_END);
   }
   return true;
}

/* Host->board RGBA-ub rows at the GE raster position through the DrawPixels
 * DMA path (p-draw-rgba-ub-128), in 69-pixel column chunks; fragment
 * operations as the GE state says, texturing off as the vendor client does
 */
bool
impact_draw_rect(struct impact_context *imp, struct impact_bo *src,
                 uint32_t src_offset, uint32_t src_pitch, int w, int h)
{
   struct impact_cmdbuf *cb = &imp->cmd;
   static const uint32_t chain[8] = {
      0x1f44, 0, 0x3e65, 0xd91, 0x156a, 0x1b4, 0x352d, 0xdf3
   };
   static const uint32_t zero1[1] = { 0 };
   static const uint32_t texoff[4] = { 1, 0, 0, 0 };
   static const uint32_t save_rss[5] = { 0x01e03929, 0x01400000, 0, 0, 3 };
   static const uint32_t e31e[1] = { 0x18d };
   static const uint32_t h2rss[2] = { 0, 0x3f800000 };
   static const uint32_t e43[6] = { 0, 0, 0, 0, 1, 0 };
   static const uint32_t r155[2][3] = {
      { 0x155, 0x00010000, 0x2b6 }, { 0x154, 0x01010000, 0x2b4 }
   };
   static const uint32_t r156[1][2] = { { 0x156, 0xffffffff } };
   int cx, sel;

   sel = impact_dma_bo(imp, src, IMPACT_SUBMIT_BO_READ);
   if (sel < 0)
      return false;

   impact_gemem(cb, true, 0x13b, chain, 8, chain, 8);
   impact_gemem(cb, true, 0x132, zero1, 1, NULL, 0);
   impact_opv(cb, IMP_OP_TEXMODE_SAVE, 4, texoff);
   imp->tex_on = false;
   imp->dirty |= IMPACT_ST_TEXTURE;
   impact_opv(cb, IMP_OP_RSS_SAVE, 5, save_rss);
   impact_gemem(cb, false, 0x31e, e31e, 1, NULL, 0);

   for (cx = 0; cx < w; cx += IMPACT_DRAW_CHUNK) {
      const int cw = MIN2(w - cx, IMPACT_DRAW_CHUNK);
      const unsigned bytes = cw * 4;
      const uint32_t r159[1][2] = {
         { 0x159, (bytes % 8) ? 0x00c10080 : 0x00c00080 }
      };
      const uint32_t e34[6] = {
         cx, 0, cx + cw - 1, h - 1, ((uint32_t) h << 16) | cw, 1
      };

      impact_emit_rgba_ub_path(imp, bytes, 1);
      impact_gemem(cb, true, 0x191, h2rss, 2, NULL, 0);
      impact_reglist(cb, r155, 2);
      impact_reglist_b(cb, r159, 1);
      impact_op0(cb, IMP_OP_DRAW_PIX_D7);
      impact_gemem(cb, false, 0xe34, e34, 6, NULL, 0);
      impact_gemem(cb, false, 0xe43, e43, 6, NULL, 0);
      /* mode bit 0: rows not a multiple of 8 bytes [I: fits all traced] */
      impact_emit_xfer(imp, cw, h, 0x49d0, (bytes % 8) ? 0x99 : 0x98);
      impact_emit_dma_write(imp, sel, src_pitch, src_offset + cx * 4, h,
                            bytes);
      impact_reglist_b(cb, r156, 1);
   }
   impact_op0(cb, IMP_OP_RSS_RESTORE);
   impact_op0(cb, IMP_OP_DRAW_PIX_END);
   return true;
}

/* GE raster position at window (x, y, z): identity modelview, ortho over
 * the window with depth 0..1, then RasterPos3f (eye z = -z); the GL groups
 * are re-sent at the next validation [T tokens]
 */
void
impact_set_raster_window(struct impact_context *imp, float x, float y, float z)
{
   struct gl_context *ctx = &imp->glCtx;
   struct impact_cmdbuf *cb = &imp->cmd;
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   const float W = MAX2(fb->Width, 1), H = MAX2(fb->Height, 1);
   const float ortho[6] = { 0.0f, W, 0.0f, H, 0.0f, 1.0f };
   const uint32_t vp[4] = { 0, 0, (uint32_t) W, (uint32_t) H };
   const float dr[2] = { 0.0f, 1.0f };
   const float *c = ctx->Current.RasterColor;
   unsigned i;
   uint32_t *p;

   impact_validate_state(imp);
   impact_op1(cb, IMP_OP_MATRIX_MODE, GL_PROJECTION);
   impact_op0(cb, IMP_OP_LOAD_IDENTITY);
   impact_opf(cb, IMP_OP_ORTHO, 6, ortho);
   impact_op1(cb, IMP_OP_MATRIX_MODE, GL_MODELVIEW);
   impact_op0(cb, IMP_OP_LOAD_IDENTITY);
   impact_opv(cb, IMP_OP_VIEWPORT, 4, vp);
   impact_opf(cb, IMP_OP_DEPTH_RANGE, 2, dr);
   impact_op0(cb, IMP_OP_LIGHTING_OFF);
   for (i = 0; i < 6; i++)
      impact_op1(cb, IMP_OP_CLIP_DISABLE, 0x3000 + i);

   p = impact_cmd_space(cb, 9);
   p[0] = IMP_COLOR4F;
   p[1] = impact_fui(c[0]);
   p[2] = impact_fui(c[1]);
   p[3] = impact_fui(c[2]);
   p[4] = impact_fui(c[3]);
   p[5] = IMP_RASTERPOS3F;
   p[6] = impact_fui(x);
   p[7] = impact_fui(y);
   p[8] = impact_fui(-z);

   imp->dirty |= IMPACT_ST_MATRIX | IMPACT_ST_VIEWPORT | IMPACT_ST_LIGHT |
                 IMPACT_ST_MATERIAL | IMPACT_ST_TRANSFORM;
}

static GLenum
rb_buffer(struct impact_renderbuffer *irb)
{
   return irb->buffer == GL_BACK ? GL_BACK : GL_FRONT;
}

static unsigned
rb_plane(const struct gl_renderbuffer *rb)
{
   switch (rb->_BaseFormat) {
   case GL_DEPTH_COMPONENT:
      return IMPACT_PLANE_DEPTH;
   case GL_STENCIL_INDEX:
      return IMPACT_PLANE_STENCIL;
   default:
      return IMPACT_PLANE_RGBA;
   }
}

static GLenum
read_buffer_of(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
   struct impact_renderbuffer *irb = impact_renderbuffer(rb);

   if (irb && irb->buffer != GL_NONE)
      return rb_buffer(irb);
   /* depth/stencil planes belong to the drawing bank */
   return ctx->DrawBuffer->ColorDrawBuffer[0] == GL_FRONT ||
          ctx->DrawBuffer->ColorDrawBuffer[0] == GL_FRONT_LEFT ?
          GL_FRONT : GL_BACK;
}

static void
impactMapRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb,
                      GLuint x, GLuint y, GLuint w, GLuint h, GLbitfield mode,
                      GLubyte **out_map, GLint *out_stride, bool flip_y)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   struct impact_renderbuffer *irb = impact_renderbuffer(rb);
   const unsigned cpp = _mesa_get_format_bytes(rb->Format);
   const GLint stride = ALIGN(w * cpp, 8);

   if (!irb) {
      _swrast_map_soft_renderbuffer(ctx, rb, x, y, w, h, mode,
                                    out_map, out_stride, flip_y);
      return;
   }

   *out_map = NULL;
   *out_stride = 0;
   if (!w || !h)
      return;

   irb->map_bo = impact_staging_get(imp, (uint64_t) stride * h);
   if (!irb->map_bo)
      return;

   if (!(mode & GL_MAP_INVALIDATE_RANGE_BIT)) {
      impact_read_rect(imp, irb->map_bo, 0, stride,
                       read_buffer_of(ctx, rb), rb_plane(rb), x, y, w, h);
      impact_finish(imp);
   }

   irb->map = irb->map_bo->map;
   irb->map_mode = mode;
   irb->map_x = x;
   irb->map_y = y;
   irb->map_w = w;
   irb->map_h = h;
   irb->map_stride = stride;
   *out_map = irb->map;
   *out_stride = stride;
}

static void
impactUnmapRenderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   struct impact_renderbuffer *irb = impact_renderbuffer(rb);

   if (!irb) {
      _swrast_unmap_soft_renderbuffer(ctx, rb);
      return;
   }
   if (!irb->map_bo)
      return;

   if (irb->map_mode & GL_MAP_WRITE_BIT) {
      if (rb_plane(rb) == IMPACT_PLANE_RGBA) {
         /* raw write-back: fragment operations off, the mapped bank only */
         impact_set_raster_window(imp, irb->map_x, irb->map_y, 0.0f);
         impact_emit_passthrough_fragment(imp);
         {
            const uint32_t sel[2] = { 0xc15, rb_buffer(irb) };
            const uint32_t dw[3] = {
               rb_buffer(irb) == GL_FRONT ? 1 : 4,
               rb_buffer(irb) == GL_FRONT ? 4 : 1, 0
            };
            impact_opv(&imp->cmd, IMP_OP_BUFFER_SEL, 2, sel);
            impact_opv(&imp->cmd, IMP_OP_DRAW_BUFFER, 3, dw);
            imp->dirty |= IMPACT_ST_BUFFERS;
         }
         impact_draw_rect(imp, irb->map_bo, 0, irb->map_stride,
                          irb->map_w, irb->map_h);
      } else {
         static bool warned;

         /* no traced raw depth/stencil write path */
         if (!warned && (IMPACT_DEBUG & IMPACT_DEBUG_FALLBACK))
            fprintf(stderr, "impact: depth/stencil write-back not supported\n");
         warned = true;
      }
   }

   impact_staging_put(imp, irb->map_bo);
   irb->map_bo = NULL;
   irb->map = NULL;
}

static void
impact_span_render_start(struct gl_context *ctx)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);

   impact_flush_cmds(imp);
   if (ctx->RenderMode == GL_RENDER)
      _swrast_span_render_start(ctx);
}

static void
impact_span_render_finish(struct gl_context *ctx)
{
   _swrast_flush(ctx);
   if (ctx->RenderMode == GL_RENDER)
      _swrast_span_render_finish(ctx);
}

void
impact_init_span_funcs(struct gl_context *ctx)
{
   struct swrast_device_driver *swdd = _swrast_GetDeviceDriverReference(ctx);

   swdd->SpanRenderStart = impact_span_render_start;
   swdd->SpanRenderFinish = impact_span_render_finish;
}

static bool
simple_pixelstore(const struct gl_pixelstore_attrib *p)
{
   return !p->SwapBytes && !p->LsbFirst && !p->Invert;
}

static bool
winsys_color_rb(struct gl_renderbuffer *rb)
{
   struct impact_renderbuffer *irb = impact_renderbuffer(rb);

   return irb && irb->buffer != GL_NONE && irb->bo;
}

static void
impactReadPixels(struct gl_context *ctx, GLint x, GLint y,
                 GLsizei width, GLsizei height, GLenum format, GLenum type,
                 const struct gl_pixelstore_attrib *pack, GLvoid *pixels)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   struct gl_renderbuffer *rb = ctx->ReadBuffer->_ColorReadBuffer;
   struct gl_pixelstore_attrib clip = *pack;
   struct impact_bo *bo;
   GLubyte *dst;
   GLint row;

   impact_prepare_render(imp);
   if (ctx->NewState)
      _mesa_update_state(ctx);

   if (format != GL_RGBA || type != GL_UNSIGNED_BYTE ||
       ctx->_ImageTransferState || pack->BufferObj ||
       !simple_pixelstore(pack) || !winsys_color_rb(rb)) {
      _mesa_readpixels(ctx, x, y, width, height, format, type, pack, pixels);
      return;
   }

   if (!_mesa_clip_readpixels(ctx, &x, &y, &width, &height, &clip))
      return;

   bo = impact_staging_get(imp, (uint64_t) width * height * 4);
   if (!bo) {
      _mesa_readpixels(ctx, x, y, width, height, format, type, pack, pixels);
      return;
   }

   impact_read_rect(imp, bo, 0, width * 4, rb_buffer(impact_renderbuffer(rb)),
                    IMPACT_PLANE_RGBA, x, y, width, height);
   impact_finish(imp);

   /* colour buffers have no alpha planes in these visuals */
   for (row = 0; row < height; row++) {
      GLubyte *s = (GLubyte *) bo->map + row * width * 4;
      GLint i;

      dst = _mesa_image_address2d(&clip, pixels, width, height, format, type,
                                  row, 0);
      memcpy(dst, s, width * 4);
      if (!ctx->ReadBuffer->Visual.alphaBits)
         for (i = 0; i < width; i++)
            dst[i * 4 + 3] = 0xff;
   }
   impact_staging_put(imp, bo);
}

/* DrawPixels: RGBA unsigned byte at zoom 1 by DMA, everything else through
 * meta's textured quad
 */
static void
impactDrawPixels(struct gl_context *ctx, GLint x, GLint y,
                 GLsizei width, GLsizei height, GLenum format, GLenum type,
                 const struct gl_pixelstore_attrib *unpack,
                 const GLvoid *pixels)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   struct gl_pixelstore_attrib clip = *unpack;
   struct impact_bo *bo;
   GLint row;

   impact_prepare_render(imp);
   if (ctx->NewState)
      _mesa_update_state(ctx);

   if (format != GL_RGBA || type != GL_UNSIGNED_BYTE ||
       ctx->_ImageTransferState || unpack->BufferObj ||
       !simple_pixelstore(unpack) || ctx->Pixel.ZoomX != 1.0f ||
       ctx->Pixel.ZoomY != 1.0f || ctx->Fog.Enabled ||
       !_mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      _mesa_meta_DrawPixels(ctx, x, y, width, height, format, type, unpack,
                            pixels);
      return;
   }

   if (!_mesa_clip_drawpixels(ctx, &x, &y, &width, &height, &clip))
      return;

   bo = impact_staging_get(imp, (uint64_t) width * height * 4);
   if (!bo)
      return;
   for (row = 0; row < height; row++)
      memcpy((GLubyte *) bo->map + row * width * 4,
             _mesa_image_address2d(&clip, pixels, width, height, format, type,
                                   row, 0), width * 4);

   impact_set_raster_window(imp, x, y, ctx->Current.RasterPos[2]);
   impact_validate_state(imp);
   impact_draw_rect(imp, bo, 0, width * 4, width, height);
   impact_staging_put(imp, bo);
}

/* CopyPixels: readback by DMA into host memory, then a draw [T §5.5] */
static void
impactCopyPixels(struct gl_context *ctx, GLint srcx, GLint srcy,
                 GLsizei width, GLsizei height, GLint dstx, GLint dsty,
                 GLenum type)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   struct gl_renderbuffer *rb = ctx->ReadBuffer->_ColorReadBuffer;
   struct impact_bo *bo;

   impact_prepare_render(imp);
   if (ctx->NewState)
      _mesa_update_state(ctx);

   if (type != GL_COLOR || ctx->_ImageTransferState ||
       ctx->Pixel.ZoomX != 1.0f || ctx->Pixel.ZoomY != 1.0f ||
       ctx->Fog.Enabled || !winsys_color_rb(rb) ||
       !_mesa_is_winsys_fbo(ctx->DrawBuffer) ||
       !_mesa_clip_copytexsubimage(ctx, &dstx, &dsty, &srcx, &srcy,
                                   &width, &height)) {
      _mesa_meta_CopyPixels(ctx, srcx, srcy, width, height, dstx, dsty, type);
      return;
   }
   if (width <= 0 || height <= 0)
      return;

   bo = impact_staging_get(imp, (uint64_t) width * height * 4);
   if (!bo)
      return;
   impact_read_rect(imp, bo, 0, width * 4, rb_buffer(impact_renderbuffer(rb)),
                    IMPACT_PLANE_RGBA, srcx, srcy, width, height);
   impact_set_raster_window(imp, dstx, dsty, ctx->Current.RasterPos[2]);
   impact_validate_state(imp);
   impact_draw_rect(imp, bo, 0, width * 4, width, height);
   impact_staging_put(imp, bo);
}

void
impactInitPixelFuncs(struct dd_function_table *functions)
{
   functions->MapRenderbuffer = impactMapRenderbuffer;
   functions->UnmapRenderbuffer = impactUnmapRenderbuffer;
   functions->ReadPixels = impactReadPixels;
   functions->DrawPixels = impactDrawPixels;
   functions->CopyPixels = impactCopyPixels;
   functions->Bitmap = _mesa_meta_Bitmap;
}
