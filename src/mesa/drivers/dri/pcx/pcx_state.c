/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pcx_state.c
 * GL state to the per primitive TSP / ISP state: shading, texture
 * environment, blend functions (source over native, the rest through
 * PCX2_003 factor bits or approximations), alpha test, depth mapping,
 * fog (a fitted table or density octaves), scissor, culling; the
 * software fallbacks for what the PCX can not do.
 */

#include <math.h>
#include <stdio.h>

#include "main/context.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/light.h"
#include "main/state.h"
#include "main/viewport.h"
#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_pipeline.h"

#include "pcx_context.h"
#include "pcx_ioctl.h"
#include "pcx_state.h"
#include "pcx_tex.h"
#include "pcx_tris.h"

enum pcx_blend {
   BL_OPAQUE,
   BL_OVER,
   BL_ADD,		/* ONE, ONE */
   BL_ADD_ALPHA,	/* SRC_ALPHA, ONE */
   BL_PREMUL,		/* ONE, ONE_MINUS_SRC_ALPHA */
   BL_MODULATE,		/* DST_COLOR, ZERO / ZERO, SRC_COLOR: Q2 lightmaps */
   BL_MODULATE_INV,	/* ZERO, ONE_MINUS_SRC_COLOR: GLQuake lightmaps */
   BL_INVISIBLE,	/* ZERO, ONE */
   BL_UNSUPPORTED,	/* swrast */
};

static enum pcx_blend
blend_class(const struct gl_context *ctx)
{
   GLenum src, dst;

   if (!ctx->Color.BlendEnabled)
      return BL_OPAQUE;
   if (ctx->Color.Blend[0].EquationRGB != GL_FUNC_ADD)
      return BL_UNSUPPORTED;
   src = ctx->Color.Blend[0].SrcRGB;
   dst = ctx->Color.Blend[0].DstRGB;
   if (src == GL_ONE && dst == GL_ZERO)
      return BL_OPAQUE;
   if (src == GL_ZERO && dst == GL_ONE)
      return BL_INVISIBLE;
   if (src == GL_SRC_ALPHA && dst == GL_ONE_MINUS_SRC_ALPHA)
      return BL_OVER;
   if ((src == GL_ONE || src == GL_ONE_MINUS_DST_COLOR) && dst == GL_ONE)
      return BL_ADD;
   if (src == GL_SRC_ALPHA && dst == GL_ONE)
      return BL_ADD_ALPHA;
   if (src == GL_ONE && dst == GL_ONE_MINUS_SRC_ALPHA)
      return BL_PREMUL;
   if ((src == GL_DST_COLOR && (dst == GL_ZERO || dst == GL_SRC_COLOR)) ||
       (src == GL_ZERO && dst == GL_SRC_COLOR))
      return BL_MODULATE;
   if ((src == GL_ZERO && dst == GL_ONE_MINUS_SRC_COLOR) ||
       (src == GL_ONE_MINUS_DST_COLOR && dst == GL_ZERO))
      return BL_MODULATE_INV;
   return BL_UNSUPPORTED;
}

/* Alpha test as a texel threshold: the reference alpha passing, -1 none */
static int
alpha_ref(const struct gl_context *ctx, bool *never)
{
   const int r = (int) lrintf(CLAMP(ctx->Color.AlphaRefUnclamped, 0.0f, 1.0f) * 255.0f);

   *never = false;
   if (!ctx->Color.AlphaEnabled)
      return -1;
   switch (ctx->Color.AlphaFunc) {
   case GL_GREATER:
      return MIN2(r + 1, 255);
   case GL_GEQUAL:
      return r;
   case GL_NEVER:
      *never = true;
      return -1;
   default:
      return -1;
   }
}

/* Window Z -> depth value: nearest wins, larger is nearer (D3D HAL mapping) */
static void
pcxCalcViewport(struct gl_context *ctx)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   const float s = PCX_DEPTH_SCALE;
   float scale[3], translate[3];

   _mesa_get_viewport_xform(ctx, 0, scale, translate);
   scale[1] = -scale[1];
   translate[1] = ctx->DrawBuffer->Height - translate[1];
   if (pmesa->st.wscale != 0.0f) {
      scale[2] = 0.0f;
      translate[2] = 0.0f;
   } else if (pmesa->polarity == 2) {
      scale[2] *= s;
      translate[2] *= s;
   } else {
      scale[2] = -s * scale[2];
      translate[2] = s * (1.0f - translate[2]);
   }
   pmesa->depth_reverse = pmesa->polarity != 2;
   _math_matrix_viewport(&pmesa->ViewportMatrix, scale, translate, 1.0);
}

