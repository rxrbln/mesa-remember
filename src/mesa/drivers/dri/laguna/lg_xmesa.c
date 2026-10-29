/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * Screen and context setup of the CL-GD5465 DRI2 driver on top of the
 * laguna GEM/TTM kernel interface, after the s3v driver by Max Lingua
 * <sunmax@libero.it>.
 */

#include <stdbool.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <xf86drm.h>

#include "drm-uapi/laguna_drm.h"
#include "main/api_exec.h"
#include "main/context.h"
#include "main/extensions.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/state.h"
#include "main/renderbuffer.h"
#include "main/version.h"
#include "main/vtxfmt.h"
#include "util/u_atomic.h"
#include "util/u_memory.h"
#include "util/debug.h"
#include "util/driconf.h"

#include "swrast/swrast.h"
#include "swrast/s_renderbuffer.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "vbo/vbo.h"

#include "drivers/common/driverfuncs.h"
#include "drivers/common/meta.h"

#include "lg_context.h"
#include "lg_dd.h"
#include "lg_ioctl.h"
#include "lg_span.h"
#include "lg_state.h"
#include "lg_tex.h"
#include "lg_tris.h"
#include "lg_vb.h"

#include "utils.h"

#include "GL/internal/dri_interface.h"

/* Hardware primitives of one packet, the length field holds 16 bits */
#define LG_VB_DWORDS	(1024 * LG_TRI_MAX_DWORDS)

static const driOptionDescription lg_driconf[] = {
    DRI_CONF_SECTION_QUALITY
        DRI_CONF_TEXTURE_DEPTH(DRI_CONF_TEXTURE_DEPTH_FB)
        DRI_CONF_LIGHTMAP_BLEND(true)
        DRI_CONF_ALPHA_TEST_COLORKEY(true)
        DRI_CONF_VRAM_ACCESS_IDLE(true)
        DRI_CONF_FOG_BLEND_SOFTWARE(false)
    DRI_CONF_SECTION_END
    DRI_CONF_SECTION_PERFORMANCE
        DRI_CONF_TEXTURE_HEAPS(DRI_CONF_TEXTURE_HEAPS_ALL)
    DRI_CONF_SECTION_END
    DRI_CONF_SECTION_DEBUG
        DRI_CONF_NO_RAST(false)
    DRI_CONF_SECTION_END
};

static char *
lg_driconf_get_xml(const char *driver_name)
{
   return driGetOptionsXml(lg_driconf, ARRAY_SIZE(lg_driconf));
}

static const __DRIconfigOptionsExtension lg_config_options = {
   .base = { __DRI_CONFIG_OPTIONS, 2 },
   .xml = NULL,
   .getXml = lg_driconf_get_xml,
};

int LG_DEBUG = 0;

static const struct debug_control debug_control[] =
{
    { "fall",  DEBUG_VERBOSE_FALLBACK },
    { "ioctl", DEBUG_VERBOSE_IOCTL },
    { "tex",   DEBUG_VERBOSE_TEXTURE },
    { "dri",   DEBUG_VERBOSE_DRI },
    { "prim",  DEBUG_VERBOSE_PRIM },
    { NULL,    0 }
};

static int
lgGetParam( int fd, uint32_t param, uint64_t *value )
{
   struct drm_laguna_getparam gp;
   int ret;

   memset( &gp, 0, sizeof(gp) );
   gp.param = param;
   ret = drmCommandWriteRead( fd, DRM_LAGUNA_GETPARAM, &gp, sizeof(gp) );
   if (ret == 0)
      *value = gp.value;
   return ret;
}

