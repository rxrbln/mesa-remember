/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pcx_ioctl.c
 * Renders: a scene per frame in a rotated PARAM / TSP bo set, submitted
 * at SwapBuffers, front buffer flushes, glFinish, CPU access to the colour
 * buffer and when a parameter memory runs full; clears by the background
 * object.
 */

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "main/context.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/macros.h"
#include "main/state.h"
#include "swrast/swrast.h"
#include "util/u_endian.h"

#include "drm-uapi/pcx_drm.h"
#include "pcx_context.h"
#include "pcx_ioctl.h"
#include "pcx_state.h"

bool
pcxInitParamSets(struct pcx_context *pmesa)
{
   struct pcx_screen *screen = pmesa->screen;
   unsigned i;

   pmesa->nsets = MAX2(screen->banks, 1);
   pmesa->sets = calloc(pmesa->nsets, sizeof(*pmesa->sets));
   if (!pmesa->sets)
      return false;
   for (i = 0; i < pmesa->nsets; i++) {
      struct pcx_param_set *set = &pmesa->sets[i];

      set->param = pcx_bo_create(&screen->bom, PCX_PARAM_PLANE_BYTES,
                                 PCX_GEM_DOMAIN_PARAM, 0, PCX_PARAM_REGION_BYTES);
      set->tsp = pcx_bo_create(&screen->bom, PCX_TSP_BYTES, PCX_GEM_DOMAIN_LOCAL,
                               PCX_GEM_LOCAL_TSP, 0);
      if (!set->param || !set->tsp)
         return false;
      set->isp = pcx_bo_map(set->param);
      set->tspmap = pcx_bo_map(set->tsp);
      if (!set->isp || !set->tspmap || set->tsp->offset + PCX_TSP_BYTES > screen->tsp_limit)
         return false;
   }
   return true;
}

void
pcxFiniParamSets(struct pcx_context *pmesa)
{
   unsigned i;

   for (i = 0; i < pmesa->nsets; i++) {
      pcx_bo_reference(&pmesa->sets[i].param, NULL);
      pcx_bo_reference(&pmesa->sets[i].tsp, NULL);
   }
   free(pmesa->sets);
   pmesa->sets = NULL;
   for (i = 0; i < pmesa->nscene_bos; i++)
      pcx_bo_reference(&pmesa->scene_bos[i], NULL);
   free(pmesa->scene_bos);
   pmesa->scene_bos = NULL;
   pmesa->nscene_bos = 0;
}

void
pcxSceneRefBo(struct pcx_context *pmesa, struct pcx_bo *bo)
{
   if (pmesa->nscene_bos == pmesa->scene_bos_cap) {
      const unsigned cap = pmesa->scene_bos_cap ? 2 * pmesa->scene_bos_cap : 16;
      struct pcx_bo **n = realloc(pmesa->scene_bos, cap * sizeof(*n));

      if (!n)
         return;
      pmesa->scene_bos = n;
      pmesa->scene_bos_cap = cap;
   }
   pmesa->scene_bos[pmesa->nscene_bos] = NULL;
   pcx_bo_reference(&pmesa->scene_bos[pmesa->nscene_bos++], bo);
}

bool
pcxSceneOpen(struct pcx_context *pmesa)
{
   struct pcx_renderbuffer *rb = pmesa->draw_rb;
   struct pcx_param_set *set;
   struct pcx_buffers buf;

   if (pmesa->scene_open)
      return true;
   if (!rb || !rb->bo || pmesa->lost)
      return false;
   set = &pmesa->sets[pmesa->cur];
   if (set->seqno) {
      pcx_bo_wait(set->param, 0);
      pcx_bo_wait(set->tsp, 0);
   }
   buf.isp = set->isp;
   buf.isp_dwords = PCX_PARAM_PLANE_BYTES / 4;
   buf.region_dwords = PCX_PARAM_REGION_BYTES / 4;
   buf.slot_dwords = 0;
   buf.tsp = set->tspmap;
   buf.tsp_dwords = PCX_TSP_BYTES / 4;
   buf.tsp_tag_base = set->tsp->offset >> 3;
   if (!pcx_scene_begin(&pmesa->scene, &buf, rb->base.Base.Width,
                        rb->base.Base.Height))
      return false;
   pcx_scene_set_clear(&pmesa->scene, pmesa->clear_pending, pmesa->clear_rgb);
   if (pmesa->fog_on)
      pcx_scene_set_fog(&pmesa->scene, pmesa->fog_amount, pmesa->fog_rgb);
   pmesa->scene_open = true;
   pmesa->scene_gen++;
   pmesa->scene_polarity = 0;
   pmesa->scene_filter = -1;
   return true;
}

