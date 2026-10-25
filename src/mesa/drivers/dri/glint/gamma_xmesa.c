/*
 * Copyright 2001 by Alan Hourihane.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission to use, copy, modify, distribute, and sell this software and its
 * documentation for any purpose is hereby granted without fee, provided that
 * the above copyright notice appear in all copies and that both that
 * copyright notice and this permission notice appear in supporting
 * documentation, and that the name of Alan Hourihane not be used in
 * advertising or publicity pertaining to distribution of the software without
 * specific, written prior permission.  Alan Hourihane makes no representations
 * about the suitability of this software for any purpose.  It is provided
 * "as is" without express or implied warranty.
 *
 * ALAN HOURIHANE DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE,
 * INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS, IN NO
 * EVENT SHALL ALAN HOURIHANE BE LIABLE FOR ANY SPECIAL, INDIRECT OR
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE,
 * DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
 * TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 *
 * Authors:  Alan Hourihane, <alanh@tungstengraphics.com>
 *
 * 3DLabs Gamma driver
 */

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "main/context.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/renderbuffer.h"
#include "main/state.h"
#include "util/u_memory.h"
#include "util/debug.h"

#include "swrast/swrast.h"
#include "swrast/s_renderbuffer.h"

#include "gamma_context.h"
#include "gamma_ioctl.h"
#include "gamma_tris.h"
#include "utils.h"

#include "GL/internal/dri_interface.h"

static const driOptionDescription gamma_driconf[] = {
   DRI_CONF_SECTION_DEBUG
      DRI_CONF_OPT_B(no_rast, false, "Disable 3D acceleration")
   DRI_CONF_SECTION_END
};

static char *
gamma_driconf_get_xml( const char *driver_name )
{
   return driGetOptionsXml( gamma_driconf, ARRAY_SIZE(gamma_driconf) );
}

static const __DRIconfigOptionsExtension gamma_config_options = {
   .base = { __DRI_CONFIG_OPTIONS, 2 },
   .xml = NULL,
   .getXml = gamma_driconf_get_xml,
};

#ifndef GAMMA_DEBUG
int GAMMA_DEBUG = 0;
#endif

static const struct debug_control debug_control[] = {
   { "fall",  DEBUG_VERBOSE_FALLBACK },
   { "tex",   DEBUG_VERBOSE_TEXTURE },
   { "ioctl", DEBUG_VERBOSE_IOCTL },
   { "verb",  DEBUG_VERBOSE_MSG },
   { "dri",   DEBUG_VERBOSE_DRI },
   { NULL,    0 }
};


/* The DRI1 driver rendered depth 24 only; stencil has no hardware support
 * and selects a software depth/stencil buffer.
 */
static const __DRIconfig **
gammaFillInModes( void )
{
   static const mesa_format formats[2] = {
      MESA_FORMAT_B8G8R8X8_UNORM,
      MESA_FORMAT_B8G8R8A8_UNORM
   };
   static const GLenum back_buffer_modes[] = {
      __DRI_ATTRIB_SWAP_NONE, __DRI_ATTRIB_SWAP_UNDEFINED
   };
   static const uint8_t depth_bits[] = { 0, 16, 24, 24 };
   static const uint8_t stencil_bits[] = { 0, 0, 0, 8 };
   uint8_t msaa_samples_array[1] = { 0 };
   __DRIconfig **configs = NULL;
   unsigned i;

   for (i = 0; i < ARRAY_SIZE(formats); i++) {
      __DRIconfig **new_configs;

      new_configs = driCreateConfigs( formats[i], depth_bits, stencil_bits,
				      ARRAY_SIZE(depth_bits),
				      back_buffer_modes,
				      ARRAY_SIZE(back_buffer_modes),
				      msaa_samples_array,
				      ARRAY_SIZE(msaa_samples_array),
				      GL_TRUE, GL_FALSE );
      configs = driConcatConfigs( configs, new_configs );
   }

   if (configs == NULL)
      fprintf(stderr, "[%s:%u] Error creating FBConfig!\n",
	      __func__, __LINE__);

   return (const __DRIconfig **) configs;
}


static void
gammaDRI2Flush( __DRIdrawable *drawable )
{
   gammaContextPtr gmesa;

   if (!drawable->driContextPriv || !drawable->driContextPriv->driverPrivate)
      return;

   gmesa = (gammaContextPtr) drawable->driContextPriv->driverPrivate;
   gammaFlushFrame( gmesa );
   gmesa->glCtx.Driver.Flush( &gmesa->glCtx, 0 );
}

