/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_screen.c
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

#include "sis315_context.h"
#include "sis315_ioctl.h"
#include "sis315_span.h"
#include "sis315_state.h"
#include "sis315_tnl.h"
#include "sis315_coarsez.h"

#include "utils.h"

#include "GL/internal/dri_interface.h"

static const driOptionDescription sis315_driconf[] = {
   DRI_CONF_SECTION_QUALITY
      DRI_CONF_TEXTURE_DEPTH(DRI_CONF_TEXTURE_DEPTH_FB)
      DRI_CONF_SIS315_STIPPLE(1)
      DRI_CONF_SIS315_LINE_PATTERN(1)
      DRI_CONF_SIS315_POINT_SMOOTH(true)
   DRI_CONF_SECTION_END
   DRI_CONF_SECTION_PERFORMANCE
      DRI_CONF_SIS315_DXT(true)
      DRI_CONF_SIS315_TNL(1)
      DRI_CONF_SIS315_COARSEZ(false)
      DRI_CONF_SIS315_ZFILL(true)
      DRI_CONF_SIS315_STRIPS(1)
      DRI_CONF_SIS315_VBUF(0)
      DRI_CONF_SIS315_TEXSWIZZLE(0)
   DRI_CONF_SECTION_END
   DRI_CONF_SECTION_DEBUG
      DRI_CONF_NO_RAST(false)
      DRI_CONF_SIS315_ZSWIZZLE(0)
   DRI_CONF_SECTION_END
};

static char *
sis315_driconf_get_xml(const char *driver_name)
{
   return driGetOptionsXml(sis315_driconf, ARRAY_SIZE(sis315_driconf));
}

static const __DRIconfigOptionsExtension sis315_config_options = {
   .base = { __DRI_CONFIG_OPTIONS, 2 },
   .xml = NULL,
   .getXml = sis315_driconf_get_xml,
};

static int
sis315GetParam(int fd, uint32_t param, uint64_t *value)
{
   struct drm_sis315_getparam gp;
   int ret;

   memset(&gp, 0, sizeof(gp));
   gp.param = param;
   ret = drmCommandWriteRead(fd, DRM_SIS315_GETPARAM, &gp, sizeof(gp));
   if (ret == 0)
      *value = gp.value;
   return ret;
}

/* RGB565 and 8888 with Z16 or Z24S8 (vendor pixel formats 1-10) */
static const __DRIconfig **
sis315FillInModes(void)
{
   static const mesa_format formats[3] = {
      MESA_FORMAT_B5G6R5_UNORM,
      MESA_FORMAT_B8G8R8X8_UNORM,
      MESA_FORMAT_B8G8R8A8_UNORM
   };
   static const GLenum back_buffer_modes[] = {
      __DRI_ATTRIB_SWAP_NONE, __DRI_ATTRIB_SWAP_UNDEFINED
   };
   static const uint8_t depth_bits[] = { 0, 16, 24 };
   static const uint8_t stencil_bits[] = { 0, 0, 8 };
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
      fprintf(stderr, "sis315: error creating FBConfigs\n");

   return (const __DRIconfig **) configs;
}

static void
sis315DRI2Flush(__DRIdrawable *drawable)
{
   struct sis315_context *smesa;

   if (!drawable->driContextPriv || !drawable->driContextPriv->driverPrivate)
      return;

   smesa = drawable->driContextPriv->driverPrivate;
   sis315FlushFrame(smesa);
   smesa->glCtx.Driver.Flush(&smesa->glCtx, 0);
}

static const struct __DRI2flushExtensionRec sis315FlushExtension = {
   .base = { __DRI2_FLUSH, 3 },

   .flush               = sis315DRI2Flush,
   .invalidate          = dri2InvalidateDrawable,
};

static int
sis315QueryRendererInteger(__DRIscreen *psp, int param, unsigned int *value)
{
   const struct sis315_screen *screen = psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = 0x1039;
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
      value[0] = screen->host_id != 0;
      return 0;
   default:
      return driQueryRendererIntegerCommon(psp, param, value);
   }
}

static int
sis315QueryRendererString(__DRIscreen *psp, int param, const char **value)
{
   const struct sis315_screen *screen = psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = "SiS";
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = sis315GetRendererString(screen);
      return 0;
   default:
      return -1;
   }
}