/* Eye distance of a depth value through the projection and depth range */
static float
fog_distance(const struct gl_context *ctx, const struct pcx_context *pmesa, float d)
{
   const GLfloat *P = ctx->ProjectionMatrixStack.Top->m;
   const float n = ctx->ViewportArray[0].Near, f = ctx->ViewportArray[0].Far;
   float zw, zn, den;

   if (pmesa->st.wscale != 0.0f)
      return d > 0.0f ? pmesa->st.wscale / d : 1e30f;
   zw = pmesa->polarity == 2 ? d / PCX_DEPTH_SCALE : 1.0f - d / PCX_DEPTH_SCALE;
   zn = f != n ? 2.0f * (zw - n) / (f - n) - 1.0f : 0.0f;
   den = zn * P[11] - P[10];
   if (fabsf(den) < 1e-20f)
      return 1e30f;
   return fabsf((P[14] - zn * P[15]) / den);
}

static float
gl_fog_amount(const struct gl_context *ctx, float z)
{
   float f;

   switch (ctx->Fog.Mode) {
   case GL_LINEAR:
      f = ctx->Fog.End != ctx->Fog.Start ?
          (ctx->Fog.End - z) / (ctx->Fog.End - ctx->Fog.Start) : 1.0f;
      break;
   case GL_EXP:
      f = expf(-ctx->Fog.Density * z);
      break;
   default:
      f = expf(-(ctx->Fog.Density * z) * (ctx->Fog.Density * z));
      break;
   }
   return 1.0f - CLAMP(f, 0.0f, 1.0f);
}

/*
 * Per pixel fog: the ISP looks up U depth >> FOGAMOUNT, 128 entries per
 * octave, halving per octave (HWREF 8.7).  With the whole depth range in
 * the first octave the table is the GL fog curve itself; else the
 * vendor's 2^-x table with the octave that puts its half point on GL's
 * (CAPS 2.6), whichever is closer to GL over the depth range
 */

/* fog amount 0..255 of the vendor table (fogtable.h) at U depth D */
static unsigned
vendor_fog(uint32_t D, unsigned amount)
{
   const uint32_t i = D >> amount;
   const unsigned j = i & (PCX_FOG_ENTRIES - 1), oct = i / PCX_FOG_ENTRIES;
   const unsigned e = j ? (unsigned) (256.0 * exp2(-(double) j / PCX_FOG_ENTRIES)) : 255;

   return oct > 9 ? 0 : e >> oct;
}
/* The fog table / octave and colour of the GL fog state; false: unchanged */
static bool
fog_compute(struct gl_context *ctx, uint32_t *table, uint32_t *rgb32, uint32_t *amount,
            bool *custom)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   const double dmax = PCX_DEPTH_SCALE * 2147483648.0;
   const unsigned shift = (unsigned) ceil(log2(dmax / PCX_FOG_ENTRIES));
   const unsigned nsamples = 256;
   double err_table = 0.0, err_vendor = 0.0;
   unsigned i;
   GLubyte rgb[3];

   for (i = 0; i < 3; i++)
      UNCLAMPED_FLOAT_TO_UBYTE(rgb[i], ctx->Fog.Color[i]);
   *rgb32 = ((uint32_t) rgb[0] << 16) | ((uint32_t) rgb[1] << 8) | rgb[2];

   for (i = 0; i < PCX_FOG_ENTRIES; i++) {
      const float d = (float) (((double) i + 0.5) * (1u << shift) / 2147483648.0);
      const float a = gl_fog_amount(ctx, fog_distance(ctx, pmesa, d));

      table[i] = (uint32_t) lrintf(CLAMP(a, 0.0f, 1.0f) * 255.0f);
   }
   {
      float lo = 0.0f, hi = PCX_DEPTH_SCALE;

      for (i = 0; i < 40; i++) {
         const float m = 0.5f * (lo + hi);

         if (gl_fog_amount(ctx, fog_distance(ctx, pmesa, m)) > 0.5f)
            lo = m;
         else
            hi = m;
      }
      *amount = (uint32_t) CLAMP(lrint(log2(MAX2(lo * 2147483648.0 / 128.0, 1.0))), 0, 31);
   }
   /* mean error of both lookups against GL (the blend scales by f / 256) */
   for (i = 0; i < nsamples; i++) {
      const uint32_t D = (uint32_t) (((double) i + 0.5) * dmax / nsamples);
      const float a = gl_fog_amount(ctx, fog_distance(ctx, pmesa, (float) (D / 2147483648.0)));

      err_table += fabs(table[MIN2(D >> shift, PCX_FOG_ENTRIES - 1)] / 256.0 - a);
      err_vendor += fabs(vendor_fog(D, *amount) / 256.0 - a);
   }
   *custom = err_table <= err_vendor && pmesa->screen->q.fog_table;
   if (*custom)
      *amount = shift;
   return *rgb32 != pmesa->fog_rgb || *amount != pmesa->fog_amount ||
          *custom != pmesa->fog_custom ||
          (*custom && memcmp(table, pmesa->fog_table, PCX_FOG_ENTRIES * sizeof(*table)));
}

