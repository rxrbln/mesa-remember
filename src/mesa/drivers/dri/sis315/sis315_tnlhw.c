/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_tnlhw.c
 * T&L register image of the 310 family as the vendor ICD builds it:
 * SiS325TnLViewport / ModelViewProject / LightSetting, SiSTnLMaterialCW /
 * CCW, G2_GL_MVR_Write / NTR_Write and the 330 variants (TRACE-NOTES
 * "Hardware T&L registers").
 */

#include <math.h>

#include "sis315_tnlhw.h"

#define LOG2E			1.44269504088896340736
#define FLT_MAX_BITS		0x7f7fffffu
#define BIG_330_BITS		0x5f7fffffu	/* 330 light +0x5c, TRACED */
#define VP_330_BIAS		786432.0	/* 1.5 * 2^19, 330 viewport offsets */
#define VP_Y_BIAS		(1.0 / 2048)	/* ICD ctx+0xf4c, TRACED 2^-11 */

/* 0x9a00 [31:20] (both families) and 0x9a04 [9:0] (330) per colour material */
static const uint16_t cm_9a00[] = { 0xaaa, 0xa2a, 0xa8a, 0x2a8, 0x8a2, 0x288 };
static const uint16_t cm_330_9a04[] = { 0x2aa, 0x28a, 0x2a2, 0x0a8, 0x22a, 0x0a0 };

bool
sis315_tnl_default(const struct sis315_chip *chip)
{
   /* 650 / 651 / M650, 661, 660, 760: software T&L (TRACED) */
   if (chip->no_icd_3d)
      return false;
   switch (chip->id) {
   case 0x403: case 0x802: case 0x801: case 0x803:
      return false;
   default:
      return true;
   }
}

static inline void
put(struct sis315_tnl_image *img, uint32_t reg, uint32_t val)
{
   img->reg[img->count] = reg;
   img->val[img->count] = val;
   img->count++;
}

static inline void
putf(struct sis315_tnl_image *img, uint32_t reg, float f)
{
   put(img, reg, sis315_fui(f));
}

static void
put_viewport(const struct sis315_chip *chip, const struct sis315_tnl_params *p,
             struct sis315_tnl_image *img)
{
   if (sis315_is_330(chip)) {
      putf(img, 0x9408, p->vp_w * 0.5f);
      putf(img, 0x940c, VP_330_BIAS + p->vp_x + p->vp_w * 0.5 - 0.5);
      putf(img, 0x9410, -p->vp_h * 0.5f);
      putf(img, 0x9414, VP_330_BIAS + p->buffer_h - p->vp_y - p->vp_h * 0.5 - 0.5);
   } else {
      putf(img, 0x9408, p->vp_w);
      putf(img, 0x940c, p->vp_x - 0.5f);
      putf(img, 0x9410, -p->vp_h);
      putf(img, 0x9414, (double) p->buffer_h - VP_Y_BIAS - p->vp_y - 0.5);
   }
   putf(img, 0x9418, p->depth_far - p->depth_near);
   putf(img, 0x941c, p->depth_near + p->z_offset);
}

/* Clip to [0, w] by scale 0.5 / bias 0.5, on the 330 for z only; normals lit only */
static void
put_matrices(const struct sis315_chip *chip, const struct sis315_tnl_params *p,
             struct sis315_tnl_image *img)
{
   const unsigned biased = sis315_is_330(chip) ? 2 : 0;
   unsigned c, r;

   for (c = 0; c < 4; c++)
      for (r = 0; r < 4; r++) {
         const float *m = p->mvp + c * 4;

         putf(img, 0x95a0 + 4 * (4 * c + r),
              (r < 3 && r >= biased) ? 0.5f * m[r] + 0.5f * m[3] : m[r]);
      }
   for (c = 0; c < 4; c++)
      for (r = 0; r < 3; r++)
         putf(img, 0x95e0 + 4 * (3 * c + r), p->mv[c * 4 + r]);
   if (!p->lighting)
      return;
   for (c = 0; c < 3; c++)
      for (r = 0; r < 3; r++)
         putf(img, 0x9610 + 4 * (3 * c + r), p->mv_inv[r * 4 + c] * p->normal_scale);
}

static uint32_t
mat_alpha(float a)
{
   a = a < 0.0f ? 0.0f : a > 1.0f ? 1.0f : a;
   return (uint32_t) (a * 255.0f) & 0xff;
}

