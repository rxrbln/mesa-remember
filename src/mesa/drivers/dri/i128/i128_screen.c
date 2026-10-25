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

#include "i128_context.h"
#include "i128_ioctl.h"
#include "i128_span.h"

#include "main/context.h"
#include "main/framebuffer.h"
#include "main/renderbuffer.h"
#include "swrast/s_renderbuffer.h"
#include "util/u_memory.h"
#include "util/driconf.h"

#include "utils.h"

#include "GL/internal/dri_interface.h"

/* I128 configuration
 */
static const driOptionDescription i128_driconf[] = {
    DRI_CONF_SECTION_DEBUG
        DRI_CONF_OPT_B(no_rast, false, "Disable 3D acceleration")
    DRI_CONF_SECTION_END
};

static char *
i128_driconf_get_xml( const char *driver_name )
{
   return driGetOptionsXml( i128_driconf, ARRAY_SIZE(i128_driconf) );
}

static const __DRIconfigOptionsExtension i128_config_options = {
   .base = { __DRI_CONFIG_OPTIONS, 2 },
   .xml = NULL,
   .getXml = i128_driconf_get_xml,
};


static int
i128GetParam( int fd, uint32_t param, uint64_t *value )
{
   struct drm_i128_getparam gp;
   int ret;

   memset( &gp, 0, sizeof(gp) );
   gp.param = param;
   ret = drmCommandWriteRead( fd, DRM_I128_GETPARAM, &gp, sizeof(gp) );
   if (ret == 0)
      *value = gp.value;
   return ret;
}


