/*
 * Copyright 2000-2001 VA Linux Systems, Inc.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * (c) Copyright IBM Corporation 2002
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
 * VA LINUX SYSTEMS, IBM AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
 * USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors:
 *    Ian Romanick <idr@us.ibm.com>
 *    Keith Whitwell <keithw@tungstengraphics.com>
 */

#include "main/context.h"
#include "main/enums.h"
#include "main/formats.h"
#include "main/macros.h"
#include "main/samplerobj.h"
#include "main/state.h"
#include "main/teximage.h"
#include "main/texobj.h"

#include "mgacontext.h"
#include "mgatex.h"
#include "mgaregs.h"
#include "mgatris.h"
#include "mgaioctl.h"

static GLuint
mgaTexFormat( mesa_format format )
{
   switch ( format ) {
   case MESA_FORMAT_B8G8R8A8_UNORM: return TMC_tformat_tw32;
   case MESA_FORMAT_B5G6R5_UNORM:   return TMC_tformat_tw16;
   case MESA_FORMAT_B4G4R4A4_UNORM: return TMC_tformat_tw12;
   case MESA_FORMAT_B5G5R5A1_UNORM: return TMC_tformat_tw15;
   case MESA_FORMAT_LA_UNORM8:      return TMC_tformat_tw8al;
   case MESA_FORMAT_I_UNORM8:       return TMC_tformat_tw8a;
   case MESA_FORMAT_YCBCR:          return TMC_tformat_tw422uyvy;
   case MESA_FORMAT_YCBCR_REV:      return TMC_tformat_tw422;
   default:                         return ~0;
   }
}

static GLboolean
mgaIsMipmapFilter( GLenum minf )
{
   return minf != GL_NEAREST && minf != GL_LINEAR;
}

/**
 * Compute the mipmap layout and the image dependent register state, and
 * bring the buffer object up to date.
 */