static void
put_rgb255a(struct sis315_tnl_image *img, uint32_t reg, const float *c)
{
   putf(img, reg, c[0] * 255.0f);
   putf(img, reg + 4, c[1] * 255.0f);
   putf(img, reg + 8, c[2] * 255.0f);
   put(img, reg + 12, mat_alpha(c[3]));
}

/* SiSTnLMaterialCW (base 0x9a10) / CCW (base 0x9a60) */
static void
put_material(struct sis315_tnl_image *img, uint32_t base,
             const struct sis315_tnl_material *m)
{
   put_rgb255a(img, base, m->diffuse);
   put_rgb255a(img, base + 0x10, m->ambient);
   put_rgb255a(img, base + 0x20, m->specular);
   put_rgb255a(img, base + 0x30, m->emission);
   putf(img, base + 0x40, m->shininess);
}

static void
normalize3(const float *v, float sign, float *o)
{
   const float l2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
   const float s = l2 > 0.0f ? sign / sqrtf(l2) : 0.0f;

   o[0] = v[0] * s;
   o[1] = v[1] * s;
   o[2] = v[2] * s;
}

static void
put3(struct sis315_tnl_image *img, uint32_t reg, unsigned step, const float *v)
{
   putf(img, reg, v[0]);
   putf(img, reg + step, v[1]);
   putf(img, reg + 2 * step, v[2]);
}

/* SiS325TnLLightSetting: block 0x9b00 + 0x80 n, sparse vectors */
static void
put_light_325(struct sis315_tnl_image *img, unsigned n,
              const struct sis315_tnl_light *l)
{
   const uint32_t b = 0x9b00 + 0x80 * n;
   float d[3];

   if (l->type == SIS315_TNL_LIGHT_DIRECTIONAL) {
      normalize3(l->position, 1.0f, d);
      put3(img, b + 0x18, 8, d);
      put3(img, b + 0x00, 8, l->position);
   } else {
      put3(img, b + 0x00, 8, l->position);
      if (l->type == SIS315_TNL_LIGHT_SPOT) {
         normalize3(l->spot_direction, -1.0f, d);
         put3(img, b + 0x18, 8, d);
         putf(img, b + 0x68, l->spot_cos_cutoff);
         putf(img, b + 0x64, l->spot_exponent);
         put(img, b + 0x6c, 0);
         putf(img, b + 0x70, 1.0f);
      }
      put(img, b + 0x54, FLT_MAX_BITS);
      put3(img, b + 0x58, 4, l->attenuation);
   }
   put3(img, b + 0x30, 4, l->ambient);
   put3(img, b + 0x3c, 4, l->specular);
   put3(img, b + 0x48, 4, l->diffuse);
}

/* SiS330TnLLightSetting: packed block 0x9b00 + 0x60 n (TRACED, untested) */
static void
put_light_330(struct sis315_tnl_image *img, unsigned n,
              const struct sis315_tnl_light *l)
{
   const uint32_t b = 0x9b00 + 0x60 * n;
   float d[3];

   if (l->type == SIS315_TNL_LIGHT_DIRECTIONAL) {
      normalize3(l->position, 1.0f, d);
      put3(img, b + 0x00, 4, d);
      put3(img, b + 0x0c, 4, d);
   } else {
      put3(img, b + 0x00, 4, l->position);
      if (l->type == SIS315_TNL_LIGHT_SPOT) {
         normalize3(l->spot_direction, -1.0f, d);
         put3(img, b + 0x0c, 4, d);
         putf(img, b + 0x50, l->spot_cos_cutoff);
         putf(img, b + 0x4c, l->spot_exponent);
         put(img, b + 0x54, 0);
         putf(img, b + 0x58, 1.0f);
      }
      put(img, b + 0x3c, FLT_MAX_BITS);
      put3(img, b + 0x40, 4, l->attenuation);
      put(img, b + 0x5c, BIG_330_BITS);
   }
   put3(img, b + 0x18, 4, l->ambient);
   put3(img, b + 0x24, 4, l->specular);
   put3(img, b + 0x30, 4, l->diffuse);
}

void
sis315_tnl_build(const struct sis315_chip *chip, const struct sis315_tnl_params *p,
                 struct sis315_tnl_image *img)
{
   const bool is330 = sis315_is_330(chip);
   const unsigned nl = !p->lighting ? 0 :
      p->nlights < SIS315_TNL_MAX_LIGHTS ? p->nlights : SIS315_TNL_MAX_LIGHTS;
   uint32_t r9400, r9a00, r9a04;
   unsigned i;

   img->count = 0;
   if (is330)
      put(img, SIS315_REG_9900, 0);
   put_viewport(chip, p, img);
   put_matrices(chip, p, img);

