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
#include "util/os_time.h"
#include "util/u_endian.h"
#include "util/u_math.h"

#include "drm-uapi/pcx_drm.h"
#include "pcx_context.h"
#include "pcx_ioctl.h"
#include "pcx_span.h"
#include "pcx_state.h"
#include "pcx_tex.h"
#include "pcx_tris.h"

/* A TSP bo of bytes below the TSP limit; the old one stays when that fails */
static bool
tsp_resize(struct pcx_context *pmesa, struct pcx_param_set *set, uint32_t bytes)
{
   struct pcx_screen *screen = pmesa->screen;
   struct pcx_bo *bo;
   uint32_t *map, *host;

   bo = pcx_bo_create(&screen->bom, bytes, PCX_GEM_DOMAIN_LOCAL, PCX_GEM_LOCAL_TSP, 0);
   if (!bo)
      return false;
   map = pcx_bo_map(bo);
   if (!map || bo->offset + bytes > screen->tsp_limit) {
      pcx_bo_unref(bo);
      return false;
   }
   host = realloc(set->tsp_host, bytes);
   if (!host) {
      pcx_bo_unref(bo);
      return false;
   }
   set->tsp_host = host;
   pcx_bo_reference(&set->tsp, NULL);
   set->tsp = bo;
   set->tspmap = map;
   set->tsp_bytes = bytes;
   return true;
}

