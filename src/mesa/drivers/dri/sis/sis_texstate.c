/**************************************************************************

Copyright 2000 Silicon Integrated Systems Corp, Inc., HsinChu, Taiwan.
Copyright 2003 Eric Anholt
Copyright 2026 René Rebe <rene@exactco.de>
All Rights Reserved.

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
on the rights to use, copy, modify, merge, publish, distribute, sub
license, and/or sell copies of the Software, and to permit persons to whom
the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice (including the next
paragraph) shall be included in all copies or substantial portions of the
Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
ERIC ANHOLT OR SILICON INTEGRATED SYSTEMS CORP BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Sung-Ching Lin <sclin@sis.com.tw>
 *   Eric Anholt <anholt@FreeBSD.org>
 */

#include "main/glheader.h"
#include "main/colormac.h"
#include "main/context.h"
#include "main/formats.h"
#include "main/macros.h"
#include "main/samplerobj.h"
#include "main/texobj.h"

#include "sis_context.h"
#include "sis_ioctl.h"
#include "sis_tex.h"
#include "sis_tris.h"
#include "sis6326_reg.h"

/* Texel formats the hardware fetches, ~0 for unsupported ones */
static GLuint
sis_tex_format( mesa_format format )
{
   switch (format) {
   case MESA_FORMAT_B8G8R8A8_UNORM: return TEXEL_ARGB_8888_32;
   case MESA_FORMAT_B4G4R4A4_UNORM: return TEXEL_ARGB_4444_16;
   case MESA_FORMAT_B5G5R5A1_UNORM: return TEXEL_ARGB_1555_16;
   case MESA_FORMAT_B5G6R5_UNORM:   return TEXEL_RGB_565_16;
   case MESA_FORMAT_B2G3R3_UNORM:   return TEXEL_RGB_332_8;
   case MESA_FORMAT_I_UNORM8:       return TEXEL_I8;
   case MESA_FORMAT_A_UNORM8:       return TEXEL_A8;
   case MESA_FORMAT_L_UNORM8:       return TEXEL_L8;
   case MESA_FORMAT_LA_UNORM8:      return TEXEL_AL88;
   case MESA_FORMAT_YCBCR:          return TEXEL_YUV422;
   case MESA_FORMAT_YCBCR_REV:      return TEXEL_VUY422;
   default:                         return ~0u;
   }
}

/* 6326 texel formats, ~0 for unsupported ones; alpha and intensity are
 * stored as AL88, see sisChooseTextureFormat
 */
static GLuint
sis6326_tex_format( mesa_format format )
{
   switch (format) {
   case MESA_FORMAT_B8G8R8A8_UNORM: return S6326_TEXEL_ARGB8888;
   case MESA_FORMAT_B4G4R4A4_UNORM: return S6326_TEXEL_ARGB4444;
   case MESA_FORMAT_B5G5R5A1_UNORM: return S6326_TEXEL_ARGB1555;
   case MESA_FORMAT_B5G6R5_UNORM:   return S6326_TEXEL_RGB565;
   case MESA_FORMAT_B2G3R3_UNORM:   return S6326_TEXEL_RGB332;
   case MESA_FORMAT_L_UNORM8:       return S6326_TEXEL_L8;
   case MESA_FORMAT_LA_UNORM8:      return S6326_TEXEL_AL88;
   default:                         return ~0u;
   }
}

static GLboolean
sis_is_mipmap_filter( GLenum minf )
{
   return minf != GL_NEAREST && minf != GL_LINEAR;
}

/**
 * Compute the mipmap layout and bring the buffer object up to date.
 * Levels are stored with a pitch of their row size, YUV rows hold pairs;
 * the 6326 needs power of two pitches of at least 4 bytes.
 */
