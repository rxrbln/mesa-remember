/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pcx_screen.c
 * Screen: the pcx render device next to the display card's DRI2 device,
 * the per chip decision table, frame buffer configurations, DRI2
 * drawables whose colour buffers are imported from the display card.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xf86drm.h>

#include "main/context.h"
#include "main/framebuffer.h"
#include "main/renderbuffer.h"
#include "main/fbobject.h"
#include "swrast/s_renderbuffer.h"
#include "util/u_memory.h"

#include "drm-uapi/pcx_drm.h"
#include "pcx_context.h"
#include "pcx_ioctl.h"
#include "pcx_span.h"
#include "pcx_state.h"
#include "pcx_tex.h"

#include "utils.h"

#include "GL/internal/dri_interface.h"

static const driOptionDescription pcx_driconf[] = {
   DRI_CONF_SECTION_QUALITY
      DRI_CONF_PCX_SMOOTH(0)
      DRI_CONF_PCX_FOG(0)
      DRI_CONF_PCX_FOG_TABLE(true)
      DRI_CONF_PCX_WBUFFER(false)
      DRI_CONF_PCX_TRANS_SORT(0)
      DRI_CONF_PCX_ALPHA_TEST(0)
      DRI_CONF_PCX_CLAMP(0)
      DRI_CONF_PCX_BLEND_APPROX(true)
      DRI_CONF_PCX_MODULATE_SWRAST(false)
      DRI_CONF_PCX_SHADOW_VOLUMES(false)
      DRI_CONF_PCX_HL_PASS(true)
      DRI_CONF_PCX_FILTER(0)
      DRI_CONF_PCX_TEX1555(true)
      DRI_CONF_PCX_BLEND_FACTORS(true)
   DRI_CONF_SECTION_END
   DRI_CONF_SECTION_PERFORMANCE
      DRI_CONF_PCX_POLYGONS(true)
      DRI_CONF_PCX_OVERFLOW(0)
      DRI_CONF_PCX_PRESERVE_BACK(false)
      DRI_CONF_PCX_DITHER(true)
      DRI_CONF_PCX_LOD_CENTROID(true)
      DRI_CONF_PCX_TEXMEM_REDUCE(true)
   DRI_CONF_SECTION_END
   DRI_CONF_SECTION_DEBUG
      DRI_CONF_NO_RAST(false)
   DRI_CONF_SECTION_END
};

static char *
pcx_driconf_get_xml(const char *driver_name)
{
   return driGetOptionsXml(pcx_driconf, ARRAY_SIZE(pcx_driconf));
}

static const __DRIconfigOptionsExtension pcx_config_options = {
   .base = { __DRI_CONFIG_OPTIONS, 2 },
   .xml = NULL,
   .getXml = pcx_driconf_get_xml,
};

/*
 * Every chip decision in one table (HWREF 3, 5.1; CAPS 2.4 / 2.5; the
 * kernel's PCX_PARAM_FEATURES / plane limits override the defaults):
 *              ieee  C fix  sw edges  blend 25/27  bit 17  1555/444  vignette  TLB regions  wpp  min  max
 */
static const struct pcx_caps pcx_chip_table[] = {
   { "PCX1", PCX_C_PCX1, false, false, true, false, false, false, true, false, 3, 35, 3730 },
   { "PCX2", PCX_C_PCX2, true, true, false, false, false, false, true, true, 4, 3, 11000 },
   { "PCX2_003", PCX_C_PCX2_003, true, false, false, true, true, true, true, true, 4, 3, 11000 },
};

int
pcx_get_param(int fd, uint32_t param, uint64_t *value)
{
   struct drm_pcx_getparam gp;
   int ret;

   memset(&gp, 0, sizeof(gp));
   gp.param = param;
   ret = drmIoctl(fd, DRM_IOCTL_PCX_GETPARAM, &gp);
   if (ret == 0)
      *value = gp.value;
   return ret;
}

static bool
is_pcx_fd(int fd)
{
   drmVersionPtr v = drmGetVersion(fd);
   bool r = v && v->name && strcmp(v->name, "pcx") == 0;

   drmFreeVersion(v);
   return r;
}

