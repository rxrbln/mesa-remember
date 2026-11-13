/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file lynx3d_screen.c
 * Screen, frame buffer configurations and DRI2 drawables.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "main/context.h"
#include "main/framebuffer.h"
#include "main/renderbuffer.h"
#include "main/fbobject.h"
#include "swrast/s_renderbuffer.h"
#include "util/u_memory.h"

#include "lynx3d_context.h"
#include "lynx3d_ioctl.h"
#include "lynx3d_span.h"
#include "lynx3d_state.h"

#include "utils.h"

#include "GL/internal/dri_interface.h"

static const driOptionDescription lynx3d_driconf[] = {
   DRI_CONF_SECTION_QUALITY
      DRI_CONF_TEXTURE_DEPTH(DRI_CONF_TEXTURE_DEPTH_FB)
      DRI_CONF_LYNX3D_HWLINES(true)
      DRI_CONF_LYNX3D_HWPOINTS(true)
      DRI_CONF_LYNX3D_LOD_BIAS(true)
      DRI_CONF_LYNX3D_TABLE_FOG(true)
      DRI_CONF_LYNX3D_AA(false)
      DRI_CONF_LYNX3D_HWCLIP(false)
      DRI_CONF_LYNX3D_TEX2(false)
      DRI_CONF_LYNX3D_FB8888(false)
   DRI_CONF_SECTION_END
   DRI_CONF_SECTION_PERFORMANCE
      DRI_CONF_LYNX3D_DXT(true)
      DRI_CONF_LYNX3D_CI8(true)
      DRI_CONF_LYNX3D_ZCLEAR(0)
      DRI_CONF_LYNX3D_STRIPS(true)
      DRI_CONF_LYNX3D_UPLOAD(2)
   DRI_CONF_SECTION_END
   DRI_CONF_SECTION_DEBUG
      DRI_CONF_NO_RAST(false)
      DRI_CONF_LYNX3D_CAPS3D(-1)
   DRI_CONF_SECTION_END
};

static char *
lynx3d_driconf_get_xml(const char *driver_name)
{
   return driGetOptionsXml(lynx3d_driconf, ARRAY_SIZE(lynx3d_driconf));
}

static const __DRIconfigOptionsExtension lynx3d_config_options = {
   .base = { __DRI_CONFIG_OPTIONS, 2 },
   .xml = NULL,
   .getXml = lynx3d_driconf_get_xml,
};

/*
 * Chip paths (D3D-NOTES section 1): the 0820 HAL writes no CMD2, DPRC8 or
 * DPR9C and has no palette or DXT; the 0720 ones (3DM, 3DM+) do
 */
static const struct lynx3d_chip lynx3d_chips[] = {
   { "Lynx3D", LYNX3D_CHIP_LYNX3D, false, false, false },
   { "Lynx3DM", LYNX3D_CHIP_LYNX3DM, true, true, true },
   { "Lynx3DM+", LYNX3D_CHIP_LYNX3DMP, true, true, true },
};

/* Vendor default Caps3D for kernels without LYNX3D_PARAM_CAPS3D (D3D-NOTES) */
static const struct {
   unsigned pci_id;
   int rev;			/* -1 any */
   uint32_t caps3d;
} lynx3d_caps3d_defaults[] = {
   { 0x0820, 0xa2, 0x00088003 },
   { 0x0820, -1, 0x00000003 },
   { 0x0720, 0xb0, 0x01800001 },
   { 0x0720, -1, 0x00000001 },
};

const struct lynx3d_chip *
lynx3d_chip_lookup(unsigned id)
{
   unsigned i;

   for (i = 0; i < ARRAY_SIZE(lynx3d_chips); i++)
      if (lynx3d_chips[i].id == id)
         return &lynx3d_chips[i];
   return NULL;
}

/*
 * Every chip and revision decision from the quirk word (kernel, or the
 * vendor default, lynx3d_caps3d replacing it like the vendor registry)
 * and the chip path; CI8 and DXT never on the 0820
 */