static GLboolean
mgaSetTexImages( mgaContextPtr mmesa,
		 struct gl_texture_object * tObj,
		 const struct gl_sampler_object *samp )
{
    mgaTextureObjectPtr t = mga_tex_obj( tObj );
    struct gl_texture_image *baseImage;
    GLint totalSize;
    GLint width, height;
    GLint i;
    GLint numLevels, firstLevel, lastLevel;
    GLint log2Width, log2Height;
    GLuint txformat;
    GLint ofs;
    GLboolean direct;

   /* No LOD clamp registers: the LOD range selects the levels, exact for
    * integer limits like the radeon driver does
    */
   firstLevel = tObj->Attrib.BaseLevel;
   lastLevel = firstLevel;
   if ( mgaIsMipmapFilter( samp->Attrib.MinFilter ) &&
	tObj->Target != GL_TEXTURE_RECTANGLE_NV ) {
      firstLevel += MAX2( (GLint) samp->Attrib.MinLod, 0 );
      firstLevel = MIN2( firstLevel, tObj->Attrib.MaxLevel );
      if ( !tObj->Image[0][ firstLevel ] )
	 firstLevel = tObj->Attrib.BaseLevel;
      lastLevel = tObj->Attrib.BaseLevel + (GLint) (samp->Attrib.MaxLod + 0.5f);
      lastLevel = MIN2( lastLevel, tObj->Attrib.MaxLevel );
      lastLevel = MIN2( lastLevel, firstLevel +
			tObj->Image[0][ firstLevel ]->MaxNumLevels - 1 );
      lastLevel = MAX2( lastLevel, firstLevel );
   }

   baseImage = tObj->Image[0][ firstLevel ];
   txformat = mgaTexFormat( baseImage->TexFormat );
   if ( txformat == ~0u )
      return GL_FALSE;

   /* Images stored in the buffer object need no upload */
   direct = mgaTreeValidate( mmesa, t, firstLevel, lastLevel );

   if (tObj->Target == GL_TEXTURE_RECTANGLE_NV) {
      log2Width = 0;
      log2Height = 0;
   } else {
      log2Width  = baseImage->WidthLog2;
      log2Height = baseImage->HeightLog2;
   }

   width = baseImage->Width;
   height = baseImage->Height;

   numLevels = MIN2( lastLevel - firstLevel + 1,
                     MGA_IS_G200(mmesa) ? G200_TEX_MAXLEVELS : G400_TEX_MAXLEVELS);


   totalSize = 0;
   for ( i = 0 ; i < numLevels ; i++ ) {
      const struct gl_texture_image * const texImage = 
	  tObj->Image[0][ i + firstLevel ];
      int size;

      if (texImage == NULL || texImage->TexFormat != baseImage->TexFormat)
	 break;

      size = _mesa_format_row_stride( texImage->TexFormat, texImage->Width ) *
	 texImage->Height;

      if ( direct && !mga_tex_image( (struct gl_texture_image *) texImage )->in_tree )
	 break;
      t->offsets[i] = direct ? t->tree_offsets[i + firstLevel] : totalSize;

      /* All mipmaps must be 32-byte aligned */
      totalSize += (size + 31) & ~31;

      /* Since G400 calculates the offsets in hardware
       * it can't handle more than one < 32 byte mipmap.
       *
       * Further testing has indicated that it can't
       * handle any < 32 byte mipmaps.
       */
      if (MGA_IS_G400( mmesa ) && size <= 32) {
         i++;
         break;
      }
   }

   /* save these values, a changed layout needs a new upload */
   numLevels = i;
   if ( t->firstLevel != firstLevel ||
	t->lastLevel != firstLevel + numLevels - 1 ||
	t->totalSize != (GLuint) totalSize )
      t->dirty = GL_TRUE;
   t->firstLevel = firstLevel;
   t->lastLevel = firstLevel + numLevels - 1;
   t->totalSize = totalSize;

   /* setup hardware register values */
   t->setup.texctl &= (TMC_tformat_MASK & TMC_tpitch_MASK 
		       & TMC_tpitchext_MASK);
   t->setup.texctl |= txformat;


   /* Set the texture width.  In order to support non-power of 2 textures and
    * textures larger than 1024 texels wide, "linear" pitch must be used.  For
    * the linear pitch, if the width is 2048, a value of zero is used.
    */

   t->setup.texctl |= TMC_tpitchlin_enable;
   t->setup.texctl |= MGA_FIELD( TMC_tpitchext, width & (2048 - 1) );


   /* G400 specifies the number of mip levels in a strange way.  Since there
    * are up to 11 levels, it requires 4 bits.  Three of the bits are at the
    * high end of TEXFILTER.  The other bit is in the middle.  Weird.
    */
   numLevels--;
   t->setup.texfilter &= TF_mapnb_MASK & TF_mapnbhigh_MASK & TF_reserved_MASK;
   t->setup.texfilter |= MGA_FIELD( TF_mapnb, numLevels & 0x7 );
   t->setup.texfilter |= MGA_FIELD( TF_mapnbhigh, (numLevels >> 3) & 0x1 );

   /* warp texture registers */
   ofs = MGA_IS_G200(mmesa) ? 28 : 11;

   t->setup.texwidth = (MGA_FIELD(TW_twmask, width - 1) |
			MGA_FIELD(TW_rfw, (10 - log2Width - 8) & 63 ) |
			MGA_FIELD(TW_tw, (log2Width + ofs ) | 0x40 ));

   t->setup.texheight = (MGA_FIELD(TH_thmask, height - 1) |
			 MGA_FIELD(TH_rfh, (10 - log2Height - 8) & 63 ) |
			 MGA_FIELD(TH_th, (log2Height + ofs ) | 0x40 ));

   /* Texture origins are relative to the buffer object, see reloc_mask */
   if ( MGA_IS_G200(mmesa) ) {
      const GLint last = t->lastLevel - t->firstLevel;

      /* Unused levels point at the last one, all five are relocated */
      t->setup.texorg  = t->offsets[0];
      t->setup.texorg1 = t->offsets[MIN2(1, last)];
      t->setup.texorg2 = t->offsets[MIN2(2, last)];
      t->setup.texorg3 = t->offsets[MIN2(3, last)];
      t->setup.texorg4 = t->offsets[MIN2(4, last)];
      t->reloc_mask = 0x1f;
   }
   else {
      /* texorg1 is the size of the base level */
      t->setup.texorg  = t->offsets[0] | TO_texorgoffsetsel;
      t->setup.texorg1 = mgaTexLevelBytes( baseImage->TexFormat,
					   baseImage->Width, baseImage->Height );
      t->setup.texorg2 = 0;
      t->setup.texorg3 = 0;
      t->setup.texorg4 = 0;
      t->reloc_mask = 0x1;
   }

   if ( direct ) {
      t->dirty = GL_FALSE;
      return GL_TRUE;
   }
   return mgaUploadTexImages( mmesa, t ) == 0;
}


/* ================================================================
 * Texture unit state management
 */

/* G200 combine argument: 1 texture, 2 fragment color, 0 not expressible */
static int mgaG200CombineArg( GLenum source, GLenum operand, GLenum want )
{
   if (operand != want)
      return 0;
   if (source == GL_TEXTURE || source == GL_TEXTURE0)
      return 1;
   if (source == GL_PRIMARY_COLOR || source == GL_PREVIOUS)
      return 2;
   return 0;
}

/* GL_COMBINE as the G200 modes: REPLACE or MODULATE of texture and fragment
 * color unscaled; MODULATE with RGB_SCALE 2 with doubled vertex colors.
 */
