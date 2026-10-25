/**************************************************************************

Copyright 1999, 2000 ATI Technologies Inc. and Precision Insight, Inc.,
                                               Cedar Park, Texas.
Copyright 2026 René Rebe <rene@exactco.de>
All Rights Reserved.

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
on the rights to use, copy, modify, merge, publish, distribute, sub
license, and/or sell copies of the Software, and to permit persons to whom
the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice (including the next
paragraph) shall be included in all copies or substantial portions of the
Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
ATI, PRECISION INSIGHT AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Gareth Hughes <gareth@valinux.com>
 *   Kevin E. Martin <martin@valinux.com>
 *
 */

#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "r128_context.h"
#include "r128_ioctl.h"
#include "r128_span.h"

#include "main/context.h"
#include "main/framebuffer.h"
#include "main/renderbuffer.h"
#include "swrast/s_renderbuffer.h"
#include "util/u_memory.h"
#include "util/driconf.h"

#include "utils.h"

#include "GL/internal/dri_interface.h"

/* R128 configuration
 */
static const driOptionDescription r128_driconf[] = {
    DRI_CONF_SECTION_QUALITY
        DRI_CONF_TEXTURE_DEPTH(DRI_CONF_TEXTURE_DEPTH_FB)
    DRI_CONF_SECTION_END
    DRI_CONF_SECTION_PERFORMANCE
        DRI_CONF_OPT_B(depth_tiling, false,
                       "Tiled depth buffers, read and written by the CPU through blits")
    DRI_CONF_SECTION_END
    DRI_CONF_SECTION_DEBUG
        DRI_CONF_OPT_B(no_rast, false, "Disable 3D acceleration")
    DRI_CONF_SECTION_END
};

static char *
r128_driconf_get_xml( const char *driver_name )
{
   return driGetOptionsXml( r128_driconf, ARRAY_SIZE(r128_driconf) );
}

static const __DRIconfigOptionsExtension r128_config_options = {
   .base = { __DRI_CONFIG_OPTIONS, 2 },
   .xml = NULL,
   .getXml = r128_driconf_get_xml,
};


static int
r128GetParam( int fd, uint32_t param, uint64_t *value )
{
   struct drm_r128_getparam gp;
   int ret;

   memset( &gp, 0, sizeof(gp) );
   gp.param = param;
   ret = drmCommandWriteRead( fd, DRM_R128_GETPARAM, &gp, sizeof(gp) );
   if (ret == 0)
      *value = gp.value;
   return ret;
}


static const __DRIconfig **
r128FillInModes( void )
{
   /* GLX_SWAP_COPY_OML is not supported, the window system may flip. */
   static const GLenum back_buffer_modes[] = {
      __DRI_ATTRIB_SWAP_NONE, __DRI_ATTRIB_SWAP_UNDEFINED
   };
   /* Stencil is in hardware with the 24-bit depth buffer only, like the
    * DRI1 driver offered 16-bit depth at 16 bpp and 24/8 at 32 bpp; 32-bit
    * depth without stencil at 32 bpp
    */
   static const uint8_t depth_16[] = { 0, 16, 16 };
   static const uint8_t stencil_16[] = { 0, 0, 8 };
   static const uint8_t depth_32[] = { 0, 16, 24, 16, 32 };
   static const uint8_t stencil_32[] = { 0, 0, 8, 8, 0 };
   uint8_t msaa_samples_array[1] = { 0 };
   __DRIconfig **configs, **new_configs;

   configs = driCreateConfigs(MESA_FORMAT_B5G6R5_UNORM,
			      depth_16, stencil_16, ARRAY_SIZE(depth_16),
			      back_buffer_modes, ARRAY_SIZE(back_buffer_modes),
			      msaa_samples_array, ARRAY_SIZE(msaa_samples_array),
			      GL_TRUE, GL_FALSE);
   new_configs = driCreateConfigs(MESA_FORMAT_B8G8R8A8_UNORM,
				  depth_32, stencil_32, ARRAY_SIZE(depth_32),
				  back_buffer_modes,
				  ARRAY_SIZE(back_buffer_modes),
				  msaa_samples_array,
				  ARRAY_SIZE(msaa_samples_array),
				  GL_TRUE, GL_FALSE);
   configs = driConcatConfigs(configs, new_configs);

   if (configs == NULL)
      fprintf( stderr, "[%s:%u] Error creating FBConfig!\n",
	       __func__, __LINE__ );

   return (const __DRIconfig **) configs;
}


