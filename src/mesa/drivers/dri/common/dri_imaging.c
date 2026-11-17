/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file dri_imaging.c
 * The OpenGL imaging subset for classic DRI drivers (from the IMPACT
 * driver's libGLcore-like implementation): SGI_color_table, SGI_color_matrix,
 * EXT_convolution and EXT_histogram.  Mesa 21.3 has only error stubs for
 * these: dri_imaging_init installs exec dispatch entries and keeps the
 * state.  The whole pipeline runs on the host (DrawPixels, CopyPixels,
 * ReadPixels, texture images); drivers take the stages their board has
 * (dri_imaging_stages, dri_imaging_table, dri_imaging_color_matrix) and
 * use the host path for the rest.
 */

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/dispatch.h"
#include "main/extensions.h"
#include "main/format_utils.h"
#include "main/glformats.h"
#include "main/image.h"
#include "main/macros.h"
#include "main/pack.h"
#include "main/pbo.h"
#include "main/pixel.h"
#include "main/pixeltransfer.h"
#include "main/state.h"
#include "main/teximage.h"
#include "util/u_math.h"

#include "util/simple_mtx.h"

#include "dri_imaging.h"

enum { CT_COLOR, CT_POSTCONV, CT_POSTCM, CT_NUM };
enum { CV_1D, CV_2D, CV_SEP, CV_NUM };

#define EN_CT		(1u << 0)
#define EN_PCCT		(1u << 1)
#define EN_PCMCT	(1u << 2)
#define EN_C1D		(1u << 3)
#define EN_C2D		(1u << 4)
#define EN_SEP		(1u << 5)
#define EN_HIST		(1u << 6)
#define EN_MINMAX	(1u << 7)

/* libGLcore limits [T: imgscene ct-rgba-2048, c2-8x8 INVALID_VALUE,
 * cm-max-depth 2, hist-proxy-1024]
 */
#define MAX_TABLE	2048
#define MAX_CONV	7
#define CM_DEPTH	2
#define MAX_HIST	1024


struct img_table {
   GLenum ifmt, base;		/* 0: no table */
   GLint width;
   GLfloat scale[4], bias[4];
   GLfloat *rgba;		/* width x RGBA, components of base */
   unsigned serial;		/* changes with every definition and Enable */
};

struct img_conv {
   GLenum ifmt, base;
   GLint w, h;
   GLfloat scale[4], bias[4];
   GLfloat *f;			/* w x h x RGBA (separable: outer product) */
   GLfloat *row, *col;		/* separable: w x RGBA, h x RGBA */
};

struct img_attr {
   GLbitfield mask, enables;
   GLfloat pc_scale[4], pc_bias[4], pcm_scale[4], pcm_bias[4];
   bool color_mode;
};

struct dri_imaging {
   GLbitfield enables;
   struct img_table ct[CT_NUM];
   struct { GLenum ifmt; GLint width; } proxy[CT_NUM];
   struct img_conv conv[CV_NUM];
   GLfloat pc_scale[4], pc_bias[4];
   GLfloat cm[CM_DEPTH][16];
   unsigned cm_top;
   bool color_mode;
   GLfloat pcm_scale[4], pcm_bias[4];
   struct {
      GLint width;
      GLenum ifmt;
      GLboolean sink;
      GLuint *count;		/* width x RGBA */
   } hist;
   struct { GLint width; GLenum ifmt; } hist_proxy;
   struct {
      GLenum ifmt;
      GLboolean sink;
      GLfloat min[4], max[4];
   } mm;
   struct img_attr attr[MAX_ATTRIB_STACK_DEPTH];
   unsigned attr_depth;
   bool bypass;
   const struct dri_imaging_hooks *hooks;	/* the board's histogram / minmax, NULL none */
   char *ext;
};

static const GLbitfield ct_en[CT_NUM] = { EN_CT, EN_PCCT, EN_PCMCT };
static const GLfloat identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
static const GLfloat one4[4] = { 1, 1, 1, 1 }, zero4[4] = { 0, 0, 0, 0 };

#define ORIG_LIST(X) \
   X(Enable, (GLenum)) X(Disable, (GLenum)) X(IsEnabled, (GLenum)) \
   X(GetBooleanv, (GLenum, GLboolean *)) X(GetIntegerv, (GLenum, GLint *)) \
   X(GetFloatv, (GLenum, GLfloat *)) X(GetDoublev, (GLenum, GLdouble *)) \
   X(PixelTransferf, (GLenum, GLfloat)) X(PixelTransferi, (GLenum, GLint)) \
   X(PushAttrib, (GLbitfield)) X(PopAttrib, (void)) \
   X(MatrixMode, (GLenum)) X(LoadIdentity, (void)) \
   X(LoadMatrixf, (const GLfloat *)) X(LoadMatrixd, (const GLdouble *)) \
   X(MultMatrixf, (const GLfloat *)) X(MultMatrixd, (const GLdouble *)) \
   X(LoadTransposeMatrixf, (const GLfloat *)) X(LoadTransposeMatrixd, (const GLdouble *)) \
   X(MultTransposeMatrixf, (const GLfloat *)) X(MultTransposeMatrixd, (const GLdouble *)) \
   X(Rotatef, (GLfloat, GLfloat, GLfloat, GLfloat)) X(Rotated, (GLdouble, GLdouble, GLdouble, GLdouble)) \
   X(Scalef, (GLfloat, GLfloat, GLfloat)) X(Scaled, (GLdouble, GLdouble, GLdouble)) \
   X(Translatef, (GLfloat, GLfloat, GLfloat)) X(Translated, (GLdouble, GLdouble, GLdouble)) \
   X(Frustum, (GLdouble, GLdouble, GLdouble, GLdouble, GLdouble, GLdouble)) \
   X(Ortho, (GLdouble, GLdouble, GLdouble, GLdouble, GLdouble, GLdouble)) \
   X(PushMatrix, (void)) X(PopMatrix, (void)) \
   X(TexImage1D, (GLenum, GLint, GLint, GLsizei, GLint, GLenum, GLenum, const GLvoid *)) \
   X(TexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const GLvoid *)) \
   X(TexSubImage1D, (GLenum, GLint, GLint, GLsizei, GLenum, GLenum, const GLvoid *)) \
   X(TexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const GLvoid *)) \
   X(CopyTexImage1D, (GLenum, GLint, GLenum, GLint, GLint, GLsizei, GLint)) \
   X(CopyTexImage2D, (GLenum, GLint, GLenum, GLint, GLint, GLsizei, GLsizei, GLint)) \
   X(CopyTexSubImage1D, (GLenum, GLint, GLint, GLint, GLint, GLsizei)) \
   X(CopyTexSubImage2D, (GLenum, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei))

static struct {
#define ORIG_FIELD(name, args) void (GLAPIENTRYP name) args;
   ORIG_LIST(ORIG_FIELD)
#undef ORIG_FIELD
} orig;

/*
 * The imaging state of a context: a registry of the contexts with imaging
 * (the classic drivers share no generic context pointer), the last lookup
 * cached (glEnable and the matrix calls come through the hooks)
 */
static simple_mtx_t reg_mtx = _SIMPLE_MTX_INITIALIZER_NP;
static struct { struct gl_context *ctx; struct dri_imaging *img; } *reg;
static unsigned reg_n, reg_size;
static struct gl_context *volatile last_ctx;
static struct dri_imaging *volatile last_img;

static struct dri_imaging *
IMG(struct gl_context *ctx)
{
   struct dri_imaging *img = NULL;
   unsigned i;

   if (ctx == last_ctx)
      return last_img;
   simple_mtx_lock(&reg_mtx);
   for (i = 0; i < reg_n; i++)
      if (reg[i].ctx == ctx)
         img = reg[i].img;
   if (img) {
      last_img = img;
      last_ctx = ctx;
   }
   simple_mtx_unlock(&reg_mtx);
   return img;
}

static bool
registry_add(struct gl_context *ctx, struct dri_imaging *img)
{
   bool ok = true;

   simple_mtx_lock(&reg_mtx);
   if (reg_n == reg_size) {
      const unsigned n = reg_size ? 2 * reg_size : 4;
      void *p = realloc(reg, n * sizeof(*reg));

      if (p) {
         reg = p;
         reg_size = n;
      } else {
         ok = false;
      }
   }
   if (ok) {
      reg[reg_n].ctx = ctx;
      reg[reg_n++].img = img;
   }
   simple_mtx_unlock(&reg_mtx);
   return ok;
}

static void
registry_remove(struct gl_context *ctx)
{
   unsigned i;

   simple_mtx_lock(&reg_mtx);
   for (i = 0; i < reg_n; i++)
      if (reg[i].ctx == ctx)
         reg[i] = reg[--reg_n];
   if (last_ctx == ctx) {
      last_ctx = NULL;
      last_img = NULL;
   }
   simple_mtx_unlock(&reg_mtx);
}

static GLfloat
clampf(GLfloat v)
{
   return CLAMP(v, 0.0f, 1.0f);
}

/* ------------------------------------------------------------------ */
/* host image helpers */

/* GL state that would apply a second time to a pipeline result */
struct img_plain {
   struct gl_pixelstore_attrib unpack, pack;
   GLfloat sb[8];
   GLboolean map_color, map_stencil;
   GLint shift, offset;
};

static void
plain_begin(struct gl_context *ctx, struct img_plain *s)
{
   struct gl_pixel_attrib *p = &ctx->Pixel;
   GLfloat *v[8] = {
      &p->RedScale, &p->RedBias, &p->GreenScale, &p->GreenBias,
      &p->BlueScale, &p->BlueBias, &p->AlphaScale, &p->AlphaBias
   };
   unsigned i;

   IMG(ctx)->bypass = true;
   s->unpack = ctx->Unpack;
   s->pack = ctx->Pack;
   memset(&ctx->Unpack, 0, sizeof(ctx->Unpack));
   ctx->Unpack.Alignment = 1;
   ctx->Pack = ctx->Unpack;
   for (i = 0; i < 8; i++) {
      s->sb[i] = *v[i];
      *v[i] = (i & 1) ? 0.0f : 1.0f;
   }
   s->map_color = p->MapColorFlag;
   s->map_stencil = p->MapStencilFlag;
   s->shift = p->IndexShift;
   s->offset = p->IndexOffset;
   p->MapColorFlag = p->MapStencilFlag = GL_FALSE;
   p->IndexShift = p->IndexOffset = 0;
   _mesa_update_pixel(ctx);
}

static void
plain_end(struct gl_context *ctx, const struct img_plain *s)
{
   struct gl_pixel_attrib *p = &ctx->Pixel;
   GLfloat *v[8] = {
      &p->RedScale, &p->RedBias, &p->GreenScale, &p->GreenBias,
      &p->BlueScale, &p->BlueBias, &p->AlphaScale, &p->AlphaBias
   };
   unsigned i;

   ctx->Unpack = s->unpack;
   ctx->Pack = s->pack;
   for (i = 0; i < 8; i++)
      *v[i] = s->sb[i];
   p->MapColorFlag = s->map_color;
   p->MapStencilFlag = s->map_stencil;
   p->IndexShift = s->shift;
   p->IndexOffset = s->offset;
   _mesa_update_pixel(ctx);
   IMG(ctx)->bypass = false;
}

/* A client image as RGBA float (texstore's conversion), with the pixel
 * transfer of Mesa (scale/bias, maps) when ops; NULL on error (GL error set)
 */
static GLfloat *
unpack_rgba(struct gl_context *ctx, GLuint dims, GLsizei w, GLsizei h,
            GLenum format, GLenum type, const GLvoid *pixels,
            const struct gl_pixelstore_attrib *unpack, bool ops,
            const char *where)
{
   const GLbitfield transfer = ops ? ctx->_ImageTransferState : 0;
   const GLvoid *src;
   GLfloat *rgba;
   void *swapped = NULL;

   src = _mesa_map_validate_pbo_source(ctx, dims, unpack, w, h, 1, format,
                                       type, INT_MAX, pixels, where);
   if (!src)
      return NULL;
   if (format == GL_COLOR_INDEX) {
      rgba = _mesa_unpack_color_index_to_rgba_float(ctx, dims, src, format, type,
                                                     w, h, 1, unpack, transfer);
      _mesa_unmap_pbo_source(ctx, unpack);
      if (!rgba)
         _mesa_error(ctx, GL_OUT_OF_MEMORY, "%s", where);
      return rgba;
   }
   rgba = malloc(sizeof(GLfloat) * 4 * w * h);
   if (!rgba) {
      _mesa_unmap_pbo_source(ctx, unpack);
      _mesa_error(ctx, GL_OUT_OF_MEMORY, "%s", where);
      return NULL;
   }
   if (unpack->SwapBytes) {
      const GLint size = _mesa_sizeof_packed_type(type);

      if (size == 2 || size == 4) {
         swapped = malloc(_mesa_image_image_stride(unpack, w, h, format, type));
         if (swapped) {
            _mesa_swap_bytes_2d_image(format, type, unpack, w, h, swapped, src);
            src = swapped;
         }
      }
   }
   _mesa_format_convert(rgba, RGBA32_FLOAT, 4 * sizeof(GLfloat) * w,
                        _mesa_image_address(dims, unpack, src, w, h, format,
                                            type, 0, 0, 0),
                        _mesa_format_from_format_and_type(format, type),
                        _mesa_image_row_stride(unpack, w, format, type), w, h,
                        NULL);
   free(swapped);
   _mesa_unmap_pbo_source(ctx, unpack);
   if (transfer)
      _mesa_apply_rgba_transfer_ops(ctx, transfer, w * h, (GLfloat (*)[4]) rgba);
   return rgba;
}

