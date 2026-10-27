/* -*- mode: c; c-basic-offset: 3 -*-
 *
 * Copyright 2000 VA Linux Systems Inc., Fremont, California.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * VA LINUX SYSTEMS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF
 * OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/*
 * Original rewrite:
 *	Gareth Hughes <gareth@valinux.com>, 29 Sep - 1 Oct 2000
 *
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "tdfx_context.h"
#include "tdfx_dd.h"
#include "tdfx_render.h"
#include "tdfx_span.h"

#include "main/framebuffer.h"
#include "main/renderbuffer.h"
#include "swrast/s_renderbuffer.h"
#include "util/u_memory.h"
#include "util/driconf.h"

#include "utils.h"

#ifndef TDFX_DEBUG
int TDFX_DEBUG = 0;
#endif

#define DRI_CONF_NO_RAST(def) \
   DRI_CONF_OPT_B(no_rast, def, "Disable 3D acceleration")
#define DRI_CONF_TEXENV_APPROX(def) \
   DRI_CONF_OPT_B(texenv_approx, def, \
                  "Approximate two unit texture environments the units cannot express (decal over modulate)")

#define DRI_CONF_TEXTURE_LOD_BLEND(def) \
   DRI_CONF_OPT_B(texture_lod_blend, def, \
                  "Blend mipmap levels for *_MIPMAP_LINEAR (trilinear with two TMUs, LOD dither otherwise) instead of the nearest level")

#define DRI_CONF_DEPTH_WBUFFER(def) \
   DRI_CONF_OPT_B(depth_wbuffer, def, \
                  "16 bit depth as floating point W (more far precision; depth reads and software rendering see W codes)")

static const driOptionDescription tdfx_driconf[] = {
    DRI_CONF_SECTION_QUALITY
        DRI_CONF_DEPTH_WBUFFER(false)
        DRI_CONF_TEXENV_APPROX(true)
        DRI_CONF_TEXTURE_LOD_BLEND(false)
    DRI_CONF_SECTION_END
    DRI_CONF_SECTION_DEBUG
        DRI_CONF_NO_RAST(false)
    DRI_CONF_SECTION_END
};

static char *
tdfx_driconf_get_xml(const char *driver_name)
{
   return driGetOptionsXml(tdfx_driconf, ARRAY_SIZE(tdfx_driconf));
}

static const __DRIconfigOptionsExtension tdfx_config_options = {
   .base = { __DRI_CONFIG_OPTIONS, 2 },
   .xml = NULL,
   .getXml = tdfx_driconf_get_xml,
};


int
tdfxGetParam( int fd, uint32_t param, uint64_t *value )
{
   struct drm_tdfx_getparam gp;
   int ret;

   memset( &gp, 0, sizeof(gp) );
   gp.param = param;
   ret = drmCommandWriteRead( fd, DRM_TDFX_GETPARAM, &gp, sizeof(gp) );
   if (ret == 0)
      *value = gp.value;
   return ret;
}


/*
 * Banshee and Avenger render 16 bpp only, Napalm also 32 bpp.  Depth
 * buffers match the color depth, stencil is in hardware with 24 bit depth.
 * In 16 bpp the aux buffer holds either depth or 8 bit destination alpha
 * (fbzMode bit 18, spec 8.24), the alpha configs have no depth buffer.
 * The Voodoo2 aux buffer holds depth or alpha in the low byte of its words.
 */
static const __DRIconfig **
tdfxFillInModes( const tdfxScreenPrivate *fxScreen )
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
   static const uint8_t depth16[] = { 0, 16, 16 }, stencil16[] = { 0, 0, 8 };
   static const uint8_t depth32[] = { 0, 24, 24 }, stencil32[] = { 0, 0, 8 };
   uint8_t msaa_samples_array[1] = { 0 };
   const unsigned nformats = fxScreen->chip == TDFX_CHIP_VSA100 ? 3 : 1;
   __DRIconfig **configs = NULL;
   unsigned i;

   for (i = 0; i < nformats; i++) {
      const GLboolean is16 = formats[i] == MESA_FORMAT_B5G6R5_UNORM;
      __DRIconfig **new_configs;

      new_configs = driCreateConfigs(formats[i],
				     is16 ? depth16 : depth32,
				     is16 ? stencil16 : stencil32,
				     is16 ? ARRAY_SIZE(depth16) : ARRAY_SIZE(depth32),
				     back_buffer_modes,
				     ARRAY_SIZE(back_buffer_modes),
				     msaa_samples_array,
				     ARRAY_SIZE(msaa_samples_array),
				     GL_TRUE, GL_FALSE);
      configs = driConcatConfigs(configs, new_configs);
   }

   if (fxScreen->chip != TDFX_CHIP_VSA100) {
      static const uint8_t none[] = { 0 };
      __DRIconfig **alpha_configs;

      alpha_configs = driCreateConfigs(MESA_FORMAT_B5G6R5_UNORM, none, none,
				       1, back_buffer_modes,
				       ARRAY_SIZE(back_buffer_modes),
				       msaa_samples_array,
				       ARRAY_SIZE(msaa_samples_array),
				       GL_TRUE, GL_FALSE);
      for (i = 0; alpha_configs && alpha_configs[i]; i++) {
	 alpha_configs[i]->modes.alphaBits = 8;
	 alpha_configs[i]->modes.rgbBits += 8;
      }
      configs = driConcatConfigs(configs, alpha_configs);
   }

   if (configs == NULL)
      fprintf( stderr, "[%s:%u] Error creating FBConfig!\n",
	       __func__, __LINE__ );

   return (const __DRIconfig **) configs;
}