static void
r128DRI2Flush( __DRIdrawable *drawable )
{
   r128ContextPtr rmesa;

   if (!drawable->driContextPriv || !drawable->driContextPriv->driverPrivate)
      return;

   rmesa = (r128ContextPtr) drawable->driContextPriv->driverPrivate;
   r128FlushFrame( rmesa );
   rmesa->glCtx.Driver.Flush( &rmesa->glCtx, 0 );
}

static const struct __DRI2flushExtensionRec r128FlushExtension = {
   .base = { __DRI2_FLUSH, 3 },

   .flush               = r128DRI2Flush,
   .invalidate          = dri2InvalidateDrawable,
};


static int
r128QueryRendererInteger( __DRIscreen *psp, int param, unsigned int *value )
{
   r128ScreenPtr screen = (r128ScreenPtr) psp->driverPrivate;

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
r128QueryRendererString( __DRIscreen *psp, int param, const char **value )
{
   r128ScreenPtr screen = (r128ScreenPtr) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = "VA Linux Systems, Inc.";
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = r128GetRendererString( screen );
      return 0;
   default:
      return -1;
   }
}

static const __DRI2rendererQueryExtension r128RendererQueryExtension = {
   .base = { __DRI2_RENDERER_QUERY, 1 },

   .queryInteger        = r128QueryRendererInteger,
   .queryString         = r128QueryRendererString
};


static const __DRIextension *r128ScreenExtensions[] = {
    &dri2ConfigQueryExtension.base,
    &r128FlushExtension.base,
    &r128RendererQueryExtension.base,
    &dri2NoErrorExtension.base,
    NULL
};


/* Destroy the device specific screen private data struct.
 */
static void
r128DestroyScreen( __DRIscreen *sPriv )
{
   r128ScreenPtr r128Screen = (r128ScreenPtr) sPriv->driverPrivate;

   if ( !r128Screen )
      return;

   r128_bo_manager_fini( &r128Screen->bom );
   driDestroyOptionInfo( &r128Screen->optionCache );

   free( r128Screen );
   sPriv->driverPrivate = NULL;
}


/**
 * This is the driver specific part of the createNewScreen entry point.
 *
 * \return the struct gl_config supported by this driver
 */
static const __DRIconfig **
r128InitScreen( __DRIscreen *sPriv )
{
   r128ScreenPtr r128Screen;
   uint64_t value;

   r128Screen = calloc( 1, sizeof(*r128Screen) );
   if ( !r128Screen )
      return NULL;

   r128Screen->driScreen = sPriv;
   sPriv->driverPrivate = r128Screen;

   if ( r128GetParam( sPriv->fd, R128_PARAM_CHIP_ID, &value ) ) {
      fprintf( stderr, "r128: kernel driver without DRI2 support\n" );
      goto fail;
   }
   r128Screen->chipset = value;

   if ( r128GetParam( sPriv->fd, R128_PARAM_FAMILY, &value ) )
      goto fail;
   r128Screen->family = value;

   if ( r128GetParam( sPriv->fd, R128_PARAM_VRAM_SIZE,
		      &r128Screen->vram_size ) ||
	r128GetParam( sPriv->fd, R128_PARAM_VERTEX_MAX, &value ) )
      goto fail;
   r128Screen->vertex_max = value & ~3;

   if ( r128GetParam( sPriv->fd, R128_PARAM_VRAM_AVAIL,
		      &r128Screen->vram_avail ) ||
	!r128Screen->vram_avail )
      r128Screen->vram_avail = r128Screen->vram_size;

   if ( r128GetParam( sPriv->fd, R128_PARAM_GART_SIZE, &value ) == 0 )
      r128Screen->gart_size = value;

   if ( r128GetParam( sPriv->fd, R128_PARAM_APERTURE_SWAP, &value ) == 0 )
      r128Screen->aperture_swap = value;

   if ( r128GetParam( sPriv->fd, R128_PARAM_FOG_TABLE, &value ) == 0 )
      r128Screen->fog_table = value;
   if ( r128GetParam( sPriv->fd, R128_PARAM_IS_AGP, &value ) == 0 )
      r128Screen->is_agp = value;

   if ( r128GetParam( sPriv->fd, R128_PARAM_INDEXED, &value ) == 0 )
      r128Screen->indexed = value;

   if ( r128GetParam( sPriv->fd, R128_PARAM_VERTEX_BO, &value ) == 0 )
      r128Screen->vertex_bo = value;

   if ( r128GetParam( sPriv->fd, R128_PARAM_DEPTH_TILE, &value ) == 0 )
      r128Screen->depth_tile = value;

   if ( !r128_bo_manager_init( &r128Screen->bom, sPriv->fd ) )
      goto fail;

   driParseOptionInfo( &r128Screen->optionCache, r128_driconf,
		       ARRAY_SIZE(r128_driconf) );

   sPriv->extensions = r128ScreenExtensions;
   sPriv->max_gl_compat_version = 13;

   return r128FillInModes();

fail:
   free( r128Screen );
   sPriv->driverPrivate = NULL;
   return NULL;
}