static const __DRIconfig **
i128FillInModes( void )
{
   static const mesa_format formats[2] = {
      MESA_FORMAT_B5G6R5_UNORM,
      MESA_FORMAT_B8G8R8A8_UNORM
   };
   /* GLX_SWAP_COPY_OML is not supported, the window system may flip. */
   static const GLenum back_buffer_modes[] = {
      __DRI_ATTRIB_SWAP_NONE, __DRI_ATTRIB_SWAP_UNDEFINED
   };
   /* Depth follows the colour: 16 bit or 24 bit in 32 bit words; stencil
    * is done in software
    */
   static const uint8_t depth_bits[2][3] = { { 0, 16, 16 }, { 0, 24, 24 } };
   static const uint8_t stencil_bits[] = { 0, 0, 8 };
   uint8_t msaa_samples_array[1] = { 0 };
   __DRIconfig **configs = NULL;
   unsigned i;

   for (i = 0; i < ARRAY_SIZE(formats); i++) {
      __DRIconfig **new_configs;

      new_configs = driCreateConfigs(formats[i],
				     depth_bits[i], stencil_bits,
				     ARRAY_SIZE(stencil_bits),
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
i128DRI2Flush( __DRIdrawable *drawable )
{
   i128ContextPtr mmesa;

   if (!drawable->driContextPriv || !drawable->driContextPriv->driverPrivate)
      return;

   mmesa = (i128ContextPtr) drawable->driContextPriv->driverPrivate;
   i128FlushFrame( mmesa );
   mmesa->glCtx.Driver.Flush( &mmesa->glCtx, 0 );
}

static const struct __DRI2flushExtensionRec i128FlushExtension = {
   .base = { __DRI2_FLUSH, 3 },

   .flush               = i128DRI2Flush,
   .invalidate          = dri2InvalidateDrawable,
};


static int
i128QueryRendererInteger( __DRIscreen *psp, int param, unsigned int *value )
{
   i128ScreenPtr screen = (i128ScreenPtr) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = 0x105d;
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
i128QueryRendererString( __DRIscreen *psp, int param, const char **value )
{
   i128ScreenPtr screen = (i128ScreenPtr) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = "Number Nine";
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = i128GetRendererString( screen );
      return 0;
   default:
      return -1;
   }
}

static const __DRI2rendererQueryExtension i128RendererQueryExtension = {
   .base = { __DRI2_RENDERER_QUERY, 1 },

   .queryInteger        = i128QueryRendererInteger,
   .queryString         = i128QueryRendererString
};


static const __DRIextension *i128ScreenExtensions[] = {
    &dri2ConfigQueryExtension.base,
    &i128FlushExtension.base,
    &i128RendererQueryExtension.base,
    &dri2NoErrorExtension.base,
    NULL
};


/* Destroy the device specific screen private data struct.
 */
static void
i128DestroyScreen( __DRIscreen *driScreen )
{
   i128ScreenPtr i128Screen = (i128ScreenPtr) driScreen->driverPrivate;

   if ( !i128Screen )
      return;

   if ( I128_DEBUG & DEBUG_VERBOSE_DRI )
      fprintf( stderr, "%s\n", __func__ );

   i128_bo_manager_fini( &i128Screen->bom );
   driDestroyOptionInfo( &i128Screen->optionCache );

   free( i128Screen );
   driScreen->driverPrivate = NULL;
}


/**
 * This is the driver specific part of the createNewScreen entry point.
 *
 * \return the struct gl_config supported by this driver
 */
static const __DRIconfig **
i128InitScreen( __DRIscreen *driScreen )
{
   i128ScreenPtr i128Screen;
   uint64_t value;

   i128Screen = calloc( 1, sizeof(*i128Screen) );
   if ( !i128Screen )
      return NULL;

   i128Screen->driScreen = driScreen;
   driScreen->driverPrivate = i128Screen;

   if ( i128GetParam( driScreen->fd, I128_PARAM_CHIP_ID, &value ) ) {
      fprintf( stderr, "i128: kernel driver without DRI2 support\n" );
      goto fail;
   }
   i128Screen->chipset = value;

   if ( i128GetParam( driScreen->fd, I128_PARAM_VRAM_SIZE,
			&i128Screen->vram_size ) ||
	i128GetParam( driScreen->fd, I128_PARAM_MAX_SUBMIT, &value ) )
      goto fail;
   i128Screen->max_submit = value;

   if ( i128GetParam( driScreen->fd, I128_PARAM_VRAM_AVAIL,
			&i128Screen->vram_avail ) ||
	!i128Screen->vram_avail )
      i128Screen->vram_avail = i128Screen->vram_size;

   if ( i128GetParam( driScreen->fd, I128_PARAM_APERTURE_SWAP, &value ) == 0 )
      i128Screen->aperture_swap = value;

   if ( !i128_bo_manager_init( &i128Screen->bom, driScreen->fd ) )
      goto fail;

   driParseOptionInfo( &i128Screen->optionCache, i128_driconf,
		       ARRAY_SIZE(i128_driconf) );

   driScreen->extensions = i128ScreenExtensions;
   driScreen->max_gl_compat_version = 13;

   return i128FillInModes();

fail:
   free( i128Screen );
   driScreen->driverPrivate = NULL;
   return NULL;
}


/* Create the Mesa framebuffer and renderbuffers for a given drawable.
 */
static GLboolean
i128CreateBuffer( __DRIscreen *driScrnPriv,
		    __DRIdrawable *driDrawPriv,
		    const struct gl_config *mesaVis,
		    GLboolean isPixmap )
{
   struct i128_framebuffer *mfb;
   mesa_format rgbFormat;

   if (isPixmap)
      return GL_FALSE; /* not implemented */

   mfb = CALLOC_STRUCT( i128_framebuffer );
   if (!mfb)
      return GL_FALSE;

   _mesa_initialize_window_framebuffer( &mfb->base, mesaVis );

   rgbFormat = (mesaVis->redBits == 5) ? MESA_FORMAT_B5G6R5_UNORM
				       : MESA_FORMAT_B8G8R8A8_UNORM;

   mfb->color_rb[0] = i128_create_renderbuffer( rgbFormat, driDrawPriv );
   _mesa_attach_and_own_rb( &mfb->base, BUFFER_FRONT_LEFT,
			    &mfb->color_rb[0]->base.Base );

   if (mesaVis->doubleBufferMode) {
      mfb->color_rb[1] = i128_create_renderbuffer( rgbFormat, driDrawPriv );
      _mesa_attach_and_own_rb( &mfb->base, BUFFER_BACK_LEFT,
			       &mfb->color_rb[1]->base.Base );
   }

   /* The depth buffer is allocated by the driver */
   if (mesaVis->depthBits) {
      mfb->depth_rb = i128_create_renderbuffer( mesaVis->depthBits == 16 ?
						MESA_FORMAT_Z_UNORM16 :
						MESA_FORMAT_Z24_UNORM_X8_UINT,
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
i128DestroyBuffer( __DRIdrawable *driDrawPriv )
{
   _mesa_reference_framebuffer((struct gl_framebuffer **)(&(driDrawPriv->driverPrivate)), NULL);
}


static const struct __DriverAPIRec i128_driver_api = {
   .InitScreen      = i128InitScreen,
   .DestroyScreen   = i128DestroyScreen,
   .CreateContext   = i128CreateContext,
   .DestroyContext  = i128DestroyContext,
   .CreateBuffer    = i128CreateBuffer,
   .DestroyBuffer   = i128DestroyBuffer,
   .MakeCurrent     = i128MakeCurrent,
   .UnbindContext   = i128UnbindContext,
};

static const struct __DRIDriverVtableExtensionRec i128_vtable = {
   .base = { __DRI_DRIVER_VTABLE, 1 },
   .vtable = &i128_driver_api,
};

/* This is the table of extensions that the loader will dlsym() for. */
static const __DRIextension *i128_driver_extensions[] = {
    &driCoreExtension.base,
    &driDRI2Extension.base,
    &i128_config_options.base,
    &i128_vtable.base,
    NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_i128(void)
{
   globalDriverAPI = &i128_driver_api;

   return i128_driver_extensions;
}