static const __DRI2rendererQueryExtension sis315RendererQueryExtension = {
   .base = { __DRI2_RENDERER_QUERY, 1 },

   .queryInteger        = sis315QueryRendererInteger,
   .queryString         = sis315QueryRendererString
};

static const __DRIextension *sis315ScreenExtensions[] = {
   &dri2ConfigQueryExtension.base,
   &sis315FlushExtension.base,
   &sis315RendererQueryExtension.base,
   &dri2NoErrorExtension.base,
   NULL
};

static void
sis315DestroyScreen(__DRIscreen *sPriv)
{
   struct sis315_screen *screen = sPriv->driverPrivate;

   if (screen == NULL)
      return;

   sis315_bo_manager_fini(&screen->bom);
   driDestroyOptionInfo(&screen->optionCache);
   free(screen);
   sPriv->driverPrivate = NULL;
}

static const __DRIconfig **
sis315InitScreen(__DRIscreen *sPriv)
{
   struct sis315_screen *screen;
   uint64_t family, chip, value;

   screen = calloc(1, sizeof(*screen));
   if (screen == NULL)
      return NULL;

   screen->driScreen = sPriv;
   sPriv->driverPrivate = screen;

   if (sis315GetParam(sPriv->fd, SIS315_PARAM_FAMILY, &family) ||
       sis315GetParam(sPriv->fd, SIS315_PARAM_CHIP, &chip) ||
       sis315GetParam(sPriv->fd, SIS315_PARAM_PCI_ID, &value)) {
      fprintf(stderr, "sis315: kernel driver without DRI2 support\n");
      goto fail;
   }
   screen->pci_id = value;
   if (sis315GetParam(sPriv->fd, SIS315_PARAM_HOST_ID, &value) == 0)
      screen->host_id = value;

   screen->chip = sis315_chip_from_ids(family, chip);
   if (!screen->chip || screen->chip->no_icd_3d) {
      fprintf(stderr, "sis315: no 3D engine support for family 0x%x chip "
              "0x%x (PCI 0x%04x)\n", (unsigned) family, (unsigned) chip,
              screen->pci_id);
      goto fail;
   }

   if (sis315GetParam(sPriv->fd, SIS315_PARAM_3D, &value) || !value) {
      fprintf(stderr, "sis315: kernel refuses 3D packets on %s\n",
              screen->chip->name);
      goto fail;
   }

   if (sis315GetParam(sPriv->fd, SIS315_PARAM_TESTED, &value) == 0)
      screen->tested = value;
   if (!screen->tested)
      fprintf(stderr, "sis315: %s is not verified on hardware yet\n",
              screen->chip->name);

   if (sis315GetParam(sPriv->fd, SIS315_PARAM_VRAM_SIZE, &screen->vram_size) ||
       sis315GetParam(sPriv->fd, SIS315_PARAM_MAX_SUBMIT, &value))
      goto fail;
   screen->max_submit = value;
   if (sis315GetParam(sPriv->fd, SIS315_PARAM_VRAM_AVAIL, &screen->vram_avail) ||
       !screen->vram_avail)
      screen->vram_avail = screen->vram_size;
   if (sis315GetParam(sPriv->fd, SIS315_PARAM_COARSE_Z, &value) == 0)
      screen->coarse_z = value && sis315_has_coarse_z(screen->chip);
   if (sis315GetParam(sPriv->fd, SIS315_PARAM_VBUF, &value) == 0)
      screen->vbuf = value;

   if (!sis315_bo_manager_init(&screen->bom, sPriv->fd))
      goto fail;

   driParseOptionInfo(&screen->optionCache, sis315_driconf,
                      ARRAY_SIZE(sis315_driconf));

   sPriv->extensions = sis315ScreenExtensions;
   sPriv->max_gl_compat_version = 13;

   return sis315FillInModes();

fail:
   free(screen);
   sPriv->driverPrivate = NULL;
   return NULL;
}

