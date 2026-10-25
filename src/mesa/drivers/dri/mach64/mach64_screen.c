/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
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
 * GARETH HUGHES BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *	Leif Delgass <ldelgass@retinalburn.net>
 *	José Fonseca <j_r_fonseca@yahoo.co.uk>
 */

#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "mach64_context.h"
#include "mach64_ioctl.h"
#include "mach64_span.h"

#include "main/context.h"
#include "main/framebuffer.h"
#include "main/renderbuffer.h"
#include "swrast/s_renderbuffer.h"
#include "util/u_memory.h"
#include "util/driconf.h"

#include "utils.h"

#include "GL/internal/dri_interface.h"

/* Mach64 configuration
 */
static const driOptionDescription mach64_driconf[] = {
    DRI_CONF_SECTION_DEBUG
        DRI_CONF_OPT_B(no_rast, false, "Disable 3D acceleration")
    DRI_CONF_SECTION_END
};

static char *
mach64_driconf_get_xml( const char *driver_name )
{
   return driGetOptionsXml( mach64_driconf, ARRAY_SIZE(mach64_driconf) );
}

static const __DRIconfigOptionsExtension mach64_config_options = {
   .base = { __DRI_CONFIG_OPTIONS, 2 },
   .xml = NULL,
   .getXml = mach64_driconf_get_xml,
};


static int
mach64GetParam( int fd, uint32_t param, uint64_t *value )
{
   struct drm_mach64_getparam gp;
   int ret;

   memset( &gp, 0, sizeof(gp) );
   gp.param = param;
   ret = drmCommandWriteRead( fd, DRM_MACH64_GETPARAM, &gp, sizeof(gp) );
   if (ret == 0)
      *value = gp.value;
   return ret;
}


static const __DRIconfig **
mach64FillInModes( void )
{
   static const mesa_format formats[2] = {
      MESA_FORMAT_B5G6R5_UNORM,
      MESA_FORMAT_B8G8R8A8_UNORM
   };
   /* GLX_SWAP_COPY_OML is not supported, the window system may flip. */
   static const GLenum back_buffer_modes[] = {
      __DRI_ATTRIB_SWAP_NONE, __DRI_ATTRIB_SWAP_UNDEFINED
   };
   /* The depth buffer is always 16 bit, stencil is done in software */
   static const uint8_t depth_bits[] = { 0, 16, 16 };
   static const uint8_t stencil_bits[] = { 0, 0, 8 };
   uint8_t msaa_samples_array[1] = { 0 };
   __DRIconfig **configs = NULL;
   unsigned i;

   for (i = 0; i < ARRAY_SIZE(formats); i++) {
      __DRIconfig **new_configs;

      new_configs = driCreateConfigs(formats[i],
				     depth_bits, stencil_bits,
				     ARRAY_SIZE(depth_bits),
				     back_buffer_modes,
				     ARRAY_SIZE(back_buffer_modes),
				     msaa_samples_array,
				     ARRAY_SIZE(msaa_samples_array),
				     GL_TRUE, GL_FALSE);
      configs = driConcatConfigs(configs, new_configs);
   }

   if (configs == NULL)
      fprintf( stderr, "[%s:%u] Error creating FBConfig!\n",
	       __func__, __LINE__ );

   return (const __DRIconfig **) configs;
}


static void
mach64DRI2Flush( __DRIdrawable *drawable )
{
   mach64ContextPtr mmesa;

   if (!drawable->driContextPriv || !drawable->driContextPriv->driverPrivate)
      return;

   mmesa = (mach64ContextPtr) drawable->driContextPriv->driverPrivate;
   mach64FlushFrame( mmesa );
   mmesa->glCtx.Driver.Flush( &mmesa->glCtx, 0 );
}

static const struct __DRI2flushExtensionRec mach64FlushExtension = {
   .base = { __DRI2_FLUSH, 3 },

   .flush               = mach64DRI2Flush,
   .invalidate          = dri2InvalidateDrawable,
};


static int
mach64QueryRendererInteger( __DRIscreen *psp, int param, unsigned int *value )
{
   mach64ScreenPtr screen = (mach64ScreenPtr) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = 0x1002;
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = screen->chipset;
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
      return driQueryRendererIntegerCommon( psp, param, value );
   }
}

static int
mach64QueryRendererString( __DRIscreen *psp, int param, const char **value )
{
   mach64ScreenPtr screen = (mach64ScreenPtr) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = "Gareth Hughes";
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = mach64GetRendererString( screen );
      return 0;
   default:
      return -1;
   }
}

static const __DRI2rendererQueryExtension mach64RendererQueryExtension = {
   .base = { __DRI2_RENDERER_QUERY, 1 },

   .queryInteger        = mach64QueryRendererInteger,
   .queryString         = mach64QueryRendererString
};


static const __DRIextension *mach64ScreenExtensions[] = {
    &dri2ConfigQueryExtension.base,
    &mach64FlushExtension.base,
    &mach64RendererQueryExtension.base,
    &dri2NoErrorExtension.base,
    NULL
};


/* Destroy the device specific screen private data struct.
 */
static void
mach64DestroyScreen( __DRIscreen *driScreen )
{
   mach64ScreenPtr mach64Screen = (mach64ScreenPtr) driScreen->driverPrivate;

   if ( !mach64Screen )
      return;

   if ( MACH64_DEBUG & DEBUG_VERBOSE_DRI )
      fprintf( stderr, "%s\n", __func__ );

   mach64_bo_manager_fini( &mach64Screen->bom );
   driDestroyOptionInfo( &mach64Screen->optionCache );

   free( mach64Screen );
   driScreen->driverPrivate = NULL;
}


/**
 * This is the driver specific part of the createNewScreen entry point.
 *
 * \return the struct gl_config supported by this driver
 */
