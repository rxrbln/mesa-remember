/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_stream.c
 * Command stream builder and the command sequences of the 310 family, as
 * the vendor ICD emits them in packet mode (docs/sis315 TRACE-NOTES.md).
 */

#include <stdlib.h>

#include "sis315_stream.h"

void
sis315_stream_init(struct sis315_stream *s)
{
   memset(s, 0, sizeof(*s));
}

void
sis315_stream_fini(struct sis315_stream *s)
{
   free(s->buf);
   free(s->relocs);
   memset(s, 0, sizeof(*s));
}

void
sis315_stream_reset(struct sis315_stream *s)
{
   s->used = 0;
   s->nr_relocs = 0;
   s->oom = false;
}

bool
sis315_stream_reserve(struct sis315_stream *s, unsigned ndw)
{
   unsigned size;
   uint32_t *buf;

   if (s->used + ndw <= s->size)
      return true;

   size = s->size ? s->size * 2 : 4096;
   while (size < s->used + ndw)
      size *= 2;
   buf = realloc(s->buf, size * sizeof(uint32_t));
   if (!buf) {
      s->oom = true;
      return false;
   }
   s->buf = buf;
   s->size = size;
   return true;
}

static bool
sis315_reloc_add(struct sis315_stream *s, unsigned bo, uint32_t offset)
{
   struct sis315_reloc *r;

   if (s->nr_relocs == s->max_relocs) {
      unsigned max = s->max_relocs ? s->max_relocs * 2 : 64;

      r = realloc(s->relocs, max * sizeof(*r));
      if (!r) {
         s->oom = true;
         return false;
      }
      s->relocs = r;
      s->max_relocs = max;
   }

   r = &s->relocs[s->nr_relocs++];
   r->dw = s->used;
   r->bo = bo;
   r->offset = offset;
   r->pad = 0;
   return true;
}

void
sis315_reloc(struct sis315_stream *s, uint32_t reg, unsigned bo,
             uint32_t offset, uint32_t flags)
{
   if (!sis315_stream_reserve(s, 2))
      return;
   s->buf[s->used++] = SIS315_PKT_REG(reg);
   if (!sis315_reloc_add(s, bo, offset))
      return;
   s->buf[s->used++] = flags;
}

unsigned
sis315_burst_begin(struct sis315_stream *s)
{
   const unsigned start = s->used;

   sis315_out(s, SIS315_PKT_VERTEX);
   sis315_out(s, SIS315_PKT_LEN(0));
   return start;
}

uint32_t *
sis315_burst_alloc(struct sis315_stream *s, unsigned ndw)
{
   uint32_t *p;

   if (!sis315_stream_reserve(s, ndw))
      return NULL;
   p = s->buf + s->used;
   s->used += ndw;
   return p;
}

/* SiSPktRdrEndPrimitive: patch the length, pad to 64 bit */
void
sis315_burst_end(struct sis315_stream *s, unsigned start)
{
   if (s->oom)
      return;
   s->buf[start + 1] = SIS315_PKT_LEN(s->used - start - 2);
   sis315_pad(s, 2);
}

unsigned
sis315_idx_begin(struct sis315_stream *s, uint32_t stride, uint32_t prim,
                 unsigned bo, uint32_t offset, unsigned *count_dw)
{
   sis315_reg(s, SIS315_REG_VTX_STRIDE, stride);
   *count_dw = s->used - 1;
   sis315_reg(s, SIS315_REG_PRIM, prim);
   sis315_reloc(s, SIS315_REG_VB_ADDR, bo, offset, 0);
   sis315_reg(s, SIS315_REG_VB_CTL, SIS315_VB_CTL_INDEXED);
   sis315_reg(s, SIS315_REG_VB_MODE, 1);
   return sis315_burst_begin(s);
}

void
sis315_idx_end(struct sis315_stream *s, unsigned start, unsigned count_dw,
               unsigned n)
{
   if (s->oom)
      return;
   s->buf[count_dw] |= n;
   sis315_burst_end(s, start);
}