bool
pcxInitParamSets(struct pcx_context *pmesa)
{
   struct pcx_screen *screen = pmesa->screen;
   unsigned i;

   pmesa->nsets = MAX2(screen->banks, 1);
   pmesa->sets = calloc(pmesa->nsets, sizeof(*pmesa->sets));
   if (!pmesa->sets)
      return false;
   pmesa->tsp_want = PCX_TSP_MIN_BYTES;
   for (i = 0; i < pmesa->nsets; i++) {
      struct pcx_param_set *set = &pmesa->sets[i];

      set->param = pcx_bo_create(&screen->bom, screen->plane_bytes,
                                 PCX_GEM_DOMAIN_PARAM, 0, PCX_PARAM_REGION_BYTES);
      if (!set->param || !(set->isp = pcx_bo_map(set->param)) ||
          !tsp_resize(pmesa, set, pmesa->tsp_want))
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
      free(pmesa->sets[i].tsp_host);
   }
   free(pmesa->keep_listed);
   free(pmesa->keep_tex);
   pmesa->keep_listed = NULL;
   pmesa->keep_tex = NULL;
   pmesa->keep_cap = 0;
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

/* GEM_WAIT, timed under PCX_DEBUG=stats */
int
pcxWaitBo(struct pcx_context *pmesa, struct pcx_bo *bo, uint32_t flags)
{
   uint64_t t0;
   int ret;

   if (!(PCX_DEBUG & DEBUG_STATS))
      return pcx_bo_wait(bo, flags);
   t0 = os_time_get_nano();
   ret = pcx_bo_wait(bo, flags);
   pmesa->perf.ns_wait += os_time_get_nano() - t0;
   return ret;
}

/* 16 bit target pixel or 32 bit xRGB as 555 */
static inline uint16_t
pixel555(const uint8_t *p, unsigned cpp, bool x555)
{
   if (cpp == 4) {
      const uint32_t c = p[0] | (p[1] << 8) | (p[2] << 16);

      return ((c >> 9) & 0x7c00) | ((c >> 6) & 0x3e0) | ((c >> 3) & 0x1f);
   } else {
      const uint16_t c = p[0] | (p[1] << 8);

      return x555 ? c & 0x7fff : ((c >> 1) & 0x7fe0) | (c & 0x1f);
   }
}

/*
 * The background object cannot keep the target (board 2026-11-14): a
 * render over a target whose content is not in the scene gets, for every
 * tile it lists, a 555 texture copy of that tile as the background
 * (565 loses the green LSB, 32 bit targets their low bits)
 */
static void
keep_target(struct pcx_context *pmesa)
{
   struct pcx_scene *s = &pmesa->scene;
   struct pcx_renderbuffer *rb = pmesa->draw_rb;
   const unsigned ntiles = s->xtiles * s->ytiles;
   const bool x555 = rb->base.Base.Format == MESA_FORMAT_B5G5R5X1_UNORM;
   struct pcx_bo *keep;
   uint16_t words[PCX_TILE * PCX_TILE];
   unsigned i, n = 0, slot = 0;
   uint8_t *src, *dst;
   uint64_t bytes;

   if (s->clear || !rb || !rb->bo || UTIL_ARCH_BIG_ENDIAN)
      return;
   if (ntiles > pmesa->keep_cap) {
      uint8_t *l = realloc(pmesa->keep_listed, ntiles);
      uint32_t *t;

      if (!l)
         return;
      pmesa->keep_listed = l;
      t = realloc(pmesa->keep_tex, ntiles * sizeof(*t));
      if (!t)
         return;
      pmesa->keep_tex = t;
      pmesa->keep_cap = ntiles;
   }
   pcx_scene_keep_tiles(s, pmesa->keep_listed);
   for (i = 0; i < ntiles; i++)
      n += pmesa->keep_listed[i];
   if (!n)
      return;
   /* local memory only while the render uses it (the scene's reference) */
   bytes = (uint64_t) n * PCX_TILE * PCX_TILE * 2;
   keep = pcx_bo_create(&pmesa->screen->bom, bytes, PCX_GEM_DOMAIN_LOCAL, 0, 0);
   if (!keep && pcxEvictTextures(pmesa, bytes))
      keep = pcx_bo_create(&pmesa->screen->bom, bytes, PCX_GEM_DOMAIN_LOCAL, 0, 0);
   if (!keep)
      return;
   dst = pcx_bo_map(keep);
   if (rb->seqno)
      pcxWaitBo(pmesa, rb->bo, PCX_GEM_WAIT_READ);
   src = pcx_bo_map(rb->bo);
   if (!dst || !src) {
      pcx_bo_unref(keep);
      return;
   }
   pcx_bo_cpu_sync(rb->bo, true, false);
   for (i = 0; i < ntiles; i++) {
      const unsigned x0 = (i % s->xtiles) << PCX_TILE_SHIFT, y0 = (i / s->xtiles) << PCX_TILE_SHIFT;
      unsigned x, y;

      pmesa->keep_tex[i] = 0;
      if (!pmesa->keep_listed[i])
         continue;
      for (y = 0; y < PCX_TILE; y++)
         for (x = 0; x < PCX_TILE; x++) {
            const unsigned px = MIN2(x0 + x, rb->base.Base.Width - 1);
            const unsigned py = MIN2(y0 + y, rb->base.Base.Height - 1);

            words[pcx_twiddle(x, y)] = pixel555(src + (size_t) py * rb->pitch + px * rb->cpp,
                                                rb->cpp, x555);
         }
      pcx_tex_pack_dwords(words, PCX_TILE * PCX_TILE,
                          (uint32_t *) (dst + (size_t) slot * PCX_TILE * PCX_TILE * 2));
      pmesa->keep_tex[i] = PCX_TEX_16BIT |
                           (((uint32_t) ((keep->offset + (uint64_t) slot * PCX_TILE *
                                          PCX_TILE * 2) >> 1)) & PCX_TEX_ADDR_MASK);
      slot++;
   }
   pcx_bo_cpu_sync(rb->bo, false, false);
   pmesa->perf.keep_tiles += n;
   pcxSceneRefBo(pmesa, keep);
   pcx_bo_unref(keep);
   pcx_scene_set_keep(s, pmesa->keep_tex, pmesa->scene_filter != PCX_FILTER_POINT);
}

static void
set_buffers(struct pcx_context *pmesa, struct pcx_param_set *set, struct pcx_buffers *buf)
{
   buf->isp = set->isp;
   buf->isp_dwords = pmesa->screen->plane_bytes / 4;
   buf->region_dwords = PCX_PARAM_REGION_BYTES / 4;
   buf->slot_dwords = 0;
   buf->tsp = set->tsp_host;
   buf->tsp_dev = set->tspmap;
   buf->tsp_dwords = set->tsp_bytes / 4;
   buf->tsp_tag_base = set->tsp->offset >> 3;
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
      const uint64_t w = pmesa->perf.ns_wait;

      pcxWaitBo(pmesa, set->param, 0);
      pcxWaitBo(pmesa, set->tsp, 0);
      pmesa->perf.ns_wait_set += pmesa->perf.ns_wait - w;
   }
   if (set->tsp_bytes != pmesa->tsp_want && tsp_resize(pmesa, set, pmesa->tsp_want))
      pmesa->perf.tsp_resizes++;
   set_buffers(pmesa, set, &buf);
   if (!pcx_scene_begin(&pmesa->scene, &buf, rb->base.Base.Width,
                        rb->base.Base.Height))
      return false;
   /* a fresh back buffer: background in the last clear colour, nothing read */
   if (rb->undefined && !pmesa->clear_pending) {
      pmesa->clear_pending = true;
      pmesa->perf.bg_fresh++;
   }
   rb->undefined = false;
   pcx_scene_set_clear(&pmesa->scene, pmesa->clear_pending, pmesa->clear_rgb);
   /* the band renders' record only after a recent overflow */
   pcx_scene_record(&pmesa->scene, pmesa->screen->q.overflow_bands && pmesa->rec_frames);
   if (pmesa->fog_on)
      pcx_scene_set_fog(&pmesa->scene, pmesa->fog_amount, pmesa->fog_rgb);
   pmesa->scene_open = true;
   pmesa->scene_gen++;
   pmesa->scene_polarity = 0;
   pmesa->scene_filter = -1;
   pmesa->scene_fogged = false;
   return true;
}