static const __DRIconfig **
mach64InitScreen( __DRIscreen *driScreen )
{
   mach64ScreenPtr mach64Screen;
   uint64_t value;

   mach64Screen = calloc( 1, sizeof(*mach64Screen) );
   if ( !mach64Screen )
      return NULL;

   mach64Screen->driScreen = driScreen;
   driScreen->driverPrivate = mach64Screen;

   if ( mach64GetParam( driScreen->fd, MACH64_PARAM_CHIP_ID, &value ) ) {
      fprintf( stderr, "mach64: kernel driver without DRI2 support\n" );
      goto fail;
   }
   mach64Screen->chipset = value;

   if ( mach64GetParam( driScreen->fd, MACH64_PARAM_VRAM_SIZE,
			&mach64Screen->vram_size ) ||
	mach64GetParam( driScreen->fd, MACH64_PARAM_VERTEX_MAX, &value ) )
      goto fail;
   mach64Screen->vertex_max = value & ~3;

   if ( mach64GetParam( driScreen->fd, MACH64_PARAM_VRAM_AVAIL,
			&mach64Screen->vram_avail ) ||
	!mach64Screen->vram_avail )
      mach64Screen->vram_avail = mach64Screen->vram_size;

   if ( mach64GetParam( driScreen->fd, MACH64_PARAM_AGP_SIZE, &value ) == 0 )
      mach64Screen->agp_size = value;

   if ( mach64GetParam( driScreen->fd, MACH64_PARAM_APERTURE_SWAP, &value ) == 0 )
      mach64Screen->aperture_swap = value;

   if ( mach64GetParam( driScreen->fd, MACH64_PARAM_TEX_LEVELS, &value ) == 0 )
      mach64Screen->tex_levels = MIN2( value, MACH64_TEX_MAX_LEVELS );

   if ( !mach64_bo_manager_init( &mach64Screen->bom, driScreen->fd ) )
      goto fail;

   driParseOptionInfo( &mach64Screen->optionCache, mach64_driconf,
		       ARRAY_SIZE(mach64_driconf) );

   driScreen->extensions = mach64ScreenExtensions;
   driScreen->max_gl_compat_version = 13;

   return mach64FillInModes();

fail:
   free( mach64Screen );
   driScreen->driverPrivate = NULL;
   return NULL;
}


/* Create the Mesa framebuffer and renderbuffers for a given drawable.
 */
static GLboolean
mach64CreateBuffer( __DRIscreen *driScrnPriv,
		    __DRIdrawable *driDrawPriv,
		    const struct gl_config *mesaVis,
		    GLboolean isPixmap )
{
   struct mach64_framebuffer *mfb;
   mesa_format rgbFormat;

   if (isPixmap)
      return GL_FALSE; /* not implemented */

   mfb = CALLOC_STRUCT( mach64_framebuffer );
   if (!mfb)
      return GL_FALSE;

   _mesa_initialize_window_framebuffer( &mfb->base, mesaVis );

   rgbFormat = (mesaVis->redBits == 5) ? MESA_FORMAT_B5G6R5_UNORM
				       : MESA_FORMAT_B8G8R8A8_UNORM;

   mfb->color_rb[0] = mach64_create_renderbuffer( rgbFormat, driDrawPriv );
   _mesa_attach_and_own_rb( &mfb->base, BUFFER_FRONT_LEFT,
			    &mfb->color_rb[0]->base.Base );

   if (mesaVis->doubleBufferMode) {
      mfb->color_rb[1] = mach64_create_renderbuffer( rgbFormat, driDrawPriv );
      _mesa_attach_and_own_rb( &mfb->base, BUFFER_BACK_LEFT,
			       &mfb->color_rb[1]->base.Base );
   }

   /* The 16-bit depth buffer is allocated by the driver */
   if (mesaVis->depthBits == 16) {
      mfb->depth_rb = mach64_create_renderbuffer( MESA_FORMAT_Z_UNORM16,
						  driDrawPriv );
      _mesa_attach_and_own_rb( &mfb->base, BUFFER_DEPTH,
			       &mfb->depth_rb->base.Base );
   }

   _swrast_add_soft_renderbuffers( &mfb->base,
				   GL_FALSE, /* color */
				   GL_FALSE, /* depth */
				   mesaVis->stencilBits > 0,
				   mesaVis->accumRedBits > 0,
				   GL_FALSE /* alpha */ );

   driDrawPriv->driverPrivate = mfb;
   return GL_TRUE;
}


static void
mach64DestroyBuffer( __DRIdrawable *driDrawPriv )
{
   _mesa_reference_framebuffer((struct gl_framebuffer **)(&(driDrawPriv->driverPrivate)), NULL);
}


static const struct __DriverAPIRec mach64_driver_api = {
   .InitScreen      = mach64InitScreen,
   .DestroyScreen   = mach64DestroyScreen,
   .CreateContext   = mach64CreateContext,
   .DestroyContext  = mach64DestroyContext,
   .CreateBuffer    = mach64CreateBuffer,
   .DestroyBuffer   = mach64DestroyBuffer,
   .MakeCurrent     = mach64MakeCurrent,
   .UnbindContext   = mach64UnbindContext,
};

static const struct __DRIDriverVtableExtensionRec mach64_vtable = {
   .base = { __DRI_DRIVER_VTABLE, 1 },
   .vtable = &mach64_driver_api,
};

/* This is the table of extensions that the loader will dlsym() for. */
static const __DRIextension *mach64_driver_extensions[] = {
    &driCoreExtension.base,
    &driDRI2Extension.base,
    &mach64_config_options.base,
    &mach64_vtable.base,
    NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_mach64(void)
{
   globalDriverAPI = &mach64_driver_api;

   return mach64_driver_extensions;
}