   /* SiSTnLLightMaterial: two sided puts the GL front set by the front face */
   if (p->lighting && p->two_side) {
      put_material(img, 0x9a60, &p->material[p->front_cw ? 1 : 0]);
      put_material(img, 0x9a10, &p->material[p->front_cw ? 0 : 1]);
   } else {
      put_material(img, 0x9a10, &p->material[0]);
   }

   /* 0x9400 / 0x9a00 / 0x9a04 compositions TRACED, bit roles INFERRED */
   r9400 = 0x20;
   if (p->lighting)
      r9400 |= 0x84 | (p->separate_specular ? 0 : 0x02) | (p->two_side ? 0x19 : 0);
   else if (p->vtx_specular)
      r9400 |= 0x80;
   if (is330)
      r9400 &= ~0x20u;

   if (p->lighting) {
      r9a00 = ((uint32_t) cm_9a00[p->colormat] << 20) | 0x400 |
              (p->local_viewer ? 0x1000 : 0) | (p->normalize ? 0x2000 : 0) |
              (p->colormat != SIS315_TNL_CM_NONE ? 0x4000 : 0) |
              ((1u << nl) - 1);
      r9a04 = is330 ? cm_330_9a04[p->colormat] : 0;
      for (i = 0; i < nl; i++)
         r9a04 |= (uint32_t) p->light[i].type << (30 - 2 * i);
   } else {
      r9a00 = 0x4000 | (p->vtx_specular ? 0x8000 : 0);
      r9a04 = 0xfffff000;
   }
   switch (p->fog) {
   case SIS315_TNL_FOG_LINEAR: r9a00 |= 0x7u << 17; break;
   case SIS315_TNL_FOG_EXP:    r9a00 |= 0x3u << 17; break;
   case SIS315_TNL_FOG_EXP2:   r9a00 |= 0x5u << 17; break;
   default: break;
   }

   put(img, SIS315_REG_TNL_9400, r9400);
   put(img, SIS315_REG_TNL_9404, is330 ? 0x00135008 : 0x0002a808);
   put(img, SIS315_REG_9A00, r9a00);
   put(img, SIS315_REG_9A04, r9a04);

   putf(img, 0x9a54, p->fog == SIS315_TNL_FOG_LINEAR ? p->fog_end : 0.0f);
   putf(img, 0x9a58, p->fog != SIS315_TNL_FOG_LINEAR ? 0.0f :
        p->fog_end != p->fog_start ? 1.0f / (p->fog_end - p->fog_start) : 1.0f);
   putf(img, 0x9a5c, p->fog == SIS315_TNL_FOG_EXP ? -p->fog_density * LOG2E :
        p->fog == SIS315_TNL_FOG_EXP2 ?
        -p->fog_density * p->fog_density * LOG2E : 0.0f);
   put3(img, 0x9aa4, 4, p->model_ambient);

   for (i = 0; i < nl; i++) {
      if (is330)
         put_light_330(img, i, &p->light[i]);
      else
         put_light_325(img, i, &p->light[i]);
   }
}

unsigned
sis315_tnl_emit(struct sis315_stream *s, const struct sis315_tnl_image *img,
                struct sis315_tnl_shadow *shadow)
{
   unsigned i, n = 0;

   for (i = 0; i < img->count; i++) {
      const unsigned k = (img->reg[i] - SIS315_TNL_REG_FIRST) / 4;

      if (shadow->valid[k] && shadow->val[k] == img->val[i])
         continue;
      sis315_reg(s, img->reg[i], img->val[i]);
      shadow->val[k] = img->val[i];
      shadow->valid[k] = 1;
      n++;
   }
   return n;
}

static void
shadow_set(struct sis315_tnl_shadow *shadow, uint32_t reg, uint32_t val)
{
   const unsigned k = (reg - SIS315_TNL_REG_FIRST) / 4;

   shadow->val[k] = val;
   shadow->valid[k] = 1;
}

void
sis315_tnl_emit_leave(struct sis315_stream *s, const struct sis315_chip *chip,
                      struct sis315_tnl_shadow *shadow)
{
   unsigned i;

   if (!sis315_is_330(chip)) {
      /* TRACED at the ICD's switch to software T&L in a stream */
      sis315_reg(s, SIS315_REG_TNL_9400, 0x20);
      shadow_set(shadow, SIS315_REG_TNL_9400, 0x20);
      return;
   }