/* RGBA float -> client memory as ReadPixels packs it (luminance = R + G + B) */
static void
pack_rgba(struct gl_context *ctx, GLuint dims, GLsizei w, GLsizei h,
          GLfloat *rgba, GLenum format, GLenum type,
          const struct gl_pixelstore_attrib *pack, GLsizei bufsize,
          GLvoid *pixels, const char *where)
{
   GLvoid *dst;
   GLint i;

   dst = _mesa_map_validate_pbo_dest(ctx, dims, pack, w, h, 1, format, type,
                                     bufsize, pixels, where);
   if (!dst)
      return;
   if (format == GL_LUMINANCE || format == GL_LUMINANCE_ALPHA)
      for (i = 0; i < w * h; i++)
         rgba[4 * i] += rgba[4 * i + 1] + rgba[4 * i + 2];
   _mesa_format_convert(_mesa_image_address(dims, pack, dst, w, h, format,
                                            type, 0, 0, 0),
                        _mesa_format_from_format_and_type(format, type),
                        _mesa_image_row_stride(pack, w, format, type),
                        rgba, RGBA32_FLOAT, 4 * sizeof(GLfloat) * w, w, h,
                        NULL);
   if (pack->SwapBytes) {
      const GLint size = _mesa_sizeof_packed_type(type);
      GLubyte *row = _mesa_image_address(dims, pack, dst, w, h, format, type, 0, 0, 0);
      const GLint stride = _mesa_image_row_stride(pack, w, format, type);
      const GLint n = w * _mesa_components_in_format(format);

      for (i = 0; i < h; i++, row += stride) {
         if (size == 2)
            _mesa_swap2((GLushort *) row, n);
         else if (size == 4)
            _mesa_swap4((GLuint *) row, n);
      }
   }
   _mesa_unmap_pbo_dest(ctx, pack);
}

static bool
check_format_type(struct gl_context *ctx, GLenum format, GLenum type,
                  const char *where)
{
   GLenum err = _mesa_error_check_format_and_type(ctx, format, type);

   if (err != GL_NO_ERROR) {
      _mesa_error(ctx, err, "%s(format/type)", where);
      return false;
   }
   if (!_mesa_is_color_format(format) || format == GL_COLOR_INDEX ||
       _mesa_is_enum_format_integer(format)) {
      _mesa_error(ctx, GL_INVALID_ENUM, "%s(format)", where);
      return false;
   }
   return true;
}

/* table and filter internal formats: base of the six colour bases */
static GLenum
color_base(struct gl_context *ctx, GLenum ifmt, bool intensity)
{
   const GLint b = _mesa_base_tex_format(ctx, ifmt);

   switch (b) {
   case GL_INTENSITY:
      return intensity ? b : 0;
   case GL_ALPHA:
   case GL_LUMINANCE:
   case GL_LUMINANCE_ALPHA:
   case GL_RGB:
   case GL_RGBA:
      return b;
   default:
      return 0;
   }
}

/* RGBA reduced to the components of base (GetColorTable / GetTexImage
 * convention: L and I in R, missing colour 0, missing alpha 1)
 */
static void
reduce_rgba(GLenum base, GLfloat *c)
{
   switch (base) {
   case GL_ALPHA:
      c[0] = c[1] = c[2] = 0.0f;
      break;
   case GL_LUMINANCE:
      c[1] = c[2] = c[0];
      c[3] = 1.0f;
      break;
   case GL_LUMINANCE_ALPHA:
      c[1] = c[2] = c[0];
      break;
   case GL_INTENSITY:
      c[1] = c[2] = c[3] = c[0];
      break;
   case GL_RGB:
      c[3] = 1.0f;
      break;
   default:
      break;
   }
}

/* components a table / filter of base replaces: R G B A bits */
static unsigned
base_mask(GLenum base)
{
   switch (base) {
   case GL_ALPHA:
      return 0x8;
   case GL_LUMINANCE:
   case GL_RGB:
      return 0x7;
   default:
      return 0xf;
   }
}

/* ------------------------------------------------------------------ */
/* the pipeline (GL 1.2.1 §3.6.5) on host images */

static bool
cm_identity(const struct dri_imaging *img)
{
   return !memcmp(img->cm[img->cm_top], identity, sizeof(identity));
}

static bool
sb_default(const GLfloat *s, const GLfloat *b)
{
   return !memcmp(s, one4, sizeof(one4)) && !memcmp(b, zero4, sizeof(zero4));
}

static void
table_lookup(const struct img_table *t, GLfloat *rgba, GLint n)
{
   const unsigned mask = base_mask(t->base);
   const GLfloat s = (GLfloat) (t->width - 1);
   GLint i, c;

   for (i = 0; i < n; i++, rgba += 4) {
      for (c = 0; c < 4; c++) {
         if (mask & (1 << c)) {
            const GLint k = (GLint) (clampf(rgba[c]) * s + 0.5f);

            /* L, I tables index each component into their R (§5.12.1) */
            rgba[c] = t->rgba[4 * k + (t->base == GL_LUMINANCE ||
                                       t->base == GL_INTENSITY ||
                                       (t->base == GL_LUMINANCE_ALPHA && c < 3) ? 0 : c)];
         }
      }
   }
}

/* REDUCE convolution; the components the filter base lacks are the source
 * pixel under the filter's centre (libGLcore stores a delta there [T])
 */
static GLfloat *
convolve(const struct img_conv *f, const GLfloat *src, GLint w, GLint h,
         GLint *ow, GLint *oh)
{
   const GLint fw = f->w, fh = f->h, nw = w - fw + 1, nh = h - fh + 1;
   const unsigned mask = base_mask(f->base);
   GLfloat *dst;
   GLint x, y, i, j, c;

   *ow = MAX2(nw, 0);
   *oh = MAX2(nh, 0);
   dst = malloc(sizeof(GLfloat) * 4 * MAX2(*ow * *oh, 1));
   if (!dst)
      return NULL;
   for (y = 0; y < nh; y++) {
      for (x = 0; x < nw; x++) {
         GLfloat *d = dst + 4 * (y * nw + x);
         const GLfloat *ctr = src + 4 * ((y + (fh - 1) / 2) * w + x + (fw - 1) / 2);

         for (c = 0; c < 4; c++) {
            GLfloat sum = 0.0f;

            if (!(mask & (1 << c))) {
               d[c] = ctr[c];
               continue;
            }
            for (j = 0; j < fh; j++)
               for (i = 0; i < fw; i++)
                  sum += src[4 * ((y + j) * w + x + i) + c] * f->f[4 * (j * fw + i) + c];
            d[c] = sum;
         }
      }
   }
   return dst;
}

static void
scale_bias(GLfloat *rgba, GLint n, const GLfloat *s, const GLfloat *b)
{
   GLint i, c;

   for (i = 0; i < n; i++, rgba += 4)
      for (c = 0; c < 4; c++)
         rgba[c] = rgba[c] * s[c] + b[c];
}

static void
histogram(struct dri_imaging *img, const GLfloat *rgba, GLint n)
{
   const unsigned mask = base_mask(img->hist.ifmt == GL_LUMINANCE_ALPHA ?
                                   GL_RGBA : img->hist.ifmt);
   const GLfloat s = (GLfloat) (img->hist.width - 1);
   GLint i, c;

   if (!img->hist.count)
      return;
   for (i = 0; i < n; i++, rgba += 4)
      for (c = 0; c < 4; c++)
         if (mask & (1 << c))
            img->hist.count[4 * (GLint) (clampf(rgba[c]) * s + 0.5f) + c]++;
}

static void
minmax(struct dri_imaging *img, const GLfloat *rgba, GLint n)
{
   GLint i, c;

   for (i = 0; i < n; i++, rgba += 4) {
      for (c = 0; c < 4; c++) {
         img->mm.min[c] = MIN2(img->mm.min[c], rgba[c]);
         img->mm.max[c] = MAX2(img->mm.max[c], rgba[c]);
      }
   }
}

/*
 * The imaging operations after Mesa's pixel transfer on a dims-dimensional
 * w x h image: returns the image (realloc'd or new; size in *w, *h), NULL
 * with *w = 0 when a sink discards it
 */
static GLfloat *
apply(struct dri_imaging *img, GLuint dims, GLfloat *rgba, GLint *w, GLint *h)
{
   const struct img_conv *f = NULL;
   GLint n = *w * *h;

   if ((img->enables & EN_CT) && img->ct[CT_COLOR].base)
      table_lookup(&img->ct[CT_COLOR], rgba, n);
   if (dims == 1 && (img->enables & EN_C1D) && img->conv[CV_1D].base)
      f = &img->conv[CV_1D];
   else if (dims == 2 && (img->enables & EN_C2D) && img->conv[CV_2D].base)
      f = &img->conv[CV_2D];
   else if (dims == 2 && (img->enables & EN_SEP) && img->conv[CV_SEP].base)
      f = &img->conv[CV_SEP];
   if (f) {
      GLint nw, nh;
      GLfloat *c = convolve(f, rgba, *w, *h, &nw, &nh);

      free(rgba);
      if (!c)
         return NULL;
      rgba = c;
      *w = nw;
      *h = nh;
      n = nw * nh;
      /* post-convolution scale/bias with a convolution only [T: c2-post-sb-only] */
      scale_bias(rgba, n, img->pc_scale, img->pc_bias);
   }
   if ((img->enables & EN_PCCT) && img->ct[CT_POSTCONV].base)
      table_lookup(&img->ct[CT_POSTCONV], rgba, n);
   if (!cm_identity(img)) {
      const GLfloat *m = img->cm[img->cm_top];
      GLfloat *p = rgba;
      GLint i;

      for (i = 0; i < n; i++, p += 4) {
         const GLfloat r = p[0], g = p[1], b = p[2], a = p[3];

         p[0] = m[0] * r + m[4] * g + m[8] * b + m[12] * a;
         p[1] = m[1] * r + m[5] * g + m[9] * b + m[13] * a;
         p[2] = m[2] * r + m[6] * g + m[10] * b + m[14] * a;
         p[3] = m[3] * r + m[7] * g + m[11] * b + m[15] * a;
      }
   }
   scale_bias(rgba, n, img->pcm_scale, img->pcm_bias);
   if ((img->enables & EN_PCMCT) && img->ct[CT_POSTCM].base)
      table_lookup(&img->ct[CT_POSTCM], rgba, n);
   if (img->enables & EN_HIST) {
      histogram(img, rgba, n);
      if (img->hist.sink) {
         free(rgba);
         *w = *h = 0;
         return NULL;
      }
   }
   if ((img->enables & EN_MINMAX) && img->mm.ifmt) {
      minmax(img, rgba, n);
      if (img->mm.sink) {
         free(rgba);
         *w = *h = 0;
         return NULL;
      }
   }
   return rgba;
}

bool
dri_imaging_bypass(struct gl_context *ctx)
{
   const struct dri_imaging *img = IMG(ctx);

   return !img || img->bypass;
}

bool
dri_imaging_active(struct gl_context *ctx)
{
   const struct dri_imaging *img = IMG(ctx);

   return img && !img->bypass &&
          ((img->enables & ~EN_C1D) || !cm_identity(img) ||
           !sb_default(img->pcm_scale, img->pcm_bias));
}

/* any imaging for a 1D (texture) image */
static bool
active_1d(const struct dri_imaging *img)
{
   return img && !img->bypass &&
          ((img->enables & ~(EN_C2D | EN_SEP)) || !cm_identity(img) ||
           !sb_default(img->pcm_scale, img->pcm_bias));
}

/* ------------------------------------------------------------------ */
/* host images through the driver's own paths */

/* RGBA float of a w x h window rectangle (the driver's readback) */
static GLfloat *
read_rgba(struct gl_context *ctx, GLint x, GLint y, GLsizei w, GLsizei h)
{
   struct img_plain pl;
   GLubyte *ub = malloc(4 * w * h);
   GLfloat *f = malloc(sizeof(GLfloat) * 4 * w * h);
   GLint i;

   if (!ub || !f) {
      free(ub);
      free(f);
      _mesa_error(ctx, GL_OUT_OF_MEMORY, "imaging readback");
      return NULL;
   }
   memset(ub, 0, 4 * w * h);
   plain_begin(ctx, &pl);
   ctx->Driver.ReadPixels(ctx, x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, &ctx->Pack, ub);
   plain_end(ctx, &pl);
   for (i = 0; i < 4 * w * h; i++)
      f[i] = UBYTE_TO_FLOAT(ub[i]);
   free(ub);
   return f;
}

/* the pipeline result drawn at window (x, y) as RGBA ub */
static void
draw_rgba(struct gl_context *ctx, GLint x, GLint y, GLsizei w, GLsizei h,
          const GLfloat *rgba)
{
   struct img_plain pl;
   GLubyte *ub;
   GLint i;

   if (w <= 0 || h <= 0)
      return;
   ub = malloc(4 * w * h);
   if (!ub) {
      _mesa_error(ctx, GL_OUT_OF_MEMORY, "imaging draw");
      return;
   }
   for (i = 0; i < 4 * w * h; i++)
      UNCLAMPED_FLOAT_TO_UBYTE(ub[i], rgba[i]);
   plain_begin(ctx, &pl);
   ctx->Driver.DrawPixels(ctx, x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, &ctx->Unpack, ub);
   plain_end(ctx, &pl);
   free(ub);
}

