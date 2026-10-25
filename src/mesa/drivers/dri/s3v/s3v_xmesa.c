/*
 * Author: Max Lingua <sunmax@libero.it>
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * Screen and context setup of the DRI2 port on top of the s3virge
 * GEM/TTM kernel interface.
 */

#include <stdbool.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <xf86drm.h>

#include "drm-uapi/s3virge_drm.h"
#include "main/api_exec.h"
#include "main/context.h"
#include "main/extensions.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/state.h"
#include "main/renderbuffer.h"
#include "main/version.h"
#include "main/vtxfmt.h"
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

#include "s3v_context.h"
#include "s3v_dd.h"
#include "s3v_ioctl.h"
#include "s3v_span.h"
#include "s3v_state.h"
#include "s3v_tex.h"
#include "s3v_tris.h"
#include "s3v_vb.h"

#include "utils.h"

#include "GL/internal/dri_interface.h"

/* Triangle register blocks of one packet, see s3vAllocVerts */
/* The packet length field holds 16 bits, the primitive dword included */
#define S3V_VB_DWORDS	(2048 * S3VIRGE_TRI_TEX_DWORDS)

static const driOptionDescription s3v_driconf[] = {
    DRI_CONF_SECTION_QUALITY
        DRI_CONF_TEXTURE_DEPTH(DRI_CONF_TEXTURE_DEPTH_FB)
    DRI_CONF_SECTION_END
    DRI_CONF_SECTION_DEBUG
        DRI_CONF_NO_RAST(false)
    DRI_CONF_SECTION_END
};

static char *
s3v_driconf_get_xml(const char *driver_name)
{
   return driGetOptionsXml(s3v_driconf, ARRAY_SIZE(s3v_driconf));
}

static const __DRIconfigOptionsExtension s3v_config_options = {
   .base = { __DRI_CONFIG_OPTIONS, 2 },
   .xml = NULL,
   .getXml = s3v_driconf_get_xml,
};

int S3V_DEBUG = 0;

static const struct debug_control debug_control[] =
{
    { "fall",  DEBUG_VERBOSE_FALLBACK },
    { "ioctl", DEBUG_VERBOSE_IOCTL },
    { "tex",   DEBUG_VERBOSE_TEXTURE },
    { "dri",   DEBUG_VERBOSE_DRI },
    { NULL,    0 }
};

static int
s3vGetParam( int fd, uint32_t param, uint64_t *value )
{
   struct drm_s3virge_getparam gp;
   int ret;

   memset( &gp, 0, sizeof(gp) );
   gp.param = param;
   ret = drmCommandWriteRead( fd, DRM_S3VIRGE_GETPARAM, &gp, sizeof(gp) );
   if (ret == 0)
      *value = gp.value;
   return ret;
}

/* The 3D engine renders ZRGB1555 with an optional 16 bit depth buffer */
static const __DRIconfig **
s3vFillInModes( void )
{
   /* GLX_SWAP_COPY_OML is not supported, the window system may flip. */
   static const GLenum back_buffer_modes[] = {
      __DRI_ATTRIB_SWAP_NONE, __DRI_ATTRIB_SWAP_UNDEFINED
   };
   static const uint8_t depth_bits[] = { 0, 16 }, stencil_bits[] = { 0, 0 };
   uint8_t msaa_samples_array[1] = { 0 };
   __DRIconfig **configs;

   configs = driCreateConfigs(MESA_FORMAT_B5G5R5X1_UNORM,
			      depth_bits, stencil_bits, ARRAY_SIZE(depth_bits),
			      back_buffer_modes, ARRAY_SIZE(back_buffer_modes),
			      msaa_samples_array, ARRAY_SIZE(msaa_samples_array),
			      GL_TRUE, GL_FALSE);
   if (configs == NULL)
      fprintf( stderr, "[%s:%u] Error creating FBConfig!\n",
	       __func__, __LINE__ );

   return (const __DRIconfig **) configs;
}


static void
s3vDRI2Flush( __DRIdrawable *drawable )
{
   s3vContextPtr vmesa;

   if (!drawable->driContextPriv || !drawable->driContextPriv->driverPrivate)
      return;

   vmesa = (s3vContextPtr) drawable->driContextPriv->driverPrivate;
   s3vFlushFrame( vmesa );
   vmesa->glCtx.Driver.Flush( &vmesa->glCtx, 0 );
}