static uint32_t
target_format(const struct pcx_context *pmesa, const struct pcx_renderbuffer *rb)
{
   uint32_t f = rb->cpp == 4 ? PCX_FMT_8888 :
                rb->base.Base.Format == MESA_FORMAT_B5G5R5X1_UNORM ? PCX_FMT_555 : PCX_FMT_565;

   if (rb->cpp == 2 && pmesa->glCtx.Color.DitherFlag && pmesa->screen->q.dither)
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
   uint64_t t0 = 0;
   unsigned i;

   pcx_scene_flush_tsp(&pmesa->scene);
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

   if (PCX_DEBUG & DEBUG_STATS)
      t0 = os_time_get_nano();
   /*
    * planes, TSP blocks and texels went through write-combining mappings:
    * drained before the kernel starts the render (a locked operation on
    * i586, which has no sfence)
    */
   __sync_synchronize();
   if (drmIoctl(screen->fd, DRM_IOCTL_PCX_SUBMIT, &sub)) {
      fprintf(stderr, "pcx: SUBMIT of %u region words failed: %s\n",
              info->region_dwords, strerror(errno));
      if (errno != EINTR && errno != EAGAIN && errno != EBUSY && errno != ETIMEDOUT)
         pmesa->lost = errno == ENODEV;
   } else {
      set->seqno = sub.seqno;
      rb->seqno = sub.seqno;
      pmesa->last_seqno = sub.seqno;
      pmesa->perf.submits++;
   }
   free(bos);

   if (PCX_DEBUG & DEBUG_STATS) {
      struct pcx_perf *pf = &pmesa->perf;

      pf->ns_submit += os_time_get_nano() - t0;
      pf->tiles += info->tiles;
      pf->objects += info->objects;
      pf->passes += info->passes;
      pf->isp_max = MAX2(pf->isp_max, info->isp_used);
      pf->tsp_max = MAX2(pf->tsp_max, info->tsp_used);
      pf->region_max = MAX2(pf->region_max, info->region_dwords);
      pf->pass_max = MAX2(pf->pass_max, info->pass_max);
      for (i = 0; i < PCX_PASS_HIST; i++)
         pf->pass_hist[i] += info->pass_hist[i];
      if (PCX_DEBUG & DEBUG_IOCTL)
         fprintf(stderr, "pcx: render %ux%u: %u tiles, %u objects, %u passes (max %u per tile), "
                 "%u region / %u plane / %u TSP dwords\n", info->width, info->height,
                 info->tiles, info->objects, info->passes, info->pass_max,
                 info->region_dwords, info->isp_used, info->tsp_used);
   }
}

static const char *const reason_names[PCX_R_COUNT] = {
   [PCX_R_SWAP] = "swap", [PCX_R_FINISH] = "finish", [PCX_R_FRONT] = "front",
   [PCX_R_MAKECURRENT] = "makecurrent", [PCX_R_READBACK] = "readback",
   [PCX_R_FALLBACK] = "fallback", [PCX_R_CLEAR] = "clear", [PCX_R_POLARITY] = "polarity",
   [PCX_R_PLANES] = "planes", [PCX_R_REGION] = "region", [PCX_R_TSP] = "tsp",
   [PCX_R_TILE] = "tile", [PCX_R_HOST] = "host", [PCX_R_TEXMEM] = "texmem",
   [PCX_R_FOG] = "fog", [PCX_R_PAINTER] = "painter", [PCX_R_DRAWBUF] = "drawbuf",
   [PCX_R_DESTROY] = "destroy",
};