/*
 * The render device: the DRI2 device itself when the loader opened the
 * pcx node, else PCX_DEVICE or the first pcx node, render node preferred
 */
static int
pcx_open_device(int dri2_fd, bool *own)
{
   drmDevicePtr devs[64];
   const char *env = getenv("PCX_DEVICE");
   int n, i, fd = -1;

   *own = false;
   if (is_pcx_fd(dri2_fd))
      return dri2_fd;
   *own = true;
   if (env) {
      fd = open(env, O_RDWR | O_CLOEXEC);
      if (fd >= 0 && is_pcx_fd(fd))
         return fd;
      if (fd >= 0)
         close(fd);
      fprintf(stderr, "pcx: %s is no pcx device\n", env);
      return -1;
   }
   n = drmGetDevices2(0, devs, ARRAY_SIZE(devs));
   for (i = 0; i < n && fd < 0; i++) {
      const int nodes[2] = { DRM_NODE_RENDER, DRM_NODE_PRIMARY };
      unsigned k;

      for (k = 0; k < 2 && fd < 0; k++) {
         if (!(devs[i]->available_nodes & (1 << nodes[k])))
            continue;
         fd = open(devs[i]->nodes[nodes[k]], O_RDWR | O_CLOEXEC);
         if (fd >= 0 && !is_pcx_fd(fd)) {
            close(fd);
            fd = -1;
         }
      }
   }
   if (n > 0)
      drmFreeDevices(devs, n);
   return fd;
}

/* The chip row, the kernel's limits and features, then the driconf choices */
static bool
pcx_init_caps(struct pcx_screen *screen)
{
   const driOptionCache *o = &screen->optionCache;
   struct pcx_quirks *q = &screen->q;
   struct pcx_caps *c = &screen->caps;
   uint64_t v;
   unsigned row;

   if (screen->chip == PCX_CHIP_PCX1)
      row = 0;
   else if (screen->rev == PCX_REV_PCX2_003)
      row = 2;
   else
      row = 1;
   *c = pcx_chip_table[row];

   if (pcx_get_param(screen->fd, PCX_PARAM_FEATURES, &v) == 0) {
      screen->features = v;
      c->ieee = v & PCX_FEAT_IEEE;
      c->float_fix = v & PCX_FEAT_C_ERRATUM;
      c->blend_factors = v & PCX_FEAT_BLEND_FACTORS;
      c->surface_bilinear = v & PCX_FEAT_SURF_BILINEAR;
      c->tex_1555_444 = v & PCX_FEAT_TEX_1555_444;
      c->region_tlb = v & PCX_FEAT_TLB_REGIONS;
      c->sw_edge_scale = !c->ieee;
   }
   if (pcx_get_param(screen->fd, PCX_PARAM_WORDS_PER_PLANE, &v) == 0)
      c->words_per_plane = v;
   if (pcx_get_param(screen->fd, PCX_PARAM_MIN_PLANES, &v) == 0)
      c->plane_min = v;
   if (pcx_get_param(screen->fd, PCX_PARAM_MAX_PLANES, &v) == 0)
      c->plane_lim = v;
   if ((c->ieee && c->words_per_plane != 4) || (!c->ieee && c->words_per_plane != 3) ||
       c->plane_lim < 2 * PCX_PLANE_CACHE) {
      fprintf(stderr, "pcx: unexpected plane format (%u words, %u..%u planes)\n",
              c->words_per_plane, c->plane_min, c->plane_lim);
      return false;
   }

   q->smooth = driQueryOptioni(o, "pcx_smooth");
   q->fog = driQueryOptioni(o, "pcx_fog");
   q->fog_table = driQueryOptionb(o, "pcx_fog_table");
   q->wbuffer = driQueryOptionb(o, "pcx_wbuffer");
   q->trans_sort = driQueryOptioni(o, "pcx_trans_sort");
   q->alpha_test = driQueryOptioni(o, "pcx_alpha_test");
   q->clamp_shrink = driQueryOptioni(o, "pcx_clamp") == 1;
   q->blend_approx = driQueryOptionb(o, "pcx_blend_approx");
   q->modulate_swrast = driQueryOptionb(o, "pcx_modulate_swrast");
   q->shadow_volumes = driQueryOptionb(o, "pcx_shadow_volumes");
   q->polygons = driQueryOptionb(o, "pcx_polygons");
   q->hl_pass = driQueryOptionb(o, "pcx_highlight_pass");
   q->filter = driQueryOptioni(o, "pcx_filter");
   q->overflow_drop = driQueryOptioni(o, "pcx_overflow") == 1;
   q->overflow_bands = driQueryOptioni(o, "pcx_overflow") == 0;
   q->preserve_back = driQueryOptionb(o, "pcx_preserve_back");
   q->dither = driQueryOptionb(o, "pcx_dither");
   q->lod_centroid = driQueryOptionb(o, "pcx_lod_centroid");
   q->texmem_reduce = driQueryOptionb(o, "pcx_texmem_reduce");
   q->tex1555 = c->tex_1555_444 && driQueryOptionb(o, "pcx_tex1555");
   q->blend_factors = c->blend_factors && driQueryOptionb(o, "pcx_blend_factors");
   q->surface_bilinear = c->surface_bilinear;
   q->filter_reg = screen->features & PCX_FEAT_FILTER_REG;

   if (getenv("PCX_DEBUG"))
      fprintf(stderr, "pcx: %s (PCI 0x%04x), features 0x%x, planes %u..%u, %u words\n",
              c->name, screen->pci_id, screen->features, c->plane_min,
              c->plane_lim, c->words_per_plane);
   return true;
}