void
dri_imaging_draw_pixels(struct gl_context *ctx, GLint x, GLint y,
                           GLsizei w, GLsizei h, GLenum format, GLenum type,
                           const struct gl_pixelstore_attrib *unpack,
                           const GLvoid *pixels)
{
   GLfloat *rgba;
   GLint nw = w, nh = h;

   if (w <= 0 || h <= 0)
      return;
   rgba = unpack_rgba(ctx, 2, w, h, format, type, pixels, unpack, true,
                      "glDrawPixels");
   if (!rgba)
      return;
   rgba = apply(IMG(ctx), 2, rgba, &nw, &nh);
   if (rgba)
      draw_rgba(ctx, x, y, nw, nh, rgba);
   free(rgba);
}

void
dri_imaging_copy_pixels(struct gl_context *ctx, GLint sx, GLint sy,
                           GLsizei w, GLsizei h, GLint dx, GLint dy)
{
   GLfloat *rgba;
   GLint nw = w, nh = h;

   if (w <= 0 || h <= 0)
      return;
   rgba = read_rgba(ctx, sx, sy, w, h);
   if (!rgba)
      return;
   if (ctx->_ImageTransferState)
      _mesa_apply_rgba_transfer_ops(ctx, ctx->_ImageTransferState, w * h,
                                    (GLfloat (*)[4]) rgba);
   rgba = apply(IMG(ctx), 2, rgba, &nw, &nh);
   if (rgba)
      draw_rgba(ctx, dx, dy, nw, nh, rgba);
   free(rgba);
}

/* libGLcore reads back as without imaging and applies it on the host [T:
 * ct-op-rp, hist-op-rp words = plain-rp]
 */
void
dri_imaging_read_pixels(struct gl_context *ctx, GLint x, GLint y,
                           GLsizei w, GLsizei h, GLenum format, GLenum type,
                           const struct gl_pixelstore_attrib *pack,
                           GLvoid *pixels)
{
   GLfloat *rgba;
   GLint nw = w, nh = h;

   if (w <= 0 || h <= 0)
      return;
   rgba = read_rgba(ctx, x, y, w, h);
   if (!rgba)
      return;
   if (ctx->_ImageTransferState)
      _mesa_apply_rgba_transfer_ops(ctx, ctx->_ImageTransferState, w * h,
                                    (GLfloat (*)[4]) rgba);
   rgba = apply(IMG(ctx), 2, rgba, &nw, &nh);
   if (rgba && nw > 0 && nh > 0)
      pack_rgba(ctx, 2, nw, nh, rgba, format, type, pack, INT_MAX, pixels,
                "glReadPixels");
   free(rgba);
}

/* ------------------------------------------------------------------ */
/* SGI_color_table */

static int
ct_target(GLenum target, bool *proxy)
{
   *proxy = false;
   switch (target) {
   case GL_PROXY_COLOR_TABLE:
      *proxy = true;
      /* fallthrough */
   case GL_COLOR_TABLE:
      return CT_COLOR;
   case GL_PROXY_POST_CONVOLUTION_COLOR_TABLE:
      *proxy = true;
      /* fallthrough */
   case GL_POST_CONVOLUTION_COLOR_TABLE:
      return CT_POSTCONV;
   case GL_PROXY_POST_COLOR_MATRIX_COLOR_TABLE:
      *proxy = true;
      /* fallthrough */
   case GL_POST_COLOR_MATRIX_COLOR_TABLE:
      return CT_POSTCM;
   default:
      return -1;
   }
}

/* entries scaled, biased and clamped as GL stores them */
static void
table_store(struct gl_context *ctx, struct img_table *t, GLint start,
            GLint n, const GLfloat *rgba)
{
   GLint i, c;

   for (i = 0; i < n; i++) {
      GLfloat *d = t->rgba + 4 * (start + i);

      for (c = 0; c < 4; c++)
         d[c] = clampf(rgba[4 * i + c] * t->scale[c] + t->bias[c]);
      reduce_rgba(t->base, d);
   }
   t->serial++;
}

static void
color_table(struct gl_context *ctx, GLenum target, GLenum ifmt, GLsizei width,
            const GLfloat *rgba, const char *where)
{
   struct dri_imaging *img = IMG(ctx);
   const GLenum base = color_base(ctx, ifmt, true);
   bool proxy;
   const int i = ct_target(target, &proxy);
   struct img_table *t;

   if (i < 0) {
      _mesa_error(ctx, GL_INVALID_ENUM, "%s(target)", where);
      return;
   }
   if (!base) {
      _mesa_error(ctx, GL_INVALID_ENUM, "%s(internalformat)", where);
      return;
   }
   if (width < 1 || !util_is_power_of_two_nonzero(width)) {
      _mesa_error(ctx, GL_INVALID_VALUE, "%s(width)", where);
      return;
   }
   if (proxy) {
      img->proxy[i].width = width > MAX_TABLE ? 0 : width;
      img->proxy[i].ifmt = width > MAX_TABLE ? 0 : ifmt;
      return;
   }
   if (width > MAX_TABLE) {
      _mesa_error(ctx, GL_TABLE_TOO_LARGE, "%s", where);
      return;
   }
   t = &img->ct[i];
   if (t->width != width) {
      GLfloat *f = realloc(t->rgba, sizeof(GLfloat) * 4 * width);

      if (!f) {
         _mesa_error(ctx, GL_OUT_OF_MEMORY, "%s", where);
         return;
      }
      t->rgba = f;
   }
   t->ifmt = ifmt;
   t->base = base;
   t->width = width;
   table_store(ctx, t, 0, width, rgba);
}

static void GLAPIENTRY
img_ColorTable(GLenum target, GLenum ifmt, GLsizei width, GLenum format,
               GLenum type, const GLvoid *table)
{
   GET_CURRENT_CONTEXT(ctx);
   bool proxy;
   GLfloat *rgba;

   ASSERT_OUTSIDE_BEGIN_END(ctx);
   FLUSH_VERTICES(ctx, 0, 0);
   if (!check_format_type(ctx, format, type, "glColorTable"))
      return;
   if (ct_target(target, &proxy) >= 0 && proxy) {
      color_table(ctx, target, ifmt, width, NULL, "glColorTable");
      return;
   }
   if (width < 1 || width > MAX_TABLE || !util_is_power_of_two_nonzero(width)) {
      color_table(ctx, target, ifmt, width, NULL, "glColorTable");
      return;
   }
   rgba = unpack_rgba(ctx, 1, width, 1, format, type, table, &ctx->Unpack,
                      false, "glColorTable");
   if (rgba)
      color_table(ctx, target, ifmt, width, rgba, "glColorTable");
   free(rgba);
}

static void GLAPIENTRY
img_ColorSubTable(GLenum target, GLsizei start, GLsizei count, GLenum format,
                  GLenum type, const GLvoid *data)
{
   GET_CURRENT_CONTEXT(ctx);
   struct dri_imaging *img = IMG(ctx);
   bool proxy;
   const int i = ct_target(target, &proxy);
   GLfloat *rgba;

   ASSERT_OUTSIDE_BEGIN_END(ctx);
   FLUSH_VERTICES(ctx, 0, 0);
   if (i < 0 || proxy) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glColorSubTable(target)");
      return;
   }
   if (!check_format_type(ctx, format, type, "glColorSubTable"))
      return;
   if (start < 0 || count < 0 || start + count > img->ct[i].width) {
      _mesa_error(ctx, GL_INVALID_VALUE, "glColorSubTable(count)");
      return;
   }
   if (!count)
      return;
   rgba = unpack_rgba(ctx, 1, count, 1, format, type, data, &ctx->Unpack,
                      false, "glColorSubTable");
   if (rgba)
      table_store(ctx, &img->ct[i], start, count, rgba);
   free(rgba);
}

/* CopyColorTable reads as CopyPixels up to the RGBA conversion */
static void GLAPIENTRY
img_CopyColorTable(GLenum target, GLenum ifmt, GLint x, GLint y, GLsizei width)
{
   GET_CURRENT_CONTEXT(ctx);
   GLfloat *rgba;
   bool proxy;

   ASSERT_OUTSIDE_BEGIN_END(ctx);
   FLUSH_VERTICES(ctx, 0, 0);
   if (ct_target(target, &proxy) < 0 || proxy) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glCopyColorTable(target)");
      return;
   }
   if (width < 1 || width > MAX_TABLE || !util_is_power_of_two_nonzero(width)) {
      color_table(ctx, target, ifmt, width, NULL, "glCopyColorTable");
      return;
   }
   if (ctx->NewState)
      _mesa_update_state(ctx);
   rgba = read_rgba(ctx, x, y, width, 1);
   if (rgba)
      color_table(ctx, target, ifmt, width, rgba, "glCopyColorTable");
   free(rgba);
}

static void GLAPIENTRY
img_CopyColorSubTable(GLenum target, GLsizei start, GLint x, GLint y, GLsizei width)
{
   GET_CURRENT_CONTEXT(ctx);
   struct dri_imaging *img = IMG(ctx);
   bool proxy;
   const int i = ct_target(target, &proxy);
   GLfloat *rgba;

   ASSERT_OUTSIDE_BEGIN_END(ctx);
   FLUSH_VERTICES(ctx, 0, 0);
   if (i < 0 || proxy) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glCopyColorSubTable(target)");
      return;
   }
   if (start < 0 || width < 0 || start + width > img->ct[i].width) {
      _mesa_error(ctx, GL_INVALID_VALUE, "glCopyColorSubTable(width)");
      return;
   }
   if (!width)
      return;
   if (ctx->NewState)
      _mesa_update_state(ctx);
   rgba = read_rgba(ctx, x, y, width, 1);
   if (rgba)
      table_store(ctx, &img->ct[i], start, width, rgba);
   free(rgba);
}

static void
ct_parameter(GLenum target, GLenum pname, const GLfloat *v, const char *where)
{
   GET_CURRENT_CONTEXT(ctx);
   bool proxy;
   const int i = ct_target(target, &proxy);
   struct img_table *t;

   if (i < 0 || proxy) {
      _mesa_error(ctx, GL_INVALID_ENUM, "%s(target)", where);
      return;
   }
   t = &IMG(ctx)->ct[i];
   if (pname == GL_COLOR_TABLE_SCALE)
      memcpy(t->scale, v, sizeof(t->scale));
   else if (pname == GL_COLOR_TABLE_BIAS)
      memcpy(t->bias, v, sizeof(t->bias));
   else
      _mesa_error(ctx, GL_INVALID_ENUM, "%s(pname)", where);
}

static void GLAPIENTRY
img_ColorTableParameterfv(GLenum target, GLenum pname, const GLfloat *params)
{
   ct_parameter(target, pname, params, "glColorTableParameterfv");
}

static void GLAPIENTRY
img_ColorTableParameteriv(GLenum target, GLenum pname, const GLint *params)
{
   const GLfloat v[4] = { params[0], params[1], params[2], params[3] };

   ct_parameter(target, pname, v, "glColorTableParameteriv");
}

static void
get_color_table(GLenum target, GLenum format, GLenum type, GLsizei bufsize,
                GLvoid *data)
{
   GET_CURRENT_CONTEXT(ctx);
   struct img_table *t;
   bool proxy;
   const int i = ct_target(target, &proxy);
   GLfloat *rgba;

   ASSERT_OUTSIDE_BEGIN_END(ctx);
   if (i < 0 || proxy) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glGetColorTable(target)");
      return;
   }
   if (!check_format_type(ctx, format, type, "glGetColorTable"))
      return;
   t = &IMG(ctx)->ct[i];
   if (!t->base)
      return;
   rgba = malloc(sizeof(GLfloat) * 4 * t->width);
   if (!rgba) {
      _mesa_error(ctx, GL_OUT_OF_MEMORY, "glGetColorTable");
      return;
   }
   memcpy(rgba, t->rgba, sizeof(GLfloat) * 4 * t->width);
   pack_rgba(ctx, 1, t->width, 1, rgba, format, type, &ctx->Pack, bufsize,
             data, "glGetColorTable");
   free(rgba);
}

static void GLAPIENTRY
img_GetColorTable(GLenum target, GLenum format, GLenum type, GLvoid *data)
{
   get_color_table(target, format, type, INT_MAX, data);
}

static void GLAPIENTRY
img_GetnColorTableARB(GLenum target, GLenum format, GLenum type, GLsizei bufsize,
                      GLvoid *data)
{
   get_color_table(target, format, type, bufsize, data);
}

/* component sizes of the vendor's queries: 16-bit tables [T: ct-lum-size 16] */
static GLint
size_of(GLenum base, GLenum pname, GLenum red, GLint bits)
{
   static const GLenum comps[6][7] = {
      { GL_ALPHA, 0, 0, 0, 1, 0, 0 },
      { GL_LUMINANCE, 0, 0, 0, 0, 1, 0 },
      { GL_LUMINANCE_ALPHA, 0, 0, 0, 1, 1, 0 },
      { GL_INTENSITY, 0, 0, 0, 0, 0, 1 },
      { GL_RGB, 1, 1, 1, 0, 0, 0 },
      { GL_RGBA, 1, 1, 1, 1, 0, 0 },
   };
   const unsigned k = pname - red;
   unsigned i;

   for (i = 0; i < 6; i++)
      if (comps[i][0] == base && k < 6)
         return comps[i][1 + k] ? bits : 0;
   return 0;
}