static void
lynx3d_init_quirks(struct lynx3d_screen *screen, uint32_t caps3d)
{
   struct lynx3d_quirks *q = &screen->q;
   const int opt = driQueryOptioni(&screen->optionCache, "lynx3d_caps3d");
   const int zclear = driQueryOptioni(&screen->optionCache, "lynx3d_zclear");
   const bool c0720 = screen->chip->cmd2;

   if (opt >= 0)
      caps3d = opt;
   if (c0720 && driQueryOptionb(&screen->optionCache, "lynx3d_dxt"))
      caps3d |= LYNX3D_CAPS3D_DXT;
   if (c0720 && driQueryOptionb(&screen->optionCache, "lynx3d_ci8"))
      caps3d |= LYNX3D_CAPS3D_CI8;
   q->caps3d = caps3d;

   q->cmd2 = c0720;
   q->ci8 = screen->chip->ci8 && (caps3d & LYNX3D_CAPS3D_CI8);
   q->dxt = screen->chip->dxt && (caps3d & LYNX3D_CAPS3D_DXT);
   q->retile = !(caps3d & LYNX3D_CAPS3D_NO_RETILE);
   q->texture = !(caps3d & LYNX3D_CAPS3D_NO_TEXTURE);
   q->z = !(caps3d & LYNX3D_CAPS3D_NO_Z);
   q->blend = !(caps3d & LYNX3D_CAPS3D_NO_BLEND);
   q->bilinear = !(caps3d & LYNX3D_CAPS3D_NO_BILINEAR);
   q->mipmap = !(caps3d & LYNX3D_CAPS3D_NO_MIPMAP);
   q->half_tex = caps3d & LYNX3D_CAPS3D_HALF_TEX;
   q->box_chain = true;
   q->zero_cycle_zclear = c0720 && zclear != 1;
   q->zclear_fill = !q->zero_cycle_zclear || zclear != 2;
   q->zclear_keep_ze = c0720 && ((caps3d & LYNX3D_CAPS3D_ZFILL_KEEP_ZE) ||
                                 screen->pci_rev >= 0xb0);
   /* the vendor refuses 0820 Z buffers from 800 pixels on (memory contention) */
   q->z_max_width = c0720 ? ~0u : 800;
   q->force_zupdate = caps3d & LYNX3D_CAPS3D_FORCE_ZUPDATE;
   q->psr = c0720 && screen->pci_rev >= 0xb1 && (caps3d & LYNX3D_CAPS3D_PSR);

   q->hw_lines = driQueryOptionb(&screen->optionCache, "lynx3d_hwlines");
   q->hw_points = driQueryOptionb(&screen->optionCache, "lynx3d_hwpoints");
   q->lod_bias = c0720 && !q->psr && driQueryOptionb(&screen->optionCache, "lynx3d_lod_bias");
   q->table_fog = driQueryOptionb(&screen->optionCache, "lynx3d_table_fog");
   q->aa = driQueryOptionb(&screen->optionCache, "lynx3d_aa");
   q->hwclip = driQueryOptionb(&screen->optionCache, "lynx3d_hwclip");
   /* texture 2 vertices only through the bus master path (uAPI) */
   q->tex2 = screen->tex2 && screen->dma &&
             driQueryOptionb(&screen->optionCache, "lynx3d_tex2");
   q->fb8888 = driQueryOptionb(&screen->optionCache, "lynx3d_fb8888");
   /* UPLOAD packets: by default where the kernel copies by DMA, else on request */
   switch (driQueryOptioni(&screen->optionCache, "lynx3d_upload")) {
   case 1:
      q->upload_dma = screen->upload >= 0;
      break;
   case 2:
      q->upload_dma = screen->upload == 1;
      break;
   default:
      q->upload_dma = false;
      break;
   }

   if (getenv("LYNX3D_DEBUG"))
      fprintf(stderr, "lynx3d: %s rev 0x%02x Caps3D 0x%08x\n",
              screen->chip->name, screen->pci_rev, caps3d);
}