/*
 * Per pixel fog has one table per render: a different fog while the scene
 * holds fogged geometry goes to the per vertex fog pass (false)
 */
static bool
pcx_update_fog(struct gl_context *ctx)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   uint32_t table[PCX_FOG_ENTRIES], rgb32, amount;
   bool custom;

   if (!fog_compute(ctx, table, &rgb32, &amount, &custom))
      return true;
   if (pmesa->scene_open && pmesa->scene_fogged)
      return false;
   pmesa->fog_rgb = rgb32;
   pmesa->fog_amount = amount;
   pmesa->fog_custom = custom;
   memcpy(pmesa->fog_table, table, sizeof(table));
   if (pmesa->scene_open)
      pcx_scene_set_fog(&pmesa->scene, pmesa->fog_amount, pmesa->fog_rgb);
   return true;
}

/* Colour buffer the PCX renders into, swrast for the rest */
void
pcxUpdateDrawBuffer(struct gl_context *ctx)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct pcx_renderbuffer *rb = NULL;
   bool fallback = false;

   if (!_mesa_is_winsys_fbo(fb) || fb->_NumColorDrawBuffers != 1) {
      fallback = true;
   } else {
      switch (fb->_ColorDrawBufferIndexes[0]) {
      case BUFFER_FRONT_LEFT:
      case BUFFER_BACK_LEFT:
         rb = pcx_renderbuffer(fb->_ColorDrawBuffers[0]);
         break;
      default:
         fallback = true;
         break;
      }
   }
   /* the tile grid and XCLIP end at 1024 pixels (CAPS 4) */
   if (rb && (!rb->bo || (rb->cpp != 2 && rb->cpp != 4) ||
              rb->base.Base.Width > pmesa->screen->max_w ||
              rb->base.Base.Height > pmesa->screen->max_h ||
              rb->pitch % 4 || rb->pitch < rb->base.Base.Width * rb->cpp))
      fallback = true;
   if (fallback)
      rb = NULL;

   if (rb != pmesa->draw_rb && pmesa->scene_open)
      pcxRenderScene(pmesa, PCX_R_DRAWBUF);
   pmesa->draw_rb = rb;
   pmesa->NewGLState |= _NEW_VIEWPORT | _NEW_SCISSOR;
   pcxCalcViewport(ctx);
   FALLBACK(pmesa, PCX_FALLBACK_DRAW_BUFFER, fallback);
}

static inline bool
is_incr(GLenum op)
{
   return op == GL_INCR || op == GL_INCR_WRAP;
}

static inline bool
is_decr(GLenum op)
{
   return op == GL_DECR || op == GL_DECR_WRAP;
}

/*
 * The stencil shadow volume idiom: volume passes (colour and depth writes
 * off, stencil ALWAYS, z-pass INCR / DECR on depth pass or z-fail on depth
 * fail, two sided or as a single sided pair: the INCR half is captured),
 * then lit passes testing the count against 0 (EQUAL: outside the
 * volumes, NOTEQUAL: inside); anything else is no idiom (swrast)
 */
