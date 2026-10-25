/**************************************************************************

Copyright 2003 Eric Anholt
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
ERIC ANHOLT BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN
AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Eric Anholt <anholt@FreeBSD.org>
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

#include "sis_context.h"
#include "sis_dd.h"
#include "sis_ioctl.h"
#include "sis_span.h"
#include "sis_state.h"

#include "utils.h"

#include "GL/internal/dri_interface.h"

static const driOptionDescription sis_driconf[] = {
   DRI_CONF_SECTION_QUALITY
      DRI_CONF_TEXTURE_DEPTH(DRI_CONF_TEXTURE_DEPTH_FB)
   DRI_CONF_SECTION_END
   DRI_CONF_SECTION_DEBUG
      DRI_CONF_NO_RAST(false)
   DRI_CONF_SECTION_END
};

static char *
sis_driconf_get_xml(const char *driver_name)
{
   return driGetOptionsXml(sis_driconf, ARRAY_SIZE(sis_driconf));
}

static const __DRIconfigOptionsExtension sis_config_options = {
   .base = { __DRI_CONFIG_OPTIONS, 2 },
   .xml = NULL,
   .getXml = sis_driconf_get_xml,
};

static int
sisGetParam( int fd, uint32_t param, uint64_t *value )
{
   struct drm_sis_getparam gp;
   int ret;

   memset( &gp, 0, sizeof(gp) );
   gp.param = param;
   ret = drmCommandWriteRead( fd, DRM_SIS_GETPARAM, &gp, sizeof(gp) );
   if (ret == 0)
      *value = gp.value;
   return ret;
}

/* The 6326 renders RGB565 with 16 bit depth only, its X driver has no
 * 32 bpp mode; destination alpha lives in a separate A8 buffer
 */
static const __DRIconfig **
sisFillInModes( bool is6326 )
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
   /* Depth formats of the DRI1 driver, stencil only interleaved */
   static const uint8_t depth_bits[] = { 0, 16, 24, 32 };
   static const uint8_t stencil_bits[] = { 0, 0, 8, 0 };
   const unsigned nr_formats = is6326 ? 1 : ARRAY_SIZE(formats);
   const unsigned nr_depths = is6326 ? 2 : ARRAY_SIZE(depth_bits);
   uint8_t msaa_samples_array[1] = { 0 };
   __DRIconfig **configs = NULL;
   unsigned i;

   for (i = 0; i < nr_formats; i++) {
      __DRIconfig **new_configs;

      new_configs = driCreateConfigs(formats[i], depth_bits, stencil_bits,
				     nr_depths,
				     back_buffer_modes,
				     ARRAY_SIZE(back_buffer_modes),
				     msaa_samples_array,
				     ARRAY_SIZE(msaa_samples_array),
				     GL_TRUE, GL_FALSE);
      configs = driConcatConfigs(configs, new_configs);
   }

   if (is6326) {
      __DRIconfig **alpha_configs;

      alpha_configs = driCreateConfigs(formats[0], depth_bits, stencil_bits,
				       nr_depths, back_buffer_modes,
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
      fprintf(stderr, "[%s:%u] Error creating FBConfig!\n", __func__, __LINE__);

   return (const __DRIconfig **) configs;
}

static void
sisDRI2Flush( __DRIdrawable *drawable )
{
   sisContextPtr smesa;

   if (!drawable->driContextPriv || !drawable->driContextPriv->driverPrivate)
      return;

   smesa = (sisContextPtr) drawable->driContextPriv->driverPrivate;
   sisFlushFrame( smesa );
   smesa->glCtx.Driver.Flush( &smesa->glCtx, 0 );
}

static const struct __DRI2flushExtensionRec sisFlushExtension = {
   .base = { __DRI2_FLUSH, 3 },

   .flush               = sisDRI2Flush,
   .invalidate          = dri2InvalidateDrawable,
};

static int
sisQueryRendererInteger( __DRIscreen *psp, int param, unsigned int *value )
{
   sisScreenPtr screen = (sisScreenPtr) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = 0x1039;
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = 0xffffffff;
      return 0;
   case __DRI2_RENDERER_ACCELERATED:
      value[0] = 1;
      return 0;
   case __DRI2_RENDERER_VIDEO_MEMORY:
      value[0] = screen->vram_size >> 20;
      return 0;
   case __DRI2_RENDERER_UNIFIED_MEMORY_ARCHITECTURE:
      value[0] = screen->chipset != SIS_CHIP_300;
      return 0;
   default:
      return driQueryRendererIntegerCommon( psp, param, value );
   }
}

static int
sisQueryRendererString( __DRIscreen *psp, int param, const char **value )
{
   sisScreenPtr screen = (sisScreenPtr) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = "Eric Anholt";
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = sisGetRendererString( screen );
      return 0;
   default:
      return -1;
   }
}