/* The 3D engine renders 16 and 32 bpp with an optional 16 bit depth buffer */
static const __DRIconfig **
lgFillInModes( void )
{
   /* GLX_SWAP_COPY_OML is not supported, the window system may flip. */
   static const GLenum back_buffer_modes[] = {
      __DRI_ATTRIB_SWAP_NONE, __DRI_ATTRIB_SWAP_UNDEFINED
   };
   static const mesa_format formats[] = {
      MESA_FORMAT_B5G6R5_UNORM, MESA_FORMAT_B8G8R8X8_UNORM,
      MESA_FORMAT_B8G8R8A8_UNORM
   };
   static const uint8_t depth_bits[] = { 0, 16 }, stencil_bits[] = { 0, 0 };
   uint8_t msaa_samples_array[1] = { 0 };
   __DRIconfig **configs = NULL;
   unsigned i;

   for (i = 0; i < ARRAY_SIZE(formats); i++) {
      __DRIconfig **c = driCreateConfigs(formats[i], depth_bits, stencil_bits,
					 ARRAY_SIZE(depth_bits),
					 back_buffer_modes,
					 ARRAY_SIZE(back_buffer_modes),
					 msaa_samples_array,
					 ARRAY_SIZE(msaa_samples_array),
					 GL_TRUE, GL_FALSE);
      configs = driConcatConfigs(configs, c);
   }
   if (configs == NULL)
      fprintf( stderr, "[%s:%u] Error creating FBConfig!\n",
	       __func__, __LINE__ );

   return (const __DRIconfig **) configs;
}


static void
lgDRI2Flush( __DRIdrawable *drawable )
{
   lgContextPtr lmesa;

   if (!drawable->driContextPriv || !drawable->driContextPriv->driverPrivate)
      return;

   lmesa = (lgContextPtr) drawable->driContextPriv->driverPrivate;
   lgFlushFrame( lmesa );
   lmesa->glCtx.Driver.Flush( &lmesa->glCtx, 0 );
}

static const struct __DRI2flushExtensionRec lgFlushExtension = {
   .base = { __DRI2_FLUSH, 3 },

   .flush               = lgDRI2Flush,
   .invalidate          = dri2InvalidateDrawable,
};


static int
lgQueryRendererInteger( __DRIscreen *psp, int param, unsigned int *value )
{
   lgScreenPrivate *screen = (lgScreenPrivate *) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = 0x1013;
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = screen->chip;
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
lgQueryRendererString( __DRIscreen *psp, int param, const char **value )
{
   lgScreenPrivate *screen = (lgScreenPrivate *) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = "Cirrus Logic";
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = lgGetRendererString( screen );
      return 0;
   default:
      return -1;
   }
}

static const __DRI2rendererQueryExtension lgRendererQueryExtension = {
   .base = { __DRI2_RENDERER_QUERY, 1 },

   .queryInteger        = lgQueryRendererInteger,
   .queryString         = lgQueryRendererString
};


static const __DRIextension *lgScreenExtensions[] = {
    &dri2ConfigQueryExtension.base,
    &lgFlushExtension.base,
    &lgRendererQueryExtension.base,
    &dri2NoErrorExtension.base,
    NULL
};


static void
lgDestroyScreen( __DRIscreen *sPriv )
{
   lgScreenPrivate *lgScreen = (lgScreenPrivate *) sPriv->driverPrivate;

   if (!lgScreen)
      return;

   lgTexHeapFini( &lgScreen->texheap );
   lg_bo_manager_fini( &lgScreen->bom );
   driDestroyOptionInfo( &lgScreen->optionCache );

   free( lgScreen );
   sPriv->driverPrivate = NULL;
}


