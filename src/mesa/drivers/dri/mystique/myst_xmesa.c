/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * on the rights to use, copy, modify, merge, publish, distribute, sub
 * license, and/or sell copies of the Software, and to permit persons to whom
 * the Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

/**
 * \file myst_xmesa.c
 * Screen and context setup of the Mystique driver.
 */

#include <stdbool.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <xf86drm.h>

#include "drm-uapi/mga_drm.h"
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

#include "myst_bitmap.h"
#include "myst_context.h"
#include "myst_dd.h"
#include "myst_fog.h"
#include "myst_ioctl.h"
#include "myst_span.h"
#include "myst_state.h"
#include "myst_tex.h"
#include "myst_tris.h"
#include "myst_vb.h"

#include "utils.h"

#include "GL/internal/dri_interface.h"

/* Register blocks of one draw packet, the packet length field holds 16 bits */
#define MYST_VB_DWORDS	(4096 * 5)

static const driOptionDescription myst_driconf[] = {
    DRI_CONF_SECTION_QUALITY
        DRI_CONF_TEXTURE_DEPTH(DRI_CONF_TEXTURE_DEPTH_FB)
        DRI_CONF_ALPHA_STIPPLE(true)
        /* The 1064SG/2164W have no blend unit.  Approximate blending with a
         * hardware stipple by default so games stay playable instead of
         * dropping every blended surface to swrast; set blend_stipple=false
         * for exact (slow) software blending.
         * Copyright 2026 René Rebe <rene@exactco.de> */
        DRI_CONF_BLEND_STIPPLE(true)
        DRI_CONF_FOG_VERTEX_SCALE(true)
    DRI_CONF_SECTION_END
    DRI_CONF_SECTION_DEBUG
        DRI_CONF_NO_RAST(false)
    DRI_CONF_SECTION_END
};

static char *
myst_driconf_get_xml(const char *driver_name)
{
   return driGetOptionsXml(myst_driconf, ARRAY_SIZE(myst_driconf));
}

static const __DRIconfigOptionsExtension myst_config_options = {
   .base = { __DRI_CONFIG_OPTIONS, 2 },
   .xml = NULL,
   .getXml = myst_driconf_get_xml,
};

int MYST_DEBUG = 0;

static const struct debug_control debug_control[] =
{
    { "fall",  DEBUG_VERBOSE_FALLBACK },
    { "ioctl", DEBUG_VERBOSE_IOCTL },
    { "tex",   DEBUG_VERBOSE_TEXTURE },
    { "dri",   DEBUG_VERBOSE_DRI },
    { "swbitmap", DEBUG_SW_BITMAP },
    { NULL,    0 }
};

static int
mystGetParam( int fd, uint32_t param, uint64_t *value )
{
   struct drm_mga_getparam gp;
   int ret;

   memset( &gp, 0, sizeof(gp) );
   gp.param = param;
   ret = drmCommandWriteRead( fd, DRM_MGA_GETPARAM, &gp, sizeof(gp) );
   if (ret == 0)
      *value = gp.value;
   return ret;
}

/* RGB565 and XRGB8888 with an optional 16 bit depth buffer, the engine has
 * no 32 bit Z gradient registers documented; stencil is done by swrast
 */
static const __DRIconfig **
mystFillInModes( void )
{
   static const mesa_format formats[2] = {
      MESA_FORMAT_B5G6R5_UNORM,
      MESA_FORMAT_B8G8R8X8_UNORM,
   };
   /* GLX_SWAP_COPY_OML is not supported, the window system may flip. */
   static const GLenum back_buffer_modes[] = {
      __DRI_ATTRIB_SWAP_NONE, __DRI_ATTRIB_SWAP_UNDEFINED
   };
   static const uint8_t depth_bits[] = { 0, 16, 16 }, stencil_bits[] = { 0, 0, 8 };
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
mystDRI2Flush( __DRIdrawable *drawable )
{
   mystContextPtr mmesa;

   if (!drawable->driContextPriv || !drawable->driContextPriv->driverPrivate)
      return;

   mmesa = (mystContextPtr) drawable->driContextPriv->driverPrivate;
   mystFlushFrame( mmesa );
   mmesa->glCtx.Driver.Flush( &mmesa->glCtx, 0 );
}

static const struct __DRI2flushExtensionRec mystFlushExtension = {
   .base = { __DRI2_FLUSH, 3 },

   .flush               = mystDRI2Flush,
   .invalidate          = dri2InvalidateDrawable,
};


static int
mystQueryRendererInteger( __DRIscreen *psp, int param, unsigned int *value )
{
   mystScreenPrivate *screen = (mystScreenPrivate *) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = 0x102b;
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
      value[0] = 0;
      return 0;
   default:
      return driQueryRendererIntegerCommon( psp, param, value );
   }
}