/*
 * Colour formats of the display card's buffers (565, xRGB 8888, x555); depth,
 * stencil and accumulation are swrast buffers: the PCX resolves
 * visibility per tile and has no depth buffer, depth bits only select
 * depth tested rendering
 */
static const __DRIconfig **
pcxFillInModes(void)
{
   static const mesa_format formats[3] = {
      MESA_FORMAT_B5G6R5_UNORM,
      MESA_FORMAT_B8G8R8X8_UNORM,
      MESA_FORMAT_B5G5R5X1_UNORM,	/* X depth 15 (PACKMODE 555) */
   };
   static const GLenum back_buffer_modes[] = {
      __DRI_ATTRIB_SWAP_NONE, __DRI_ATTRIB_SWAP_UNDEFINED
   };
   /* 16 + 8: the storm family's AIGLX configs */
   static const uint8_t depth_bits[] = { 0, 16, 16, 24, 24 };
   static const uint8_t stencil_bits[] = { 0, 0, 8, 0, 8 };
   uint8_t msaa_samples_array[1] = { 0 };
   __DRIconfig **configs = NULL;
   unsigned i;

   for (i = 0; i < ARRAY_SIZE(formats); i++) {
      __DRIconfig **new_configs;

      new_configs = driCreateConfigs(formats[i], depth_bits, stencil_bits,
                                     ARRAY_SIZE(depth_bits),
                                     back_buffer_modes,
                                     ARRAY_SIZE(back_buffer_modes),
                                     msaa_samples_array,
                                     ARRAY_SIZE(msaa_samples_array),
                                     GL_TRUE, GL_FALSE);
      configs = driConcatConfigs(configs, new_configs);
   }
   if (configs == NULL)
      fprintf(stderr, "pcx: error creating FBConfigs\n");
   return (const __DRIconfig **) configs;
}

/*
 * The loader's flushes render the frame; at SwapBuffers the back buffer
 * becomes undefined (GLX), so the next frame need not read the target
 */