static const __DRIconfig **
lgInitScreen( __DRIscreen *sPriv )
{
   lgScreenPrivate *lgScreen;
   uint64_t value;

   LG_DEBUG = parse_debug_string( getenv( "LG_DEBUG" ), debug_control );

   lgScreen = calloc( 1, sizeof(*lgScreen) );
   if (!lgScreen)
      return NULL;

   lgScreen->sPriv = sPriv;
   sPriv->driverPrivate = lgScreen;

   if (lgGetParam( sPriv->fd, LAGUNA_PARAM_CHIP_ID, &value )) {
      fprintf( stderr, "laguna: kernel driver without DRI2 support\n" );
      goto fail;
   }
   lgScreen->chip = value;

   if (lgGetParam( sPriv->fd, LAGUNA_PARAM_CHIP_REV, &value ) == 0)
      lgScreen->rev = value;

   if (lgGetParam( sPriv->fd, LAGUNA_PARAM_VRAM_SIZE, &lgScreen->vram_size ))
      goto fail;

   if (lgGetParam( sPriv->fd, LAGUNA_PARAM_VRAM_AVAIL,
		   &lgScreen->vram_avail ) || !lgScreen->vram_avail)
      lgScreen->vram_avail = lgScreen->vram_size;

   if (lgGetParam( sPriv->fd, LAGUNA_PARAM_PITCH, &value ) == 0)
      lgScreen->pitch = value;

   /* Older kernels have no AGP support */
   if (lgGetParam( sPriv->fd, LAGUNA_PARAM_GTT_SIZE, &lgScreen->gtt_size ))
      lgScreen->gtt_size = 0;

   if (!lg_bo_manager_init( &lgScreen->bom, sPriv->fd ))
      goto fail;
   lgTexHeapInit( &lgScreen->texheap );

   driParseOptionInfo( &lgScreen->optionCache, lg_driconf,
		       ARRAY_SIZE(lg_driconf) );

   sPriv->extensions = lgScreenExtensions;
   sPriv->max_gl_compat_version = 13;

   return lgFillInModes();

fail:
   free( lgScreen );
   sPriv->driverPrivate = NULL;
   return NULL;
}


