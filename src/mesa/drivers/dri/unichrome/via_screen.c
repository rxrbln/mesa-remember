/*
 * Copyright 1998-2003 VIA Technologies, Inc. All Rights Reserved.
 * Copyright 2001-2003 S3 Graphics, Inc. All Rights Reserved.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sub license,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
 * VIA, S3 GRAPHICS, AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "main/context.h"
#include "main/framebuffer.h"
#include "main/renderbuffer.h"
#include "swrast/s_renderbuffer.h"
#include "util/u_memory.h"

#include "utils.h"
#include "dri_util.h"
#include "GL/internal/dri_interface.h"

#include "via_context.h"
#include "via_ioctl.h"
#include "via_screen.h"
#include "via_span.h"
#include "via_state.h"

static const driOptionDescription via_driconf[] = {
    DRI_CONF_SECTION_QUALITY
        DRI_CONF_EXCESS_MIPMAP(false)
    DRI_CONF_SECTION_END
    DRI_CONF_SECTION_DEBUG
        DRI_CONF_NO_RAST(false)
    DRI_CONF_SECTION_END
};

static char *
via_driconf_get_xml(const char *driver_name)
{
   return driGetOptionsXml(via_driconf, ARRAY_SIZE(via_driconf));
}

static const __DRIconfigOptionsExtension via_config_options = {
   .base = { __DRI_CONFIG_OPTIONS, 2 },
   .xml = NULL,
   .getXml = via_driconf_get_xml,
};


static int
viaGetParam(int fd, uint32_t param, uint64_t *value)
{
   struct drm_via_getparam gp;

   memset(&gp, 0, sizeof(gp));
   gp.param = param;
   if (drmIoctl(fd, DRM_IOCTL_VIA_GETPARAM, &gp))
      return -1;
   *value = gp.value;
   return 0;
}


const char *
viaGetRendererString(const viaScreenPrivate *screen)
{
   switch (screen->deviceID) {
   case 0x3022:
   case 0x3122:
      return "UniChrome (CLE266)";
   case 0x7205:
      return "UniChrome (KM400/P4M800)";
   case 0x3108:
      return "UniChrome Pro (K8M800)";
   case 0x3118:
      return "UniChrome Pro (PM8x0/CN400)";
   case 0x3344:
      return "UniChrome Pro (P4M800 Pro/CN700)";
   case 0x3157:
      return "UniChrome Pro II (CX700)";
   case 0x3343:
      return "UniChrome Pro II (P4M890)";
   default:
      return "UniChrome";
   }
}


static const __DRIconfig **
viaFillInModes(void)
{
   static const mesa_format formats[3] = {
      MESA_FORMAT_B5G6R5_UNORM,
      MESA_FORMAT_B8G8R8X8_UNORM,
      MESA_FORMAT_B8G8R8A8_UNORM
   };
   /* GLX_SWAP_COPY_OML is not supported, the window system may flip. */
   static const GLenum back_buffer_modes[] = {
      __DRI_ATTRIB_SWAP_NONE, __DRI_ATTRIB_SWAP_UNDEFINED
   };
   static const uint8_t depth_bits[4]   = { 0, 16, 24, 32 };
   static const uint8_t stencil_bits[4] = { 0,  0,  8,  0 };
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
      fprintf(stderr, "[%s:%u] Error creating FBConfig!\n", __func__,
              __LINE__);

   return (const __DRIconfig **) configs;
}


static void
viaDRI2Flush(__DRIdrawable *drawable)
{
   struct via_context *vmesa;

   if (!drawable->driContextPriv || !drawable->driContextPriv->driverPrivate)
      return;

   vmesa = (struct via_context *) drawable->driContextPriv->driverPrivate;
   viaFlushFrame(vmesa);
   vmesa->glCtx.Driver.Flush(&vmesa->glCtx, 0);
}

static const struct __DRI2flushExtensionRec viaFlushExtension = {
   .base = { __DRI2_FLUSH, 3 },

   .flush               = viaDRI2Flush,
   .invalidate          = dri2InvalidateDrawable,
};