void
pcxPerfPrint(struct pcx_context *pmesa)
{
   struct pcx_perf *pf = &pmesa->perf;
   const uint64_t now = os_time_get_nano();
   const double f = pf->frames ? pf->frames : 1, ms = 1e-6 / f;
   unsigned i, renders = 0;
   char buf[512];
   int n = 0;

   for (i = 0; i < PCX_R_COUNT; i++) {
      renders += pf->renders[i];
      if (pf->renders[i] && n < (int) sizeof(buf))
         n += snprintf(buf + n, sizeof(buf) - n, " %s %u", reason_names[i], pf->renders[i]);
   }
   if (!renders && !pf->frames)
      return;
   buf[n < (int) sizeof(buf) ? n : (int) sizeof(buf) - 1] = 0;
   fprintf(stderr, "pcx: %u frames, %.2f renders / frame (%u submits, %u empty skipped, "
           "%u fresh back buffers):%s\n", pf->frames, renders / f, pf->submits, pf->skipped,
           pf->bg_fresh, buf);
   fprintf(stderr, "pcx:   ms / frame: wall %.2f draw %.2f finish %.2f submit %.2f wait %.2f "
           "(parameter set reuse %.2f)\n",
           pf->t_last && pf->frames ? (now - pf->t_last) * ms : 0.0, pf->ns_draw * ms,
           pf->ns_finish * ms, pf->ns_submit * ms, pf->ns_wait * ms, pf->ns_wait_set * ms);
   fprintf(stderr, "pcx:   per frame: %.0f tiles, %.0f objects, %.1f passes; max %u plane / "
           "%u TSP / %u region dwords; passes per tile 0:%u 1:%u 2:%u 3-4:%u 5-8:%u "
           "9-16:%u 17-32:%u more:%u (max %u)\n", pf->tiles / f, pf->objects / f,
           pf->passes / f, pf->isp_max, pf->tsp_max, pf->region_max, pf->pass_hist[0],
           pf->pass_hist[1], pf->pass_hist[2], pf->pass_hist[3], pf->pass_hist[4],
           pf->pass_hist[5], pf->pass_hist[6], pf->pass_hist[7], pf->pass_max);
   fprintf(stderr, "pcx:   TSP bo %u KB (%u resizes)\n", pmesa->tsp_want / 1024, pf->tsp_resizes);
   fprintf(stderr, "pcx:   textures: %u builds, %u in place, %u renames (%u reused), "
           "%u evictions, %u reduced, %u restored, %u texmem renders, %u untextured (no memory), "
           "%.1f KB / frame written; bitmaps %u (%u rects, %u swrast)\n", pf->tex_builds,
           pf->tex_inplace, pf->tex_renames, pf->tex_reuse, pf->tex_evicts, pf->tex_reduced,
           pf->tex_restored, pf->tex_enospc, pf->tex_fail,
           pf->tex_bytes / 1024.0 / f, pf->bitmaps, pf->bitmap_rects, pf->bitmap_sw);
   for (i = 0, n = 0; i < PCX_R_COUNT; i++)
      if (pf->deferred[i] && n < (int) sizeof(buf))
         n += snprintf(buf + n, sizeof(buf) - n, " %s %u", reason_names[i], pf->deferred[i]);
   if (n)
      fprintf(stderr, "pcx:   overflows deferred to bands:%s; %u band renders, %u dropping\n",
              buf, pf->bands, pf->band_drops);
   if (pf->soft_resolves)
      fprintf(stderr, "pcx:   %u deferred swrast depth / stencil clears resolved, %.0f pixels / "
              "frame\n", pf->soft_resolves, pf->soft_pixels / f);
   if (pf->layers || pf->keep_tiles)
      fprintf(stderr, "pcx:   %u depth layers instead of renders, %u target tiles copied as "
              "backgrounds\n", pf->layers, pf->keep_tiles);
   if (pf->anchors || pf->anchor_misses)
      fprintf(stderr, "pcx:   translucent objects anchored to their opaque surface %u, not %u\n",
              pf->anchors, pf->anchor_misses);
   if (pf->folds || pf->fold_misses)
      fprintf(stderr, "pcx:   lit passes: %u objects folded, %u not\n", pf->folds,
              pf->fold_misses);
   memset(pf, 0, sizeof(*pf));
   pf->t_last = now;
}