static const struct __DRI2flushExtensionRec s3vFlushExtension = {
   .base = { __DRI2_FLUSH, 3 },

   .flush               = s3vDRI2Flush,
   .invalidate          = dri2InvalidateDrawable,
};


static int
s3vQueryRendererInteger( __DRIscreen *psp, int param, unsigned int *value )
{
   s3vScreenPrivate *screen = (s3vScreenPrivate *) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = 0x5333;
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
s3vQueryRendererString( __DRIscreen *psp, int param, const char **value )
{
   s3vScreenPrivate *screen = (s3vScreenPrivate *) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = "S3";
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = s3vGetRendererString( screen );
      return 0;
   default:
      return -1;
   }
}

static const __DRI2rendererQueryExtension s3vRendererQueryExtension = {
   .base = { __DRI2_RENDERER_QUERY, 1 },

   .queryInteger        = s3vQueryRendererInteger,
   .queryString         = s3vQueryRendererString
};


static const __DRIextension *s3vScreenExtensions[] = {
    &dri2ConfigQueryExtension.base,
    &s3vFlushExtension.base,
    &s3vRendererQueryExtension.base,
    &dri2NoErrorExtension.base,
    NULL
};


static void
s3vDestroyScreen( __DRIscreen *sPriv )
{
   s3vScreenPrivate *s3vScreen = (s3vScreenPrivate *) sPriv->driverPrivate;

   if (!s3vScreen)
      return;

   s3v_bo_manager_fini( &s3vScreen->bom );
   driDestroyOptionInfo( &s3vScreen->optionCache );

   free( s3vScreen );
   sPriv->driverPrivate = NULL;
}


static const __DRIconfig **
s3vInitScreen( __DRIscreen *sPriv )
{
   s3vScreenPrivate *s3vScreen;
   uint64_t value;

   S3V_DEBUG = parse_debug_string( getenv( "S3V_DEBUG" ), debug_control );

   s3vScreen = calloc( 1, sizeof(*s3vScreen) );
   if (!s3vScreen)
      return NULL;

   s3vScreen->sPriv = sPriv;
   sPriv->driverPrivate = s3vScreen;

   if (s3vGetParam( sPriv->fd, S3VIRGE_PARAM_CHIP_ID, &value )) {
      fprintf( stderr, "s3virge: kernel driver without DRI2 support\n" );
      goto fail;
   }
   s3vScreen->chip = value;

   if (s3vGetParam( sPriv->fd, S3VIRGE_PARAM_VRAM_SIZE, &s3vScreen->vram_size ))
      goto fail;

   if (s3vGetParam( sPriv->fd, S3VIRGE_PARAM_VRAM_AVAIL,
		    &s3vScreen->vram_avail ) || !s3vScreen->vram_avail)
      s3vScreen->vram_avail = s3vScreen->vram_size;

   if (s3vGetParam( sPriv->fd, S3VIRGE_PARAM_APERTURE_SWAP, &value ) == 0)
      s3vScreen->aperture_swap = value;

   if (s3vGetParam( sPriv->fd, S3VIRGE_PARAM_TRI_AFFINE, &value ) == 0)
      s3vScreen->tri_affine = value;

   if (!s3v_bo_manager_init( &s3vScreen->bom, sPriv->fd ))
      goto fail;

   driParseOptionInfo( &s3vScreen->optionCache, s3v_driconf,
		       ARRAY_SIZE(s3v_driconf) );

   sPriv->extensions = s3vScreenExtensions;
   sPriv->max_gl_compat_version = 13;

   return s3vFillInModes();

fail:
   free( s3vScreen );
   sPriv->driverPrivate = NULL;
   return NULL;
}


