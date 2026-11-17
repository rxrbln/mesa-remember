/*
 * Copyright 2000-2001 VA Linux Systems, Inc.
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
 * VA LINUX SYSTEMS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

/**
 * \file mga_xmesa.c
 * MGA screen and context initialization / creation code.
 *
 * \author Keith Whitwell <keith@tungstengraphics.com>
 */

#include <stdbool.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <xf86drm.h>

#include "drm-uapi/mga_drm.h"
#include "mga_xmesa.h"
#include "main/api_exec.h"
#include "main/context.h"
#include "main/extensions.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/state.h"
#include "main/renderbuffer.h"
#include "main/texobj.h"
#include "main/version.h"
#include "main/vtxfmt.h"
#include "util/u_memory.h"
#include "util/debug.h"

#include "swrast/swrast.h"
#include "swrast/s_renderbuffer.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "vbo/vbo.h"

#include "drivers/common/driverfuncs.h"
#include "drivers/common/meta.h"

#include "mgadd.h"
#include "mgastate.h"
#include "mgatex.h"
#include "mgaspan.h"
#include "mgaioctl.h"
#include "mgatris.h"
#include "mgavb.h"
#include "mga_bitmap.h"

#include "utils.h"

#include "GL/internal/dri_interface.h"

/* MGA configuration
 */
static const driOptionDescription mga_driconf[] = {
    DRI_CONF_SECTION_QUALITY
        DRI_CONF_TEXTURE_DEPTH(DRI_CONF_TEXTURE_DEPTH_FB)
        DRI_CONF_COLOR_REDUCTION(DRI_CONF_COLOR_REDUCTION_DITHER)
        DRI_CONF_OPT_B(combine_scale_approx, true,
                       "G200: GL_COMBINE MODULATE with RGB_SCALE 2 as doubled vertex colors (approximate, fast)")
    DRI_CONF_SECTION_END
    DRI_CONF_SECTION_DEBUG
        DRI_CONF_NO_RAST(false)
        DRI_CONF_OPT_B(vertex_indexed, true,
                       "G200: unclipped triangles as vertex indices by the setup DMA")
        DRI_CONF_OPT_B(setup_pipe_min, true,
                       "G200: WARP setup pipe without the fog and specular the state does not need")
    DRI_CONF_SECTION_END
};

static char *
mga_driconf_get_xml(const char *driver_name)
{
   return driGetOptionsXml(mga_driconf, ARRAY_SIZE(mga_driconf));
}

static const __DRIconfigOptionsExtension mga_config_options = {
   .base = { __DRI_CONFIG_OPTIONS, 2 },
   .xml = NULL,
   .getXml = mga_driconf_get_xml,
};

#ifndef MGA_DEBUG
int MGA_DEBUG = 0;
#endif

static const struct debug_control debug_control[] =
{
    { "fall",  DEBUG_VERBOSE_FALLBACK },
    { "tex",   DEBUG_VERBOSE_TEXTURE },
    { "ioctl", DEBUG_VERBOSE_IOCTL },
    { "verb",  DEBUG_VERBOSE_MSG },
    { "dri",   DEBUG_VERBOSE_DRI },
    { "swbitmap", DEBUG_SW_BITMAP },
    { NULL,    0 }
};


static int
mgaGetParam( int fd, uint32_t param, uint64_t *value )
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