static const struct __DRI2flushExtensionRec gammaFlushExtension = {
   .base = { __DRI2_FLUSH, 3 },

   .flush               = gammaDRI2Flush,
   .invalidate          = dri2InvalidateDrawable,
};


static int
gammaQueryRendererInteger( __DRIscreen *psp, int param, unsigned int *value )
{
   gammaScreenPtr screen = (gammaScreenPtr) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = 0x3d3d;
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = 0x0008;
      return 0;
   case __DRI2_RENDERER_ACCELERATED:
      value[0] = 1;
      return 0;
   case __DRI2_RENDERER_VIDEO_MEMORY:
      value[0] = screen->fb_size >> 20;
      return 0;
   case __DRI2_RENDERER_UNIFIED_MEMORY_ARCHITECTURE:
      value[0] = 0;
      return 0;
   default:
      return driQueryRendererIntegerCommon( psp, param, value );
   }
}

static int
gammaQueryRendererString( __DRIscreen *psp, int param, const char **value )
{
   gammaScreenPtr screen = (gammaScreenPtr) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = "VA Linux Systems, Inc.";
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = gammaGetRendererString( screen );
      return 0;
   default:
      return -1;
   }
}

static const __DRI2rendererQueryExtension gammaRendererQueryExtension = {
   .base = { __DRI2_RENDERER_QUERY, 1 },

   .queryInteger        = gammaQueryRendererInteger,
   .queryString         = gammaQueryRendererString
};


static const __DRIextension *gammaScreenExtensions[] = {
   &dri2ConfigQueryExtension.base,
   &gammaFlushExtension.base,
   &gammaRendererQueryExtension.base,
   &dri2NoErrorExtension.base,
   NULL
};


static const __DRIconfig **
gammaInitScreen( __DRIscreen *sPriv )
{
   gammaScreenPtr gammaScreen;

#if DO_DEBUG
   GAMMA_DEBUG = parse_debug_string( getenv( "GAMMA_DEBUG" ), debug_control );
#endif

   gammaScreen = gammaCreateScreen( sPriv );
   if (!gammaScreen)
      return NULL;
   sPriv->driverPrivate = gammaScreen;

   driParseOptionInfo( &gammaScreen->optionCache, gamma_driconf,
		       ARRAY_SIZE(gamma_driconf) );

   sPriv->extensions = gammaScreenExtensions;
   sPriv->max_gl_compat_version = 13;

   return gammaFillInModes();
}


/**
 * Create the Mesa framebuffer and renderbuffers for a given window/drawable.
 */
static GLboolean
gammaCreateBuffer( __DRIscreen *driScrnPriv,
		   __DRIdrawable *driDrawPriv,
		   const struct gl_config *mesaVis,
		   GLboolean isPixmap )
{
   gammaScreenPtr screen = (gammaScreenPtr) driScrnPriv->driverPrivate;
   const GLboolean hwDepth = mesaVis->depthBits && !mesaVis->stencilBits &&
			     screen->lb_size;
   struct gamma_framebuffer *gfb;
   mesa_format rgbFormat;

   if (isPixmap)
      return GL_FALSE; /* not implemented */

   gfb = CALLOC_STRUCT( gamma_framebuffer );
   if (!gfb)
      return GL_FALSE;

   _mesa_initialize_window_framebuffer( &gfb->base, mesaVis );

   rgbFormat = mesaVis->alphaBits ? MESA_FORMAT_B8G8R8A8_UNORM
				  : MESA_FORMAT_B8G8R8X8_UNORM;

   gfb->color_rb[0] = gamma_create_renderbuffer( rgbFormat, driDrawPriv );
   _mesa_attach_and_own_rb( &gfb->base, BUFFER_FRONT_LEFT,
			    &gfb->color_rb[0]->base.Base );

   if (mesaVis->doubleBufferMode) {
      gfb->color_rb[1] = gamma_create_renderbuffer( rgbFormat, driDrawPriv );
      _mesa_attach_and_own_rb( &gfb->base, BUFFER_BACK_LEFT,
			       &gfb->color_rb[1]->base.Base );
   }

   /* The depth buffer lives in the local buffer and shares the pitch */
   if (hwDepth) {
      gfb->depth_rb = gamma_create_renderbuffer( mesaVis->depthBits == 16 ?
						 MESA_FORMAT_Z_UNORM16 :
						 MESA_FORMAT_Z24_UNORM_X8_UINT,
						 driDrawPriv );
      _mesa_attach_and_own_rb( &gfb->base, BUFFER_DEPTH,
			       &gfb->depth_rb->base.Base );
   }

   _swrast_add_soft_renderbuffers( &gfb->base,
				   GL_FALSE, /* color */
				   mesaVis->depthBits && !hwDepth,
				   mesaVis->stencilBits > 0,
				   mesaVis->accumRedBits > 0,
				   GL_FALSE /* alpha */ );

   driDrawPriv->driverPrivate = gfb;
   return GL_TRUE;
}


