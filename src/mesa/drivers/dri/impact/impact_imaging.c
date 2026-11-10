/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file impact_imaging.c
 * The imaging subset libGLcore exposes on IMPACT (3D command reference
 * §5.12): SGI_color_table, SGI_color_matrix, EXT_convolution and
 * EXT_histogram, IMPACT_DEBUG=noimaging turns it off.  Mesa 21.3 has only error
 * stubs for these: the driver installs its own exec dispatch entries and
 * keeps the state.  DrawPixels / CopyPixels of RGBA ub without zoom take the
 * three colour tables, the colour matrix and its scale/bias on the board's
 * pixel path as libGLcore does; convolution, histogram and minmax, ReadPixels
 * (libGLcore: readback, then host) and texture images run the GL pipeline on
 * the host, the board draws or loads the result.
 */

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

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

#include "impact_context.h"
#include "impact_imaging.h"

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

/* board chains in the short CRAM form: 13 pairs [T]; longer ones the
 * vendor writes as 0x8110 + inline words (§5.12.6), not done here
 */
#define MAX_CHAIN_PAIRS	13
/* 0x81 form up to 0x1ff bytes: 4 (4 pairs) + 0x20 */
#define MAX_CHAIN_PAIRS_LONG	24

struct img_table {
   GLenum ifmt, base;		/* 0: no table */
   GLint width;
   GLfloat scale[4], bias[4];
   GLfloat *rgba;		/* width x RGBA, components of base */
   uint32_t *words;		/* board LUT: R|G, then B|A, 16 bits each */
   bool loaded, eram;
   uint32_t index;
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

struct impact_imaging {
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
   bool board;			/* stage symbols of the microcode present */
   bool cm_loaded;		/* GE colour matrix loaded for a board draw */
   unsigned pending;		/* tables of the board draw in preparation */
   uint32_t sym_clamp[CT_NUM], sym_lut[CT_NUM], sym_i2f[CT_NUM], sym_cm_sb;
   /* IMPACT_DEBUG imagingboard: histogram memory (ERAM) and minmax memory
    * (CRAM) on the board, holding counts / values since their last reset
    */
   bool hist_eram, hist_used, mm_used;
   uint32_t hist_index;
   uint32_t sym_hist, sym_mm, sym_mm_mem, ent_hist, ent_mm;
   char *ext;
};

static const GLbitfield ct_en[CT_NUM] = { EN_CT, EN_PCCT, EN_PCMCT };
static bool board_hm(struct impact_context *imp);
static uint32_t hist_var(struct impact_context *imp);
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

static inline struct impact_imaging *
IMG(struct gl_context *ctx)
{
   return IMPACT_CONTEXT(ctx)->img;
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
cm_identity(const struct impact_imaging *img)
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
histogram(struct impact_imaging *img, const GLfloat *rgba, GLint n)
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
minmax(struct impact_imaging *img, const GLfloat *rgba, GLint n)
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
apply(struct impact_imaging *img, GLuint dims, GLfloat *rgba, GLint *w, GLint *h)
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
impact_imaging_bypass(struct impact_context *imp)
{
   return !imp->img || imp->img->bypass;
}

bool
impact_imaging_active(struct impact_context *imp)
{
   const struct impact_imaging *img = imp->img;

   return img && !img->bypass &&
          ((img->enables & ~EN_C1D) || !cm_identity(img) ||
           !sb_default(img->pcm_scale, img->pcm_bias));
}

/* any imaging for a 1D (texture) image */
static bool
active_1d(const struct impact_imaging *img)
{
   return img && !img->bypass &&
          ((img->enables & ~(EN_C2D | EN_SEP)) || !cm_identity(img) ||
           !sb_default(img->pcm_scale, img->pcm_bias));
}

/* ------------------------------------------------------------------ */
/* host images through the driver's own paths */

/* RGBA float of a w x h window rectangle (the board's readback) */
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
impact_imaging_draw_pixels(struct impact_context *imp, GLint x, GLint y,
                           GLsizei w, GLsizei h, GLenum format, GLenum type,
                           const struct gl_pixelstore_attrib *unpack,
                           const GLvoid *pixels)
{
   struct gl_context *ctx = &imp->glCtx;
   GLfloat *rgba;
   GLint nw = w, nh = h;

   if (w <= 0 || h <= 0)
      return;
   rgba = unpack_rgba(ctx, 2, w, h, format, type, pixels, unpack, true,
                      "glDrawPixels");
   if (!rgba)
      return;
   rgba = apply(imp->img, 2, rgba, &nw, &nh);
   if (rgba)
      draw_rgba(ctx, x, y, nw, nh, rgba);
   free(rgba);
}

void
impact_imaging_copy_pixels(struct impact_context *imp, GLint sx, GLint sy,
                           GLsizei w, GLsizei h, GLint dx, GLint dy)
{
   struct gl_context *ctx = &imp->glCtx;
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
   rgba = apply(imp->img, 2, rgba, &nw, &nh);
   if (rgba)
      draw_rgba(ctx, dx, dy, nw, nh, rgba);
   free(rgba);
}

/* libGLcore reads back as without imaging and applies it on the host [T:
 * ct-op-rp, hist-op-rp words = plain-rp]
 */
void
impact_imaging_read_pixels(struct impact_context *imp, GLint x, GLint y,
                           GLsizei w, GLsizei h, GLenum format, GLenum type,
                           const struct gl_pixelstore_attrib *pack,
                           GLvoid *pixels)
{
   struct gl_context *ctx = &imp->glCtx;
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
   rgba = apply(imp->img, 2, rgba, &nw, &nh);
   if (rgba && nw > 0 && nh > 0)
      pack_rgba(ctx, 2, nw, nh, rgba, format, type, pack, INT_MAX, pixels,
                "glReadPixels");
   free(rgba);
}

/* ------------------------------------------------------------------ */
/* board stages (§5.12.1): colour tables and the colour matrix of RGBA ub
 * DrawPixels / CopyPixels
 */

/* LUT layout of n entries: pieces of 256 from offset 0 (R|G) and off_ba
 * (B|A), block 2 off_ba, state word 5 [T: ct-rgba-1..2048]
 */
static void
lut_layout(unsigned n, uint32_t *ctl, uint32_t *off_ba)
{
   unsigned k = 0;

   while ((0x100u << (2 * k)) < n)
      k++;
   *ctl = 0xc + k;
   *off_ba = 0x100u << (2 * k);
}

/* 16-bit truncated [T: ct-float 1/65 -> 0x3f0], components the table lacks
 * as the identity i / (n - 1) [T: ct-if-*]
 */
static void
table_words(struct img_table *t)
{
   const unsigned mask = base_mask(t->base), n = t->width;
   GLint i, c;

   for (i = 0; i < t->width; i++) {
      uint32_t v[4];

      for (c = 0; c < 4; c++) {
         GLfloat f;

         if (mask & (1 << c))
            f = t->rgba[4 * i + c];
         else
            f = n > 1 ? (GLfloat) i / (GLfloat) (n - 1) : 0.0f;
         v[c] = (uint32_t) (clampf(f) * 65535.0f);
      }
      t->words[i] = v[0] << 16 | v[1];
      t->words[n + i] = v[2] << 16 | v[3];
   }
}

/* the table's ERAM block, released and requested again for every new table
 * as libGLcore (0x6d670013, 0x6d670012) [T]
 */
static bool
table_eram(struct impact_context *imp, struct img_table *t)
{
   const int fd = imp->screen->sPriv->fd;
   struct drm_impact_eram_alloc req;
   uint32_t ctl, off;

   if (t->eram) {
      struct drm_impact_eram_free fr = { .ctx = imp->hw_ctx, .index = t->index };

      impact_flush_cmds(imp);
      drmIoctl(fd, DRM_IOCTL_IMPACT_ERAM_FREE, &fr);
      t->eram = false;
   }
   lut_layout(t->width, &ctl, &off);
   memset(&req, 0, sizeof(req));
   req.ctx = imp->hw_ctx;
   req.size = 2 * off;
   if (drmIoctl(fd, DRM_IOCTL_IMPACT_ERAM_ALLOC, &req))
      return false;
   t->index = req.index;
   t->eram = true;
   return true;
}

static void
emit_color_matrix(struct impact_context *imp, const GLfloat *m)
{
   impact_prim_close(imp);
   impact_op1(&imp->cmd, IMP_OP_MATRIX_MODE, GL_COLOR);
   if (m == identity)
      impact_op0(&imp->cmd, IMP_OP_LOAD_IDENTITY);
   else
      impact_opf(&imp->cmd, IMP_OP_LOAD_MATRIX, 16, m);
   /* the matrix atom names its mode again before its next load */
   imp->mat_mode = GL_COLOR;
}

/* source, I2F, colour matrix, store; scale/bias 1, maps 3 */
bool
impact_imaging_board_possible(struct impact_context *imp)
{
   const struct gl_context *ctx = &imp->glCtx;
   struct impact_imaging *img = imp->img;
   unsigned i, pairs = 4;

   const bool hm = board_hm(imp);

   if (!img->board || (img->enables & (EN_C2D | EN_SEP)))
      return false;
   /* histogram / minmax: opt-in, no sinks (their draw words differ [T]),
    * the board's 256 counters
    */
   if (img->enables & EN_HIST) {
      if (!hm || img->hist.sink || !img->hist_eram || img->hist.width > 256)
         return false;
      pairs++;
   }
   if ((img->enables & EN_MINMAX) && img->mm.ifmt) {
      if (!hm || img->mm.sink)
         return false;
      pairs++;
   }
   for (i = 0; i < CT_NUM; i++)
      if ((img->enables & ct_en[i]) && img->ct[i].base)
         pairs += 3;
   if (!sb_default(img->pcm_scale, img->pcm_bias))
      pairs++;
   if (ctx->_ImageTransferState & IMAGE_SCALE_BIAS_BIT)
      pairs++;
   if (ctx->_ImageTransferState & IMAGE_MAP_COLOR_BIT)
      pairs += 3;
   /* 14+ pairs in the 0x8000 + bytes CRAM form (kernel op 0x81 rule) */
   return pairs <= (hm ? MAX_CHAIN_PAIRS_LONG : MAX_CHAIN_PAIRS);
}

bool
impact_imaging_board(struct impact_context *imp, struct impact_img_draw *s)
{
   struct impact_imaging *img = imp->img;
   unsigned i;

   if (!impact_imaging_board_possible(imp))
      return false;
   memset(s, 0, sizeof(*s));
   img->pending = 0;
   for (i = 0; i < CT_NUM; i++) {
      struct img_table *t = &img->ct[i];
      struct impact_img_lut *l;

      if (!(img->enables & ct_en[i]) || !t->base)
         continue;
      if (!t->loaded && !table_eram(imp, t))
         return false;
      if (i == CT_POSTCM)
         s->npre = s->nlut;
      l = &s->lut[s->nlut++];
      l->clamp = img->sym_clamp[i];
      l->lut = img->sym_lut[i];
      l->i2f = img->sym_i2f[i];
      l->var = imp->screen->ge_sym[IMPACT_SYM_EMH] + t->index;
      l->n = t->width;
      lut_layout(t->width, &l->ctl, &l->off_ba);
      if (!t->loaded) {
         l->rg = t->words;
         l->ba = t->words + t->width;
         img->pending |= 1u << i;
      }
   }
   if (!(img->enables & EN_PCMCT) || !img->ct[CT_POSTCM].base)
      s->npre = s->nlut;
   if (img->enables & EN_HIST) {
      s->hist = true;
      s->hist_addr = img->sym_hist;
      s->hist_entry = img->ent_hist;
      s->hist_var = hist_var(imp);
      s->hist_scale = (GLfloat) (img->hist.width - 1);
      img->hist_used = true;
   }
   if ((img->enables & EN_MINMAX) && img->mm.ifmt) {
      s->mm = true;
      s->mm_addr = img->sym_mm;
      s->mm_entry = img->ent_mm;
      img->mm_used = true;
   }
   /* a table load comes with the chain again [T: ct-rgba-*, ct-reload-same];
    * its stage words are never left out (the block may have moved)
    */
   if (img->pending) {
      imp->cmd.pp[IMPACT_PP_CHAIN].len = 0;
      impact_pp_stages_reset(&imp->cmd);
   }
   if (!sb_default(img->pcm_scale, img->pcm_bias)) {
      s->cm_sb = true;
      s->cm_sb_addr = img->sym_cm_sb;
      for (i = 0; i < 12; i++) {
         s->cm_sbv[2 * i] = img->pcm_bias[i % 4];
         s->cm_sbv[2 * i + 1] = img->pcm_scale[i % 4];
      }
   }
   /* the 0x1b4 stage of every chain applies the GE's colour matrix: loaded
    * for this transfer, identity again after it (texture loads and buffer
    * write-backs pass the same stage) [T: cm-* 0x2a04 {0x1800}]
    */
   if (!cm_identity(img)) {
      emit_color_matrix(imp, img->cm[img->cm_top]);
      img->cm_loaded = true;
   }
   return true;
}

void
impact_imaging_board_done(struct impact_context *imp)
{
   struct impact_imaging *img = imp->img;
   unsigned i;

   for (i = 0; i < CT_NUM; i++)
      if (img->pending & (1u << i))
         img->ct[i].loaded = true;
   img->pending = 0;
   if (img->cm_loaded) {
      emit_color_matrix(imp, identity);
      img->cm_loaded = false;
   }
}

/* ------------------------------------------------------------------ */
/* board histogram / minmax (§5.12.5), IMPACT_DEBUG imagingboard */

static bool
board_hm(struct impact_context *imp)
{
   return (IMPACT_DEBUG & IMPACT_DEBUG_IMAGING_BOARD) && imp->img->board &&
          imp->img->sym_hist != IMPACT_HQSYM_UNUSED && imp->img->sym_mm != IMPACT_HQSYM_UNUSED &&
          imp->img->sym_mm_mem != IMPACT_HQSYM_UNUSED;
}

static uint32_t
hist_var(struct impact_context *imp)
{
   return imp->screen->ge_sym[IMPACT_SYM_EMH] + imp->img->hist_index;
}

/* __glMgrResetHistogramMemory: 0x830c {0x100, 0, var} [T] */
static void
hist_reset_board(struct impact_context *imp)
{
   const uint32_t w[3] = { 0x100, 0, hist_var(imp) };

   impact_prim_close(imp);
   impact_opv(&imp->cmd, 0x83, 3, w);
   imp->img->hist_used = false;
}

/* __glMgrResetMinMaxMemory: CRAM 0x1ac {1.0 x 4, 0 x 4} [T] */
static void
mm_reset_board(struct impact_context *imp)
{
   static const uint32_t w[8] = {
      0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000, 0, 0, 0, 0
   };

   impact_prim_close(imp);
   impact_gemem(&imp->cmd, true, imp->img->sym_mm_mem, w, 8, NULL, 0);
   imp->img->mm_used = false;
}

/* the histogram's ERAM block (0x400 words), requested again per glHistogram [T] */
static bool
hist_eram(struct impact_context *imp)
{
   struct impact_imaging *img = imp->img;
   const int fd = imp->screen->sPriv->fd;
   struct drm_impact_eram_alloc req;

   if (img->hist_eram) {
      struct drm_impact_eram_free fr = { .ctx = imp->hw_ctx, .index = img->hist_index };

      impact_flush_cmds(imp);
      drmIoctl(fd, DRM_IOCTL_IMPACT_ERAM_FREE, &fr);
      img->hist_eram = false;
   }
   memset(&req, 0, sizeof(req));
   req.ctx = imp->hw_ctx;
   req.size = 0x400;
   if (drmIoctl(fd, DRM_IOCTL_IMPACT_ERAM_ALLOC, &req))
      return false;
   img->hist_index = req.index;
   img->hist_eram = true;
   return true;
}

/*
 * __glMgr_ReadEramDMAHQSetup per GE: finish query, 0x000c0004 0x200, the
 * DMA of bytes into GE g's slot of the staging object, the read selector,
 * the GE command (0x8a0c ERAM / 0xf308 CRAM), 0x00000100, 0x000e0100,
 * 0x000c0004 0xe00 [T: hist-32, mm]; the slots in dst (num_ge x bytes)
 */
static bool
ge_readback(struct impact_context *imp, unsigned op, const uint32_t *pl,
            unsigned npl, uint32_t bytes, void *dst)
{
   struct impact_cmdbuf *cb = &imp->cmd;
   const unsigned n = cb->num_ge;
   struct impact_bo *bo = impact_staging_get(imp, (uint64_t) n * bytes);
   unsigned g;
   int sel;

   if (!bo)
      return false;
   impact_prim_close(imp);
   sel = impact_dma_bo(imp, bo, IMPACT_SUBMIT_BO_WRITE);
   if (sel < 0) {
      impact_staging_put(imp, bo);
      return false;
   }
   for (g = 0; g < n; g++) {
      impact_ge_query(cb, imp->hq->q_enables_a);
      impact_unit1(cb, IMP_HQ_0C, 0x200);
      impact_dma_setup(cb, bytes, g * bytes, 1, bytes);
      impact_unit1(cb, IMP_DMA_CTRL, IMP_DMA_CTRL_READ(sel));
      impact_opv(cb, op, npl, pl);
      impact_out(cb, 0x00000100);
      impact_out(cb, IMP_DMA_READY);
      impact_unit1(cb, IMP_HQ_0C, 0xe00);
   }
   impact_finish(imp);
   memcpy(dst, bo->map, (size_t) n * bytes);
   impact_staging_put(imp, bo);
   return true;
}

/* board counts: per GE four planes of 256 32-bit counters, R G B A [S:
 * __glMgr_PackHistogram planar input, stage words 0x100 / 4; I: the GE's
 * memory in that order], the GEs' counts added
 */
static void
hist_from_board(struct impact_context *imp, GLuint *count)
{
   struct impact_imaging *img = imp->img;
   const unsigned n = imp->cmd.num_ge;
   const uint32_t pl[3] = { hist_var(imp), 0, 0x400 };
   uint32_t *w = malloc((size_t) n * 0x1000);
   unsigned g, i, c;

   if (!w)
      return;
   if (ge_readback(imp, 0x8a, pl, 3, 0x1000, w))
      for (g = 0; g < n; g++)
         for (i = 0; i < (unsigned) img->hist.width; i++)
            for (c = 0; c < 4; c++)
               count[4 * i + c] += w[g * 0x400 + c * 0x100 + i];
   free(w);
}

/* board min / max: CRAM 0x1ac {min RGBA, max RGBA} per GE [T reset layout] */
static void
mm_from_board(struct impact_context *imp, GLfloat *v)
{
   const unsigned n = imp->cmd.num_ge;
   const uint32_t pl[2] = { imp->img->sym_mm_mem, 8 };
   GLfloat *f = malloc((size_t) n * 0x20);
   unsigned g, c;

   if (!f)
      return;
   if (ge_readback(imp, 0xf3, pl, 2, 0x20, f))
      for (g = 0; g < n; g++)
         for (c = 0; c < 4; c++) {
            v[c] = MIN2(v[c], f[8 * g + c]);
            v[4 + c] = MAX2(v[4 + c], f[8 * g + 4 + c]);
         }
   free(f);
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
   table_words(t);
   t->loaded = false;
}

static void
color_table(struct gl_context *ctx, GLenum target, GLenum ifmt, GLsizei width,
            const GLfloat *rgba, const char *where)
{
   struct impact_imaging *img = IMG(ctx);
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
      uint32_t *w = f ? realloc(t->words, 8 * width) : NULL;

      if (!f || !w) {
         if (f)
            t->rgba = f;
         _mesa_error(ctx, GL_OUT_OF_MEMORY, "%s", where);
         return;
      }
      t->rgba = f;
      t->words = w;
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
   struct impact_imaging *img = IMG(ctx);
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
   struct impact_imaging *img = IMG(ctx);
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
   struct impact_imaging *img = IMG(ctx);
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
   struct impact_imaging *img = IMG(ctx);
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
   if (board_hm(IMPACT_CONTEXT(ctx)) && width <= 256 && hist_eram(IMPACT_CONTEXT(ctx)))
      hist_reset_board(IMPACT_CONTEXT(ctx));
}

static void GLAPIENTRY
img_ResetHistogram(GLenum target)
{
   GET_CURRENT_CONTEXT(ctx);
   struct impact_imaging *img = IMG(ctx);

   ASSERT_OUTSIDE_BEGIN_END(ctx);
   if (target != GL_HISTOGRAM) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glResetHistogram(target)");
      return;
   }
   if (img->hist.count)
      memset(img->hist.count, 0, 4 * img->hist.width * sizeof(GLuint));
   if (img->hist_eram)
      hist_reset_board(IMPACT_CONTEXT(ctx));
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
   struct impact_imaging *img = IMG(ctx);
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
   {
      /* host counts (host-path transfers) and the board's */
      GLuint *c = malloc(4 * img->hist.width * sizeof(GLuint));

      if (c) {
         memcpy(c, img->hist.count, 4 * img->hist.width * sizeof(GLuint));
         if (img->hist_eram && img->hist_used)
            hist_from_board(IMPACT_CONTEXT(ctx), c);
         pack_counts(ctx, c, img->hist.width, img->hist.ifmt, format, type,
                     _mesa_image_address1d(&ctx->Pack, dst, img->hist.width,
                                           format, type, 0));
         free(c);
      }
   }
   _mesa_unmap_pbo_dest(ctx, &ctx->Pack);
   if (reset) {
      memset(img->hist.count, 0, 4 * img->hist.width * sizeof(GLuint));
      if (img->hist_eram)
         hist_reset_board(IMPACT_CONTEXT(ctx));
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
   struct impact_imaging *img = IMG(ctx);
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
mm_reset(struct impact_imaging *img)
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
   struct impact_imaging *img = IMG(ctx);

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
   if (board_hm(IMPACT_CONTEXT(ctx)))
      mm_reset_board(IMPACT_CONTEXT(ctx));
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
   if (board_hm(IMPACT_CONTEXT(ctx)))
      mm_reset_board(IMPACT_CONTEXT(ctx));
}

static void
get_minmax(GLenum target, GLboolean reset, GLenum format, GLenum type,
           GLsizei bufsize, GLvoid *values)
{
   GET_CURRENT_CONTEXT(ctx);
   struct impact_imaging *img = IMG(ctx);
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
   if (img->mm_used)
      mm_from_board(IMPACT_CONTEXT(ctx), v);
   reduce_rgba(color_base(ctx, img->mm.ifmt ? img->mm.ifmt : GL_RGBA, false), v);
   reduce_rgba(color_base(ctx, img->mm.ifmt ? img->mm.ifmt : GL_RGBA, false), v + 4);
   pack_rgba(ctx, 1, 2, 1, v, format, type, &ctx->Pack, bufsize, values,
             "glGetMinmax");
   if (reset) {
      mm_reset(img);
      if (img->mm_used)
         mm_reset_board(IMPACT_CONTEXT(ctx));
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
   struct impact_imaging *img = IMG(ctx);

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
         IMG(ctx)->ct[i].loaded = false;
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
transfer_param(struct impact_imaging *img, GLenum pname)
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
   struct impact_imaging *img = IMG(ctx);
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
   struct impact_imaging *img = IMG(ctx);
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
   struct impact_imaging *img = IMG(ctx);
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
cm_mult(struct impact_imaging *img, const GLfloat *b)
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
   struct impact_imaging *img = IMG(ctx); \
   if (!img->color_mode) { \
      call; \
      return; \
   } \
   ASSERT_OUTSIDE_BEGIN_END(ctx)

static void GLAPIENTRY
img_MatrixMode(GLenum mode)
{
   GET_CURRENT_CONTEXT(ctx);
   struct impact_imaging *img = IMG(ctx);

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
cm_rotate(struct impact_imaging *img, GLfloat angle, GLfloat x, GLfloat y, GLfloat z)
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
cm_scale_translate(struct impact_imaging *img, bool scale, GLfloat x, GLfloat y, GLfloat z)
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
 * float (libGLcore runs it on the board's texture load path [T: ct-op-ti])
 */

static bool
tex_imaging(struct gl_context *ctx, GLuint dims, GLenum format)
{
   struct impact_imaging *img = IMG(ctx);

   if (!_mesa_is_color_format(format) || _mesa_is_enum_format_integer(format))
      return false;
   return dims == 1 ? active_1d(img) : impact_imaging_active(IMPACT_CONTEXT(ctx));
}

/* the output size of the convolution for a w x h image */
static void
conv_size(struct impact_imaging *img, GLuint dims, GLsizei *w, GLsizei *h)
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

   if (!impact_imaging_active(IMPACT_CONTEXT(ctx)) || !color_base(ctx, ifmt, true)) {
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

   if (!impact_imaging_active(IMPACT_CONTEXT(ctx))) {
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

/* the extension names libGLcore lists on IMPACT [T: glinfo-octane]; the
 * texture colour table (SGI_texture_color_table, RE registers 0x15c/0x15d)
 * is not done
 */
const char *
impact_imaging_extensions(struct impact_context *imp)
{
   static const char names[] = " GL_EXT_convolution GL_EXT_histogram GL_SGI_color_matrix GL_SGI_color_table";
   struct impact_imaging *img = imp->img;
   char *base;

   if (!img)
      return NULL;
   if (img->ext)
      return img->ext;
   base = (char *) _mesa_make_extension_string(&imp->glCtx);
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

static bool
sym_ok(const uint32_t *sym, unsigned i)
{
   return sym[i] != IMPACT_HQSYM_UNUSED;
}

void
impact_imaging_init(struct impact_context *imp)
{
   /* .u indices of the stage targets: clamp, LUT, I2F per table [T: HQ4
    * 0xdc0/0xd67/0xd9d, 0xdd1/0xd75/0xda3, 0xde2/0xd83/0xda9], post colour
    * matrix scale/bias 0xd2e
    */
   static const unsigned clamp[CT_NUM] = { 190, 191, 192 };
   static const unsigned lut[CT_NUM] = { 114, 183, 218 };
   static const unsigned i2f[CT_NUM] = { 186, 187, 188 };
   const uint32_t *sym = imp->screen->ge_sym;
   struct gl_context *ctx = &imp->glCtx;
   struct _glapi_table *t = ctx->Exec, *s = ctx->Save;
   struct impact_imaging *img;
   unsigned i;

   if (IMPACT_DEBUG & IMPACT_DEBUG_NO_IMAGING)
      return;
   img = calloc(1, sizeof(*img));
   if (!img)
      return;
   for (i = 0; i < CT_NUM; i++) {
      memcpy(img->ct[i].scale, one4, sizeof(one4));
      img->sym_clamp[i] = sym[clamp[i]];
      img->sym_lut[i] = sym[lut[i]];
      img->sym_i2f[i] = sym[i2f[i]];
   }
   for (i = 0; i < CV_NUM; i++)
      memcpy(img->conv[i].scale, one4, sizeof(one4));
   memcpy(img->pc_scale, one4, sizeof(one4));
   memcpy(img->pcm_scale, one4, sizeof(one4));
   memcpy(img->cm[0], identity, sizeof(identity));
   img->sym_cm_sb = sym[111];
   /* CRAM 0x19d / 0x1a5 / 0x1ac, entries 0x12eb / 0x1375 [T HQ4] */
   img->sym_hist = sym[116];
   img->sym_mm = sym[117];
   img->sym_mm_mem = sym[118];
   img->ent_hist = sym[228];
   img->ent_mm = sym[231];
   img->mm.ifmt = GL_RGBA;
   mm_reset(img);
   img->board = imp->screen->ge_ucode && sym_ok(sym, IMPACT_SYM_EMH) && sym_ok(sym, 111);
   for (i = 0; i < CT_NUM; i++)
      img->board = img->board && sym_ok(sym, clamp[i]) && sym_ok(sym, lut[i]) &&
                   sym_ok(sym, i2f[i]);
   imp->img = img;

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
}

void
impact_imaging_destroy(struct impact_context *imp)
{
   struct impact_imaging *img = imp->img;
   unsigned i;

   if (!img)
      return;
   for (i = 0; i < CT_NUM; i++) {
      free(img->ct[i].rgba);
      free(img->ct[i].words);
   }
   for (i = 0; i < CV_NUM; i++) {
      free(img->conv[i].f);
      free(img->conv[i].row);
      free(img->conv[i].col);
   }
   free(img->hist.count);
   free(img->ext);
   free(img);
   imp->img = NULL;
}