static void
pcxDRI2FlushWithFlags(__DRIcontext *cPriv, __DRIdrawable *drawable,
                      unsigned flags, enum __DRI2throttleReason reason)
{
   __DRIcontext *c = cPriv ? cPriv : drawable->driContextPriv;
   struct pcx_context *pmesa = c ? c->driverPrivate : NULL;
   const bool swap = reason == __DRI2_THROTTLE_SWAPBUFFER;

   GET_CURRENT_CONTEXT(cur);

   if (!pmesa)
      return;
   /* immediate mode vertices still queued belong to the frame */
   if (cur == &pmesa->glCtx)
      FLUSH_VERTICES(cur, 0, 0);
   pcxRenderScene(pmesa, swap ? PCX_R_SWAP : PCX_R_FRONT);
   if (swap) {
      struct pcx_framebuffer *pfb = drawable->driverPrivate;

      pmesa->depth_cleared = false;
      pmesa->nzclears = 0;
      {
         /*
          * Record opaque objects only while candidates find them: a frame
          * of misses while recording pauses it for 64 frames
          */
         bool want = pmesa->anchor_seen;

         if (pmesa->anchor_wanted && pmesa->anchor_seen && !pmesa->anchor_hit)
            pmesa->anchor_backoff = 64;
         if (pmesa->anchor_backoff) {
            pmesa->anchor_backoff--;
            want = false;
         }
         if (pmesa->anchor_wanted != want)
            pmesa->NewGLState |= _NEW_DEPTH;
         pmesa->anchor_wanted = want;
      }
      pmesa->anchor_seen = false;
      pmesa->anchor_hit = false;
      if (pmesa->rec_frames)
         pmesa->rec_frames--;
      pmesa->swaps++;
      if (unlikely(pmesa->dump) && pfb && pfb->color_rb[1])
         pcx_dump_frame(pmesa, pfb->color_rb[1]);
      if (pfb && pfb->color_rb[1] && !pmesa->screen->q.preserve_back)
         pfb->color_rb[1]->undefined = true;
      pcxPerfFrame(pmesa);
   }
   pmesa->glCtx.Driver.Flush(&pmesa->glCtx, 0);
}

static void
pcxDRI2Flush(__DRIdrawable *drawable)
{
   pcxDRI2FlushWithFlags(NULL, drawable, __DRI2_FLUSH_DRAWABLE, __DRI2_THROTTLE_FLUSHFRONT);
}

static const struct __DRI2flushExtensionRec pcxFlushExtension = {
   .base = { __DRI2_FLUSH, 4 },

   .flush               = pcxDRI2Flush,
   .invalidate          = dri2InvalidateDrawable,
   .flush_with_flags    = pcxDRI2FlushWithFlags,
};

static int
pcxQueryRendererInteger(__DRIscreen *psp, int param, unsigned int *value)
{
   const struct pcx_screen *screen = psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = PCX_VENDOR_NEC;
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = screen->pci_id;
      return 0;
   case __DRI2_RENDERER_ACCELERATED:
      value[0] = 1;
      return 0;
   case __DRI2_RENDERER_VIDEO_MEMORY:
      value[0] = screen->lmem_size >> 20;
      return 0;
   case __DRI2_RENDERER_UNIFIED_MEMORY_ARCHITECTURE:
      value[0] = 0;
      return 0;
   default:
      return driQueryRendererIntegerCommon(psp, param, value);
   }
}

static int
pcxQueryRendererString(__DRIscreen *psp, int param, const char **value)
{
   const struct pcx_screen *screen = psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = "NEC / VideoLogic";
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = pcxGetRendererString(screen);
      return 0;
   default:
      return -1;
   }
}

static const __DRI2rendererQueryExtension pcxRendererQueryExtension = {
   .base = { __DRI2_RENDERER_QUERY, 1 },

   .queryInteger        = pcxQueryRendererInteger,
   .queryString         = pcxQueryRendererString
};

static const __DRIextension *pcxScreenExtensions[] = {
   &dri2ConfigQueryExtension.base,
   &pcxFlushExtension.base,
   &pcxRendererQueryExtension.base,
   &dri2NoErrorExtension.base,
   NULL
};

static void
pcxDestroyScreen(__DRIscreen *sPriv)
{
   struct pcx_screen *screen = sPriv->driverPrivate;

   if (screen == NULL)
      return;
   pcxTexFreeListDrain(screen);
   free(screen->free_bos);
   pcx_bo_manager_fini(&screen->bom);
   simple_mtx_destroy(&screen->tex_lock);
   driDestroyOptionInfo(&screen->optionCache);
   if (screen->own_fd)
      close(screen->fd);
   free(screen);
   sPriv->driverPrivate = NULL;
}