static GLboolean
lgCreateContext( gl_api api,
		  const struct gl_config *mesaVis,
		  __DRIcontext *driContextPriv,
		  const struct __DriverContextConfig *ctx_config,
		  unsigned *error,
		  void *sharedContextPrivate )
{
   struct gl_context *ctx, *shareCtx;
   lgContextPtr lmesa;
   __DRIscreen *sPriv = driContextPriv->driScreenPriv;
   lgScreenPrivate *lgScreen = (lgScreenPrivate *)sPriv->driverPrivate;
   struct dd_function_table functions;

   if (ctx_config->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
      *error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
      return GL_FALSE;
   }

   if (ctx_config->attribute_mask) {
      *error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
      return GL_FALSE;
   }

   lmesa = align_calloc( sizeof(*lmesa), 16 );
   if (!lmesa) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   lmesa->lgScreen = lgScreen;
   lmesa->driContext = driContextPriv;

   driParseConfigFiles( &lmesa->optionCache, &lgScreen->optionCache,
			sPriv->myNum, "laguna", NULL, NULL, NULL, 0, NULL, 0 );

   _mesa_init_driver_functions( &functions );
   _tnl_init_driver_draw_function( &functions );
   lgInitDriverFuncs( &functions );
   lgInitTextureFuncs( &functions );
   lgInitIoctlFuncs( &functions );
   lgInitRenderbufferFuncs( &functions );

   if (sharedContextPrivate)
      shareCtx = &((lgContextPtr) sharedContextPrivate)->glCtx;
   else
      shareCtx = NULL;

   if (!_mesa_initialize_context( &lmesa->glCtx, api, mesaVis, shareCtx,
				  &functions )) {
      driDestroyOptionCache( &lmesa->optionCache );
      align_free( lmesa );
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   ctx = &lmesa->glCtx;
   driContextPriv->driverPrivate = lmesa;
   driContextSetFlags( ctx, ctx_config->flags );

   _mesa_meta_init( ctx );

   /* One texture unit, 2^n x 2^m up to 512x512 */
   ctx->Const.MaxTextureUnits = 1;
   ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits = 1;
   ctx->Const.MaxTextureCoordUnits = 1;
   ctx->Const.MaxCombinedTextureImageUnits = 1;
   ctx->Const.MaxTextureSize = 1 << LG_MAX_TEXTURE_LEVEL;
   ctx->Const.MaxTextureRectSize = 1 << LG_MAX_TEXTURE_LEVEL;
   /* The 12 bit integer part of the engine x field */
   ctx->Const.MaxViewportWidth = 2048;
   ctx->Const.MaxViewportHeight = 2048;
   ctx->Const.Max3DTextureLevels = 9;
   ctx->Const.StripTextureBorder = GL_TRUE;

   ctx->Const.MinLineWidth = 1.0;
   ctx->Const.MinLineWidthAA = 1.0;
   ctx->Const.MaxLineWidth = 10.0;
   ctx->Const.MaxLineWidthAA = 10.0;
   ctx->Const.LineWidthGranularity = 1.0;

   ctx->Const.MaxDrawBuffers = 1;
   ctx->Const.MaxColorAttachments = 1;
   ctx->Const.MaxRenderbufferSize = 2048;

   lmesa->texture_heaps = driQueryOptioni( &lmesa->optionCache,
					   "texture_heaps" );
   lmesa->lightmap_blend = driQueryOptionb( &lmesa->optionCache,
					    "lightmap_blend" );
   lmesa->alpha_test_colorkey = driQueryOptionb( &lmesa->optionCache,
						 "alpha_test_colorkey" );
   lmesa->vram_access_idle = driQueryOptionb( &lmesa->optionCache,
					      "vram_access_idle" );
   lmesa->fog_blend_software = driQueryOptionb( &lmesa->optionCache,
						"fog_blend_software" );
   lmesa->texture_depth = driQueryOptioni( &lmesa->optionCache,
					   "texture_depth" );
   if (lmesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_FB)
      lmesa->texture_depth = mesaVis->redBits > 5 ? DRI_CONF_TEXTURE_DEPTH_32 :
						      DRI_CONF_TEXTURE_DEPTH_16;

   _swrast_CreateContext( ctx );
   _vbo_CreateContext( ctx, false );
   _tnl_CreateContext( ctx );
   _swsetup_CreateContext( ctx );

   /* Vertex fog: the factor rides in the specular alpha */
   _swrast_allow_pixel_fog( ctx, GL_FALSE );
   _swrast_allow_vertex_fog( ctx, GL_TRUE );
   _tnl_allow_pixel_fog( ctx, GL_FALSE );
   _tnl_allow_vertex_fog( ctx, GL_TRUE );

   ctx->Extensions.NV_texture_rectangle = true;

   lgInitStateFuncs( ctx );
   lgInitSpanFuncs( ctx );
   lgInitTriFuncs( ctx );

   lgInitVB( ctx );
   lgInitState( lmesa );

   lg_cmdbuf_init( &lmesa->cmdbuf );
   lmesa->vb_size = LG_VB_DWORDS;
   lmesa->vb = malloc( lmesa->vb_size * sizeof(GLuint) );
   lmesa->sync_bo = lg_bo_create( &lgScreen->bom, 4096,
				  LAGUNA_GEM_DOMAIN_VRAM );
   if (!lmesa->vb || !lmesa->sync_bo) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      goto fail;
   }

   if (driQueryOptionb( &lmesa->optionCache, "no_rast" )) {
      fprintf( stderr, "disabling 3D acceleration\n" );
      FALLBACK( ctx, LG_FALLBACK_DISABLE, 1 );
   }

   _mesa_override_extensions( ctx );
   _mesa_compute_version( ctx );
   if (ctx->Version < ctx_config->major_version * 10 +
		      ctx_config->minor_version) {
      *error = __DRI_CTX_ERROR_BAD_VERSION;
      goto fail;
   }

   _mesa_initialize_dispatch_tables( ctx );
   _mesa_initialize_vbo_vtxfmt( ctx );

   p_atomic_inc( &lgScreen->texheap.contexts );
   *error = __DRI_CTX_ERROR_SUCCESS;
   return GL_TRUE;

fail:
   driContextPriv->driverPrivate = NULL;
   _swsetup_DestroyContext( ctx );
   _tnl_DestroyContext( ctx );
   _vbo_DestroyContext( ctx );
   _swrast_DestroyContext( ctx );
   _mesa_meta_free( ctx );
   _mesa_free_context_data( ctx, true );
   lg_bo_unref( lmesa->sync_bo );
   lg_cmdbuf_fini( &lmesa->cmdbuf );
   free( lmesa->vb );
   driDestroyOptionCache( &lmesa->optionCache );
   align_free( lmesa );
   return GL_FALSE;
}