void
sis315_emit_packet_mode(struct sis315_stream *s, uint32_t stride)
{
   sis315_reg(s, SIS315_REG_VB_MODE, 0);
   sis315_reg(s, SIS315_REG_VTX_STRIDE, stride);
}

void
sis315_emit_indexed(struct sis315_stream *s, const struct sis315_chip *chip,
                    uint32_t stride, uint32_t prim, unsigned bo,
                    uint32_t offset, const uint16_t *idx, unsigned n)
{
   unsigned i, k, m, start, count_dw;

   for (i = 0; i < n; i += m) {
      m = n - i < SIS315_IDX_MAX ? n - i : SIS315_IDX_MAX;
      start = sis315_idx_begin(s, stride, prim, bo, offset, &count_dw);
      if (!sis315_stream_reserve(s, (m + 1) / 2))
         return;
      for (k = 0; k < m; k++)
         sis315_idx_put(s, k, idx[i + k]);
      sis315_idx_end(s, start, count_dw, m);
      sis315_emit_end_list(s, chip);
   }
   sis315_emit_packet_mode(s, stride);
}

unsigned
sis315_burst_next(struct sis315_stream *s, const struct sis315_chip *chip,
                  unsigned start, uint32_t prim)
{
   sis315_burst_end(s, start);
   sis315_emit_end_list(s, chip);
   sis315_reg(s, SIS315_REG_PRIM, prim);
   return sis315_burst_begin(s);
}

void
sis315_pad(struct sis315_stream *s, unsigned n)
{
   while (s->used % n && !s->oom)
      sis315_out(s, SIS315_PKT_NIL);
}

struct sis315_regval {
   uint16_t reg;
   uint32_t val;
};

/* Init310HW3D, TRACED init lists of the two families */
static const struct sis315_regval init_common[] = {
   { 0x8b64, 0x60000000 }, { 0x8b08, 0xf0030000 }, { 0x8b0c, 0xffffffff },
   { 0x8b24, 0xffffffff }, { 0x8b18, 0x07000000 }, { 0x8b20, 0x0c000000 },
   { 0x8b38, 0x00008000 }, { 0x8b3c, 0x04000000 }, { 0x8b5c, 0x00010001 },
   { 0x8b60, 0x00000000 }, { 0x8d30, 0x00000000 },
   { 0x8ba0, 0x00030004 }, { 0x8ba4, 0 }, { 0x8ba8, 0 },
   { 0x8d34, 0x60510500 }, { 0x8d44, 0x18c6a000 },
   { 0x8c00, 0x00030000 }, { 0x8c04, 0 }, { 0x8c08, 0 },
   { 0x8d38, 0x14515400 }, { 0x8d48, 0x18c6a000 },
   { 0x8c60, 0x00030000 }, { 0x8c64, 0 }, { 0x8c68, 0 },
   { 0x8d3c, 0x14515400 }, { 0x8d4c, 0x18c6a000 },
   { 0x8cc0, 0x00030000 }, { 0x8cc4, 0 }, { 0x8cc8, 0 },
   { 0x8d40, 0x14515400 }, { 0x8d50, 0x18c6a000 },
   { 0x9400, 0x00000000 },
};

static const struct sis315_regval init_330_tail[] = {
   { 0x8b9c, 0xfe000031 }, { 0x8a8c, 0x40000000 }, { 0x9900, 0 },
   { 0x8e90, 0xf8000018 }, { 0x8aa4, 0x0000ffff }, { 0x8d78, 0x3f800000 },
   { 0x8d7c, 0x42800000 }, { 0x8d80, 0x3f800000 }, { 0x994c, 0x3f800000 },
   { 0x9940, 0x3f800000 }, { 0x9944, 0 }, { 0x9948, 0 },
};