/* SwapBuffers: a frame ends */
void
pcxPerfFrame(struct pcx_context *pmesa)
{
   if (!(PCX_DEBUG & DEBUG_STATS))
      return;
   if (++pmesa->perf.frames >= PCX_PERF_FRAMES)
      pcxPerfPrint(pmesa);
}

/*
 * TSP bo sizes from use: double after a render that ran out, else the
 * window's peak times two (at least PCX_TSP_MIN_BYTES), so textures get
 * the rest of local memory
 */
static void
tsp_track(struct pcx_context *pmesa, uint32_t used, bool full)
{
   const uint32_t max = MIN2(pmesa->screen->tsp_limit, (uint32_t) (pmesa->screen->lmem_size / 4));

   pmesa->tsp_peak = MAX2(pmesa->tsp_peak, used);
   if (full) {
      pmesa->tsp_want = MIN2(2 * pmesa->tsp_want, max);
      pmesa->tsp_peak = 0;
      pmesa->tsp_renders = 0;
   } else if (++pmesa->tsp_renders >= PCX_TSP_WINDOW) {
      const uint32_t want = MAX2(util_next_power_of_two(2 * pmesa->tsp_peak), PCX_TSP_MIN_BYTES);

      if (want < pmesa->tsp_want)
         pmesa->tsp_want = MIN2(want, max);
      pmesa->tsp_peak = 0;
      pmesa->tsp_renders = 0;
   }
}

/*
 * A deferred frame: halves of the tile rows, halved again while a band
 * overflows, each band with all the recorded geometry in the next bo set;
 * a single tile row that still overflows leaves out what does not fit
 */
static void
render_bands(struct pcx_context *pmesa)
{
   struct pcx_scene *s = &pmesa->scene;
   unsigned (*stack)[2], n = 0, cap = 2 * s->ytiles + 2;
   struct pcx_render_info info;
   bool first = true;

   stack = malloc(cap * sizeof(*stack));
   if (!stack)
      return;
   stack[n][0] = (s->ytiles + 1) / 2;
   stack[n++][1] = s->ytiles;
   stack[n][0] = 0;
   stack[n++][1] = (s->ytiles + 1) / 2;
   while (n) {
      const unsigned ty0 = stack[n - 1][0], ty1 = stack[--n][1];
      struct pcx_param_set *set;
      struct pcx_buffers buf;

      if (ty0 >= ty1)
         continue;
      if (!first) {
         pmesa->cur = (pmesa->cur + 1) % pmesa->nsets;
         set = &pmesa->sets[pmesa->cur];
         if (set->seqno) {
            pcxWaitBo(pmesa, set->param, 0);
            pcxWaitBo(pmesa, set->tsp, 0);
         }
      }
      set = &pmesa->sets[pmesa->cur];
      set_buffers(pmesa, set, &buf);
      if (!pcx_scene_replay(s, &buf, ty0, ty1, false)) {
         if (ty1 - ty0 > 1 && n + 2 <= cap) {
            stack[n][0] = (ty0 + ty1 + 1) / 2;
            stack[n++][1] = ty1;
            stack[n][0] = ty0;
            stack[n++][1] = (ty0 + ty1 + 1) / 2;
            continue;
         }
         pcx_scene_replay(s, &buf, ty0, ty1, true);
         pmesa->perf.band_drops++;
      }
      first = false;
      pmesa->perf.bands++;
      keep_target(pmesa);
      if (pcx_scene_finish(s, &info)) {
         submit(pmesa, &info);
         tsp_track(pmesa, info.tsp_used * 4, s->full == PCX_FULL_TSP);
      }
   }
   free(stack);
}

static void close_scene(struct pcx_context *pmesa);