static void
gammaDestroyBuffer( __DRIdrawable *driDrawPriv )
{
   _mesa_reference_framebuffer( (struct gl_framebuffer **)
				(&(driDrawPriv->driverPrivate)), NULL );
}


static unsigned
gamma_bits_per_pixel( const struct gamma_renderbuffer *rb )
{
   return _mesa_get_format_bytes( rb->base.Base.Format ) * 8;
}

/* Engine pitch in pixels of a window system buffer */
static unsigned
gamma_hw_pitch( const gammaScreenRec *screen, unsigned pitch, unsigned cpp )
{
   if (screen->rasterizers == 2)
      return pitch == screen->fb_stride ? screen->fb_pitch / cpp : 0;
   return pitch / cpp;
}

/**
 * Fetch the color buffers from the window system and allocate the LB depth
 * buffer with the engine pitch of the color buffers.
 */
void
gamma_update_renderbuffers( __DRIcontext *context, __DRIdrawable *drawable )
{
   __DRIscreen *screen = context->driScreenPriv;
   gammaContextPtr gmesa = (gammaContextPtr) context->driverPrivate;
   gammaScreenPtr gammaScreen = gmesa->gammaScreen;
   struct gamma_framebuffer *gfb = drawable->driverPrivate;
   struct gamma_renderbuffer *crb, *drb = gfb->depth_rb;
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
   if (gmesa->front_buffer_dirty)
      gmesa->glCtx.Driver.Flush( &gmesa->glCtx, 0 );

   FLUSH_BATCH( gmesa );

   if (gfb->color_rb[0] &&
       (_mesa_is_front_buffer_drawing(&gfb->base) ||
	_mesa_is_front_buffer_reading(&gfb->base) || !gfb->color_rb[1])) {
      attachments[i++] = __DRI_BUFFER_FRONT_LEFT;
      attachments[i++] = gamma_bits_per_pixel(gfb->color_rb[0]);
   }

   if (gfb->color_rb[1]) {
      attachments[i++] = __DRI_BUFFER_BACK_LEFT;
      attachments[i++] = gamma_bits_per_pixel(gfb->color_rb[1]);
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
      struct gamma_renderbuffer *rb;
      struct gamma_bo *bo;

      switch (buffers[i].attachment) {
      case __DRI_BUFFER_FRONT_LEFT:
      case __DRI_BUFFER_FAKE_FRONT_LEFT:
	 rb = gfb->color_rb[0];
	 break;
      case __DRI_BUFFER_BACK_LEFT:
	 rb = gfb->color_rb[1];
	 break;
      default:
	 fprintf(stderr, "glint: unhandled buffer attachment %d\n",
		 buffers[i].attachment);
	 continue;
      }

      if (rb == NULL)
	 continue;

      rb->pitch = buffers[i].pitch;
      rb->cpp = buffers[i].cpp;
      rb->hw_pitch = rb->cpp ? gamma_hw_pitch( gammaScreen, rb->pitch,
					       rb->cpp ) : 0;

      if (rb->bo && rb->bo->name == buffers[i].name)
	 continue;

      if (GAMMA_DEBUG & DEBUG_VERBOSE_DRI)
	 fprintf(stderr, "attaching buffer %d, at %d, cpp %d, pitch %d\n",
		 buffers[i].name, buffers[i].attachment,
		 buffers[i].cpp, buffers[i].pitch);

      bo = gamma_bo_open_name( &gammaScreen->bom, buffers[i].name );
      gamma_bo_reference( &rb->bo, bo );
      gamma_bo_unref( bo );
   }

   /* The engine addresses half of the rows in each rasterizer's LB */
   crb = gfb->color_rb[1] ? gfb->color_rb[1] : gfb->color_rb[0];
   if (drb && crb && crb->bo && crb->hw_pitch && drawable->h > 0) {
      const unsigned rows = gammaScreen->rasterizers == 2 ?
			    (drawable->h + 1) / 2 : drawable->h;
      const uint64_t size = (uint64_t) rows * crb->hw_pitch *
			    GLINT_LB_PIXEL_BYTES;

      if (!drb->bo || drb->hw_pitch != crb->hw_pitch || drb->bo->size < size) {
	 struct gamma_bo *bo;

	 gamma_bo_reference( &drb->bo, NULL );
	 bo = gamma_bo_create( &gammaScreen->bom, ALIGN(size, 4096),
			       GLINT_GEM_DOMAIN_LB );
	 if (!bo && errno == ENOSPC) {
	    gammaReleaseTextures( gmesa );
	    bo = gamma_bo_create( &gammaScreen->bom, ALIGN(size, 4096),
				  GLINT_GEM_DOMAIN_LB );
	 }
	 if (!bo)
	    fprintf(stderr, "glint: no LB depth buffer, "
		    "depth testing in software\n");
	 drb->bo = bo;
	 drb->hw_pitch = crb->hw_pitch;
	 drb->pitch = crb->hw_pitch * drb->cpp;
      }
   }

   gmesa->dirty |= GAMMA_UPLOAD_TARGET;
   gmesa->NewGLState |= _NEW_BUFFERS;
   driUpdateFramebufferSize( &gmesa->glCtx, drawable );
}