void
sis315_emit_init(struct sis315_stream *s, const struct sis315_chip *chip)
{
   const bool is330 = sis315_is_330(chip);
   unsigned i;

   sis315_reg(s, SIS315_REG_8A84, is330 ? 0x84060000 : 0x04000000);
   sis315_reg(s, SIS315_REG_ENABLE0, is330 ? 0x203180a4 : 0x001000a0);
   sis315_reg(s, SIS315_REG_ENABLE1, is330 ? 0x06802040 : 0x00592140);
   for (i = 0; i < sizeof(init_common) / sizeof(init_common[0]); i++)
      sis315_reg(s, init_common[i].reg, init_common[i].val);
   sis315_reg(s, SIS315_REG_TNL_9404, is330 ? 0x00135008 : 0x0002a808);
   sis315_reg(s, SIS315_REG_9A00, 0x00004000);
   sis315_reg(s, SIS315_REG_9A04, 0xfffff000);
   sis315_reg(s, SIS315_REG_8B90, is330 ? 0xfe000000 : 0x00f0f0f0);
   sis315_reg(s, SIS315_REG_8B94, 0x0000f0f0);
   sis315_reg(s, SIS315_REG_8B98, 0xf1111f1f);
   if (is330)
      for (i = 0; i < sizeof(init_330_tail) / sizeof(init_330_tail[0]); i++)
         sis315_reg(s, init_330_tail[i].reg, init_330_tail[i].val);

   /* The ICD pulses the cache bits on zero here, not on the init values */
   sis315_emit_end_list(s, chip);
   sis315_emit_clear_cache(s, chip, 0, 0);
}

/* SiS325EndList / SiS330EndList */
void
sis315_emit_end_list(struct sis315_stream *s, const struct sis315_chip *chip)
{
   unsigned i;

   if (sis315_is_330(chip)) {
      sis315_reg(s, SIS315_REG_END_LIST, 3);
      return;
   }
   for (i = 0; i < 4; i++)
      sis315_reg(s, SIS315_REG_END_LIST, 2);
}

/* SiS325ClearCache / SiS330 variant, en0 / en1 = current 0x8b00 / 0x8b04 */
void
sis315_emit_clear_cache(struct sis315_stream *s, const struct sis315_chip *chip,
                        uint32_t en0, uint32_t en1)
{
   unsigned i;

   if (sis315_is_330(chip)) {
      sis315_reg(s, SIS315_REG_ENABLE1, en1);
      for (i = 0; i < 4; i++)
         sis315_reg(s, SIS315_REG_ENABLE0, en0 | 0x00200040);
      sis315_reg(s, SIS315_REG_ENABLE0, en0);
      return;
   }

   sis315_reg(s, SIS315_REG_ENABLE1, en1 | 0x00208000);
   sis315_reg(s, SIS315_REG_ENABLE1, en1);
   for (i = 0; i < 8; i++)
      sis315_reg(s, SIS315_REG_ENABLE0, en0 | 0x40200040);
   sis315_reg(s, SIS315_REG_ENABLE0, en0);
}

static uint32_t
sis315_dstset(const struct sis315_frame *f)
{
   const struct sis315_surface *c = &f->color;

   return (f->rop << 24) |
          ((c->cpp == 2 ? SIS315_DST_RGB565 : SIS315_DST_ARGB8888) << 16) |
          ((c->pitch >> 2) & 0xfff);
}

/* 8b08 bit 27 of Z swizzle mode 2 */
static uint32_t
sis315_zset_swizzle(const struct sis315_frame *f)
{
   return f->z_swizzle > 1 ? SIS315_ZSET_Z_SWIZZLE_MODE : 0;
}

static void
sis315_emit_target(struct sis315_stream *s, const struct sis315_frame *f,
                   uint32_t zset)
{
   const struct sis315_surface *c = &f->color;
   const struct sis315_surface *z = &f->depth;

   sis315_reg(s, SIS315_REG_ZSET, zset | sis315_zset_swizzle(f) |
              (f->has_depth ? (z->pitch >> 2) & 0xfff : 0));
   sis315_reg(s, SIS315_REG_ZMASK, f->zmask);
   if (f->has_depth)
      sis315_reloc(s, SIS315_REG_ZADDR, z->bo, z->offset, 0);
   sis315_reg(s, SIS315_REG_ZMASK, f->zmask);
   if (f->alpha_test)
      sis315_reg(s, SIS315_REG_ALPHA, f->alpha);
   sis315_reg(s, SIS315_REG_DSTSET, sis315_dstset(f));
   sis315_reg(s, SIS315_REG_DSTMASK, f->cmask);
   sis315_reloc(s, SIS315_REG_DSTADDR, c->bo, c->offset, 0);
}