static uint32_t
lynx3d_default_caps3d(const struct lynx3d_screen *screen)
{
   unsigned i;

   for (i = 0; i < ARRAY_SIZE(lynx3d_caps3d_defaults); i++)
      if (lynx3d_caps3d_defaults[i].pci_id == screen->pci_id &&
          (lynx3d_caps3d_defaults[i].rev < 0 ||
           lynx3d_caps3d_defaults[i].rev == (int) screen->pci_rev))
         return lynx3d_caps3d_defaults[i].caps3d;
   return LYNX3D_CAPS3D_IDLE_FLUSH;
}

static int
lynx3dGetParam(int fd, uint32_t param, uint64_t *value)
{
   struct drm_lynx3d_getparam gp;
   int ret;

   memset(&gp, 0, sizeof(gp));
   gp.param = param;
   ret = drmCommandWriteRead(fd, DRM_LYNX3D_GETPARAM, &gp, sizeof(gp));
   if (ret == 0)
      *value = gp.value;
   return ret;
}

/*
 * 16 bit render targets and Z16, like the D3D HAL (D3D-NOTES "Targets");
 * 8888 (CMD1 [22:21] = 10) with lynx3d_fb8888
 */
static const __DRIconfig **
lynx3dFillInModes(bool fb8888)
{
   static const mesa_format formats[3] = {
      MESA_FORMAT_B5G6R5_UNORM,
      MESA_FORMAT_B8G8R8X8_UNORM,
      MESA_FORMAT_B8G8R8A8_UNORM,
   };
   static const GLenum back_buffer_modes[] = {
      __DRI_ATTRIB_SWAP_NONE, __DRI_ATTRIB_SWAP_UNDEFINED
   };
   static const uint8_t depth_bits[] = { 0, 16 };
   static const uint8_t stencil_bits[] = { 0, 0 };
   uint8_t msaa_samples_array[1] = { 0 };
   __DRIconfig **configs = NULL;
   unsigned i;

   for (i = 0; i < (fb8888 ? ARRAY_SIZE(formats) : 1); i++) {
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
      fprintf(stderr, "lynx3d: error creating FBConfigs\n");

   return (const __DRIconfig **) configs;
}

static void
lynx3dDRI2Flush(__DRIdrawable *drawable)
{
   struct lynx3d_context *lmesa;

   if (!drawable->driContextPriv || !drawable->driContextPriv->driverPrivate)
      return;

   lmesa = drawable->driContextPriv->driverPrivate;
   lynx3dFlushFrame(lmesa);
   lmesa->glCtx.Driver.Flush(&lmesa->glCtx, 0);
}

static const struct __DRI2flushExtensionRec lynx3dFlushExtension = {
   .base = { __DRI2_FLUSH, 3 },

   .flush               = lynx3dDRI2Flush,
   .invalidate          = dri2InvalidateDrawable,
};

static int
lynx3dQueryRendererInteger(__DRIscreen *psp, int param, unsigned int *value)
{
   const struct lynx3d_screen *screen = psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = 0x126f;
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = screen->pci_id;
      return 0;
   case __DRI2_RENDERER_ACCELERATED:
      value[0] = 1;
      return 0;
   case __DRI2_RENDERER_VIDEO_MEMORY:
      value[0] = screen->vram_size >> 20;
      return 0;
   case __DRI2_RENDERER_UNIFIED_MEMORY_ARCHITECTURE:
      value[0] = 0;
      return 0;
   default:
      return driQueryRendererIntegerCommon(psp, param, value);
   }
}

static int
lynx3dQueryRendererString(__DRIscreen *psp, int param, const char **value)
{
   const struct lynx3d_screen *screen = psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = "Silicon Motion";
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = lynx3dGetRendererString(screen);
      return 0;
   default:
      return -1;
   }
}

static const __DRI2rendererQueryExtension lynx3dRendererQueryExtension = {
   .base = { __DRI2_RENDERER_QUERY, 1 },

   .queryInteger        = lynx3dQueryRendererInteger,
   .queryString         = lynx3dQueryRendererString
};

static const __DRIextension *lynx3dScreenExtensions[] = {
   &dri2ConfigQueryExtension.base,
   &lynx3dFlushExtension.base,
   &lynx3dRendererQueryExtension.base,
   &dri2NoErrorExtension.base,
   NULL
};