static unsigned
stencil_idiom(const struct gl_context *ctx, bool *inside)
{
   const struct gl_stencil_attrib *s = &ctx->Stencil;
   const unsigned bf = s->_BackFace;
   const unsigned cmask = GET_COLORMASK(ctx->Color.ColorMask, 0);
   const bool two = s->Function[0] != s->Function[bf] || s->ZPassFunc[0] != s->ZPassFunc[bf] ||
                    s->ZFailFunc[0] != s->ZFailFunc[bf] || s->TestTwoSide;

   *inside = false;
   if (!cmask) {
      const GLenum zp = s->ZPassFunc[0], zf = s->ZFailFunc[0];

      if (s->Function[0] != GL_ALWAYS || (two && s->Function[bf] != GL_ALWAYS) ||
          ctx->Depth.Mask || !ctx->Depth.Test)
         return PCX_VMODE_NONE;
      if (two) {
         const GLenum bzp = s->ZPassFunc[bf], bzf = s->ZFailFunc[bf];

         if (((is_incr(zp) && is_decr(bzp)) || (is_decr(zp) && is_incr(bzp))) &&
             zf == GL_KEEP && bzf == GL_KEEP)
            return PCX_VMODE_CAPTURE;
         if (((is_incr(zf) && is_decr(bzf)) || (is_decr(zf) && is_incr(bzf))) &&
             zp == GL_KEEP && bzp == GL_KEEP)
            return PCX_VMODE_CAPTURE;
         return PCX_VMODE_NONE;
      }
      if (zf == GL_KEEP && (is_incr(zp) || is_decr(zp)))
         return is_incr(zp) ? PCX_VMODE_CAPTURE : PCX_VMODE_IGNORE;
      if (zp == GL_KEEP && (is_incr(zf) || is_decr(zf)))
         return is_incr(zf) ? PCX_VMODE_CAPTURE : PCX_VMODE_IGNORE;
      return PCX_VMODE_NONE;
   }
   if ((s->Function[0] != GL_EQUAL && s->Function[0] != GL_NOTEQUAL) ||
       (s->Ref[0] & s->ValueMask[0]) != 0 ||
       s->FailFunc[0] != GL_KEEP || s->ZFailFunc[0] != GL_KEEP || s->ZPassFunc[0] != GL_KEEP)
      return PCX_VMODE_NONE;
   if (two && (s->Function[bf] != s->Function[0] || (s->Ref[bf] & s->ValueMask[bf]) != 0 ||
               s->FailFunc[bf] != GL_KEEP || s->ZFailFunc[bf] != GL_KEEP ||
               s->ZPassFunc[bf] != GL_KEEP))
      return PCX_VMODE_NONE;
   *inside = s->Function[0] == GL_NOTEQUAL;
   return PCX_VMODE_LIT;
}

