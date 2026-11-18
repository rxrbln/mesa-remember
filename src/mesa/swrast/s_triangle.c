/*
 * Mesa 3-D graphics library
 *
 * Copyright (C) 1999-2007  Brian Paul   All Rights Reserved.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */


/*
 * When the device driver doesn't implement triangle rasterization it
 * can hook in _swrast_Triangle, which eventually calls one of these
 * functions to draw triangles.
 */

#include "main/glheader.h"
#include "main/context.h"

#include "main/macros.h"
#include "main/mtypes.h"
#include "main/state.h"
#include "main/samplerobj.h"
#include "main/stencil.h"
#include "util/debug.h"
#include "main/framebuffer.h"
#include "main/teximage.h"
#include "program/prog_instruction.h"

#include "s_aatriangle.h"
#include "s_context.h"
#include "s_feedback.h"
#include "s_span.h"
#include "s_triangle.h"


/**
 * Test if a triangle should be culled.  Used for feedback and selection mode.
 * \return GL_TRUE if the triangle is to be culled, GL_FALSE otherwise.
 */
GLboolean
_swrast_culltriangle( struct gl_context *ctx,
                      const SWvertex *v0,
                      const SWvertex *v1,
                      const SWvertex *v2 )
{
   SWcontext *swrast = SWRAST_CONTEXT(ctx);
   GLfloat ex = v1->attrib[VARYING_SLOT_POS][0] - v0->attrib[VARYING_SLOT_POS][0];
   GLfloat ey = v1->attrib[VARYING_SLOT_POS][1] - v0->attrib[VARYING_SLOT_POS][1];
   GLfloat fx = v2->attrib[VARYING_SLOT_POS][0] - v0->attrib[VARYING_SLOT_POS][0];
   GLfloat fy = v2->attrib[VARYING_SLOT_POS][1] - v0->attrib[VARYING_SLOT_POS][1];
   GLfloat c = ex*fy-ey*fx;

   if (c * swrast->_BackfaceSign * swrast->_BackfaceCullSign <= 0.0F)
      return GL_FALSE;

   return GL_TRUE;
}



/*
 * Render a flat-shaded RGBA triangle.
 */
#define NAME flat_rgba_triangle
#define INTERP_Z 1
#define SETUP_CODE				\
   assert(ctx->Texture._EnabledCoordUnits == 0);\
   assert(ctx->Light.ShadeModel==GL_FLAT);	\
   span.interpMask |= SPAN_RGBA;		\
   span.red = ChanToFixed(v2->color[0]);	\
   span.green = ChanToFixed(v2->color[1]);	\
   span.blue = ChanToFixed(v2->color[2]);	\
   span.alpha = ChanToFixed(v2->color[3]);	\
   span.redStep = 0;				\
   span.greenStep = 0;				\
   span.blueStep = 0;				\
   span.alphaStep = 0;
#define RENDER_SPAN( span )  _swrast_write_rgba_span(ctx, &span);
#include "s_tritemp.h"



/*
 * Render a smooth-shaded RGBA triangle.
 */
#define NAME smooth_rgba_triangle
#define INTERP_Z 1
#define INTERP_RGB 1
#define INTERP_ALPHA 1
#define SETUP_CODE				\
   {						\
      /* texturing must be off */		\
      assert(ctx->Texture._EnabledCoordUnits == 0);	\
      assert(ctx->Light.ShadeModel==GL_SMOOTH);	\
   }
#define RENDER_SPAN( span )  _swrast_write_rgba_span(ctx, &span);
#include "s_tritemp.h"



/*
 * Render an RGB, GL_DECAL, textured triangle.
 * Interpolate S,T only w/out mipmapping or perspective correction.
 *
 * No fog.  No depth testing.
 */
#define NAME simple_textured_triangle
#define INTERP_INT_TEX 1
#define S_SCALE twidth
#define T_SCALE theight

#define SETUP_CODE							\
   struct gl_renderbuffer *rb = ctx->DrawBuffer->_ColorDrawBuffers[0];	\
   const struct gl_texture_object *obj = 				\
      ctx->Texture.Unit[0].CurrentTex[TEXTURE_2D_INDEX];		\
   const struct gl_texture_image *texImg =				\
      _mesa_base_tex_image(obj);					\
   const struct swrast_texture_image *swImg =				\
      swrast_texture_image_const(texImg);				\
   const GLfloat twidth = (GLfloat) texImg->Width;			\
   const GLfloat theight = (GLfloat) texImg->Height;			\
   const GLint twidth_log2 = texImg->WidthLog2;				\
   const GLubyte *texture = (const GLubyte *) swImg->ImageSlices[0];	\
   const GLint smask = texImg->Width - 1;				\
   const GLint tmask = texImg->Height - 1;				\
   assert(texImg->TexFormat == MESA_FORMAT_BGR_UNORM8);			\
   if (!rb || !texture) {						\
      return;								\
   }

#define RENDER_SPAN( span )						\
   GLuint i;								\
   GLubyte (*rgba)[4] = swrast->SpanArrays->rgba8;			\
   span.intTex[0] -= FIXED_HALF; /* off-by-one error? */		\
   span.intTex[1] -= FIXED_HALF;					\
   for (i = 0; i < span.end; i++) {					\
      GLint s = FixedToInt(span.intTex[0]) & smask;			\
      GLint t = FixedToInt(span.intTex[1]) & tmask;			\
      GLint pos = (t << twidth_log2) + s;				\
      pos = pos + pos + pos;  /* multiply by 3 */			\
      rgba[i][RCOMP] = texture[pos+2];					\
      rgba[i][GCOMP] = texture[pos+1];					\
      rgba[i][BCOMP] = texture[pos+0];					\
      rgba[i][ACOMP] = 0xff;                                            \
      span.intTex[0] += span.intTexStep[0];				\
      span.intTex[1] += span.intTexStep[1];				\
   }									\
   _swrast_put_row(ctx, rb, GL_UNSIGNED_BYTE, span.end,                 \
                   span.x, span.y, rgba, NULL);

#include "s_tritemp.h"



/*
 * Render an RGB, GL_DECAL, textured triangle.
 * Interpolate S,T, GL_LESS depth test, w/out mipmapping or
 * perspective correction.
 * Depth buffer bits must be <= sizeof(DEFAULT_SOFTWARE_DEPTH_TYPE)
 *
 * No fog.
 */
#define NAME simple_z_textured_triangle
#define INTERP_Z 1
#define DEPTH_TYPE DEFAULT_SOFTWARE_DEPTH_TYPE
#define INTERP_INT_TEX 1
#define S_SCALE twidth
#define T_SCALE theight

#define SETUP_CODE							\
   struct gl_renderbuffer *rb = ctx->DrawBuffer->_ColorDrawBuffers[0];	\
   const struct gl_texture_object *obj = 				\
      ctx->Texture.Unit[0].CurrentTex[TEXTURE_2D_INDEX];		\
   const struct gl_texture_image *texImg = 				\
      _mesa_base_tex_image(obj);					\
   const struct swrast_texture_image *swImg =				\
      swrast_texture_image_const(texImg);				\
   const GLfloat twidth = (GLfloat) texImg->Width;			\
   const GLfloat theight = (GLfloat) texImg->Height;			\
   const GLint twidth_log2 = texImg->WidthLog2;				\
   const GLubyte *texture = (const GLubyte *) swImg->ImageSlices[0];	\
   const GLint smask = texImg->Width - 1;				\
   const GLint tmask = texImg->Height - 1;				\
   assert(texImg->TexFormat == MESA_FORMAT_BGR_UNORM8);			\
   if (!rb || !texture) {						\
      return;								\
   }

#define RENDER_SPAN( span )						\
   GLuint i;				    				\
   GLubyte (*rgba)[4] = swrast->SpanArrays->rgba8;			\
   GLubyte *mask = swrast->SpanArrays->mask;                            \
   span.intTex[0] -= FIXED_HALF; /* off-by-one error? */		\
   span.intTex[1] -= FIXED_HALF;					\
   for (i = 0; i < span.end; i++) {					\
      const GLuint z = FixedToDepth(span.z);				\
      if (z < zRow[i]) {						\
         GLint s = FixedToInt(span.intTex[0]) & smask;			\
         GLint t = FixedToInt(span.intTex[1]) & tmask;			\
         GLint pos = (t << twidth_log2) + s;				\
         pos = pos + pos + pos;  /* multiply by 3 */			\
         rgba[i][RCOMP] = texture[pos+2];				\
         rgba[i][GCOMP] = texture[pos+1];				\
         rgba[i][BCOMP] = texture[pos+0];				\
         rgba[i][ACOMP] = 0xff;          				\
         zRow[i] = z;							\
         mask[i] = 1;							\
      }									\
      else {								\
         mask[i] = 0;							\
      }									\
      span.intTex[0] += span.intTexStep[0];				\
      span.intTex[1] += span.intTexStep[1];				\
      span.z += span.zStep;						\
   }									\
   _swrast_put_row(ctx, rb, GL_UNSIGNED_BYTE,                           \
                   span.end, span.x, span.y, rgba, mask);

#include "s_tritemp.h"


#if CHAN_TYPE != GL_FLOAT

struct affine_info
{
   GLenum filter;
   GLenum format;
   GLenum envmode;
   GLint smask, tmask;
   GLint twidth_log2;
   const GLchan *texture;
   GLfixed er, eg, eb, ea;
   GLint tbytesline, tsize;
};


static inline GLint
ilerp(GLint t, GLint a, GLint b)
{
   return a + ((t * (b - a)) >> FIXED_SHIFT);
}

static inline GLint
ilerp_2d(GLint ia, GLint ib, GLint v00, GLint v10, GLint v01, GLint v11)
{
   const GLint temp0 = ilerp(ia, v00, v10);
   const GLint temp1 = ilerp(ia, v01, v11);
   return ilerp(ib, temp0, temp1);
}


/* This function can handle GL_NEAREST or GL_LINEAR sampling of 2D RGB or RGBA
 * textures with GL_REPLACE, GL_MODULATE, GL_BLEND, GL_DECAL or GL_ADD
 * texture env modes.
 */
static inline void
affine_span(struct gl_context *ctx, SWspan *span,
            struct affine_info *info)
{
   GLchan sample[4];  /* the filtered texture sample */
   const GLuint texEnableSave = ctx->Texture._EnabledCoordUnits;

