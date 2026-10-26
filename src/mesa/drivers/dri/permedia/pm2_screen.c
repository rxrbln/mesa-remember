/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * on the rights to use, copy, modify, merge, publish, distribute, sub
 * license, and/or sell copies of the Software, and to permit persons to whom
 * the Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

/**
 * \file pm2_screen.c
 * DRI2 screen of the Permedia 2 driver: frame buffer configurations,
 * extensions, window system buffers and context binding.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "main/context.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/renderbuffer.h"
#include "main/state.h"
#include "swrast/s_renderbuffer.h"
#include "util/driconf.h"
#include "util/u_memory.h"

#include "drm-uapi/glint_drm.h"
#include "pm2_context.h"
#include "utils.h"

#include "GL/internal/dri_interface.h"

static const driOptionDescription pm2_driconf[] = {
   DRI_CONF_SECTION_QUALITY
      DRI_CONF_TEXTURE_DEPTH(DRI_CONF_TEXTURE_DEPTH_FB)
      DRI_CONF_OPT_B(texture_subpatch, true,
                     "Store textures of 32x32 texels and more in subpatch layout")
   DRI_CONF_SECTION_END
   DRI_CONF_SECTION_DEBUG
      DRI_CONF_OPT_B(no_rast, false, "Disable 3D acceleration")
   DRI_CONF_SECTION_END
};

static char *
pm2_driconf_get_xml(const char *driver_name)
{
   return driGetOptionsXml(pm2_driconf, ARRAY_SIZE(pm2_driconf));
}

static const __DRIconfigOptionsExtension pm2_config_options = {
   .base = { __DRI_CONFIG_OPTIONS, 2 },
   .xml = NULL,
   .getXml = pm2_driconf_get_xml,
};


int
pm2GetParam(int fd, uint32_t param, uint64_t *value)
{
   struct drm_glint_getparam gp;
   int ret;

   memset(&gp, 0, sizeof(gp));
   gp.param = param;
   ret = drmCommandWriteRead(fd, DRM_GLINT_GETPARAM, &gp, sizeof(gp));
   if (ret == 0)
      *value = gp.value;
   return ret;
}

const char *
pm2GetRendererString(const pm2ScreenRec *screen)
{
   if (screen->pm3)
      return "3Dlabs Permedia 3";
   return (screen->device_id >> 16) == 0x104c ? "TI TVP4020 Permedia 2" :
          (screen->device_id & 0xffff) == 0x0009 ? "3Dlabs Permedia 2v" :
                                                   "3Dlabs Permedia 2";
}


/*
 * Permedia 2: 16 bit depth or 15 bit depth with a 1 bit stencil in the
 * local buffer (PRM p.34-35).  Permedia 3: 16 bit depth or 24 bit depth
 * with 8 bit stencil.  The 32 bpp configurations render with the 8888
 * format.
 * needs hw test: 32 bpp rendering quality (PRM p.127 against App F p.308)
 */
static const __DRIconfig **
pm2FillInModes(GLboolean pm3)
{
   static const mesa_format formats[3] = {
      MESA_FORMAT_B5G6R5_UNORM,
      MESA_FORMAT_B8G8R8X8_UNORM,
      MESA_FORMAT_B8G8R8A8_UNORM,
   };
   static const GLenum back_buffer_modes[] = {
      __DRI_ATTRIB_SWAP_NONE, __DRI_ATTRIB_SWAP_UNDEFINED
   };
   /* 15 bit depth with the stencil bit, shown as 16 bit depth */
   static const uint8_t pm2_depth_bits[] = { 0, 16, 16 };
   static const uint8_t pm2_stencil_bits[] = { 0, 0, 1 };
   static const uint8_t pm3_depth_bits[] = { 0, 16, 24 };
   static const uint8_t pm3_stencil_bits[] = { 0, 0, 8 };
   const uint8_t *depth_bits = pm3 ? pm3_depth_bits : pm2_depth_bits;
   const uint8_t *stencil_bits = pm3 ? pm3_stencil_bits : pm2_stencil_bits;
   uint8_t msaa_samples_array[1] = { 0 };
   __DRIconfig **configs = NULL;
   unsigned i;

   for (i = 0; i < ARRAY_SIZE(formats); i++) {
      __DRIconfig **new_configs;

      new_configs = driCreateConfigs(formats[i], depth_bits, stencil_bits,
                                     ARRAY_SIZE(pm2_depth_bits),
                                     back_buffer_modes,
                                     ARRAY_SIZE(back_buffer_modes),
                                     msaa_samples_array,
                                     ARRAY_SIZE(msaa_samples_array),
                                     GL_TRUE, GL_FALSE);
      configs = driConcatConfigs(configs, new_configs);
   }

   if (configs == NULL)
      fprintf(stderr, "[%s:%u] Error creating FBConfig!\n", __func__, __LINE__);

   return (const __DRIconfig **) configs;
}


