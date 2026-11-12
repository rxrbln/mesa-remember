/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_texstate.c
 * Texture stages: level layout, stage block words and combiners.
 */

#include "main/glheader.h"
#include "main/colormac.h"
#include "main/context.h"
#include "main/formats.h"
#include "main/macros.h"
#include "main/samplerobj.h"
#include "main/texobj.h"

#include "sis315_context.h"
#include "sis315_glenc.h"
#include "sis315_ioctl.h"
#include "sis315_state.h"
#include "sis315_tex.h"
#include "sis315_texlayout.h"

static uint32_t
sis315_tex_format(mesa_format format)
{
   switch (format) {
   case MESA_FORMAT_B8G8R8A8_UNORM: return SIS315_TEXFMT_A8R8G8B8;
   case MESA_FORMAT_B8G8R8X8_UNORM: return SIS315_TEXFMT_X8R8G8B8;
   case MESA_FORMAT_B4G4R4A4_UNORM: return SIS315_TEXFMT_A4R4G4B4;
   case MESA_FORMAT_B5G5R5X1_UNORM: return SIS315_TEXFMT_X1R5G5B5;
   case MESA_FORMAT_B5G5R5A1_UNORM: return SIS315_TEXFMT_A1R5G5B5;
   case MESA_FORMAT_RGB_DXT1:
   case MESA_FORMAT_RGBA_DXT1:      return SIS315_TEXFMT_DXT1;
   case MESA_FORMAT_RGBA_DXT3:      return SIS315_TEXFMT_DXT3;
   case MESA_FORMAT_RGBA_DXT5:      return SIS315_TEXFMT_DXT5;
   default:                         return ~0u;
   }
}

static bool
sis315_is_mipmap_filter(GLenum minf)
{
   return minf != GL_NEAREST && minf != GL_LINEAR;
}

/*
 * Level layout as the DDraw HAL allocates surfaces: start and pitch 16
 * byte aligned, DXT one pitch per row of 4x4 blocks (3D-NOTES "Surface
 * layout"); all levels in one buffer object.  A swizzled level keeps that
 * footprint and pitch code (sisdx32 sub_baa36e90 codes the pitch first).
 */
static bool
sis315SetTexImages(struct sis315_context *smesa, struct gl_texture_object *tObj,
                   const struct gl_sampler_object *samp)
{
   struct sis315_tex_obj *t = sis315_tex_obj(tObj);
   struct gl_texture_image *baseImage;
   int first, last, levels, i;
   uint32_t hwformat, total;

   /* No LOD clamp registers: the LOD range selects the levels */
   first = tObj->Attrib.BaseLevel;
   last = first;
   if (sis315_is_mipmap_filter(samp->Attrib.MinFilter)) {
      first += MAX2((int) samp->Attrib.MinLod, 0);
      first = MIN2(first, tObj->Attrib.MaxLevel);
      if (!tObj->Image[0][first])
         first = tObj->Attrib.BaseLevel;
      last = tObj->Attrib.BaseLevel + (int) (samp->Attrib.MaxLod + 0.5f);
      last = MIN2(last, tObj->Attrib.MaxLevel);
      last = MIN2(last, first + tObj->Image[0][first]->MaxNumLevels - 1);
      last = MAX2(last, first);
   }

   baseImage = tObj->Image[0][first];
   if (!baseImage)
      return false;
   hwformat = sis315_tex_format(baseImage->TexFormat);
   if (hwformat == ~0u || baseImage->Width > SIS315_MAX_TEXTURE_SIZE ||
       baseImage->Height > SIS315_MAX_TEXTURE_SIZE)
      return false;

   levels = MIN2(last - first + 1, SIS315_TEX_MAX_LEVELS);

   total = 0;
   t->can_swizzle = true;
   for (i = 0; i < levels; i++) {
      const struct gl_texture_image *img = tObj->Image[0][i + first];
      unsigned bw, bh;
      uint32_t pitch;

      if (img == NULL || img->TexFormat != baseImage->TexFormat)
         break;

      _mesa_get_format_block_size(img->TexFormat, &bw, &bh);
      pitch = ALIGN(_mesa_format_row_stride(img->TexFormat, img->Width), 16);
      if (t->offsets[i] != total || t->pitches[i] != pitch)
         t->dirty = true;
      if (!sis315_swz_pot(img->Width) || !sis315_swz_pot(img->Height) ||
          img->Width >= SIS315_SWZ_MAX_SIZE || img->Height >= SIS315_SWZ_MAX_SIZE)
         t->can_swizzle = false;
      t->offsets[i] = total;
      t->pitches[i] = pitch;
      total += ALIGN(pitch * ((img->Height + bh - 1) / bh), 16);
   }
   levels = i;

   if (t->first_level != first || t->last_level != first + levels - 1 ||
       t->total_size != total || t->hwformat != hwformat)
      t->dirty = true;
   t->first_level = first;
   t->last_level = first + levels - 1;
   t->total_size = total;
   t->hwformat = hwformat;
   t->base_format = baseImage->_BaseFormat;
   if (!t->can_swizzle && t->swizzled) {
      t->swizzled = false;
      t->dirty = true;
   }
   return t->total_size != 0;
}