static GLboolean mgaG200Combine( struct gl_context *ctx,
                                 mgaTextureObjectPtr t, GLenum format )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   const struct gl_tex_env_combine_state *c =
      &ctx->Texture.FixedFuncUnit[0].Combine;
   const GLboolean tex_alpha = format == GL_RGBA ||
                               format == GL_LUMINANCE_ALPHA;
   int a0, a1;

   if (format != GL_RGB && format != GL_RGBA &&
       format != GL_LUMINANCE && format != GL_LUMINANCE_ALPHA)
      return GL_FALSE;
   if (c->ScaleShiftA)
      return GL_FALSE;

   a0 = mgaG200CombineArg(c->SourceRGB[0], c->OperandRGB[0], GL_SRC_COLOR);
   switch (c->ModeRGB) {
   case GL_REPLACE:
      if (!a0 || c->ScaleShiftRGB)
         return GL_FALSE;
      if (a0 == 2)
         t->setup.texctl2 |= TMC_idecal_enable;
      break;
   case GL_MODULATE:
      a1 = mgaG200CombineArg(c->SourceRGB[1], c->OperandRGB[1], GL_SRC_COLOR);
      if (a0 + a1 != 3 || a0 * a1 != 2)
         return GL_FALSE;
      if (c->ScaleShiftRGB == 1 && mmesa->combine_scale_approx)
         mmesa->color_scale2 = GL_TRUE;
      else if (c->ScaleShiftRGB)
         return GL_FALSE;
      t->setup.texctl |= TMC_tmodulate_enable;
      break;
   default:
      return GL_FALSE;
   }

   a0 = mgaG200CombineArg(c->SourceA[0], c->OperandA[0], GL_SRC_ALPHA);
   switch (c->ModeA) {
   case GL_REPLACE:
      if (a0 == 2)
         mmesa->hw.alpha_sel = AC_alphasel_diffused;
      else if (a0 == 1 && tex_alpha)
         mmesa->hw.alpha_sel = AC_alphasel_fromtex;
      else
         return GL_FALSE;
      break;
   case GL_MODULATE:
      a1 = mgaG200CombineArg(c->SourceA[1], c->OperandA[1], GL_SRC_ALPHA);
      if (a0 + a1 != 3 || a0 * a1 != 2)
         return GL_FALSE;
      mmesa->hw.alpha_sel = tex_alpha ? AC_alphasel_modulated
                                      : AC_alphasel_diffused;
      break;
   default:
      return GL_FALSE;
   }
   return GL_TRUE;
}

static void mgaUpdateTextureEnvG200( struct gl_context *ctx, GLuint unit )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   struct gl_texture_object *tObj = ctx->Texture.Unit[0]._Current;
   mgaTextureObjectPtr t = mga_tex_obj( tObj );
   GLenum format = tObj->Image[0][tObj->Attrib.BaseLevel]->_BaseFormat;

   if (tObj != ctx->Texture.Unit[0].CurrentTex[TEXTURE_2D_INDEX] &&
       tObj != ctx->Texture.Unit[0].CurrentTex[TEXTURE_RECT_INDEX])
      return;


   t->setup.texctl &= ~TMC_tmodulate_enable;
   t->setup.texctl2 &= ~(TMC_decalblend_enable |
                         TMC_idecal_enable |
                         TMC_decaldis_enable);

   switch (ctx->Texture.FixedFuncUnit[0].EnvMode) {
   case GL_REPLACE:
      if (format == GL_ALPHA)
         t->setup.texctl2 |= TMC_idecal_enable;

      if (format == GL_RGB || format == GL_LUMINANCE)
         mmesa->hw.alpha_sel = AC_alphasel_diffused;
      else
         mmesa->hw.alpha_sel = AC_alphasel_fromtex;
      break;

   case GL_MODULATE:
      t->setup.texctl |= TMC_tmodulate_enable;

      if (format == GL_ALPHA)
         t->setup.texctl2 |= (TMC_idecal_enable |
                              TMC_decaldis_enable);

      if (format == GL_RGB || format == GL_LUMINANCE)
         mmesa->hw.alpha_sel = AC_alphasel_diffused;
      else
         mmesa->hw.alpha_sel = AC_alphasel_modulated;
      break;

   case GL_DECAL:
      if (format == GL_RGB || format == GL_RGBA)
         t->setup.texctl2 |= TMC_decalblend_enable;
      else
         t->setup.texctl2 |= TMC_idecal_enable;

      mmesa->hw.alpha_sel = AC_alphasel_diffused;
      break;

   case GL_BLEND:
      if (format == GL_ALPHA) {
         t->setup.texctl2 |= TMC_idecal_enable;
         mmesa->hw.alpha_sel = AC_alphasel_modulated;
      } else {
         t->texenv_fallback = GL_TRUE;
      }
      break;

   case GL_COMBINE:
      if (!mgaG200Combine(ctx, t, format))
         t->texenv_fallback = GL_TRUE;
      break;

   default:
      /* GL_ADD needs the G400 combiners */
      t->texenv_fallback = GL_TRUE;
      break;
   }
}


#define MGA_REPLACE		0
#define MGA_MODULATE		1
#define MGA_DECAL		2
#define MGA_ADD			3
#define MGA_MAX_COMBFUNC	4