void
pcxRenderScene(struct pcx_context *pmesa, enum pcx_reason reason)
{
   struct pcx_render_info info;
   uint64_t t0 = 0;

   if (!pmesa->scene_open) {
      if (!pmesa->clear_pending || !pcxSceneOpen(pmesa))
         return;
   }
   /* a rendered scene without new objects: the target already shows it */
   if (pmesa->chain && !pmesa->scene.deferred && pmesa->scene.nbins == pmesa->chain_nbins) {
      pmesa->perf.skipped++;
      goto done;
   }
   if (PCX_DEBUG & DEBUG_STATS) {
      pmesa->perf.renders[reason]++;
      t0 = os_time_get_nano();
      if (PCX_DEBUG & DEBUG_IOCTL)
         fprintf(stderr, "pcx: render (%s)\n", reason_names[reason]);
   }
   if (pmesa->scene.deferred) {
      render_bands(pmesa);
   } else if (keep_target(pmesa), pcx_scene_finish(&pmesa->scene, &info)) {
      if (PCX_DEBUG & DEBUG_STATS)
         pmesa->perf.ns_finish += os_time_get_nano() - t0;
      submit(pmesa, &info);
      tsp_track(pmesa, info.tsp_used * 4, reason == PCX_R_TSP);
   }
   if (reason != PCX_R_SWAP)
      pmesa->scene.stats.partial++;
   pmesa->chain_nbins = pmesa->scene.nbins;
done:
   pmesa->clear_pending = false;

   /*
    * The background object cannot keep the target (its pixels get the
    * previous tile's buffer, board 2026-11-14): a render inside a frame
    * leaves the scene open; later geometry is appended behind what the
    * render reads (planes, TSP blocks) and the next render repeats all
    */
   if (pmesa->draw_rb && (reason == PCX_R_FINISH || reason == PCX_R_FRONT ||
                          reason == PCX_R_READBACK || reason == PCX_R_FALLBACK ||
                          reason == PCX_R_CLEAR || reason == PCX_R_FOG)) {
      pmesa->chain = true;
      return;
   }
   close_scene(pmesa);
}

/* The open scene ends: the next one in the next bo set */
static void
close_scene(struct pcx_context *pmesa)
{
   unsigned i;

   pmesa->scene_open = false;
   pmesa->chain = false;
   pmesa->vset_shadow = pmesa->vset_light = 0;
   pmesa->cur = (pmesa->cur + 1) % pmesa->nsets;
   pcx_scene_rec_reset(&pmesa->scene);
   for (i = 0; i < pmesa->nscene_bos; i++)
      pcx_bo_reference(&pmesa->scene_bos[i], NULL);
   pmesa->nscene_bos = 0;
}

/*
 * The target changed under a rendered scene (CPU writes): the scene ends,
 * the next one keeps the target by tile copies
 */
void
pcxChainBreak(struct pcx_context *pmesa)
{
   if (pmesa->chain && pmesa->scene_open)
      close_scene(pmesa);
}

/* A rendered scene's fixed parameter memory is rewritten: its renders first */
void
pcxSceneQuiesce(struct pcx_context *pmesa)
{
   struct pcx_param_set *set = &pmesa->sets[pmesa->cur];

   if (!pmesa->chain || pmesa->scene.deferred)
      return;
   pcxWaitBo(pmesa, set->param, 0);
   pcxWaitBo(pmesa, set->tsp, 0);
   pmesa->chain = false;
}

/*
 * A new depth layer of the scene (depth clear, scissored clear, depth
 * mapping change); the scene renders when the layers are used up
 */
void
pcxSceneLayer(struct pcx_context *pmesa, float d, bool clip)
{
   if (!pmesa->scene_open)
      return;
   if (!pcx_scene_layer(&pmesa->scene, d, clip)) {
      pcxRenderScene(pmesa, PCX_R_CLEAR);
      return;
   }
   pmesa->perf.layers++;
   /* per pixel fog looks up the layer's depth: later layers fog by a pass */
   pmesa->NewGLState |= _NEW_FOG;
}

/* A scissored depth clear: the depth region of its rectangle */
void
pcxSceneZClear(struct pcx_context *pmesa, const struct pcx_zclear *z, int polarity)
{
   const float d = pcx_depth_d(pmesa, z->c, polarity);

   if (!pmesa->scene_open)
      return;
   if (!pcx_scene_layer_rect(&pmesa->scene, z->x0, z->y0, z->x1, z->y1, d, d != 0.0f)) {
      pcxRenderScene(pmesa, PCX_R_CLEAR);
      return;
   }
   pmesa->perf.layers++;
   pmesa->NewGLState |= _NEW_FOG;
}