static GLboolean
sisSetTexImages( sisContextPtr smesa, struct gl_texture_object *tObj,
		 const struct gl_sampler_object *samp )
{
   sisTexObjPtr t = sis_tex_obj( tObj );
   struct gl_texture_image *baseImage;
   GLint firstLevel, lastLevel, numLevels, i;
   GLuint hwformat, totalSize;

   /* No LOD clamp registers: the LOD range selects the levels */
   firstLevel = tObj->Attrib.BaseLevel;
   lastLevel = firstLevel;
   if (sis_is_mipmap_filter( samp->Attrib.MinFilter )) {
      firstLevel += MAX2( (GLint) samp->Attrib.MinLod, 0 );
      firstLevel = MIN2( firstLevel, tObj->Attrib.MaxLevel );
      if (!tObj->Image[0][firstLevel])
	 firstLevel = tObj->Attrib.BaseLevel;
      lastLevel = tObj->Attrib.BaseLevel + (GLint) (samp->Attrib.MaxLod + 0.5f);
      lastLevel = MIN2( lastLevel, tObj->Attrib.MaxLevel );
      lastLevel = MIN2( lastLevel, firstLevel +
			tObj->Image[0][firstLevel]->MaxNumLevels - 1 );
      lastLevel = MAX2( lastLevel, firstLevel );
   }

   baseImage = tObj->Image[0][firstLevel];
   hwformat = smesa->is6326 ? sis6326_tex_format( baseImage->TexFormat ) :
			      sis_tex_format( baseImage->TexFormat );
   if (hwformat == ~0u || baseImage->WidthLog2 > (smesa->is6326 ? 9 : 10) ||
       baseImage->HeightLog2 > (smesa->is6326 ? 9 : 10))
      return GL_FALSE;

   numLevels = MIN2( lastLevel - firstLevel + 1, smesa->is6326 ?
		     S6326_MAX_TEXTURE_LEVELS : SIS_MAX_TEXTURE_LEVELS );

   totalSize = 0;
   for (i = 0; i < numLevels; i++) {
      const struct gl_texture_image *texImage = tObj->Image[0][i + firstLevel];
      GLuint pitch;

      if (texImage == NULL || texImage->TexFormat != baseImage->TexFormat)
	 break;

      pitch = _mesa_format_row_stride( texImage->TexFormat, texImage->Width );
      if (smesa->is6326)
	 pitch = util_next_power_of_two( MAX2( pitch, 4 ) );
      else if (hwformat == TEXEL_YUV422 || hwformat == TEXEL_VUY422)
	 pitch = ALIGN( pitch, 4 );

      if (t->offsets[i] != totalSize || t->pitches[i] != pitch)
	 t->dirty = GL_TRUE;
      t->offsets[i] = totalSize;
      t->pitches[i] = pitch;
      totalSize += ALIGN( pitch * texImage->Height, 32 );
   }
   numLevels = i;

   /* A changed layout needs a new upload */
   if (t->firstLevel != firstLevel ||
       t->lastLevel != firstLevel + numLevels - 1 ||
       t->totalSize != totalSize || t->hwformat != hwformat)
      t->dirty = GL_TRUE;
   t->firstLevel = firstLevel;
   t->lastLevel = firstLevel + numLevels - 1;
   t->totalSize = totalSize;
   t->hwformat = hwformat;
   t->format = baseImage->_BaseFormat;

   return sisUploadTexImages( smesa, t ) == 0;
}