static void
lgDestroyContext( __DRIcontext *driContextPriv )
{
   lgContextPtr lmesa = (lgContextPtr) driContextPriv->driverPrivate;
   GET_CURRENT_CONTEXT(cur);
   struct gl_context *ctx;
   unsigned i;

   if (!lmesa)
      return;

   ctx = &lmesa->glCtx;

   lgFlushCmdBuf( lmesa );
   p_atomic_dec( &lmesa->lgScreen->texheap.contexts );

   _mesa_meta_free( ctx );

   if (cur == ctx)
      _mesa_make_current( NULL, NULL, NULL );

   _swsetup_DestroyContext( ctx );
   _tnl_DestroyContext( ctx );
   _vbo_DestroyContext( ctx );
   _swrast_DestroyContext( ctx );

   lgFreeVB( ctx );

   _mesa_free_context_data( ctx, true );

   lg_cmdbuf_fini( &lmesa->cmdbuf );
   lg_bo_unref( lmesa->sync_bo );
   for (i = 0; i < 2; i++)
      lg_bo_unref( lmesa->throttle_bo[i] );
   free( lmesa->vb );

   driDestroyOptionCache( &lmesa->optionCache );

   align_free( lmesa );
   driContextPriv->driverPrivate = NULL;
}


/**
 * Create the Mesa framebuffer and renderbuffers for a given window/drawable.
 */
static GLboolean
lgCreateBuffer( __DRIscreen *driScrnPriv,
                 __DRIdrawable *driDrawPriv,
                 const struct gl_config *mesaVis,
                 GLboolean isPixmap )
{
   struct lg_framebuffer *sfb;
   mesa_format format;

   if (isPixmap)
      return GL_FALSE; /* not implemented */

   sfb = CALLOC_STRUCT( lg_framebuffer );
   if (!sfb)
      return GL_FALSE;

   _mesa_initialize_window_framebuffer( &sfb->base, mesaVis );

   format = mesaVis->redBits == 5 ? MESA_FORMAT_B5G6R5_UNORM :
	    mesaVis->alphaBits ? MESA_FORMAT_B8G8R8A8_UNORM :
				 MESA_FORMAT_B8G8R8X8_UNORM;

   sfb->color_rb[0] = lg_create_renderbuffer( format, driDrawPriv );
   _mesa_attach_and_own_rb( &sfb->base, BUFFER_FRONT_LEFT,
			    &sfb->color_rb[0]->base.Base );

   if (mesaVis->doubleBufferMode) {
      sfb->color_rb[1] = lg_create_renderbuffer( format, driDrawPriv );
      _mesa_attach_and_own_rb( &sfb->base, BUFFER_BACK_LEFT,
			       &sfb->color_rb[1]->base.Base );
   }

   /* The depth buffer is allocated by the driver */
   if (mesaVis->depthBits == 16) {
      sfb->depth_rb = lg_create_renderbuffer( MESA_FORMAT_Z_UNORM16,
					       driDrawPriv );
      _mesa_attach_and_own_rb( &sfb->base, BUFFER_DEPTH,
			       &sfb->depth_rb->base.Base );
   }

   _swrast_add_soft_renderbuffers( &sfb->base,
				   GL_FALSE, /* color */
				   GL_FALSE, /* depth */
				   mesaVis->stencilBits > 0,
				   mesaVis->accumRedBits > 0,
				   GL_FALSE /* alpha */ );

   driDrawPriv->driverPrivate = sfb;
   return GL_TRUE;
}


static void
lgDestroyBuffer( __DRIdrawable *driDrawPriv )
{
   _mesa_reference_framebuffer((struct gl_framebuffer **)(&(driDrawPriv->driverPrivate)), NULL);
}


/**
 * Fetch the color buffers from the window system and allocate a depth
 * buffer of the drawable size.
 */