/* Stage block words: format, wrap, levels, filters, size, border */
static void
sis315SetTexUnitRegs(struct gl_context *ctx, int hw_unit, int source,
                     const struct gl_sampler_object *samp)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   struct sis315_texunit *u = &smesa->texunit[hw_unit];
   struct sis315_tex_obj *t = smesa->tex[hw_unit];
   const struct gl_texture_image *img = t->base.Image[0][t->first_level];
   const bool border = samp->Attrib.WrapS == GL_CLAMP_TO_BORDER ||
                       samp->Attrib.WrapT == GL_CLAMP_TO_BORDER;
   int i;

   u->nlevels = t->last_level - t->first_level + 1;
   u->ctl = (t->hwformat << 24) | sis315_wrap(samp->Attrib.WrapS, false) |
            sis315_wrap(samp->Attrib.WrapT, true) | ((u->nlevels - 1) << 8);
   u->filter = sis315_filter(samp->Attrib.MinFilter, samp->Attrib.MagFilter) |
               sis315_tex_lod_bias(ctx->Texture.Unit[source].LodBias +
                                   samp->Attrib.LodBias);
   u->size = (img->Width << 12) | img->Height;

   /* channel * 256 clamped, 0xffffffff without border wrap (TRACED) */
   u->border = 0xffffffff;
   if (border) {
      GLuint c[4];

      for (i = 0; i < 4; i++)
         c[i] = MIN2((GLuint) (CLAMP(samp->Attrib.state.border_color.f[i],
                                     0.0f, 1.0f) * 256.0f), 255);
      u->border = SIS315_PACK8888(c[3], c[0], c[1], c[2]);
   }

   for (i = 0; i < (int) u->nlevels; i++) {
      u->level_offset[i] = t->offsets[i];
      u->pitch[i] = t->pitches[i];
   }
}

static void
sis315_texenv_from_gl(const struct gl_fixedfunc_texture_unit *unit,
                      struct sis315_texenv *env)
{
   int i;

   env->mode = unit->EnvMode;
   env->combine_rgb = unit->Combine.ModeRGB;
   env->combine_a = unit->Combine.ModeA;
   for (i = 0; i < 3; i++) {
      env->src_rgb[i] = unit->Combine.SourceRGB[i];
      env->op_rgb[i] = unit->Combine.OperandRGB[i];
      env->src_a[i] = unit->Combine.SourceA[i];
      env->op_a[i] = unit->Combine.OperandA[i];
   }
   env->shift_rgb = unit->Combine.ScaleShiftRGB;
   env->shift_a = unit->Combine.ScaleShiftA;
}

static bool
sis315_uses_constant(const struct sis315_texenv *env)
{
   int i;

   if (env->mode == GL_BLEND)
      return true;
   if (env->mode != GL_COMBINE)
      return false;
   for (i = 0; i < 3; i++)
      if (env->src_rgb[i] == GL_CONSTANT || env->src_a[i] == GL_CONSTANT)
         return true;
   return false;
}

static bool
sis315UpdateTextureUnit(struct gl_context *ctx, int hw_unit)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   const int source = smesa->tmu_source[hw_unit];
   struct gl_texture_object *tObj = ctx->Texture.Unit[source]._Current;
   const struct gl_sampler_object *samp = _mesa_get_samplerobj(ctx, source);

   if (!tObj || !(ctx->Texture._EnabledCoordUnits & (1 << source))) {
      smesa->tex[hw_unit] = NULL;
      return true;
   }

   /* 3D and cube textures are software paths in the ICD as well */
   if ((tObj->Target != GL_TEXTURE_1D && tObj->Target != GL_TEXTURE_2D) ||
       tObj->Image[0][tObj->Attrib.BaseLevel]->Border > 0)
      return false;

   if (!sis315SetTexImages(smesa, tObj, samp))
      return false;

   smesa->tex[hw_unit] = sis315_tex_obj(tObj);
   sis315SetTexUnitRegs(ctx, hw_unit, source, samp);
   return true;
}