static const GLuint g400_color_combine[][MGA_MAX_COMBFUNC] =
{
   /* Unit 0:
    */
   {
      /* GL_REPLACE
       * Cv = Cs
       * Av = Af
       */
      (TD0_color_sel_arg1 |
       TD0_alpha_arg2_diffuse |
       TD0_alpha_sel_arg2),
      
      /* GL_MODULATE
       * Cv = Cf Cs
       * Av = Af
       */
      (TD0_color_arg2_diffuse |
       TD0_color_sel_mul |
       TD0_alpha_arg2_diffuse |
       TD0_alpha_sel_arg2),
      
      /* GL_DECAL
       * Cv = Cs
       * Av = Af
       */
      (TD0_color_sel_arg1 |
       TD0_alpha_arg2_diffuse |
       TD0_alpha_sel_arg2),
      
      /* GL_ADD
       * Cv = Cf + Cs
       * Av = Af
       */
      (TD0_color_arg2_diffuse |
       TD0_color_add_add |
       TD0_color_sel_add |
       TD0_alpha_arg2_diffuse |
       TD0_alpha_sel_arg2),
   },
   
   /* Unit 1:
    */
   {
      /* GL_REPLACE
       * Cv = Cs
       * Av = Ap
       */
      (TD0_color_sel_arg1 |
       TD0_alpha_arg2_prevstage |
       TD0_alpha_sel_arg2),
      
      /* GL_MODULATE
       * Cv = Cp Cs
       * Av = Ap
       */
      (TD0_color_arg2_prevstage |
       TD0_color_sel_mul |
       TD0_alpha_arg2_prevstage |
       TD0_alpha_sel_arg2),

      /* GL_DECAL
       * Cv = Cs
       * Av = Ap
       */
      (TD0_color_sel_arg1 |
       TD0_alpha_arg2_prevstage |
       TD0_alpha_sel_arg2),
      
      /* GL_ADD
       * Cv = Cp + Cs
       * Av = Ap
       */
      (TD0_color_arg2_prevstage |
       TD0_color_add_add |
       TD0_color_sel_add |
       TD0_alpha_arg2_prevstage |
       TD0_alpha_sel_arg2),
   },
};

static const GLuint g400_color_alpha_combine[][MGA_MAX_COMBFUNC] =
{
   /* Unit 0:
    */
   {
      /* GL_REPLACE
       * Cv = Cs
       * Av = As
       */
      (TD0_color_sel_arg1 |
       TD0_alpha_sel_arg1),
      
      /* GL_MODULATE
       * Cv = Cf Cs
       * Av = Af As
       */
      (TD0_color_arg2_diffuse |
       TD0_color_sel_mul |
       TD0_alpha_arg2_diffuse |
       TD0_alpha_sel_mul),
      
      /* GL_DECAL
       * tmp = Cf ( 1 - As )
       * Cv = tmp + Cs As
       * Av = Af
       */
      (TD0_color_arg2_diffuse |
       TD0_color_alpha_currtex |
       TD0_color_alpha1inv_enable |
       TD0_color_arg1mul_alpha1 |
       TD0_color_blend_enable |
       TD0_color_arg1add_mulout |
       TD0_color_arg2add_mulout |
       TD0_color_add_add |
       TD0_color_sel_add |
       TD0_alpha_arg2_diffuse |
       TD0_alpha_sel_arg2),

      /* GL_ADD
       * Cv = Cf + Cs
       * Av = Af As
       */
      (TD0_color_arg2_diffuse |
       TD0_color_add_add |
       TD0_color_sel_add |
       TD0_alpha_arg2_diffuse |
       TD0_alpha_sel_mul),
   },
   
   /* Unit 1:
    */
   {
      /* GL_REPLACE
       * Cv = Cs
       * Av = As
       */
      (TD0_color_sel_arg1 |
       TD0_alpha_sel_arg1),
      
      /* GL_MODULATE
       * Cv = Cp Cs
       * Av = Ap As
       */
      (TD0_color_arg2_prevstage |
       TD0_color_sel_mul |
       TD0_alpha_arg2_prevstage |
       TD0_alpha_sel_mul),

      /* GL_DECAL
       * tmp = Cp ( 1 - As )
       * Cv = tmp + Cs As
       * Av = Ap
       */
      (TD0_color_arg2_prevstage |
       TD0_color_alpha_currtex |
       TD0_color_alpha1inv_enable |
       TD0_color_arg1mul_alpha1 |
       TD0_color_blend_enable |
       TD0_color_arg1add_mulout |
       TD0_color_arg2add_mulout |
       TD0_color_add_add |
       TD0_color_sel_add |
       TD0_alpha_arg2_prevstage |
       TD0_alpha_sel_arg2),
      
      /* GL_ADD
       * Cv = Cp + Cs
       * Av = Ap As
       */
      (TD0_color_arg2_prevstage |
       TD0_color_add_add |
       TD0_color_sel_add |
       TD0_alpha_arg2_prevstage |
       TD0_alpha_sel_mul),
   },
};

