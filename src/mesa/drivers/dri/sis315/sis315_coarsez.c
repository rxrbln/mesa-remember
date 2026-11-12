/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_coarsez.c
 * Coarse Z (vendor ICD mode 1, 315 class, 3D-NOTES "Coarse Z") and the
 * depth / stencil clears.
 *
 * The coarse Z buffer holds one 8 byte entry per 8x4 pixel block.  Like
 * the ICD it starts filled with 0xff bytes (RESET); a full depth clear to
 * 0.0 or 1.0 is the Z fill plus the coarse Z clear 8d5c, a full 3D quad
 * clear takes a RESET buffer along through the engine (both VALID).  Only
 * a VALID buffer is enabled while drawing.  Z written without it (CPU
 * spans, partial or other value fills, glBitmap, a new depth buffer)
 * makes it STALE until the next coarse Z clear or a recreated buffer.
 *
 * Z24S8 clears are 2D fills of stencil << 24 | E7 M17 Z when the stencil
 * byte of the whole buffer is known (stencil_uniform), else the ICD's
 * 3D quad.
 */

#include <string.h>

#include "main/macros.h"

#include "sis315_coarsez.h"
#include "sis315_ioctl.h"
#include "sis315_state.h"

/* New buffer with the ICD's initial content (SiSCreateDDrawCoarseZSurface) */
static bool
sis315CoarseZReset(struct sis315_context *smesa, struct sis315_renderbuffer *drb,
                   const struct sis315_cz_layout *l)
{
   struct sis315_bo *bo = sis315_bo_create(&smesa->screen->bom,
                                           ALIGN(l->size, 4096),
                                           SIS315_GEM_DOMAIN_VRAM);
   void *map = bo ? sis315_bo_map(bo) : NULL;

   sis315_bo_reference(&drb->cz_bo, map ? bo : NULL);
   if (bo)
      sis315_bo_unref(bo);
   drb->cz_state = SIS315_CZ_NONE;
   if (!map)
      return false;

   memset(map, 0xff, l->size);
   drb->cz_pitch = l->pitch;
   drb->cz_grid = l->grid;
   drb->cz_clear = 0;
   drb->cz_zword = smesa->zfmt == SIS315_Z24S8 ? sis315_z24_from_float(1.0f) :
                   0xffff;
   drb->cz_state = SIS315_CZ_RESET;
   return true;
}

void
sis315CoarseZUpdate(struct sis315_context *smesa, struct sis315_renderbuffer *drb,
                    unsigned w, unsigned h, bool new_depth)
{
   struct sis315_cz_layout l;

   if (!smesa->coarse_z || !sis315_cz_layout(w, h, &l)) {
      sis315_bo_reference(&drb->cz_bo, NULL);
      drb->cz_state = SIS315_CZ_NONE;
      return;
   }
   if (!drb->cz_bo || drb->cz_grid != l.grid || drb->cz_bo->size < l.size)
      sis315CoarseZReset(smesa, drb, &l);
   else if (new_depth)
      sis315CoarseZStale(drb);
}

/* SiSClearCoarseZ after the Z fill: the buffer is VALID with cz_clear */
static bool
sis315CoarseZClear(struct sis315_context *smesa, struct sis315_renderbuffer *drb)
{
   struct sis315_bo *bos[3] = { smesa->draw_rb->bo, drb->bo, drb->cz_bo };

   if (!sis315BeginBatch(smesa, bos, 3, 32) ||
       !sis315SetupTargets(smesa, &smesa->frame) || !smesa->frame.cz)
      return false;
   sis315_emit_cz_clear(&smesa->cmdbuf.s, smesa->chip, &smesa->frame);
   smesa->dirty |= SIS315_UPLOAD_FRAME;
   return !smesa->cmdbuf.s.oom;
}

/* Stencil value v under mask m written to a rectangle */
static void
sis315StencilWritten(struct sis315_renderbuffer *drb, bool full, uint8_t m,
                     uint8_t v)
{
   const uint8_t nv = (drb->stencil_value & ~m) | (v & m);

   if (full && (m == 0xff || drb->stencil_uniform)) {
      drb->stencil_uniform = true;
      drb->stencil_value = nv;
   } else if (nv != drb->stencil_value) {
      drb->stencil_uniform = false;
   }
}