static bool
get_ct_parameter(GLenum target, GLenum pname, GLfloat *v)
{
   GET_CURRENT_CONTEXT(ctx);
   struct dri_imaging *img = IMG(ctx);
   bool proxy;
   const int i = ct_target(target, &proxy);
   GLenum base;
   GLint width;

   if (i < 0) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glGetColorTableParameter(target)");
      return false;
   }
   width = proxy ? img->proxy[i].width : img->ct[i].width;
   base = proxy ? color_base(ctx, img->proxy[i].ifmt, true) : img->ct[i].base;
   switch (pname) {
   case GL_COLOR_TABLE_SCALE:
   case GL_COLOR_TABLE_BIAS:
      if (proxy)
         break;
      memcpy(v, pname == GL_COLOR_TABLE_SCALE ? img->ct[i].scale : img->ct[i].bias,
             4 * sizeof(GLfloat));
      return true;
   case GL_COLOR_TABLE_FORMAT:
      v[0] = proxy ? img->proxy[i].ifmt : img->ct[i].ifmt;
      return true;
   case GL_COLOR_TABLE_WIDTH:
      v[0] = width;
      return true;
   case GL_COLOR_TABLE_RED_SIZE ... GL_COLOR_TABLE_INTENSITY_SIZE:
      v[0] = width ? size_of(base, pname, GL_COLOR_TABLE_RED_SIZE, 16) : 0;
      return true;
   default:
      break;
   }
   _mesa_error(ctx, GL_INVALID_ENUM, "glGetColorTableParameter(pname)");
   return false;
}

static void GLAPIENTRY
img_GetColorTableParameterfv(GLenum target, GLenum pname, GLfloat *params)
{
   GLfloat v[4];

   if (get_ct_parameter(target, pname, v))
      memcpy(params, v, (pname == GL_COLOR_TABLE_SCALE || pname == GL_COLOR_TABLE_BIAS ? 4 : 1) *
             sizeof(GLfloat));
}

static void GLAPIENTRY
img_GetColorTableParameteriv(GLenum target, GLenum pname, GLint *params)
{
   GLfloat v[4];
   unsigned i;

   if (get_ct_parameter(target, pname, v))
      for (i = 0; i < (pname == GL_COLOR_TABLE_SCALE || pname == GL_COLOR_TABLE_BIAS ? 4u : 1u); i++)
         params[i] = (GLint) v[i];
}

/* ------------------------------------------------------------------ */
/* EXT_convolution */

static int
cv_target(GLenum target)
{
   switch (target) {
   case GL_CONVOLUTION_1D:
      return CV_1D;
   case GL_CONVOLUTION_2D:
      return CV_2D;
   case GL_SEPARABLE_2D:
      return CV_SEP;
   default:
      return -1;
   }
}

static bool
conv_check(struct gl_context *ctx, int want, GLenum target, GLenum ifmt,
           GLsizei w, GLsizei h, GLenum format, GLenum type, const char *where)
{
   if (cv_target(target) != want) {
      _mesa_error(ctx, GL_INVALID_ENUM, "%s(target)", where);
      return false;
   }
   if (!color_base(ctx, ifmt, true)) {
      _mesa_error(ctx, GL_INVALID_ENUM, "%s(internalformat)", where);
      return false;
   }
   if (w < 0 || w > MAX_CONV || h < 0 || h > MAX_CONV) {
      _mesa_error(ctx, GL_INVALID_VALUE, "%s(size)", where);
      return false;
   }
   return format == GL_NONE || check_format_type(ctx, format, type, where);
}

/* filter scale/bias applied at definition; the components of the base,
 * the others pass the centre pixel (convolve)
 */
static void
conv_store(struct img_conv *f, GLenum ifmt, GLenum base, GLint w, GLint h,
           GLfloat *rgba)
{
   GLint i, c;

   for (i = 0; i < w * h; i++) {
      for (c = 0; c < 4; c++)
         rgba[4 * i + c] = rgba[4 * i + c] * f->scale[c] + f->bias[c];
      reduce_rgba(base, rgba + 4 * i);
   }
   free(f->f);
   f->f = rgba;
   f->ifmt = ifmt;
   f->base = base;
   f->w = w;
   f->h = h;
}

static void GLAPIENTRY
img_ConvolutionFilter1D(GLenum target, GLenum ifmt, GLsizei w, GLenum format,
                        GLenum type, const GLvoid *image)
{
   GET_CURRENT_CONTEXT(ctx);
   GLfloat *rgba;

   ASSERT_OUTSIDE_BEGIN_END(ctx);
   FLUSH_VERTICES(ctx, 0, 0);
   if (!conv_check(ctx, CV_1D, target, ifmt, w, 1, format, type, "glConvolutionFilter1D"))
      return;
   rgba = unpack_rgba(ctx, 1, MAX2(w, 1), 1, format, type, image, &ctx->Unpack,
                      false, "glConvolutionFilter1D");
   if (rgba)
      conv_store(&IMG(ctx)->conv[CV_1D], ifmt, color_base(ctx, ifmt, true), w, 1, rgba);
}

static void GLAPIENTRY
img_ConvolutionFilter2D(GLenum target, GLenum ifmt, GLsizei w, GLsizei h,
                        GLenum format, GLenum type, const GLvoid *image)
{
   GET_CURRENT_CONTEXT(ctx);
   GLfloat *rgba;

   ASSERT_OUTSIDE_BEGIN_END(ctx);
   FLUSH_VERTICES(ctx, 0, 0);
   if (!conv_check(ctx, CV_2D, target, ifmt, w, h, format, type, "glConvolutionFilter2D"))
      return;
   rgba = unpack_rgba(ctx, 2, MAX2(w, 1), MAX2(h, 1), format, type, image,
                      &ctx->Unpack, false, "glConvolutionFilter2D");
   if (rgba)
      conv_store(&IMG(ctx)->conv[CV_2D], ifmt, color_base(ctx, ifmt, true), w, h, rgba);
}

/* the separable filter as its 2D outer product (libGLcore loads it as one
 * [T: sep-3x3 CRAM 0xf2])
 */
static void GLAPIENTRY
img_SeparableFilter2D(GLenum target, GLenum ifmt, GLsizei w, GLsizei h,
                      GLenum format, GLenum type, const GLvoid *row,
                      const GLvoid *column)
{
   GET_CURRENT_CONTEXT(ctx);
   struct img_conv *f = &IMG(ctx)->conv[CV_SEP];
   GLfloat *r, *c, *rgba;
   GLint i, j, k;
   GLenum base;

   ASSERT_OUTSIDE_BEGIN_END(ctx);
   FLUSH_VERTICES(ctx, 0, 0);
   if (!conv_check(ctx, CV_SEP, target, ifmt, w, h, format, type, "glSeparableFilter2D"))
      return;
   base = color_base(ctx, ifmt, true);
   r = unpack_rgba(ctx, 1, MAX2(w, 1), 1, format, type, row, &ctx->Unpack, false,
                   "glSeparableFilter2D");
   c = r ? unpack_rgba(ctx, 1, MAX2(h, 1), 1, format, type, column, &ctx->Unpack,
                       false, "glSeparableFilter2D") : NULL;
   rgba = c ? malloc(sizeof(GLfloat) * 4 * MAX2(w * h, 1)) : NULL;
   if (!rgba) {
      free(r);
      free(c);
      if (c)
         _mesa_error(ctx, GL_OUT_OF_MEMORY, "glSeparableFilter2D");
      return;
   }
   for (i = 0; i < w; i++)
      for (k = 0; k < 4; k++)
         r[4 * i + k] = r[4 * i + k] * f->scale[k] + f->bias[k];
   for (j = 0; j < h; j++)
      for (k = 0; k < 4; k++)
         c[4 * j + k] = c[4 * j + k] * f->scale[k] + f->bias[k];
   for (j = 0; j < h; j++) {
      for (i = 0; i < w; i++) {
         for (k = 0; k < 4; k++)
            rgba[4 * (j * w + i) + k] = r[4 * i + k] * c[4 * j + k];
         reduce_rgba(base, rgba + 4 * (j * w + i));
      }
   }
   for (i = 0; i < w; i++)
      reduce_rgba(base, r + 4 * i);
   for (j = 0; j < h; j++)
      reduce_rgba(base, c + 4 * j);
   free(f->f);
   free(f->row);
   free(f->col);
   f->f = rgba;
   f->row = r;
   f->col = c;
   f->ifmt = ifmt;
   f->base = base;
   f->w = w;
   f->h = h;
}

static void
copy_conv(GLenum target, int want, GLenum ifmt, GLint x, GLint y, GLsizei w,
          GLsizei h, const char *where)
{
   GET_CURRENT_CONTEXT(ctx);
   GLfloat *rgba;

   ASSERT_OUTSIDE_BEGIN_END(ctx);
   FLUSH_VERTICES(ctx, 0, 0);
   if (!conv_check(ctx, want, target, ifmt, w, h, GL_NONE, GL_NONE, where))
      return;
   if (ctx->NewState)
      _mesa_update_state(ctx);
   rgba = read_rgba(ctx, x, y, MAX2(w, 1), MAX2(h, 1));
   if (rgba)
      conv_store(&IMG(ctx)->conv[want], ifmt, color_base(ctx, ifmt, true), w, h, rgba);
}

static void GLAPIENTRY
img_CopyConvolutionFilter1D(GLenum target, GLenum ifmt, GLint x, GLint y, GLsizei w)
{
   copy_conv(target, CV_1D, ifmt, x, y, w, 1, "glCopyConvolutionFilter1D");
}

static void GLAPIENTRY
img_CopyConvolutionFilter2D(GLenum target, GLenum ifmt, GLint x, GLint y,
                            GLsizei w, GLsizei h)
{
   copy_conv(target, CV_2D, ifmt, x, y, w, h, "glCopyConvolutionFilter2D");
}

/* BORDER_MODE only REDUCE, no BORDER_COLOR [T: c2-border-* INVALID_ENUM] */
static void
conv_parameter(GLenum target, GLenum pname, const GLfloat *v, bool vec,
               const char *where)
{
   GET_CURRENT_CONTEXT(ctx);
   const int i = cv_target(target);
   struct img_conv *f;

   ASSERT_OUTSIDE_BEGIN_END(ctx);
   if (i < 0) {
      _mesa_error(ctx, GL_INVALID_ENUM, "%s(target)", where);
      return;
   }
   f = &IMG(ctx)->conv[i];
   switch (pname) {
   case GL_CONVOLUTION_BORDER_MODE:
      if ((GLenum) v[0] != GL_REDUCE)
         _mesa_error(ctx, GL_INVALID_ENUM, "%s(params)", where);
      return;
   case GL_CONVOLUTION_FILTER_SCALE:
   case GL_CONVOLUTION_FILTER_BIAS:
      if (!vec)
         break;
      memcpy(pname == GL_CONVOLUTION_FILTER_SCALE ? f->scale : f->bias, v,
             4 * sizeof(GLfloat));
      return;
   default:
      break;
   }
   _mesa_error(ctx, GL_INVALID_ENUM, "%s(pname)", where);
}

static void GLAPIENTRY
img_ConvolutionParameterf(GLenum target, GLenum pname, GLfloat param)
{
   conv_parameter(target, pname, &param, false, "glConvolutionParameterf");
}

static void GLAPIENTRY
img_ConvolutionParameterfv(GLenum target, GLenum pname, const GLfloat *params)
{
   conv_parameter(target, pname, params, true, "glConvolutionParameterfv");
}

static void GLAPIENTRY
img_ConvolutionParameteri(GLenum target, GLenum pname, GLint param)
{
   const GLfloat v = param;

   conv_parameter(target, pname, &v, false, "glConvolutionParameteri");
}

static void GLAPIENTRY
img_ConvolutionParameteriv(GLenum target, GLenum pname, const GLint *params)
{
   GLfloat v[4] = { params[0], 0, 0, 0 };

   if (pname != GL_CONVOLUTION_BORDER_MODE) {
      v[1] = params[1];
      v[2] = params[2];
      v[3] = params[3];
   }
   conv_parameter(target, pname, v, true, "glConvolutionParameteriv");
}

static void
get_conv(GLenum target, GLenum format, GLenum type, GLsizei bufsize, GLvoid *image)
{
   GET_CURRENT_CONTEXT(ctx);
   const int i = cv_target(target);
   struct img_conv *f;
   GLfloat *rgba;

   ASSERT_OUTSIDE_BEGIN_END(ctx);
   if (i < 0 || i == CV_SEP) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glGetConvolutionFilter(target)");
      return;
   }
   if (!check_format_type(ctx, format, type, "glGetConvolutionFilter"))
      return;
   f = &IMG(ctx)->conv[i];
   if (!f->base || !f->w || !f->h)
      return;
   rgba = malloc(sizeof(GLfloat) * 4 * f->w * f->h);
   if (!rgba)
      return;
   memcpy(rgba, f->f, sizeof(GLfloat) * 4 * f->w * f->h);
   pack_rgba(ctx, i == CV_1D ? 1 : 2, f->w, f->h, rgba, format, type, &ctx->Pack,
             bufsize, image, "glGetConvolutionFilter");
   free(rgba);
}

static void GLAPIENTRY
img_GetConvolutionFilter(GLenum target, GLenum format, GLenum type, GLvoid *image)
{
   get_conv(target, format, type, INT_MAX, image);
}

