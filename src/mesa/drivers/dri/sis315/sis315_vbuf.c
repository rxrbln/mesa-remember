/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_vbuf.c
 * Vertex buffer pool of the indexed buffer mode.
 */

#include "main/glheader.h"
#include "main/macros.h"
#include "util/u_endian.h"
#include "util/u_math.h"
#include "util/xmlconfig.h"

#include "sis315_context.h"
#include "sis315_ioctl.h"
#include "sis315_tnlpack.h"
#include "sis315_vbuf.h"

void
sis315VbufInit(struct sis315_context *smesa)
{
   struct sis315_vbuf *vb = &smesa->vbuf;

   memset(vb, 0, sizeof(*vb));
   util_dynarray_init(&vb->bos, NULL);
   vb->cur = ~0u;
   if (smesa->screen->vbuf && sis315_has_vbuf(smesa->chip))
      vb->mode = driQueryOptioni(&smesa->optionCache, "sis315_vbuf");
   /* Up to 1/16 of the video memory in flight */
   vb->max_bos = MAX2(smesa->screen->vram_avail / 16 / SIS315_VBUF_BO_SIZE, 2);
}

void
sis315VbufDestroy(struct sis315_context *smesa)
{
   struct sis315_vbuf *vb = &smesa->vbuf;

   util_dynarray_foreach(&vb->bos, struct sis315_bo *, bo)
      sis315_bo_unref(*bo);
   util_dynarray_fini(&vb->bos);
   free(vb->stage);
}

/* Next pool buffer: an idle one, a new one, else the oldest after its fence */
static bool
sis315VbufNext(struct sis315_context *smesa)
{
   struct sis315_vbuf *vb = &smesa->vbuf;
   struct sis315_bo **bos = vb->bos.data;
   const unsigned n = util_dynarray_num_elements(&vb->bos, struct sis315_bo *);
   const unsigned first = vb->cur == ~0u ? 0 : vb->cur + 1;
   struct sis315_bo *bo;
   unsigned i, k;

   for (i = 0; i < n; i++) {
      k = (first + i) % n;
      if (!sis315_cmdbuf_references(&smesa->cmdbuf, bos[k]) &&
          !sis315_bo_busy(bos[k]))
         goto found;
   }

   if (n < vb->max_bos) {
      bo = sis315_bo_create(&smesa->screen->bom, SIS315_VBUF_BO_SIZE,
                            SIS315_GEM_DOMAIN_VRAM);
      if (bo && sis315_bo_map(bo)) {
         util_dynarray_append(&vb->bos, struct sis315_bo *, bo);
         k = n;
         goto found;
      }
      if (bo)
         sis315_bo_unref(bo);
      if (!n)
         return false;
   }

   k = first % n;
   if (sis315_cmdbuf_references(&smesa->cmdbuf, bos[k]))
      sis315FlushCmdBuf(smesa);
   if (sis315_bo_wait(bos[k], 0))
      return false;

found:
   vb->cur = k;
   vb->used = 0;
   return true;
}

void *
sis315VbufVertices(struct sis315_context *smesa, unsigned n, unsigned vdw)
{
   struct sis315_vbuf *vb = &smesa->vbuf;
   const uint64_t bytes = ((uint64_t) n * vdw * 4 + 15) & ~15ull;
   struct sis315_bo *bo;

   if (!vb->mode || !n || n > 0x10000 || vdw < SIS315_VB_MIN_DWORDS ||
       bytes > SIS315_VBUF_BO_SIZE)
      return NULL;
   /* The open index burst indexes the vertices of the draw before */
   if (vb->open)
      sis315FlushVertices(smesa);
   if (vb->cur == ~0u || vb->used + bytes > SIS315_VBUF_BO_SIZE) {
      if (!sis315VbufNext(smesa))
         return NULL;
   }

   bo = *util_dynarray_element(&vb->bos, struct sis315_bo *, vb->cur);
   vb->bo = bo;
   vb->offset = vb->used;
   vb->vdw = vdw;
   vb->used += bytes;
   if (UTIL_ARCH_BIG_ENDIAN) {
      const unsigned ndw = n * vdw;

      if (vb->stage_size < ndw) {
         uint32_t *p = realloc(vb->stage, ndw * sizeof(uint32_t));

         if (!p)
            return NULL;
         vb->stage = p;
         vb->stage_size = ndw;
      }
      vb->stage_used = ndw;
      return vb->stage;
   }
   return (uint8_t *) bo->map + vb->offset;
}

void
sis315VbufDone(struct sis315_context *smesa)
{
   struct sis315_vbuf *vb = &smesa->vbuf;
   uint32_t *dst;
   unsigned i;

   if (!UTIL_ARCH_BIG_ENDIAN)
      return;
   dst = (uint32_t *) ((uint8_t *) vb->bo->map + vb->offset);
   for (i = 0; i < vb->stage_used; i++)
      dst[i] = util_bswap32(vb->stage[i]);
}

unsigned
sis315_vbuf_tri_indices(unsigned mode, unsigned count)
{
   switch (mode) {
   case GL_TRIANGLES:
      return count - count % 3;
   case GL_QUADS:
      return count / 4 * 6;
   case GL_QUAD_STRIP:
      return count >= 4 ? (count / 2 - 1) * 6 : 0;
   default:
      return count >= 3 ? 3 * (count - 2) : 0;
   }
}

unsigned
sis315_vbuf_inline_vertices(unsigned mode, unsigned count, unsigned strips)
{
   const unsigned l = sis315_vbuf_tri_indices(mode, count);
   const unsigned n = sis315_native_vertices(mode, count);

   if (strips && sis315_native_topo(mode) != SIS315_TOPO_LIST && n && n < l)
      return n;
   return l;
}