/* Create the Mesa framebuffer and renderbuffers for a given drawable.
 */
static GLboolean
r128CreateBuffer( __DRIscreen *driScrnPriv,
		  __DRIdrawable *driDrawPriv,
		  const struct gl_config *mesaVis,
		  GLboolean isPixmap )
{
   const GLboolean swStencil = mesaVis->stencilBits > 0 &&
			       mesaVis->depthBits != 24;
   struct r128_framebuffer *rfb;
   mesa_format rgbFormat;

   if (isPixmap)
      return GL_FALSE; /* not implemented */

   rfb = CALLOC_STRUCT( r128_framebuffer );
   if (!rfb)
      return GL_FALSE;

   _mesa_initialize_window_framebuffer( &rfb->base, mesaVis );

   rgbFormat = (mesaVis->redBits == 5) ? MESA_FORMAT_B5G6R5_UNORM
				       : MESA_FORMAT_B8G8R8A8_UNORM;

   rfb->color_rb[0] = r128_create_renderbuffer( rgbFormat, driDrawPriv );
   _mesa_attach_and_own_rb( &rfb->base, BUFFER_FRONT_LEFT,
			    &rfb->color_rb[0]->base.Base );

   if (mesaVis->doubleBufferMode) {
      rfb->color_rb[1] = r128_create_renderbuffer( rgbFormat, driDrawPriv );
      _mesa_attach_and_own_rb( &rfb->base, BUFFER_BACK_LEFT,
			       &rfb->color_rb[1]->base.Base );
   }

   /* The depth buffer is allocated by the driver, the 24-bit depth
    * buffer holds the stencil bits in the top byte
    */
   if (mesaVis->depthBits == 24) {
      rfb->depth_rb = r128_create_renderbuffer( MESA_FORMAT_Z24_UNORM_S8_UINT,
						driDrawPriv );
      _mesa_attach_and_own_rb( &rfb->base, BUFFER_DEPTH,
			       &rfb->depth_rb->base.Base );
      if (mesaVis->stencilBits)
	 _mesa_attach_and_reference_rb( &rfb->base, BUFFER_STENCIL,
					&rfb->depth_rb->base.Base );
   } else if (mesaVis->depthBits == 16 || mesaVis->depthBits == 32) {
      rfb->depth_rb = r128_create_renderbuffer( mesaVis->depthBits == 16 ?
						MESA_FORMAT_Z_UNORM16 :
						MESA_FORMAT_Z_UNORM32,
						driDrawPriv );
      _mesa_attach_and_own_rb( &rfb->base, BUFFER_DEPTH,
			       &rfb->depth_rb->base.Base );
   }

   _swrast_add_soft_renderbuffers( &rfb->base,
				   GL_FALSE, /* color */
				   GL_FALSE, /* depth */
				   swStencil,
				   mesaVis->accumRedBits > 0,
				   GL_FALSE /* alpha */ );

   driDrawPriv->driverPrivate = rfb;
   return GL_TRUE;
}


static void
r128DestroyBuffer( __DRIdrawable *driDrawPriv )
{
   _mesa_reference_framebuffer((struct gl_framebuffer **)(&(driDrawPriv->driverPrivate)), NULL);
}


static const struct __DriverAPIRec r128_driver_api = {
   .InitScreen      = r128InitScreen,
   .DestroyScreen   = r128DestroyScreen,
   .CreateContext   = r128CreateContext,
   .DestroyContext  = r128DestroyContext,
   .CreateBuffer    = r128CreateBuffer,
   .DestroyBuffer   = r128DestroyBuffer,
   .MakeCurrent     = r128MakeCurrent,
   .UnbindContext   = r128UnbindContext,
};

static const struct __DRIDriverVtableExtensionRec r128_vtable = {
   .base = { __DRI_DRIVER_VTABLE, 1 },
   .vtable = &r128_driver_api,
};

/* This is the table of extensions that the loader will dlsym() for. */
static const __DRIextension *r128_driver_extensions[] = {
    &driCoreExtension.base,
    &driDRI2Extension.base,
    &r128_config_options.base,
    &r128_vtable.base,
    NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_r128(void)
{
   globalDriverAPI = &r128_driver_api;

   return r128_driver_extensions;
}