static void GLAPIENTRY
img_GetnConvolutionFilterARB(GLenum target, GLenum format, GLenum type,
                             GLsizei bufsize, GLvoid *image)
{
   get_conv(target, format, type, bufsize, image);
}

static void
get_sep(GLenum target, GLenum format, GLenum type, GLsizei rbuf, GLvoid *row,
        GLsizei cbuf, GLvoid *column)
{
   GET_CURRENT_CONTEXT(ctx);
   struct img_conv *f = &IMG(ctx)->conv[CV_SEP];
   GLfloat *t;

   ASSERT_OUTSIDE_BEGIN_END(ctx);
   if (target != GL_SEPARABLE_2D) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glGetSeparableFilter(target)");
      return;
   }
   if (!check_format_type(ctx, format, type, "glGetSeparableFilter") ||
       !f->base || !f->w || !f->h)
      return;
   t = malloc(sizeof(GLfloat) * 4 * MAX2(f->w, f->h));
   if (!t)
      return;
   memcpy(t, f->row, sizeof(GLfloat) * 4 * f->w);
   pack_rgba(ctx, 1, f->w, 1, t, format, type, &ctx->Pack, rbuf, row,
             "glGetSeparableFilter");
   memcpy(t, f->col, sizeof(GLfloat) * 4 * f->h);
   pack_rgba(ctx, 1, f->h, 1, t, format, type, &ctx->Pack, cbuf, column,
             "glGetSeparableFilter");
   free(t);
}

static void GLAPIENTRY
img_GetSeparableFilter(GLenum target, GLenum format, GLenum type, GLvoid *row,
                       GLvoid *column, GLvoid *span)
{
   get_sep(target, format, type, INT_MAX, row, INT_MAX, column);
}

static void GLAPIENTRY
img_GetnSeparableFilterARB(GLenum target, GLenum format, GLenum type,
                           GLsizei rbuf, GLvoid *row, GLsizei cbuf,
                           GLvoid *column, GLvoid *span)
{
   get_sep(target, format, type, rbuf, row, cbuf, column);
}

/* MAX_CONVOLUTION_WIDTH / HEIGHT 7 for all targets [T: c-params] */
static bool
get_conv_parameter(GLenum target, GLenum pname, GLfloat *v, unsigned *n)
{
   GET_CURRENT_CONTEXT(ctx);
   const int i = cv_target(target);
   const struct img_conv *f;

   if (i < 0) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glGetConvolutionParameter(target)");
      return false;
   }
   f = &IMG(ctx)->conv[i];
   *n = 1;
   switch (pname) {
   case GL_CONVOLUTION_BORDER_MODE:
      v[0] = GL_REDUCE;
      return true;
   case GL_CONVOLUTION_FILTER_SCALE:
   case GL_CONVOLUTION_FILTER_BIAS:
      memcpy(v, pname == GL_CONVOLUTION_FILTER_SCALE ? f->scale : f->bias,
             4 * sizeof(GLfloat));
      *n = 4;
      return true;
   case GL_CONVOLUTION_FORMAT:
      v[0] = f->ifmt ? f->ifmt : GL_RGBA;
      return true;
   case GL_CONVOLUTION_WIDTH:
      v[0] = f->w;
      return true;
   case GL_CONVOLUTION_HEIGHT:
      v[0] = f->h;
      return true;
   case GL_MAX_CONVOLUTION_WIDTH:
   case GL_MAX_CONVOLUTION_HEIGHT:
      v[0] = MAX_CONV;
      return true;
   default:
      break;
   }
   _mesa_error(ctx, GL_INVALID_ENUM, "glGetConvolutionParameter(pname)");
   return false;
}

static void GLAPIENTRY
img_GetConvolutionParameterfv(GLenum target, GLenum pname, GLfloat *params)
{
   GLfloat v[4];
   unsigned n;

   if (get_conv_parameter(target, pname, v, &n))
      memcpy(params, v, n * sizeof(GLfloat));
}

static void GLAPIENTRY
img_GetConvolutionParameteriv(GLenum target, GLenum pname, GLint *params)
{
   GLfloat v[4];
   unsigned n, i;

   if (get_conv_parameter(target, pname, v, &n))
      for (i = 0; i < n; i++)
         params[i] = (GLint) v[i];
}

/* ------------------------------------------------------------------ */
/* EXT_histogram */

static void GLAPIENTRY
img_Histogram(GLenum target, GLsizei width, GLenum ifmt, GLboolean sink)
{
   GET_CURRENT_CONTEXT(ctx);
   struct dri_imaging *img = IMG(ctx);
   GLuint *c;

   ASSERT_OUTSIDE_BEGIN_END(ctx);
   FLUSH_VERTICES(ctx, 0, 0);
   if (target != GL_HISTOGRAM && target != GL_PROXY_HISTOGRAM) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glHistogram(target)");
      return;
   }
   if (width < 1 || !util_is_power_of_two_nonzero(width)) {
      _mesa_error(ctx, GL_INVALID_VALUE, "glHistogram(width)");
      return;
   }
   if (!color_base(ctx, ifmt, false)) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glHistogram(internalformat)");
      return;
   }
   if (target == GL_PROXY_HISTOGRAM) {
      img->hist_proxy.width = width > MAX_HIST ? 0 : width;
      img->hist_proxy.ifmt = width > MAX_HIST ? 0 : ifmt;
      return;
   }
   if (width > MAX_HIST) {
      _mesa_error(ctx, GL_TABLE_TOO_LARGE, "glHistogram");
      return;
   }
   c = calloc(4 * width, sizeof(GLuint));
   if (!c) {
      _mesa_error(ctx, GL_OUT_OF_MEMORY, "glHistogram");
      return;
   }
   free(img->hist.count);
   img->hist.count = c;
   img->hist.width = width;
   img->hist.ifmt = color_base(ctx, ifmt, false);
   img->hist.sink = sink;
   if (img->hooks)
      img->hooks->hist_define(ctx, width);
}

static void GLAPIENTRY
img_ResetHistogram(GLenum target)
{
   GET_CURRENT_CONTEXT(ctx);
   struct dri_imaging *img = IMG(ctx);

   ASSERT_OUTSIDE_BEGIN_END(ctx);
   if (target != GL_HISTOGRAM) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glResetHistogram(target)");
      return;
   }
   if (img->hist.count)
      memset(img->hist.count, 0, 4 * img->hist.width * sizeof(GLuint));
   if (img->hooks)
      img->hooks->hist_reset(ctx);
}

/* the counts as unnormalized components of type (clamped to its range) */
static void
pack_counts(struct gl_context *ctx, const GLuint *count, GLint n, GLenum base,
            GLenum format, GLenum type, GLvoid *dst)
{
   const GLint nc = _mesa_components_in_format(format);
   GLint i, k;

   for (i = 0; i < n; i++) {
      GLdouble c[4] = { count[4 * i], count[4 * i + 1], count[4 * i + 2], count[4 * i + 3] };
      GLdouble v[4];

      if (base == GL_LUMINANCE || base == GL_LUMINANCE_ALPHA)
         c[1] = c[2] = 0;
      for (k = 0; k < nc; k++) {
         switch (format) {
         case GL_RED: v[k] = c[0]; break;
         case GL_GREEN: v[k] = c[1]; break;
         case GL_BLUE: v[k] = c[2]; break;
         case GL_ALPHA: v[k] = c[3]; break;
         case GL_LUMINANCE: v[k] = c[0]; break;
         case GL_LUMINANCE_ALPHA: v[k] = k ? c[3] : c[0]; break;
         case GL_BGR: case GL_BGRA: v[k] = k < 3 ? c[2 - k] : c[3]; break;
         case GL_ABGR_EXT: v[k] = c[3 - k]; break;
         default: v[k] = c[k]; break;
         }
         switch (type) {
         case GL_UNSIGNED_BYTE: ((GLubyte *) dst)[nc * i + k] = MIN2(v[k], 255); break;
         case GL_BYTE: ((GLbyte *) dst)[nc * i + k] = MIN2(v[k], 127); break;
         case GL_UNSIGNED_SHORT: ((GLushort *) dst)[nc * i + k] = MIN2(v[k], 65535); break;
         case GL_SHORT: ((GLshort *) dst)[nc * i + k] = MIN2(v[k], 32767); break;
         case GL_UNSIGNED_INT: ((GLuint *) dst)[nc * i + k] = v[k]; break;
         case GL_INT: ((GLint *) dst)[nc * i + k] = MIN2(v[k], INT_MAX); break;
         default: ((GLfloat *) dst)[nc * i + k] = v[k]; break;
         }
      }
   }
}

static void
get_histogram(GLenum target, GLboolean reset, GLenum format, GLenum type,
              GLsizei bufsize, GLvoid *values)
{
   GET_CURRENT_CONTEXT(ctx);
   struct dri_imaging *img = IMG(ctx);
   GLvoid *dst;

   ASSERT_OUTSIDE_BEGIN_END(ctx);
   if (target != GL_HISTOGRAM) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glGetHistogram(target)");
      return;
   }
   if (!check_format_type(ctx, format, type, "glGetHistogram"))
      return;
   if (_mesa_type_is_packed(type) || type == GL_HALF_FLOAT) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glGetHistogram(type)");
      return;
   }
   if (!img->hist.count)
      return;
   dst = _mesa_map_validate_pbo_dest(ctx, 1, &ctx->Pack, img->hist.width, 1, 1,
                                     format, type, bufsize, values, "glGetHistogram");
   if (!dst)
      return;
   if (img->hooks) {
      /* host counts (host-path transfers) and the board's */
      GLuint *c = malloc(4 * img->hist.width * sizeof(GLuint));

      if (c) {
         memcpy(c, img->hist.count, 4 * img->hist.width * sizeof(GLuint));
         img->hooks->hist_read(ctx, c, img->hist.width);
         pack_counts(ctx, c, img->hist.width, img->hist.ifmt, format, type,
                     _mesa_image_address1d(&ctx->Pack, dst, img->hist.width, format, type, 0));
         free(c);
      } else {
         _mesa_error(ctx, GL_OUT_OF_MEMORY, "glGetHistogram");
      }
   } else {
      pack_counts(ctx, img->hist.count, img->hist.width, img->hist.ifmt, format, type,
                  _mesa_image_address1d(&ctx->Pack, dst, img->hist.width, format, type, 0));
   }
   _mesa_unmap_pbo_dest(ctx, &ctx->Pack);
   if (reset) {
      memset(img->hist.count, 0, 4 * img->hist.width * sizeof(GLuint));
      if (img->hooks)
         img->hooks->hist_reset(ctx);
   }
}

static void GLAPIENTRY
img_GetHistogram(GLenum target, GLboolean reset, GLenum format, GLenum type,
                 GLvoid *values)
{
   get_histogram(target, reset, format, type, INT_MAX, values);
}

static void GLAPIENTRY
img_GetnHistogramARB(GLenum target, GLboolean reset, GLenum format, GLenum type,
                     GLsizei bufsize, GLvoid *values)
{
   get_histogram(target, reset, format, type, bufsize, values);
}

/* counter sizes 32 [T: hist-red-size] */
static bool
get_hist_parameter(GLenum target, GLenum pname, GLint *v)
{
   GET_CURRENT_CONTEXT(ctx);
   struct dri_imaging *img = IMG(ctx);
   const bool proxy = target == GL_PROXY_HISTOGRAM;
   const GLint width = proxy ? img->hist_proxy.width : img->hist.width;
   const GLenum ifmt = proxy ? img->hist_proxy.ifmt : img->hist.ifmt;

   if (target != GL_HISTOGRAM && !proxy) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glGetHistogramParameter(target)");
      return false;
   }
   switch (pname) {
   case GL_HISTOGRAM_WIDTH:
      *v = width;
      return true;
   case GL_HISTOGRAM_FORMAT:
      *v = width ? (GLint) ifmt : GL_RGBA;
      return true;
   case GL_HISTOGRAM_RED_SIZE ... GL_HISTOGRAM_LUMINANCE_SIZE:
      *v = width ? size_of(color_base(ctx, ifmt, false), pname, GL_HISTOGRAM_RED_SIZE, 32) : 0;
      return true;
   case GL_HISTOGRAM_SINK:
      *v = proxy ? 0 : img->hist.sink;
      return true;
   default:
      break;
   }
   _mesa_error(ctx, GL_INVALID_ENUM, "glGetHistogramParameter(pname)");
   return false;
}

static void GLAPIENTRY
img_GetHistogramParameteriv(GLenum target, GLenum pname, GLint *params)
{
   GLint v;

   if (get_hist_parameter(target, pname, &v))
      *params = v;
}

static void GLAPIENTRY
img_GetHistogramParameterfv(GLenum target, GLenum pname, GLfloat *params)
{
   GLint v;

   if (get_hist_parameter(target, pname, &v))
      *params = v;
}

/* GL's reset values; libGLcore writes min 1.0, max 0.0 [T: CRAM 0x1ac] */
static void
mm_reset(struct dri_imaging *img)
{
   unsigned c;

   for (c = 0; c < 4; c++) {
      img->mm.min[c] = FLT_MAX;
      img->mm.max[c] = -FLT_MAX;
   }
}

static void GLAPIENTRY
img_Minmax(GLenum target, GLenum ifmt, GLboolean sink)
{
   GET_CURRENT_CONTEXT(ctx);
   struct dri_imaging *img = IMG(ctx);

   ASSERT_OUTSIDE_BEGIN_END(ctx);
   FLUSH_VERTICES(ctx, 0, 0);
   if (target != GL_MINMAX) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glMinmax(target)");
      return;
   }
   if (!color_base(ctx, ifmt, false)) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glMinmax(internalformat)");
      return;
   }
   img->mm.ifmt = ifmt;
   img->mm.sink = sink;
   mm_reset(img);
   if (img->hooks)
      img->hooks->mm_reset(ctx);
}