static void
pm2DRI2Flush(__DRIdrawable *drawable)
{
   pm2ContextPtr pm2;

   if (!drawable->driContextPriv || !drawable->driContextPriv->driverPrivate)
      return;

   pm2 = (pm2ContextPtr) drawable->driContextPriv->driverPrivate;
   pm2SwFinish(pm2);
   pm2FlushFrame(pm2);
   pm2->glCtx.Driver.Flush(&pm2->glCtx, 0);
}

static const struct __DRI2flushExtensionRec pm2FlushExtension = {
   .base = { __DRI2_FLUSH, 3 },

   .flush = pm2DRI2Flush,
   .invalidate = dri2InvalidateDrawable,
};


static int
pm2QueryRendererInteger(__DRIscreen *psp, int param, unsigned int *value)
{
   pm2ScreenPtr screen = (pm2ScreenPtr) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = screen->device_id >> 16;
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = screen->device_id & 0xffff;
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
pm2QueryRendererString(__DRIscreen *psp, int param, const char **value)
{
   pm2ScreenPtr screen = (pm2ScreenPtr) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = (screen->device_id >> 16) == 0x104c ? "Texas Instruments" :
                                                       "3Dlabs";
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = pm2GetRendererString(screen);
      return 0;
   default:
      return -1;
   }
}

static const __DRI2rendererQueryExtension pm2RendererQueryExtension = {
   .base = { __DRI2_RENDERER_QUERY, 1 },

   .queryInteger = pm2QueryRendererInteger,
   .queryString = pm2QueryRendererString
};


static const __DRIextension *pm2ScreenExtensions[] = {
   &dri2ConfigQueryExtension.base,
   &pm2FlushExtension.base,
   &pm2RendererQueryExtension.base,
   &dri2NoErrorExtension.base,
   NULL
};


static const __DRIconfig **
pm2InitScreen(__DRIscreen *sPriv)
{
   pm2ScreenPtr screen;
   uint64_t value;

   if (pm2GetParam(sPriv->fd, GLINT_PARAM_CHIP, &value) ||
       (value != GLINT_CHIP_PERMEDIA2 && value != GLINT_CHIP_PERMEDIA3)) {
      fprintf(stderr, "permedia: no Permedia 2 or 3 glint kernel driver\n");
      return NULL;
   }

   screen = calloc(1, sizeof(*screen));
   if (!screen)
      return NULL;
   screen->driScreen = sPriv;
   screen->pm3 = value == GLINT_CHIP_PERMEDIA3;

   if (pm2GetParam(sPriv->fd, GLINT_PARAM_VRAM_SIZE, &screen->vram_size) ||
       pm2GetParam(sPriv->fd, GLINT_PARAM_MAX_CMD, &value))
      goto fail;
   screen->max_cmd = value;
   if (pm2GetParam(sPriv->fd, GLINT_PARAM_PM2_SUBPATCH, &value) == 0)
      screen->subpatch = value != 0;
   if (pm2GetParam(sPriv->fd, GLINT_PARAM_DEVICE_ID, &value) == 0)
      screen->device_id = value;

   if (!pm2_bo_manager_init(&screen->bom, sPriv->fd))
      goto fail;

   driParseOptionInfo(&screen->optionCache, pm2_driconf,
                      ARRAY_SIZE(pm2_driconf));

   sPriv->driverPrivate = screen;
   sPriv->extensions = pm2ScreenExtensions;
   sPriv->max_gl_compat_version = 12;

   return pm2FillInModes(screen->pm3);

fail:
   free(screen);
   return NULL;
}