static const __DRI2rendererQueryExtension sisRendererQueryExtension = {
   .base = { __DRI2_RENDERER_QUERY, 1 },

   .queryInteger        = sisQueryRendererInteger,
   .queryString         = sisQueryRendererString
};

static const __DRIextension *sisScreenExtensions[] = {
   &dri2ConfigQueryExtension.base,
   &sisFlushExtension.base,
   &sisRendererQueryExtension.base,
   &dri2NoErrorExtension.base,
   NULL
};

/* Destroy the device specific screen private data struct.
 */
static void
sisDestroyScreen( __DRIscreen *sPriv )
{
   sisScreenPtr sisScreen = (sisScreenPtr) sPriv->driverPrivate;

   if (sisScreen == NULL)
      return;

   sis_bo_manager_fini( &sisScreen->bom );
   driDestroyOptionInfo( &sisScreen->optionCache );

   free( sisScreen );
   sPriv->driverPrivate = NULL;
}

/**
 * This is the driver specific part of the createNewScreen entry point.
 *
 * \return the struct gl_config supported by this driver
 */
static const __DRIconfig **
sisInitScreen( __DRIscreen *sPriv )
{
   sisScreenPtr sisScreen;
   uint64_t value;

   sisScreen = calloc( 1, sizeof(*sisScreen) );
   if (sisScreen == NULL)
      return NULL;

   sisScreen->driScreen = sPriv;
   sPriv->driverPrivate = sisScreen;

   if (sisGetParam( sPriv->fd, SIS_PARAM_CHIPSET, &value )) {
      fprintf( stderr, "sis: kernel driver without DRI2 support\n" );
      goto fail;
   }
   sisScreen->chipset = value;

   if (sisScreen->chipset != SIS_CHIP_300 &&
       sisScreen->chipset != SIS_CHIP_540 &&
       sisScreen->chipset != SIS_CHIP_630 &&
       sisScreen->chipset != SIS_CHIP_6326) {
      fprintf( stderr, "sis: unrecognized chipset %d\n", sisScreen->chipset );
      goto fail;
   }

   if (sisGetParam( sPriv->fd, SIS_PARAM_VRAM_SIZE, &sisScreen->vram_size ) ||
       sisGetParam( sPriv->fd, SIS_PARAM_VERTEX_MAX, &value ))
      goto fail;
   sisScreen->vertex_max = value & ~3;

   if (sisGetParam( sPriv->fd, SIS_PARAM_VRAM_AVAIL, &sisScreen->vram_avail ) ||
       !sisScreen->vram_avail)
      sisScreen->vram_avail = sisScreen->vram_size;

   if (sisGetParam( sPriv->fd, SIS_PARAM_AGP_SIZE, &value ) == 0)
      sisScreen->agp_size = value;

   if (!sis_bo_manager_init( &sisScreen->bom, sPriv->fd ))
      goto fail;

   driParseOptionInfo( &sisScreen->optionCache, sis_driconf,
		       ARRAY_SIZE(sis_driconf) );

   sPriv->extensions = sisScreenExtensions;
   sPriv->max_gl_compat_version = 13;

   return sisFillInModes( sisScreen->chipset == SIS_CHIP_6326 );

fail:
   free( sisScreen );
   sPriv->driverPrivate = NULL;
   return NULL;
}

/* The alpha planes are no attachment, the framebuffer owns them */
static void
sisDeleteFramebuffer( struct gl_framebuffer *fb )
{
   struct sis_framebuffer *sfb = (struct sis_framebuffer *) fb;

   if (sfb->alpha_rb) {
      struct gl_renderbuffer *rb = &sfb->alpha_rb->base.Base;

      _mesa_reference_renderbuffer( &rb, NULL );
   }
   _mesa_destroy_framebuffer( fb );
}

/**
 * Create the Mesa framebuffer and renderbuffers for a given window/drawable.
 */