static void
lynx3dDestroyScreen(__DRIscreen *sPriv)
{
   struct lynx3d_screen *screen = sPriv->driverPrivate;

   if (screen == NULL)
      return;

   lynx3d_bo_manager_fini(&screen->bom);
   driDestroyOptionInfo(&screen->optionCache);
   free(screen);
   sPriv->driverPrivate = NULL;
}

static const __DRIconfig **
lynx3dInitScreen(__DRIscreen *sPriv)
{
   struct lynx3d_screen *screen;
   uint64_t chip, value;

   screen = calloc(1, sizeof(*screen));
   if (screen == NULL)
      return NULL;

   screen->driScreen = sPriv;
   sPriv->driverPrivate = screen;

   if (lynx3dGetParam(sPriv->fd, LYNX3D_PARAM_CHIP, &chip) ||
       lynx3dGetParam(sPriv->fd, LYNX3D_PARAM_PCI_ID, &value)) {
      fprintf(stderr, "lynx3d: kernel driver without DRI2 support\n");
      goto fail;
   }
   screen->pci_id = value;
   if (lynx3dGetParam(sPriv->fd, LYNX3D_PARAM_PCI_REV, &value) == 0)
      screen->pci_rev = value;

   screen->chip = lynx3d_chip_lookup(chip);
   if (!screen->chip) {
      fprintf(stderr, "lynx3d: unknown chip %u (PCI 0x%04x rev 0x%02x)\n",
              (unsigned) chip, screen->pci_id, screen->pci_rev);
      goto fail;
   }

   if (lynx3dGetParam(sPriv->fd, LYNX3D_PARAM_TESTED, &value) == 0)
      screen->tested = value;
   if (!screen->tested)
      fprintf(stderr, "lynx3d: %s is not verified on hardware yet\n",
              screen->chip->name);

   if (lynx3dGetParam(sPriv->fd, LYNX3D_PARAM_VRAM_SIZE, &screen->vram_size) ||
       lynx3dGetParam(sPriv->fd, LYNX3D_PARAM_MAX_SUBMIT, &value) || !value)
      goto fail;
   screen->max_submit = value;
   if (lynx3dGetParam(sPriv->fd, LYNX3D_PARAM_VRAM_AVAIL, &screen->vram_avail) ||
       !screen->vram_avail)
      screen->vram_avail = screen->vram_size;
   if (lynx3dGetParam(sPriv->fd, LYNX3D_PARAM_TEX2, &value) == 0)
      screen->tex2 = value;
   if (lynx3dGetParam(sPriv->fd, LYNX3D_PARAM_DMA, &value) == 0)
      screen->dma = value;
   screen->upload = lynx3dGetParam(sPriv->fd, LYNX3D_PARAM_UPLOAD_DMA, &value) ? -1 : value;
   if (lynx3dGetParam(sPriv->fd, LYNX3D_PARAM_FLIP, &value) == 0)
      screen->flip = value;

   if (!lynx3d_bo_manager_init(&screen->bom, sPriv->fd))
      goto fail;

   /* Defaults, then drirc and the environment for the screen's decisions */
   driOptionCache options;

   memset(&options, 0, sizeof(options));
   driParseOptionInfo(&options, lynx3d_driconf, ARRAY_SIZE(lynx3d_driconf));
   driParseConfigFiles(&screen->optionCache, &options, sPriv->myNum,
                       "lynx3d", NULL, NULL, NULL, 0, NULL, 0);
   driDestroyOptionCache(&options);
   if (lynx3dGetParam(sPriv->fd, LYNX3D_PARAM_CAPS3D, &value))
      value = lynx3d_default_caps3d(screen);
   lynx3d_init_quirks(screen, value);

   sPriv->extensions = lynx3dScreenExtensions;
   sPriv->max_gl_compat_version = 13;

   return lynx3dFillInModes(screen->q.fb8888);

fail:
   free(screen);
   sPriv->driverPrivate = NULL;
   return NULL;
}

