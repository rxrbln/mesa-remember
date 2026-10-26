/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright 2026 René Rebe <rene@exactco.de>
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

#include "verite_context.h"
#include "verite_ioctl.h"
#include "verite_span.h"
#include "verite_swap.h"

#include "main/context.h"
#include "main/framebuffer.h"
#include "main/renderbuffer.h"
#include "swrast/s_renderbuffer.h"
#include "util/u_memory.h"
#include "util/driconf.h"

#include "utils.h"

#include "GL/internal/dri_interface.h"

/* VERITE configuration
 */
static const driOptionDescription verite_driconf[] = {
    DRI_CONF_SECTION_DEBUG
        DRI_CONF_OPT_B(no_rast, false, "Disable 3D acceleration")
    DRI_CONF_SECTION_END
};

static char *
verite_driconf_get_xml( const char *driver_name )
{
   return driGetOptionsXml( verite_driconf, ARRAY_SIZE(verite_driconf) );
}

static const __DRIconfigOptionsExtension verite_config_options = {
   .base = { __DRI_CONFIG_OPTIONS, 2 },
   .xml = NULL,
   .getXml = verite_driconf_get_xml,
};


const char *
veriteGetRendererString( const veriteScreenRec *screen )
{
   static char buffer[128];

   driGetRendererString( buffer, "Verite V2x00", 0 );
   strcat( buffer, " DRI2" );
   return buffer;
}


static int
veriteGetParam( int fd, uint32_t param, uint64_t *value )
{
   struct drm_verite_getparam gp;
   int ret;

   memset( &gp, 0, sizeof(gp) );
   gp.param = param;
   ret = drmCommandWriteRead( fd, DRM_VERITE_GETPARAM, &gp, sizeof(gp) );
   if (ret == 0)
      *value = gp.value;
   return ret;
}