bool
sis315ClearDepth(struct sis315_context *smesa, GLbitfield mask,
                 unsigned x, unsigned y, unsigned w, unsigned h)
{
   struct gl_context *ctx = &smesa->glCtx;
   struct sis315_renderbuffer *drb = smesa->depth_rb;
   const bool depth = mask & BUFFER_BIT_DEPTH;
   const bool stencil = mask & BUFFER_BIT_STENCIL;
   const bool full = x == 0 && y == 0 && w == ctx->DrawBuffer->Width &&
                     h == ctx->DrawBuffer->Height;
   const GLfloat d = ctx->Depth.Clear;
   const uint8_t sm = ctx->Stencil.WriteMask[0] & 0xff;
   const uint8_t sv = ctx->Stencil.Clear & 0xff;
   const bool cz = smesa->coarse_z && drb->cz_bo;
   const bool z24 = smesa->zfmt == SIS315_Z24S8;
   uint32_t value = 0, zword = 0, zmask;
   bool fill = false;

   /* The ICD keeps coarse Z through partial clears with the 3D quad */
   if (depth && (full || !cz || drb->cz_state != SIS315_CZ_VALID)) {
      if (!z24) {
         GLuint v;

         CLAMPED_FLOAT_TO_USHORT(v, d);
         value = zword = v;
         fill = true;
      } else if (smesa->zfill &&
                 (stencil ? sm == 0xff : drb->stencil_uniform)) {
         zword = sis315_z24_from_float(d);
         value = (uint32_t) (stencil ? sv : drb->stencil_value) << 24 | zword;
         fill = true;
      }
   }

   /*
    * Z swizzle: 2D fills only of whole 8x4 blocks (D3D HAL Clear), a full
    * clear covers the padding blocks of the allocation
    */
   if (fill && smesa->z_swizzle) {
      if (full) {
         w = ALIGN(w, SIS315_ZSWZ_BLOCK_W);
         h = ALIGN(h, SIS315_ZSWZ_BLOCK_H);
      } else if ((x | w) % SIS315_ZSWZ_BLOCK_W || (y | h) % SIS315_ZSWZ_BLOCK_H) {
         fill = false;
      }
   }

   /* The coarse Z state of the frame block may change */
   smesa->dirty |= SIS315_UPLOAD_FRAME;
   if (fill) {
      if (!sis315Fill(smesa, drb, x, y, w, h, value))
         return false;
      if (stencil)
         sis315StencilWritten(drb, full, 0xff, sv);
      if (cz && full && (d == 0.0f || d == 1.0f)) {
         drb->cz_clear = d == 0.0f ? 0 : 0xffff;
         drb->cz_zword = zword;
         drb->cz_state = SIS315_CZ_VALID;
         if (!sis315CoarseZClear(smesa, drb))
            drb->cz_state = SIS315_CZ_STALE;
      } else {
         sis315CoarseZStale(drb);
      }
      return true;
   }

   /* 3D quad, through coarse Z when VALID or made VALID by a full clear */
   if (cz && depth && full && drb->cz_state != SIS315_CZ_VALID) {
      struct sis315_cz_layout l;

      if (drb->cz_state == SIS315_CZ_STALE &&
          sis315_cz_layout(ctx->DrawBuffer->Width, ctx->DrawBuffer->Height, &l))
         sis315CoarseZReset(smesa, drb, &l);
      if (drb->cz_state == SIS315_CZ_RESET)
         drb->cz_state = SIS315_CZ_VALID;
   }
   zmask = z24 ? (depth ? 0x00ffffff : 0) | (stencil ? (uint32_t) sm << 24 : 0) :
          0xffffffff;
   if (!sis315Clear3D(smesa, false, zmask, x, y, w, h)) {
      sis315CoarseZStale(drb);
      return false;
   }
   if (stencil)
      sis315StencilWritten(drb, full, sm, sv);
   return true;
}