/* Wrap, filter, LOD bias and border color of a hardware unit */
static void
sisSetTexUnitRegs( struct gl_context *ctx, int hw_unit, int source,
		   const struct gl_sampler_object *samp )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   struct sis_tex_unit *tu = &smesa->tex[hw_unit];
   sisTexObjPtr t = tu->obj;
   const struct gl_texture_image *img = t->base.Image[0][t->firstLevel];
   GLubyte c[4];
   GLint b;

   tu->set = t->hwformat | (img->WidthLog2 << 4) | img->HeightLog2 |
	     ((t->lastLevel - t->firstLevel) << 8);

   switch (samp->Attrib.WrapS) {
   case GL_REPEAT:
      tu->set |= MASK_TextureWrapU;
      break;
   case GL_MIRRORED_REPEAT:
      tu->set |= MASK_TextureMirrorU;
      break;
   case GL_CLAMP_TO_BORDER:
      tu->set |= MASK_TextureBorderU;
      break;
   default:
      /* GL_CLAMP is not conformant, like the DRI1 driver did */
      tu->set |= MASK_TextureClampU;
      break;
   }

   switch (samp->Attrib.WrapT) {
   case GL_REPEAT:
      tu->set |= MASK_TextureWrapV;
      break;
   case GL_MIRRORED_REPEAT:
      tu->set |= MASK_TextureMirrorV;
      break;
   case GL_CLAMP_TO_BORDER:
      tu->set |= MASK_TextureBorderV;
      break;
   default:
      tu->set |= MASK_TextureClampV;
      break;
   }

   tu->mip = (samp->Attrib.MagFilter == GL_LINEAR) ?
	     (TEXTURE_FILTER_LINEAR << 3) : TEXTURE_FILTER_NEAREST;

   switch (samp->Attrib.MinFilter) {
   case GL_LINEAR:
      tu->mip |= TEXTURE_FILTER_LINEAR;
      break;
   case GL_NEAREST_MIPMAP_NEAREST:
      tu->mip |= TEXTURE_FILTER_NEAREST_MIP_NEAREST;
      break;
   case GL_NEAREST_MIPMAP_LINEAR:
      tu->mip |= TEXTURE_FILTER_NEAREST_MIP_LINEAR;
      break;
   case GL_LINEAR_MIPMAP_NEAREST:
      tu->mip |= TEXTURE_FILTER_LINEAR_MIP_NEAREST;
      break;
   case GL_LINEAR_MIPMAP_LINEAR:
      tu->mip |= TEXTURE_FILTER_LINEAR_MIP_LINEAR;
      break;
   default:
      tu->mip |= TEXTURE_FILTER_NEAREST;
      break;
   }

   /* The mipmap lod biasing is based on experiment.  It seems there's a
    * limit of around +4/-4 to the bias value; we're being conservative.
    */
   b = (GLint) ((ctx->Texture.Unit[source].LodBias +
		 samp->Attrib.LodBias) * 32.0);
   b = CLAMP( b, -128, 127 );
   tu->mip |= (b << 4) & MASK_TextureMipmapLodBias;

   CLAMPED_FLOAT_TO_UBYTE(c[0], samp->Attrib.state.border_color.f[0]);
   CLAMPED_FLOAT_TO_UBYTE(c[1], samp->Attrib.state.border_color.f[1]);
   CLAMPED_FLOAT_TO_UBYTE(c[2], samp->Attrib.state.border_color.f[2]);
   CLAMPED_FLOAT_TO_UBYTE(c[3], samp->Attrib.state.border_color.f[3]);
   tu->border = PACK_COLOR_8888(c[3], c[0], c[1], c[2]);
}

/* Blend stage values of the DRI1 driver for stage 0 and 1 */
struct sis_stage_values {
   GLuint c_cf, c_cs, c_cfcs, c_cfomas_csas, c_cfomcs_cccs;
   GLuint a_af, a_as, a_afas, a_afomas_acas;
};

static const struct sis_stage_values sis_stage[2] = {
   { STAGE0_C_CF, STAGE0_C_CS, STAGE0_C_CFCS, STAGE0_C_CFOMAS_CSAS,
     STAGE0_C_CFOMCS_CCCS, STAGE0_A_AF, STAGE0_A_AS, STAGE0_A_AFAS,
     STAGE0_A_AFOMAS_ACAS },
   { STAGE1_C_CF, STAGE1_C_CS, STAGE1_C_CFCS, STAGE1_C_CFOMAS_CSAS,
     STAGE1_C_CFOMCS_CCCS, STAGE1_A_AF, STAGE1_A_AS, STAGE1_A_AFAS,
     STAGE1_A_AFOMAS_ACAS },
};

/**
 * Texture environment of a hardware unit, returns GL_FALSE for modes the
 * hardware setup of the DRI1 driver does not cover.
 */