/* Combiner words of a stage, crossbar sources from every enabled stage */
static void
sis315UpdateTextureEnv(struct gl_context *ctx, int hw_unit,
                       const struct sis315_texsrc *src, bool *env_used)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   const int source = smesa->tmu_source[hw_unit];
   const struct gl_fixedfunc_texture_unit *unit =
      &ctx->Texture.FixedFuncUnit[source];
   struct sis315_texenv env;
   GLubyte c[4];
   uint32_t packed;

   sis315_texenv_from_gl(unit, &env);
   if (!sis315_texenv_encode_unit(&env, source, src,
                                  &smesa->comb_color[hw_unit],
                                  &smesa->comb_alpha[hw_unit]) &&
       (SIS315_DEBUG & DEBUG_FALLBACKS))
      fprintf(stderr, "sis315: texture env of unit %d approximated\n", source);

   /* One constant colour for both stages (0x8d30, * 255 truncated) */
   if (sis315_uses_constant(&env)) {
      c[0] = CLAMP(unit->EnvColor[0], 0.0f, 1.0f) * 255.0f;
      c[1] = CLAMP(unit->EnvColor[1], 0.0f, 1.0f) * 255.0f;
      c[2] = CLAMP(unit->EnvColor[2], 0.0f, 1.0f) * 255.0f;
      c[3] = CLAMP(unit->EnvColor[3], 0.0f, 1.0f) * 255.0f;
      packed = SIS315_PACK8888(c[3], c[0], c[1], c[2]);
      if (*env_used && packed != smesa->env_color &&
          (SIS315_DEBUG & DEBUG_FALLBACKS))
         fprintf(stderr, "sis315: two texture env colours, stage 0 wins\n");
      if (!*env_used)
         smesa->env_color = packed;
      *env_used = true;
   }
}

/*
 * One layout for all stages of a draw (315 class: one 8a84 bit).  Like the
 * D3D HAL mode 1 swizzles textures used with two stages and keeps a
 * swizzled texture so when it is drawn alone; there is no way back to
 * linear except a texture that cannot be swizzled in the same draw.
 */
static bool
sis315ChooseTexLayout(struct gl_context *ctx, unsigned nstages)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   bool swz = smesa->tex_swizzle == 2 ||
              (smesa->tex_swizzle == 1 && (nstages > 1 || smesa->tex[0]->swizzled));
   unsigned i;

   /* The stipple and smooth point textures are linear (sis315_xtex.c) */
   if (ctx->Polygon.StippleFlag || ctx->Line.StippleFlag ||
       ctx->Point.SmoothFlag)
      swz = false;
   for (i = 0; i < nstages; i++)
      if (!smesa->tex[i]->can_swizzle)
         swz = false;

   for (i = 0; i < nstages; i++) {
      struct sis315_tex_obj *t = smesa->tex[i];

      if (t->swizzled != swz) {
         if (SIS315_DEBUG & DEBUG_DRI)
            fprintf(stderr, "sis315: texture %u %s\n", t->base.Name,
                    swz ? "swizzled" : "linear");
         t->swizzled = swz;
         t->dirty = true;
      }
      if (!sis315UploadTexImages(smesa, t))
         return false;
   }
   smesa->frame.tex_swizzle = swz && nstages;
   return true;
}

/*
 * Both stages; a single enabled GL unit 1 is mapped onto stage 0.  The
 * stage count goes to 0x8b00 [14:12] (sis315UpdateHWState).
 */
void
sis315UpdateTextureState(struct gl_context *ctx)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);
   const unsigned units = ctx->Const.MaxTextureUnits;
   struct sis315_texsrc src;
   bool ok = true, env_used = false;
   unsigned i;

   sis315FlushVertices(smesa);

   smesa->tmu_source[0] = 0;
   smesa->tmu_source[1] = 1;
   if (units > 1 && (ctx->Texture._EnabledCoordUnits & 0x3) == 0x2) {
      smesa->tmu_source[0] = 1;
      smesa->tmu_source[1] = 0;
   }

   smesa->env_color = 0;
   for (i = 0; i < SIS315_MAX_TEXTURES; i++)
      smesa->tex[i] = NULL;
   for (i = 0; i < units && ok; i++)
      ok = sis315UpdateTextureUnit(ctx, i);

   smesa->frame.tex_swizzle = false;
   if (ok && smesa->tex[0])
      ok = sis315ChooseTexLayout(ctx, smesa->tex[1] ? 2 : 1);

   if (!ok) {
      smesa->tex[0] = NULL;
      smesa->tex[1] = NULL;
   }

   smesa->nstages = 0;
   if (smesa->tex[0])
      smesa->nstages = smesa->tex[1] ? 2 : 1;

   for (i = 0; i < SIS315_TEXENV_UNITS; i++) {
      src.stage[i] = -1;
      src.base[i] = 0;
   }
   for (i = 0; i < smesa->nstages; i++) {
      src.stage[smesa->tmu_source[i]] = i;
      src.base[smesa->tmu_source[i]] = smesa->tex[i]->base_format;
   }
   for (i = 0; i < smesa->nstages; i++)
      sis315UpdateTextureEnv(ctx, i, &src, &env_used);

   smesa->dirty |= SIS315_UPLOAD_ALL;
   FALLBACK(smesa, SIS315_FALLBACK_TEXTURE, !ok);
}