   /* SiS330DisableTnL: identity 0x95a0 and normal matrices (STATIC) */
   for (i = 0; i < 16; i++) {
      const uint32_t v = (i % 5) ? 0 : 0x3f800000;

      sis315_reg(s, 0x95a0 + 4 * i, v);
      shadow_set(shadow, 0x95a0 + 4 * i, v);
   }
   for (i = 0; i < 9; i++) {
      const uint32_t v = (i % 4) ? 0 : 0x3f800000;

      sis315_reg(s, 0x9610 + 4 * i, v);
      shadow_set(shadow, 0x9610 + 4 * i, v);
   }
}

void
sis315_tnl_shadow_init(const struct sis315_chip *chip,
                       struct sis315_tnl_shadow *shadow)
{
   memset(shadow, 0, sizeof(*shadow));
   shadow_set(shadow, SIS315_REG_TNL_9400, 0);
   shadow_set(shadow, SIS315_REG_TNL_9404,
              sis315_is_330(chip) ? 0x00135008 : 0x0002a808);
   shadow_set(shadow, SIS315_REG_9A00, 0x00004000);
   shadow_set(shadow, SIS315_REG_9A04, 0xfffff000);
   if (sis315_is_330(chip))
      shadow_set(shadow, SIS315_REG_9900, 0);
}

void
sis315_tnl_vtxfmt_init(const struct sis315_chip *chip, unsigned flags,
                       unsigned ntex, struct sis315_vtxfmt *fmt)
{
   uint8_t ids[16];
   unsigned n = 0, i;

   (void) chip;
   ids[n++] = SIS315_VC_X;
   ids[n++] = SIS315_VC_Y;
   ids[n++] = SIS315_VC_Z;
   if (flags & SIS315_TNL_VTX_NORMAL) {
      ids[n++] = 0x3;
      ids[n++] = 0x4;
      ids[n++] = 0x5;
   }
   if (flags & SIS315_TNL_VTX_DIFFUSE)
      ids[n++] = SIS315_VC_DIFFUSE;
   if (flags & SIS315_TNL_VTX_SPECULAR)
      ids[n++] = SIS315_VC_SPECULAR;
   for (i = 0; i < ntex; i++) {
      ids[n++] = i ? SIS315_VC_S1 : SIS315_VC_S0;
      ids[n++] = i ? SIS315_VC_T1 : SIS315_VC_T0;
   }

   memset(fmt, 0, sizeof(*fmt));
   for (i = 0; i < n; i++)
      fmt->slot[i / 8] |= (uint32_t) ids[i] << (4 * (i % 8));
   fmt->nslots = 2;
   fmt->dwords = n;
   fmt->mask = (1u << n) - 1;
   fmt->stride = (uint32_t) n << 20;
}

/* ResetRenderState vertex table dword 0 & 0xf801: bit 0 normals (TRACED) */
uint32_t
sis315_tnl_8adc(unsigned flags)
{
   return (flags & SIS315_TNL_VTX_NORMAL) ? 1 : 0;
}

uint32_t
sis315_tnl_prim_word(const struct sis315_chip *chip, enum sis315_prim prim,
                     bool flat, bool cull_bit)
{
   const bool is330 = sis315_is_330(chip);

   switch (prim) {
   case SIS315_PRIM_POINTS:
      return is330 ? 0x11b02020 : 0x11b060a0;
   case SIS315_PRIM_LINES:
      return (is330 ? 0x01b02024 : 0x01b060a4) |
             (flat ? 0x20000000 : 0x40000000);
   default:
      return (is330 ? 0x01b02008 : 0x01b06088) |
             (flat ? 0x30000000 : 0x40000000) |
             (cull_bit ? 0x80000000 : 0);
   }
}

void
sis315_tnl_emit_vtxfmt(struct sis315_stream *s, const struct sis315_chip *chip,
                       uint32_t prim, unsigned flags, const struct sis315_vtxfmt *fmt)
{
   unsigned i;

   if (sis315_is_330(chip)) {
      sis315_reg(s, SIS315_REG_8A84, 0x84060000);
      sis315_reg(s, SIS315_REG_PRIM, prim);
      sis315_reg(s, SIS315_REG_8AA8, 0);
   } else {
      sis315_reg(s, SIS315_REG_PRIM, prim);
   }
   sis315_reg(s, SIS315_REG_VTX_8ADC, sis315_tnl_8adc(flags));
   sis315_reg(s, SIS315_REG_VTX_STRIDE, fmt->stride);
   sis315_reg(s, SIS315_REG_VTX_MASK, fmt->mask);
   for (i = 0; i < fmt->nslots; i++)
      sis315_reg(s, SIS315_REG_VTX_SLOT0 + 4 * i, fmt->slot[i]);
}