static uint32_t
target_format(const struct pcx_context *pmesa, const struct pcx_renderbuffer *rb)
{
   uint32_t f = rb->cpp == 4 ? PCX_FMT_8888 :
                rb->base.Base.Format == MESA_FORMAT_B5G5R5X1_UNORM ? PCX_FMT_555 : PCX_FMT_565;

   if (rb->cpp == 2 && pmesa->glCtx.Color.DitherFlag)
      f |= PCX_PACK_DITHER;
   /* the Mac build's byte order values (INFERRED / SOURCE) */
   if (UTIL_ARCH_BIG_ENDIAN)
      f |= rb->cpp == 4 ? (PCX_PACK_RB_SWAP | PCX_PACK_ENDIAN_SWAP) : PCX_PACK_BE_SWAP;
   return f;
}

static void
submit(struct pcx_context *pmesa, const struct pcx_render_info *info)
{
   struct pcx_screen *screen = pmesa->screen;
   struct pcx_param_set *set = &pmesa->sets[pmesa->cur];
   struct pcx_renderbuffer *rb = pmesa->draw_rb;
   struct drm_pcx_submit_bo *bos;
   struct drm_pcx_submit sub;
   unsigned i;

   bos = malloc((pmesa->nscene_bos + 1) * sizeof(*bos));
   if (!bos)
      return;
   bos[0].handle = set->tsp->handle;
   bos[0].flags = 0;
   for (i = 0; i < pmesa->nscene_bos; i++) {
      bos[i + 1].handle = pmesa->scene_bos[i]->handle;
      bos[i + 1].flags = 0;
   }

   memset(&sub, 0, sizeof(sub));
   sub.param = set->param->handle;
   sub.regions = (uintptr_t) info->region;
   sub.region_size = info->region_dwords * 4;
   sub.nr_bos = pmesa->nscene_bos + 1;
   sub.bos = (uintptr_t) bos;
   sub.target.handle = rb->bo->handle;
   sub.target.format = target_format(pmesa, rb);
   sub.target.pitch = rb->pitch;
   sub.target.width = rb->base.Base.Width;
   sub.target.height = rb->base.Base.Height;
   sub.target.w = info->width;
   sub.target.h = info->height;
   sub.target.clip_x1 = info->clip_x1;
   sub.state.fog_amount = info->fogamount;
   sub.state.fog_color = info->fogcol & 0x1ffffff;
   sub.state.camera = info->camera;
   if (screen->q.filter_reg)
      sub.state.filter = pmesa->scene_filter >= 0 ? pmesa->scene_filter : PCX_FILTER_BILINEAR;
   sub.state.ieee = pmesa->caps->ieee ? PCX_IEEE_DEFAULT : 0;
   if (info->fogamount && pmesa->fog_custom)
      sub.state.fog_table = (uintptr_t) pmesa->fog_table;

   if (drmIoctl(screen->fd, DRM_IOCTL_PCX_SUBMIT, &sub)) {
      fprintf(stderr, "pcx: SUBMIT of %u region words failed: %s\n",
              info->region_dwords, strerror(errno));
      if (errno != EINTR && errno != EAGAIN && errno != EBUSY && errno != ETIMEDOUT)
         pmesa->lost = errno == ENODEV;
   } else {
      set->seqno = sub.seqno;
      rb->seqno = sub.seqno;
      pmesa->last_seqno = sub.seqno;
   }
   free(bos);

   if (PCX_DEBUG & DEBUG_STATS)
      fprintf(stderr, "pcx: render %ux%u: %u tiles, %u objects, %u passes, "
              "%u region / %u plane / %u TSP dwords\n", info->width, info->height,
              info->tiles, info->objects, info->passes, info->region_dwords,
              info->isp_used, info->tsp_used);
}