bool
pcxSceneFull(struct pcx_context *pmesa)
{
   static const uint8_t reason[] = {
      [PCX_FULL_NONE] = PCX_R_PLANES, [PCX_FULL_PLANES] = PCX_R_PLANES,
      [PCX_FULL_REGION] = PCX_R_REGION, [PCX_FULL_TSP] = PCX_R_TSP,
      [PCX_FULL_TILE] = PCX_R_TILE, [PCX_FULL_HOST] = PCX_R_HOST,
   };

   if (pmesa->screen->q.overflow_drop)
      return false;
   /* the frame goes on recorded only and renders by tile bands */
   if (pmesa->screen->q.overflow_bands && pmesa->scene.rec &&
       pmesa->scene.full != PCX_FULL_HOST) {
      if (!pmesa->scene.deferred)
         pmesa->perf.deferred[reason[pmesa->scene.full]]++;
      pcx_scene_defer(&pmesa->scene);
      return true;
   }
   /* no record: this frame renders in two parts, the next ones record */
   if (pmesa->screen->q.overflow_bands)
      pmesa->rec_frames = PCX_REC_FRAMES;
   pcxRenderScene(pmesa, reason[pmesa->scene.full]);
   close_scene(pmesa);
   return pcxSceneOpen(pmesa);
}

void
pcxWaitRenderbuffer(struct pcx_context *pmesa, struct pcx_renderbuffer *rb,
                    GLbitfield mode)
{
   if (!rb->bo)
      return;
   if (pcx_render_pending(pmesa) && pmesa->draw_rb == rb)
      pcxRenderScene(pmesa, PCX_R_READBACK);
   if (rb->seqno)
      pcxWaitBo(pmesa, rb->bo, (mode & GL_MAP_WRITE_BIT) ? 0 : PCX_GEM_WAIT_READ);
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
      if (mask & (BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL))
         pcx_soft_resolve(ctx, fb);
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
            /* nothing drawn so far survives */
            pcxSceneQuiesce(pmesa);
            if (pmesa->scene_open)
               pcx_scene_reset(&pmesa->scene);
            pmesa->clear_pending = true;
            pmesa->clear_rgb = rgb;
            if (pmesa->scene_open)
               pcx_scene_set_clear(&pmesa->scene, true, rgb);
         } else {
            /* above the geometry so far: a new depth layer */
            if (pmesa->scene_open && !pcx_scene_empty(&pmesa->scene))
               pcxSceneLayer(pmesa, 0.0f, false);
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

   if ((mask & BUFFER_BIT_DEPTH) && full) {
      pmesa->clear_depth = CLAMP(ctx->Depth.Clear, 0.0f, 1.0f);
      pmesa->depth_cleared = true;
      pmesa->nzclears = 0;
      /* after depth tested geometry: a depth layer above it, clipped at the clear depth */
      if (pmesa->scene_open && pmesa->scene_polarity)
         pcxSceneLayer(pmesa, pcx_clear_d(pmesa), pcx_clear_d(pmesa) != 0.0f);
   } else if (mask & BUFFER_BIT_DEPTH) {
      struct pcx_zclear *z;

      if (pmesa->nzclears == pmesa->zclears_cap) {
         const uint32_t cap = pmesa->zclears_cap ? 2 * pmesa->zclears_cap : 16;
         struct pcx_zclear *n = realloc(pmesa->zclears, cap * sizeof(*n));

         if (!n) {
            _mesa_error(ctx, GL_OUT_OF_MEMORY, "glClear");
            return;
         }
         pmesa->zclears = n;
         pmesa->zclears_cap = cap;
      }
      z = &pmesa->zclears[pmesa->nzclears++];
      *z = (struct pcx_zclear) { cx, cy, cx + cw, cy + ch, CLAMP(ctx->Depth.Clear, 0.0f, 1.0f) };
      /* without depth tested geometry yet the first depth tested draw applies it */
      if (pmesa->scene_open && pmesa->scene_polarity)
         pcxSceneZClear(pmesa, z, pmesa->scene_polarity);
   }
   if (mask & (BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL)) {
      struct pcx_framebuffer *pfb = (struct pcx_framebuffer *) fb;
      const unsigned smask = (1u << fb->Visual.stencilBits) - 1;

      const bool smasked = (mask & BUFFER_BIT_STENCIL) &&
                           (ctx->Stencil.WriteMask[0] & smask) != smask;

      /* a masked stencil clear by swrast */
      if (smasked || pfb->nrects >= PCX_SOFT_RECTS_MAX)
         pcx_soft_resolve(ctx, fb);
      if (full && pfb->nrects) {
         /* a whole clear makes the scissored ones of its buffers dead */
         const uint8_t dead = ((mask & BUFFER_BIT_DEPTH) ? 1 : 0) |
                              ((mask & BUFFER_BIT_STENCIL) ? 2 : 0);
         uint32_t i, k = 0;

         for (i = 0; i < pfb->nrects; i++) {
            pfb->rects[k] = pfb->rects[i];
            pfb->rects[k].bits &= ~dead;
            k += pfb->rects[k].bits != 0;
         }
         pfb->nrects = k;
      }
      if (full && (mask & BUFFER_BIT_DEPTH)) {
         pfb->depth_pending = true;
         pfb->depth_value = ctx->Depth.Clear;
         mask &= ~BUFFER_BIT_DEPTH;
      }
      if (full && (mask & BUFFER_BIT_STENCIL) && !smasked) {
         pfb->stencil_pending = true;
         pfb->stencil_value = ctx->Stencil.Clear & smask;
         mask &= ~BUFFER_BIT_STENCIL;
      }
      if (!full && !smasked) {
         const uint8_t bits = ((mask & BUFFER_BIT_DEPTH) ? 1 : 0) |
                              ((mask & BUFFER_BIT_STENCIL) ? 2 : 0);
         const struct pcx_softrect r = {
            fb->_Xmin, fb->_Ymin, fb->_Xmax - fb->_Xmin, fb->_Ymax - fb->_Ymin,
            CLAMP(ctx->Depth.Clear, 0.0f, 1.0f), ctx->Stencil.Clear & smask, bits
         };
         const struct pcx_softrect *l = pfb->nrects ? &pfb->rects[pfb->nrects - 1] : NULL;

         /* the same rectangle cleared again replaces the last one */
         if (l && l->x == r.x && l->y == r.y && l->w == r.w && l->h == r.h && l->bits == r.bits)
            pfb->nrects--;
         if (pfb->nrects == pfb->rects_cap) {
            const uint32_t cap = pfb->rects_cap ? 2 * pfb->rects_cap : 4;
            struct pcx_softrect *n = realloc(pfb->rects, cap * sizeof(*n));

            if (!n) {
               pcx_soft_resolve(ctx, fb);
               _swrast_Clear(ctx, mask);
               return;
            }
            pfb->rects = n;
            pfb->rects_cap = cap;
         }
         pfb->rects[pfb->nrects++] = r;
         mask &= ~(BUFFER_BIT_DEPTH | BUFFER_BIT_STENCIL);
      }
   }
   if (mask)
      _swrast_Clear(ctx, mask);
}