static GLboolean
sisCreateBuffer( __DRIscreen *driScrnPriv,
                 __DRIdrawable *driDrawPriv,
                 const struct gl_config *mesaVis,
                 GLboolean isPixmap )
{
   struct sis_framebuffer *sfb;
   mesa_format rgbFormat;

   if (isPixmap)
      return GL_FALSE; /* not implemented */

   sfb = CALLOC_STRUCT( sis_framebuffer );
   if (!sfb)
      return GL_FALSE;

   _mesa_initialize_window_framebuffer( &sfb->base, mesaVis );

   /* 565 with alpha planes is mapped as 8888, see sisMapRenderbuffer */
   if (mesaVis->redBits == 5 && mesaVis->alphaBits)
      rgbFormat = MESA_FORMAT_B8G8R8A8_UNORM;
   else if (mesaVis->redBits == 5)
      rgbFormat = MESA_FORMAT_B5G6R5_UNORM;
   else if (mesaVis->alphaBits == 0)
      rgbFormat = MESA_FORMAT_B8G8R8X8_UNORM;
   else
      rgbFormat = MESA_FORMAT_B8G8R8A8_UNORM;

   sfb->color_rb[0] = sis_create_renderbuffer( rgbFormat, driDrawPriv );
   _mesa_attach_and_own_rb( &sfb->base, BUFFER_FRONT_LEFT,
			    &sfb->color_rb[0]->base.Base );

   if (mesaVis->doubleBufferMode) {
      sfb->color_rb[1] = sis_create_renderbuffer( rgbFormat, driDrawPriv );
      _mesa_attach_and_own_rb( &sfb->base, BUFFER_BACK_LEFT,
			       &sfb->color_rb[1]->base.Base );
   }

   if (mesaVis->redBits == 5 && mesaVis->alphaBits) {
      sfb->alpha_rb = sis_create_renderbuffer( MESA_FORMAT_A_UNORM8,
					       driDrawPriv );
      sfb->base.Delete = sisDeleteFramebuffer;
      sfb->color_rb[0]->alpha_rb = sfb->alpha_rb;
      if (sfb->color_rb[1])
	 sfb->color_rb[1]->alpha_rb = sfb->alpha_rb;
   }

   /* Depth/stencil buffers are allocated by the driver */
   if (mesaVis->depthBits == 24 && mesaVis->stencilBits == 8) {
      sfb->depth_rb = sis_create_renderbuffer( MESA_FORMAT_S8_UINT_Z24_UNORM,
					       driDrawPriv );
      _mesa_attach_and_own_rb( &sfb->base, BUFFER_DEPTH,
			       &sfb->depth_rb->base.Base );
      _mesa_attach_and_reference_rb( &sfb->base, BUFFER_STENCIL,
				     &sfb->depth_rb->base.Base );
   } else if (mesaVis->depthBits == 32) {
      sfb->depth_rb = sis_create_renderbuffer( MESA_FORMAT_Z_UNORM32,
					       driDrawPriv );
      _mesa_attach_and_own_rb( &sfb->base, BUFFER_DEPTH,
			       &sfb->depth_rb->base.Base );
   } else if (mesaVis->depthBits == 16) {
      sfb->depth_rb = sis_create_renderbuffer( MESA_FORMAT_Z_UNORM16,
					       driDrawPriv );
      _mesa_attach_and_own_rb( &sfb->base, BUFFER_DEPTH,
			       &sfb->depth_rb->base.Base );
   }

   _swrast_add_soft_renderbuffers( &sfb->base,
				   GL_FALSE, /* color */
				   GL_FALSE, /* depth */
				   GL_FALSE, /* stencil */
				   mesaVis->accumRedBits > 0,
				   GL_FALSE /* alpha */ );

   driDrawPriv->driverPrivate = sfb;
   return GL_TRUE;
}

static void
sisDestroyBuffer( __DRIdrawable *driDrawPriv )
{
   _mesa_reference_framebuffer((struct gl_framebuffer **)(&(driDrawPriv->driverPrivate)), NULL);
}

static unsigned
sis_bits_per_pixel( const struct sis_renderbuffer *rb )
{
   if (rb->alpha_rb)
      return 16;
   return _mesa_get_format_bytes( rb->base.Base.Format ) * 8;
}

/**
 * Fetch the color buffers from the window system and allocate a depth
 * buffer of the drawable size.
 */
