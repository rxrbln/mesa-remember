/**************************************************************************

Copyright 1998-1999 Precision Insight, Inc., Cedar Park, Texas.
Copyright (C) 2026 René Rebe <rene@exactco.de>
All Rights Reserved.

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the
"Software"), to deal in the Software without restriction, including
without limitation the rights to use, copy, modify, merge, publish,
distribute, sub license, and/or sell copies of the Software, and to
permit persons to whom the Software is furnished to do so, subject to
the following conditions:

The above copyright notice and this permission notice (including the
next paragraph) shall be included in all copies or substantial portions
of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.
IN NO EVENT SHALL PRECISION INSIGHT AND/OR ITS SUPPLIERS BE LIABLE FOR
ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Keith Whitwell <keith@tungstengraphics.com>
 *
 */


#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/framebuffer.h"
#include "main/renderbuffer.h"
#include "swrast/s_renderbuffer.h"
#include "util/u_memory.h"
#include "util/driconf.h"

#include "i810context.h"
#include "i810ioctl.h"
#include "i810span.h"

#include "utils.h"

#include "GL/internal/dri_interface.h"

static const driOptionDescription i810_driconf[] = {
    DRI_CONF_SECTION_DEBUG
        DRI_CONF_OPT_B(no_rast, false, "Disable 3D acceleration")
    DRI_CONF_SECTION_END
};

static char *
i810_driconf_get_xml( const char *driver_name )
{
   return driGetOptionsXml( i810_driconf, ARRAY_SIZE(i810_driconf) );
}

static const __DRIconfigOptionsExtension i810_config_options = {
   .base = { __DRI_CONFIG_OPTIONS, 2 },
   .xml = NULL,
   .getXml = i810_driconf_get_xml,
};


static int
i810GetParam( int fd, uint32_t param, uint64_t *value )
{
   struct drm_i810_getparam gp;
   int ret;

   memset( &gp, 0, sizeof(gp) );
   gp.param = param;
   ret = drmCommandWriteRead( fd, DRM_I810_GETPARAM, &gp, sizeof(gp) );
   if (ret == 0)
      *value = gp.value;
   return ret;
}


static const __DRIconfig **
i810FillInModes( void )
{
   /* GLX_SWAP_COPY_OML is not supported, the window system may flip. */
   static const GLenum back_buffer_modes[] = {
      __DRI_ATTRIB_SWAP_NONE, __DRI_ATTRIB_SWAP_UNDEFINED
   };
   /* The hardware renders 16 bpp with a 16 bit depth buffer only, stencil
    * is done in software
    */
   static const uint8_t depth_bits[] = { 0, 16, 16 };
   static const uint8_t stencil_bits[] = { 0, 0, 8 };
   uint8_t msaa_samples_array[1] = { 0 };
   __DRIconfig **configs;

   configs = driCreateConfigs(MESA_FORMAT_B5G6R5_UNORM,
			      depth_bits, stencil_bits,
			      ARRAY_SIZE(depth_bits),
			      back_buffer_modes,
			      ARRAY_SIZE(back_buffer_modes),
			      msaa_samples_array,
			      ARRAY_SIZE(msaa_samples_array),
			      GL_TRUE, GL_FALSE);
   if (configs == NULL)
      fprintf( stderr, "[%s:%u] Error creating FBConfig!\n",
	       __func__, __LINE__ );

   return (const __DRIconfig **) configs;
}


static void
i810DRI2Flush( __DRIdrawable *drawable )
{
   i810ContextPtr imesa;

   if (!drawable->driContextPriv || !drawable->driContextPriv->driverPrivate)
      return;

   imesa = (i810ContextPtr) drawable->driContextPriv->driverPrivate;
   i810FlushFrame( imesa );
   imesa->glCtx.Driver.Flush( &imesa->glCtx, 0 );
}

static const struct __DRI2flushExtensionRec i810FlushExtension = {
   .base = { __DRI2_FLUSH, 3 },

   .flush               = i810DRI2Flush,
   .invalidate          = dri2InvalidateDrawable,
};


const char *
i810GetRendererString( const i810ScreenPrivate *screen )
{
   switch (screen->deviceID) {
   case PCI_CHIP_I810:       return "Intel i810";
   case PCI_CHIP_I810_DC100: return "Intel i810 DC-100";
   case PCI_CHIP_I810_E:     return "Intel i810E";
   case PCI_CHIP_I815:       return "Intel i815";
   default:                  return "Intel i810-class chipset";
   }
}

static int
i810QueryRendererInteger( __DRIscreen *psp, int param, unsigned int *value )
{
   i810ScreenPrivate *screen = (i810ScreenPrivate *) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = 0x8086;
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = screen->deviceID;
      return 0;
   case __DRI2_RENDERER_ACCELERATED:
      value[0] = 1;
      return 0;
   case __DRI2_RENDERER_VIDEO_MEMORY:
      value[0] = screen->tt_size >> 20;
      return 0;
   case __DRI2_RENDERER_UNIFIED_MEMORY_ARCHITECTURE:
      value[0] = 1;
      return 0;
   default:
      return driQueryRendererIntegerCommon( psp, param, value );
   }
}

static int
i810QueryRendererString( __DRIscreen *psp, int param, const char **value )
{
   i810ScreenPrivate *screen = (i810ScreenPrivate *) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = "Keith Whitwell";
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = i810GetRendererString( screen );
      return 0;
   default:
      return -1;
   }
}

static const __DRI2rendererQueryExtension i810RendererQueryExtension = {
   .base = { __DRI2_RENDERER_QUERY, 1 },

   .queryInteger        = i810QueryRendererInteger,
   .queryString         = i810QueryRendererString
};