static const GLuint g400_alpha_combine[][MGA_MAX_COMBFUNC] =
{
   /* Unit 0:
    */
   {
      /* GL_REPLACE
       * Cv = Cf
       * Av = As
       */
      (TD0_color_arg2_diffuse |
       TD0_color_sel_arg2 |
       TD0_alpha_sel_arg1),
      
      /* GL_MODULATE
       * Cv = Cf
       * Av = Af As
       */
      (TD0_color_arg2_diffuse |
       TD0_color_sel_arg2 |
       TD0_alpha_arg2_diffuse |
       TD0_alpha_sel_mul),

      /* GL_DECAL (undefined)
       * Cv = Cf
       * Av = Af
       */
      (TD0_color_arg2_diffuse |
       TD0_color_sel_arg2 |
       TD0_alpha_arg2_diffuse |
       TD0_alpha_sel_arg2),

      /* GL_ADD
       * Cv = Cf
       * Av = Af As
       */
      (TD0_color_arg2_diffuse |
       TD0_color_sel_arg2 |
       TD0_alpha_arg2_diffuse |
       TD0_alpha_sel_mul),
   },

   /* Unit 1:
    */
   {
      /* GL_REPLACE
       * Cv = Cp
       * Av = As
       */
      (TD0_color_arg2_prevstage |
       TD0_color_sel_arg2 |
       TD0_alpha_sel_arg1),
      
      /* GL_MODULATE
       * Cv = Cp
       * Av = Ap As
       */
      (TD0_color_arg2_prevstage |
       TD0_color_sel_arg2 |
       TD0_alpha_arg2_prevstage |
       TD0_alpha_sel_mul),

      /* GL_DECAL (undefined)
       * Cv = Cp
       * Av = Ap
       */
      (TD0_color_arg2_prevstage |
       TD0_color_sel_arg2 |
       TD0_alpha_arg2_prevstage |
       TD0_alpha_sel_arg2),

      /* GL_ADD
       * Cv = Cp
       * Av = Ap As
       */
      (TD0_color_arg2_prevstage |
       TD0_color_sel_arg2 |
       TD0_alpha_arg2_prevstage |
       TD0_alpha_sel_mul),
   },
};

static GLboolean mgaUpdateTextureEnvBlend( struct gl_context *ctx, int unit )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   const int source = mmesa->tmu_source[unit];
   const struct gl_texture_unit *texUnit = &ctx->Texture.Unit[source];
   const struct gl_texture_object *tObj = texUnit->_Current;
   GLuint *reg = ((GLuint *)&mmesa->setup.tdualstage0 + unit);
   GLenum format = tObj->Image[0][tObj->Attrib.BaseLevel]->_BaseFormat;

   *reg = 0;

   if (format == GL_ALPHA) {
      /* Cv = Cf */
      *reg |= (TD0_color_arg2_diffuse |
               TD0_color_sel_arg2);
      /* Av = Af As */
      *reg |= (TD0_alpha_arg2_diffuse |
               TD0_alpha_sel_mul);
      return GL_TRUE;
   }

   /* C1 = Cf ( 1 - Cs ) */
   *reg |= (TD0_color_arg1_inv_enable |
            TD0_color_arg2_diffuse |
            TD0_color_sel_mul);

   if (format == GL_RGB || format == GL_LUMINANCE) {
      /* A1 = Af */
      *reg |= (TD0_alpha_arg2_diffuse |
               TD0_alpha_sel_arg2);
   } else
   if (format == GL_RGBA || format == GL_LUMINANCE_ALPHA) {
      /* A1 = Af As */
      *reg |= (TD0_alpha_arg2_diffuse |
               TD0_alpha_sel_mul);
   } else
   if (format == GL_INTENSITY) {
      /* A1 = Af ( 1 - As ) */
      *reg |= (TD0_alpha_arg1_inv_enable |
               TD0_alpha_arg2_diffuse |
               TD0_alpha_sel_mul);
   }
   
   if (RGB_ZERO(mmesa->envcolor[source]) &&
       (format != GL_INTENSITY || ALPHA_ZERO(mmesa->envcolor[source])))
      return GL_TRUE; /* all done */

   if (ctx->Texture._EnabledCoordUnits == 0x03)
      return GL_FALSE; /* need both units */

   mmesa->force_dualtex = GL_TRUE;
   reg = &mmesa->setup.tdualstage1;
   *reg = 0;

   if (RGB_ZERO(mmesa->envcolor[source])) {
      /* Cv = C1 */
      *reg |= (TD0_color_arg2_prevstage |
               TD0_color_sel_arg2);
   } else
   if (RGB_ONE(mmesa->envcolor[source])) {
      /* Cv = C1 + Cs */
      *reg |= (TD0_color_arg2_prevstage |
               TD0_color_add_add |
               TD0_color_sel_add);
   } else
   if (RGBA_EQUAL(mmesa->envcolor[source])) {
      /* Cv = C1 + Cc Cs */
      *reg |= (TD0_color_arg2_prevstage |
               TD0_color_alpha_fcol |
               TD0_color_arg2mul_alpha2 |
               TD0_color_arg1add_mulout |
               TD0_color_add_add |
               TD0_color_sel_add);

      mmesa->setup.fcol = mmesa->envcolor[source];
   } else {
      return GL_FALSE;
   }

   if (format != GL_INTENSITY || ALPHA_ZERO(mmesa->envcolor[source])) {
      /* Av = A1 */
      *reg |= (TD0_alpha_arg2_prevstage |
               TD0_alpha_sel_arg2);
   } else
   if (ALPHA_ONE(mmesa->envcolor[source])) {
      /* Av = A1 + As */
      *reg |= (TD0_alpha_arg2_prevstage |
               TD0_alpha_add_enable |
               TD0_alpha_sel_add);
   } else {
      return GL_FALSE;
   }

   return GL_TRUE;
}