static void
tdfxDRI2Flush( __DRIdrawable *drawable )
{
   tdfxContextPtr fxMesa;

   if (!drawable->driContextPriv || !drawable->driContextPriv->driverPrivate)
      return;

   fxMesa = (tdfxContextPtr) drawable->driContextPriv->driverPrivate;
   tdfxFlushFrame( fxMesa );
   fxMesa->glCtx.Driver.Flush( &fxMesa->glCtx, 0 );
}

static const struct __DRI2flushExtensionRec tdfxFlushExtension = {
   .base = { __DRI2_FLUSH, 3 },

   .flush               = tdfxDRI2Flush,
   .invalidate          = dri2InvalidateDrawable,
};


static int
tdfxQueryRendererInteger( __DRIscreen *psp, int param, unsigned int *value )
{
   tdfxScreenPrivate *fxScreen = (tdfxScreenPrivate *) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = 0x121a;
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = fxScreen->device_id;
      return 0;
   case __DRI2_RENDERER_ACCELERATED:
      value[0] = 1;
      return 0;
   case __DRI2_RENDERER_VIDEO_MEMORY:
      value[0] = fxScreen->vram_size >> 20;
      return 0;
   case __DRI2_RENDERER_UNIFIED_MEMORY_ARCHITECTURE:
      value[0] = 0;
      return 0;
   default:
      return driQueryRendererIntegerCommon( psp, param, value );
   }
}

static int
tdfxQueryRendererString( __DRIscreen *psp, int param, const char **value )
{
   tdfxScreenPrivate *fxScreen = (tdfxScreenPrivate *) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = "VA Linux Systems, Inc.";
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = tdfxGetHardwareString( fxScreen );
      return 0;
   default:
      return -1;
   }
}

static const __DRI2rendererQueryExtension tdfxRendererQueryExtension = {
   .base = { __DRI2_RENDERER_QUERY, 1 },

   .queryInteger        = tdfxQueryRendererInteger,
   .queryString         = tdfxQueryRendererString
};


static const __DRIextension *tdfxScreenExtensions[] = {
    &dri2ConfigQueryExtension.base,
    &tdfxFlushExtension.base,
    &tdfxRendererQueryExtension.base,
    &dri2NoErrorExtension.base,
    NULL
};


static void
tdfxDestroyScreen( __DRIscreen *sPriv )
{
   tdfxScreenPrivate *fxScreen = (tdfxScreenPrivate *) sPriv->driverPrivate;

   if ( TDFX_DEBUG & DEBUG_VERBOSE_DRI ) {
      fprintf( stderr, "%s( %p )\n", __func__, (void *)sPriv );
   }

   if (!fxScreen)
      return;

   tdfx_bo_manager_fini( &fxScreen->bom );
   simple_mtx_destroy( &fxScreen->tex_lock );

   /* free all option information */
   driDestroyOptionInfo( &fxScreen->optionCache );

   free( fxScreen );
   sPriv->driverPrivate = NULL;
}