   /* Instead of defining a function for each mode, a test is done
    * between the outer and inner loops. This is to reduce code size
    * and complexity. Observe that an optimizing compiler kills
    * unused variables (for instance tf,sf,ti,si in case of GL_NEAREST).
    */

#define NEAREST_RGB		\
   sample[RCOMP] = tex00[2];	\
   sample[GCOMP] = tex00[1];	\
   sample[BCOMP] = tex00[0];	\
   sample[ACOMP] = CHAN_MAX;

#define LINEAR_RGB							\
   sample[RCOMP] = ilerp_2d(sf, tf, tex00[2], tex01[2], tex10[2], tex11[2]);\
   sample[GCOMP] = ilerp_2d(sf, tf, tex00[1], tex01[1], tex10[1], tex11[1]);\
   sample[BCOMP] = ilerp_2d(sf, tf, tex00[0], tex01[0], tex10[0], tex11[0]);\
   sample[ACOMP] = CHAN_MAX;

#define NEAREST_RGBA  \
   sample[RCOMP] = tex00[3];	\
   sample[GCOMP] = tex00[2];	\
   sample[BCOMP] = tex00[1];	\
   sample[ACOMP] = tex00[0];

#define LINEAR_RGBA							\
   sample[RCOMP] = ilerp_2d(sf, tf, tex00[3], tex01[3], tex10[3], tex11[3]);\
   sample[GCOMP] = ilerp_2d(sf, tf, tex00[2], tex01[2], tex10[2], tex11[2]);\
   sample[BCOMP] = ilerp_2d(sf, tf, tex00[1], tex01[1], tex10[1], tex11[1]);\
   sample[ACOMP] = ilerp_2d(sf, tf, tex00[0], tex01[0], tex10[0], tex11[0])

#define MODULATE							  \
   dest[RCOMP] = span->red   * (sample[RCOMP] + 1u) >> (FIXED_SHIFT + 8); \
   dest[GCOMP] = span->green * (sample[GCOMP] + 1u) >> (FIXED_SHIFT + 8); \
   dest[BCOMP] = span->blue  * (sample[BCOMP] + 1u) >> (FIXED_SHIFT + 8); \
   dest[ACOMP] = span->alpha * (sample[ACOMP] + 1u) >> (FIXED_SHIFT + 8)

#define DECAL								\
   dest[RCOMP] = ((CHAN_MAX - sample[ACOMP]) * span->red +		\
               ((sample[ACOMP] + 1) * sample[RCOMP] << FIXED_SHIFT))	\
               >> (FIXED_SHIFT + 8);					\
   dest[GCOMP] = ((CHAN_MAX - sample[ACOMP]) * span->green +		\
               ((sample[ACOMP] + 1) * sample[GCOMP] << FIXED_SHIFT))	\
               >> (FIXED_SHIFT + 8);					\
   dest[BCOMP] = ((CHAN_MAX - sample[ACOMP]) * span->blue +		\
               ((sample[ACOMP] + 1) * sample[BCOMP] << FIXED_SHIFT))	\
               >> (FIXED_SHIFT + 8);					\
   dest[ACOMP] = FixedToInt(span->alpha)

#define BLEND								\
   dest[RCOMP] = ((CHAN_MAX - sample[RCOMP]) * span->red		\
               + (sample[RCOMP] + 1) * info->er) >> (FIXED_SHIFT + 8);	\
   dest[GCOMP] = ((CHAN_MAX - sample[GCOMP]) * span->green		\
               + (sample[GCOMP] + 1) * info->eg) >> (FIXED_SHIFT + 8);	\
   dest[BCOMP] = ((CHAN_MAX - sample[BCOMP]) * span->blue		\
               + (sample[BCOMP] + 1) * info->eb) >> (FIXED_SHIFT + 8);	\
   dest[ACOMP] = span->alpha * (sample[ACOMP] + 1) >> (FIXED_SHIFT + 8)

#define REPLACE  COPY_CHAN4(dest, sample)

#define ADD								\
   {									\
      GLint rSum = FixedToInt(span->red)   + (GLint) sample[RCOMP];	\
      GLint gSum = FixedToInt(span->green) + (GLint) sample[GCOMP];	\
      GLint bSum = FixedToInt(span->blue)  + (GLint) sample[BCOMP];	\
      dest[RCOMP] = MIN2(rSum, CHAN_MAX);				\
      dest[GCOMP] = MIN2(gSum, CHAN_MAX);				\
      dest[BCOMP] = MIN2(bSum, CHAN_MAX);				\
      dest[ACOMP] = span->alpha * (sample[ACOMP] + 1) >> (FIXED_SHIFT + 8); \
  }

/* shortcuts */

#define NEAREST_RGB_REPLACE		\
   NEAREST_RGB;				\
   dest[0] = sample[0];			\
   dest[1] = sample[1];			\
   dest[2] = sample[2];			\
   dest[3] = FixedToInt(span->alpha);

#define NEAREST_RGBA_REPLACE  \
   dest[RCOMP] = tex00[3]; \
   dest[GCOMP] = tex00[2]; \
   dest[BCOMP] = tex00[1]; \
   dest[ACOMP] = tex00[0]

#define SPAN_NEAREST(DO_TEX, COMPS)					\
	for (i = 0; i < span->end; i++) {				\
           /* Isn't it necessary to use FixedFloor below?? */		\
           GLint s = FixedToInt(span->intTex[0]) & info->smask;		\
           GLint t = FixedToInt(span->intTex[1]) & info->tmask;		\
           GLint pos = (t << info->twidth_log2) + s;			\
           const GLchan *tex00 = info->texture + COMPS * pos;		\
           DO_TEX;							\
           span->red += span->redStep;					\
	   span->green += span->greenStep;				\
           span->blue += span->blueStep;				\
	   span->alpha += span->alphaStep;				\
	   span->intTex[0] += span->intTexStep[0];			\
	   span->intTex[1] += span->intTexStep[1];			\
           dest += 4;							\
	}

#define SPAN_LINEAR(DO_TEX, COMPS)					\
	for (i = 0; i < span->end; i++) {				\
           /* Isn't it necessary to use FixedFloor below?? */		\
           const GLint s = FixedToInt(span->intTex[0]) & info->smask;	\
           const GLint t = FixedToInt(span->intTex[1]) & info->tmask;	\
           const GLfixed sf = span->intTex[0] & FIXED_FRAC_MASK;	\
           const GLfixed tf = span->intTex[1] & FIXED_FRAC_MASK;	\
           const GLint pos = (t << info->twidth_log2) + s;		\
           const GLchan *tex00 = info->texture + COMPS * pos;		\
           const GLchan *tex10 = tex00 + info->tbytesline;		\
           const GLchan *tex01 = tex00 + COMPS;				\
           const GLchan *tex11 = tex10 + COMPS;				\
           if (t == info->tmask) {					\
              tex10 -= info->tsize;					\
              tex11 -= info->tsize;					\
           }								\
           if (s == info->smask) {					\
              tex01 -= info->tbytesline;				\
              tex11 -= info->tbytesline;				\
           }								\
           DO_TEX;							\
           span->red += span->redStep;					\
	   span->green += span->greenStep;				\
           span->blue += span->blueStep;				\
	   span->alpha += span->alphaStep;				\
	   span->intTex[0] += span->intTexStep[0];			\
	   span->intTex[1] += span->intTexStep[1];			\
           dest += 4;							\
	}


   GLuint i;
   GLchan *dest = span->array->rgba[0];

   /* Disable tex units so they're not re-applied in swrast_write_rgba_span */
   ctx->Texture._EnabledCoordUnits = 0x0;

   span->intTex[0] -= FIXED_HALF;
   span->intTex[1] -= FIXED_HALF;
   switch (info->filter) {
   case GL_NEAREST:
      switch (info->format) {
      case MESA_FORMAT_BGR_UNORM8:
         switch (info->envmode) {
         case GL_MODULATE:
            SPAN_NEAREST(NEAREST_RGB;MODULATE,3);
            break;
         case GL_DECAL:
         case GL_REPLACE:
            SPAN_NEAREST(NEAREST_RGB_REPLACE,3);
            break;
         case GL_BLEND:
            SPAN_NEAREST(NEAREST_RGB;BLEND,3);
            break;
         case GL_ADD:
            SPAN_NEAREST(NEAREST_RGB;ADD,3);
            break;
         default:
            _mesa_problem(ctx, "bad tex env mode in SPAN_LINEAR");
            return;
         }
         break;
      case MESA_FORMAT_A8B8G8R8_UNORM:
         switch(info->envmode) {
         case GL_MODULATE:
            SPAN_NEAREST(NEAREST_RGBA;MODULATE,4);
            break;
         case GL_DECAL:
            SPAN_NEAREST(NEAREST_RGBA;DECAL,4);
            break;
         case GL_BLEND:
            SPAN_NEAREST(NEAREST_RGBA;BLEND,4);
            break;
         case GL_ADD:
            SPAN_NEAREST(NEAREST_RGBA;ADD,4);
            break;
         case GL_REPLACE:
            SPAN_NEAREST(NEAREST_RGBA_REPLACE,4);
            break;
         default:
            _mesa_problem(ctx, "bad tex env mode (2) in SPAN_LINEAR");
            return;
         }
         break;
      }
      break;

   case GL_LINEAR:
      span->intTex[0] -= FIXED_HALF;
      span->intTex[1] -= FIXED_HALF;
      switch (info->format) {
      case MESA_FORMAT_BGR_UNORM8:
         switch (info->envmode) {
         case GL_MODULATE:
            SPAN_LINEAR(LINEAR_RGB;MODULATE,3);
            break;
         case GL_DECAL:
         case GL_REPLACE:
            SPAN_LINEAR(LINEAR_RGB;REPLACE,3);
            break;
         case GL_BLEND:
            SPAN_LINEAR(LINEAR_RGB;BLEND,3);
            break;
         case GL_ADD:
            SPAN_LINEAR(LINEAR_RGB;ADD,3);
            break;
         default:
            _mesa_problem(ctx, "bad tex env mode (3) in SPAN_LINEAR");
            return;
         }
         break;
      case MESA_FORMAT_A8B8G8R8_UNORM:
         switch (info->envmode) {
         case GL_MODULATE:
            SPAN_LINEAR(LINEAR_RGBA;MODULATE,4);
            break;
         case GL_DECAL:
            SPAN_LINEAR(LINEAR_RGBA;DECAL,4);
            break;
         case GL_BLEND:
            SPAN_LINEAR(LINEAR_RGBA;BLEND,4);
            break;
         case GL_ADD:
            SPAN_LINEAR(LINEAR_RGBA;ADD,4);
            break;
         case GL_REPLACE:
            SPAN_LINEAR(LINEAR_RGBA;REPLACE,4);
            break;
         default:
            _mesa_problem(ctx, "bad tex env mode (4) in SPAN_LINEAR");
            return;
         }
         break;
      }
      break;
   }
   span->interpMask &= ~SPAN_RGBA;
   assert(span->arrayMask & SPAN_RGBA);

   _swrast_write_rgba_span(ctx, span);

   /* re-enable texture units */
   ctx->Texture._EnabledCoordUnits = texEnableSave;

#undef SPAN_NEAREST
#undef SPAN_LINEAR
}



/*
 * Render an RGB/RGBA textured triangle without perspective correction.
 */
#define NAME affine_textured_triangle
#define INTERP_Z 1
#define INTERP_RGB 1
#define INTERP_ALPHA 1
#define INTERP_INT_TEX 1
#define S_SCALE twidth
#define T_SCALE theight

#define SETUP_CODE							\
   struct affine_info info;						\
   struct gl_fixedfunc_texture_unit *unit = ctx->Texture.FixedFuncUnit+0; \
   const struct gl_texture_object *obj = 				\
      ctx->Texture.Unit[0].CurrentTex[TEXTURE_2D_INDEX];		\
   const struct gl_texture_image *texImg = 				\
      _mesa_base_tex_image(obj);					\
   const struct swrast_texture_image *swImg =				\
      swrast_texture_image_const(texImg);				\
   const GLfloat twidth = (GLfloat) texImg->Width;			\
   const GLfloat theight = (GLfloat) texImg->Height;			\
   info.texture = (const GLchan *) swImg->ImageSlices[0];		\
   info.twidth_log2 = texImg->WidthLog2;				\
   info.smask = texImg->Width - 1;					\
   info.tmask = texImg->Height - 1;					\
   info.format = texImg->TexFormat;					\
   info.filter = obj->Sampler.Attrib.MinFilter;				\
   info.envmode = unit->EnvMode;					\
   info.er = 0;					\
   info.eg = 0;					\
   info.eb = 0;					\
   span.arrayMask |= SPAN_RGBA;						\
									\
   if (info.envmode == GL_BLEND) {					\
      /* potential off-by-one error here? (1.0f -> 2048 -> 0) */	\
      info.er = FloatToFixed(unit->EnvColor[RCOMP] * CHAN_MAXF);	\
      info.eg = FloatToFixed(unit->EnvColor[GCOMP] * CHAN_MAXF);	\
      info.eb = FloatToFixed(unit->EnvColor[BCOMP] * CHAN_MAXF);	\
      info.ea = FloatToFixed(unit->EnvColor[ACOMP] * CHAN_MAXF);	\
   }									\
   if (!info.texture) {							\
      /* this shouldn't happen */					\
      return;								\
   }									\
									\
   switch (info.format) {						\
   case MESA_FORMAT_BGR_UNORM8:						\
      info.tbytesline = texImg->Width * 3;				\
      break;								\
   case MESA_FORMAT_A8B8G8R8_UNORM:						\
      info.tbytesline = texImg->Width * 4;				\
      break;								\
   default:								\
      _mesa_problem(NULL, "Bad texture format in affine_texture_triangle");\
      return;								\
   }									\
   info.tsize = texImg->Height * info.tbytesline;

#define RENDER_SPAN( span )   affine_span(ctx, &span, &info);

#include "s_tritemp.h"



struct persp_info
{
   GLenum filter;
   GLenum format;
   GLenum envmode;
   GLint smask, tmask;
   GLint twidth_log2;
   const GLchan *texture;
   GLfixed er, eg, eb, ea;   /* texture env color */
   GLint tbytesline, tsize;
};


static inline void
fast_persp_span(struct gl_context *ctx, SWspan *span,
		struct persp_info *info)
{
   GLchan sample[4];  /* the filtered texture sample */