static int
mystQueryRendererString( __DRIscreen *psp, int param, const char **value )
{
   mystScreenPrivate *screen = (mystScreenPrivate *) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = "Matrox";
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = mystGetRendererString( screen );
      return 0;
   default:
      return -1;
   }
}

static const __DRI2rendererQueryExtension mystRendererQueryExtension = {
   .base = { __DRI2_RENDERER_QUERY, 1 },

   .queryInteger        = mystQueryRendererInteger,
   .queryString         = mystQueryRendererString
};


static const __DRIextension *mystScreenExtensions[] = {
    &dri2ConfigQueryExtension.base,
    &mystFlushExtension.base,
    &mystRendererQueryExtension.base,
    &dri2NoErrorExtension.base,
    NULL
};


static void
mystDestroyScreen( __DRIscreen *sPriv )
{
   mystScreenPrivate *mystScreen = (mystScreenPrivate *) sPriv->driverPrivate;

   if (!mystScreen)
      return;

   myst_bo_manager_fini( &mystScreen->bom );
   driDestroyOptionInfo( &mystScreen->optionCache );

   free( mystScreen );
   sPriv->driverPrivate = NULL;
}


static const __DRIconfig **
mystInitScreen( __DRIscreen *sPriv )
{
   mystScreenPrivate *mystScreen;
   uint64_t value;

   MYST_DEBUG = parse_debug_string( getenv( "MYST_DEBUG" ), debug_control );

   mystScreen = calloc( 1, sizeof(*mystScreen) );
   if (!mystScreen)
      return NULL;

   mystScreen->sPriv = sPriv;
   sPriv->driverPrivate = mystScreen;

   if (mystGetParam( sPriv->fd, MGA_PARAM_CARD_TYPE, &value )) {
      fprintf( stderr, "mystique: kernel driver without DRI2 support\n" );
      goto fail;
   }
   mystScreen->chipset = value;

   if (mystScreen->chipset != MGA_CARD_TYPE_1064SG &&
       mystScreen->chipset != MGA_CARD_TYPE_2164W) {
      fprintf( stderr, "mystique: unsupported chipset %u\n",
	       mystScreen->chipset );
      goto fail;
   }

   if (mystGetParam( sPriv->fd, MGA_PARAM_VRAM_SIZE, &mystScreen->vram_size ))
      goto fail;

   if (mystGetParam( sPriv->fd, MGA_PARAM_VRAM_AVAIL,
		     &mystScreen->vram_avail ) || !mystScreen->vram_avail)
      mystScreen->vram_avail = mystScreen->vram_size;

   if (mystGetParam( sPriv->fd, MGA_PARAM_APERTURE_SWAP, &value ) == 0)
      mystScreen->aperture_swap = value;

   if (!myst_bo_manager_init( &mystScreen->bom, sPriv->fd ))
      goto fail;

   driParseOptionInfo( &mystScreen->optionCache, myst_driconf,
		       ARRAY_SIZE(myst_driconf) );

   sPriv->extensions = mystScreenExtensions;
   sPriv->max_gl_compat_version = 13;

   return mystFillInModes();

fail:
   free( mystScreen );
   sPriv->driverPrivate = NULL;
   return NULL;
}