static void
pm2DestroyScreen(__DRIscreen *sPriv)
{
   pm2ScreenPtr screen = (pm2ScreenPtr) sPriv->driverPrivate;

   if (!screen)
      return;

   pm2_bo_manager_fini(&screen->bom);
   driDestroyOptionInfo(&screen->optionCache);
   free(screen);
   sPriv->driverPrivate = NULL;
}


/**
 * Create the Mesa framebuffer and renderbuffers for a drawable.  The depth
 * buffer lives in video memory with the pitch of the color buffers.
 */
static GLboolean
pm2CreateBuffer(__DRIscreen *driScrnPriv, __DRIdrawable *driDrawPriv,
                const struct gl_config *mesaVis, GLboolean isPixmap)
{
   struct pm2_framebuffer *pfb;
   mesa_format rgbFormat;

   if (isPixmap)
      return GL_FALSE; /* not implemented */

   pfb = CALLOC_STRUCT(pm2_framebuffer);
   if (!pfb)
      return GL_FALSE;

   _mesa_initialize_window_framebuffer(&pfb->base, mesaVis);

   if (mesaVis->redBits == 5)
      rgbFormat = MESA_FORMAT_B5G6R5_UNORM;
   else if (mesaVis->alphaBits)
      rgbFormat = MESA_FORMAT_B8G8R8A8_UNORM;
   else
      rgbFormat = MESA_FORMAT_B8G8R8X8_UNORM;

   pfb->color_rb[0] = pm2_create_renderbuffer(rgbFormat, driDrawPriv);
   _mesa_attach_and_own_rb(&pfb->base, BUFFER_FRONT_LEFT,
                           &pfb->color_rb[0]->base.Base);

   if (mesaVis->doubleBufferMode) {
      pfb->color_rb[1] = pm2_create_renderbuffer(rgbFormat, driDrawPriv);
      _mesa_attach_and_own_rb(&pfb->base, BUFFER_BACK_LEFT,
                              &pfb->color_rb[1]->base.Base);
   }

   if (mesaVis->depthBits == 24) {
      /* Permedia 3: one buffer holds both, swrast reads it directly */
      pfb->depth_rb = pm2_create_renderbuffer(MESA_FORMAT_Z24_UNORM_S8_UINT,
                                              driDrawPriv);
      pfb->depth_rb->z24s8 = GL_TRUE;
      _mesa_attach_and_own_rb(&pfb->base, BUFFER_DEPTH,
                              &pfb->depth_rb->base.Base);
      _mesa_attach_and_reference_rb(&pfb->base, BUFFER_STENCIL,
                                    &pfb->depth_rb->base.Base);
   } else if (mesaVis->depthBits) {
      const GLboolean stencil = mesaVis->stencilBits > 0;

      pfb->depth_rb = pm2_create_renderbuffer(MESA_FORMAT_Z_UNORM16,
                                              driDrawPriv);
      _mesa_attach_and_own_rb(&pfb->base, BUFFER_DEPTH,
                              &pfb->depth_rb->base.Base);
      /* separate software views of the depth bits and the stencil bit,
       * the stencil one shares the buffer object of the depth buffer */
      if (stencil) {
         pfb->depth_rb->stencil = GL_TRUE;
         pfb->stencil_rb = pm2_create_renderbuffer(MESA_FORMAT_S_UINT8,
                                                   driDrawPriv);
         pfb->stencil_rb->stencil_view = GL_TRUE;
         pfb->stencil_rb->cpp = 2;
         _mesa_attach_and_own_rb(&pfb->base, BUFFER_STENCIL,
                                 &pfb->stencil_rb->base.Base);
      }
   }

   _swrast_add_soft_renderbuffers(&pfb->base,
                                  GL_FALSE, /* color */
                                  GL_FALSE, /* depth */
                                  GL_FALSE, /* stencil */
                                  mesaVis->accumRedBits > 0,
                                  GL_FALSE /* alpha */);

   driDrawPriv->driverPrivate = pfb;
   return GL_TRUE;
}