static GLboolean
lynx3dCreateBuffer(__DRIscreen *driScrnPriv, __DRIdrawable *driDrawPriv,
                   const struct gl_config *mesaVis, GLboolean isPixmap)
{
   struct lynx3d_framebuffer *lfb;
   mesa_format rgbFormat;

   if (isPixmap)
      return GL_FALSE;

   lfb = CALLOC_STRUCT(lynx3d_framebuffer);
   if (!lfb)
      return GL_FALSE;

   _mesa_initialize_window_framebuffer(&lfb->base, mesaVis);

   if (mesaVis->redBits == 5)
      rgbFormat = MESA_FORMAT_B5G6R5_UNORM;
   else if (mesaVis->alphaBits == 0)
      rgbFormat = MESA_FORMAT_B8G8R8X8_UNORM;
   else
      rgbFormat = MESA_FORMAT_B8G8R8A8_UNORM;

   lfb->color_rb[0] = lynx3d_create_renderbuffer(rgbFormat, driDrawPriv);
   _mesa_attach_and_own_rb(&lfb->base, BUFFER_FRONT_LEFT,
                           &lfb->color_rb[0]->base.Base);

   if (mesaVis->doubleBufferMode) {
      lfb->color_rb[1] = lynx3d_create_renderbuffer(rgbFormat, driDrawPriv);
      _mesa_attach_and_own_rb(&lfb->base, BUFFER_BACK_LEFT,
                              &lfb->color_rb[1]->base.Base);
   }

   if (mesaVis->depthBits == 16) {
      lfb->depth_rb = lynx3d_create_renderbuffer(MESA_FORMAT_Z_UNORM16,
                                                 driDrawPriv);
      _mesa_attach_and_own_rb(&lfb->base, BUFFER_DEPTH,
                              &lfb->depth_rb->base.Base);
   }

   _swrast_add_soft_renderbuffers(&lfb->base,
                                  GL_FALSE, GL_FALSE, GL_FALSE,
                                  mesaVis->accumRedBits > 0,
                                  GL_FALSE);

   driDrawPriv->driverPrivate = lfb;
   return GL_TRUE;
}

static void
lynx3dDestroyBuffer(__DRIdrawable *driDrawPriv)
{
   _mesa_reference_framebuffer((struct gl_framebuffer **)
                               (&(driDrawPriv->driverPrivate)), NULL);
}

/* Fetch the colour buffers from the window system, allocate the Z buffer */
void
lynx3d_update_renderbuffers(__DRIcontext *context, __DRIdrawable *drawable)
{
   __DRIscreen *screen = context->driScreenPriv;
   struct lynx3d_context *lmesa = context->driverPrivate;
   struct lynx3d_screen *lscreen = lmesa->screen;
   struct lynx3d_framebuffer *lfb = drawable->driverPrivate;
   struct lynx3d_renderbuffer *drb = lfb->depth_rb;
   unsigned int attachments[2 * 2];
   __DRIbuffer *buffers;
   int i = 0, count;

   drawable->lastStamp = drawable->dri2.stamp;

   if (!screen->dri2.loader || screen->dri2.loader->base.version < 3 ||
       !screen->dri2.loader->getBuffersWithFormat)
      return;

   if (lmesa->front_buffer_dirty)
      lmesa->glCtx.Driver.Flush(&lmesa->glCtx, 0);

   if (lfb->color_rb[0] &&
       (_mesa_is_front_buffer_drawing(&lfb->base) ||
        _mesa_is_front_buffer_reading(&lfb->base) || !lfb->color_rb[1])) {
      attachments[i++] = __DRI_BUFFER_FRONT_LEFT;
      attachments[i++] = lfb->color_rb[0]->cpp * 8;
   }

   if (lfb->color_rb[1]) {
      attachments[i++] = __DRI_BUFFER_BACK_LEFT;
      attachments[i++] = lfb->color_rb[1]->cpp * 8;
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
      struct lynx3d_renderbuffer *rb;
      struct lynx3d_bo *bo;

      switch (buffers[i].attachment) {
      case __DRI_BUFFER_FRONT_LEFT:
      case __DRI_BUFFER_FAKE_FRONT_LEFT:
         rb = lfb->color_rb[0];
         break;
      case __DRI_BUFFER_BACK_LEFT:
         rb = lfb->color_rb[1];
         break;
      default:
         fprintf(stderr, "lynx3d: unhandled buffer attachment %d\n",
                 buffers[i].attachment);
         continue;
      }

      if (rb == NULL)
         continue;

      rb->pitch = buffers[i].pitch;
      rb->cpp = buffers[i].cpp;

      if (rb->bo && rb->bo->name == buffers[i].name)
         continue;

      if (LYNX3D_DEBUG & DEBUG_DRI)
         fprintf(stderr, "lynx3d: buffer %d at %d, cpp %d, pitch %d\n",
                 buffers[i].name, buffers[i].attachment,
                 buffers[i].cpp, buffers[i].pitch);

      bo = lynx3d_bo_open_name(&lscreen->bom, buffers[i].name);
      lynx3d_bo_reference(&rb->bo, bo);
      lynx3d_bo_unref(bo);
   }

   /* Z16 at 16 byte pitch (2D fill offsets), vendor padding of 100 lines + 2 KB */
   if (drb && drawable->w > 0 && drawable->h > 0) {
      const unsigned pitch = ALIGN(drawable->w * 2, 16);
      const uint64_t size = (uint64_t) pitch * (drawable->h + LYNX3D_Z_EXTRA_LINES) +
                            LYNX3D_DRAW_SLACK;

      if (!drb->bo || drb->pitch != pitch || drb->bo->size < size) {
         struct lynx3d_bo *bo = lynx3d_bo_create(&lscreen->bom,
                                                 ALIGN(size, 4096),
                                                 LYNX3D_GEM_DOMAIN_VRAM);
         lynx3d_bo_reference(&drb->bo, bo);
         lynx3d_bo_unref(bo);
         drb->pitch = pitch;
         drb->cpp = 2;
      }
   }

   lmesa->dirty |= LYNX3D_UPLOAD_ALL;
   driUpdateFramebufferSize(&lmesa->glCtx, drawable);
}