static GLboolean
sisSetTexEnv( struct gl_context *ctx, int hw_unit, int source,
	      GLboolean *envcolor_used, GLuint *envcolor )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   const struct gl_fixedfunc_texture_unit *texUnit =
      &ctx->Texture.FixedFuncUnit[source];
   const struct sis_stage_values *v = &sis_stage[hw_unit];
   GLenum format = smesa->tex[hw_unit].obj->format;
   GLuint color, alpha;

   switch (texUnit->EnvMode) {
   case GL_REPLACE:
      switch (format) {
      case GL_ALPHA:
	 color = v->c_cf;
	 alpha = v->a_as;
	 break;
      case GL_LUMINANCE:
      case GL_RGB:
      case GL_YCBCR_MESA:
	 color = v->c_cs;
	 alpha = v->a_af;
	 break;
      default:
	 color = v->c_cs;
	 alpha = v->a_as;
	 break;
      }
      break;

   case GL_MODULATE:
      switch (format) {
      case GL_ALPHA:
	 color = v->c_cf;
	 alpha = v->a_afas;
	 break;
      case GL_LUMINANCE:
      case GL_RGB:
      case GL_YCBCR_MESA:
	 color = v->c_cfcs;
	 alpha = v->a_af;
	 break;
      default:
	 color = v->c_cfcs;
	 alpha = v->a_afas;
	 break;
      }
      break;

   case GL_DECAL:
      switch (format) {
      case GL_RGB:
      case GL_YCBCR_MESA:
	 color = v->c_cs;
	 alpha = v->a_af;
	 break;
      case GL_RGBA:
	 color = v->c_cfomas_csas;
	 alpha = v->a_af;
	 break;
      default:
	 color = v->c_cf;
	 alpha = v->a_af;
	 break;
      }
      break;

   case GL_BLEND: {
      GLubyte c[4];
      GLuint packed;

      UNCLAMPED_FLOAT_TO_UBYTE(c[0], texUnit->EnvColor[0]);
      UNCLAMPED_FLOAT_TO_UBYTE(c[1], texUnit->EnvColor[1]);
      UNCLAMPED_FLOAT_TO_UBYTE(c[2], texUnit->EnvColor[2]);
      UNCLAMPED_FLOAT_TO_UBYTE(c[3], texUnit->EnvColor[3]);
      packed = PACK_COLOR_8888(c[3], c[0], c[1], c[2]);

      /* Both stages share one blend factor register */
      if (*envcolor_used && *envcolor != packed)
	 return GL_FALSE;
      *envcolor_used = GL_TRUE;
      *envcolor = packed;

      switch (format) {
      case GL_ALPHA:
	 color = v->c_cf;
	 alpha = v->a_afas;
	 break;
      case GL_LUMINANCE:
      case GL_RGB:
      case GL_YCBCR_MESA:
	 color = v->c_cfomcs_cccs;
	 alpha = v->a_af;
	 break;
      case GL_INTENSITY:
	 color = v->c_cfomcs_cccs;
	 alpha = v->a_afomas_acas;
	 break;
      default:
	 color = v->c_cfomcs_cccs;
	 alpha = v->a_afas;
	 break;
      }
      break;
   }

   default:
      return GL_FALSE;
   }

   if (hw_unit == 0) {
      smesa->hw.hwTexBlendColor0 = color;
      smesa->hw.hwTexBlendAlpha0 = alpha;
   } else {
      smesa->hw.hwTexBlendColor1 = color;
      smesa->hw.hwTexBlendAlpha1 = alpha;
   }
   return GL_TRUE;
}