static const __DRIextension *i810ScreenExtensions[] = {
    &dri2ConfigQueryExtension.base,
    &i810FlushExtension.base,
    &i810RendererQueryExtension.base,
    &dri2NoErrorExtension.base,
    NULL
};


static void
i810DestroyScreen( __DRIscreen *sPriv )
{
   i810ScreenPrivate *i810Screen = (i810ScreenPrivate *) sPriv->driverPrivate;

   if (!i810Screen)
      return;

   i810_bo_manager_fini( &i810Screen->bom );
   driDestroyOptionInfo( &i810Screen->optionCache );

   free( i810Screen );
   sPriv->driverPrivate = NULL;
}


/**
 * This is the driver specific part of the createNewScreen entry point.
 *
 * \return the struct gl_config supported by this driver
 */
static const __DRIconfig **
i810InitScreen( __DRIscreen *sPriv )
{
   i810ScreenPrivate *i810Screen;
   uint64_t value;

   i810Screen = calloc( 1, sizeof(*i810Screen) );
   if (!i810Screen)
      return NULL;

   i810Screen->driScrnPriv = sPriv;
   sPriv->driverPrivate = i810Screen;

   if (i810GetParam( sPriv->fd, I810_PARAM_CHIPSET, &value )) {
      fprintf( stderr, "i810: kernel driver without DRI2 support\n" );
      goto fail;
   }
   i810Screen->deviceID = value;

   if (i810GetParam( sPriv->fd, I810_PARAM_TT_SIZE, &i810Screen->tt_size ) ||
       i810GetParam( sPriv->fd, I810_PARAM_VERTEX_MAX, &value ))
      goto fail;
   i810Screen->vertex_max = value & ~3;
   if (i810Screen->vertex_max < 64 || !i810Screen->tt_size) {
      fprintf( stderr, "i810: unusable kernel limits\n" );
      goto fail;
   }

   if (!i810_bo_manager_init( &i810Screen->bom, sPriv->fd ))
      goto fail;

   driParseOptionInfo( &i810Screen->optionCache, i810_driconf,
		       ARRAY_SIZE(i810_driconf) );

   sPriv->extensions = i810ScreenExtensions;
   sPriv->max_gl_compat_version = 13;

   return i810FillInModes();

fail:
   free( i810Screen );
   sPriv->driverPrivate = NULL;
   return NULL;
}


/* Create the Mesa framebuffer and renderbuffers for a given drawable.
 */
static GLboolean
i810CreateBuffer( __DRIscreen *driScrnPriv,
		  __DRIdrawable *driDrawPriv,
		  const struct gl_config *mesaVis,
		  GLboolean isPixmap )
{
   struct i810_framebuffer *ifb;

   if (isPixmap)
      return GL_FALSE; /* not implemented */

   ifb = CALLOC_STRUCT( i810_framebuffer );
   if (!ifb)
      return GL_FALSE;

   _mesa_initialize_window_framebuffer( &ifb->base, mesaVis );

   ifb->color_rb[0] = i810_create_renderbuffer( MESA_FORMAT_B5G6R5_UNORM,
						driDrawPriv );
   _mesa_attach_and_own_rb( &ifb->base, BUFFER_FRONT_LEFT,
			    &ifb->color_rb[0]->base.Base );

   if (mesaVis->doubleBufferMode) {
      ifb->color_rb[1] = i810_create_renderbuffer( MESA_FORMAT_B5G6R5_UNORM,
						   driDrawPriv );
      _mesa_attach_and_own_rb( &ifb->base, BUFFER_BACK_LEFT,
			       &ifb->color_rb[1]->base.Base );
   }

   /* The 16-bit depth buffer is allocated by the driver */
   if (mesaVis->depthBits == 16) {
      ifb->depth_rb = i810_create_renderbuffer( MESA_FORMAT_Z_UNORM16,
						driDrawPriv );
      _mesa_attach_and_own_rb( &ifb->base, BUFFER_DEPTH,
			       &ifb->depth_rb->base.Base );
   }

   _swrast_add_soft_renderbuffers( &ifb->base,
				   GL_FALSE, /* color */
				   GL_FALSE, /* depth */
				   mesaVis->stencilBits > 0,
				   mesaVis->accumRedBits > 0,
				   GL_FALSE /* alpha */ );

   driDrawPriv->driverPrivate = ifb;
   return GL_TRUE;
}


static void
i810DestroyBuffer( __DRIdrawable *driDrawPriv )
{
   _mesa_reference_framebuffer((struct gl_framebuffer **)(&(driDrawPriv->driverPrivate)), NULL);
}


static const struct __DriverAPIRec i810_driver_api = {
   .InitScreen      = i810InitScreen,
   .DestroyScreen   = i810DestroyScreen,
   .CreateContext   = i810CreateContext,
   .DestroyContext  = i810DestroyContext,
   .CreateBuffer    = i810CreateBuffer,
   .DestroyBuffer   = i810DestroyBuffer,
   .MakeCurrent     = i810MakeCurrent,
   .UnbindContext   = i810UnbindContext,
};

static const struct __DRIDriverVtableExtensionRec i810_vtable = {
   .base = { __DRI_DRIVER_VTABLE, 1 },
   .vtable = &i810_driver_api,
};

/* This is the table of extensions that the loader will dlsym() for. */
static const __DRIextension *i810_driver_extensions[] = {
    &driCoreExtension.base,
    &driDRI2Extension.base,
    &i810_config_options.base,
    &i810_vtable.base,
    NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_i810(void)
{
   globalDriverAPI = &i810_driver_api;

   return i810_driver_extensions;
}