static int
viaQueryRendererInteger(__DRIscreen *psp, int param, unsigned int *value)
{
   viaScreenPrivate *screen = (viaScreenPrivate *) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = 0x1106;
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = screen->deviceID;
      return 0;
   case __DRI2_RENDERER_ACCELERATED:
      value[0] = 1;
      return 0;
   case __DRI2_RENDERER_VIDEO_MEMORY:
      value[0] = screen->vram_size >> 20;
      return 0;
   case __DRI2_RENDERER_UNIFIED_MEMORY_ARCHITECTURE:
      value[0] = 1;
      return 0;
   default:
      return driQueryRendererIntegerCommon(psp, param, value);
   }
}

static int
viaQueryRendererString(__DRIscreen *psp, int param, const char **value)
{
   viaScreenPrivate *screen = (viaScreenPrivate *) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = "VIA Technology";
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = viaGetRendererString(screen);
      return 0;
   default:
      return -1;
   }
}

static const __DRI2rendererQueryExtension viaRendererQueryExtension = {
   .base = { __DRI2_RENDERER_QUERY, 1 },

   .queryInteger        = viaQueryRendererInteger,
   .queryString         = viaQueryRendererString
};


static const __DRIextension *viaScreenExtensions[] = {
   &dri2ConfigQueryExtension.base,
   &viaFlushExtension.base,
   &viaRendererQueryExtension.base,
   &dri2NoErrorExtension.base,
   NULL
};


static void
viaDestroyScreen(__DRIscreen *sPriv)
{
   viaScreenPrivate *viaScreen = (viaScreenPrivate *) sPriv->driverPrivate;

   if (!viaScreen)
      return;

   via_bo_manager_fini(&viaScreen->bom);
   driDestroyOptionInfo(&viaScreen->optionCache);

   free(viaScreen);
   sPriv->driverPrivate = NULL;
}


/**
 * This is the driver specific part of the createNewScreen entry point.
 *
 * \return the struct gl_config supported by this driver
 */
static const __DRIconfig **
viaInitScreen(__DRIscreen *sPriv)
{
   viaScreenPrivate *viaScreen;
   uint64_t value;

   viaScreen = calloc(1, sizeof(*viaScreen));
   if (!viaScreen)
      return NULL;

   viaScreen->driScrnPriv = sPriv;
   sPriv->driverPrivate = viaScreen;

   if (viaGetParam(sPriv->fd, VIA_PARAM_CHIP_ID, &value)) {
      fprintf(stderr, "unichrome: kernel driver without DRI2 support\n");
      goto fail;
   }
   viaScreen->deviceID = value;

   if (viaGetParam(sPriv->fd, VIA_PARAM_CHIP_REV, &value) == 0)
      viaScreen->chipRev = value;

   if (viaGetParam(sPriv->fd, VIA_PARAM_VRAM_SIZE, &viaScreen->vram_size) ||
       viaGetParam(sPriv->fd, VIA_PARAM_HC_MAX, &value))
      goto fail;
   viaScreen->hc_max = value;

   if (viaGetParam(sPriv->fd, VIA_PARAM_VRAM_AVAIL, &viaScreen->vram_avail) ||
       !viaScreen->vram_avail)
      viaScreen->vram_avail = viaScreen->vram_size;

   if (viaGetParam(sPriv->fd, VIA_PARAM_AGP_SIZE, &value) == 0)
      viaScreen->agp_size = value;

   if (!via_bo_manager_init(&viaScreen->bom, sPriv->fd))
      goto fail;

   driParseOptionInfo(&viaScreen->optionCache, via_driconf,
                      ARRAY_SIZE(via_driconf));

   sPriv->extensions = viaScreenExtensions;
   sPriv->max_gl_compat_version = 13;

   return viaFillInModes();

fail:
   free(viaScreen);
   sPriv->driverPrivate = NULL;
   return NULL;
}


/**
 * Create the Mesa framebuffer and renderbuffers for a given window/drawable.
 */
