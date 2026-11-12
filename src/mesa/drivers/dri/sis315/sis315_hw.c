/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_hw.c
 * Per chip tables and register field encoders of the SiS 310 family.
 */

#include "sis315_hw.h"

/* GetChipVer: families 0x100 / 0x200 have no render paths in the ICD */
static const struct sis315_chip chips[] = {
   { "SiS 310", SIS315_FAMILY_325, 0, false, true },
   { "SiS 315", SIS315_FAMILY_325, 0, false, true },
   { "SiS 315PRO", SIS315_FAMILY_325, 0, false, false },
   { "SiS 640", SIS315_FAMILY_325, 0x402, false, false },
   { "SiS 740", SIS315_FAMILY_325, 0x401, false, false },
   { "SiS 650", SIS315_FAMILY_325, 0x403, false, false },
   { "SiS 651/M650", SIS315_FAMILY_325, 0x403, false, false },
   { "SiS 661", SIS315_FAMILY_325, 0x802, false, false },
   { "SiS 330", SIS315_FAMILY_330, 0x800, false, false },
   { "SiS 660", SIS315_FAMILY_330, 0x801, false, false },
   { "SiS 760", SIS315_FAMILY_330, 0x803, false, false },
   { "SiS 310 family (unknown, as 315PRO)", SIS315_FAMILY_325, 0, false, false },
};

const struct sis315_chip *
sis315_chip_lookup(uint16_t chip, uint8_t variant)
{
   switch (chip) {
   case 0x0310: return &chips[0];
   case 0x0315: return &chips[1];
   case 0x0325: return &chips[2];
   case 0x6325:
      switch (variant) {
      case 1: return &chips[3];
      case 2: return &chips[4];
      case 3: return &chips[5];
      case 4: return &chips[6];
      default: return &chips[8];
      }
   case 0x0661: return &chips[7];
   case 0x0330: return &chips[8];
   case 0x6330: return &chips[9];
   case 0x0760: return &chips[10];
   default: return &chips[11];
   }
}

void
sis315_vtxfmt_init(const struct sis315_chip *chip, unsigned ntex, bool spec,
                   struct sis315_vtxfmt *fmt)
{
   uint8_t ids[16];
   unsigned n = 0, i, listed;

   ids[n++] = SIS315_VC_X;
   ids[n++] = SIS315_VC_Y;
   ids[n++] = SIS315_VC_Z;
   ids[n++] = SIS315_VC_RHW;
   ids[n++] = SIS315_VC_DIFFUSE;
   if (spec)
      ids[n++] = SIS315_VC_SPECULAR;

   memset(fmt, 0, sizeof(*fmt));
   if (sis315_is_660(chip) && !spec && ntex <= 1) {
      /* TRACED: s/t ids 8 9 always listed, stage 0 data in c d */
      ids[n] = SIS315_VC_S0;
      ids[n + 1] = SIS315_VC_T0;
      listed = n + 2;
      if (ntex) {
         ids[listed++] = SIS315_VC_660_S0;
         ids[listed++] = SIS315_VC_660_T0;
         n += 2;
      } else {
         ids[listed++] = 0;
      }
      fmt->nslots = 4;
   } else {
      for (i = 0; i < ntex; i++) {
         ids[n++] = i ? SIS315_VC_S1 : SIS315_VC_S0;
         ids[n++] = i ? SIS315_VC_T1 : SIS315_VC_T0;
      }
      listed = n;
      fmt->nslots = 2;
   }

   for (i = 0; i < listed; i++)
      fmt->slot[i / 8] |= (uint32_t) ids[i] << (4 * (i % 8));

   fmt->dwords = n;
   fmt->mask = (1u << n) - 1;
   fmt->stride = (uint32_t) n << 20;
}

uint32_t
sis315_prim_word(const struct sis315_chip *chip, enum sis315_prim prim,
                 bool flat, bool cull_bit)
{
   const bool is330 = sis315_is_330(chip);

   switch (prim) {
   case SIS315_PRIM_POINTS:
      return is330 ? 0x10000420 : 0x10000020;
   case SIS315_PRIM_LINES:
      return (is330 ? 0x00000424 : 0x00000a24) |
             (flat ? 0x20000000 : 0x40000000);
   default:
      return (is330 ? 0x01b00408 : 0x01b04088) |
             (flat ? 0x30000000 : 0x40000000) |
             (cull_bit ? 0x80000000 : 0);
   }
}

uint32_t
sis315_clear_prim_word(const struct sis315_chip *chip)
{
   return sis315_is_330(chip) ? 0x30000428 : 0x300000a8;
}

uint32_t
sis315_zset_format(const struct sis315_chip *chip, enum sis315_zfmt z,
                   bool stencil)
{
   if (z != SIS315_Z24S8)
      return 0;
   if (sis315_is_330(chip))
      return 0x01800000 | (stencil ? 0x00700000 : 0);
   return 0x00800000 | (stencil ? 0x00300000 : 0);
}

uint32_t
sis315_en0_base(const struct sis315_chip *chip, unsigned cpp, bool dither)
{
   const uint32_t d = (dither && cpp == 2) ? SIS315_EN0_DITHER : 0;

   return (sis315_is_330(chip) ? 0x20210084 : 0x000000a0) | d;
}

uint32_t
sis315_en1_base(const struct sis315_chip *chip)
{
   return sis315_is_330(chip) ? 0x06802040 : 0x02592140;
}