void
pcxRenderScene(struct pcx_context *pmesa, bool partial)
{
   struct pcx_render_info info;
   unsigned i;

   if (!pmesa->scene_open) {
      if (!pmesa->clear_pending || !pcxSceneOpen(pmesa))
         return;
   }
   if (pcx_scene_finish(&pmesa->scene, &info))
      submit(pmesa, &info);
   if (partial)
      pmesa->scene.stats.partial++;

   pmesa->scene_open = false;
   pmesa->clear_pending = false;
   pmesa->vset_shadow = pmesa->vset_light = 0;
   pmesa->cur = (pmesa->cur + 1) % pmesa->nsets;
   for (i = 0; i < pmesa->nscene_bos; i++)
      pcx_bo_reference(&pmesa->scene_bos[i], NULL);
   pmesa->nscene_bos = 0;
}

bool
pcxSceneFull(struct pcx_context *pmesa)
{
   if (pmesa->screen->q.overflow_drop)
      return false;
   pcxRenderScene(pmesa, true);
   return pcxSceneOpen(pmesa);
}

void
pcxWaitRenderbuffer(struct pcx_context *pmesa, struct pcx_renderbuffer *rb,
                    GLbitfield mode)
{
   if (!rb->bo)
      return;
   if ((pmesa->scene_open || pmesa->clear_pending) && pmesa->draw_rb == rb)
      pcxRenderScene(pmesa, true);
   if (rb->seqno)
      pcx_bo_wait(rb->bo, (mode & GL_MAP_WRITE_BIT) ? 0 : PCX_GEM_WAIT_READ);
}

/*
 * glClear: a whole colour buffer clear replaces the scene so far by the
 * background colour (nothing drawn yet can survive it); scissored clears
 * are rectangles just in front of the background after the earlier
 * geometry was rendered; depth needs nothing but a new scene; stencil,
 * accumulation and the fallbacks' depth buffer by swrast
 */