static GLboolean
viaCreateBuffer(__DRIscreen *driScrnPriv,
                __DRIdrawable *driDrawPriv,
                const struct gl_config *mesaVis,
                GLboolean isPixmap)
{
   struct via_framebuffer *vfb;
   mesa_format rgbFormat;

   if (isPixmap)
      return GL_FALSE; /* not implemented */

   vfb = CALLOC_STRUCT(via_framebuffer);
   if (!vfb)
      return GL_FALSE;

   _mesa_initialize_window_framebuffer(&vfb->base, mesaVis);

   if (mesaVis->redBits == 5)
      rgbFormat = MESA_FORMAT_B5G6R5_UNORM;
   else if (mesaVis->alphaBits == 0)
      rgbFormat = MESA_FORMAT_B8G8R8X8_UNORM;
   else
      rgbFormat = MESA_FORMAT_B8G8R8A8_UNORM;

   vfb->color_rb[0] = via_create_renderbuffer(rgbFormat, driDrawPriv);
   _mesa_attach_and_own_rb(&vfb->base, BUFFER_FRONT_LEFT,
                           &vfb->color_rb[0]->base.Base);

   if (mesaVis->doubleBufferMode) {
      vfb->color_rb[1] = via_create_renderbuffer(rgbFormat, driDrawPriv);
      _mesa_attach_and_own_rb(&vfb->base, BUFFER_BACK_LEFT,
                              &vfb->color_rb[1]->base.Base);
   }

   /* Depth and stencil share one buffer allocated by the driver */
   if (mesaVis->depthBits == 24 && mesaVis->stencilBits == 8) {
      vfb->depth_rb = via_create_renderbuffer(MESA_FORMAT_S8_UINT_Z24_UNORM,
                                              driDrawPriv);
      _mesa_attach_and_own_rb(&vfb->base, BUFFER_DEPTH,
                              &vfb->depth_rb->base.Base);
      _mesa_attach_and_reference_rb(&vfb->base, BUFFER_STENCIL,
                                    &vfb->depth_rb->base.Base);
   } else if (mesaVis->depthBits == 24) {
      vfb->depth_rb = via_create_renderbuffer(MESA_FORMAT_X8_UINT_Z24_UNORM,
                                              driDrawPriv);
      _mesa_attach_and_own_rb(&vfb->base, BUFFER_DEPTH,
                              &vfb->depth_rb->base.Base);
   } else if (mesaVis->depthBits == 32) {
      vfb->depth_rb = via_create_renderbuffer(MESA_FORMAT_Z_UNORM32,
                                              driDrawPriv);
      _mesa_attach_and_own_rb(&vfb->base, BUFFER_DEPTH,
                              &vfb->depth_rb->base.Base);
   } else if (mesaVis->depthBits == 16) {
      vfb->depth_rb = via_create_renderbuffer(MESA_FORMAT_Z_UNORM16,
                                              driDrawPriv);
      _mesa_attach_and_own_rb(&vfb->base, BUFFER_DEPTH,
                              &vfb->depth_rb->base.Base);
   }

   _swrast_add_soft_renderbuffers(&vfb->base,
                                  GL_FALSE, /* color */
                                  GL_FALSE, /* depth */
                                  mesaVis->stencilBits > 0 &&
                                  mesaVis->depthBits != 24,
                                  mesaVis->accumRedBits > 0,
                                  GL_FALSE /* alpha */);

   driDrawPriv->driverPrivate = vfb;
   return GL_TRUE;
}


static void
viaDestroyBuffer(__DRIdrawable *driDrawPriv)
{
   _mesa_reference_framebuffer((struct gl_framebuffer **)(&(driDrawPriv->driverPrivate)), NULL);
}


/**
 * Fetch the color buffers from the window system and allocate the depth
 * buffer matching the drawable size.
 */