  /* Instead of defining a function for each mode, a test is done
   * between the outer and inner loops. This is to reduce code size
   * and complexity. Observe that an optimizing compiler kills
   * unused variables (for instance tf,sf,ti,si in case of GL_NEAREST).
   */
#define SPAN_NEAREST(DO_TEX,COMP)					\
	for (i = 0; i < span->end; i++) {				\
           GLdouble invQ = tex_coord[2] ?				\
                                 (1.0 / tex_coord[2]) : 1.0;            \
           GLfloat s_tmp = (GLfloat) (tex_coord[0] * invQ);		\
           GLfloat t_tmp = (GLfloat) (tex_coord[1] * invQ);		\
           GLint s = util_ifloor(s_tmp) & info->smask;	        	\
           GLint t = util_ifloor(t_tmp) & info->tmask;	        	\
           GLint pos = (t << info->twidth_log2) + s;			\
           const GLchan *tex00 = info->texture + COMP * pos;		\
           DO_TEX;							\
           span->red += span->redStep;					\
	   span->green += span->greenStep;				\
           span->blue += span->blueStep;				\
	   span->alpha += span->alphaStep;				\
	   tex_coord[0] += tex_step[0];					\
	   tex_coord[1] += tex_step[1];					\
	   tex_coord[2] += tex_step[2];					\
           dest += 4;							\
	}

#define SPAN_LINEAR(DO_TEX,COMP)					\
	for (i = 0; i < span->end; i++) {				\
           GLdouble invQ = tex_coord[2] ?				\
                                 (1.0 / tex_coord[2]) : 1.0;            \
           const GLfloat s_tmp = (GLfloat) (tex_coord[0] * invQ);	\
           const GLfloat t_tmp = (GLfloat) (tex_coord[1] * invQ);	\
           const GLfixed s_fix = FloatToFixed(s_tmp) - FIXED_HALF;	\
           const GLfixed t_fix = FloatToFixed(t_tmp) - FIXED_HALF;      \
           const GLint s = FixedToInt(FixedFloor(s_fix)) & info->smask;	\
           const GLint t = FixedToInt(FixedFloor(t_fix)) & info->tmask;	\
           const GLfixed sf = s_fix & FIXED_FRAC_MASK;			\
           const GLfixed tf = t_fix & FIXED_FRAC_MASK;			\
           const GLint pos = (t << info->twidth_log2) + s;		\
           const GLchan *tex00 = info->texture + COMP * pos;		\
           const GLchan *tex10 = tex00 + info->tbytesline;		\
           const GLchan *tex01 = tex00 + COMP;				\
           const GLchan *tex11 = tex10 + COMP;				\
           if (t == info->tmask) {					\
              tex10 -= info->tsize;					\
              tex11 -= info->tsize;					\
           }								\
           if (s == info->smask) {					\
              tex01 -= info->tbytesline;				\
              tex11 -= info->tbytesline;				\
           }								\
           DO_TEX;							\
           span->red   += span->redStep;				\
	   span->green += span->greenStep;				\
           span->blue  += span->blueStep;				\
	   span->alpha += span->alphaStep;				\
	   tex_coord[0] += tex_step[0];					\
	   tex_coord[1] += tex_step[1];					\
	   tex_coord[2] += tex_step[2];					\
           dest += 4;							\
	}

   GLuint i;
   GLfloat tex_coord[3], tex_step[3];
   GLchan *dest = span->array->rgba[0];

   const GLuint texEnableSave = ctx->Texture._EnabledCoordUnits;
   ctx->Texture._EnabledCoordUnits = 0;

   tex_coord[0] = span->attrStart[VARYING_SLOT_TEX0][0]  * (info->smask + 1);
   tex_step[0] = span->attrStepX[VARYING_SLOT_TEX0][0] * (info->smask + 1);
   tex_coord[1] = span->attrStart[VARYING_SLOT_TEX0][1] * (info->tmask + 1);
   tex_step[1] = span->attrStepX[VARYING_SLOT_TEX0][1] * (info->tmask + 1);
   /* span->attrStart[VARYING_SLOT_TEX0][2] only if 3D-texturing, here only 2D */
   tex_coord[2] = span->attrStart[VARYING_SLOT_TEX0][3];
   tex_step[2] = span->attrStepX[VARYING_SLOT_TEX0][3];

   switch (info->filter) {
   case GL_NEAREST:
      switch (info->format) {
      case MESA_FORMAT_BGR_UNORM8:
         switch (info->envmode) {
         case GL_MODULATE:
            SPAN_NEAREST(NEAREST_RGB;MODULATE,3);
            break;
         case GL_DECAL:
         case GL_REPLACE:
            SPAN_NEAREST(NEAREST_RGB_REPLACE,3);
            break;
         case GL_BLEND:
            SPAN_NEAREST(NEAREST_RGB;BLEND,3);
            break;
         case GL_ADD:
            SPAN_NEAREST(NEAREST_RGB;ADD,3);
            break;
         default:
            _mesa_problem(ctx, "bad tex env mode (5) in SPAN_LINEAR");
            return;
         }
         break;
      case MESA_FORMAT_A8B8G8R8_UNORM:
         switch(info->envmode) {
         case GL_MODULATE:
            SPAN_NEAREST(NEAREST_RGBA;MODULATE,4);
            break;
         case GL_DECAL:
            SPAN_NEAREST(NEAREST_RGBA;DECAL,4);
            break;
         case GL_BLEND:
            SPAN_NEAREST(NEAREST_RGBA;BLEND,4);
            break;
         case GL_ADD:
            SPAN_NEAREST(NEAREST_RGBA;ADD,4);
            break;
         case GL_REPLACE:
            SPAN_NEAREST(NEAREST_RGBA_REPLACE,4);
            break;
         default:
            _mesa_problem(ctx, "bad tex env mode (6) in SPAN_LINEAR");
            return;
         }
         break;
      }
      break;

   case GL_LINEAR:
      switch (info->format) {
      case MESA_FORMAT_BGR_UNORM8:
         switch (info->envmode) {
         case GL_MODULATE:
            SPAN_LINEAR(LINEAR_RGB;MODULATE,3);
            break;
         case GL_DECAL:
         case GL_REPLACE:
            SPAN_LINEAR(LINEAR_RGB;REPLACE,3);
            break;
         case GL_BLEND:
            SPAN_LINEAR(LINEAR_RGB;BLEND,3);
            break;
         case GL_ADD:
            SPAN_LINEAR(LINEAR_RGB;ADD,3);
            break;
         default:
            _mesa_problem(ctx, "bad tex env mode (7) in SPAN_LINEAR");
            return;
         }
         break;
      case MESA_FORMAT_A8B8G8R8_UNORM:
         switch (info->envmode) {
         case GL_MODULATE:
            SPAN_LINEAR(LINEAR_RGBA;MODULATE,4);
            break;
         case GL_DECAL:
            SPAN_LINEAR(LINEAR_RGBA;DECAL,4);
            break;
         case GL_BLEND:
            SPAN_LINEAR(LINEAR_RGBA;BLEND,4);
            break;
         case GL_ADD:
            SPAN_LINEAR(LINEAR_RGBA;ADD,4);
            break;
         case GL_REPLACE:
            SPAN_LINEAR(LINEAR_RGBA;REPLACE,4);
            break;
         default:
            _mesa_problem(ctx, "bad tex env mode (8) in SPAN_LINEAR");
            return;
         }
         break;
      }
      break;
   }

   assert(span->arrayMask & SPAN_RGBA);
   _swrast_write_rgba_span(ctx, span);

#undef SPAN_NEAREST
#undef SPAN_LINEAR

   /* restore state */
   ctx->Texture._EnabledCoordUnits = texEnableSave;
}


/*
 * Render an perspective corrected RGB/RGBA textured triangle.
 * The Q (aka V in Mesa) coordinate must be zero such that the divide
 * by interpolated Q/W comes out right.
 *
 */
#define NAME persp_textured_triangle
#define INTERP_Z 1
#define INTERP_RGB 1
#define INTERP_ALPHA 1
#define INTERP_ATTRIBS 1

#define SETUP_CODE							\
   struct persp_info info;						\
   const struct gl_fixedfunc_texture_unit *unit = ctx->Texture.FixedFuncUnit+0; \
   const struct gl_texture_object *obj = 				\
      ctx->Texture.Unit[0].CurrentTex[TEXTURE_2D_INDEX];		\
   const struct gl_texture_image *texImg = 				\
      _mesa_base_tex_image(obj);					\
   const struct swrast_texture_image *swImg =				\
      swrast_texture_image_const(texImg);				\
   info.texture = (const GLchan *) swImg->ImageSlices[0];		\
   info.twidth_log2 = texImg->WidthLog2;				\
   info.smask = texImg->Width - 1;					\
   info.tmask = texImg->Height - 1;					\
   info.format = texImg->TexFormat;					\
   info.filter = obj->Sampler.Attrib.MinFilter;				\
   info.envmode = unit->EnvMode;					\
   info.er = 0;					\
   info.eg = 0;					\
   info.eb = 0;					\
									\
   if (info.envmode == GL_BLEND) {					\
      /* potential off-by-one error here? (1.0f -> 2048 -> 0) */	\
      info.er = FloatToFixed(unit->EnvColor[RCOMP] * CHAN_MAXF);	\
      info.eg = FloatToFixed(unit->EnvColor[GCOMP] * CHAN_MAXF);	\
      info.eb = FloatToFixed(unit->EnvColor[BCOMP] * CHAN_MAXF);	\
      info.ea = FloatToFixed(unit->EnvColor[ACOMP] * CHAN_MAXF);	\
   }									\
   if (!info.texture) {							\
      /* this shouldn't happen */					\
      return;								\
   }									\
									\
   switch (info.format) {						\
   case MESA_FORMAT_BGR_UNORM8:						\
      info.tbytesline = texImg->Width * 3;				\
      break;								\
   case MESA_FORMAT_A8B8G8R8_UNORM:						\
      info.tbytesline = texImg->Width * 4;				\
      break;								\
   default:								\
      _mesa_problem(NULL, "Bad texture format in persp_textured_triangle");\
      return;								\
   }									\
   info.tsize = texImg->Height * info.tbytesline;

#define RENDER_SPAN( span )			\
   span.interpMask &= ~SPAN_RGBA;		\
   span.arrayMask |= SPAN_RGBA;			\
   fast_persp_span(ctx, &span, &info);

#include "s_tritemp.h"



/*
 * One 2D texture of 8 bit RGB/RGBA texels with mipmaps: integer nearest and
 * bilinear sampling, the level of detail from the perspective derivatives
 * at the ends of each FASTTEX_LOD_RUN pixels and linear in between (GL
 * allows approximating it), trilinear filters blend two levels.  Fog (per
 * pixel or the vertices' blend factors) is applied here; with depth only (Z24
 * or Z32) and an RGBA8 / RGBX8 colour buffer the span is stored here as well
 * (fasttex_early_z, then the texture loop into the colour row), otherwise the per fragment operations follow in
 * _swrast_write_rgba_span.
 */
#if UTIL_ARCH_LITTLE_ENDIAN
#define FASTTEX_FORMAT_RGBX MESA_FORMAT_R8G8B8X8_UNORM
#define FASTTEX_FORMAT_RGBA MESA_FORMAT_R8G8B8A8_UNORM
#define FASTTEX_FORMAT_XBGR MESA_FORMAT_X8B8G8R8_UNORM	/* X, B, G, R bytes */
#else
#define FASTTEX_FORMAT_RGBX MESA_FORMAT_X8B8G8R8_UNORM
#define FASTTEX_FORMAT_RGBA MESA_FORMAT_A8B8G8R8_UNORM
#define FASTTEX_FORMAT_XBGR MESA_FORMAT_R8G8B8X8_UNORM
#endif

#define FASTTEX_LOD_SHIFT 4
#define FASTTEX_LOD_RUN (1 << FASTTEX_LOD_SHIFT)	/* pixels between exact perspective divisions */

struct fasttex_level
{
   const GLubyte *data;
   GLint rowstride;		/* bytes */
   GLint rowshift;		/* log2 rowstride, -1 if not a power of two */
   GLint wmask, hmask;		/* size - 1, powers of two */
   GLfloat width, height;
};