void
lg_update_renderbuffers( __DRIcontext *context, __DRIdrawable *drawable )
{
   __DRIscreen *screen = context->driScreenPriv;
   lgContextPtr lmesa = (lgContextPtr) context->driverPrivate;
   lgScreenPrivate *lgScreen = lmesa->lgScreen;
   struct lg_framebuffer *sfb = drawable->driverPrivate;
   struct lg_renderbuffer *drb = sfb->depth_rb;
   unsigned int attachments[2 * 2];
   __DRIbuffer *buffers;
   GLboolean want_front = GL_FALSE, fake_front = GL_FALSE;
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
   if (lmesa->front_buffer_dirty)
      lmesa->glCtx.Driver.Flush( &lmesa->glCtx, 0 );

   FLUSH_BATCH( lmesa );

   if (sfb->color_rb[0] &&
       (_mesa_is_front_buffer_drawing(&sfb->base) ||
	_mesa_is_front_buffer_reading(&sfb->base) || !sfb->color_rb[1])) {
      attachments[i++] = __DRI_BUFFER_FRONT_LEFT;
      attachments[i++] = sfb->color_rb[0]->cpp * 8;
      want_front = GL_TRUE;
   }

   if (sfb->color_rb[1]) {
      attachments[i++] = __DRI_BUFFER_BACK_LEFT;
      attachments[i++] = sfb->color_rb[1]->cpp * 8;
   }

   buffers = screen->dri2.loader->getBuffersWithFormat(drawable,
						       &drawable->w,
						       &drawable->h,
						       attachments, i / 2,
						       &count,
						       drawable->loaderPrivate);
   if (buffers == NULL)
      return;

   for (i = 0; i < count; i++)
      fake_front |= buffers[i].attachment == __DRI_BUFFER_FAKE_FRONT_LEFT;

   for (i = 0; i < count; i++) {
      struct lg_renderbuffer *rb;
      struct lg_bo *bo;

      switch (buffers[i].attachment) {
      case __DRI_BUFFER_FRONT_LEFT:
	 /* The real front of a window is the screen: windows render to
	  * the fake front, only pixmaps to their front
	  */
	 if (!want_front || fake_front)
	    continue;
	 rb = sfb->color_rb[0];
	 break;
      case __DRI_BUFFER_FAKE_FRONT_LEFT:
	 rb = sfb->color_rb[0];
	 break;
      case __DRI_BUFFER_BACK_LEFT:
	 rb = sfb->color_rb[1];
	 break;
      default:
	 fprintf(stderr, "laguna: unhandled buffer attachment %d\n",
		 buffers[i].attachment);
	 continue;
      }

      if (rb == NULL)
	 continue;

      rb->pitch = buffers[i].pitch;
      rb->cpp = buffers[i].cpp;
      /* Windows larger than the global pitch get the part the engine
       * reaches (the X driver clamps their buffers the same way)
       */
      if (buffers[i].cpp)
	 drawable->w = MIN2( drawable->w, buffers[i].pitch / buffers[i].cpp );
      drawable->h = MIN2( drawable->h, (int) lmesa->glCtx.Const.MaxRenderbufferSize );

      if (rb->bo && rb->bo->name == buffers[i].name)
	 continue;

      if (LG_DEBUG & DEBUG_VERBOSE_DRI)
	 fprintf(stderr, "attaching buffer %d, at %d, cpp %d, pitch %d\n",
		 buffers[i].name, buffers[i].attachment,
		 buffers[i].cpp, buffers[i].pitch);

      bo = lg_bo_open_name( &lgScreen->bom, buffers[i].name );
      lg_bo_reference( &rb->bo, bo );
      lg_bo_unref( bo );
   }

   /* Depth buffers live at the global tiled pitch on a 32 line boundary */
   if (drb && drawable->w > 0 && drawable->h > 0) {
      uint64_t pitch = 0;
      uint64_t size;

      if (lgGetParam( screen->fd, LAGUNA_PARAM_PITCH, &pitch ) || !pitch ||
	  drawable->w * 2 > pitch) {
	 lg_bo_reference( &drb->bo, NULL );
      } else {
	 size = ALIGN((uint64_t) drawable->h, 32) * pitch;
	 if (!drb->bo || drb->pitch != pitch || drb->bo->size < size) {
	    struct lg_bo *bo = lg_bo_create( &lgScreen->bom, ALIGN(size, 4096),
					     LAGUNA_GEM_DOMAIN_VRAM |
					     LAGUNA_GEM_CREATE_ALIGN32 );
	    lg_bo_reference( &drb->bo, bo );
	    lg_bo_unref( bo );
	    drb->pitch = pitch;
	 }
      }
   }

   lmesa->dirty |= LG_UPLOAD_ALL;
   driUpdateFramebufferSize( &lmesa->glCtx, drawable );
}