static void
pm2DestroyBuffer(__DRIdrawable *driDrawPriv)
{
   _mesa_reference_framebuffer((struct gl_framebuffer **)
                               (&(driDrawPriv->driverPrivate)), NULL);
}


static GLboolean
pm2UnbindContext(__DRIcontext *driContextPriv)
{
   _mesa_make_current(NULL, NULL, NULL);
   return GL_TRUE;
}

static GLboolean
pm2MakeCurrent(__DRIcontext *driContextPriv, __DRIdrawable *driDrawPriv,
               __DRIdrawable *driReadPriv)
{
   GET_CURRENT_CONTEXT(curCtx);
   struct gl_framebuffer *drfb, *readfb;
   pm2ContextPtr pm2;

   pm2 = driContextPriv ? (pm2ContextPtr) driContextPriv->driverPrivate : NULL;

   /* Pending commands to the previous context are flushed first */
   if (curCtx && (pm2ContextPtr) curCtx != pm2)
      _mesa_flush(curCtx);

   if (!pm2) {
      _mesa_make_current(NULL, NULL, NULL);
      return GL_TRUE;
   }

   if (driDrawPriv == NULL && driReadPriv == NULL) {
      drfb = _mesa_get_incomplete_framebuffer();
      readfb = drfb;
   } else {
      drfb = driDrawPriv->driverPrivate;
      readfb = driReadPriv->driverPrivate;
   }

   if (driDrawPriv) {
      pm2_update_renderbuffers(driContextPriv, driDrawPriv);
      driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
   }
   if (driReadPriv && driDrawPriv != driReadPriv) {
      pm2_update_renderbuffers(driContextPriv, driReadPriv);
      driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
   }

   _mesa_make_current(&pm2->glCtx, drfb, readfb);
   /* shared textures may have changed in another context */
   pm2->new_gl_state |= _NEW_TEXTURE | _NEW_BUFFERS;
   _mesa_update_state(&pm2->glCtx);
   pm2UpdateDrawBuffer(&pm2->glCtx);

   return GL_TRUE;
}


static const struct __DriverAPIRec pm2_driver_api = {
   .InitScreen = pm2InitScreen,
   .DestroyScreen = pm2DestroyScreen,
   .CreateContext = pm2CreateContext,
   .DestroyContext = pm2DestroyContext,
   .CreateBuffer = pm2CreateBuffer,
   .DestroyBuffer = pm2DestroyBuffer,
   .MakeCurrent = pm2MakeCurrent,
   .UnbindContext = pm2UnbindContext,
};

static const struct __DRIDriverVtableExtensionRec pm2_vtable = {
   .base = { __DRI_DRIVER_VTABLE, 1 },
   .vtable = &pm2_driver_api,
};

/* This is the table of extensions that the loader will dlsym() for. */
static const __DRIextension *pm2_driver_extensions[] = {
   &driCoreExtension.base,
   &driDRI2Extension.base,
   &pm2_config_options.base,
   &pm2_vtable.base,
   NULL
};

/* One driver for the Permedia 2 and 3, also under the chip names */
PUBLIC const __DRIextension **
__driDriverGetExtensions_permedia(void)
{
   globalDriverAPI = &pm2_driver_api;

   return pm2_driver_extensions;
}

PUBLIC const __DRIextension **
__driDriverGetExtensions_permedia2(void)
{
   return __driDriverGetExtensions_permedia();
}

PUBLIC const __DRIextension **
__driDriverGetExtensions_permedia3(void)
{
   return __driDriverGetExtensions_permedia();
}