static GLboolean
s3vCreateContext( gl_api api,
		  const struct gl_config *mesaVis,
		  __DRIcontext *driContextPriv,
		  const struct __DriverContextConfig *ctx_config,
		  unsigned *error,
		  void *sharedContextPrivate )
{
   struct gl_context *ctx, *shareCtx;
   s3vContextPtr vmesa;
   __DRIscreen *sPriv = driContextPriv->driScreenPriv;
   s3vScreenPrivate *s3vScreen = (s3vScreenPrivate *)sPriv->driverPrivate;
   struct dd_function_table functions;

   if (ctx_config->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
      *error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
      return GL_FALSE;
   }

   if (ctx_config->attribute_mask) {
      *error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
      return GL_FALSE;
   }

   vmesa = align_calloc( sizeof(*vmesa), 16 );
   if (!vmesa) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   vmesa->s3vScreen = s3vScreen;
   vmesa->driContext = driContextPriv;

   driParseConfigFiles( &vmesa->optionCache, &s3vScreen->optionCache,
			sPriv->myNum, "s3virge", NULL, NULL, NULL, 0, NULL, 0 );

   _mesa_init_driver_functions( &functions );
   _tnl_init_driver_draw_function( &functions );
   s3vInitDriverFuncs( &functions );
   s3vInitTextureFuncs( &functions );
   s3vInitIoctlFuncs( &functions );
   s3vInitRenderbufferFuncs( &functions );

   if (sharedContextPrivate)
      shareCtx = &((s3vContextPtr) sharedContextPrivate)->glCtx;
   else
      shareCtx = NULL;

   if (!_mesa_initialize_context( &vmesa->glCtx, api, mesaVis, shareCtx,
				  &functions )) {
      driDestroyOptionCache( &vmesa->optionCache );
      align_free( vmesa );
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   ctx = &vmesa->glCtx;
   driContextPriv->driverPrivate = vmesa;
   driContextSetFlags( ctx, ctx_config->flags );

   _mesa_meta_init( ctx );

   /* One texture unit, 2^n squares up to 1024x1024 */
   ctx->Const.MaxTextureUnits = 1;
   ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits = 1;
   ctx->Const.MaxTextureCoordUnits = 1;
   ctx->Const.MaxCombinedTextureImageUnits = 1;
   ctx->Const.MaxTextureSize = 1 << S3V_MAX_TEXTURE_LEVEL;
   ctx->Const.MaxTextureRectSize = 1 << S3V_MAX_TEXTURE_LEVEL;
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

   vmesa->texture_depth = driQueryOptioni( &vmesa->optionCache,
					   "texture_depth" );
   if (vmesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_FB)
      vmesa->texture_depth = DRI_CONF_TEXTURE_DEPTH_16;

   _swrast_CreateContext( ctx );
   _vbo_CreateContext( ctx, false );
   _tnl_CreateContext( ctx );
   _swsetup_CreateContext( ctx );

   /* Fog is done by swrast, see S3V_FALLBACK_FOG */
   _swrast_allow_pixel_fog( ctx, GL_TRUE );
   _swrast_allow_vertex_fog( ctx, GL_FALSE );
   _tnl_allow_pixel_fog( ctx, GL_TRUE );
   _tnl_allow_vertex_fog( ctx, GL_FALSE );

   ctx->Extensions.NV_texture_rectangle = true;

   s3vInitStateFuncs( ctx );
   s3vInitSpanFuncs( ctx );
   s3vInitTriFuncs( ctx );

   s3vInitVB( ctx );
   s3vInitState( vmesa );

   s3v_cmdbuf_init( &vmesa->cmdbuf );
   vmesa->vb_size = S3V_VB_DWORDS;
   vmesa->vb = malloc( vmesa->vb_size * sizeof(GLuint) );
   vmesa->sync_bo = s3v_bo_create( &s3vScreen->bom, 4096,
				   S3VIRGE_GEM_DOMAIN_VRAM );
   if (!vmesa->vb || !vmesa->sync_bo) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      goto fail;
   }

   if (driQueryOptionb( &vmesa->optionCache, "no_rast" )) {
      fprintf( stderr, "disabling 3D acceleration\n" );
      FALLBACK( ctx, S3V_FALLBACK_DISABLE, 1 );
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
   s3v_bo_unref( vmesa->sync_bo );
   s3v_cmdbuf_fini( &vmesa->cmdbuf );
   free( vmesa->vb );
   driDestroyOptionCache( &vmesa->optionCache );
   align_free( vmesa );
   return GL_FALSE;
}

static void
s3vDestroyContext( __DRIcontext *driContextPriv )
{
   s3vContextPtr vmesa = (s3vContextPtr) driContextPriv->driverPrivate;
   GET_CURRENT_CONTEXT(cur);
   struct gl_context *ctx;
   unsigned i;

   if (!vmesa)
      return;

   ctx = &vmesa->glCtx;

   s3vFlushCmdBuf( vmesa );

   _mesa_meta_free( ctx );

   if (cur == ctx)
      _mesa_make_current( NULL, NULL, NULL );

   _swsetup_DestroyContext( ctx );
   _tnl_DestroyContext( ctx );
   _vbo_DestroyContext( ctx );
   _swrast_DestroyContext( ctx );

   s3vFreeVB( ctx );

   _mesa_free_context_data( ctx, true );

   s3v_cmdbuf_fini( &vmesa->cmdbuf );
   s3v_bo_unref( vmesa->sync_bo );
   for (i = 0; i < 2; i++)
      s3v_bo_unref( vmesa->throttle_bo[i] );
   free( vmesa->vb );

   driDestroyOptionCache( &vmesa->optionCache );

   align_free( vmesa );
   driContextPriv->driverPrivate = NULL;
}


/**
 * Create the Mesa framebuffer and renderbuffers for a given window/drawable.
 */
static GLboolean
s3vCreateBuffer( __DRIscreen *driScrnPriv,
                 __DRIdrawable *driDrawPriv,
                 const struct gl_config *mesaVis,
                 GLboolean isPixmap )
{
   struct s3v_framebuffer *sfb;

   if (isPixmap)
      return GL_FALSE; /* not implemented */

   sfb = CALLOC_STRUCT( s3v_framebuffer );
   if (!sfb)
      return GL_FALSE;

   _mesa_initialize_window_framebuffer( &sfb->base, mesaVis );

   sfb->color_rb[0] = s3v_create_renderbuffer( MESA_FORMAT_B5G5R5X1_UNORM,
					       driDrawPriv );
   _mesa_attach_and_own_rb( &sfb->base, BUFFER_FRONT_LEFT,
			    &sfb->color_rb[0]->base.Base );

   if (mesaVis->doubleBufferMode) {
      sfb->color_rb[1] = s3v_create_renderbuffer( MESA_FORMAT_B5G5R5X1_UNORM,
						  driDrawPriv );
      _mesa_attach_and_own_rb( &sfb->base, BUFFER_BACK_LEFT,
			       &sfb->color_rb[1]->base.Base );
   }

   /* The depth buffer is allocated by the driver */
   if (mesaVis->depthBits == 16) {
      sfb->depth_rb = s3v_create_renderbuffer( MESA_FORMAT_Z_UNORM16,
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
s3vDestroyBuffer( __DRIdrawable *driDrawPriv )
{
   _mesa_reference_framebuffer((struct gl_framebuffer **)(&(driDrawPriv->driverPrivate)), NULL);
}


/**
 * Fetch the color buffers from the window system and allocate a depth
 * buffer of the drawable size.
 */
void
s3v_update_renderbuffers( __DRIcontext *context, __DRIdrawable *drawable )
{
   __DRIscreen *screen = context->driScreenPriv;
   s3vContextPtr vmesa = (s3vContextPtr) context->driverPrivate;
   s3vScreenPrivate *s3vScreen = vmesa->s3vScreen;
   struct s3v_framebuffer *sfb = drawable->driverPrivate;
   struct s3v_renderbuffer *drb = sfb->depth_rb;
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
   if (vmesa->front_buffer_dirty)
      vmesa->glCtx.Driver.Flush( &vmesa->glCtx, 0 );

   FLUSH_BATCH( vmesa );

   /* ZRGB1555 has 16 bits per pixel */
   if (sfb->color_rb[0] &&
       (_mesa_is_front_buffer_drawing(&sfb->base) ||
	_mesa_is_front_buffer_reading(&sfb->base) || !sfb->color_rb[1])) {
      attachments[i++] = __DRI_BUFFER_FRONT_LEFT;
      attachments[i++] = 16;
   }

   if (sfb->color_rb[1]) {
      attachments[i++] = __DRI_BUFFER_BACK_LEFT;
      attachments[i++] = 16;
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
      struct s3v_renderbuffer *rb;
      struct s3v_bo *bo;

      switch (buffers[i].attachment) {
      case __DRI_BUFFER_FRONT_LEFT:
      case __DRI_BUFFER_FAKE_FRONT_LEFT:
	 rb = sfb->color_rb[0];
	 break;
      case __DRI_BUFFER_BACK_LEFT:
	 rb = sfb->color_rb[1];
	 break;
      default:
	 fprintf(stderr, "s3virge: unhandled buffer attachment %d\n",
		 buffers[i].attachment);
	 continue;
      }

      if (rb == NULL)
	 continue;

      rb->pitch = buffers[i].pitch;
      rb->cpp = buffers[i].cpp;

      if (rb->bo && rb->bo->name == buffers[i].name)
	 continue;

      if (S3V_DEBUG & DEBUG_VERBOSE_DRI)
	 fprintf(stderr, "attaching buffer %d, at %d, cpp %d, pitch %d\n",
		 buffers[i].name, buffers[i].attachment,
		 buffers[i].cpp, buffers[i].pitch);

      bo = s3v_bo_open_name( &s3vScreen->bom, buffers[i].name );
      s3v_bo_reference( &rb->bo, bo );
      s3v_bo_unref( bo );
   }

   if (drb && drawable->w > 0 && drawable->h > 0) {
      const unsigned pitch = ALIGN(drawable->w * 2, 8);
      const uint64_t size = (uint64_t) pitch * drawable->h;

      if (!drb->bo || drb->pitch != pitch || drb->bo->size < size) {
	 struct s3v_bo *bo = s3v_bo_create( &s3vScreen->bom,
					    ALIGN(size, 4096),
					    S3VIRGE_GEM_DOMAIN_VRAM );
	 s3v_bo_reference( &drb->bo, bo );
	 s3v_bo_unref( bo );
	 drb->pitch = pitch;
      }
   }

   vmesa->dirty |= S3V_UPLOAD_ALL;
   driUpdateFramebufferSize( &vmesa->glCtx, drawable );
}

/*
 * Check if drawable has been invalidated by dri2InvalidateDrawable().
 * Update renderbuffers if so. This prevents a client from accessing
 * a backbuffer that has a swap pending but not yet completed.
 */
void
s3vPrepareRender( s3vContextPtr vmesa )
{
   __DRIcontext *driContext = vmesa->driContext;
   __DRIdrawable *drawable;
   __DRIscreen *screen = driContext->driScreenPriv;

   if (!screen->dri2.loader)
      return;

   drawable = driContext->driDrawablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 s3v_update_renderbuffers( driContext, drawable );

      s3vUpdateDrawBuffer( &vmesa->glCtx );
      driContext->dri2.draw_stamp = drawable->dri2.stamp;
   }

   drawable = driContext->driReadablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 s3v_update_renderbuffers( driContext, drawable );
      driContext->dri2.read_stamp = drawable->dri2.stamp;
   }
}


static GLboolean
s3vUnbindContext( __DRIcontext *driContextPriv )
{
   _mesa_make_current( NULL, NULL, NULL );
   return GL_TRUE;
}

static GLboolean
s3vMakeCurrent( __DRIcontext *driContextPriv,
		__DRIdrawable *driDrawPriv,
		__DRIdrawable *driReadPriv )
{
   GET_CURRENT_CONTEXT(curCtx);
   struct gl_framebuffer *drfb, *readfb;
   s3vContextPtr vmesa;

   vmesa = driContextPriv ? (s3vContextPtr) driContextPriv->driverPrivate
			  : NULL;

   /* Pending commands to the previous context are flushed before it is
    * released.
    */
   if (curCtx && (s3vContextPtr) curCtx != vmesa)
      _mesa_flush( curCtx );

   if (!vmesa) {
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
      s3v_update_renderbuffers( driContextPriv, driDrawPriv );
      driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
   }
   if (driReadPriv && driDrawPriv != driReadPriv) {
      s3v_update_renderbuffers( driContextPriv, driReadPriv );
      driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
   }

   _mesa_make_current( &vmesa->glCtx, drfb, readfb );
   _mesa_update_state( &vmesa->glCtx );
   s3vUpdateDrawBuffer( &vmesa->glCtx );

   return GL_TRUE;
}


static const struct __DriverAPIRec s3v_driver_api = {
   .InitScreen      = s3vInitScreen,
   .DestroyScreen   = s3vDestroyScreen,
   .CreateContext   = s3vCreateContext,
   .DestroyContext  = s3vDestroyContext,
   .CreateBuffer    = s3vCreateBuffer,
   .DestroyBuffer   = s3vDestroyBuffer,
   .MakeCurrent     = s3vMakeCurrent,
   .UnbindContext   = s3vUnbindContext,
};

static const struct __DRIDriverVtableExtensionRec s3v_vtable = {
   .base = { __DRI_DRIVER_VTABLE, 1 },
   .vtable = &s3v_driver_api,
};

/* This is the table of extensions that the loader will dlsym() for. */
static const __DRIextension *s3v_driver_extensions[] = {
    &driCoreExtension.base,
    &driDRI2Extension.base,
    &s3v_config_options.base,
    &s3v_vtable.base,
    NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_s3virge(void)
{
   globalDriverAPI = &s3v_driver_api;

   return s3v_driver_extensions;
}