struct fasttex_info
{
   GLuint comps;		/* bytes per texel: 1 L/I/A, 2 LA, 3 RGB, 4 RGBA or RGBX */
   GLenum one;			/* the channel of a 1-byte texel: GL_LUMINANCE, GL_INTENSITY, GL_ALPHA */
   GLenum base;			/* the base format: the environment's rules */
   GLboolean has_alpha;		/* the texture gives alpha (RGBA, LA, A, I) */
   GLenum envmode;
   GLboolean repeat_s, repeat_t;
   GLboolean min_linear, mag_linear, mip_linear;
   GLboolean mipmap;
   GLfloat lod_bias, min_lod, max_lod, mag_thresh;
   GLint mag_thresh_fix;	/* 8.8 */
   GLint nlevels;
   GLubyte env[4];
   GLboolean store;		/* the spans are stored here, not by swrast */
   GLuint blend;		/* FASTTEX_BLEND_* of the direct store */
   GLuint fogc[3];		/* fog colour in 8 bits */
   struct fasttex_level level[MAX_TEXTURE_LEVELS];
};

static inline GLint
fasttex_wrap(GLint i, GLint mask, GLboolean repeat)
{
   if (repeat)
      return i & mask;
   return i < 0 ? 0 : (i > mask ? mask : i);
}

/* Row j of a level, shifted where the stride is a power of two */
static inline const GLubyte *
fasttex_row(const struct fasttex_level *l, GLint j)
{
   return l->data + (l->rowshift >= 0 ? j << l->rowshift : j * l->rowstride);
}

/*
 * Lane words of a texel: two channels in the 16-bit halves, so one multiply
 * weights two channels.  The order follows a 4-byte texel loaded as one
 * word (R, G, B, A in memory): word & 0x00ff00ff and (word >> 8) & 0x00ff00ff
 */
#if UTIL_ARCH_LITTLE_ENDIAN
#define FT_P0(c0, c2)	((c0) | (c2) << 16)
#define FT_P1(c1, c3)	((c1) | (c3) << 16)
#define FT_W0(w)	((w) & 0x00ff00ff)
#define FT_W1(w)	(((w) >> 8) & 0x00ff00ff)
#define FT_LO(p)	((p) & 0xff)		/* c0 of P0, c1 of P1 */
#define FT_HI(p)	((p) >> 16)		/* c2, c3 */
#else
#define FT_P0(c0, c2)	((c2) | (c0) << 16)
#define FT_P1(c1, c3)	((c3) | (c1) << 16)
#define FT_W0(w)	(((w) >> 8) & 0x00ff00ff)
#define FT_W1(w)	((w) & 0x00ff00ff)
#define FT_LO(p)	((p) >> 16)
#define FT_HI(p)	((p) & 0xff)
#endif

/* lane words of a 1-, 2- or 3-byte texel at p (RGB, L A, or one channel) */
static inline __attribute__((always_inline)) void
fasttex_lanes(const struct fasttex_info *info, const GLuint comps, const GLubyte *p,
              GLuint out[2])
{
   if (comps == 3) {
      out[0] = FT_P0(p[0], p[2]);
      out[1] = FT_P1(p[1], 255);
   } else if (comps == 2) {
      out[0] = FT_P0(p[0], p[0]);
      out[1] = FT_P1(p[0], p[1]);
   } else if (info->one == GL_ALPHA) {
      out[0] = 0;
      out[1] = FT_P1(0, p[0]);
   } else {
      out[0] = FT_P0(p[0], p[0]);
      out[1] = FT_P1(p[0], info->one == GL_INTENSITY ? p[0] : 255);
   }
}

/*
 * The texel at (s, t) of level lv as its two lane words: bilinear weights of
 * 8 bits summing to 256 keep every lane below 65536 (integer multiplies do
 * not pipeline on many of the CPUs swrast serves, e.g. the R10000)
 */
static inline __attribute__((always_inline)) void
fasttex_sample2(const struct fasttex_info *info, const GLuint comps, GLuint lv,
                GLboolean linear, GLint s, GLint t, GLuint out[2])
{
   const struct fasttex_level *l = &info->level[lv];

   s >>= lv;
   t >>= lv;
   if (!linear) {
      const GLint i = fasttex_wrap(s >> 16, l->wmask, info->repeat_s);
      const GLint j = fasttex_wrap(t >> 16, l->hmask, info->repeat_t);
      const GLubyte *p = fasttex_row(l, j) + i * comps;

      if (comps == 4) {
         const GLuint w = *(const GLuint *) p;

         out[0] = FT_W0(w);
         out[1] = FT_W1(w);
      } else {
         fasttex_lanes(info, comps, p, out);
      }
   } else {
      const GLint sf = s - 0x8000, tf = t - 0x8000;
      const GLint i0 = fasttex_wrap(sf >> 16, l->wmask, info->repeat_s);
      const GLint i1 = fasttex_wrap((sf >> 16) + 1, l->wmask, info->repeat_s);
      const GLint j0 = fasttex_wrap(tf >> 16, l->hmask, info->repeat_t);
      const GLint j1 = fasttex_wrap((tf >> 16) + 1, l->hmask, info->repeat_t);
      const GLuint ws = (sf >> 8) & 0xff, wt = (tf >> 8) & 0xff;
      const GLuint w11 = (ws * wt + 128) >> 8, w01 = ws - w11, w10 = wt - w11;
      const GLuint w00 = 256 - ws - wt + w11;
      const GLubyte *r0 = fasttex_row(l, j0);
      const GLubyte *r1 = fasttex_row(l, j1);

      if (comps == 4) {
         const GLuint t00 = ((const GLuint *) r0)[i0], t01 = ((const GLuint *) r0)[i1];
         const GLuint t10 = ((const GLuint *) r1)[i0], t11 = ((const GLuint *) r1)[i1];

         out[0] = ((FT_W0(t00) * w00 + FT_W0(t01) * w01 + FT_W0(t10) * w10 +
                    FT_W0(t11) * w11 + 0x00800080) >> 8) & 0x00ff00ff;
         out[1] = ((FT_W1(t00) * w00 + FT_W1(t01) * w01 + FT_W1(t10) * w10 +
                    FT_W1(t11) * w11 + 0x00800080) >> 8) & 0x00ff00ff;
      } else {
         GLuint q00[2], q01[2], q10[2], q11[2];

         fasttex_lanes(info, comps, r0 + i0 * comps, q00);
         fasttex_lanes(info, comps, r0 + i1 * comps, q01);
         fasttex_lanes(info, comps, r1 + i0 * comps, q10);
         fasttex_lanes(info, comps, r1 + i1 * comps, q11);
         out[0] = ((q00[0] * w00 + q01[0] * w01 + q10[0] * w10 + q11[0] * w11 +
                    0x00800080) >> 8) & 0x00ff00ff;
         out[1] = ((q00[1] * w00 + q01[1] * w01 + q10[1] * w10 + q11[1] * w11 +
                    0x00800080) >> 8) & 0x00ff00ff;
      }
   }
}

/* (a * (256 - f) + b * f) / 256 per 16-bit lane, f 0..256 */
static inline GLuint
fasttex_lerp2(GLuint a, GLuint b, GLuint f)
{
   return ((a * (256 - f) + b * f + 0x00800080) >> 8) & 0x00ff00ff;
}

/* d / n for the run of n pixels: a shift for full runs, a multiply by
 * 1 / n in 0.16 (rounded up) for the partial last one
 */
static inline GLint
fasttex_step(GLint d, GLuint n)
{
   /* (65535 + n) / n without the divide (n <= FASTTEX_LOD_RUN) */
   static const GLuint recip[FASTTEX_LOD_RUN + 1] = {
      0, 65536, 32768, 21846, 16384, 13108, 10923, 9363, 8192, 7282, 6554, 5958, 5462,
      5042, 4682, 4370, 4096
   };

   if (n == FASTTEX_LOD_RUN)
      return d >> FASTTEX_LOD_SHIFT;
   return (GLint) (((int64_t) d * recip[n]) >> 16);
}

/*
 * Level of detail at the pixel with texture coordinate numerators sq, tq, q:
 * the one pixel differences of _swrast_compute_lambda
 */
static inline GLfloat
fasttex_lambda(const SWspan *span, const struct fasttex_info *info,
               GLfloat sq, GLfloat tq, GLfloat q, GLfloat invq)
{
   const GLfloat *dx = span->attrStepX[VARYING_SLOT_TEX0];
   const GLfloat *dy = span->attrStepY[VARYING_SLOT_TEX0];
   const GLfloat s = sq * invq, t = tq * invq;
   const GLfloat w = info->level[0].width, h = info->level[0].height;
   const GLfloat ix = 1.0f / (q + dx[3]), iy = 1.0f / (q + dy[3]);
   const GLfloat dudx = w * ((sq + dx[0]) * ix - s);
   const GLfloat dvdx = h * ((tq + dx[1]) * ix - t);
   const GLfloat dudy = w * ((sq + dy[0]) * iy - s);
   const GLfloat dvdy = h * ((tq + dy[1]) * iy - t);
   const GLfloat rx = dudx * dudx + dvdx * dvdx;
   const GLfloat ry = dudy * dudy + dvdy * dvdy;
   const GLfloat rho2 = MAX2(rx, ry);
   GLfloat lambda = rho2 > 0.0f ? 0.5f * log2f(rho2) : -1e9f;

   lambda += info->lod_bias;
   return CLAMP(lambda, info->min_lod, info->max_lod);
}

/* x * y / 255 approximated as (x * y + 255) >> 8, off by at most 1 */
#define FASTTEX_MUL(x, y)	(((x) * (y) + 255) >> 8)

/* fasttex_env on values: fragment colour r, g, b, a, texel t, result o */
static inline __attribute__((always_inline)) void
fasttex_env4(const struct fasttex_info *info, GLenum envmode, GLuint r, GLuint g, GLuint b,
             GLuint a, const GLuint t[4], GLuint o[4])
{
   const GLboolean rgba = info->has_alpha;

   /* GL 1.2 table 3.18: alpha textures keep the fragment colour */
   if (info->base == GL_ALPHA) {
      o[0] = r; o[1] = g; o[2] = b;
      o[3] = envmode == GL_REPLACE ? t[3] : FASTTEX_MUL(a, t[3]);
      return;
   }
   switch (envmode) {
   case GL_REPLACE:
      o[0] = t[0]; o[1] = t[1]; o[2] = t[2];
      o[3] = rgba ? t[3] : a;
      break;
   case GL_MODULATE:
      o[0] = FASTTEX_MUL(r, t[0]);
      o[1] = FASTTEX_MUL(g, t[1]);
      o[2] = FASTTEX_MUL(b, t[2]);
      o[3] = rgba ? FASTTEX_MUL(a, t[3]) : a;
      break;
   case GL_DECAL:
      if (rgba) {
         o[0] = FASTTEX_MUL(r, 255 - t[3]) + FASTTEX_MUL(t[0], t[3]);
         o[1] = FASTTEX_MUL(g, 255 - t[3]) + FASTTEX_MUL(t[1], t[3]);
         o[2] = FASTTEX_MUL(b, 255 - t[3]) + FASTTEX_MUL(t[2], t[3]);
      } else {
         o[0] = t[0]; o[1] = t[1]; o[2] = t[2];
      }
      o[3] = a;
      break;
   case GL_ADD:
      o[0] = MIN2(r + t[0], 255);
      o[1] = MIN2(g + t[1], 255);
      o[2] = MIN2(b + t[2], 255);
      /* intensity: Af + It */
      o[3] = info->base == GL_INTENSITY ? MIN2(a + t[3], 255) :
             rgba ? FASTTEX_MUL(a, t[3]) : a;
      break;
   default: /* GL_BLEND */
      o[0] = MIN2(FASTTEX_MUL(r, 255 - t[0]) + FASTTEX_MUL(info->env[0], t[0]), 255);
      o[1] = MIN2(FASTTEX_MUL(g, 255 - t[1]) + FASTTEX_MUL(info->env[1], t[1]), 255);
      o[2] = MIN2(FASTTEX_MUL(b, 255 - t[2]) + FASTTEX_MUL(info->env[2], t[2]), 255);
      /* intensity: Af (1 - It) + Ac It */
      o[3] = info->base == GL_INTENSITY ?
             MIN2(FASTTEX_MUL(a, 255 - t[3]) + FASTTEX_MUL(info->env[3], t[3]), 255) :
             rgba ? FASTTEX_MUL(a, t[3]) : a;
      break;
   }
}

/* R, G, B, A bytes in memory order as one word, or A, B, G, R (xbgr) */
static inline GLuint
fasttex_pack(GLuint r, GLuint g, GLuint b, GLuint a, GLboolean xbgr)
{
#if UTIL_ARCH_LITTLE_ENDIAN
   return xbgr ? a | b << 8 | g << 16 | r << 24 : r | g << 8 | b << 16 | a << 24;
#else
   return xbgr ? a << 24 | b << 16 | g << 8 | r : r << 24 | g << 16 | b << 8 | a;
#endif
}