static void GLAPIENTRY
img_ResetMinmax(GLenum target)
{
   GET_CURRENT_CONTEXT(ctx);

   ASSERT_OUTSIDE_BEGIN_END(ctx);
   if (target != GL_MINMAX) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glResetMinmax(target)");
      return;
   }
   mm_reset(IMG(ctx));
   if (IMG(ctx)->hooks)
      IMG(ctx)->hooks->mm_reset(ctx);
}

static void
get_minmax(GLenum target, GLboolean reset, GLenum format, GLenum type,
           GLsizei bufsize, GLvoid *values)
{
   GET_CURRENT_CONTEXT(ctx);
   struct dri_imaging *img = IMG(ctx);
   GLfloat v[8];
   unsigned c;

   ASSERT_OUTSIDE_BEGIN_END(ctx);
   if (target != GL_MINMAX) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glGetMinmax(target)");
      return;
   }
   if (!check_format_type(ctx, format, type, "glGetMinmax"))
      return;
   for (c = 0; c < 4; c++) {
      /* nothing seen: the reset values */
      v[c] = img->mm.min[c];
      v[4 + c] = img->mm.max[c];
   }
   if (img->hooks)
      img->hooks->mm_read(ctx, v);
   reduce_rgba(color_base(ctx, img->mm.ifmt ? img->mm.ifmt : GL_RGBA, false), v);
   reduce_rgba(color_base(ctx, img->mm.ifmt ? img->mm.ifmt : GL_RGBA, false), v + 4);
   pack_rgba(ctx, 1, 2, 1, v, format, type, &ctx->Pack, bufsize, values,
             "glGetMinmax");
   if (reset) {
      mm_reset(img);
      if (img->hooks)
         img->hooks->mm_reset(ctx);
   }
}

static void GLAPIENTRY
img_GetMinmax(GLenum target, GLboolean reset, GLenum format, GLenum type,
              GLvoid *values)
{
   get_minmax(target, reset, format, type, INT_MAX, values);
}

static void GLAPIENTRY
img_GetnMinmaxARB(GLenum target, GLboolean reset, GLenum format, GLenum type,
                  GLsizei bufsize, GLvoid *values)
{
   get_minmax(target, reset, format, type, bufsize, values);
}

static bool
get_mm_parameter(GLenum target, GLenum pname, GLint *v)
{
   GET_CURRENT_CONTEXT(ctx);
   struct dri_imaging *img = IMG(ctx);

   if (target != GL_MINMAX) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glGetMinmaxParameter(target)");
      return false;
   }
   if (pname == GL_MINMAX_FORMAT) {
      *v = img->mm.ifmt ? (GLint) img->mm.ifmt : GL_RGBA;
      return true;
   }
   if (pname == GL_MINMAX_SINK) {
      *v = img->mm.sink;
      return true;
   }
   _mesa_error(ctx, GL_INVALID_ENUM, "glGetMinmaxParameter(pname)");
   return false;
}

static void GLAPIENTRY
img_GetMinmaxParameteriv(GLenum target, GLenum pname, GLint *params)
{
   GLint v;

   if (get_mm_parameter(target, pname, &v))
      *params = v;
}

static void GLAPIENTRY
img_GetMinmaxParameterfv(GLenum target, GLenum pname, GLfloat *params)
{
   GLint v;

   if (get_mm_parameter(target, pname, &v))
      *params = v;
}

/* ------------------------------------------------------------------ */
/* enables, pixel transfer, queries, attributes */

static GLbitfield
cap_bit(GLenum cap)
{
   switch (cap) {
   case GL_COLOR_TABLE: return EN_CT;
   case GL_POST_CONVOLUTION_COLOR_TABLE: return EN_PCCT;
   case GL_POST_COLOR_MATRIX_COLOR_TABLE: return EN_PCMCT;
   case GL_CONVOLUTION_1D: return EN_C1D;
   case GL_CONVOLUTION_2D: return EN_C2D;
   case GL_SEPARABLE_2D: return EN_SEP;
   case GL_HISTOGRAM: return EN_HIST;
   case GL_MINMAX: return EN_MINMAX;
   default: return 0;
   }
}

static void
set_cap(GLenum cap, bool on)
{
   GET_CURRENT_CONTEXT(ctx);
   const GLbitfield b = cap_bit(cap);

   if (!b) {
      if (on)
         orig.Enable(cap);
      else
         orig.Disable(cap);
      return;
   }
   ASSERT_OUTSIDE_BEGIN_END(ctx);
   FLUSH_VERTICES(ctx, 0, 0);
   if (on)
      IMG(ctx)->enables |= b;
   else
      IMG(ctx)->enables &= ~b;
   /* libGLcore loads a table again after its Enable [T: ct-enable-only] */
   for (unsigned i = 0; i < CT_NUM; i++)
      if (b == ct_en[i])
         IMG(ctx)->ct[i].serial++;
}

static void GLAPIENTRY
img_Enable(GLenum cap)
{
   set_cap(cap, true);
}

static void GLAPIENTRY
img_Disable(GLenum cap)
{
   set_cap(cap, false);
}

static GLboolean GLAPIENTRY
img_IsEnabled(GLenum cap)
{
   GET_CURRENT_CONTEXT(ctx);
   const GLbitfield b = cap_bit(cap);

   if (!b)
      return ((GLboolean (GLAPIENTRYP)(GLenum)) orig.IsEnabled)(cap);
   return (IMG(ctx)->enables & b) != 0;
}

static GLfloat *
transfer_param(struct dri_imaging *img, GLenum pname)
{
   if (pname >= GL_POST_CONVOLUTION_RED_SCALE && pname <= GL_POST_CONVOLUTION_ALPHA_SCALE)
      return &img->pc_scale[pname - GL_POST_CONVOLUTION_RED_SCALE];
   if (pname >= GL_POST_CONVOLUTION_RED_BIAS && pname <= GL_POST_CONVOLUTION_ALPHA_BIAS)
      return &img->pc_bias[pname - GL_POST_CONVOLUTION_RED_BIAS];
   if (pname >= GL_POST_COLOR_MATRIX_RED_SCALE && pname <= GL_POST_COLOR_MATRIX_ALPHA_SCALE)
      return &img->pcm_scale[pname - GL_POST_COLOR_MATRIX_RED_SCALE];
   if (pname >= GL_POST_COLOR_MATRIX_RED_BIAS && pname <= GL_POST_COLOR_MATRIX_ALPHA_BIAS)
      return &img->pcm_bias[pname - GL_POST_COLOR_MATRIX_RED_BIAS];
   return NULL;
}

static void GLAPIENTRY
img_PixelTransferf(GLenum pname, GLfloat param)
{
   GET_CURRENT_CONTEXT(ctx);
   GLfloat *p = transfer_param(IMG(ctx), pname);

   if (!p) {
      orig.PixelTransferf(pname, param);
      return;
   }
   ASSERT_OUTSIDE_BEGIN_END(ctx);
   FLUSH_VERTICES(ctx, 0, 0);
   *p = param;
}

static void GLAPIENTRY
img_PixelTransferi(GLenum pname, GLint param)
{
   GET_CURRENT_CONTEXT(ctx);

   if (!transfer_param(IMG(ctx), pname)) {
      orig.PixelTransferi(pname, param);
      return;
   }
   img_PixelTransferf(pname, (GLfloat) param);
}

/* imaging state of glGet*: values in v, count, -1 not imaging */
static int
get_state(struct gl_context *ctx, GLenum pname, GLfloat *v)
{
   struct dri_imaging *img = IMG(ctx);
   const GLbitfield b = cap_bit(pname);
   const GLfloat *p = transfer_param(img, pname);
   unsigned i;

   if (b) {
      v[0] = (img->enables & b) != 0;
      return 1;
   }
   if (p) {
      v[0] = *p;
      return 1;
   }
   switch (pname) {
   case GL_COLOR_MATRIX:
      memcpy(v, img->cm[img->cm_top], 16 * sizeof(GLfloat));
      return 16;
   case GL_TRANSPOSE_COLOR_MATRIX:
      for (i = 0; i < 16; i++)
         v[i] = img->cm[img->cm_top][(i % 4) * 4 + i / 4];
      return 16;
   case GL_COLOR_MATRIX_STACK_DEPTH:
      v[0] = img->cm_top + 1;
      return 1;
   case GL_MAX_COLOR_MATRIX_STACK_DEPTH:
      v[0] = CM_DEPTH;
      return 1;
   case GL_MATRIX_MODE:
      if (!img->color_mode)
         return -1;
      v[0] = GL_COLOR;
      return 1;
   default:
      return -1;
   }
}

static void GLAPIENTRY
img_GetFloatv(GLenum pname, GLfloat *params)
{
   GET_CURRENT_CONTEXT(ctx);
   GLfloat v[16];
   const int n = get_state(ctx, pname, v);

   if (n < 0)
      orig.GetFloatv(pname, params);
   else
      memcpy(params, v, n * sizeof(GLfloat));
}

static void GLAPIENTRY
img_GetDoublev(GLenum pname, GLdouble *params)
{
   GET_CURRENT_CONTEXT(ctx);
   GLfloat v[16];
   const int n = get_state(ctx, pname, v);
   int i;

   if (n < 0)
      orig.GetDoublev(pname, params);
   for (i = 0; i < n; i++)
      params[i] = v[i];
}

static void GLAPIENTRY
img_GetIntegerv(GLenum pname, GLint *params)
{
   GET_CURRENT_CONTEXT(ctx);
   GLfloat v[16];
   const int n = get_state(ctx, pname, v);
   int i;

   if (n < 0)
      orig.GetIntegerv(pname, params);
   for (i = 0; i < n; i++)
      params[i] = (GLint) lroundf(v[i]);
}

static void GLAPIENTRY
img_GetBooleanv(GLenum pname, GLboolean *params)
{
   GET_CURRENT_CONTEXT(ctx);
   GLfloat v[16];
   const int n = get_state(ctx, pname, v);
   int i;

   if (n < 0)
      orig.GetBooleanv(pname, params);
   for (i = 0; i < n; i++)
      params[i] = v[i] != 0.0f;
}

/* enables in the enable and pixel groups, the post scale/bias in the pixel
 * group, the matrix mode in the transform group (GL 1.2.1 table 6.17)
 */
static void GLAPIENTRY
img_PushAttrib(GLbitfield mask)
{
   GET_CURRENT_CONTEXT(ctx);
   struct dri_imaging *img = IMG(ctx);
   const GLuint depth = ctx->AttribStackDepth;
   struct img_attr *a;

   orig.PushAttrib(mask);
   if (ctx->AttribStackDepth != depth + 1 || img->attr_depth >= MAX_ATTRIB_STACK_DEPTH)
      return;
   a = &img->attr[img->attr_depth++];
   a->mask = mask;
   a->enables = img->enables;
   memcpy(a->pc_scale, img->pc_scale, sizeof(a->pc_scale));
   memcpy(a->pc_bias, img->pc_bias, sizeof(a->pc_bias));
   memcpy(a->pcm_scale, img->pcm_scale, sizeof(a->pcm_scale));
   memcpy(a->pcm_bias, img->pcm_bias, sizeof(a->pcm_bias));
   a->color_mode = img->color_mode;
}

static void GLAPIENTRY
img_PopAttrib(void)
{
   GET_CURRENT_CONTEXT(ctx);
   struct dri_imaging *img = IMG(ctx);
   const GLuint depth = ctx->AttribStackDepth;
   const struct img_attr *a;

   orig.PopAttrib();
   if (ctx->AttribStackDepth + 1 != depth || !img->attr_depth)
      return;
   a = &img->attr[--img->attr_depth];
   if (a->mask & (GL_ENABLE_BIT | GL_PIXEL_MODE_BIT))
      img->enables = a->enables;
   if (a->mask & GL_PIXEL_MODE_BIT) {
      memcpy(img->pc_scale, a->pc_scale, sizeof(a->pc_scale));
      memcpy(img->pc_bias, a->pc_bias, sizeof(a->pc_bias));
      memcpy(img->pcm_scale, a->pcm_scale, sizeof(a->pcm_scale));
      memcpy(img->pcm_bias, a->pcm_bias, sizeof(a->pcm_bias));
   }
   if (a->mask & GL_TRANSFORM_BIT)
      img->color_mode = a->color_mode;
}

/* ------------------------------------------------------------------ */
/* SGI_color_matrix: MatrixMode(GL_COLOR) and the matrix calls in it */

static void
cm_mult(struct dri_imaging *img, const GLfloat *b)
{
   GLfloat *a = img->cm[img->cm_top], r[16];
   unsigned i, j;

   for (i = 0; i < 4; i++)
      for (j = 0; j < 4; j++)
         r[j * 4 + i] = a[i] * b[j * 4] + a[4 + i] * b[j * 4 + 1] +
                        a[8 + i] * b[j * 4 + 2] + a[12 + i] * b[j * 4 + 3];
   memcpy(a, r, sizeof(r));
}

#define CM_BEGIN(call) \
   GET_CURRENT_CONTEXT(ctx); \
   struct dri_imaging *img = IMG(ctx); \
   if (!img->color_mode) { \
      call; \
      return; \
   } \
   ASSERT_OUTSIDE_BEGIN_END(ctx)