void
via_update_renderbuffers(__DRIcontext *context, __DRIdrawable *drawable)
{
   __DRIscreen *screen = context->driScreenPriv;
   struct via_context *vmesa = (struct via_context *) context->driverPrivate;
   viaScreenPrivate *viaScreen = vmesa->viaScreen;
   struct via_framebuffer *vfb = drawable->driverPrivate;
   struct via_renderbuffer *drb = vfb->depth_rb;
   unsigned int attachments[2 * 2];
   __DRIbuffer *buffers;
   int i = 0, count;

   /* Set this up front, so that in case our buffers get invalidated
    * while we're getting new buffers, we don't clobber the stamp and
    * thus ignore the invalidate.
    */
   drawable->lastStamp = drawable->dri2.stamp;

   if (!screen->dri2.loader || screen->dri2.loader->base.version < 3 ||
       !screen->dri2.loader->getBuffersWithFormat)
      return;

   /* The server fills a fake front from the real front, pending front
    * rendering has to reach the real front first
    */
   if (vmesa->front_buffer_dirty)
      vmesa->glCtx.Driver.Flush(&vmesa->glCtx, 0);

   VIA_FLUSH_DMA(vmesa);

   if (vfb->color_rb[0] &&
       (_mesa_is_front_buffer_drawing(&vfb->base) ||
        _mesa_is_front_buffer_reading(&vfb->base) || !vfb->color_rb[1])) {
      attachments[i++] = __DRI_BUFFER_FRONT_LEFT;
      attachments[i++] = vfb->color_rb[0]->cpp * 8;
   }

   if (vfb->color_rb[1]) {
      attachments[i++] = __DRI_BUFFER_BACK_LEFT;
      attachments[i++] = vfb->color_rb[1]->cpp * 8;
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
      struct via_renderbuffer *rb;
      struct via_bo *bo;

      switch (buffers[i].attachment) {
      case __DRI_BUFFER_FRONT_LEFT:
      case __DRI_BUFFER_FAKE_FRONT_LEFT:
         rb = vfb->color_rb[0];
         break;
      case __DRI_BUFFER_BACK_LEFT:
         rb = vfb->color_rb[1];
         break;
      default:
         fprintf(stderr, "unichrome: unhandled buffer attachment %d\n",
                 buffers[i].attachment);
         continue;
      }

      if (rb == NULL)
         continue;

      rb->pitch = buffers[i].pitch;
      rb->cpp = buffers[i].cpp;

      if (rb->bo && rb->bo->name == buffers[i].name)
         continue;

      if (VIA_DEBUG & DEBUG_DRI)
         fprintf(stderr, "attaching buffer %d, at %d, cpp %d, pitch %d\n",
                 buffers[i].name, buffers[i].attachment,
                 buffers[i].cpp, buffers[i].pitch);

      bo = via_bo_open_name(&viaScreen->bom, buffers[i].name);
      via_bo_reference(&rb->bo, bo);
      via_bo_unref(bo);
   }

   /* Depth buffer rows are aligned like the DRI1 driver did */
   if (drb && drawable->w > 0 && drawable->h > 0) {
      const unsigned pitch = ALIGN(drawable->w, 16) * drb->cpp + 32;
      const uint64_t size = (uint64_t) pitch * drawable->h;

      if (!drb->bo || drb->pitch != pitch || drb->bo->size < size) {
         struct via_bo *bo = via_bo_create(&viaScreen->bom,
                                           ALIGN(size, 4096),
                                           VIA_GEM_DOMAIN_VRAM);
         via_bo_reference(&drb->bo, bo);
         via_bo_unref(bo);
         drb->pitch = pitch;
      }
   }

   vmesa->emitDirty |= VIA_EMIT_SURFACE;
   driUpdateFramebufferSize(&vmesa->glCtx, drawable);
}

/*
 * Check if drawable has been invalidated by dri2InvalidateDrawable().
 * Update renderbuffers if so. This prevents a client from accessing
 * a backbuffer that has a swap pending but not yet completed.
 */
void
viaPrepareRender(struct via_context *vmesa)
{
   __DRIcontext *driContext = vmesa->driContext;
   __DRIdrawable *drawable;
   __DRIscreen *screen = driContext->driScreenPriv;

   if (!screen->dri2.loader)
      return;

   drawable = driContext->driDrawablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
         via_update_renderbuffers(driContext, drawable);

      viaUpdateDrawBuffer(&vmesa->glCtx);
      driContext->dri2.draw_stamp = drawable->dri2.stamp;
   }

   drawable = driContext->driReadablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
         via_update_renderbuffers(driContext, drawable);
      driContext->dri2.read_stamp = drawable->dri2.stamp;
   }
}


static const struct __DriverAPIRec via_driver_api = {
   .InitScreen      = viaInitScreen,
   .DestroyScreen   = viaDestroyScreen,
   .CreateContext   = viaCreateContext,
   .DestroyContext  = viaDestroyContext,
   .CreateBuffer    = viaCreateBuffer,
   .DestroyBuffer   = viaDestroyBuffer,
   .MakeCurrent     = viaMakeCurrent,
   .UnbindContext   = viaUnbindContext,
};

static const struct __DRIDriverVtableExtensionRec via_vtable = {
   .base = { __DRI_DRIVER_VTABLE, 1 },
   .vtable = &via_driver_api,
};

/* This is the table of extensions that the loader will dlsym() for. */
static const __DRIextension *via_driver_extensions[] = {
    &driCoreExtension.base,
    &driDRI2Extension.base,
    &via_config_options.base,
    &via_vtable.base,
    NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_unichrome(void)
{
   globalDriverAPI = &via_driver_api;

   return via_driver_extensions;
}