#if defined(__sparc__) && defined(__VIS__)
/*
 * VIS: 4 channels of 8 bit in one 32 bit FP register; the partitioned
 * multiplies run pipelined in the FP unit, integer multiplies do not
 * (UltraSPARC).  fpack16 needs GSR scale 3 for the 12.4 fixed point.
 */
#define FASTTEX_VIS 1

typedef unsigned char fasttex_v4qi __attribute__((vector_size(4)));
typedef short fasttex_v4hi __attribute__((vector_size(8)));
typedef short fasttex_v2hi __attribute__((vector_size(4)));

/* a * (256 - w) + b * w over 256 per channel, w 0..256 */
static inline __attribute__((always_inline)) fasttex_v4qi
fasttex_vis_lerp(fasttex_v4qi a, fasttex_v4qi b, GLint w)
{
   const fasttex_v2hi k = { (short) ((256 - w) << 4), (short) (w << 4) };

   return __builtin_vis_fpack16(__builtin_vis_fpadd16(__builtin_vis_fmul8x16au(a, k),
                                                      __builtin_vis_fmul8x16al(b, k)));
}

static inline __attribute__((always_inline)) fasttex_v4qi
fasttex_vis_texel(const GLubyte *row, GLint i)
{
   return *(const fasttex_v4qi *) (row + (i << 2));
}

/* fasttex_sample2 for 4 byte texels, in VIS registers */
static inline __attribute__((always_inline)) fasttex_v4qi
fasttex_vis_sample(const struct fasttex_info *info, GLuint lv, GLboolean linear,
                   GLint s, GLint t)
{
   const struct fasttex_level *l = &info->level[lv];

   s >>= lv;
   t >>= lv;
   if (!linear) {
      return fasttex_vis_texel(fasttex_row(l, fasttex_wrap(t >> 16, l->hmask, info->repeat_t)),
                               fasttex_wrap(s >> 16, l->wmask, info->repeat_s));
   } else {
      const GLint sf = s - 0x8000, tf = t - 0x8000;
      const GLint i0 = fasttex_wrap(sf >> 16, l->wmask, info->repeat_s);
      const GLint i1 = fasttex_wrap((sf >> 16) + 1, l->wmask, info->repeat_s);
      const GLubyte *r0 = fasttex_row(l, fasttex_wrap(tf >> 16, l->hmask, info->repeat_t));
      const GLubyte *r1 = fasttex_row(l, fasttex_wrap((tf >> 16) + 1, l->hmask, info->repeat_t));
      const GLint ws = (sf >> 8) & 0xff;

      return fasttex_vis_lerp(fasttex_vis_lerp(fasttex_vis_texel(r0, i0),
                                               fasttex_vis_texel(r0, i1), ws),
                              fasttex_vis_lerp(fasttex_vis_texel(r1, i0),
                                               fasttex_vis_texel(r1, i1), ws),
                              (tf >> 8) & 0xff);
   }
}
#endif

/*
 * Level, second level, blend weight and filter of one pixel at level of
 * detail lambda in 8.8 fixed point
 */
static inline __attribute__((always_inline)) void
fasttex_select(const struct fasttex_info *info, GLint lambda, GLuint *l0,
               GLint *l1, GLuint *f, GLboolean *linear)
{
   *l1 = -1;
   if (lambda <= info->mag_thresh_fix || !info->mipmap) {
      *l0 = 0;
      *linear = lambda <= info->mag_thresh_fix ? info->mag_linear : info->min_linear;
   } else if (!info->mip_linear) {
      const GLint lv = MIN2((lambda + 128) >> 8, info->nlevels - 1);

      *l0 = MAX2(lv, 0);
      *linear = info->min_linear;
   } else {
      const GLint lv = lambda >> 8;

      *linear = info->min_linear;
      if (lv >= info->nlevels - 1) {
         *l0 = info->nlevels - 1;
      } else {
         *l0 = lv;
         *l1 = lv + 1;
         *f = lambda & 0xff;
      }
   }
}

/* Fog blend factor (1 the fragment color) of swrast's per pixel fog, or the
 * vertices' interpolated blend factor (_swrast_fog_rgba_span BLEND_FOG)
 */
static inline GLfloat
fasttex_fog(const struct gl_context *ctx, GLfloat c, GLboolean pixel_fog)
{
   GLfloat f;

   if (!pixel_fog)
      return CLAMP(c, 0.0f, 1.0f);
   switch (ctx->Fog.Mode) {
   case GL_LINEAR:
      f = ctx->Fog.Start == ctx->Fog.End ? 1.0f :
          (ctx->Fog.End - c) / (ctx->Fog.End - ctx->Fog.Start);
      break;
   case GL_EXP:
      f = expf(-ctx->Fog.Density * c);
      break;
   default:
      f = expf(-ctx->Fog.Density * ctx->Fog.Density * c * c);
      break;
   }
   return CLAMP(f, 0.0f, 1.0f);
}

/* Level 0 texel coordinate of normalized c in 16.16, kept in range */
static inline GLint
fasttex_fix(GLfloat c, GLfloat size)
{
   const GLfloat v = c * size * 65536.0f;

   return (GLint) CLAMP(v, -2147483000.0f, 2147483000.0f);
}

/* Lambda in 8.8 fixed point, clamped to a sane range */
static inline GLint
fasttex_lambda_fix(GLfloat lambda)
{
   return (GLint) (CLAMP(lambda, -64.0f, 64.0f) * 256.0f);
}

/* blend factor pairs (add equation, the same for colour and alpha) the direct store does */
enum {
   FASTTEX_BLEND_NONE,
   FASTTEX_BLEND_MOD,		/* ZERO, SRC_COLOR or DST_COLOR, ZERO: s * d */
   FASTTEX_BLEND_MOD2X,		/* DST_COLOR, SRC_COLOR: 2 s d (Quake's overbright lightmaps) */
   FASTTEX_BLEND_ALPHA,		/* SRC_ALPHA, ONE_MINUS_SRC_ALPHA */
   FASTTEX_BLEND_ADD,		/* ONE, ONE */
   FASTTEX_BLEND_OTHER
};

static GLuint
fasttex_blend_mode(const struct gl_context *ctx)
{
   const __typeof__(ctx->Color.Blend[0]) *b = &ctx->Color.Blend[0];

   if (!ctx->Color.BlendEnabled)
      return FASTTEX_BLEND_NONE;
   if (b->EquationRGB != GL_FUNC_ADD || b->EquationA != GL_FUNC_ADD ||
       b->SrcRGB != b->SrcA || b->DstRGB != b->DstA)
      return FASTTEX_BLEND_OTHER;
   if ((b->SrcRGB == GL_ZERO && b->DstRGB == GL_SRC_COLOR) ||
       (b->SrcRGB == GL_DST_COLOR && b->DstRGB == GL_ZERO))
      return FASTTEX_BLEND_MOD;
   if (b->SrcRGB == GL_DST_COLOR && b->DstRGB == GL_SRC_COLOR)
      return FASTTEX_BLEND_MOD2X;
   if (b->SrcRGB == GL_SRC_ALPHA && b->DstRGB == GL_ONE_MINUS_SRC_ALPHA)
      return FASTTEX_BLEND_ALPHA;
   if (b->SrcRGB == GL_ONE && b->DstRGB == GL_ONE)
      return FASTTEX_BLEND_ADD;
   return FASTTEX_BLEND_OTHER;
}

/* x * y / 255 rounded, x, y 0..255 */
static inline GLuint
fasttex_mul255(GLuint x, GLuint y)
{
   const GLuint v = x * y + 128;

   return (v + (v >> 8)) >> 8;
}

/* destination word in R, G, B, A (or X, B, G, R) memory order to channels */
static inline void
fasttex_unpack(GLuint w, GLboolean xbgr, GLuint c[4])
{
#if UTIL_ARCH_LITTLE_ENDIAN
   if (xbgr) {
      c[0] = w >> 24; c[1] = (w >> 16) & 0xff; c[2] = (w >> 8) & 0xff; c[3] = w & 0xff;
   } else {
      c[0] = w & 0xff; c[1] = (w >> 8) & 0xff; c[2] = (w >> 16) & 0xff; c[3] = w >> 24;
   }
#else
   if (xbgr) {
      c[0] = w & 0xff; c[1] = (w >> 8) & 0xff; c[2] = (w >> 16) & 0xff; c[3] = w >> 24;
   } else {
      c[0] = w >> 24; c[1] = (w >> 16) & 0xff; c[2] = (w >> 8) & 0xff; c[3] = w & 0xff;
   }
#endif
}

/* the fragment o blended with the destination word */
static inline void
fasttex_blend(GLuint mode, GLuint dw, GLboolean xbgr, GLuint o[4])
{
   GLuint d[4], k;

   fasttex_unpack(dw, xbgr, d);
   switch (mode) {
   case FASTTEX_BLEND_MOD:
      for (k = 0; k < 4; k++)
         o[k] = fasttex_mul255(o[k], d[k]);
      break;
   case FASTTEX_BLEND_MOD2X:
      for (k = 0; k < 4; k++)
         o[k] = MIN2(2 * fasttex_mul255(o[k], d[k]), 255);
      break;
   case FASTTEX_BLEND_ALPHA: {
      const GLuint a = o[3];

      for (k = 0; k < 4; k++)
         o[k] = fasttex_mul255(o[k], a) + fasttex_mul255(d[k], 255 - a);
      break;
   }
   default: /* FASTTEX_BLEND_ADD */
      for (k = 0; k < 4; k++)
         o[k] = MIN2(o[k] + d[k], 255);
      break;
   }
}

/*
 * Texture coordinates exact at the ends of runs of FASTTEX_LOD_RUN pixels
 * and linear in between (subdivided perspective correction), likewise the
 * level of detail and the fog factor; no floating point per pixel
 */