static void GLAPIENTRY
img_MatrixMode(GLenum mode)
{
   GET_CURRENT_CONTEXT(ctx);
   struct dri_imaging *img = IMG(ctx);

   if (mode != GL_COLOR) {
      img->color_mode = false;
      orig.MatrixMode(mode);
      return;
   }
   ASSERT_OUTSIDE_BEGIN_END(ctx);
   img->color_mode = true;
}

static void GLAPIENTRY
img_LoadIdentity(void)
{
   CM_BEGIN(orig.LoadIdentity());
   memcpy(img->cm[img->cm_top], identity, sizeof(identity));
}

static void GLAPIENTRY
img_LoadMatrixf(const GLfloat *m)
{
   CM_BEGIN(orig.LoadMatrixf(m));
   memcpy(img->cm[img->cm_top], m, 16 * sizeof(GLfloat));
}

static void GLAPIENTRY
img_LoadMatrixd(const GLdouble *m)
{
   unsigned i;

   CM_BEGIN(orig.LoadMatrixd(m));
   for (i = 0; i < 16; i++)
      img->cm[img->cm_top][i] = m[i];
}

static void GLAPIENTRY
img_MultMatrixf(const GLfloat *m)
{
   CM_BEGIN(orig.MultMatrixf(m));
   cm_mult(img, m);
}

static void GLAPIENTRY
img_MultMatrixd(const GLdouble *m)
{
   GLfloat f[16];
   unsigned i;

   CM_BEGIN(orig.MultMatrixd(m));
   for (i = 0; i < 16; i++)
      f[i] = m[i];
   cm_mult(img, f);
}

static void
transpose(GLfloat *d, const GLfloat *s)
{
   unsigned i;

   for (i = 0; i < 16; i++)
      d[i] = s[(i % 4) * 4 + i / 4];
}

static void GLAPIENTRY
img_LoadTransposeMatrixf(const GLfloat *m)
{
   CM_BEGIN(orig.LoadTransposeMatrixf(m));
   transpose(img->cm[img->cm_top], m);
}

static void GLAPIENTRY
img_LoadTransposeMatrixd(const GLdouble *m)
{
   GLfloat f[16];
   unsigned i;

   CM_BEGIN(orig.LoadTransposeMatrixd(m));
   for (i = 0; i < 16; i++)
      f[i] = m[i];
   transpose(img->cm[img->cm_top], f);
}

static void GLAPIENTRY
img_MultTransposeMatrixf(const GLfloat *m)
{
   GLfloat t[16];

   CM_BEGIN(orig.MultTransposeMatrixf(m));
   transpose(t, m);
   cm_mult(img, t);
}

static void GLAPIENTRY
img_MultTransposeMatrixd(const GLdouble *m)
{
   GLfloat f[16], t[16];
   unsigned i;

   CM_BEGIN(orig.MultTransposeMatrixd(m));
   for (i = 0; i < 16; i++)
      f[i] = m[i];
   transpose(t, f);
   cm_mult(img, t);
}

static void
cm_rotate(struct dri_imaging *img, GLfloat angle, GLfloat x, GLfloat y, GLfloat z)
{
   const GLfloat len = sqrtf(x * x + y * y + z * z);
   const GLfloat a = angle * (GLfloat) M_PI / 180.0f, c = cosf(a), s = sinf(a);
   GLfloat m[16];

   if (len == 0.0f)
      return;
   x /= len;
   y /= len;
   z /= len;
   m[0] = x * x * (1 - c) + c;
   m[1] = y * x * (1 - c) + z * s;
   m[2] = x * z * (1 - c) - y * s;
   m[3] = 0;
   m[4] = x * y * (1 - c) - z * s;
   m[5] = y * y * (1 - c) + c;
   m[6] = y * z * (1 - c) + x * s;
   m[7] = 0;
   m[8] = x * z * (1 - c) + y * s;
   m[9] = y * z * (1 - c) - x * s;
   m[10] = z * z * (1 - c) + c;
   m[11] = 0;
   m[12] = m[13] = m[14] = 0;
   m[15] = 1;
   cm_mult(img, m);
}

static void GLAPIENTRY
img_Rotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z)
{
   CM_BEGIN(orig.Rotatef(angle, x, y, z));
   cm_rotate(img, angle, x, y, z);
}

static void GLAPIENTRY
img_Rotated(GLdouble angle, GLdouble x, GLdouble y, GLdouble z)
{
   CM_BEGIN(orig.Rotated(angle, x, y, z));
   cm_rotate(img, angle, x, y, z);
}

static void
cm_scale_translate(struct dri_imaging *img, bool scale, GLfloat x, GLfloat y, GLfloat z)
{
   GLfloat m[16];

   memcpy(m, identity, sizeof(m));
   if (scale) {
      m[0] = x;
      m[5] = y;
      m[10] = z;
   } else {
      m[12] = x;
      m[13] = y;
      m[14] = z;
   }
   cm_mult(img, m);
}

static void GLAPIENTRY
img_Scalef(GLfloat x, GLfloat y, GLfloat z)
{
   CM_BEGIN(orig.Scalef(x, y, z));
   cm_scale_translate(img, true, x, y, z);
}

static void GLAPIENTRY
img_Scaled(GLdouble x, GLdouble y, GLdouble z)
{
   CM_BEGIN(orig.Scaled(x, y, z));
   cm_scale_translate(img, true, x, y, z);
}

static void GLAPIENTRY
img_Translatef(GLfloat x, GLfloat y, GLfloat z)
{
   CM_BEGIN(orig.Translatef(x, y, z));
   cm_scale_translate(img, false, x, y, z);
}

static void GLAPIENTRY
img_Translated(GLdouble x, GLdouble y, GLdouble z)
{
   CM_BEGIN(orig.Translated(x, y, z));
   cm_scale_translate(img, false, x, y, z);
}

static void GLAPIENTRY
img_Frustum(GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f)
{
   GLfloat m[16] = { 0 };

   CM_BEGIN(orig.Frustum(l, r, b, t, n, f));
   if (n <= 0 || f <= 0 || n == f || l == r || t == b) {
      _mesa_error(ctx, GL_INVALID_VALUE, "glFrustum");
      return;
   }
   m[0] = 2 * n / (r - l);
   m[5] = 2 * n / (t - b);
   m[8] = (r + l) / (r - l);
   m[9] = (t + b) / (t - b);
   m[10] = -(f + n) / (f - n);
   m[11] = -1;
   m[14] = -2 * f * n / (f - n);
   cm_mult(img, m);
}

static void GLAPIENTRY
img_Ortho(GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f)
{
   GLfloat m[16] = { 0 };

   CM_BEGIN(orig.Ortho(l, r, b, t, n, f));
   if (l == r || b == t || n == f) {
      _mesa_error(ctx, GL_INVALID_VALUE, "glOrtho");
      return;
   }
   m[0] = 2 / (r - l);
   m[5] = 2 / (t - b);
   m[10] = -2 / (f - n);
   m[12] = -(r + l) / (r - l);
   m[13] = -(t + b) / (t - b);
   m[14] = -(f + n) / (f - n);
   m[15] = 1;
   cm_mult(img, m);
}

static void GLAPIENTRY
img_PushMatrix(void)
{
   CM_BEGIN(orig.PushMatrix());
   if (img->cm_top + 1 >= CM_DEPTH) {
      _mesa_error(ctx, GL_STACK_OVERFLOW, "glPushMatrix");
      return;
   }
   memcpy(img->cm[img->cm_top + 1], img->cm[img->cm_top], sizeof(img->cm[0]));
   img->cm_top++;
}

static void GLAPIENTRY
img_PopMatrix(void)
{
   CM_BEGIN(orig.PopMatrix());
   if (!img->cm_top) {
      _mesa_error(ctx, GL_STACK_UNDERFLOW, "glPopMatrix");
      return;
   }
   img->cm_top--;
}

/* ------------------------------------------------------------------ */
/* texture images: the pipeline on the host, the result loaded as RGBA
 * float (libGLcore on IMPACT runs it on the board's texture load path)
 */

static bool
tex_imaging(struct gl_context *ctx, GLuint dims, GLenum format)
{
   struct dri_imaging *img = IMG(ctx);

   if (!_mesa_is_color_format(format) || _mesa_is_enum_format_integer(format))
      return false;
   return dims == 1 ? active_1d(img) : dri_imaging_active(ctx);
}

/* the output size of the convolution for a w x h image */
static void
conv_size(struct dri_imaging *img, GLuint dims, GLsizei *w, GLsizei *h)
{
   const struct img_conv *f = NULL;

   if (dims == 1 && (img->enables & EN_C1D) && img->conv[CV_1D].base)
      f = &img->conv[CV_1D];
   else if (dims == 2 && (img->enables & EN_C2D) && img->conv[CV_2D].base)
      f = &img->conv[CV_2D];
   else if (dims == 2 && (img->enables & EN_SEP) && img->conv[CV_SEP].base)
      f = &img->conv[CV_SEP];
   if (f) {
      *w = MAX2(*w - f->w + 1, 0);
      if (dims == 2)
         *h = MAX2(*h - f->h + 1, 0);
   }
}

static GLfloat *
tex_source(struct gl_context *ctx, GLuint dims, GLsizei *w, GLsizei *h,
           GLenum format, GLenum type, const GLvoid *pixels, const char *where)
{
   GLfloat *rgba;
   GLint nw = *w, nh = *h;

   if (!check_format_type(ctx, format, type, where))
      return NULL;
   rgba = unpack_rgba(ctx, dims, *w, *h, format, type, pixels, &ctx->Unpack,
                      true, where);
   if (!rgba)
      return NULL;
   rgba = apply(IMG(ctx), dims, rgba, &nw, &nh);
   *w = nw;
   *h = nh;
   return rgba;
}

static GLfloat *
tex_copy_source(struct gl_context *ctx, GLuint dims, GLint x, GLint y,
                GLsizei *w, GLsizei *h)
{
   GLfloat *rgba;
   GLint nw = *w, nh = *h;

   if (ctx->NewState)
      _mesa_update_state(ctx);
   rgba = read_rgba(ctx, x, y, MAX2(*w, 1), MAX2(*h, 1));
   if (!rgba)
      return NULL;
   if (ctx->_ImageTransferState)
      _mesa_apply_rgba_transfer_ops(ctx, ctx->_ImageTransferState, nw * nh,
                                    (GLfloat (*)[4]) rgba);
   rgba = apply(IMG(ctx), dims, rgba, &nw, &nh);
   *w = nw;
   *h = nh;
   return rgba;
}

static void GLAPIENTRY
img_TexImage1D(GLenum target, GLint level, GLint ifmt, GLsizei w, GLint border,
               GLenum format, GLenum type, const GLvoid *pixels)
{
   GET_CURRENT_CONTEXT(ctx);
   struct img_plain pl;
   GLsizei h = 1;
   GLfloat *rgba;

   if (!tex_imaging(ctx, 1, format) || (!pixels && !ctx->Unpack.BufferObj)) {
      if (tex_imaging(ctx, 1, format))
         conv_size(IMG(ctx), 1, &w, &h);
      orig.TexImage1D(target, level, ifmt, w, border, format, type, pixels);
      return;
   }
   rgba = tex_source(ctx, 1, &w, &h, format, type, pixels, "glTexImage1D");
   if (!rgba)
      return;
   plain_begin(ctx, &pl);
   orig.TexImage1D(target, level, ifmt, w, border, GL_RGBA, GL_FLOAT, rgba);
   plain_end(ctx, &pl);
   free(rgba);
}

static void GLAPIENTRY
img_TexImage2D(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h,
               GLint border, GLenum format, GLenum type, const GLvoid *pixels)
{
   GET_CURRENT_CONTEXT(ctx);
   struct img_plain pl;
   GLfloat *rgba;

   if (!tex_imaging(ctx, 2, format) || (!pixels && !ctx->Unpack.BufferObj)) {
      if (tex_imaging(ctx, 2, format))
         conv_size(IMG(ctx), 2, &w, &h);
      orig.TexImage2D(target, level, ifmt, w, h, border, format, type, pixels);
      return;
   }
   rgba = tex_source(ctx, 2, &w, &h, format, type, pixels, "glTexImage2D");
   if (!rgba)
      return;
   plain_begin(ctx, &pl);
   orig.TexImage2D(target, level, ifmt, w, h, border, GL_RGBA, GL_FLOAT, rgba);
   plain_end(ctx, &pl);
   free(rgba);
}

static void GLAPIENTRY
img_TexSubImage1D(GLenum target, GLint level, GLint x, GLsizei w,
                  GLenum format, GLenum type, const GLvoid *pixels)
{
   GET_CURRENT_CONTEXT(ctx);
   struct img_plain pl;
   GLsizei h = 1;
   GLfloat *rgba;

   if (!tex_imaging(ctx, 1, format)) {
      orig.TexSubImage1D(target, level, x, w, format, type, pixels);
      return;
   }
   rgba = tex_source(ctx, 1, &w, &h, format, type, pixels, "glTexSubImage1D");
   if (!rgba)
      return;
   plain_begin(ctx, &pl);
   orig.TexSubImage1D(target, level, x, w, GL_RGBA, GL_FLOAT, rgba);
   plain_end(ctx, &pl);
   free(rgba);
}