/* 6326 texture set, size and border colour registers */
static void
sis6326SetTexUnitRegs( struct gl_context *ctx, int hw_unit,
		       const struct gl_sampler_object *samp )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   struct sis_tex_unit *tu = &smesa->tex[hw_unit];
   sisTexObjPtr t = tu->obj;
   const struct gl_texture_image *img = t->base.Image[0][t->firstLevel];
   GLubyte c[4];

   tu->set = t->hwformat | ((t->lastLevel - t->firstLevel) << 8);
   tu->size = (img->WidthLog2 << 28) | (img->HeightLog2 << 24);

   /* GL_CLAMP is not conformant, like the DRI1 driver did; the border
    * colour applies to both directions
    */
   switch (samp->Attrib.WrapS) {
   case GL_REPEAT:          tu->set |= S6326_TEX_WRAP_U; break;
   case GL_MIRRORED_REPEAT: tu->set |= S6326_TEX_MIRROR_U; break;
   case GL_CLAMP_TO_BORDER: tu->set |= S6326_TEX_CLAMP_U | S6326_TEX_BORDER; break;
   default:                 tu->set |= S6326_TEX_CLAMP_U; break;
   }
   switch (samp->Attrib.WrapT) {
   case GL_REPEAT:          tu->set |= S6326_TEX_WRAP_V; break;
   case GL_MIRRORED_REPEAT: tu->set |= S6326_TEX_MIRROR_V; break;
   case GL_CLAMP_TO_BORDER: tu->set |= S6326_TEX_CLAMP_V | S6326_TEX_BORDER; break;
   default:                 tu->set |= S6326_TEX_CLAMP_V; break;
   }

   if (samp->Attrib.MagFilter == GL_LINEAR)
      tu->set |= S6326_TEX_MAG_LINEAR;
   switch (samp->Attrib.MinFilter) {
   case GL_LINEAR:
      tu->set |= S6326_TEX_MIN_LINEAR;
      break;
   case GL_NEAREST_MIPMAP_NEAREST:
      tu->set |= S6326_TEX_MIN_NEAREST_MIP_NEAREST;
      break;
   case GL_NEAREST_MIPMAP_LINEAR:
      tu->set |= S6326_TEX_MIN_NEAREST_MIP_LINEAR;
      break;
   case GL_LINEAR_MIPMAP_NEAREST:
      tu->set |= S6326_TEX_MIN_LINEAR_MIP_NEAREST;
      break;
   case GL_LINEAR_MIPMAP_LINEAR:
      tu->set |= S6326_TEX_MIN_LINEAR_MIP_LINEAR;
      break;
   default:
      tu->set |= S6326_TEX_MIN_NEAREST;
      break;
   }

   CLAMPED_FLOAT_TO_UBYTE(c[0], samp->Attrib.state.border_color.f[0]);
   CLAMPED_FLOAT_TO_UBYTE(c[1], samp->Attrib.state.border_color.f[1]);
   CLAMPED_FLOAT_TO_UBYTE(c[2], samp->Attrib.state.border_color.f[2]);
   CLAMPED_FLOAT_TO_UBYTE(c[3], samp->Attrib.state.border_color.f[3]);
   tu->border = PACK_COLOR_8888(c[3], c[0], c[1], c[2]);
}

/*
 * 6326 texture environment from its fixed blend table.  Luminance and
 * intensity textures scale by the colour register Cr: white, or the
 * environment colour for GL_BLEND.  GL_BLEND of RGB(A) textures and the
 * intensity alpha of GL_BLEND have no hardware mode.
 */
static GLboolean
sis6326SetTexEnv( struct gl_context *ctx, int hw_unit, int source )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   const struct gl_fixedfunc_texture_unit *texUnit =
      &ctx->Texture.FixedFuncUnit[source];
   struct sis_tex_unit *tu = &smesa->tex[hw_unit];
   const GLenum format = tu->obj->format;
   GLuint color, alpha;
   GLubyte c[3];

   tu->lum = 0xffffff;

   switch (texUnit->EnvMode) {
   case GL_REPLACE:
      color = format == GL_ALPHA ? S6326_TB_C_FRAG : S6326_TB_C_TEX;
      alpha = S6326_TB_A_TEX;
      break;

   case GL_MODULATE:
      color = format == GL_ALPHA ? S6326_TB_C_FRAG : S6326_TB_C_MODULATE;
      alpha = (format == GL_RGB || format == GL_LUMINANCE) ?
	      S6326_TB_A_FRAG : S6326_TB_A_MODULATE;
      break;

   case GL_DECAL:
      color = format == GL_RGBA ? S6326_TB_C_DECAL :
	      format == GL_RGB ? S6326_TB_C_TEX : S6326_TB_C_FRAG;
      alpha = S6326_TB_A_FRAG;
      break;

   case GL_BLEND:
      switch (format) {
      case GL_ALPHA:
	 color = S6326_TB_C_FRAG;
	 alpha = S6326_TB_A_MODULATE;
	 break;
      case GL_LUMINANCE:
	 color = S6326_TB_C_DECAL;
	 alpha = S6326_TB_A_FRAG;
	 break;
      case GL_LUMINANCE_ALPHA:
	 color = S6326_TB_C_DECAL;
	 alpha = S6326_TB_A_MODULATE;
	 break;
      default:
	 return GL_FALSE;
      }
      UNCLAMPED_FLOAT_TO_UBYTE(c[0], texUnit->EnvColor[0]);
      UNCLAMPED_FLOAT_TO_UBYTE(c[1], texUnit->EnvColor[1]);
      UNCLAMPED_FLOAT_TO_UBYTE(c[2], texUnit->EnvColor[2]);
      tu->lum = (c[0] << 16) | (c[1] << 8) | c[2];
      break;

   default:
      return GL_FALSE;
   }

   tu->blend = color | alpha;
   return GL_TRUE;
}