static void
pcxClear(struct gl_context *ctx, GLbitfield mask)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   GLint cx, cy, cw, ch;
   bool full;

   pcxPrepareRender(pmesa);
   if (pmesa->NewGLState)
      pcxValidateState(ctx);

   if (!_mesa_is_winsys_fbo(fb) || (pmesa->Fallback & (PCX_FALLBACK_DISABLE |
                                                       PCX_FALLBACK_DRAW_BUFFER)) ||
       !pmesa->draw_rb || !pmesa->draw_rb->bo) {
      _swrast_Clear(ctx, mask);
      return;
   }

   cx = fb->_Xmin;
   cy = fb->_Ymin;
   cw = fb->_Xmax - cx;
   ch = fb->_Ymax - cy;
   if (cw <= 0 || ch <= 0)
      return;
   cy = fb->Height - cy - ch;
   full = cx == 0 && cy == 0 && cw == (GLint) fb->Width && ch == (GLint) fb->Height;

   if (fb->_NumColorDrawBuffers == 1 && fb->_ColorDrawBuffers[0] &&
       pcx_renderbuffer(fb->_ColorDrawBuffers[0]) == pmesa->draw_rb) {
      const gl_buffer_index idx = fb->_ColorDrawBufferIndexes[0];
      const unsigned cmask = GET_COLORMASK(ctx->Color.ColorMask, 0) & 0x7;

      if (idx != BUFFER_NONE && (mask & BITFIELD_BIT(idx)) && (cmask == 0x7 || !cmask)) {
         const GLfloat *c = ctx->Color.ClearColor.f;
         GLubyte ub[3];
         uint32_t rgb;
         int j;

         for (j = 0; j < 3; j++) {
            UNCLAMPED_FLOAT_TO_UBYTE(ub[j], c[j]);
            /* 565 / 555 targets truncate: the nearest 5 / 6 bit value, replicated */
            if (pmesa->draw_rb->cpp == 2) {
               const unsigned bits = j == 1 &&
                  pmesa->draw_rb->base.Base.Format == MESA_FORMAT_B5G6R5_UNORM ? 6 : 5;
               const unsigned v = (unsigned) lrintf(CLAMP(c[j], 0.0f, 1.0f) * ((1 << bits) - 1));

               ub[j] = (v << (8 - bits)) | (v >> (2 * bits - 8));
            }
         }
         rgb = ((uint32_t) ub[0] << 16) | ((uint32_t) ub[1] << 8) | ub[2];
         mask &= ~BITFIELD_BIT(idx);
         if (!cmask) {
            /* nothing to write */
         } else if (full) {
            if (pmesa->scene_open)
               pcx_scene_reset(&pmesa->scene);
            pmesa->clear_pending = true;
            pmesa->clear_rgb = rgb;
            if (pmesa->scene_open)
               pcx_scene_set_clear(&pmesa->scene, true, rgb);
         } else {
            if (pmesa->scene_open && !pcx_scene_empty(&pmesa->scene))
               pcxRenderScene(pmesa, true);
            if (pcx_scene_ready(pmesa) &&
                !pcx_rect(&pmesa->scene, cx, cy, cx + cw, cy + ch, PCX_DEPTH_FLOOR, rgb) &&
                pcxSceneFull(pmesa))
               pcx_rect(&pmesa->scene, cx, cy, cx + cw, cy + ch, PCX_DEPTH_FLOOR, rgb);
         }
         if (idx == BUFFER_FRONT_LEFT)
            pmesa->front_buffer_dirty = true;
      }
   }

   /* stencil: the volume count restarts */
   if (mask & BUFFER_BIT_STENCIL) {
      pmesa->nvtris = 0;
      pmesa->vset_shadow = pmesa->vset_light = 0;
      pmesa->vlit = false;
   }

   /* depth alone: later geometry must not be hidden by the earlier */
   if ((mask & BUFFER_BIT_DEPTH) && pmesa->scene_open &&
       !pcx_scene_empty(&pmesa->scene))
      pcxRenderScene(pmesa, true);
   if ((mask & BUFFER_BIT_DEPTH) && !pmesa->soft_depth_used)
      mask &= ~BUFFER_BIT_DEPTH;
   if (mask & BUFFER_BIT_DEPTH)
      pmesa->soft_depth_used = false;
   if (mask)
      _swrast_Clear(ctx, mask);
}

static void
pcxFinish(struct gl_context *ctx)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   struct drm_pcx_wait w;

   pcxRenderScene(pmesa, true);
   ctx->Driver.Flush(ctx, 0);
   if (!pmesa->last_seqno)
      return;
   memset(&w, 0, sizeof(w));
   w.seqno = pmesa->last_seqno;
   drmIoctl(pmesa->screen->fd, DRM_IOCTL_PCX_WAIT, &w);
}

/*
 * glFlush: back buffer rendering stays deferred until the swap, a
 * finish or CPU access (a render keeps no depth); front buffer rendering
 * is rendered and handed to the window system
 */
static void
pcxFlush(struct gl_context *ctx, unsigned gallium_flush_flags)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   __DRIcontext *driContext = pmesa->driContext;

   if (!ctx->DrawBuffer || !_mesa_is_winsys_fbo(ctx->DrawBuffer) ||
       !_mesa_is_front_buffer_drawing(ctx->DrawBuffer))
      return;
   if (pmesa->scene_open || pmesa->clear_pending) {
      pcxRenderScene(pmesa, true);
      pmesa->front_buffer_dirty = true;
   }
   if (pmesa->front_buffer_dirty) {
      __DRIscreen *const screen = pmesa->screen->driScreen;

      if (screen->dri2.loader && screen->dri2.loader->base.version >= 2 &&
          screen->dri2.loader->flushFrontBuffer &&
          driContext->driDrawablePriv &&
          driContext->driDrawablePriv->loaderPrivate) {
         pmesa->front_buffer_dirty = false;
         (*screen->dri2.loader->flushFrontBuffer)(driContext->driDrawablePriv,
                       driContext->driDrawablePriv->loaderPrivate);
      }
   }
}

void
pcxInitIoctlFuncs(struct dd_function_table *functions)
{
   functions->Clear = pcxClear;
   functions->Flush = pcxFlush;
   functions->Finish = pcxFinish;
}