static void mgaUpdateTextureEnvG400( struct gl_context *ctx, GLuint unit )
{
   mgaContextPtr mmesa = MGA_CONTEXT( ctx );
   const int source = mmesa->tmu_source[unit];
   const struct gl_texture_unit *texUnit = &ctx->Texture.Unit[source];
   struct gl_texture_object *tObj = texUnit->_Current;
   GLuint *reg = ((GLuint *)&mmesa->setup.tdualstage0 + unit);
   mgaTextureObjectPtr t = mga_tex_obj( tObj );
   GLenum format = tObj->Image[0][tObj->Attrib.BaseLevel]->_BaseFormat;

   if (tObj != ctx->Texture.Unit[source].CurrentTex[TEXTURE_2D_INDEX] &&
       tObj != ctx->Texture.Unit[source].CurrentTex[TEXTURE_RECT_INDEX])
      return;

   switch (ctx->Texture.FixedFuncUnit[source].EnvMode) {
   case GL_REPLACE:
      if (format == GL_ALPHA) {
         *reg = g400_alpha_combine[unit][MGA_REPLACE];
      } else if (format == GL_RGB || format == GL_LUMINANCE) {
         *reg = g400_color_combine[unit][MGA_REPLACE];
      } else {
         *reg = g400_color_alpha_combine[unit][MGA_REPLACE];
      }
      break;

   case GL_MODULATE:
      if (format == GL_ALPHA) {
         *reg = g400_alpha_combine[unit][MGA_MODULATE];
      } else if (format == GL_RGB || format == GL_LUMINANCE) {
         *reg = g400_color_combine[unit][MGA_MODULATE];
      } else {
         *reg = g400_color_alpha_combine[unit][MGA_MODULATE];
      }
      break;

   case GL_DECAL:
      if (format == GL_RGB) {
         *reg = g400_color_combine[unit][MGA_DECAL];
      } else if (format == GL_RGBA) {
         *reg = g400_color_alpha_combine[unit][MGA_DECAL];
         if (ctx->Texture._EnabledCoordUnits != 0x03) {
            /* Linear blending mode needs dual texturing enabled */
            *(reg+1) = (TD0_color_arg2_prevstage |
                        TD0_color_sel_arg2 |
                        TD0_alpha_arg2_prevstage |
                        TD0_alpha_sel_arg2);
            mmesa->force_dualtex = GL_TRUE;
         }
      } else {
         /* Undefined */
         *reg = g400_alpha_combine[unit][MGA_DECAL];
      }
      break;

   case GL_ADD:
      if (format == GL_ALPHA) {
         *reg = g400_alpha_combine[unit][MGA_ADD];
      } else if (format == GL_RGB || format == GL_LUMINANCE) {
         *reg = g400_color_combine[unit][MGA_ADD];
      } else if (format == GL_RGBA || format == GL_LUMINANCE_ALPHA) {
         *reg = g400_color_alpha_combine[unit][MGA_ADD];
      } else if (format == GL_INTENSITY) {
         /* Cv = Cf + Cs
          * Av = Af + As
          */
         if (unit == 0) {
            *reg = (TD0_color_arg2_diffuse |
                    TD0_color_add_add |
                    TD0_color_sel_add |
                    TD0_alpha_arg2_diffuse |
                    TD0_alpha_add_enable |
                    TD0_alpha_sel_add);
         } else {
            *reg = (TD0_color_arg2_prevstage |
                    TD0_color_add_add |
                    TD0_color_sel_add |
                    TD0_alpha_arg2_prevstage |
                    TD0_alpha_add_enable |
                    TD0_alpha_sel_add);
         }
      }
      break;

   case GL_BLEND:
      if (!mgaUpdateTextureEnvBlend(ctx, unit))
         t->texenv_fallback = GL_TRUE;
      break;

   case GL_COMBINE:
      if (!mgaUpdateTextureEnvCombine(ctx, unit))
         t->texenv_fallback = GL_TRUE;
      break;
   default:
      break;
   }
}