/*
 * Check if drawable has been invalidated by dri2InvalidateDrawable().
 * Update renderbuffers if so. This prevents a client from accessing
 * a backbuffer that has a swap pending but not yet completed.
 */
void
lgPrepareRender( lgContextPtr lmesa )
{
   __DRIcontext *driContext = lmesa->driContext;
   __DRIdrawable *drawable;
   __DRIscreen *screen = driContext->driScreenPriv;

   if (!screen->dri2.loader)
      return;

   drawable = driContext->driDrawablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 lg_update_renderbuffers( driContext, drawable );

      lgUpdateDrawBuffer( &lmesa->glCtx );
      driContext->dri2.draw_stamp = drawable->dri2.stamp;
   }

   drawable = driContext->driReadablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 lg_update_renderbuffers( driContext, drawable );
      driContext->dri2.read_stamp = drawable->dri2.stamp;
   }
}


static GLboolean
lgUnbindContext( __DRIcontext *driContextPriv )
{
   _mesa_make_current( NULL, NULL, NULL );
   return GL_TRUE;
}

static GLboolean
lgMakeCurrent( __DRIcontext *driContextPriv,
		__DRIdrawable *driDrawPriv,
		__DRIdrawable *driReadPriv )
{
   GET_CURRENT_CONTEXT(curCtx);
   struct gl_framebuffer *drfb, *readfb;
   lgContextPtr lmesa;

   lmesa = driContextPriv ? (lgContextPtr) driContextPriv->driverPrivate
			  : NULL;

   /* Pending commands to the previous context are flushed before it is
    * released.
    */
   if (curCtx && (lgContextPtr) curCtx != lmesa)
      _mesa_flush( curCtx );

   if (!lmesa) {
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
      lg_update_renderbuffers( driContextPriv, driDrawPriv );
      driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
   }
   if (driReadPriv && driDrawPriv != driReadPriv) {
      lg_update_renderbuffers( driContextPriv, driReadPriv );
      driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
   }

   _mesa_make_current( &lmesa->glCtx, drfb, readfb );
   _mesa_update_state( &lmesa->glCtx );
   lgUpdateDrawBuffer( &lmesa->glCtx );

   return GL_TRUE;
}


static const struct __DriverAPIRec lg_driver_api = {
   .InitScreen      = lgInitScreen,
   .DestroyScreen   = lgDestroyScreen,
   .CreateContext   = lgCreateContext,
   .DestroyContext  = lgDestroyContext,
   .CreateBuffer    = lgCreateBuffer,
   .DestroyBuffer   = lgDestroyBuffer,
   .MakeCurrent     = lgMakeCurrent,
   .UnbindContext   = lgUnbindContext,
};

static const struct __DRIDriverVtableExtensionRec lg_vtable = {
   .base = { __DRI_DRIVER_VTABLE, 1 },
   .vtable = &lg_driver_api,
};

/* This is the table of extensions that the loader will dlsym() for. */
static const __DRIextension *lg_driver_extensions[] = {
    &driCoreExtension.base,
    &driDRI2Extension.base,
    &lg_config_options.base,
    &lg_vtable.base,
    NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_laguna(void)
{
   globalDriverAPI = &lg_driver_api;

   return lg_driver_extensions;
}