void
sis_update_renderbuffers( __DRIcontext *context, __DRIdrawable *drawable )
{
   __DRIscreen *screen = context->driScreenPriv;
   sisContextPtr smesa = (sisContextPtr) context->driverPrivate;
   sisScreenPtr sisScreen = smesa->sisScreen;
   struct sis_framebuffer *sfb = drawable->driverPrivate;
   struct sis_renderbuffer *drb = sfb->depth_rb;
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
   if (smesa->front_buffer_dirty)
      smesa->glCtx.Driver.Flush( &smesa->glCtx, 0 );

   FLUSH_BATCH( smesa );

   if (sfb->color_rb[0] &&
       (_mesa_is_front_buffer_drawing(&sfb->base) ||
	_mesa_is_front_buffer_reading(&sfb->base) || !sfb->color_rb[1])) {
      attachments[i++] = __DRI_BUFFER_FRONT_LEFT;
      attachments[i++] = sis_bits_per_pixel(sfb->color_rb[0]);
   }

   if (sfb->color_rb[1]) {
      attachments[i++] = __DRI_BUFFER_BACK_LEFT;
      attachments[i++] = sis_bits_per_pixel(sfb->color_rb[1]);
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
      struct sis_renderbuffer *rb;
      struct sis_bo *bo;

      switch (buffers[i].attachment) {
      case __DRI_BUFFER_FRONT_LEFT:
      case __DRI_BUFFER_FAKE_FRONT_LEFT:
	 rb = sfb->color_rb[0];
	 break;
      case __DRI_BUFFER_BACK_LEFT:
	 rb = sfb->color_rb[1];
	 break;
      default:
	 fprintf(stderr, "sis: unhandled buffer attachment %d\n",
		 buffers[i].attachment);
	 continue;
      }

      if (rb == NULL)
	 continue;

      rb->pitch = buffers[i].pitch;
      rb->cpp = buffers[i].cpp;

      if (rb->bo && rb->bo->name == buffers[i].name)
	 continue;

      if (SIS_DEBUG & DEBUG_DRI)
	 fprintf(stderr, "attaching buffer %d, at %d, cpp %d, pitch %d\n",
		 buffers[i].name, buffers[i].attachment,
		 buffers[i].cpp, buffers[i].pitch);

      bo = sis_bo_open_name( &sisScreen->bom, buffers[i].name );
      sis_bo_reference( &rb->bo, bo );
      sis_bo_unref( bo );
   }

   /* The depth buffer has its own pitch on the SiS 300 */
   if (drb && drawable->w > 0 && drawable->h > 0) {
      const unsigned pitch = ALIGN(drawable->w * drb->cpp, 64);
      const uint64_t size = (uint64_t) pitch * drawable->h;

      if (!drb->bo || drb->pitch != pitch || drb->bo->size < size) {
	 struct sis_bo *bo = sis_bo_create( &sisScreen->bom,
					    ALIGN(size, 4096),
					    SIS_GEM_DOMAIN_VRAM );
	 sis_bo_reference( &drb->bo, bo );
	 sis_bo_unref( bo );
	 drb->pitch = pitch;
      }
   }

   /* Alpha planes: one byte per pixel, rows 64 byte aligned for the 2D
    * engine which fills them as 16 bit pixels
    */
   if (sfb->alpha_rb && drawable->w > 0 && drawable->h > 0) {
      struct sis_renderbuffer *arb = sfb->alpha_rb;
      const unsigned pitch = ALIGN(drawable->w, 64);
      const uint64_t size = (uint64_t) pitch * drawable->h;

      if (!arb->bo || arb->pitch != pitch || arb->bo->size < size) {
	 struct sis_bo *bo = sis_bo_create( &sisScreen->bom,
					    ALIGN(size, 4096),
					    SIS_GEM_DOMAIN_VRAM );
	 sis_bo_reference( &arb->bo, bo );
	 sis_bo_unref( bo );
	 arb->pitch = pitch;
	 arb->cpp = 1;
      }
   }

   smesa->dirty |= SIS_UPLOAD_CONTEXT | SIS_UPLOAD_CLIP;
   driUpdateFramebufferSize( &smesa->glCtx, drawable );
}

/*
 * Check if drawable has been invalidated by dri2InvalidateDrawable().
 * Update renderbuffers if so. This prevents a client from accessing
 * a backbuffer that has a swap pending but not yet completed.
 */
void
sisPrepareRender( sisContextPtr smesa )
{
   __DRIcontext *driContext = smesa->driContext;
   __DRIdrawable *drawable;
   __DRIscreen *screen = driContext->driScreenPriv;

   if (!screen->dri2.loader)
      return;

   drawable = driContext->driDrawablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 sis_update_renderbuffers( driContext, drawable );

      sisUpdateDrawBuffer( &smesa->glCtx );
      driContext->dri2.draw_stamp = drawable->dri2.stamp;
   }

   drawable = driContext->driReadablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 sis_update_renderbuffers( driContext, drawable );
      driContext->dri2.read_stamp = drawable->dri2.stamp;
   }
}

static const struct __DriverAPIRec sis_driver_api = {
   .InitScreen      = sisInitScreen,
   .DestroyScreen   = sisDestroyScreen,
   .CreateContext   = sisCreateContext,
   .DestroyContext  = sisDestroyContext,
   .CreateBuffer    = sisCreateBuffer,
   .DestroyBuffer   = sisDestroyBuffer,
   .MakeCurrent     = sisMakeCurrent,
   .UnbindContext   = sisUnbindContext,
};

static const struct __DRIDriverVtableExtensionRec sis_vtable = {
   .base = { __DRI_DRIVER_VTABLE, 1 },
   .vtable = &sis_driver_api,
};

/* This is the table of extensions that the loader will dlsym() for. */
static const __DRIextension *sis_driver_extensions[] = {
   &driCoreExtension.base,
   &driDRI2Extension.base,
   &sis_config_options.base,
   &sis_vtable.base,
   NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_sis(void)
{
   globalDriverAPI = &sis_driver_api;

   return sis_driver_extensions;
}