static void
sis315_emit_clipf(struct sis315_stream *s, float y0, float y1, float x0,
                  float x1)
{
   sis315_reg(s, SIS315_REG_CLIPF(0), sis315_fui(y0));
   sis315_reg(s, SIS315_REG_CLIPF(1), sis315_fui(y1));
   sis315_reg(s, SIS315_REG_CLIPF(2), sis315_fui(x0));
   sis315_reg(s, SIS315_REG_CLIPF(3), sis315_fui(x1));
}

/* 8a84 of the frame state: coarse Z mode 1 while drawing, layouts */
static uint32_t
sis315_frame_8a84(const struct sis315_chip *chip, const struct sis315_frame *f)
{
   if (sis315_is_330(chip))
      return 0x84060000;
   return 0x04000000 | (f->cz ? SIS315_8A84_CZ_MODE1 : 0) |
          (f->cz && f->cz_zwrite ? SIS315_8A84_CZ_ZWRITE : 0) |
          (f->tex_swizzle ? SIS315_8A84_TEX_SWIZZLE : 0) |
          (f->z_swizzle ? SIS315_8A84_Z_SWIZZLE : 0);
}

/* 8a84 and the coarse Z images in the ICD's order */
static void
sis315_emit_cz(struct sis315_stream *s, const struct sis315_frame *f,
               uint32_t r8a84)
{
   sis315_reg(s, SIS315_REG_8A84, r8a84);
   sis315_reloc(s, SIS315_REG_CZ_ADDR, f->cz_bo, 0, 0);
   sis315_reg(s, SIS315_REG_CZ_STEREO, 0);
   sis315_reg(s, SIS315_REG_CZ_PITCH, f->cz_pitch << 14 | f->cz_pitch);
   sis315_reg(s, SIS315_REG_CZ_GRID, f->cz_grid);
}

void
sis315_emit_cz_clear(struct sis315_stream *s, const struct sis315_chip *chip,
                     const struct sis315_frame *f)
{
   sis315_emit_cz(s, f, sis315_frame_8a84(chip, f) | SIS315_8A84_CZ_ZWRITE);
   sis315_reg(s, SIS315_REG_CZ_CLEAR, SIS315_CZ_CLEAR_TRIGGER);
   sis315_emit_end_list(s, chip);
}