static inline __attribute__((always_inline)) void
fasttex_span_comps(struct gl_context *ctx, SWspan *span,
                   const struct fasttex_info *info, const GLuint comps,
                   const GLboolean vis, const GLboolean fog, const GLboolean pixel_fog,
                   const GLuint fogc[3], const GLubyte *mask, GLuint *fbdst, GLuint keep,
                   const GLboolean xbgr)
{
   const GLfloat *start = span->attrStart[VARYING_SLOT_TEX0];
   const GLfloat *step = span->attrStepX[VARYING_SLOT_TEX0];
   const GLfloat *fstart = span->attrStart[VARYING_SLOT_FOGC];
   const GLfloat *fstep = span->attrStepX[VARYING_SLOT_FOGC];
   const GLfloat w0 = span->attrStart[VARYING_SLOT_POS][3];
   const GLfloat dw = span->attrStepX[VARYING_SLOT_POS][3];
   const GLfloat tw = info->level[0].width, th = info->level[0].height;
   const GLboolean need_lambda = info->mipmap || info->mag_linear != info->min_linear;
   /*
    * nearest-level sampling: one level of detail per span, at its middle
    * (texture-less boards: speed over exact level transitions)
    */
   const GLboolean span_lod = need_lambda && !info->mip_linear;
   GLint lambda_span = 0;
   /* fasttex_store_usable state: straight into the colour row */
   GLuint *restrict dest = fbdst ? fbdst : (GLuint *) span->array->rgba[0];
   GLfixed red = span->red, green = span->green, blue = span->blue, alpha = span->alpha;
   const GLfixed dred = span->redStep, dgreen = span->greenStep;
   const GLfixed dblue = span->blueStep, dalpha = span->alphaStep;
   const GLuint fogrb = fogc[0] | fogc[2] << 16;
   /* a constant white fragment: modulate equals replace exactly ((255 t + 255) >> 8 = t) */
   const GLenum envmode = info->envmode == GL_MODULATE && !dred && !dgreen && !dblue && !dalpha &&
                          FixedToChan(red) == 255 && FixedToChan(green) == 255 &&
                          FixedToChan(blue) == 255 && FixedToChan(alpha) == 255 ?
                          GL_REPLACE : info->envmode;
   GLuint i = 0;

   /* run ends: the start of a run is the end of the one before */
   GLint s_e = 0, t_e = 0, lambda_e = 0, fog_e = 256;
   GLboolean have_e = GL_FALSE;

   while (i < span->end) {
      const GLuint n = MIN2(FASTTEX_LOD_RUN, span->end - i);
      const GLfloat sqb = start[0] + (i + n) * step[0], tqb = start[1] + (i + n) * step[1];
      const GLfloat qb = start[3] + (i + n) * step[3];
      const GLfloat ib = qb != 0.0f ? 1.0f / qb : 1.0f;
      GLint s, t, ds, dt, lambda = 0, dlambda = 0, fogf = 256, dfog = 0;
      GLint fr_rb = 0, fr_g = 0, dfr_rb = 0, dfr_g = 0;
      GLboolean fog_lin = GL_FALSE;
      GLint sb, tb;
      GLuint k;

      if (span_lod && !have_e) {
         const GLfloat m = 0.5f * (span->end - 1);
         const GLfloat sqm = start[0] + m * step[0], tqm = start[1] + m * step[1];
         const GLfloat qm = start[3] + m * step[3];

         lambda_span = fasttex_lambda_fix(fasttex_lambda(span, info, sqm, tqm, qm,
                                                         qm != 0.0f ? 1.0f / qm : 1.0f));
      }
      if (!have_e) {
         const GLfloat sqa = start[0] + i * step[0], tqa = start[1] + i * step[1];
         const GLfloat qa = start[3] + i * step[3];
         const GLfloat ia = qa != 0.0f ? 1.0f / qa : 1.0f;

         s_e = fasttex_fix(sqa * ia, tw);
         t_e = fasttex_fix(tqa * ia, th);
         if (need_lambda && !span_lod)
            lambda_e = fasttex_lambda_fix(fasttex_lambda(span, info, sqa, tqa, qa, ia));
         if (fog)
            fog_e = (GLint) (fasttex_fog(ctx, fabsf(fstart[0] + i * fstep[0]) /
                                              (w0 + i * dw), pixel_fog) * 256.0f);
         have_e = GL_TRUE;
      }
      s = s_e;
      t = t_e;
      sb = fasttex_fix(sqb * ib, tw);
      tb = fasttex_fix(tqb * ib, th);
      ds = fasttex_step(sb - s, n);
      dt = fasttex_step(tb - t, n);
      s_e = sb;
      t_e = tb;
      if (span_lod) {
         lambda = lambda_span;
         dlambda = 0;
      } else if (need_lambda) {
         const GLint lb = fasttex_lambda_fix(fasttex_lambda(span, info, sqb, tqb, qb, ib));

         lambda = lambda_e;
         dlambda = fasttex_step(lb - lambda, n);
         lambda_e = lb;
      }
      if (fog) {
         const GLint fb = (GLint) (fasttex_fog(ctx, fabsf(fstart[0] + (i + n) * fstep[0]) /
                                                    (w0 + (i + n) * dw), pixel_fog) * 256.0f);

         fogf = fog_e;
         dfog = fasttex_step(fb - fogf, n);
         fog_e = fb;
         /* no clamp in the run: the fog colour terms step by additions */
         fog_lin = fogf >= 0 && fogf <= 256 && fogf + (GLint) (n - 1) * dfog >= 0 &&
                   fogf + (GLint) (n - 1) * dfog <= 256;
         fr_rb = (GLint) fogrb * (256 - fogf);
         fr_g = (GLint) fogc[1] * (256 - fogf);
         dfr_rb = -(GLint) fogrb * dfog;
         dfr_g = -(GLint) fogc[1] * dfog;
      }

      /* nearest-level sampling: the level and filter of the whole run when both ends agree */
      GLuint rl0 = 0, rf = 0, el0 = 0, ef = 0;
      GLint rl1 = -1, el1 = -1;
      GLboolean rlin = GL_FALSE, elin = GL_FALSE, run_sel = GL_FALSE;

      if (!info->mip_linear) {
         fasttex_select(info, lambda, &rl0, &rl1, &rf, &rlin);
         fasttex_select(info, lambda + (GLint) (n - 1) * dlambda, &el0, &el1, &ef, &elin);
         run_sel = rl0 == el0 && rlin == elin;
      }

      for (k = 0; k < n; k++, i++) {
         GLuint tex[4], l0, f = 0;
         GLint l1;
         GLboolean linear;

         /* failed the early depth test: no texel work */
         if (mask && !mask[i]) {
            if (fog) {
               fogf += dfog;
               fr_rb += dfr_rb;
               fr_g += dfr_g;
            }
            goto next;
         }
         if (run_sel) {
            l0 = rl0;
            l1 = -1;
            linear = rlin;
         } else {
            fasttex_select(info, lambda, &l0, &l1, &f, &linear);
         }
#ifdef FASTTEX_VIS
         if (vis) {
            union { GLuint u; fasttex_v4qi v; } c;
            fasttex_v4qi tv = fasttex_vis_sample(info, l0, linear, s, t);

            if (l1 >= 0 && f)
               tv = fasttex_vis_lerp(tv, fasttex_vis_sample(info, l1, linear, s, t), f);
            if (info->envmode == GL_MODULATE) {
               c.u = FixedToChan(red) << 24 | FixedToChan(green) << 16 |
                     FixedToChan(blue) << 8 | FixedToChan(alpha);
               tv = __builtin_vis_fpack16(__builtin_vis_fmul8x16(tv,
                                          __builtin_vis_fexpand(c.v)));
            }
            if (fog) {
               c.u = fogc[0] << 24 | fogc[1] << 16 | fogc[2] << 8;
               tv = fasttex_vis_lerp(c.v, tv, CLAMP(fogf, 0, 256));
               fogf += dfog;
               fr_rb += dfr_rb;
               fr_g += dfr_g;
            }
            *(fasttex_v4qi *) dest = tv;
            /* RGB textures: the fragment alpha */
            if (!info->has_alpha)
               ((GLubyte *) dest)[3] = FixedToChan(alpha);
            *dest &= keep;
            goto next;
         }
#endif
         {
            GLuint p[2];

            fasttex_sample2(info, comps, l0, linear, s, t, p);
            if (l1 >= 0 && f) {
               GLuint q[2];

               fasttex_sample2(info, comps, l1, linear, s, t, q);
               p[0] = fasttex_lerp2(p[0], q[0], f);
               p[1] = fasttex_lerp2(p[1], q[1], f);
            }
            tex[0] = FT_LO(p[0]);
            tex[2] = FT_HI(p[0]);
            tex[1] = FT_LO(p[1]);
            tex[3] = FT_HI(p[1]);
         }
         {
            GLuint o[4];

            fasttex_env4(info, envmode, FixedToChan(red), FixedToChan(green), FixedToChan(blue),
                         FixedToChan(alpha), tex, o);
            if (fog) {
               /* R | B in one lane word, G alone */
               const GLuint ff = CLAMP(fogf, 0, 256);
               const GLuint rb = ((o[0] | o[2] << 16) * ff +
                                  (fog_lin ? (GLuint) fr_rb : fogrb * (256 - ff))) >> 8;

               o[1] = (o[1] * ff + (fog_lin ? (GLuint) fr_g : fogc[1] * (256 - ff))) >> 8;
               o[0] = rb & 0xff;
               o[2] = (rb >> 16) & 0xff;
               fogf += dfog;
               fr_rb += dfr_rb;
               fr_g += dfr_g;
            }
            if (info->blend && fbdst)
               fasttex_blend(info->blend, *dest, xbgr, o);
            *dest = fasttex_pack(o[0], o[1], o[2], o[3], xbgr) & keep;
         }
      next:
         red += dred;
         green += dgreen;
         blue += dblue;
         alpha += dalpha;
         s += ds;
         t += dt;
         lambda += dlambda;
         dest++;
      }
   }
   span->red = red;
   span->green = green;
   span->blue = blue;
   span->alpha = alpha;
}

/*
 * The fragment operations of _swrast_write_rgba_span for the state
 * fasttex_store_usable admits, in two parts: before texturing the window /
 * scissor clip and the depth test with its write (no fragment operation
 * after it depends on the colour), the pass mask in span->array->mask (Z24
 * compared as the buffer word >> 8 as swrast's unpack does); the texture loop
 * stores the passing pixels.  Returns whether any pixel passes.
 */
static GLboolean
fasttex_early_z(struct gl_context *ctx, SWspan *span)
{
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   GLubyte *mask = span->array->mask;
   const GLint x = span->x, n = span->end;
   const GLint i0 = MAX2(fb->_Xmin - x, 0), i1 = MIN2(fb->_Xmax - x, n);
   GLuint z = span->z, any = 0;
   GLint i;

   if (span->y < fb->_Ymin || span->y >= fb->_Ymax || i0 >= i1)
      return GL_FALSE;
   /* outside the clip, usually empty: no call */
   if (i0)
      memset(mask, 0, i0);
   if (n > i1)
      memset(mask + i1, 0, n - i1);
   if (!ctx->Depth.Test) {
      memset(mask + i0, 1, i1 - i0);
      return GL_TRUE;
   }
   {
      struct gl_renderbuffer *drb = fb->Attachment[BUFFER_DEPTH].Renderbuffer;
      const GLboolean z24 = drb->Format == MESA_FORMAT_X8_UINT_Z24_UNORM;
      const GLuint shift = z24 ? 8 : 0;
      const GLboolean zw = ctx->Depth.Mask;
      const GLenum func = ctx->Depth.Func;
      GLuint *zrow = (GLuint *) _swrast_pixel_address(drb, x, span->y);

      z += i0 * span->zStep;
      for (i = i0; i < i1; i++, z += span->zStep) {
         const GLuint w = zrow[i], zb = w >> shift;
         GLboolean pass;

         switch (func) {
         case GL_LESS: pass = z < zb; break;
         case GL_LEQUAL: pass = z <= zb; break;
         case GL_GREATER: pass = z > zb; break;
         case GL_GEQUAL: pass = z >= zb; break;
         case GL_EQUAL: pass = z == zb; break;
         case GL_NOTEQUAL: pass = z != zb; break;
         case GL_ALWAYS: pass = GL_TRUE; break;
         default: pass = GL_FALSE; break;
         }
         mask[i] = pass;
         if (!pass)
            continue;
         if (zw)
            zrow[i] = z24 ? (z << 8) | (w & 0xff) : z;
         any = 1;
      }
   }
   return any;
}

/* Whether the direct store can stand for _swrast_write_rgba_span */
static GLboolean
fasttex_store_usable(struct gl_context *ctx)
{
   const SWcontext *swrast = SWRAST_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct gl_renderbuffer *crb;

   if (swrast->_RasterMask & ~(DEPTH_BIT | FOG_BIT | CLIP_BIT | TEXTURE_BIT | BLEND_BIT) ||
       ctx->Polygon.StippleFlag || ctx->Depth.BoundsTest || ctx->Query.CurrentOcclusionObject ||
       (ctx->Transform.DepthClampNear && ctx->Transform.DepthClampFar) ||
       _mesa_stencil_is_enabled(ctx) || ctx->Color.AlphaEnabled ||
       ctx->Color.ColorLogicOpEnabled || fasttex_blend_mode(ctx) == FASTTEX_BLEND_OTHER ||
       _mesa_is_multisample_enabled(ctx) || ctx->Polygon.SmoothFlag ||
       fb->_NumColorDrawBuffers != 1 || !(crb = fb->_ColorDrawBuffers[0]) ||
       GET_COLORMASK(ctx->Color.ColorMask, 0) != 0xf ||
       !swrast_renderbuffer(crb)->Map ||
       (crb->Format != FASTTEX_FORMAT_RGBX && crb->Format != FASTTEX_FORMAT_RGBA &&
        crb->Format != FASTTEX_FORMAT_XBGR))
      return GL_FALSE;
   if (ctx->Depth.Test) {
      struct gl_renderbuffer *drb = fb->Attachment[BUFFER_DEPTH].Renderbuffer;

      if (!drb || !swrast_renderbuffer(drb)->Map || fb->Visual.depthBits <= 16 ||
          (drb->Format != MESA_FORMAT_X8_UINT_Z24_UNORM &&
           !(drb->Format == MESA_FORMAT_Z_UNORM32 && fb->Visual.depthBits == 32)))
         return GL_FALSE;
   }
   return GL_TRUE;
}