static const __DRIconfig **
pcxInitScreen(__DRIscreen *sPriv)
{
   struct pcx_screen *screen;
   driOptionCache options;
   uint64_t v;

   screen = calloc(1, sizeof(*screen));
   if (screen == NULL)
      return NULL;
   screen->driScreen = sPriv;
   sPriv->driverPrivate = screen;
   list_inithead(&screen->textures);
   simple_mtx_init(&screen->tex_lock, mtx_plain);

   screen->fd = pcx_open_device(sPriv->fd, &screen->own_fd);
   if (screen->fd < 0) {
      fprintf(stderr, "pcx: no pcx render device\n");
      goto fail;
   }
   if (pcx_get_param(screen->fd, PCX_PARAM_CHIP, &v)) {
      fprintf(stderr, "pcx: kernel driver without GETPARAM\n");
      goto fail;
   }
   screen->chip = v;
   if (pcx_get_param(screen->fd, PCX_PARAM_REVISION, &v) == 0)
      screen->rev = v;
   if (pcx_get_param(screen->fd, PCX_PARAM_PCI_ID, &v) == 0)
      screen->pci_id = v;
   if (pcx_get_param(screen->fd, PCX_PARAM_TESTED, &v) == 0)
      screen->tested = v;
   if (pcx_get_param(screen->fd, PCX_PARAM_LMEM_SIZE, &screen->lmem_size) ||
       pcx_get_param(screen->fd, PCX_PARAM_MAX_PARAM, &v))
      goto fail;
   screen->max_param = v;
   screen->max_w = screen->max_h = PCX_MAX_DIM;
   if (pcx_get_param(screen->fd, PCX_PARAM_MAX_WIDTH, &v) == 0)
      screen->max_w = MIN2(v, PCX_MAX_DIM);
   if (pcx_get_param(screen->fd, PCX_PARAM_MAX_HEIGHT, &v) == 0)
      screen->max_h = MIN2(v, PCX_MAX_DIM);
   screen->banks = 2;
   if (pcx_get_param(screen->fd, PCX_PARAM_BANKS, &v) == 0 && v)
      screen->banks = v;
   screen->tsp_limit = 2 << 20;
   if (pcx_get_param(screen->fd, PCX_PARAM_TSP_LIMIT, &v) == 0 && v)
      screen->tsp_limit = v;
   if (pcx_get_param(screen->fd, PCX_PARAM_WHITE_TEXEL, &v))
      goto fail;
   screen->tex.white = PCX_TEX_16BIT | ((uint32_t) v & PCX_TEX_ADDR_MASK);
   if (pcx_get_param(screen->fd, PCX_PARAM_FOG_RAMP, &v))
      goto fail;
   screen->tex.ramp = v;
   /* planes up to the object pointer's reach (PCX_OBJ_ADDR_MASK) */
   screen->plane_bytes = MIN2(screen->max_param, 4u * PCX_ISP_MAX_DWORDS);
   screen->plane_bytes = (screen->plane_bytes - MIN2(screen->plane_bytes,
                                                     PCX_PARAM_REGION_BYTES)) &
                         ~(PCX_PARAM_PAGE - 1u);
   if (screen->plane_bytes < PCX_PARAM_MIN_PLANE_BYTES) {
      fprintf(stderr, "pcx: PARAM bos of %u bytes, %u needed\n", screen->max_param,
              PCX_PARAM_MIN_PLANE_BYTES + PCX_PARAM_REGION_BYTES);
      goto fail;
   }

   if (!pcx_bo_manager_init(&screen->bom, screen->fd, sPriv->fd))
      goto fail;

   memset(&options, 0, sizeof(options));
   driParseOptionInfo(&options, pcx_driconf, ARRAY_SIZE(pcx_driconf));
   driParseConfigFiles(&screen->optionCache, &options, sPriv->myNum,
                       "pcx", NULL, NULL, NULL, 0, NULL, 0);
   driDestroyOptionCache(&options);
   if (!pcx_init_caps(screen)) {
      pcx_bo_manager_fini(&screen->bom);
      goto fail;
   }
   if (!screen->tested)
      fprintf(stderr, "pcx: %s is not verified on hardware yet\n", screen->caps.name);

   sPriv->extensions = pcxScreenExtensions;
   sPriv->max_gl_compat_version = 13;
   return pcxFillInModes();

fail:
   if (screen->own_fd && screen->fd >= 0)
      close(screen->fd);
   simple_mtx_destroy(&screen->tex_lock);
   free(screen);
   sPriv->driverPrivate = NULL;
   return NULL;
}