/*
 * Check if drawable has been invalidated by dri2InvalidateDrawable().
 * Update renderbuffers if so. This prevents a client from accessing
 * a backbuffer that has a swap pending but not yet completed.
 */
void
gammaPrepareRender( gammaContextPtr gmesa )
{
   __DRIcontext *driContext = gmesa->driContext;
   __DRIdrawable *drawable;
   __DRIscreen *screen = driContext->driScreenPriv;

   if (!screen->dri2.loader)
      return;

   drawable = driContext->driDrawablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 gamma_update_renderbuffers( driContext, drawable );

      gammaUpdateDrawBuffer( &gmesa->glCtx );
      driContext->dri2.draw_stamp = drawable->dri2.stamp;
   }

   drawable = driContext->driReadablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 gamma_update_renderbuffers( driContext, drawable );
      driContext->dri2.read_stamp = drawable->dri2.stamp;
   }
}


static GLboolean
gammaUnbindContext( __DRIcontext *driContextPriv )
{
   _mesa_make_current( NULL, NULL, NULL );
   return GL_TRUE;
}

static GLboolean
gammaMakeCurrent( __DRIcontext *driContextPriv,
		  __DRIdrawable *driDrawPriv,
		  __DRIdrawable *driReadPriv )
{
   GET_CURRENT_CONTEXT(curCtx);
   struct gl_framebuffer *drfb, *readfb;
   gammaContextPtr gmesa;

   gmesa = driContextPriv ? (gammaContextPtr) driContextPriv->driverPrivate
			  : NULL;

   /* Pending commands to the previous context are flushed first */
   if (curCtx && (gammaContextPtr) curCtx != gmesa)
      _mesa_flush( curCtx );

   if (!gmesa) {
      _mesa_make_current( NULL, NULL, NULL );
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
      gamma_update_renderbuffers( driContextPriv, driDrawPriv );
      driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
   }
   if (driReadPriv && driDrawPriv != driReadPriv) {
      gamma_update_renderbuffers( driContextPriv, driReadPriv );
      driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
   }

   _mesa_make_current( &gmesa->glCtx, drfb, readfb );
   _mesa_update_state( &gmesa->glCtx );
   gammaUpdateDrawBuffer( &gmesa->glCtx );

   return GL_TRUE;
}


static const struct __DriverAPIRec gamma_driver_api = {
   .InitScreen      = gammaInitScreen,
   .DestroyScreen   = gammaDestroyScreen,
   .CreateContext   = gammaCreateContext,
   .DestroyContext  = gammaDestroyContext,
   .CreateBuffer    = gammaCreateBuffer,
   .DestroyBuffer   = gammaDestroyBuffer,
   .MakeCurrent     = gammaMakeCurrent,
   .UnbindContext   = gammaUnbindContext,
};

static const struct __DRIDriverVtableExtensionRec gamma_vtable = {
   .base = { __DRI_DRIVER_VTABLE, 1 },
   .vtable = &gamma_driver_api,
};

/* This is the table of extensions that the loader will dlsym() for. */
static const __DRIextension *gamma_driver_extensions[] = {
   &driCoreExtension.base,
   &driDRI2Extension.base,
   &gamma_config_options.base,
   &gamma_vtable.base,
   NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_glint( void )
{
   globalDriverAPI = &gamma_driver_api;

   return gamma_driver_extensions;
}