static void
fasttex_span(struct gl_context *ctx, SWspan *span, const struct fasttex_info *info)
{
   SWcontext *swrast = SWRAST_CONTEXT(ctx);
   const GLuint texEnableSave = ctx->Texture._EnabledCoordUnits;
   const GLboolean fogSave = swrast->_FogEnabled;
   const GLboolean fog = fogSave;
   const GLboolean pixel_fog = swrast->_PreferPixelFog;
   const GLuint *fogc = info->fogc;
   const GLubyte *mask = NULL;
   GLuint *fbdst = NULL, keep = ~0u;
   GLboolean xbgr = GL_FALSE;

   if (info->store) {
      struct gl_renderbuffer *crb = ctx->DrawBuffer->_ColorDrawBuffers[0];

      if (!fasttex_early_z(ctx, span))
         return;
      mask = span->array->mask;
      /* pixel 0 of the span; only passing pixels (inside the clip) are stored */
      fbdst = (GLuint *) _swrast_pixel_address(crb, 0, span->y) + span->x;
      /* RGBX / XBGR: the X byte as swrast's pack writes it */
      xbgr = crb->Format == FASTTEX_FORMAT_XBGR;
      if (crb->Format == FASTTEX_FORMAT_RGBX)
#if UTIL_ARCH_LITTLE_ENDIAN
         keep = 0x00ffffff;
#else
         keep = 0xffffff00;
#endif
      else if (xbgr)
#if UTIL_ARCH_LITTLE_ENDIAN
         keep = 0xffffff00;
#else
         keep = 0x00ffffff;
#endif
   }

#ifdef FASTTEX_VIS
   if (info->comps == 4 && info->base != GL_ALPHA && !xbgr && !info->blend &&
       (info->envmode == GL_MODULATE || info->envmode == GL_REPLACE)) {
      __builtin_vis_write_gsr(3 << 3);
      fasttex_span_comps(ctx, span, info, 4, GL_TRUE, fog, pixel_fog, fogc, mask, fbdst, keep, xbgr);
   } else
#endif
   if (info->comps == 1)
      fasttex_span_comps(ctx, span, info, 1, GL_FALSE, fog, pixel_fog, fogc, mask, fbdst, keep, xbgr);
   else if (info->comps == 2)
      fasttex_span_comps(ctx, span, info, 2, GL_FALSE, fog, pixel_fog, fogc, mask, fbdst, keep, xbgr);
   else if (info->comps == 3)
      fasttex_span_comps(ctx, span, info, 3, GL_FALSE, fog, pixel_fog, fogc, mask, fbdst, keep, xbgr);
   else
      fasttex_span_comps(ctx, span, info, 4, GL_FALSE, fog, pixel_fog, fogc, mask, fbdst, keep, xbgr);

   if (info->store)
      return;
   /* texture and fog are applied already */
   ctx->Texture._EnabledCoordUnits = 0;
   swrast->_FogEnabled = GL_FALSE;
   _swrast_write_rgba_span(ctx, span);
   swrast->_FogEnabled = fogSave;
   ctx->Texture._EnabledCoordUnits = texEnableSave;
}

/*
 * *_MIPMAP_LINEAR samples the nearest level as *_MIPMAP_NEAREST does, half
 * the texel work (speed over exact filtering on the slow CPUs swrast serves,
 * IMPACT SI teapot 2.31 -> 2.75 fps); MESA_FASTTEX_TRILINEAR=1 blends the
 * two levels
 */
static GLboolean
fasttex_exact_trilinear(void)
{
   static int exact = -1;

   if (exact < 0)
      exact = env_var_as_boolean("MESA_FASTTEX_TRILINEAR", false);
   return exact;
}

/* texel layout and environment rules of the base image */
static void
fasttex_layout(const struct gl_texture_image *img, struct fasttex_info *info)
{
   const GLenum b = img->_BaseFormat;

   switch (img->TexFormat) {
   case MESA_FORMAT_RGB_UNORM8:
      info->comps = 3;
      break;
   case MESA_FORMAT_LA_UNORM8:
      info->comps = 2;
      break;
   case MESA_FORMAT_L_UNORM8:
      info->comps = 1;
      info->one = GL_LUMINANCE;
      break;
   case MESA_FORMAT_I_UNORM8:
      info->comps = 1;
      info->one = GL_INTENSITY;
      break;
   case MESA_FORMAT_A_UNORM8:
      info->comps = 1;
      info->one = GL_ALPHA;
      break;
   default:
      info->comps = 4;
      break;
   }
   info->base = b;
   info->has_alpha = b == GL_RGBA || b == GL_LUMINANCE_ALPHA || b == GL_INTENSITY || b == GL_ALPHA;
}

/* Whether fast_texture_triangle can draw with the current state */
static GLboolean
fasttex_usable(struct gl_context *ctx)
{
   const struct gl_texture_object *obj = ctx->Texture.Unit[0]._Current;
   const struct gl_sampler_object *samp;
   const struct gl_texture_image *img;
   GLenum env = ctx->Texture.FixedFuncUnit[0].EnvMode;

   if (ctx->Texture._EnabledCoordUnits != 0x1 ||
       ctx->Texture._MaxEnabledTexImageUnit != 0 ||
       _swrast_use_fragment_program(ctx) ||
       _mesa_ati_fragment_shader_enabled(ctx) ||
       ctx->Light.Model.ColorControl != GL_SINGLE_COLOR ||
       _mesa_need_secondary_color(ctx) ||
       !obj || obj->Target != GL_TEXTURE_2D ||
       obj->Attrib._Swizzle != SWIZZLE_NOOP)
      return GL_FALSE;
   if (env != GL_REPLACE && env != GL_MODULATE && env != GL_DECAL &&
       env != GL_ADD && env != GL_BLEND)
      return GL_FALSE;

   samp = ctx->Texture.Unit[0].Sampler ? ctx->Texture.Unit[0].Sampler : &obj->Sampler;
   if ((samp->Attrib.WrapS != GL_REPEAT && samp->Attrib.WrapS != GL_CLAMP_TO_EDGE) ||
       (samp->Attrib.WrapT != GL_REPEAT && samp->Attrib.WrapT != GL_CLAMP_TO_EDGE) ||
       (samp->Attrib.MagFilter != GL_NEAREST && samp->Attrib.MagFilter != GL_LINEAR))
      return GL_FALSE;

   img = _mesa_base_tex_image(obj);
   if (!img || img->Border || !util_is_power_of_two_nonzero(img->Width) ||
       !util_is_power_of_two_nonzero(img->Height) ||
       !swrast_texture_image_const(img)->ImageSlices)
      return GL_FALSE;
   /* texel layouts and the base formats they can hold */
   switch (img->TexFormat) {
   case MESA_FORMAT_RGB_UNORM8:
   case FASTTEX_FORMAT_RGBX:
      return img->_BaseFormat == GL_RGB || img->_BaseFormat == GL_LUMINANCE;
   case MESA_FORMAT_RGBA_UNORM8:
      return img->_BaseFormat == GL_RGBA || img->_BaseFormat == GL_RGB ||
             img->_BaseFormat == GL_LUMINANCE || img->_BaseFormat == GL_LUMINANCE_ALPHA ||
             img->_BaseFormat == GL_INTENSITY || img->_BaseFormat == GL_ALPHA;
   case MESA_FORMAT_L_UNORM8:
      return img->_BaseFormat == GL_LUMINANCE;
   case MESA_FORMAT_LA_UNORM8:
      return img->_BaseFormat == GL_LUMINANCE_ALPHA;
   case MESA_FORMAT_I_UNORM8:
      return img->_BaseFormat == GL_INTENSITY;
   case MESA_FORMAT_A_UNORM8:
      return img->_BaseFormat == GL_ALPHA;
   default:
      return GL_FALSE;
   }
}

#define NAME fast_texture_triangle
#define INTERP_Z 1
#define INTERP_RGB 1
#define INTERP_ALPHA 1
#define INTERP_ATTRIBS 1

#define SETUP_CODE							\
   struct fasttex_info info;						\
   const struct gl_texture_unit *texUnit = &ctx->Texture.Unit[0];	\
   const struct gl_fixedfunc_texture_unit *ffUnit =			\
      &ctx->Texture.FixedFuncUnit[0];					\
   const struct gl_texture_object *obj = texUnit->_Current;		\
   const struct gl_sampler_object *samp = texUnit->Sampler ?		\
      texUnit->Sampler : &obj->Sampler;					\
   const GLenum minf = samp->Attrib.MinFilter;				\
   const GLint base = obj->Attrib.BaseLevel;				\
   GLint lv;								\
   fasttex_layout(_mesa_base_tex_image(obj), &info);			\
   info.envmode = ffUnit->EnvMode;					\
   info.repeat_s = samp->Attrib.WrapS == GL_REPEAT;			\
   info.repeat_t = samp->Attrib.WrapT == GL_REPEAT;			\
   info.mag_linear = samp->Attrib.MagFilter == GL_LINEAR;		\
   info.min_linear = minf == GL_LINEAR ||				\
                     minf == GL_LINEAR_MIPMAP_NEAREST ||		\
                     minf == GL_LINEAR_MIPMAP_LINEAR;			\
   info.mipmap = minf != GL_NEAREST && minf != GL_LINEAR;		\
   info.mip_linear = (minf == GL_NEAREST_MIPMAP_LINEAR ||		\
                      minf == GL_LINEAR_MIPMAP_LINEAR) &&		\
                     fasttex_exact_trilinear();				\
   /* GL 1.2 3.8.8: c = 0.5 for LINEAR magnification of NEAREST_MIPMAP */\
   info.mag_thresh = (info.mag_linear &&				\
                      (minf == GL_NEAREST_MIPMAP_NEAREST ||		\
                       minf == GL_NEAREST_MIPMAP_LINEAR)) ? 0.5f : 0.0f;\
   info.mag_thresh_fix = (GLint) (info.mag_thresh * 256.0f);		\
   info.lod_bias = texUnit->LodBias + samp->Attrib.LodBias;		\
   info.min_lod = samp->Attrib.MinLod;					\
   info.max_lod = info.mipmap ? MIN2(samp->Attrib.MaxLod,		\
                                     (GLfloat) (obj->_MaxLevel - base)) \
                              : samp->Attrib.MaxLod;			\
   info.nlevels = info.mipmap ? obj->_MaxLevel - base + 1 : 1;		\
   UNCLAMPED_FLOAT_TO_UBYTE(info.env[0], ffUnit->EnvColor[0]);		\
   UNCLAMPED_FLOAT_TO_UBYTE(info.env[1], ffUnit->EnvColor[1]);		\
   UNCLAMPED_FLOAT_TO_UBYTE(info.env[2], ffUnit->EnvColor[2]);		\
   UNCLAMPED_FLOAT_TO_UBYTE(info.env[3], ffUnit->EnvColor[3]);		\
   for (lv = 0; lv < info.nlevels; lv++) {				\
      const struct gl_texture_image *li = obj->Image[0][base + lv];	\
      const struct swrast_texture_image *swi =				\
         swrast_texture_image_const(li);				\
      if (!li || !swi->ImageSlices || li->TexFormat !=			\
          _mesa_base_tex_image(obj)->TexFormat) {			\
         info.nlevels = MAX2(lv, 1);					\
         break;								\
      }									\
      info.level[lv].data = swi->ImageSlices[0];			\
      info.level[lv].rowstride = swi->RowStride;			\
      info.level[lv].rowshift = util_is_power_of_two_nonzero(swi->RowStride) ? \
         (GLint) util_logbase2(swi->RowStride) : -1;			\
      info.level[lv].wmask = li->Width - 1;				\
      info.level[lv].hmask = li->Height - 1;				\
      info.level[lv].width = (GLfloat) li->Width;			\
      info.level[lv].height = (GLfloat) li->Height;			\
   }									\
   if (info.max_lod > (GLfloat) (info.nlevels - 1) && info.mipmap)	\
      info.max_lod = (GLfloat) (info.nlevels - 1);			\
   info.store = fasttex_store_usable(ctx);					\
   info.fogc[0] = (GLuint) (CLAMP(ctx->Fog.Color[0], 0.0f, 1.0f) * 255.0f);	\
   info.fogc[1] = (GLuint) (CLAMP(ctx->Fog.Color[1], 0.0f, 1.0f) * 255.0f);	\
   info.fogc[2] = (GLuint) (CLAMP(ctx->Fog.Color[2], 0.0f, 1.0f) * 255.0f);	\
   info.blend = fasttex_blend_mode(ctx);

#define RENDER_SPAN( span )			\
   span.interpMask &= ~SPAN_RGBA;		\
   span.arrayMask |= SPAN_RGBA;			\
   fasttex_span(ctx, &span, &info);

#include "s_tritemp.h"

#endif /*CHAN_TYPE != GL_FLOAT*/



/*
 * Render an RGBA triangle with arbitrary attributes.
 */