static void
pcxUpdateHWState(struct gl_context *ctx)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   const struct pcx_quirks *q = &pmesa->screen->q;
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct pcx_state *st = &pmesa->st;
   const enum pcx_blend bl = blend_class(ctx);
   const bool spec = _mesa_need_secondary_color(ctx);
   const bool smooth = ctx->Light.ShadeModel == GL_SMOOTH && q->smooth != PCX_SMOOTH_FLAT;
   const GLenum env = ctx->Texture.FixedFuncUnit[0].EnvMode;
   const bool approx = !q->blend_factors && q->blend_approx;
   const unsigned cmask = GET_COLORMASK(ctx->Color.ColorMask, 0);
   enum pcx_texmod mod = PCX_TEXMOD_NONE;
   bool never, textured, trans, fog_vertex;
   int ref = alpha_ref(ctx, &never), polarity;
   const float wscale_old = st->wscale;

   memset(st, 0, sizeof(*st));
   st->smooth = q->smooth;
   st->us = st->vs = 1.0f;
   st->tex_size = 32.0f;
   pmesa->skip = never || bl == BL_INVISIBLE || !(cmask & 0x7);

   /* depth: nearest wins; GREATER / GEQUAL by the reversed mapping */
   polarity = 1;
   if (!fb->Visual.depthBits || !ctx->Depth.Test || ctx->Depth.Func == GL_ALWAYS) {
      st->depth = PCX_DEPTH_PAINTER;
   } else {
      st->depth = PCX_DEPTH_TEST;
      if (ctx->Depth.Func == GL_NEVER)
         pmesa->skip = true;
      if (ctx->Depth.Func == GL_GREATER || ctx->Depth.Func == GL_GEQUAL)
         polarity = 2;
      st->tie_first = ctx->Depth.Func == GL_LESS || ctx->Depth.Func == GL_GREATER ||
                      ctx->Depth.Func == GL_NOTEQUAL;
   }
   if (q->wbuffer && polarity == 1) {
      const GLfloat *P = ctx->ProjectionMatrixStack.Top->m;

      if (P[11] != 0.0f && P[10] != 1.0f)
         st->wscale = PCX_DEPTH_SCALE * fabsf(P[14] / (P[10] - 1.0f));
   }
   if (polarity != pmesa->polarity || st->wscale != wscale_old) {
      pmesa->polarity = polarity;
      pcxCalcViewport(ctx);
   }
   /* one depth mapping per render */
   /* a depth mapping change starts a depth layer at the next depth tested draw */

   /* blending: native source over, the PCX2_003 factors, approximations */
   trans = bl != BL_OPAQUE && bl != BL_INVISIBLE;
   if (trans) {
      st->ctrl |= PCX_TSP_TRANS;
      st->pass = PCX_PASS_TRANS;
      st->alpha = PCX_ALPHA_VERTEX;
      switch (bl) {
      case BL_ADD:
         if (q->blend_factors) {
            st->ctrl |= PCX_TSP_BLEND_ONE_SRC | PCX_TSP_BLEND_ONE_DST;
         } else if (approx) {
            mod = PCX_TEXMOD_ADD;
            st->alpha = PCX_ALPHA_LUM;
         }
         break;
      case BL_ADD_ALPHA:
         if (q->blend_factors) {
            st->ctrl |= PCX_TSP_BLEND_ONE_DST;
         } else if (approx) {
            mod = PCX_TEXMOD_ADD_ALPHA;
            st->alpha = PCX_ALPHA_LUM_A;
         }
         break;
      case BL_PREMUL:
         if (q->blend_factors) {
            st->ctrl |= PCX_TSP_BLEND_ONE_SRC;
         } else if (approx) {
            mod = PCX_TEXMOD_UNPREMUL;
            st->alpha = PCX_ALPHA_UNPREMUL;
         }
         break;
      case BL_MODULATE:
         /* Dst x light: a black source at the light's transparency */
         mod = PCX_TEXMOD_MODULATE;
         st->alpha = PCX_ALPHA_INVLUM;
         break;
      case BL_MODULATE_INV:
         mod = PCX_TEXMOD_MODULATE_INV;
         st->alpha = PCX_ALPHA_LUM_DARK;
         break;
      default:
         break;
      }
      st->sortable = q->trans_sort == 1 ||
                     (q->trans_sort == 0 && (!ctx->Depth.Mask || st->depth == PCX_DEPTH_PAINTER));
   }
   /* alpha test: thresholded texel alpha in a translucent pass (CAPS 3.7) */
   if (ref >= 0 && mod == PCX_TEXMOD_NONE) {
      mod = trans ? PCX_TEXMOD_ATEST : PCX_TEXMOD_ATEST_OPAQUE;
      if (!trans) {
         /*
          * The shared nearest-wins pass gives the object's whole area its
          * depth (failing texels too); without depth writes (2D overlays)
          * the ordered passes are exact
          */
         const bool zwrite = st->depth == PCX_DEPTH_TEST && ctx->Depth.Mask;

         st->ctrl |= PCX_TSP_TRANS;
         st->pass = q->alpha_test || !zwrite ? PCX_PASS_TRANS : PCX_PASS_OTRANS;
         st->alpha = PCX_ALPHA_CONST;
      }
   }

   /* fog: the scene's table or a per vertex fog pass */
   fog_vertex = ctx->Fog.Enabled && q->fog != 2 &&
                (q->fog == 1 || ctx->Fog.FogCoordinateSource == GL_FOG_COORDINATE ||
                 (pmesa->scene_open && pmesa->scene.layers));
   pmesa->fog_on = ctx->Fog.Enabled && q->fog == 0 && !fog_vertex;
   if (pmesa->fog_on && !pcx_update_fog(ctx)) {
      pmesa->fog_on = false;
      fog_vertex = true;
   }
   if (!pmesa->fog_on)
      st->ctrl |= PCX_TSP_DISABLE_FOG;
   if (fog_vertex) {
      GLubyte rgb[3];
      unsigned i;

      for (i = 0; i < 3; i++)
         UNCLAMPED_FLOAT_TO_UBYTE(rgb[i], ctx->Fog.Color[i]);
      st->fog_pass = true;
      st->fog_color = ((uint32_t) rgb[0] << 16) | ((uint32_t) rgb[1] << 8) | rgb[2];
   }

   /* texture and environment (one unit; DECAL / BLEND / ADD / combine approximated) */
   textured = pcxUpdateTextureState(ctx, mod, ref < 0 ? 0 : ref,
                                    !trans && ref < 0 && mod == PCX_TEXMOD_NONE);
   if (textured) {
      const GLenum base = pmesa->tex->base.Image[0][pmesa->tex->base.Attrib.BaseLevel]->_BaseFormat;
      const bool talpha = base == GL_RGBA || base == GL_ALPHA ||
                          base == GL_LUMINANCE_ALPHA || base == GL_INTENSITY;

      st->kind = smooth ? PCX_K_TEX_SMOOTH : PCX_K_TEX;
      if (st->alpha == PCX_ALPHA_LUM || st->alpha == PCX_ALPHA_INVLUM ||
          st->alpha == PCX_ALPHA_LUM_DARK)
         st->alpha = PCX_ALPHA_CONST;
      else if (st->alpha == PCX_ALPHA_LUM_A || st->alpha == PCX_ALPHA_UNPREMUL)
         st->alpha = PCX_ALPHA_VERTEX;
      /* REPLACE / DECAL: the texel's colour (ALPHA textures keep the fragment's) */
      if ((env == GL_REPLACE || env == GL_DECAL) && base != GL_ALPHA) {
         st->white = true;
         st->kind = PCX_K_TEX;
      }
      if (env == GL_REPLACE && talpha && st->alpha == PCX_ALPHA_VERTEX)
         st->alpha = PCX_ALPHA_CONST;
      if (pmesa->scene_filter < 0 && pmesa->scene_open)
         pmesa->scene_filter = q->filter == 1 ? PCX_FILTER_BILINEAR :
                               q->filter == 2 ? PCX_FILTER_POINT : pmesa->tex_filter;
      {
         const int f = pmesa->scene_filter >= 0 ? pmesa->scene_filter : pmesa->tex_filter;

         st->half_texel = (f == PCX_FILTER_BILINEAR ||
                           (q->surface_bilinear && pmesa->tex_filter == PCX_FILTER_BILINEAR)) ?
                          0.5f : 0.0f;
      }
      if (q->surface_bilinear && pmesa->tex_filter == PCX_FILTER_BILINEAR)
         st->ctrl |= PCX_TSP_BILINEAR;
      if (spec) {
         /* smooth: the flat word where the object's specular is one colour */
         st->highlight = true;
         if (st->kind == PCX_K_TEX_SMOOTH)
            st->hl_pass = q->hl_pass;
      }
   } else {
      st->kind = smooth ? PCX_K_SMOOTH : PCX_K_FLAT;
      if (spec) {
         if (smooth)
            st->add_spec = true;
         else
            st->highlight = true;
      }
      /* untextured translucency through the white texel (GUIDE 7.4) */
      if (st->ctrl & PCX_TSP_TRANS) {
         st->kind = smooth ? PCX_K_TEX_SMOOTH : PCX_K_TEX;
         st->const_uv = true;
         st->texword = pmesa->screen->tex.white;
         st->highlight = false;
         st->hl_pass = false;
         if (ref >= 0 && !trans)
            st->alpha = PCX_ALPHA_CONST;
      }
   }

   /* culling by the y down area: GL CCW is negative after the flip */
   if (ctx->Polygon.CullFlag) {
      const bool front_neg = ctx->Polygon.FrontFace == GL_CCW;

      switch (ctx->Polygon.CullFaceMode) {
      case GL_FRONT:
         st->cull = front_neg ? PCX_CULL_NEG : PCX_CULL_POS;
         break;
      case GL_BACK:
         st->cull = front_neg ? PCX_CULL_POS : PCX_CULL_NEG;
         break;
      default:
         st->cull = PCX_CULL_POS | PCX_CULL_NEG;
         break;
      }
   }

   /* scissor planes inside the buffer, tiles outside skipped */
   if (ctx->Scissor.EnableFlags & 1) {
      st->sx0 = fb->_Xmin;
      st->sx1 = fb->_Xmax;
      st->sy0 = fb->Height - fb->_Ymax;
      st->sy1 = fb->Height - fb->_Ymin;
      st->scissor = st->sx0 > 0 || st->sy0 > 0 || st->sx1 < (int) fb->Width ||
                    st->sy1 < (int) fb->Height;
      if (st->sx0 >= st->sx1 || st->sy0 >= st->sy1)
         pmesa->skip = true;
   }

   pmesa->flat = ctx->Light.ShadeModel == GL_FLAT;
   pmesa->polygons = q->polygons;
   pmesa->line_width = CLAMP(ctx->Line.Width, 1.0f, 64.0f);
   pmesa->point_size = CLAMP(ctx->Point.Size, 1.0f, 64.0f);

   /* pcx_blend_approx=false: the blends without a hardware path exact by swrast */
   FALLBACK(pmesa, PCX_FALLBACK_BLEND, bl == BL_UNSUPPORTED || (q->modulate_swrast &&
            (bl == BL_MODULATE || bl == BL_MODULATE_INV)) ||
            (!q->blend_factors && !q->blend_approx &&
             (bl == BL_ADD || bl == BL_ADD_ALPHA || bl == BL_PREMUL)));
   FALLBACK(pmesa, PCX_FALLBACK_RASTER, ctx->Line.StippleFlag || ctx->Line.SmoothFlag ||
            ctx->Point.SmoothFlag || ctx->Polygon.SmoothFlag || ctx->Polygon.StippleFlag);
   {
      unsigned vmode = PCX_VMODE_NONE;
      bool inside = false;

      if (ctx->Stencil.Enabled && q->shadow_volumes)
         vmode = stencil_idiom(ctx, &inside);
      /* a volume pass after a lit pass starts a new set of volumes */
      if (vmode == PCX_VMODE_CAPTURE && pmesa->vlit) {
         pmesa->nvtris = 0;
         pmesa->vset_shadow = pmesa->vset_light = 0;
         pmesa->vlit = false;
      }
      pmesa->vmode = vmode;
      pmesa->vlight = inside;
      if (vmode == PCX_VMODE_CAPTURE || vmode == PCX_VMODE_IGNORE)
         pmesa->skip = false;
      FALLBACK(pmesa, PCX_FALLBACK_STENCIL, ctx->Stencil.Enabled && vmode == PCX_VMODE_NONE);

      /*
       * Additive lit passes: the opaque depth writing objects are recorded,
       * a lit pass object over one of them is folded into it (pcx_tris.c)
       */
      pmesa->fold_mode = PCX_FOLD_NONE;
      if (q->shadow_volumes && !st->white && !st->add_spec &&
          !st->highlight && !st->hl_pass && !st->fog_pass) {
         if (vmode == PCX_VMODE_NONE && st->pass == PCX_PASS_OPAQUE &&
             st->depth == PCX_DEPTH_TEST && ctx->Depth.Mask && fb->Visual.stencilBits)
            pmesa->fold_mode = PCX_FOLD_RECORD;
         else if (vmode == PCX_VMODE_LIT && st->pass == PCX_PASS_TRANS &&
                  (bl == BL_ADD || bl == BL_ADD_ALPHA) && st->depth == PCX_DEPTH_TEST)
            pmesa->fold_mode = PCX_FOLD_LIT;
         pmesa->fold_alpha = bl == BL_ADD_ALPHA;
      }
   }
   /*
    * Translucent objects that can only pass the depth test where their own
    * opaque surface is visible (identical screen vertices, func passing on
    * equality, no depth writes) share translucent passes (pcx_tris.c)
    */
   pmesa->anchor_mode = PCX_ANCHOR_NONE;
   if (pmesa->vmode == PCX_VMODE_NONE && st->depth == PCX_DEPTH_TEST && !st->vset) {
      if (st->pass == PCX_PASS_OPAQUE && ctx->Depth.Mask && pmesa->anchor_wanted)
         pmesa->anchor_mode = PCX_ANCHOR_RECORD;
      else if (st->pass == PCX_PASS_TRANS && !ctx->Depth.Mask && !st->hl_pass &&
               !st->fog_pass && (ctx->Depth.Func == GL_EQUAL || ctx->Depth.Func == GL_LEQUAL ||
                                 ctx->Depth.Func == GL_GEQUAL))
         pmesa->anchor_mode = PCX_ANCHOR_LOOKUP;
   }
   FALLBACK(pmesa, PCX_FALLBACK_LOGICOP,
            ctx->Color.ColorLogicOpEnabled && ctx->Color.LogicOp != GL_COPY);
   FALLBACK(pmesa, PCX_FALLBACK_COLORMASK, (cmask & 0x7) && (cmask & 0x7) != 0x7);
   FALLBACK(pmesa, PCX_FALLBACK_TEXTURE,
            ctx->Texture._MaxEnabledTexImageUnit > 0 ||
            (ctx->Texture.Unit[0]._Current &&
             ctx->Texture.Unit[0]._Current->Target != GL_TEXTURE_1D &&
             ctx->Texture.Unit[0]._Current->Target != GL_TEXTURE_2D));
}