void
sis315_emit_frame(struct sis315_stream *s, const struct sis315_chip *chip,
                  const struct sis315_frame *f)
{
   const bool is330 = sis315_is_330(chip);
   unsigned i;

   sis315_reg(s, SIS315_REG_8B90, is330 ? 0xfe000000 : 0x00f0f0f0);
   sis315_reg(s, SIS315_REG_8B94, 0x0000f0f0);
   sis315_reg(s, SIS315_REG_8B98, 0xf1111f1f);
   if (is330) {
      sis315_reg(s, SIS315_REG_8B9C, 0xfe000031);
      sis315_reg(s, SIS315_REG_8D78, 0x3f800000);
      sis315_reg(s, SIS315_REG_8D7C, 0x42800000);
      sis315_reg(s, SIS315_REG_8D80, 0x3f800000);
      sis315_reg(s, SIS315_REG_8E90, 0xf8000018);
      sis315_reg(s, SIS315_REG_9900, 0);
      sis315_reg(s, SIS315_REG_8AD4, 0);
      sis315_reg(s, SIS315_REG_8AD8, 0);
      sis315_reg(s, SIS315_REG_8A8C, 0x40000000);
   }
   sis315_reg(s, SIS315_REG_ENABLE0, f->en0);
   sis315_reg(s, SIS315_REG_ENABLE1, f->en1);
   sis315_reg(s, SIS315_REG_8AE4, 0);
   sis315_emit_target(s, f, f->zset);
   if (f->fog_en) {
      sis315_reg(s, SIS315_REG_FOG, f->fog);
      sis315_reg(s, SIS315_REG_FOG_P1, f->fog_p1);
      sis315_reg(s, SIS315_REG_FOG_P0, f->fog_p0);
      sis315_reg(s, SIS315_REG_FOG_DENSITY, f->fog_density);
   }
   if (f->blend_en) {
      sis315_reg(s, SIS315_REG_BLEND, f->blend);
      sis315_reg(s, SIS315_REG_BLEND_COLOR, f->blend_color);
   }
   if (f->stencil_en) {
      sis315_reg(s, SIS315_REG_STENCIL, f->stencil);
      sis315_reg(s, SIS315_REG_STENCIL_OP, f->stencil_op);
   }
   sis315_reg(s, SIS315_REG_CLIP_Y, sis315_clip_range(f->clip_y0, f->clip_y1));
   sis315_reg(s, SIS315_REG_CLIP_X, sis315_clip_range(f->clip_x0, f->clip_x1));
   if (is330)
      sis315_emit_clipf(s, f->clip_y0, f->clip_y1, f->clip_x0, f->clip_x1);
   sis315_reg(s, SIS315_REG_8A84, sis315_frame_8a84(chip, f));
   sis315_reg(s, SIS315_REG_8A88, 0x3f800000);
   if (f->cz) {
      sis315_reloc(s, SIS315_REG_CZ_ADDR, f->cz_bo, 0, 0);
      sis315_reg(s, SIS315_REG_CZ_STEREO, 0);
      sis315_reg(s, SIS315_REG_CZ_PITCH, f->cz_pitch << 14 | f->cz_pitch);
      sis315_reg(s, SIS315_REG_CZ_GRID, f->cz_grid);
      sis315_reg(s, SIS315_REG_8AA4, f->cz_zword);
   }
   if (is330)
      for (i = 0; i < 8; i++)
         sis315_reg(s, SIS315_REG_8D90(i), 0);
}

/* SetTextureRegister, one stage of nstages in use */
void
sis315_emit_texunit(struct sis315_stream *s, const struct sis315_chip *chip,
                    unsigned stage, unsigned nstages,
                    const struct sis315_texunit *t)
{
   const uint32_t base = SIS315_REG_TEX_STAGE(stage);
   uint32_t sel, pitch = 0;
   unsigned l;

   /* [3:0] TRACED: 4 single 315 stage, 1 / 0 with two, 1 on the 330 */
   if (sis315_is_330(chip))
      sel = 1;
   else
      sel = nstages > 1 ? (stage ? 0 : 1) : 4;

   sis315_reg(s, base + SIS315_TEX_CTL, t->ctl | sel);
   sis315_reg(s, base + SIS315_TEX_FILTER, t->filter);
   sis315_reg(s, base + SIS315_TEX_SIZE,
              t->size | (sis315_is_330(chip) ? 0x01000000 : 0));
   sis315_reg(s, base + SIS315_TEX_BORDER, t->border);
   for (l = 0; l < t->nlevels; l++)
      sis315_reloc(s, base + SIS315_TEX_LEVEL(l), t->bo, t->level_offset[l], 0);
   for (l = 0; l < t->nlevels; l++) {
      const uint32_t f = sis315_tex_pitch_field(t->pitch[l]);

      if (l & 1) {
         sis315_reg(s, base + SIS315_TEX_PITCH(l), pitch | f);
         pitch = 0;
      } else {
         pitch = f << 16;
      }
   }
   if (t->nlevels & 1)
      sis315_reg(s, base + SIS315_TEX_PITCH(t->nlevels - 1), pitch);
}

/* Stages without texture: level 0 at the kernel scratch page */
void
sis315_emit_texunit_unused(struct sis315_stream *s, unsigned stage)
{
   sis315_reloc(s, SIS315_REG_TEX_STAGE(stage) + SIS315_TEX_LEVEL(0),
                SIS315_RELOC_NO_BO, 0, 0);
}