static void GLAPIENTRY
img_TexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w,
                  GLsizei h, GLenum format, GLenum type, const GLvoid *pixels)
{
   GET_CURRENT_CONTEXT(ctx);
   struct img_plain pl;
   GLfloat *rgba;

   if (!tex_imaging(ctx, 2, format)) {
      orig.TexSubImage2D(target, level, x, y, w, h, format, type, pixels);
      return;
   }
   rgba = tex_source(ctx, 2, &w, &h, format, type, pixels, "glTexSubImage2D");
   if (!rgba)
      return;
   plain_begin(ctx, &pl);
   orig.TexSubImage2D(target, level, x, y, w, h, GL_RGBA, GL_FLOAT, rgba);
   plain_end(ctx, &pl);
   free(rgba);
}

static void GLAPIENTRY
img_CopyTexImage1D(GLenum target, GLint level, GLenum ifmt, GLint x, GLint y,
                   GLsizei w, GLint border)
{
   GET_CURRENT_CONTEXT(ctx);
   struct img_plain pl;
   GLsizei h = 1;
   GLfloat *rgba;

   if (!active_1d(IMG(ctx)) || !color_base(ctx, ifmt, true)) {
      orig.CopyTexImage1D(target, level, ifmt, x, y, w, border);
      return;
   }
   rgba = tex_copy_source(ctx, 1, x, y, &w, &h);
   if (!rgba)
      return;
   plain_begin(ctx, &pl);
   orig.TexImage1D(target, level, ifmt, w, border, GL_RGBA, GL_FLOAT, rgba);
   plain_end(ctx, &pl);
   free(rgba);
}

static void GLAPIENTRY
img_CopyTexImage2D(GLenum target, GLint level, GLenum ifmt, GLint x, GLint y,
                   GLsizei w, GLsizei h, GLint border)
{
   GET_CURRENT_CONTEXT(ctx);
   struct img_plain pl;
   GLfloat *rgba;

   if (!dri_imaging_active(ctx) || !color_base(ctx, ifmt, true)) {
      orig.CopyTexImage2D(target, level, ifmt, x, y, w, h, border);
      return;
   }
   rgba = tex_copy_source(ctx, 2, x, y, &w, &h);
   if (!rgba)
      return;
   plain_begin(ctx, &pl);
   orig.TexImage2D(target, level, ifmt, w, h, border, GL_RGBA, GL_FLOAT, rgba);
   plain_end(ctx, &pl);
   free(rgba);
}

static void GLAPIENTRY
img_CopyTexSubImage1D(GLenum target, GLint level, GLint xo, GLint x, GLint y,
                      GLsizei w)
{
   GET_CURRENT_CONTEXT(ctx);
   struct img_plain pl;
   GLsizei h = 1;
   GLfloat *rgba;

   if (!active_1d(IMG(ctx))) {
      orig.CopyTexSubImage1D(target, level, xo, x, y, w);
      return;
   }
   rgba = tex_copy_source(ctx, 1, x, y, &w, &h);
   if (!rgba)
      return;
   plain_begin(ctx, &pl);
   orig.TexSubImage1D(target, level, xo, w, GL_RGBA, GL_FLOAT, rgba);
   plain_end(ctx, &pl);
   free(rgba);
}

static void GLAPIENTRY
img_CopyTexSubImage2D(GLenum target, GLint level, GLint xo, GLint yo, GLint x,
                      GLint y, GLsizei w, GLsizei h)
{
   GET_CURRENT_CONTEXT(ctx);
   struct img_plain pl;
   GLfloat *rgba;

   if (!dri_imaging_active(ctx)) {
      orig.CopyTexSubImage2D(target, level, xo, yo, x, y, w, h);
      return;
   }
   rgba = tex_copy_source(ctx, 2, x, y, &w, &h);
   if (!rgba)
      return;
   plain_begin(ctx, &pl);
   orig.TexSubImage2D(target, level, xo, yo, w, h, GL_RGBA, GL_FLOAT, rgba);
   plain_end(ctx, &pl);
   free(rgba);
}

/* ------------------------------------------------------------------ */

/* GL_EXTENSIONS of the context with the imaging extension names appended */
const char *
dri_imaging_extensions(struct gl_context *ctx)
{
   /* appended to Mesa's list, whose names each end with a space */
   static const char names[] = "GL_EXT_convolution GL_EXT_histogram GL_SGI_color_matrix GL_SGI_color_table ";
   struct dri_imaging *img = IMG(ctx);
   char *base;

   if (!img)
      return NULL;
   if (img->ext)
      return img->ext;
   base = (char *) _mesa_make_extension_string(ctx);
   if (!base)
      return NULL;
   img->ext = malloc(strlen(base) + sizeof(names));
   if (img->ext) {
      strcpy(img->ext, base);
      strcat(img->ext, names);
   }
   free(base);
   return img->ext;
}

bool
dri_imaging_init(struct gl_context *ctx)
{
   struct _glapi_table *t = ctx->Exec, *s = ctx->Save;
   struct dri_imaging *img;
   unsigned i;

   img = calloc(1, sizeof(*img));
   if (!img)
      return false;
   for (i = 0; i < CT_NUM; i++)
      memcpy(img->ct[i].scale, one4, sizeof(one4));
   for (i = 0; i < CV_NUM; i++)
      memcpy(img->conv[i].scale, one4, sizeof(one4));
   memcpy(img->pc_scale, one4, sizeof(one4));
   memcpy(img->pcm_scale, one4, sizeof(one4));
   memcpy(img->cm[0], identity, sizeof(identity));
   img->mm.ifmt = GL_RGBA;
   mm_reset(img);
   if (!registry_add(ctx, img)) {
      free(img);
      return false;
   }

#define HOOK(name) \
   orig.name = (void *) GET_##name(t); \
   SET_##name(t, img_##name)
#define ORIG_HOOK(name, args) HOOK(name);
   ORIG_LIST(ORIG_HOOK)
#undef ORIG_HOOK
#undef HOOK
#define SET(name) SET_##name(t, img_##name)
   SET(ColorTable); SET(ColorSubTable); SET(CopyColorTable); SET(CopyColorSubTable);
   SET(ColorTableParameterfv); SET(ColorTableParameteriv);
   SET(GetColorTable); SET(GetnColorTableARB);
   SET(GetColorTableParameterfv); SET(GetColorTableParameteriv);
   SET(ConvolutionFilter1D); SET(ConvolutionFilter2D); SET(SeparableFilter2D);
   SET(CopyConvolutionFilter1D); SET(CopyConvolutionFilter2D);
   SET(ConvolutionParameterf); SET(ConvolutionParameterfv);
   SET(ConvolutionParameteri); SET(ConvolutionParameteriv);
   SET(GetConvolutionFilter); SET(GetnConvolutionFilterARB);
   SET(GetSeparableFilter); SET(GetnSeparableFilterARB);
   SET(GetConvolutionParameterfv); SET(GetConvolutionParameteriv);
   SET(Histogram); SET(ResetHistogram); SET(GetHistogram); SET(GetnHistogramARB);
   SET(GetHistogramParameterfv); SET(GetHistogramParameteriv);
   SET(Minmax); SET(ResetMinmax); SET(GetMinmax); SET(GetnMinmaxARB);
   SET(GetMinmaxParameterfv); SET(GetMinmaxParameteriv);
#undef SET
   /* queries run at once in display-list compile mode too; the table and
    * filter definitions are not recorded (no dlist opcodes in Mesa 21.3)
    */
   if (s) {
#define SAVE(name) SET_##name(s, img_##name)
      SAVE(IsEnabled); SAVE(GetBooleanv); SAVE(GetIntegerv); SAVE(GetFloatv);
      SAVE(GetDoublev); SAVE(GetColorTable); SAVE(GetnColorTableARB);
      SAVE(GetColorTableParameterfv); SAVE(GetColorTableParameteriv);
      SAVE(GetConvolutionFilter); SAVE(GetnConvolutionFilterARB);
      SAVE(GetSeparableFilter); SAVE(GetnSeparableFilterARB);
      SAVE(GetConvolutionParameterfv); SAVE(GetConvolutionParameteriv);
      SAVE(GetHistogram); SAVE(GetnHistogramARB); SAVE(GetHistogramParameterfv);
      SAVE(GetHistogramParameteriv); SAVE(GetMinmax); SAVE(GetnMinmaxARB);
      SAVE(GetMinmaxParameterfv); SAVE(GetMinmaxParameteriv);
#undef SAVE
   }
   return true;
}

void
dri_imaging_destroy(struct gl_context *ctx)
{
   struct dri_imaging *img = IMG(ctx);
   unsigned i;

   if (!img)
      return;
   registry_remove(ctx);
   for (i = 0; i < CT_NUM; i++)
      free(img->ct[i].rgba);
   for (i = 0; i < CV_NUM; i++) {
      free(img->conv[i].f);
      free(img->conv[i].row);
      free(img->conv[i].col);
   }
   free(img->hist.count);
   free(img->ext);
   free(img);
}

/* ------------------------------------------------------------------ */
/* the state of board stages */

unsigned
dri_imaging_stages(struct gl_context *ctx)
{
   const struct dri_imaging *img = IMG(ctx);
   unsigned st = 0, i;

   if (!img || img->bypass)
      return 0;
   for (i = 0; i < CT_NUM; i++)
      if ((img->enables & ct_en[i]) && img->ct[i].base)
         st |= DRI_IMAGING_CT << i;
   if (img->enables & (EN_C2D | EN_SEP))
      st |= DRI_IMAGING_CONV;
   if (img->enables & (EN_HIST | EN_MINMAX))
      st |= DRI_IMAGING_HISTMM;
   if (!cm_identity(img))
      st |= DRI_IMAGING_CM;
   if (!sb_default(img->pc_scale, img->pc_bias))
      st |= DRI_IMAGING_PC_SB;
   if (!sb_default(img->pcm_scale, img->pcm_bias))
      st |= DRI_IMAGING_PCM_SB;
   return st;
}

bool
dri_imaging_table(struct gl_context *ctx, unsigned i, struct dri_imaging_table *out)
{
   const struct dri_imaging *img = IMG(ctx);

   if (!img || i >= CT_NUM || !img->ct[i].base)
      return false;
   out->base = img->ct[i].base;
   out->width = img->ct[i].width;
   out->rgba = img->ct[i].rgba;
   out->serial = img->ct[i].serial;
   return true;
}

const GLfloat *
dri_imaging_color_matrix(struct gl_context *ctx)
{
   const struct dri_imaging *img = IMG(ctx);

   return img ? img->cm[img->cm_top] : identity;
}

void
dri_imaging_pcm_scale_bias(struct gl_context *ctx, const GLfloat **scale, const GLfloat **bias)
{
   const struct dri_imaging *img = IMG(ctx);

   *scale = img ? img->pcm_scale : one4;
   *bias = img ? img->pcm_bias : zero4;
}

bool
dri_imaging_conv(struct gl_context *ctx, struct dri_imaging_conv *out)
{
   const struct dri_imaging *img = IMG(ctx);
   const struct img_conv *f;

   if (!img || img->bypass)
      return false;
   if ((img->enables & EN_C2D) && img->conv[CV_2D].base)
      f = &img->conv[CV_2D];
   else if ((img->enables & EN_SEP) && img->conv[CV_SEP].base)
      f = &img->conv[CV_SEP];
   else
      return false;
   out->separable = f == &img->conv[CV_SEP];
   out->base = f->base;
   out->w = f->w;
   out->h = f->h;
   out->f = f->f;
   out->row = f->row;
   out->col = f->col;
   out->pc_scale = img->pc_scale;
   out->pc_bias = img->pc_bias;
   return true;
}

bool
dri_imaging_histmm(struct gl_context *ctx, struct dri_imaging_histmm *out)
{
   const struct dri_imaging *img = IMG(ctx);

   memset(out, 0, sizeof(*out));
   if (!img || img->bypass)
      return false;
   out->hist = img->enables & EN_HIST;
   out->mm = (img->enables & EN_MINMAX) && img->mm.ifmt;
   out->hist_width = img->hist.width;
   out->hist_sink = img->hist.sink;
   out->mm_sink = img->mm.sink;
   return out->hist || out->mm;
}

void
dri_imaging_set_hooks(struct gl_context *ctx, const struct dri_imaging_hooks *hooks)
{
   struct dri_imaging *img = IMG(ctx);

   if (img)
      img->hooks = hooks;
}

/*
 * The active colour tables of a transfer whose only stages are colour
 * tables as one map of 256 8-bit input values (each output component
 * depends only on the same input component): a board LUT.  false: other
 * stages are active or a table is wider than max_width.
 */
bool
dri_imaging_tables_lut(struct gl_context *ctx, GLint max_width, GLfloat lut[256][4])
{
   struct dri_imaging *img = IMG(ctx);
   const unsigned st = dri_imaging_stages(ctx);
   unsigned i, e, c;

   if (!img || !st || (st & ~(DRI_IMAGING_CT | DRI_IMAGING_PCCT | DRI_IMAGING_PCMCT)))
      return false;
   for (i = 0; i < CT_NUM; i++)
      if ((st & (DRI_IMAGING_CT << i)) && img->ct[i].width > max_width)
         return false;
   for (e = 0; e < 256; e++)
      for (c = 0; c < 4; c++)
         lut[e][c] = e / 255.0f;
   for (i = 0; i < CT_NUM; i++)
      if (st & (DRI_IMAGING_CT << i))
         table_lookup(&img->ct[i], lut[0], 256);
   return true;
}