#define _PCX_NEW_HWSTATE (_NEW_COLOR | _NEW_DEPTH | _NEW_FOG | _NEW_LIGHT | \
                          _NEW_POLYGON | _NEW_LINE | _NEW_POINT | _NEW_STENCIL | \
                          _NEW_BUFFERS | _NEW_TEXTURE | _NEW_PROJECTION | \
                          _NEW_VIEWPORT | _NEW_SCISSOR | _NEW_TRANSFORM)

void
pcxValidateState(struct gl_context *ctx)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   const GLuint new_state = pmesa->NewGLState;

   if (new_state & _NEW_BUFFERS)
      pcxUpdateDrawBuffer(ctx);
   if (new_state & (_NEW_VIEWPORT | _NEW_BUFFERS))
      pcxCalcViewport(ctx);
   if (new_state & _PCX_NEW_HWSTATE)
      pcxUpdateHWState(ctx);
   if (!pmesa->Fallback)
      pcxChooseRenderState(ctx);
   pmesa->NewGLState = 0;
}

static void
pcxDDInvalidateState(struct gl_context *ctx)
{
   GLuint new_state = ctx->NewState;

   if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
      _mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);
   _swrast_InvalidateState(ctx, new_state);
   _swsetup_InvalidateState(ctx, new_state);
   _tnl_InvalidateState(ctx, new_state);
   PCX_CONTEXT(ctx)->NewGLState |= new_state;
}