static GLboolean
sisUpdateTextureUnit( struct gl_context *ctx, int hw_unit,
		      GLboolean *envcolor_used, GLuint *envcolor )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   const int source = smesa->tmu_source[hw_unit];
   struct gl_texture_object *tObj = ctx->Texture.Unit[source]._Current;
   const struct gl_sampler_object *samp = _mesa_get_samplerobj(ctx, source);

   if (!tObj || !(ctx->Texture._EnabledCoordUnits & (1 << source))) {
      smesa->tex[hw_unit].obj = NULL;
      return GL_TRUE;
   }

   if ((tObj->Target != GL_TEXTURE_1D && tObj->Target != GL_TEXTURE_2D) ||
       tObj->Image[0][tObj->Attrib.BaseLevel]->Border > 0)
      return GL_FALSE;

   FLUSH_BATCH( smesa );
   if (!sisSetTexImages( smesa, tObj, samp ))
      return GL_FALSE;

   smesa->tex[hw_unit].obj = sis_tex_obj( tObj );
   if (smesa->is6326) {
      sis6326SetTexUnitRegs( ctx, hw_unit, samp );
      return sis6326SetTexEnv( ctx, hw_unit, source );
   }
   sisSetTexUnitRegs( ctx, hw_unit, source, samp );
   return sisSetTexEnv( ctx, hw_unit, source, envcolor_used, envcolor );
}

/**
 * Validate both hardware units.  The hardware unit 1 is only used with
 * unit 0, a single enabled GL unit 1 is mapped onto hardware unit 0.
 */
void
sisUpdateTextureState( struct gl_context *ctx )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   __GLSiSHardware *hw = &smesa->hw;
   GLboolean ok = GL_TRUE, envcolor_used = GL_FALSE;
   GLuint envcolor = 0, units = 0;
   int i;

   FLUSH_BATCH( smesa );

   smesa->tmu_source[0] = 0;
   smesa->tmu_source[1] = 1;
   if ((ctx->Texture._EnabledCoordUnits & 0x3) == 0x2) {
      smesa->tmu_source[0] = 1;
      smesa->tmu_source[1] = 0;
   }

   hw->hwTexBlendColor0 = STAGE0_C_CF;
   hw->hwTexBlendAlpha0 = STAGE0_A_AF;
   hw->hwTexBlendColor1 = STAGE1_C_CF;
   hw->hwTexBlendAlpha1 = STAGE1_A_AF;

   for (i = 0; i < SIS_MAX_TEXTURES && ok; i++)
      ok = sisUpdateTextureUnit( ctx, i, &envcolor_used, &envcolor );

   if (!ok) {
      smesa->tex[0].obj = NULL;
      smesa->tex[1].obj = NULL;
   }
   hw->hwTexEnvColor = envcolor;

   /* The 6326 enables come from sis6326UpdateHWState */
   if (!smesa->is6326) {
      hw->hwCapEnable &= ~(MASK_TextureEnable | MASK_TextureNumUsed);
      if (smesa->tex[0].obj)
	 units = smesa->tex[1].obj ? 2 : 1;
      if (units)
	 hw->hwCapEnable |= MASK_TextureEnable | (units << 12);
   }

   smesa->dirty |= SIS_UPLOAD_CONTEXT | SIS_UPLOAD_TEX0 | SIS_UPLOAD_TEX1;
   FALLBACK( smesa, SIS_FALLBACK_TEXTURE, !ok );
}