static GLboolean
sis315CreateBuffer(__DRIscreen *driScrnPriv, __DRIdrawable *driDrawPriv,
                   const struct gl_config *mesaVis, GLboolean isPixmap)
{
   struct sis315_framebuffer *sfb;
   mesa_format rgbFormat;

   if (isPixmap)
      return GL_FALSE;

   sfb = CALLOC_STRUCT(sis315_framebuffer);
   if (!sfb)
      return GL_FALSE;

   _mesa_initialize_window_framebuffer(&sfb->base, mesaVis);

   if (mesaVis->redBits == 5)
      rgbFormat = MESA_FORMAT_B5G6R5_UNORM;
   else if (mesaVis->alphaBits == 0)
      rgbFormat = MESA_FORMAT_B8G8R8X8_UNORM;
   else
      rgbFormat = MESA_FORMAT_B8G8R8A8_UNORM;

   sfb->color_rb[0] = sis315_create_renderbuffer(rgbFormat, driDrawPriv);
   _mesa_attach_and_own_rb(&sfb->base, BUFFER_FRONT_LEFT,
                           &sfb->color_rb[0]->base.Base);

   if (mesaVis->doubleBufferMode) {
      sfb->color_rb[1] = sis315_create_renderbuffer(rgbFormat, driDrawPriv);
      _mesa_attach_and_own_rb(&sfb->base, BUFFER_BACK_LEFT,
                              &sfb->color_rb[1]->base.Base);
   }

   /* The Z24S8 memory encoding is OPEN, spans assume 24 bit unorm */
   if (mesaVis->depthBits == 24) {
      sfb->depth_rb = sis315_create_renderbuffer(MESA_FORMAT_S8_UINT_Z24_UNORM,
                                                 driDrawPriv);
      _mesa_attach_and_own_rb(&sfb->base, BUFFER_DEPTH,
                              &sfb->depth_rb->base.Base);
      if (mesaVis->stencilBits)
         _mesa_attach_and_reference_rb(&sfb->base, BUFFER_STENCIL,
                                       &sfb->depth_rb->base.Base);
   } else if (mesaVis->depthBits == 16) {
      sfb->depth_rb = sis315_create_renderbuffer(MESA_FORMAT_Z_UNORM16,
                                                 driDrawPriv);
      _mesa_attach_and_own_rb(&sfb->base, BUFFER_DEPTH,
                              &sfb->depth_rb->base.Base);
   }

   _swrast_add_soft_renderbuffers(&sfb->base,
                                  GL_FALSE, GL_FALSE, GL_FALSE,
                                  mesaVis->accumRedBits > 0,
                                  GL_FALSE);

   driDrawPriv->driverPrivate = sfb;
   return GL_TRUE;
}

static void
sis315DestroyBuffer(__DRIdrawable *driDrawPriv)
{
   _mesa_reference_framebuffer((struct gl_framebuffer **)
                               (&(driDrawPriv->driverPrivate)), NULL);
}

/*
 * Fetch the colour buffers from the window system and allocate the depth
 * buffer, 8 pixels wider on the 660 and 760.
 */