static void
pcx_delete_framebuffer(struct gl_framebuffer *fb)
{
   free(((struct pcx_framebuffer *) fb)->rects);
   _mesa_destroy_framebuffer(fb);
}

static GLboolean
pcxCreateBuffer(__DRIscreen *driScrnPriv, __DRIdrawable *driDrawPriv,
                const struct gl_config *mesaVis, GLboolean isPixmap)
{
   struct pcx_framebuffer *pfb;
   mesa_format rgbFormat;

   if (isPixmap)
      return GL_FALSE;
   pfb = CALLOC_STRUCT(pcx_framebuffer);
   if (!pfb)
      return GL_FALSE;
   _mesa_initialize_window_framebuffer(&pfb->base, mesaVis);
   pfb->base.Delete = pcx_delete_framebuffer;
   if (mesaVis->redBits == 8)
      rgbFormat = MESA_FORMAT_B8G8R8X8_UNORM;
   else
      rgbFormat = mesaVis->greenBits == 6 ? MESA_FORMAT_B5G6R5_UNORM :
                                            MESA_FORMAT_B5G5R5X1_UNORM;

   pfb->color_rb[0] = pcx_create_renderbuffer(rgbFormat, driDrawPriv);
   _mesa_attach_and_own_rb(&pfb->base, BUFFER_FRONT_LEFT,
                           &pfb->color_rb[0]->base.Base);
   if (mesaVis->doubleBufferMode) {
      pfb->color_rb[1] = pcx_create_renderbuffer(rgbFormat, driDrawPriv);
      _mesa_attach_and_own_rb(&pfb->base, BUFFER_BACK_LEFT,
                              &pfb->color_rb[1]->base.Base);
   }
   /* depth / stencil for the swrast fallbacks only */
   _swrast_add_soft_renderbuffers(&pfb->base, GL_FALSE,
                                  mesaVis->depthBits > 0,
                                  mesaVis->stencilBits > 0,
                                  mesaVis->accumRedBits > 0, GL_FALSE);
   driDrawPriv->driverPrivate = pfb;
   return GL_TRUE;
}

static void
pcxDestroyBuffer(__DRIdrawable *driDrawPriv)
{
   _mesa_reference_framebuffer((struct gl_framebuffer **)
                               (&(driDrawPriv->driverPrivate)), NULL);
}

/* DRI2 buffer format: the X depth, 15 for x555 */
static unsigned
pcx_rb_depth(const struct pcx_renderbuffer *rb)
{
   return rb->base.Base.Format == MESA_FORMAT_B5G5R5X1_UNORM ? 15 : rb->cpp * 8;
}