/*
 * Pick up drawables invalidated by dri2InvalidateDrawable before
 * rendering to a back buffer with a pending swap.
 */
void
lynx3dPrepareRender(struct lynx3d_context *lmesa)
{
   __DRIcontext *driContext = lmesa->driContext;
   __DRIdrawable *drawable;
   __DRIscreen *screen = driContext->driScreenPriv;

   if (!screen->dri2.loader)
      return;

   drawable = driContext->driDrawablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
         lynx3d_update_renderbuffers(driContext, drawable);

      lynx3dUpdateDrawBuffer(&lmesa->glCtx);
      driContext->dri2.draw_stamp = drawable->dri2.stamp;
   }

   drawable = driContext->driReadablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
         lynx3d_update_renderbuffers(driContext, drawable);
      driContext->dri2.read_stamp = drawable->dri2.stamp;
   }
}

const char *
lynx3dGetRendererString(const struct lynx3d_screen *screen)
{
   static char buffer[128];

   driGetRendererString(buffer, screen->chip->name, 0);
   strcat(buffer, screen->tested ? " DRI2" : " DRI2 (untested)");
   return buffer;
}

static const struct __DriverAPIRec lynx3d_driver_api = {
   .InitScreen      = lynx3dInitScreen,
   .DestroyScreen   = lynx3dDestroyScreen,
   .CreateContext   = lynx3dCreateContext,
   .DestroyContext  = lynx3dDestroyContext,
   .CreateBuffer    = lynx3dCreateBuffer,
   .DestroyBuffer   = lynx3dDestroyBuffer,
   .MakeCurrent     = lynx3dMakeCurrent,
   .UnbindContext   = lynx3dUnbindContext,
};

static const struct __DRIDriverVtableExtensionRec lynx3d_vtable = {
   .base = { __DRI_DRIVER_VTABLE, 1 },
   .vtable = &lynx3d_driver_api,
};

static const __DRIextension *lynx3d_driver_extensions[] = {
   &driCoreExtension.base,
   &driDRI2Extension.base,
   &lynx3d_config_options.base,
   &lynx3d_vtable.base,
   NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_lynx3d(void)
{
   globalDriverAPI = &lynx3d_driver_api;

   return lynx3d_driver_extensions;
}