void
sis315_update_renderbuffers(__DRIcontext *context, __DRIdrawable *drawable)
{
   __DRIscreen *screen = context->driScreenPriv;
   struct sis315_context *smesa = context->driverPrivate;
   struct sis315_screen *sscreen = smesa->screen;
   struct sis315_framebuffer *sfb = drawable->driverPrivate;
   struct sis315_renderbuffer *drb = sfb->depth_rb;
   unsigned int attachments[2 * 2];
   __DRIbuffer *buffers;
   int i = 0, count;

   drawable->lastStamp = drawable->dri2.stamp;

   if (!screen->dri2.loader || screen->dri2.loader->base.version < 3 ||
       !screen->dri2.loader->getBuffersWithFormat)
      return;

   if (smesa->front_buffer_dirty)
      smesa->glCtx.Driver.Flush(&smesa->glCtx, 0);

   sis315FlushVertices(smesa);

   if (sfb->color_rb[0] &&
       (_mesa_is_front_buffer_drawing(&sfb->base) ||
        _mesa_is_front_buffer_reading(&sfb->base) || !sfb->color_rb[1])) {
      attachments[i++] = __DRI_BUFFER_FRONT_LEFT;
      attachments[i++] = sfb->color_rb[0]->cpp * 8;
   }

   if (sfb->color_rb[1]) {
      attachments[i++] = __DRI_BUFFER_BACK_LEFT;
      attachments[i++] = sfb->color_rb[1]->cpp * 8;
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
      struct sis315_renderbuffer *rb;
      struct sis315_bo *bo;

      switch (buffers[i].attachment) {
      case __DRI_BUFFER_FRONT_LEFT:
      case __DRI_BUFFER_FAKE_FRONT_LEFT:
         rb = sfb->color_rb[0];
         break;
      case __DRI_BUFFER_BACK_LEFT:
         rb = sfb->color_rb[1];
         break;
      default:
         fprintf(stderr, "sis315: unhandled buffer attachment %d\n",
                 buffers[i].attachment);
         continue;
      }

      if (rb == NULL)
         continue;

      rb->pitch = buffers[i].pitch;
      rb->cpp = buffers[i].cpp;

      if (rb->bo && rb->bo->name == buffers[i].name)
         continue;

      if (SIS315_DEBUG & DEBUG_DRI)
         fprintf(stderr, "sis315: buffer %d at %d, cpp %d, pitch %d\n",
                 buffers[i].name, buffers[i].attachment,
                 buffers[i].cpp, buffers[i].pitch);

      bo = sis315_bo_open_name(&sscreen->bom, buffers[i].name);
      sis315_bo_reference(&rb->bo, bo);
      sis315_bo_unref(bo);
   }

   if (drb && drawable->w > 0 && drawable->h > 0) {
      bool new_depth = false;

      /* Z swizzle: whole 8x4 blocks (SiSCreateDDrawDepthSurface) */
      const unsigned bw = smesa->z_swizzle ? SIS315_ZSWZ_BLOCK_W : 1;
      const unsigned bh = smesa->z_swizzle ? SIS315_ZSWZ_BLOCK_H : 1;
      const unsigned width = ALIGN(drawable->w, bw) + sis315_z_extra_width(sscreen->chip);
      const unsigned pitch = ALIGN(width * drb->cpp, 16);
      const uint64_t size = (uint64_t) pitch * ALIGN(drawable->h, bh);

      if (!drb->bo || drb->pitch != pitch || drb->bo->size < size) {
         struct sis315_bo *bo = sis315_bo_create(&sscreen->bom,
                                                 ALIGN(size, 4096),
                                                 SIS315_GEM_DOMAIN_VRAM);
         sis315_bo_reference(&drb->bo, bo);
         sis315_bo_unref(bo);
         drb->pitch = pitch;
         drb->stencil_uniform = true;
         drb->stencil_value = 0;
         new_depth = true;
      }
      sis315CoarseZUpdate(smesa, drb, drawable->w, drawable->h, new_depth);
   }

   smesa->dirty |= SIS315_UPLOAD_ALL;
   driUpdateFramebufferSize(&smesa->glCtx, drawable);
}

/*
 * Pick up drawables invalidated by dri2InvalidateDrawable before
 * rendering to a back buffer with a pending swap.
 */
void
sis315PrepareRender(struct sis315_context *smesa)
{
   __DRIcontext *driContext = smesa->driContext;
   __DRIdrawable *drawable;
   __DRIscreen *screen = driContext->driScreenPriv;

   if (!screen->dri2.loader)
      return;

   drawable = driContext->driDrawablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
         sis315_update_renderbuffers(driContext, drawable);

      sis315UpdateDrawBuffer(&smesa->glCtx);
      driContext->dri2.draw_stamp = drawable->dri2.stamp;
   }

   drawable = driContext->driReadablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
         sis315_update_renderbuffers(driContext, drawable);
      driContext->dri2.read_stamp = drawable->dri2.stamp;
   }
}

const char *
sis315GetRendererString(const struct sis315_screen *screen)
{
   static char buffer[128];

   driGetRendererString(buffer, screen->chip->name, 0);
   strcat(buffer, screen->tested ? " DRI2" : " DRI2 (untested)");
   return buffer;
}

static const struct __DriverAPIRec sis315_driver_api = {
   .InitScreen      = sis315InitScreen,
   .DestroyScreen   = sis315DestroyScreen,
   .CreateContext   = sis315CreateContext,
   .DestroyContext  = sis315DestroyContext,
   .CreateBuffer    = sis315CreateBuffer,
   .DestroyBuffer   = sis315DestroyBuffer,
   .MakeCurrent     = sis315MakeCurrent,
   .UnbindContext   = sis315UnbindContext,
};

static const struct __DRIDriverVtableExtensionRec sis315_vtable = {
   .base = { __DRI_DRIVER_VTABLE, 1 },
   .vtable = &sis315_driver_api,
};

static const __DRIextension *sis315_driver_extensions[] = {
   &driCoreExtension.base,
   &driDRI2Extension.base,
   &sis315_config_options.base,
   &sis315_vtable.base,
   NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_sis315(void)
{
   globalDriverAPI = &sis315_driver_api;

   return sis315_driver_extensions;
}