static const __DRIconfig **
tdfxInitScreen( __DRIscreen *sPriv )
{
   tdfxScreenPrivate *fxScreen;
   uint64_t value;

   if ( TDFX_DEBUG & DEBUG_VERBOSE_DRI ) {
      fprintf( stderr, "%s( %p )\n", __func__, (void *)sPriv );
   }

   fxScreen = calloc( 1, sizeof(*fxScreen) );
   if (!fxScreen)
      return NULL;

   fxScreen->driScrnPriv = sPriv;
   sPriv->driverPrivate = fxScreen;

   if (tdfxGetParam( sPriv->fd, TDFX_PARAM_CHIP, &value )) {
      fprintf( stderr, "tdfx: kernel driver without DRI2 support\n" );
      goto fail;
   }
   fxScreen->chip = value;
   if (fxScreen->chip != TDFX_CHIP_BANSHEE &&
       fxScreen->chip != TDFX_CHIP_VOODOO3 &&
       fxScreen->chip != TDFX_CHIP_VSA100 &&
       fxScreen->chip != TDFX_CHIP_VOODOO2) {
      fprintf( stderr, "tdfx: unrecognized chip %u\n", fxScreen->chip );
      goto fail;
   }

   if (tdfxGetParam( sPriv->fd, TDFX_PARAM_VRAM_SIZE, &fxScreen->vram_size ) ||
       tdfxGetParam( sPriv->fd, TDFX_PARAM_NUM_TMUS, &value ))
      goto fail;
   fxScreen->num_tmus = value;

   if (tdfxGetParam( sPriv->fd, TDFX_PARAM_VRAM_AVAIL, &fxScreen->vram_avail ) ||
       !fxScreen->vram_avail)
      fxScreen->vram_avail = fxScreen->vram_size;

   if (tdfxGetParam( sPriv->fd, TDFX_PARAM_DEVICE_ID, &value ) == 0)
      fxScreen->device_id = value;

   /* The Voodoo2 engine only uses texture memory buffers */
   fxScreen->buf_domain = TDFX_GEM_DOMAIN_VRAM;
   if (fxScreen->chip == TDFX_CHIP_VOODOO2) {
      if (tdfxGetParam( sPriv->fd, TDFX_PARAM_TMU0_SIZE, &fxScreen->tmu_size[0] ) ||
	  tdfxGetParam( sPriv->fd, TDFX_PARAM_TMU1_SIZE, &fxScreen->tmu_size[1] ))
	 goto fail;
      if (!fxScreen->tmu_size[1])
	 fxScreen->num_tmus = 1;
      fxScreen->buf_domain = TDFX_GEM_DOMAIN_TMU0;
   }
   simple_mtx_init( &fxScreen->tex_lock, mtx_plain );
   list_inithead( &fxScreen->tex_lru[0] );
   list_inithead( &fxScreen->tex_lru[1] );

   /* DRM 2.1 places them away from the color buffers */
   fxScreen->aux_domain = TDFX_GEM_DOMAIN_VRAM;
   {
      drmVersionPtr version = drmGetVersion( sPriv->fd );

      if (version && version->version_minor >= 1)
	 fxScreen->aux_domain |= TDFX_GEM_TOPDOWN;
      if (version && version->version_minor >= 2)
	 fxScreen->partial_texload = GL_TRUE;
      drmFreeVersion( version );
   }
   if (tdfxGetParam( sPriv->fd, TDFX_PARAM_APERTURE_SWIZZLE, &value ) == 0)
      fxScreen->swizzle = value;
   fxScreen->num_chips = 1;
   if (tdfxGetParam( sPriv->fd, TDFX_PARAM_NUM_CHIPS, &value ) == 0)
      fxScreen->num_chips = value;
   if (tdfxGetParam( sPriv->fd, TDFX_PARAM_MAX_SUBMIT, &value ))
      goto fail;
   fxScreen->max_submit = value;

   if (!tdfx_bo_manager_init( &fxScreen->bom, sPriv->fd ))
      goto fail;

   /* parse information in __driConfigOptions */
   driParseOptionInfo( &fxScreen->optionCache, tdfx_driconf,
		       ARRAY_SIZE(tdfx_driconf) );

   sPriv->extensions = tdfxScreenExtensions;
   sPriv->max_gl_compat_version = 13;

   return tdfxFillInModes( fxScreen );

fail:
   free( fxScreen );
   sPriv->driverPrivate = NULL;
   return NULL;
}


/* The alpha planes are no attachment, the framebuffer owns them */
static void
tdfxDeleteFramebuffer( struct gl_framebuffer *fb )
{
   struct tdfx_framebuffer *tfb = (struct tdfx_framebuffer *) fb;

   if (tfb->alpha_rb) {
      struct gl_renderbuffer *rb = &tfb->alpha_rb->base.Base;

      _mesa_reference_renderbuffer( &rb, NULL );
   }
   _mesa_destroy_framebuffer( fb );
}

/**
 * Create the Mesa framebuffer and renderbuffers for a given window/drawable.
 */