#define NAME general_triangle
#define INTERP_Z 1
#define INTERP_RGB 1
#define INTERP_ALPHA 1
#define INTERP_ATTRIBS 1
#define RENDER_SPAN( span )   _swrast_write_rgba_span(ctx, &span);
#include "s_tritemp.h"




/*
 * Special tri function for occlusion testing
 */
#define NAME occlusion_zless_16_triangle
#define INTERP_Z 1
#define SETUP_CODE							\
   struct gl_renderbuffer *rb =                                         \
      ctx->DrawBuffer->Attachment[BUFFER_DEPTH].Renderbuffer;           \
   struct gl_query_object *q = ctx->Query.CurrentOcclusionObject;	\
   assert(ctx->Depth.Test);						\
   assert(!ctx->Depth.Mask);						\
   assert(ctx->Depth.Func == GL_LESS);					\
   assert(rb->Format == MESA_FORMAT_Z_UNORM16);                               \
   if (!q) {								\
      return;								\
   }
#define RENDER_SPAN( span )						\
   {                                                                    \
      GLuint i;								\
      const GLushort *zRow = (const GLushort *)				\
         _swrast_pixel_address(rb, span.x, span.y);                     \
      for (i = 0; i < span.end; i++) {					\
         GLuint z = FixedToDepth(span.z);				\
         if (z < zRow[i]) {						\
            q->Result++;						\
         }								\
         span.z += span.zStep;						\
      }									\
   }
#include "s_tritemp.h"



static void
nodraw_triangle( struct gl_context *ctx,
                 const SWvertex *v0,
                 const SWvertex *v1,
                 const SWvertex *v2 )
{
   (void) (ctx && v0 && v1 && v2);
}


/*
 * This is used when separate specular color is enabled, but not
 * texturing.  We add the specular color to the primary color,
 * draw the triangle, then restore the original primary color.
 * Inefficient, but seldom needed.
 */
void
_swrast_add_spec_terms_triangle(struct gl_context *ctx, const SWvertex *v0,
                                const SWvertex *v1, const SWvertex *v2)
{
   SWvertex *ncv0 = (SWvertex *)v0; /* drop const qualifier */
   SWvertex *ncv1 = (SWvertex *)v1;
   SWvertex *ncv2 = (SWvertex *)v2;
   GLfloat rSum, gSum, bSum;
   GLchan cSave[3][4];

   /* save original colors */
   COPY_CHAN4( cSave[0], ncv0->color );
   COPY_CHAN4( cSave[1], ncv1->color );
   COPY_CHAN4( cSave[2], ncv2->color );
   /* sum v0 */
   rSum = CHAN_TO_FLOAT(ncv0->color[0]) + ncv0->attrib[VARYING_SLOT_COL1][0];
   gSum = CHAN_TO_FLOAT(ncv0->color[1]) + ncv0->attrib[VARYING_SLOT_COL1][1];
   bSum = CHAN_TO_FLOAT(ncv0->color[2]) + ncv0->attrib[VARYING_SLOT_COL1][2];
   UNCLAMPED_FLOAT_TO_CHAN(ncv0->color[0], rSum);
   UNCLAMPED_FLOAT_TO_CHAN(ncv0->color[1], gSum);
   UNCLAMPED_FLOAT_TO_CHAN(ncv0->color[2], bSum);
   /* sum v1 */
   rSum = CHAN_TO_FLOAT(ncv1->color[0]) + ncv1->attrib[VARYING_SLOT_COL1][0];
   gSum = CHAN_TO_FLOAT(ncv1->color[1]) + ncv1->attrib[VARYING_SLOT_COL1][1];
   bSum = CHAN_TO_FLOAT(ncv1->color[2]) + ncv1->attrib[VARYING_SLOT_COL1][2];
   UNCLAMPED_FLOAT_TO_CHAN(ncv1->color[0], rSum);
   UNCLAMPED_FLOAT_TO_CHAN(ncv1->color[1], gSum);
   UNCLAMPED_FLOAT_TO_CHAN(ncv1->color[2], bSum);
   /* sum v2 */
   rSum = CHAN_TO_FLOAT(ncv2->color[0]) + ncv2->attrib[VARYING_SLOT_COL1][0];
   gSum = CHAN_TO_FLOAT(ncv2->color[1]) + ncv2->attrib[VARYING_SLOT_COL1][1];
   bSum = CHAN_TO_FLOAT(ncv2->color[2]) + ncv2->attrib[VARYING_SLOT_COL1][2];
   UNCLAMPED_FLOAT_TO_CHAN(ncv2->color[0], rSum);
   UNCLAMPED_FLOAT_TO_CHAN(ncv2->color[1], gSum);
   UNCLAMPED_FLOAT_TO_CHAN(ncv2->color[2], bSum);
   /* draw */
   SWRAST_CONTEXT(ctx)->SpecTriangle( ctx, ncv0, ncv1, ncv2 );
   /* restore original colors */
   COPY_CHAN4( ncv0->color, cSave[0] );
   COPY_CHAN4( ncv1->color, cSave[1] );
   COPY_CHAN4( ncv2->color, cSave[2] );
}



#ifdef DEBUG

/* record the current triangle function name */
const char *_mesa_triFuncName = NULL;

#define USE(triFunc)				\
do {						\
    _mesa_triFuncName = #triFunc;		\
    /*printf("%s\n", _mesa_triFuncName);*/	\
    swrast->Triangle = triFunc;			\
} while (0)

#else

#define USE(triFunc)  swrast->Triangle = triFunc;

#endif




/*
 * Determine which triangle rendering function to use given the current
 * rendering context.
 *
 * Please update the summary flag _SWRAST_NEW_TRIANGLE if you add or
 * remove tests to this code.
 */
void
_swrast_choose_triangle( struct gl_context *ctx )
{
   SWcontext *swrast = SWRAST_CONTEXT(ctx);

   if (ctx->Polygon.CullFlag &&
       ctx->Polygon.CullFaceMode == GL_FRONT_AND_BACK) {
      USE(nodraw_triangle);
      return;
   }

   if (ctx->RenderMode==GL_RENDER) {
      struct gl_renderbuffer *depthRb =
         ctx->DrawBuffer->Attachment[BUFFER_DEPTH].Renderbuffer;

      if (ctx->Polygon.SmoothFlag) {
         _swrast_set_aa_triangle_function(ctx);
         assert(swrast->Triangle);
         return;
      }

      /* special case for occlusion testing */
      if (ctx->Query.CurrentOcclusionObject &&
          ctx->Depth.Test &&
          ctx->Depth.Mask == GL_FALSE &&
          ctx->Depth.Func == GL_LESS &&
          !_mesa_stencil_is_enabled(ctx) &&
          depthRb &&
          depthRb->Format == MESA_FORMAT_Z_UNORM16) {
         if (GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 0) == 0 &&
	     GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 1) == 0 &&
	     GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 2) == 0 &&
	     GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 3) == 0) {
            USE(occlusion_zless_16_triangle);
            return;
         }
      }

      /*
       * XXX should examine swrast->_ActiveAttribMask to determine what
       * needs to be interpolated.
       */
      if (ctx->Texture._EnabledCoordUnits ||
	  _swrast_use_fragment_program(ctx) ||
          _mesa_ati_fragment_shader_enabled(ctx) ||
          _mesa_need_secondary_color(ctx) ||
          swrast->_FogEnabled) {
         /* Ugh, we do a _lot_ of tests to pick the best textured tri func */
         const struct gl_texture_object *texObj2D;
         const struct gl_sampler_object *samp;
         const struct gl_texture_image *texImg;
         const struct swrast_texture_image *swImg;
         GLenum minFilter, magFilter, envMode;
         mesa_format format;
         texObj2D = ctx->Texture.Unit[0].CurrentTex[TEXTURE_2D_INDEX];
         if (ctx->Texture.Unit[0].Sampler)
            samp = ctx->Texture.Unit[0].Sampler;
         else if (texObj2D)
            samp = &texObj2D->Sampler;
         else
            samp = NULL;

         texImg = texObj2D ? _mesa_base_tex_image(texObj2D) : NULL;
         swImg = swrast_texture_image_const(texImg);

         format = texImg ? texImg->TexFormat : MESA_FORMAT_NONE;
         minFilter = texObj2D ? samp->Attrib.MinFilter : GL_NONE;
         magFilter = texObj2D ? samp->Attrib.MagFilter : GL_NONE;
         envMode = ctx->Texture.FixedFuncUnit[0].EnvMode;

#if CHAN_TYPE != GL_FLOAT
         /* 8 bit RGB/RGBA 2D textures, also mipmapped and fogged */
         if (fasttex_usable(ctx)) {
            USE(fast_texture_triangle);
            return;
         }
#endif

         /* First see if we can use an optimized 2-D texture function */
         if (ctx->Texture._EnabledCoordUnits == 0x1
             && !_swrast_use_fragment_program(ctx)
             && !_mesa_ati_fragment_shader_enabled(ctx)
             && ctx->Texture._MaxEnabledTexImageUnit == 0
             && ctx->Texture.Unit[0]._Current->Target == GL_TEXTURE_2D
             && samp->Attrib.WrapS == GL_REPEAT
             && samp->Attrib.WrapT == GL_REPEAT
             && texObj2D->Attrib._Swizzle == SWIZZLE_NOOP
             && swImg->_IsPowerOfTwo
             && texImg->Border == 0
             && (_mesa_format_row_stride(format, texImg->Width) ==
                 swImg->RowStride)
             && (format == MESA_FORMAT_BGR_UNORM8 || format == MESA_FORMAT_A8B8G8R8_UNORM)
             && minFilter == magFilter
             && ctx->Light.Model.ColorControl == GL_SINGLE_COLOR
             && !swrast->_FogEnabled
             && ctx->Texture.FixedFuncUnit[0].EnvMode != GL_COMBINE_EXT
             && ctx->Texture.FixedFuncUnit[0].EnvMode != GL_COMBINE4_NV) {
	    if (ctx->Hint.PerspectiveCorrection==GL_FASTEST) {
	       if (minFilter == GL_NEAREST
		   && format == MESA_FORMAT_BGR_UNORM8
		   && (envMode == GL_REPLACE || envMode == GL_DECAL)
		   && ((swrast->_RasterMask == (DEPTH_BIT | TEXTURE_BIT)
			&& ctx->Depth.Func == GL_LESS
			&& ctx->Depth.Mask == GL_TRUE)
		       || swrast->_RasterMask == TEXTURE_BIT)
		   && ctx->Polygon.StippleFlag == GL_FALSE
                   && ctx->DrawBuffer->Visual.depthBits <= 16) {
		  if (swrast->_RasterMask == (DEPTH_BIT | TEXTURE_BIT)) {
		     USE(simple_z_textured_triangle);
		  }
		  else {
		     USE(simple_textured_triangle);
		  }
	       }
	       else {
#if CHAN_BITS != 8
                  USE(general_triangle);
#else
                  if (format == MESA_FORMAT_A8B8G8R8_UNORM && !UTIL_ARCH_LITTLE_ENDIAN) {
                     /* We only handle RGBA8888 correctly on little endian
                      * in the optimized code above.
                      */
                     USE(general_triangle);
                  }
                  else {
                     USE(affine_textured_triangle);
                 }
#endif
	       }
	    }
	    else {
#if CHAN_BITS != 8
               USE(general_triangle);
#else
               /* the texel macros read RGBA8888 in little endian order */
               if (format == MESA_FORMAT_A8B8G8R8_UNORM && !UTIL_ARCH_LITTLE_ENDIAN) {
                  USE(general_triangle);
               }
               else {
                  USE(persp_textured_triangle);
               }
#endif
	    }
	 }
         else {
            /* general case textured triangles */
            USE(general_triangle);
         }
      }
      else {
         assert(!swrast->_FogEnabled);
         assert(!_mesa_need_secondary_color(ctx));
	 if (ctx->Light.ShadeModel==GL_SMOOTH) {
	    /* smooth shaded, no texturing, stippled or some raster ops */
#if CHAN_BITS != 8
               USE(general_triangle);
#else
               USE(smooth_rgba_triangle);
#endif
	 }
	 else {
	    /* flat shaded, no texturing, stippled or some raster ops */
#if CHAN_BITS != 8
            USE(general_triangle);
#else
            USE(flat_rgba_triangle);
#endif
	 }
      }
   }
   else if (ctx->RenderMode==GL_FEEDBACK) {
      USE(_swrast_feedback_triangle);
   }
   else {
      /* GL_SELECT mode */
      USE(_swrast_select_triangle);
   }
}