/*
 * glFinish: back buffer contents are not visible before the swap, so a
 * scene without geometry (a clear) stays pending; the renders so far are
 * waited for
 */
static void
pcxFinish(struct gl_context *ctx)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   struct drm_pcx_wait w;
   uint64_t t0;

   if ((!pmesa->scene_open || pcx_scene_empty(&pmesa->scene)) && pmesa->draw_rb &&
       ctx->DrawBuffer && _mesa_is_winsys_fbo(ctx->DrawBuffer) &&
       !_mesa_is_front_buffer_drawing(ctx->DrawBuffer)) {
      if (pmesa->scene_open || pmesa->clear_pending)
         pmesa->perf.skipped++;
   } else {
      pcxRenderScene(pmesa, PCX_R_FINISH);
   }
   ctx->Driver.Flush(ctx, 0);
   if (!pmesa->last_seqno)
      return;
   memset(&w, 0, sizeof(w));
   w.seqno = pmesa->last_seqno;
   t0 = (PCX_DEBUG & DEBUG_STATS) ? os_time_get_nano() : 0;
   drmIoctl(pmesa->screen->fd, DRM_IOCTL_PCX_WAIT, &w);
   if (PCX_DEBUG & DEBUG_STATS)
      pmesa->perf.ns_wait += os_time_get_nano() - t0;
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
   if (pcx_render_pending(pmesa)) {
      pcxRenderScene(pmesa, PCX_R_FRONT);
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