static const __DRIconfig **
mgaFillInModes( void )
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
   /* Depth buffers match the color depth like on the DRI1 driver */
   static const uint8_t depth16[] = { 0, 16 }, stencil16[] = { 0, 0 };
   static const uint8_t depth32[] = { 0, 24, 24 }, stencil32[] = { 0, 0, 8 };
   uint8_t msaa_samples_array[1] = { 0 };
   __DRIconfig **configs = NULL;
   unsigned i;

   for (i = 0; i < ARRAY_SIZE(formats); i++) {
      const GLboolean is16 = formats[i] == MESA_FORMAT_B5G6R5_UNORM;
      __DRIconfig **new_configs;

      new_configs = driCreateConfigs(formats[i],
				     is16 ? depth16 : depth32,
				     is16 ? stencil16 : stencil32,
				     is16 ? ARRAY_SIZE(depth16) : ARRAY_SIZE(depth32),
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
mgaDRI2Flush( __DRIdrawable *drawable )
{
   mgaContextPtr mmesa;

   if (!drawable->driContextPriv || !drawable->driContextPriv->driverPrivate)
      return;

   mmesa = (mgaContextPtr) drawable->driContextPriv->driverPrivate;
   mgaFlushFrame( mmesa );
   mmesa->glCtx.Driver.Flush( &mmesa->glCtx, 0 );
}

static const struct __DRI2flushExtensionRec mgaFlushExtension = {
   .base = { __DRI2_FLUSH, 3 },

   .flush               = mgaDRI2Flush,
   .invalidate          = dri2InvalidateDrawable,
};


static int
mgaQueryRendererInteger( __DRIscreen *psp, int param, unsigned int *value )
{
   mgaScreenPrivate *screen = (mgaScreenPrivate *) psp->driverPrivate;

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
mgaQueryRendererString( __DRIscreen *psp, int param, const char **value )
{
   mgaScreenPrivate *screen = (mgaScreenPrivate *) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = "VA Linux Systems Inc.";
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = mgaGetRendererString( screen );
      return 0;
   default:
      return -1;
   }
}

static const __DRI2rendererQueryExtension mgaRendererQueryExtension = {
   .base = { __DRI2_RENDERER_QUERY, 1 },

   .queryInteger        = mgaQueryRendererInteger,
   .queryString         = mgaQueryRendererString
};


static const __DRIextension *mgaScreenExtensions[] = {
    &dri2ConfigQueryExtension.base,
    &mgaFlushExtension.base,
    &mgaRendererQueryExtension.base,
    &dri2NoErrorExtension.base,
    NULL
};


static void
mgaDestroyScreen( __DRIscreen *sPriv )
{
   mgaScreenPrivate *mgaScreen = (mgaScreenPrivate *) sPriv->driverPrivate;

   if (MGA_DEBUG&DEBUG_VERBOSE_DRI)
      fprintf(stderr, "mgaDestroyScreen\n");

   if (!mgaScreen)
      return;

   mga_bo_manager_fini( &mgaScreen->bom );

   /* free all option information */
   driDestroyOptionInfo( &mgaScreen->optionCache );

   free( mgaScreen );
   sPriv->driverPrivate = NULL;
}


/**
 * This is the driver specific part of the createNewScreen entry point.
 *
 * \return the struct gl_config supported by this driver
 */
static const __DRIconfig **
mgaInitScreen( __DRIscreen *sPriv )
{
   mgaScreenPrivate *mgaScreen;
   uint64_t value;

#if DO_DEBUG
   MGA_DEBUG = parse_debug_string( getenv( "MGA_DEBUG" ), debug_control );
#endif

   mgaScreen = calloc( 1, sizeof(*mgaScreen) );
   if (!mgaScreen)
      return NULL;

   mgaScreen->sPriv = sPriv;
   sPriv->driverPrivate = mgaScreen;

   if (mgaGetParam( sPriv->fd, MGA_PARAM_CARD_TYPE, &value )) {
      fprintf( stderr, "mga: kernel driver without DRI2 support\n" );
      goto fail;
   }
   mgaScreen->chipset = value;

   if (mgaScreen->chipset != MGA_CARD_TYPE_G200 &&
       mgaScreen->chipset != MGA_CARD_TYPE_G400 &&
       mgaScreen->chipset != MGA_CARD_TYPE_G450 &&
       mgaScreen->chipset != MGA_CARD_TYPE_G550) {
      fprintf( stderr, "mga: unrecognized chipset %d\n", mgaScreen->chipset );
      goto fail;
   }

   if (mgaGetParam( sPriv->fd, MGA_PARAM_VRAM_SIZE, &mgaScreen->vram_size ) ||
       mgaGetParam( sPriv->fd, MGA_PARAM_VERTEX_MAX, &value ))
      goto fail;
   mgaScreen->vertex_max = value & ~3;
   mgaScreen->vertex_bo = !mgaGetParam( sPriv->fd, MGA_PARAM_VERTEX_BO, &value ) &&
                          value && mgaScreen->vertex_max <= MGA_VTX_BO_MAX;
   mgaScreen->vertex_bo_size = MGA_VTX_BO_MAX;
   if (mgaScreen->vertex_bo &&
       !mgaGetParam( sPriv->fd, MGA_PARAM_VERTEX_INDEXED, &value ))
      mgaScreen->vertex_indexed = value;

   if (mgaGetParam( sPriv->fd, MGA_PARAM_VRAM_AVAIL, &mgaScreen->vram_avail ) ||
       !mgaScreen->vram_avail)
      mgaScreen->vram_avail = mgaScreen->vram_size;

   if (mgaGetParam( sPriv->fd, MGA_PARAM_SGRAM, &value ) == 0)
      mgaScreen->sgram = value != 0;

   if (mgaGetParam( sPriv->fd, MGA_PARAM_AGP_SIZE, &value ) == 0)
      mgaScreen->agp_size = value;

   if (mgaGetParam( sPriv->fd, MGA_PARAM_APERTURE_SWAP, &value ) == 0)
      mgaScreen->aperture_swap = value;

   if (!mga_bo_manager_init( &mgaScreen->bom, sPriv->fd ))
      goto fail;

   /* parse information in __driConfigOptions */
   driParseOptionInfo( &mgaScreen->optionCache, mga_driconf,
		       ARRAY_SIZE(mga_driconf) );

   sPriv->extensions = mgaScreenExtensions;
   sPriv->max_gl_compat_version = 13;

   return mgaFillInModes();

fail:
   free( mgaScreen );
   sPriv->driverPrivate = NULL;
   return NULL;
}


static GLboolean
mgaCreateContext( gl_api api,
		  const struct gl_config *mesaVis,
		  __DRIcontext *driContextPriv,
		  const struct __DriverContextConfig *ctx_config,
		  unsigned *error,
		  void *sharedContextPrivate )
{
   struct gl_context *ctx, *shareCtx;
   mgaContextPtr mmesa;
   __DRIscreen *sPriv = driContextPriv->driScreenPriv;
   mgaScreenPrivate *mgaScreen = (mgaScreenPrivate *)sPriv->driverPrivate;
   struct dd_function_table functions;

   if (MGA_DEBUG&DEBUG_VERBOSE_DRI)
      fprintf(stderr, "mgaCreateContext\n");

   if (ctx_config->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
      *error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
      return GL_FALSE;
   }

   if (ctx_config->attribute_mask) {
      *error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
      return GL_FALSE;
   }

   /* allocate mga context */
   mmesa = align_calloc( sizeof(*mmesa), 16 );
   if (!mmesa) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   mmesa->mgaScreen = mgaScreen;
   mmesa->driContext = driContextPriv;

   /* Parse configuration files */
   driParseConfigFiles( &mmesa->optionCache, &mgaScreen->optionCache,
			sPriv->myNum, "mga", NULL, NULL, NULL, 0, NULL, 0 );

   /* Init default driver functions then plug in our MGA-specific functions
    * (the texture functions are especially important)
    */
   _mesa_init_driver_functions( &functions );
   _tnl_init_driver_draw_function( &functions );
   mgaInitDriverFuncs( &functions );
   mgaInitTextureFuncs( &functions );
   mgaInitIoctlFuncs( &functions );
   mgaInitBitmapFuncs( &functions );
   mgaInitRenderbufferFuncs( &functions );

   /* Allocate the Mesa context */
   if (sharedContextPrivate)
      shareCtx = &((mgaContextPtr) sharedContextPrivate)->glCtx;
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

   /* Set the maximum texture size small enough that we can guarentee
    * that both texture units can bind a maximal texture and have them
    * on the card at once.
    */
   if ( mgaScreen->chipset == MGA_CARD_TYPE_G200 ) {
      ctx->Const.MaxTextureUnits = 1;
   }
   else {
      ctx->Const.MaxTextureUnits = 2;
   }
   ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits =
      ctx->Const.MaxTextureUnits;
   ctx->Const.MaxTextureCoordUnits = ctx->Const.MaxTextureUnits;
   ctx->Const.MaxCombinedTextureImageUnits = ctx->Const.MaxTextureUnits;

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

   mmesa->texture_depth = driQueryOptioni (&mmesa->optionCache,
					   "texture_depth");
   if (mmesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_FB)
      mmesa->texture_depth = ( mesaVis->rgbBits >= 24 ) ?
	 DRI_CONF_TEXTURE_DEPTH_32 : DRI_CONF_TEXTURE_DEPTH_16;

   /* A full mipmap tree of the largest texture of each unit fits in half
    * the texture memory, rendering needs the rest
    */
   {
      const uint64_t heap = (mgaScreen->vram_avail + mgaScreen->agp_size) / 2 /
                            ctx->Const.MaxTextureUnits;
      const uint64_t cpp = mmesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_32 ? 4 : 2;
      GLuint size = 2048;

      while (size > 256 && (uint64_t) size * size * cpp * 4 / 3 > heap)
         size /= 2;
      ctx->Const.MaxTextureSize = size;
      ctx->Const.MaxTextureRectSize = size;
   }
   /* The G200 has no stencil unit, its Z24S8 mode stores 32 bit depth */
   mmesa->hw_stencil = mesaVis->stencilBits && mesaVis->depthBits == 24 &&
                       mgaScreen->chipset != MGA_CARD_TYPE_G200;
   mmesa->vertex_indexed = driQueryOptionb(&mmesa->optionCache, "vertex_indexed");
   mmesa->setup_pipe_min = driQueryOptionb(&mmesa->optionCache, "setup_pipe_min");
   mmesa->combine_scale_approx = driQueryOptionb(&mmesa->optionCache,
                                                 "combine_scale_approx");

   switch (mesaVis->depthBits) {
   case 16:
      mmesa->depth_clear_mask = 0xffff;
      break;
   case 24:
      if (mmesa->hw_stencil) {
	 mmesa->depth_clear_mask = 0xffffff00;
	 mmesa->stencil_clear_mask = 0x000000ff;
      } else
	 mmesa->depth_clear_mask = ~0;
      break;
   default:
      mmesa->depth_clear_mask = ~0;
      break;
   };

   mmesa->haveHwStipple = GL_FALSE;
   mmesa->RenderIndex = -1;		/* impossible value */
   mmesa->dirty = MGA_UPLOAD_ALL;
   mmesa->CurrentTexObj[0] = 0;
   mmesa->CurrentTexObj[1] = 0;
   mmesa->tmu_source[0] = 0;
   mmesa->tmu_source[1] = 1;

   _math_matrix_ctr( &mmesa->ViewportMatrix );

   /* Initialize the software rasterizer and helper modules.
    */
   _swrast_CreateContext( ctx );
   _vbo_CreateContext( ctx, false );
   _tnl_CreateContext( ctx );
   _swsetup_CreateContext( ctx );

   /* Configure swrast and T&L to match hardware characteristics:
    */
   _swrast_allow_pixel_fog( ctx, GL_FALSE );
   _swrast_allow_vertex_fog( ctx, GL_TRUE );
   _tnl_allow_pixel_fog( ctx, GL_FALSE );
   _tnl_allow_vertex_fog( ctx, GL_TRUE );

   ctx->Extensions.MESA_ycbcr_texture = true;
   ctx->Extensions.NV_texture_rectangle = true;

   if (MGA_IS_G400(mmesa)) {
      ctx->Extensions.ARB_texture_env_combine = true;
      ctx->Extensions.ARB_texture_env_crossbar = true;
      ctx->Extensions.ATI_texture_env_combine3 = true;
   }

   mgaDDInitStateFuncs( ctx );
   mgaDDInitSpanFuncs( ctx );
   mgaDDInitTriFuncs( ctx );

   mgaInitVB( ctx );
   mgaInitState( mmesa );

   mga_cmdbuf_init( &mmesa->cmdbuf );
   mmesa->vb_size = mgaScreen->vertex_max;
   if (!mgaScreen->vertex_bo || !mgaVtxInit( mmesa ))
      mmesa->vb = malloc( mmesa->vb_size );
   mmesa->sync_bo = mga_bo_create( &mgaScreen->bom, 4096,
				   MGA_GEM_DOMAIN_VRAM );
   if (!mmesa->vb || !mmesa->sync_bo) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      goto fail;
   }

   if (driQueryOptionb(&mmesa->optionCache, "no_rast")) {
      fprintf(stderr, "disabling 3D acceleration\n");
      FALLBACK(ctx, MGA_FALLBACK_DISABLE, 1);
   }

   _mesa_override_extensions( ctx );
   _mesa_compute_version( ctx );
   if (ctx->Version < ctx_config->major_version * 10 +
		      ctx_config->minor_version) {
      *error = __DRI_CTX_ERROR_BAD_VERSION;
      goto fail;
   }

   /* Exec table initialization requires the version to be computed */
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
   mga_bo_unref( mmesa->sync_bo );
   mga_cmdbuf_fini( &mmesa->cmdbuf );
   mgaVtxFini( mmesa );
   driDestroyOptionCache( &mmesa->optionCache );
   align_free( mmesa );
   return GL_FALSE;
}

static void
mgaDestroyContext( __DRIcontext *driContextPriv )
{
   mgaContextPtr mmesa = (mgaContextPtr) driContextPriv->driverPrivate;
   GET_CURRENT_CONTEXT(cur);
   struct gl_context *ctx;
   unsigned i;

   if (MGA_DEBUG&DEBUG_VERBOSE_DRI)
      fprintf( stderr, "[%s:%d] mgaDestroyContext start\n",
	       __FILE__, __LINE__ );

   assert(mmesa); /* should never be null */
   if (!mmesa)
      return;

   ctx = &mmesa->glCtx;

   mgaFlushCmdBuf( mmesa );

   _mesa_meta_free( ctx );

   if (cur == ctx)
      _mesa_make_current( NULL, NULL, NULL );

   _swsetup_DestroyContext( ctx );
   _tnl_DestroyContext( ctx );
   _vbo_DestroyContext( ctx );
   _swrast_DestroyContext( ctx );

   mgaFreeVB( ctx );
   _mesa_reference_texobj( &mmesa->colorsum_tex, NULL );

   /* free the Mesa context data */
   _mesa_free_context_data( ctx, true );

   mga_cmdbuf_fini( &mmesa->cmdbuf );
   mga_bo_unref( mmesa->sync_bo );
   for (i = 0; i < 2; i++)
      mga_bo_unref( mmesa->throttle_bo[i] );
   mgaVtxFini( mmesa );

   /* free the option cache */
   driDestroyOptionCache( &mmesa->optionCache );

   align_free( mmesa );
   driContextPriv->driverPrivate = NULL;

   if (MGA_DEBUG&DEBUG_VERBOSE_DRI)
      fprintf( stderr, "[%s:%d] mgaDestroyContext done\n",
	       __FILE__, __LINE__ );
}


/**
 * Create the Mesa framebuffer and renderbuffers for a given window/drawable.
 */
static GLboolean
mgaCreateBuffer( __DRIscreen *driScrnPriv,
                 __DRIdrawable *driDrawPriv,
                 const struct gl_config *mesaVis,
                 GLboolean isPixmap )
{
   const mgaScreenPrivate *screen = driScrnPriv->driverPrivate;
   const GLboolean hwStencil = mesaVis->depthBits == 24 &&
			       screen->chipset != MGA_CARD_TYPE_G200;
   const GLboolean swStencil = mesaVis->stencilBits > 0 && !hwStencil;
   struct mga_framebuffer *mfb;
   mesa_format rgbFormat;

   if (isPixmap)
      return GL_FALSE; /* not implemented */

   mfb = CALLOC_STRUCT( mga_framebuffer );
   if (!mfb)
      return GL_FALSE;

   _mesa_initialize_window_framebuffer( &mfb->base, mesaVis );

   if (mesaVis->redBits == 5)
      rgbFormat = MESA_FORMAT_B5G6R5_UNORM;
   else if (mesaVis->alphaBits == 0)
      rgbFormat = MESA_FORMAT_B8G8R8X8_UNORM;
   else
      rgbFormat = MESA_FORMAT_B8G8R8A8_UNORM;

   mfb->color_rb[0] = mga_create_renderbuffer( rgbFormat, driDrawPriv );
   _mesa_attach_and_own_rb( &mfb->base, BUFFER_FRONT_LEFT,
			    &mfb->color_rb[0]->base.Base );

   if (mesaVis->doubleBufferMode) {
      mfb->color_rb[1] = mga_create_renderbuffer( rgbFormat, driDrawPriv );
      _mesa_attach_and_own_rb( &mfb->base, BUFFER_BACK_LEFT,
			       &mfb->color_rb[1]->base.Base );
   }

   /* Depth/stencil are allocated by the driver with the color pitch */
   if (mesaVis->depthBits == 24 && mesaVis->stencilBits == 8 && hwStencil) {
      mfb->depth_rb = mga_create_renderbuffer( MESA_FORMAT_S8_UINT_Z24_UNORM,
					       driDrawPriv );
      _mesa_attach_and_own_rb( &mfb->base, BUFFER_DEPTH,
			       &mfb->depth_rb->base.Base );
      _mesa_attach_and_reference_rb( &mfb->base, BUFFER_STENCIL,
				     &mfb->depth_rb->base.Base );
   } else if (mesaVis->depthBits == 24) {
      mfb->depth_rb = mga_create_renderbuffer( MESA_FORMAT_X8_UINT_Z24_UNORM,
					       driDrawPriv );
      _mesa_attach_and_own_rb( &mfb->base, BUFFER_DEPTH,
			       &mfb->depth_rb->base.Base );
   } else if (mesaVis->depthBits == 16) {
      mfb->depth_rb = mga_create_renderbuffer( MESA_FORMAT_Z_UNORM16,
					       driDrawPriv );
      _mesa_attach_and_own_rb( &mfb->base, BUFFER_DEPTH,
			       &mfb->depth_rb->base.Base );
   }

   _swrast_add_soft_renderbuffers( &mfb->base,
				   GL_FALSE, /* color */
				   GL_FALSE, /* depth */
				   swStencil,
				   mesaVis->accumRedBits > 0,
				   GL_FALSE /* alpha */ );

   driDrawPriv->driverPrivate = mfb;
   return GL_TRUE;
}


static void
mgaDestroyBuffer( __DRIdrawable *driDrawPriv )
{
   _mesa_reference_framebuffer((struct gl_framebuffer **)(&(driDrawPriv->driverPrivate)), NULL);
}


static unsigned
mga_bits_per_pixel( const struct mga_renderbuffer *rb )
{
   return _mesa_get_format_bytes( rb->base.Base.Format ) * 8;
}

/**
 * Fetch the color buffers from the window system and allocate a depth
 * buffer with the pitch of the color buffers.
 */
void
mga_update_renderbuffers( __DRIcontext *context, __DRIdrawable *drawable )
{
   __DRIscreen *screen = context->driScreenPriv;
   mgaContextPtr mmesa = (mgaContextPtr) context->driverPrivate;
   mgaScreenPrivate *mgaScreen = mmesa->mgaScreen;
   struct mga_framebuffer *mfb = drawable->driverPrivate;
   struct mga_renderbuffer *crb, *drb = mfb->depth_rb;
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
      attachments[i++] = mga_bits_per_pixel(mfb->color_rb[0]);
   }

   if (mfb->color_rb[1]) {
      attachments[i++] = __DRI_BUFFER_BACK_LEFT;
      attachments[i++] = mga_bits_per_pixel(mfb->color_rb[1]);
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
      struct mga_renderbuffer *rb;
      struct mga_bo *bo;

      switch (buffers[i].attachment) {
      case __DRI_BUFFER_FRONT_LEFT:
      case __DRI_BUFFER_FAKE_FRONT_LEFT:
	 rb = mfb->color_rb[0];
	 break;
      case __DRI_BUFFER_BACK_LEFT:
	 rb = mfb->color_rb[1];
	 break;
      default:
	 fprintf(stderr, "mga: unhandled buffer attachment %d\n",
		 buffers[i].attachment);
	 continue;
      }

      if (rb == NULL)
	 continue;

      rb->pitch = buffers[i].pitch;
      rb->cpp = buffers[i].cpp;

      if (rb->bo && rb->bo->name == buffers[i].name)
	 continue;

      if (MGA_DEBUG & DEBUG_VERBOSE_DRI)
	 fprintf(stderr, "attaching buffer %d, at %d, cpp %d, pitch %d\n",
		 buffers[i].name, buffers[i].attachment,
		 buffers[i].cpp, buffers[i].pitch);

      bo = mga_bo_open_name( &mgaScreen->bom, buffers[i].name );
      mga_bo_reference( &rb->bo, bo );
      mga_bo_unref( bo );
   }

   /* The depth buffer shares the PITCH register with the color buffer */
   crb = mfb->color_rb[1] ? mfb->color_rb[1] : mfb->color_rb[0];
   if (drb && crb && crb->bo && crb->cpp && drawable->h > 0) {
      const unsigned pitch = crb->pitch / crb->cpp * drb->cpp;
      const uint64_t size = (uint64_t) pitch * drawable->h;

      if (!drb->bo || drb->pitch != pitch || drb->bo->size < size) {
	 struct mga_bo *bo = mga_bo_create( &mgaScreen->bom,
					    ALIGN(size, 4096),
					    MGA_GEM_DOMAIN_VRAM );
	 mga_bo_reference( &drb->bo, bo );
	 mga_bo_unref( bo );
	 drb->pitch = pitch;
      }
   }

   mmesa->dirty |= MGA_UPLOAD_CONTEXT | MGA_UPLOAD_CLIPRECTS;
   driUpdateFramebufferSize( &mmesa->glCtx, drawable );
}