static void disable_tex( struct gl_context *ctx, int unit )
{
   mgaContextPtr mmesa = MGA_CONTEXT( ctx );

   /* Texture unit disabled */

   mmesa->CurrentTexObj[unit] = NULL;

   if ( unit != 0 && !mmesa->force_dualtex ) {
      mmesa->setup.tdualstage1 = mmesa->setup.tdualstage0;
   }

   if ( ctx->Texture._EnabledCoordUnits == 0 ) {
      mmesa->setup.dwgctl &= DC_opcod_MASK;
      mmesa->setup.dwgctl |= DC_opcod_trap;
      mmesa->hw.alpha_sel = AC_alphasel_diffused;
   }

   mmesa->dirty |= MGA_UPLOAD_CONTEXT | (MGA_UPLOAD_TEX0 << unit);
}

static GLboolean enable_tex( struct gl_context *ctx, int unit )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   const int source = mmesa->tmu_source[unit];
   struct gl_texture_object *tObj = ctx->Texture.Unit[source]._Current;
   const struct gl_sampler_object *samp = _mesa_get_samplerobj(ctx, source);

   /* Layout and upload are checked each time, the sampler may change the
    * number of mipmap levels.
    */
   FLUSH_BATCH( mmesa );
   return mgaSetTexImages( mmesa, tObj, samp );
}

static GLboolean update_tex_common( struct gl_context *ctx, int unit )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   const int source = mmesa->tmu_source[unit];
   const struct gl_texture_unit *texUnit = &ctx->Texture.Unit[source];
   struct gl_texture_object	*tObj = texUnit->_Current;
   mgaTextureObjectPtr t = mga_tex_obj( tObj );

   /* Fallback if there's a texture border */
   if ( tObj->Image[0][tObj->Attrib.BaseLevel]->Border > 0 ) {
      return GL_FALSE;
   }

   mmesa->CurrentTexObj[unit] = t;

   mgaSetTexSampler( t, _mesa_get_samplerobj(ctx, source) );

   /* register setup */
   if ( unit == 1 ) {
      mmesa->setup.tdualstage1 = mmesa->setup.tdualstage0;
   }

   t->texenv_fallback = GL_FALSE;

   /* Set this before mgaUpdateTextureEnvG400() since
    * GL_ARB_texture_env_crossbar may have to disable texturing.
    */
   mmesa->setup.dwgctl &= DC_opcod_MASK;
   mmesa->setup.dwgctl |= DC_opcod_texture_trap;

   if (MGA_IS_G400(mmesa)) {
      /* G400: Regardless of texture env mode, we use the alpha from the
       * texture unit (AC_alphasel_fromtex) since it will have already
       * been modulated by the incoming fragment color, if needed.
       * We don't want (AC_alphasel_modulate) since that'll effectively
       * do the modulation twice.
       */
      mmesa->hw.alpha_sel = AC_alphasel_fromtex;

      mgaUpdateTextureEnvG400( ctx, unit );
   } else {
      mgaUpdateTextureEnvG200( ctx, unit );
   }

   t->setup.texctl2 &= TMC_dualtex_MASK;
   if (ctx->Texture._EnabledCoordUnits == 0x03 || mmesa->force_dualtex) {
      t->setup.texctl2 |= TMC_dualtex_enable;
   }

   mmesa->dirty |= MGA_UPLOAD_CONTEXT | (MGA_UPLOAD_TEX0 << unit);

   FALLBACK( ctx, MGA_FALLBACK_BORDER_MODE, t->border_fallback );
   return !t->border_fallback && !t->texenv_fallback;
}


static GLboolean updateTextureUnit( struct gl_context *ctx, int unit )
{
   mgaContextPtr mmesa = MGA_CONTEXT( ctx );
   const int source = mmesa->tmu_source[unit];
   const struct gl_texture_object *tObj = ctx->Texture.Unit[source]._Current;


   if ( tObj && (tObj->Target == GL_TEXTURE_2D ||
		 tObj->Target == GL_TEXTURE_RECTANGLE) ) {
      return(enable_tex( ctx, unit ) &&
	     update_tex_common( ctx, unit ));
   }
   else if ( tObj ) {
      return GL_FALSE;
   }
   else {
      disable_tex( ctx, unit );
      return GL_TRUE;
   }
}