static void
pcxRunPipeline(struct gl_context *ctx)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);

   pcxPrepareRender(pmesa);
   if (pmesa->NewGLState)
      pcxValidateState(ctx);
   _tnl_run_pipeline(ctx);
}

static void
pcxDDDrawBuffer(struct gl_context *ctx)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   __DRIcontext *driContext = pmesa->driContext;

   if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer) &&
       driContext->driDrawablePriv)
      pcx_update_renderbuffers(driContext, driContext->driDrawablePriv);
   pcxUpdateDrawBuffer(ctx);
}

static void
pcxDDReadBuffer(struct gl_context *ctx, GLenum mode)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   __DRIcontext *driContext = pmesa->driContext;

   if (_mesa_is_front_buffer_reading(ctx->ReadBuffer) &&
       driContext->driReadablePriv)
      pcx_update_renderbuffers(driContext, driContext->driReadablePriv);
}

static void
pcxDDRenderMode(struct gl_context *ctx, GLenum mode)
{
   FALLBACK(PCX_CONTEXT(ctx), PCX_FALLBACK_RENDERMODE, mode != GL_RENDER);
}

void
pcxDDInitState(struct pcx_context *pmesa)
{
   pmesa->NewGLState = ~0;
   pmesa->polarity = 1;
   pmesa->scene_filter = -1;
}

void
pcxDDInitStateFuncs(struct gl_context *ctx)
{
   ctx->Driver.UpdateState = pcxDDInvalidateState;
   ctx->Driver.DrawBuffer = pcxDDDrawBuffer;
   ctx->Driver.ReadBuffer = pcxDDReadBuffer;
   ctx->Driver.RenderMode = pcxDDRenderMode;

   TNL_CONTEXT(ctx)->Driver.RunPipeline = pcxRunPipeline;
}