/* Colour buffers of the window system, imported from the display card */
void
pcx_update_renderbuffers(__DRIcontext *context, __DRIdrawable *drawable)
{
   __DRIscreen *screen = context->driScreenPriv;
   struct pcx_context *pmesa = context->driverPrivate;
   struct pcx_screen *pscreen = pmesa->screen;
   struct pcx_framebuffer *pfb = drawable->driverPrivate;
   unsigned int attachments[2 * 2];
   __DRIbuffer *buffers;
   int i = 0, count;

   drawable->lastStamp = drawable->dri2.stamp;
   if (!screen->dri2.loader || screen->dri2.loader->base.version < 3 ||
       !screen->dri2.loader->getBuffersWithFormat)
      return;

   if (pmesa->front_buffer_dirty)
      pmesa->glCtx.Driver.Flush(&pmesa->glCtx, 0);

   if (pfb->color_rb[0] &&
       (_mesa_is_front_buffer_drawing(&pfb->base) ||
        _mesa_is_front_buffer_reading(&pfb->base) || !pfb->color_rb[1])) {
      attachments[i++] = __DRI_BUFFER_FRONT_LEFT;
      attachments[i++] = pcx_rb_depth(pfb->color_rb[0]);
   }
   if (pfb->color_rb[1]) {
      attachments[i++] = __DRI_BUFFER_BACK_LEFT;
      attachments[i++] = pcx_rb_depth(pfb->color_rb[1]);
   }

   buffers = screen->dri2.loader->getBuffersWithFormat(drawable,
                                                       &drawable->w,
                                                       &drawable->h,
                                                       attachments, i / 2,
                                                       &count,
                                                       drawable->loaderPrivate);
   if (buffers == NULL)
      return;

   for (i = 0; i < count; i++) {
      struct pcx_renderbuffer *rb;
      struct pcx_bo *bo;

      switch (buffers[i].attachment) {
      case __DRI_BUFFER_FRONT_LEFT:
      case __DRI_BUFFER_FAKE_FRONT_LEFT:
         rb = pfb->color_rb[0];
         break;
      case __DRI_BUFFER_BACK_LEFT:
         rb = pfb->color_rb[1];
         break;
      default:
         fprintf(stderr, "pcx: unhandled buffer attachment %d\n",
                 buffers[i].attachment);
         continue;
      }
      if (rb == NULL)
         continue;

      rb->pitch = buffers[i].pitch;
      rb->cpp = buffers[i].cpp;
      if (rb->bo && rb->bo->name == buffers[i].name)
         continue;
      /* the open render targets the old buffer */
      if (rb == pmesa->draw_rb && (pmesa->scene_open || pmesa->clear_pending))
         pcxRenderScene(pmesa, PCX_R_DRAWBUF);
      if (PCX_DEBUG & DEBUG_DRI)
         fprintf(stderr, "pcx: buffer %d at %d, cpp %d, pitch %d\n",
                 buffers[i].name, buffers[i].attachment,
                 buffers[i].cpp, buffers[i].pitch);
      bo = pcx_bo_open_name(&pscreen->bom, buffers[i].name);
      pcx_bo_reference(&rb->bo, bo);
      pcx_bo_unref(bo);
   }
   driUpdateFramebufferSize(&pmesa->glCtx, drawable);
}

/* Drawables invalidated by dri2InvalidateDrawable before rendering */
void
pcxPrepareRender(struct pcx_context *pmesa)
{
   __DRIcontext *driContext = pmesa->driContext;
   __DRIdrawable *drawable;
   __DRIscreen *screen = driContext->driScreenPriv;

   if (!screen->dri2.loader)
      return;
   drawable = driContext->driDrawablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
         pcx_update_renderbuffers(driContext, drawable);
      pcxUpdateDrawBuffer(&pmesa->glCtx);
      driContext->dri2.draw_stamp = drawable->dri2.stamp;
   }
   drawable = driContext->driReadablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
         pcx_update_renderbuffers(driContext, drawable);
      driContext->dri2.read_stamp = drawable->dri2.stamp;
   }
}

const char *
pcxGetRendererString(const struct pcx_screen *screen)
{
   static char buffer[128];

   driGetRendererString(buffer, screen->caps.name, 0);
   strcat(buffer, screen->tested ? " DRI2" : " DRI2 (untested)");
   return buffer;
}

static const struct __DriverAPIRec pcx_driver_api = {
   .InitScreen      = pcxInitScreen,
   .DestroyScreen   = pcxDestroyScreen,
   .CreateContext   = pcxCreateContext,
   .DestroyContext  = pcxDestroyContext,
   .CreateBuffer    = pcxCreateBuffer,
   .DestroyBuffer   = pcxDestroyBuffer,
   .MakeCurrent     = pcxMakeCurrent,
   .UnbindContext   = pcxUnbindContext,
};

static const struct __DRIDriverVtableExtensionRec pcx_vtable = {
   .base = { __DRI_DRIVER_VTABLE, 1 },
   .vtable = &pcx_driver_api,
};

static const __DRIextension *pcx_driver_extensions[] = {
   &driCoreExtension.base,
   &driDRI2Extension.base,
   &pcx_config_options.base,
   &pcx_vtable.base,
   NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_pcx(void)
{
   globalDriverAPI = &pcx_driver_api;

   return pcx_driver_extensions;
}