static GLboolean
tdfxCreateBuffer( __DRIscreen *driScrnPriv,
                  __DRIdrawable *driDrawPriv,
                  const struct gl_config *mesaVis,
                  GLboolean isPixmap )
{
   const GLboolean swStencil = mesaVis->stencilBits > 0 &&
			       mesaVis->depthBits != 24;
   struct tdfx_framebuffer *tfb;
   mesa_format rgbFormat;

   if (isPixmap)
      return GL_FALSE; /* not implemented */

   tfb = CALLOC_STRUCT( tdfx_framebuffer );
   if (!tfb)
      return GL_FALSE;

   _mesa_initialize_window_framebuffer( &tfb->base, mesaVis );

   /* 565 with alpha planes is mapped as 8888, see tdfxMapRenderbuffer */
   if (mesaVis->redBits == 5 && mesaVis->alphaBits)
      rgbFormat = MESA_FORMAT_B8G8R8A8_UNORM;
   else if (mesaVis->redBits == 5)
      rgbFormat = MESA_FORMAT_B5G6R5_UNORM;
   else if (mesaVis->alphaBits == 0)
      rgbFormat = MESA_FORMAT_B8G8R8X8_UNORM;
   else
      rgbFormat = MESA_FORMAT_B8G8R8A8_UNORM;

   tfb->color_rb[0] = tdfx_create_renderbuffer( rgbFormat, driDrawPriv );
   _mesa_attach_and_own_rb( &tfb->base, BUFFER_FRONT_LEFT,
			    &tfb->color_rb[0]->base.Base );

   if (mesaVis->doubleBufferMode) {
      tfb->color_rb[1] = tdfx_create_renderbuffer( rgbFormat, driDrawPriv );
      _mesa_attach_and_own_rb( &tfb->base, BUFFER_BACK_LEFT,
			       &tfb->color_rb[1]->base.Base );
   }

   if (mesaVis->redBits == 5 && mesaVis->alphaBits) {
      tfb->alpha_rb = tdfx_create_renderbuffer( MESA_FORMAT_A_UNORM8,
						driDrawPriv );
      tfb->base.Delete = tdfxDeleteFramebuffer;
      tfb->color_rb[0]->alpha_rb = tfb->alpha_rb;
      if (tfb->color_rb[1])
	 tfb->color_rb[1]->alpha_rb = tfb->alpha_rb;
   }

   /* The aux buffer is allocated by the driver with the color pitch */
   if (mesaVis->depthBits == 24 && mesaVis->stencilBits == 8) {
      tfb->depth_rb = tdfx_create_renderbuffer( MESA_FORMAT_Z24_UNORM_S8_UINT,
						driDrawPriv );
      _mesa_attach_and_own_rb( &tfb->base, BUFFER_DEPTH,
			       &tfb->depth_rb->base.Base );
      _mesa_attach_and_reference_rb( &tfb->base, BUFFER_STENCIL,
				     &tfb->depth_rb->base.Base );
   } else if (mesaVis->depthBits == 24) {
      tfb->depth_rb = tdfx_create_renderbuffer( MESA_FORMAT_Z24_UNORM_X8_UINT,
						driDrawPriv );
      _mesa_attach_and_own_rb( &tfb->base, BUFFER_DEPTH,
			       &tfb->depth_rb->base.Base );
   } else if (mesaVis->depthBits == 16) {
      tfb->depth_rb = tdfx_create_renderbuffer( MESA_FORMAT_Z_UNORM16,
						driDrawPriv );
      _mesa_attach_and_own_rb( &tfb->base, BUFFER_DEPTH,
			       &tfb->depth_rb->base.Base );
   }

   _swrast_add_soft_renderbuffers( &tfb->base,
				   GL_FALSE, /* color */
				   GL_FALSE, /* depth */
				   swStencil,
				   mesaVis->accumRedBits > 0,
				   GL_FALSE /* alpha */ );

   driDrawPriv->driverPrivate = tfb;
   return GL_TRUE;
}


static void
tdfxDestroyBuffer( __DRIdrawable *driDrawPriv )
{
   _mesa_reference_framebuffer((struct gl_framebuffer **)(&(driDrawPriv->driverPrivate)), NULL);
}


static const struct __DriverAPIRec tdfx_driver_api = {
   .InitScreen      = tdfxInitScreen,
   .DestroyScreen   = tdfxDestroyScreen,
   .CreateContext   = tdfxCreateContext,
   .DestroyContext  = tdfxDestroyContext,
   .CreateBuffer    = tdfxCreateBuffer,
   .DestroyBuffer   = tdfxDestroyBuffer,
   .MakeCurrent     = tdfxMakeCurrent,
   .UnbindContext   = tdfxUnbindContext,
};

static const struct __DRIDriverVtableExtensionRec tdfx_vtable = {
   .base = { __DRI_DRIVER_VTABLE, 1 },
   .vtable = &tdfx_driver_api,
};

/* This is the table of extensions that the loader will dlsym() for. */
static const __DRIextension *tdfx_driver_extensions[] = {
    &driCoreExtension.base,
    &driDRI2Extension.base,
    &tdfx_config_options.base,
    &tdfx_vtable.base,
    NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_tdfx(void)
{
   globalDriverAPI = &tdfx_driver_api;

   return tdfx_driver_extensions;
}