/* TRACED 330 MODULATE block, the 0x8db0 layout is OPEN */
static const struct sis315_regval texenv_330[] = {
   { 0x8db0, 0x00002101 }, { 0x8db4, 0x0a068080 },
   { 0x8df0, 0x00002101 }, { 0x8df4, 0x0a068080 },
   { 0x8db8, 0x00000000 }, { 0x8dbc, 0x00008080 },
   { 0x8df8, 0x00000000 }, { 0x8dfc, 0x00008080 },
};

void
sis315_emit_texenv(struct sis315_stream *s, const struct sis315_chip *chip,
                   unsigned nstages, uint32_t env_color, const uint32_t *color,
                   const uint32_t *alpha)
{
   unsigned i;

   if (sis315_is_330(chip)) {
      for (i = 0; i < sizeof(texenv_330) / sizeof(texenv_330[0]); i++)
         sis315_reg(s, texenv_330[i].reg, texenv_330[i].val);
      return;
   }

   sis315_reg(s, SIS315_REG_TEXENV_COLOR, env_color);
   for (i = 0; i < nstages; i++) {
      sis315_reg(s, SIS315_REG_TEXCOMB_COLOR(i), color[i]);
      sis315_reg(s, SIS315_REG_TEXCOMB_ALPHA(i), alpha[i]);
   }
}

void
sis315_emit_vtxfmt(struct sis315_stream *s, const struct sis315_chip *chip,
                   uint32_t prim, const struct sis315_vtxfmt *fmt)
{
   unsigned i;

   if (sis315_is_330(chip)) {
      sis315_reg(s, SIS315_REG_8A84, 0x84060000);
      sis315_reg(s, SIS315_REG_PRIM, prim);
      sis315_reg(s, SIS315_REG_8AA8, 0);
   } else {
      sis315_reg(s, SIS315_REG_PRIM, prim);
   }
   sis315_reg(s, SIS315_REG_VTX_8ADC, 0);
   sis315_reg(s, SIS315_REG_VTX_STRIDE, fmt->stride);
   sis315_reg(s, SIS315_REG_VTX_MASK, fmt->mask);
   for (i = 0; i < fmt->nslots; i++)
      sis315_reg(s, SIS315_REG_VTX_SLOT0 + 4 * i, fmt->slot[i]);
}