static const __DRIconfig **
veriteFillInModes( void )
{
   static const mesa_format formats[2] = {
      MESA_FORMAT_B5G6R5_UNORM,
      MESA_FORMAT_B8G8R8A8_UNORM
   };
   /* GLX_SWAP_COPY_OML is not supported, the window system may flip. */
   static const GLenum back_buffer_modes[] = {
      __DRI_ATTRIB_SWAP_NONE, __DRI_ATTRIB_SWAP_UNDEFINED
   };
   /* The depth buffer is always 16 bit, there is no stencil hardware */
   static const uint8_t depth_bits[] = { 0, 16 };
   static const uint8_t stencil_bits[] = { 0, 0 };
   uint8_t msaa_samples_array[1] = { 0 };
   __DRIconfig **configs = NULL;
   unsigned i;

   for (i = 0; i < ARRAY_SIZE(formats); i++) {
      __DRIconfig **new_configs;

      new_configs = driCreateConfigs(formats[i],
				     depth_bits, stencil_bits,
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
veriteDRI2Flush( __DRIdrawable *drawable )
{
   veriteContextPtr vmesa;

   if (!drawable->driContextPriv || !drawable->driContextPriv->driverPrivate)
      return;

   vmesa = (veriteContextPtr) drawable->driContextPriv->driverPrivate;
   veriteFlushFrame( vmesa );
   vmesa->glCtx.Driver.Flush( &vmesa->glCtx, 0 );
}

static const struct __DRI2flushExtensionRec veriteFlushExtension = {
   .base = { __DRI2_FLUSH, 3 },

   .flush               = veriteDRI2Flush,
   .invalidate          = dri2InvalidateDrawable,
};


static int
veriteQueryRendererInteger( __DRIscreen *psp, int param, unsigned int *value )
{
   veriteScreenPtr screen = (veriteScreenPtr) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = 0x1163;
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
veriteQueryRendererString( __DRIscreen *psp, int param, const char **value )
{
   veriteScreenPtr screen = (veriteScreenPtr) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = "Rendition";
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = veriteGetRendererString( screen );
      return 0;
   default:
      return -1;
   }
}

static const __DRI2rendererQueryExtension veriteRendererQueryExtension = {
   .base = { __DRI2_RENDERER_QUERY, 1 },

   .queryInteger        = veriteQueryRendererInteger,
   .queryString         = veriteQueryRendererString
};


static const __DRIextension *veriteScreenExtensions[] = {
    &dri2ConfigQueryExtension.base,
    &veriteFlushExtension.base,
    &veriteRendererQueryExtension.base,
    &dri2NoErrorExtension.base,
    NULL
};


/* Destroy the device specific screen private data struct.
 */
static void
veriteDestroyScreen( __DRIscreen *driScreen )
{
   veriteScreenPtr veriteScreen = (veriteScreenPtr) driScreen->driverPrivate;

   if ( !veriteScreen )
      return;

   if ( VERITE_DEBUG & DEBUG_VERBOSE_DRI )
      fprintf( stderr, "%s\n", __func__ );

   verite_bo_manager_fini( &veriteScreen->bom );
   driDestroyOptionInfo( &veriteScreen->optionCache );

   free( veriteScreen );
   driScreen->driverPrivate = NULL;
}


/**
 * This is the driver specific part of the createNewScreen entry point.
 *
 * \return the struct gl_config supported by this driver
 */
static const __DRIconfig **
veriteInitScreen( __DRIscreen *driScreen )
{
   veriteScreenPtr veriteScreen;
   uint64_t value;
   unsigned i;

   veriteScreen = calloc( 1, sizeof(*veriteScreen) );
   if ( !veriteScreen )
      return NULL;

   veriteScreen->driScreen = driScreen;
   driScreen->driverPrivate = veriteScreen;

   if ( veriteGetParam( driScreen->fd, VERITE_PARAM_CHIP_ID, &value ) ) {
      fprintf( stderr, "verite: kernel driver without GETPARAM\n" );
      goto fail;
   }
   veriteScreen->chipset = value;

   if ( veriteGetParam( driScreen->fd, VERITE_PARAM_VRAM_SIZE,
			&veriteScreen->vram_size ) ||
	veriteGetParam( driScreen->fd, VERITE_PARAM_MAX_SUBMIT, &value ) )
      goto fail;
   veriteScreen->max_submit = value;

   if ( veriteGetParam( driScreen->fd, VERITE_PARAM_VRAM_AVAIL,
			&veriteScreen->vram_avail ) ||
	!veriteScreen->vram_avail )
      veriteScreen->vram_avail = veriteScreen->vram_size;

   if ( veriteGetParam( driScreen->fd, VERITE_PARAM_APERTURE_SWAP, &value ) ||
	value > 3 ) {
      fprintf( stderr, "verite: unknown aperture byte order\n" );
      goto fail;
   }
   veriteScreen->aperture_swap = value;

   if ( veriteGetParam( driScreen->fd, VERITE_PARAM_3D, &value ) || !value ) {
      fprintf( stderr, "verite: no triangle engine (V1000)\n" );
      goto fail;
   }

   if ( veriteGetParam( driScreen->fd, VERITE_PARAM_CHIP_REV, &value ) == 0 )
      veriteScreen->revision = value;

   for ( i = 0 ; i < 3 ; i++ ) {
      veriteScreen->perm_upload[i] =
	 verite_perm_upload( 1 << i, veriteScreen->aperture_swap );
      veriteScreen->perm_download[i] =
	 verite_perm_invert( veriteScreen->perm_upload[i] );
   }

   if ( !verite_bo_manager_init( &veriteScreen->bom, driScreen->fd ) )
      goto fail;

   driParseOptionInfo( &veriteScreen->optionCache, verite_driconf,
		       ARRAY_SIZE(verite_driconf) );

   driScreen->extensions = veriteScreenExtensions;
   driScreen->max_gl_compat_version = 13;

   return veriteFillInModes();

fail:
   free( veriteScreen );
   driScreen->driverPrivate = NULL;
   return NULL;
}


/* Create the Mesa framebuffer and renderbuffers for a given drawable.
 */
static GLboolean
veriteCreateBuffer( __DRIscreen *driScrnPriv,
		    __DRIdrawable *driDrawPriv,
		    const struct gl_config *mesaVis,
		    GLboolean isPixmap )
{
   struct verite_framebuffer *mfb;
   mesa_format rgbFormat;

   if (isPixmap)
      return GL_FALSE; /* not implemented */

   mfb = CALLOC_STRUCT( verite_framebuffer );
   if (!mfb)
      return GL_FALSE;

   _mesa_initialize_window_framebuffer( &mfb->base, mesaVis );

   rgbFormat = (mesaVis->redBits == 5) ? MESA_FORMAT_B5G6R5_UNORM
				       : MESA_FORMAT_B8G8R8A8_UNORM;

   mfb->color_rb[0] = verite_create_renderbuffer( rgbFormat, driDrawPriv );
   _mesa_attach_and_own_rb( &mfb->base, BUFFER_FRONT_LEFT,
			    &mfb->color_rb[0]->base.Base );

   if (mesaVis->doubleBufferMode) {
      mfb->color_rb[1] = verite_create_renderbuffer( rgbFormat, driDrawPriv );
      _mesa_attach_and_own_rb( &mfb->base, BUFFER_BACK_LEFT,
			       &mfb->color_rb[1]->base.Base );
   }

   /* The 16 bit depth buffer is allocated by the driver */
   if (mesaVis->depthBits) {
      mfb->depth_rb = verite_create_renderbuffer( MESA_FORMAT_Z_UNORM16,
						  driDrawPriv );
      _mesa_attach_and_own_rb( &mfb->base, BUFFER_DEPTH,
			       &mfb->depth_rb->base.Base );
   }

   _swrast_add_soft_renderbuffers( &mfb->base,
				   GL_FALSE, /* color */
				   GL_FALSE, /* depth */
				   GL_FALSE, /* stencil */
				   mesaVis->accumRedBits > 0,
				   GL_FALSE /* alpha */ );

   driDrawPriv->driverPrivate = mfb;
   return GL_TRUE;
}


static void
veriteDestroyBuffer( __DRIdrawable *driDrawPriv )
{
   _mesa_reference_framebuffer((struct gl_framebuffer **)(&(driDrawPriv->driverPrivate)), NULL);
}


static const struct __DriverAPIRec verite_driver_api = {
   .InitScreen      = veriteInitScreen,
   .DestroyScreen   = veriteDestroyScreen,
   .CreateContext   = veriteCreateContext,
   .DestroyContext  = veriteDestroyContext,
   .CreateBuffer    = veriteCreateBuffer,
   .DestroyBuffer   = veriteDestroyBuffer,
   .MakeCurrent     = veriteMakeCurrent,
   .UnbindContext   = veriteUnbindContext,
};

static const struct __DRIDriverVtableExtensionRec verite_vtable = {
   .base = { __DRI_DRIVER_VTABLE, 1 },
   .vtable = &verite_driver_api,
};

/* This is the table of extensions that the loader will dlsym() for. */
static const __DRIextension *verite_driver_extensions[] = {
    &driCoreExtension.base,
    &driDRI2Extension.base,
    &verite_config_options.base,
    &verite_vtable.base,
    NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_verite(void)
{
   globalDriverAPI = &verite_driver_api;

   return verite_driver_extensions;
}