/* A 1x1 GL_ALPHA texture of this context, created on first use */
static struct gl_texture_object *
mgaColorSumTexture( struct gl_context *ctx )
{
   mgaContextPtr mmesa = MGA_CONTEXT( ctx );
   static const GLubyte texel = 0xff;
   struct gl_texture_image *img;
   struct gl_texture_object *tObj;
   mesa_format fmt;

   if (mmesa->colorsum_tex)
      return mmesa->colorsum_tex;

   tObj = ctx->Driver.NewTextureObject( ctx, 0, GL_TEXTURE_2D );
   if (!tObj)
      return NULL;
   tObj->Sampler.Attrib.MinFilter = GL_NEAREST;
   tObj->Sampler.Attrib.MagFilter = GL_NEAREST;
   fmt = ctx->Driver.ChooseTextureFormat( ctx, GL_TEXTURE_2D, GL_ALPHA,
                                          GL_ALPHA, GL_UNSIGNED_BYTE );
   img = _mesa_get_tex_image( ctx, tObj, GL_TEXTURE_2D, 0 );
   if (!img) {
      _mesa_reference_texobj( &tObj, NULL );
      return NULL;
   }
   _mesa_init_teximage_fields( ctx, img, 1, 1, 1, 0, GL_ALPHA, fmt );
   ctx->Driver.TexImage( ctx, 2, img, GL_ALPHA, GL_UNSIGNED_BYTE, &texel,
                         &ctx->DefaultPacking );
   _mesa_test_texobj_completeness( ctx, tObj );
   if (!tObj->_BaseComplete) {
      _mesa_reference_texobj( &tObj, NULL );
      return NULL;
   }
   mmesa->colorsum_tex = tObj;
   return tObj;
}

/* The secondary color is added by the texture stage (TMC_specen_enable):
 * untextured primitives with a color sum go through it with a texture
 * that passes the fragment color and alpha.  G200: REPLACE of a GL_ALPHA
 * texture (idecal) with the diffuse alpha; G400: Cv = Cf, Av = Af.
 */
static GLboolean mgaEnableColorSumTexture( struct gl_context *ctx )
{
   mgaContextPtr mmesa = MGA_CONTEXT( ctx );
   struct gl_texture_object *tObj = mgaColorSumTexture( ctx );
   mgaTextureObjectPtr t;

   if (!tObj)
      return GL_FALSE;
   FLUSH_BATCH( mmesa );
   if (!mgaSetTexImages( mmesa, tObj, &tObj->Sampler ))
      return GL_FALSE;

   t = mga_tex_obj( tObj );
   mmesa->CurrentTexObj[0] = t;
   mgaSetTexSampler( t, &tObj->Sampler );
   t->texenv_fallback = GL_FALSE;
   t->setup.texctl &= ~TMC_tmodulate_enable;
   t->setup.texctl2 &= ~(TMC_decalblend_enable |
                         TMC_idecal_enable |
                         TMC_decaldis_enable);
   t->setup.texctl2 &= TMC_dualtex_MASK;

   if (MGA_IS_G400(mmesa)) {
      mmesa->setup.tdualstage0 = (TD0_color_arg2_diffuse |
                                  TD0_color_sel_arg2 |
                                  TD0_alpha_arg2_diffuse |
                                  TD0_alpha_sel_arg2);
      mmesa->hw.alpha_sel = AC_alphasel_fromtex;
   } else {
      t->setup.texctl2 |= TMC_idecal_enable;
      mmesa->hw.alpha_sel = AC_alphasel_diffused;
   }

   mmesa->setup.dwgctl &= DC_opcod_MASK;
   mmesa->setup.dwgctl |= DC_opcod_texture_trap;
   mmesa->dirty |= MGA_UPLOAD_CONTEXT | MGA_UPLOAD_TEX0;
   return GL_TRUE;
}

/* The G400 is now programmed quite differently wrt texture environment.
 */
void mgaUpdateTextureState( struct gl_context *ctx )
{
   mgaContextPtr mmesa = MGA_CONTEXT( ctx );
   GLboolean ok;
   unsigned  i;

   mmesa->force_dualtex = GL_FALSE;
   mmesa->fcol_used = GL_FALSE;
   mmesa->color_scale2 = GL_FALSE;

   /* This works around a quirk with the MGA hardware.  If only OpenGL 
    * TEXTURE1 is enabled, then the hardware TEXTURE0 must be used.  The
    * hardware TEXTURE1 can ONLY be used when hardware TEXTURE0 is also used.
    */

   mmesa->tmu_source[0] = 0;
   mmesa->tmu_source[1] = 1;

   if ((ctx->Texture._EnabledCoordUnits & 0x03) == 0x02) {
      /* only texture 1 enabled */
      mmesa->tmu_source[0] = 1;
      mmesa->tmu_source[1] = 0;
   }

   for ( i = 0, ok = GL_TRUE 
	 ; (i < ctx->Const.MaxTextureUnits) && ok
	 ; i++ ) {
      ok = updateTextureUnit( ctx, i );
   }

   if (ok && !ctx->Texture._EnabledCoordUnits && _mesa_need_secondary_color( ctx ))
      ok = mgaEnableColorSumTexture( ctx );

   FALLBACK( ctx, MGA_FALLBACK_TEXTURE, !ok );
}