/* SiSClearRegion3D: no tests, colour and Z/stencil through the masks */
void
sis315_emit_clear3d(struct sis315_stream *s, const struct sis315_chip *chip,
                    const struct sis315_frame *f, const struct sis315_clear3d *c)
{
   const bool is330 = sis315_is_330(chip);
   const bool zs = c->zmask != 0;
   const float x0 = c->x, y0 = c->y, x1 = c->x + c->w, y1 = c->y + c->h;
   const uint32_t z = sis315_fui(c->depth);
   const struct sis315_surface *dst = &f->color;
   uint32_t en1, *v;
   unsigned start, i;

   if (is330) {
      sis315_reg(s, SIS315_REG_8A8C, 0x40000000);
      sis315_reg(s, SIS315_REG_8A84, 0x84060000);
   }

   en1 = is330 ? 0x06006040 : 0x00596140;
   if (zs && c->zmask != 0xffffffff)
      en1 |= SIS315_EN1_ZMASK;
   sis315_reg(s, SIS315_REG_ENABLE0,
              zs ? SIS315_EN0_Z_WRITE | SIS315_EN0_STENCIL : 0);
   sis315_reg(s, SIS315_REG_ENABLE1, en1);

   sis315_reg(s, SIS315_REG_DSTSET, (SIS315_ROP_COPY << 24) |
              ((dst->cpp == 2 ? SIS315_DST_RGB565 : SIS315_DST_ARGB8888) << 16) |
              ((dst->pitch >> 2) & 0xfff));
   sis315_reloc(s, SIS315_REG_DSTADDR, dst->bo, dst->offset, 0);
   if (zs && f->cz)
      sis315_emit_cz(s, f, sis315_frame_8a84(chip, f) | SIS315_8A84_CZ_ZWRITE);
   if (zs && f->has_depth) {
      sis315_reg(s, SIS315_REG_ZSET, 0xf0000000 | (f->zset & 0x00070000) |
                 sis315_zset_format(chip, f->zfmt) | sis315_zset_swizzle(f) |
                 ((f->depth.pitch >> 2) & 0xfff));
      sis315_reloc(s, SIS315_REG_ZADDR, f->depth.bo, f->depth.offset, 0);
   }
   sis315_reg(s, SIS315_REG_DSTMASK, c->color ? c->cmask : 0);
   if (zs)
      sis315_reg(s, SIS315_REG_ZMASK, c->zmask);
   if (zs) {
      sis315_reg(s, SIS315_REG_STENCIL, 0x07000000 | (c->stencil << 8) | 0xff);
      sis315_reg(s, SIS315_REG_STENCIL_OP, 0x00222000);
   }

   /* The ICD clips at y + h / x + w, the kernel checks the inclusive range */
   sis315_reg(s, SIS315_REG_CLIP_Y, sis315_clip_range(c->y, c->y + c->h - 1));
   sis315_reg(s, SIS315_REG_CLIP_X, sis315_clip_range(c->x, c->x + c->w - 1));
   if (is330) {
      sis315_emit_clipf(s, y0, y1, x0, x1);
      sis315_reg(s, SIS315_REG_8AA8, 0);
   }
   sis315_reg(s, SIS315_REG_VTX_MASK, 0xf);
   sis315_reg(s, SIS315_REG_VTX_SLOT0, 0x6210);
   sis315_reg(s, SIS315_REG_PRIM, sis315_clear_prim_word(chip));
   sis315_reg(s, SIS315_REG_VTX_8ADC, 0x48);
   sis315_reg(s, SIS315_REG_VTX_STRIDE, 0x00400000);

   start = sis315_burst_begin(s);
   v = sis315_burst_alloc(s, 24);
   if (v) {
      const float xy[6][2] = {
         { x1, y0 }, { x0, y0 }, { x0, y1 }, { x1, y0 }, { x1, y1 }, { x0, y1 },
      };

      for (i = 0; i < 6; i++) {
         *v++ = sis315_fui(xy[i][0]);
         *v++ = sis315_fui(xy[i][1]);
         *v++ = z;
         *v++ = c->argb;
      }
   }
   sis315_burst_end(s, start);
   sis315_emit_end_list(s, chip);
   sis315_emit_clear_cache(s, chip, f->en0, f->en1);
}

static uint32_t *
sis315_bitmap_vertex(uint32_t *v, const struct sis315_bitmap *b, float x,
                     float y, float s, float t)
{
   *v++ = sis315_fui(x);
   *v++ = sis315_fui(y);
   *v++ = sis315_fui(b->z);
   *v++ = sis315_fui(1.0f);
   *v++ = b->color;
   if (b->spec)
      *v++ = b->specular;
   *v++ = sis315_fui(s);
   *v++ = sis315_fui(t);
   return v;
}

/*
 * SetBitmapTex, two triangles (bottom left, top left, top right / bottom
 * left, top right, bottom right), end of list, cache clear, UnSetBitmapTex
 * 8b00 / 8b04 / 8a84; the texture stage comes back with the next state.
 */