static GLboolean
mystCreateContext( gl_api api,
		   const struct gl_config *mesaVis,
		   __DRIcontext *driContextPriv,
		   const struct __DriverContextConfig *ctx_config,
		   unsigned *error,
		   void *sharedContextPrivate )
{
   struct gl_context *ctx, *shareCtx;
   mystContextPtr mmesa;
   __DRIscreen *sPriv = driContextPriv->driScreenPriv;
   mystScreenPrivate *mystScreen = (mystScreenPrivate *)sPriv->driverPrivate;
   struct dd_function_table functions;

   if (ctx_config->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
      *error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
      return GL_FALSE;
   }

   if (ctx_config->attribute_mask) {
      *error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
      return GL_FALSE;
   }

   mmesa = align_calloc( sizeof(*mmesa), 16 );
   if (!mmesa) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   mmesa->mystScreen = mystScreen;
   mmesa->driContext = driContextPriv;
   mmesa->max_tex_level = MYST_MAX_TEXTURE_LEVEL;

   driParseConfigFiles( &mmesa->optionCache, &mystScreen->optionCache,
			sPriv->myNum, "mystique", NULL, NULL, NULL, 0, NULL, 0 );

   _mesa_init_driver_functions( &functions );
   _tnl_init_driver_draw_function( &functions );
   mystInitDriverFuncs( &functions );
   mystInitBitmapFuncs( &functions );
   mystInitTextureFuncs( &functions );
   mystInitIoctlFuncs( &functions );
   mystInitRenderbufferFuncs( &functions );

   if (sharedContextPrivate)
      shareCtx = &((mystContextPtr) sharedContextPrivate)->glCtx;
   else
      shareCtx = NULL;

   if (!_mesa_initialize_context( &mmesa->glCtx, api, mesaVis, shareCtx,
				  &functions )) {
      driDestroyOptionCache( &mmesa->optionCache );
      align_free( mmesa );
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   ctx = &mmesa->glCtx;
   driContextPriv->driverPrivate = mmesa;
   driContextSetFlags( ctx, ctx_config->flags );

   _mesa_meta_init( ctx );

   /* One texture unit, pitches up to 1024 texels; a maximal RGB565
    * texture fits into half of the video memory beside the scanout
    */
   while (mmesa->max_tex_level > 6 &&
	  (2ull << (2 * mmesa->max_tex_level)) > mystScreen->vram_avail / 2)
      mmesa->max_tex_level--;
   ctx->Const.MaxTextureUnits = 1;
   ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits = 1;
   ctx->Const.MaxTextureCoordUnits = 1;
   ctx->Const.MaxCombinedTextureImageUnits = 1;
   ctx->Const.MaxTextureSize = 1 << mmesa->max_tex_level;
   ctx->Const.MaxTextureRectSize = 1 << mmesa->max_tex_level;
   ctx->Const.Max3DTextureLevels = 9;
   ctx->Const.StripTextureBorder = GL_TRUE;

   ctx->Const.MinLineWidth = 1.0;
   ctx->Const.MinLineWidthAA = 1.0;
   ctx->Const.MaxLineWidth = 10.0;
   ctx->Const.MaxLineWidthAA = 10.0;
   ctx->Const.LineWidthGranularity = 1.0;

   /* Window coordinates stay in the 16 bit edge registers */
   ctx->Const.MaxViewportWidth = 2048;
   ctx->Const.MaxViewportHeight = 2048;

   ctx->Const.MaxDrawBuffers = 1;
   ctx->Const.MaxColorAttachments = 1;
   ctx->Const.MaxRenderbufferSize = 2048;

   mmesa->texture_depth = driQueryOptioni( &mmesa->optionCache,
					   "texture_depth" );
   if (mmesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_FB)
      mmesa->texture_depth = mesaVis->rgbBits >= 24 ?
	 DRI_CONF_TEXTURE_DEPTH_32 : DRI_CONF_TEXTURE_DEPTH_16;

   mmesa->alpha_stipple = driQueryOptionb( &mmesa->optionCache, "alpha_stipple" );
   mmesa->blend_stipple = driQueryOptionb( &mmesa->optionCache,
					   "blend_stipple" );

   _swrast_CreateContext( ctx );
   _vbo_CreateContext( ctx, false );
   _tnl_CreateContext( ctx );
   _swsetup_CreateContext( ctx );

   /* Fog coordinates per vertex: swrast fogs per fragment, the hardware
    * path takes the factors into the vertex colors (myst_fog.c)
    */
   _swrast_allow_pixel_fog( ctx, GL_TRUE );
   _swrast_allow_vertex_fog( ctx, GL_FALSE );
   _tnl_allow_pixel_fog( ctx, GL_TRUE );
   _tnl_allow_vertex_fog( ctx, GL_FALSE );
   _tnl_destroy_pipeline( ctx );
   _tnl_install_pipeline( ctx, myst_pipeline );

   ctx->Extensions.NV_texture_rectangle = true;

   mystInitStateFuncs( ctx );
   mystInitSpanFuncs( ctx );
   mystInitTriFuncs( ctx );

   mystInitVB( ctx );
   mystInitState( mmesa );

   myst_cmdbuf_init( &mmesa->cmdbuf );
   mmesa->vb_size = MYST_VB_DWORDS;
   mmesa->vb = malloc( mmesa->vb_size * sizeof(GLuint) );
   mmesa->sync_bo = myst_bo_create( &mystScreen->bom, 4096,
				    MGA_GEM_DOMAIN_VRAM );
   if (!mmesa->vb || !mmesa->sync_bo) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      goto fail;
   }

   if (driQueryOptionb( &mmesa->optionCache, "no_rast" )) {
      fprintf( stderr, "disabling 3D acceleration\n" );
      FALLBACK( ctx, MYST_FALLBACK_DISABLE, 1 );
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
   myst_bo_unref( mmesa->sync_bo );
   myst_cmdbuf_fini( &mmesa->cmdbuf );
   free( mmesa->vb );
   driDestroyOptionCache( &mmesa->optionCache );
   align_free( mmesa );
   return GL_FALSE;
}

static void
mystDestroyContext( __DRIcontext *driContextPriv )
{
   mystContextPtr mmesa = (mystContextPtr) driContextPriv->driverPrivate;
   GET_CURRENT_CONTEXT(cur);
   struct gl_context *ctx;
   unsigned i;

   if (!mmesa)
      return;

   ctx = &mmesa->glCtx;

   mystFlushCmdBuf( mmesa );

   _mesa_meta_free( ctx );

   if (cur == ctx)
      _mesa_make_current( NULL, NULL, NULL );

   _swsetup_DestroyContext( ctx );
   _tnl_DestroyContext( ctx );
   _vbo_DestroyContext( ctx );
   _swrast_DestroyContext( ctx );

   mystFreeVB( ctx );

   _mesa_free_context_data( ctx, true );

   mystTexBoCacheFini( mmesa );
   myst_cmdbuf_fini( &mmesa->cmdbuf );
   myst_bo_unref( mmesa->sync_bo );
   for (i = 0; i < 2; i++)
      myst_bo_unref( mmesa->throttle_bo[i] );
   free( mmesa->vb );

   driDestroyOptionCache( &mmesa->optionCache );

   align_free( mmesa );
   driContextPriv->driverPrivate = NULL;
}


/**
 * Create the Mesa framebuffer and renderbuffers for a given window/drawable.
 */
static GLboolean
mystCreateBuffer( __DRIscreen *driScrnPriv,
		  __DRIdrawable *driDrawPriv,
		  const struct gl_config *mesaVis,
		  GLboolean isPixmap )
{
   struct myst_framebuffer *mfb;
   mesa_format rgbFormat;

   if (isPixmap)
      return GL_FALSE; /* not implemented */

   mfb = CALLOC_STRUCT( myst_framebuffer );
   if (!mfb)
      return GL_FALSE;

   _mesa_initialize_window_framebuffer( &mfb->base, mesaVis );

   rgbFormat = mesaVis->redBits == 5 ? MESA_FORMAT_B5G6R5_UNORM :
	       MESA_FORMAT_B8G8R8X8_UNORM;

   mfb->color_rb[0] = myst_create_renderbuffer( rgbFormat, driDrawPriv );
   _mesa_attach_and_own_rb( &mfb->base, BUFFER_FRONT_LEFT,
			    &mfb->color_rb[0]->base.Base );

   if (mesaVis->doubleBufferMode) {
      mfb->color_rb[1] = myst_create_renderbuffer( rgbFormat, driDrawPriv );
      _mesa_attach_and_own_rb( &mfb->base, BUFFER_BACK_LEFT,
			       &mfb->color_rb[1]->base.Base );
   }

   /* The depth buffer is allocated by the driver with the color pitch */
   if (mesaVis->depthBits == 16) {
      mfb->depth_rb = myst_create_renderbuffer( MESA_FORMAT_Z_UNORM16,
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
mystDestroyBuffer( __DRIdrawable *driDrawPriv )
{
   _mesa_reference_framebuffer((struct gl_framebuffer **)(&(driDrawPriv->driverPrivate)), NULL);
}


static unsigned
myst_bits_per_pixel( const struct myst_renderbuffer *rb )
{
   return _mesa_get_format_bytes( rb->base.Base.Format ) * 8;
}

/**
 * Fetch the color buffers from the window system and allocate a depth
 * buffer with the pitch of the color buffers.
 */
void
myst_update_renderbuffers( __DRIcontext *context, __DRIdrawable *drawable )
{
   __DRIscreen *screen = context->driScreenPriv;
   mystContextPtr mmesa = (mystContextPtr) context->driverPrivate;
   mystScreenPrivate *mystScreen = mmesa->mystScreen;
   struct myst_framebuffer *mfb = drawable->driverPrivate;
   struct myst_renderbuffer *crb, *drb = mfb->depth_rb;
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
   if (mmesa->front_buffer_dirty)
      mmesa->glCtx.Driver.Flush( &mmesa->glCtx, 0 );

   FLUSH_BATCH( mmesa );

   if (mfb->color_rb[0] &&
       (_mesa_is_front_buffer_drawing(&mfb->base) ||
	_mesa_is_front_buffer_reading(&mfb->base) || !mfb->color_rb[1])) {
      attachments[i++] = __DRI_BUFFER_FRONT_LEFT;
      attachments[i++] = myst_bits_per_pixel(mfb->color_rb[0]);
   }

   if (mfb->color_rb[1]) {
      attachments[i++] = __DRI_BUFFER_BACK_LEFT;
      attachments[i++] = myst_bits_per_pixel(mfb->color_rb[1]);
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
      struct myst_renderbuffer *rb;
      struct myst_bo *bo;

      switch (buffers[i].attachment) {
      case __DRI_BUFFER_FRONT_LEFT:
      case __DRI_BUFFER_FAKE_FRONT_LEFT:
	 rb = mfb->color_rb[0];
	 break;
      case __DRI_BUFFER_BACK_LEFT:
	 rb = mfb->color_rb[1];
	 break;
      default:
	 fprintf(stderr, "mystique: unhandled buffer attachment %d\n",
		 buffers[i].attachment);
	 continue;
      }

      if (rb == NULL)
	 continue;

      rb->pitch = buffers[i].pitch;
      rb->cpp = buffers[i].cpp;

      if (rb->bo && rb->bo->name == buffers[i].name)
	 continue;

      if (MYST_DEBUG & DEBUG_VERBOSE_DRI)
	 fprintf(stderr, "attaching buffer %d, at %d, cpp %d, pitch %d\n",
		 buffers[i].name, buffers[i].attachment,
		 buffers[i].cpp, buffers[i].pitch);

      bo = myst_bo_open_name( &mystScreen->bom, buffers[i].name );
      myst_bo_reference( &rb->bo, bo );
      myst_bo_unref( bo );
   }

   /* The depth buffer shares the PITCH register with the color buffer */
   crb = mfb->color_rb[1] ? mfb->color_rb[1] : mfb->color_rb[0];
   if (drb && crb && crb->bo && crb->cpp && drawable->h > 0) {
      const unsigned pitch = crb->pitch / crb->cpp * drb->cpp;
      const uint64_t size = (uint64_t) pitch * drawable->h;

      if (!drb->bo || drb->pitch != pitch || drb->bo->size < size) {
	 struct myst_bo *bo = myst_bo_create( &mystScreen->bom,
					      ALIGN(size, 4096),
					      MGA_GEM_DOMAIN_VRAM );
	 myst_bo_reference( &drb->bo, bo );
	 myst_bo_unref( bo );
	 drb->pitch = pitch;
      }
   }

   mmesa->dirty |= MYST_UPLOAD_ALL;
   driUpdateFramebufferSize( &mmesa->glCtx, drawable );
}

/*
 * Check if drawable has been invalidated by dri2InvalidateDrawable().
 * Update renderbuffers if so. This prevents a client from accessing
 * a backbuffer that has a swap pending but not yet completed.
 */
void
mystPrepareRender( mystContextPtr mmesa )
{
   __DRIcontext *driContext = mmesa->driContext;
   __DRIdrawable *drawable;
   __DRIscreen *screen = driContext->driScreenPriv;

   if (!screen->dri2.loader)
      return;

   drawable = driContext->driDrawablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 myst_update_renderbuffers( driContext, drawable );

      mystUpdateDrawBuffer( &mmesa->glCtx );
      driContext->dri2.draw_stamp = drawable->dri2.stamp;
   }

   drawable = driContext->driReadablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 myst_update_renderbuffers( driContext, drawable );
      driContext->dri2.read_stamp = drawable->dri2.stamp;
   }
}


static GLboolean
mystUnbindContext( __DRIcontext *driContextPriv )
{
   _mesa_make_current( NULL, NULL, NULL );
   return GL_TRUE;
}

static GLboolean
mystMakeCurrent( __DRIcontext *driContextPriv,
		 __DRIdrawable *driDrawPriv,
		 __DRIdrawable *driReadPriv )
{
   GET_CURRENT_CONTEXT(curCtx);
   struct gl_framebuffer *drfb, *readfb;
   mystContextPtr mmesa;

   mmesa = driContextPriv ? (mystContextPtr) driContextPriv->driverPrivate
			  : NULL;

   /* Pending commands to the previous context are flushed before it is
    * released.
    */
   if (curCtx && (mystContextPtr) curCtx != mmesa)
      _mesa_flush( curCtx );

   if (!mmesa) {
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
      myst_update_renderbuffers( driContextPriv, driDrawPriv );
      driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
   }
   if (driReadPriv && driDrawPriv != driReadPriv) {
      myst_update_renderbuffers( driContextPriv, driReadPriv );
      driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
   }

   _mesa_make_current( &mmesa->glCtx, drfb, readfb );
   _mesa_update_state( &mmesa->glCtx );
   mystUpdateDrawBuffer( &mmesa->glCtx );

   return GL_TRUE;
}


static const struct __DriverAPIRec myst_driver_api = {
   .InitScreen      = mystInitScreen,
   .DestroyScreen   = mystDestroyScreen,
   .CreateContext   = mystCreateContext,
   .DestroyContext  = mystDestroyContext,
   .CreateBuffer    = mystCreateBuffer,
   .DestroyBuffer   = mystDestroyBuffer,
   .MakeCurrent     = mystMakeCurrent,
   .UnbindContext   = mystUnbindContext,
};

static const struct __DRIDriverVtableExtensionRec myst_vtable = {
   .base = { __DRI_DRIVER_VTABLE, 1 },
   .vtable = &myst_driver_api,
};

/* This is the table of extensions that the loader will dlsym() for. */
static const __DRIextension *myst_driver_extensions[] = {
    &driCoreExtension.base,
    &driDRI2Extension.base,
    &myst_config_options.base,
    &myst_vtable.base,
    NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_mystique(void)
{
   globalDriverAPI = &myst_driver_api;

   return myst_driver_extensions;
}