/*
 * Check if drawable has been invalidated by dri2InvalidateDrawable().
 * Update renderbuffers if so. This prevents a client from accessing
 * a backbuffer that has a swap pending but not yet completed.
 */
void
mgaPrepareRender( mgaContextPtr mmesa )
{
   __DRIcontext *driContext = mmesa->driContext;
   __DRIdrawable *drawable;
   __DRIscreen *screen = driContext->driScreenPriv;

   if (!screen->dri2.loader)
      return;

   drawable = driContext->driDrawablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 mga_update_renderbuffers( driContext, drawable );

      mgaUpdateDrawBuffer( &mmesa->glCtx );
      driContext->dri2.draw_stamp = drawable->dri2.stamp;
   }

   drawable = driContext->driReadablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 mga_update_renderbuffers( driContext, drawable );
      driContext->dri2.read_stamp = drawable->dri2.stamp;
   }
}


static GLboolean
mgaUnbindContext( __DRIcontext *driContextPriv )
{
   /* Unset current context and dispatch table */
   _mesa_make_current( NULL, NULL, NULL );

   return GL_TRUE;
}

static GLboolean
mgaMakeCurrent( __DRIcontext *driContextPriv,
		__DRIdrawable *driDrawPriv,
		__DRIdrawable *driReadPriv )
{
   GET_CURRENT_CONTEXT(curCtx);
   struct gl_framebuffer *drfb, *readfb;
   mgaContextPtr mmesa;

   mmesa = driContextPriv ? (mgaContextPtr) driContextPriv->driverPrivate
			  : NULL;

   /* Pending commands to the previous context are flushed before it is
    * released.
    */
   if (curCtx && (mgaContextPtr) curCtx != mmesa)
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
      mga_update_renderbuffers( driContextPriv, driDrawPriv );
      driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
   }
   if (driReadPriv && driDrawPriv != driReadPriv) {
      mga_update_renderbuffers( driContextPriv, driReadPriv );
      driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
   }

   _mesa_make_current( &mmesa->glCtx, drfb, readfb );
   _mesa_update_state( &mmesa->glCtx );
   mgaUpdateDrawBuffer( &mmesa->glCtx );

   return GL_TRUE;
}


static const struct __DriverAPIRec mga_driver_api = {
   .InitScreen      = mgaInitScreen,
   .DestroyScreen   = mgaDestroyScreen,
   .CreateContext   = mgaCreateContext,
   .DestroyContext  = mgaDestroyContext,
   .CreateBuffer    = mgaCreateBuffer,
   .DestroyBuffer   = mgaDestroyBuffer,
   .MakeCurrent     = mgaMakeCurrent,
   .UnbindContext   = mgaUnbindContext,
};

static const struct __DRIDriverVtableExtensionRec mga_vtable = {
   .base = { __DRI_DRIVER_VTABLE, 1 },
   .vtable = &mga_driver_api,
};

/* This is the table of extensions that the loader will dlsym() for. */
static const __DRIextension *mga_driver_extensions[] = {
    &driCoreExtension.base,
    &driDRI2Extension.base,
    &mga_config_options.base,
    &mga_vtable.base,
    NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_mga(void)
{
   globalDriverAPI = &mga_driver_api;

   return mga_driver_extensions;
}