void
sis315_emit_bitmap(struct sis315_stream *s, const struct sis315_chip *chip,
                   const struct sis315_frame *f, const struct sis315_bitmap *b)
{
   const bool is330 = sis315_is_330(chip);
   const uint32_t r8a84 = is330 ? 0x84060000 : 0x04000000;
   const uint32_t stage = SIS315_REG_TEX_STAGE(0);
   struct sis315_vtxfmt fmt;
   unsigned start;
   uint32_t *v;

   /* The ICD ORs bit 12 into [14:12], 0x3000 with two stages (TRACED) */
   sis315_reg(s, SIS315_REG_ENABLE0,
              (f->en0 & ~(SIS315_EN0_TEX_A | SIS315_EN0_CULL |
                          SIS315_EN0_STAGES(7))) |
              SIS315_EN0_TEX_B | SIS315_EN0_STAGES(1));
   sis315_reg(s, SIS315_REG_ENABLE1, f->en1 | 0x10000000);
   sis315_reg(s, SIS315_REG_DSTSET, sis315_dstset(f));
   sis315_reloc(s, SIS315_REG_DSTADDR, f->color.bo, f->color.offset, 0);
   /* The bitmap texture is linear, Z keeps its layout */
   sis315_reg(s, SIS315_REG_8A84, (r8a84 & 0xe7ffffff) | (is330 ? 0x60000 : 0) |
              (!is330 && f->z_swizzle ? SIS315_8A84_Z_SWIZZLE : 0));
   sis315_reg(s, stage + SIS315_TEX_CTL, (SIS315_BITMAP_TEXFMT << 24) |
              SIS315_WRAP_S_REPEAT | SIS315_WRAP_T_REPEAT | (is330 ? 1 : 4));
   sis315_reg(s, stage + SIS315_TEX_FILTER, 0);
   sis315_reg(s, stage + SIS315_TEX_SIZE, (b->texw << 12) | b->texh |
              (is330 ? 0x01000000 : 0));

   /* T1 layout as traced; T1 + specular is the textured fog triangle's */
   sis315_vtxfmt_init(chip, 1, b->spec, &fmt);
   if (!b->spec) {
      fmt.mask = 0x7f;
      fmt.slot[0] = 0x09863210;
      fmt.stride = 7u << 20;
      fmt.dwords = 7;
   }
   sis315_reg(s, SIS315_REG_VTX_MASK, fmt.mask);
   sis315_reg(s, SIS315_REG_VTX_SLOT0, fmt.slot[0]);
   if (b->spec)
      sis315_reg(s, SIS315_REG_VTX_SLOT1, fmt.slot[1]);
   sis315_reg(s, SIS315_REG_PRIM, sis315_clear_prim_word(chip));
   sis315_reg(s, SIS315_REG_VTX_8ADC, 0);
   sis315_reg(s, SIS315_REG_VTX_STRIDE, fmt.stride);
   sis315_reg(s, stage + SIS315_TEX_BORDER, 0);
   sis315_reloc(s, stage + SIS315_TEX_LEVEL(0), b->bo, b->offset, 0);
   sis315_reg(s, stage + SIS315_TEX_PITCH(0),
              sis315_tex_pitch_field(b->texw * 2) << 16);
   sis315_reg(s, stage + 0x0c, 0x80808080);
   sis315_reg(s, stage + 0x10, 0);

   start = sis315_burst_begin(s);
   v = sis315_burst_alloc(s, 6 * fmt.dwords);
   if (v) {
      v = sis315_bitmap_vertex(v, b, b->x0, b->ybot, 0.0f, 0.0f);
      v = sis315_bitmap_vertex(v, b, b->x0, b->ytop, 0.0f, b->t1);
      v = sis315_bitmap_vertex(v, b, b->x1, b->ytop, b->s1, b->t1);
      v = sis315_bitmap_vertex(v, b, b->x0, b->ybot, 0.0f, 0.0f);
      v = sis315_bitmap_vertex(v, b, b->x1, b->ytop, b->s1, b->t1);
      sis315_bitmap_vertex(v, b, b->x1, b->ybot, b->s1, 0.0f);
   }
   sis315_burst_end(s, start);
   sis315_emit_end_list(s, chip);
   sis315_emit_clear_cache(s, chip, f->en0, f->en1);

   sis315_reg(s, SIS315_REG_ENABLE0, f->en0);
   sis315_reg(s, SIS315_REG_ENABLE1, f->en1);
   sis315_reg(s, SIS315_REG_8A84, sis315_frame_8a84(chip, f));
}
