/*
 * Copyright 1998-2003 VIA Technologies, Inc. All Rights Reserved.
 * Copyright 2001-2003 S3 Graphics, Inc. All Rights Reserved.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sub license,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
 * VIA, S3 GRAPHICS, AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

/**
 * \file savage_xmesa.c
 * Screen and context setup of the DRI2 port on top of the savage GEM/TTM
 * kernel interface.
 */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "main/api_exec.h"
#include "main/context.h"
#include "main/extensions.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/renderbuffer.h"
#include "main/state.h"
#include "main/version.h"
#include "main/vtxfmt.h"
#include "util/u_memory.h"
#include "util/debug.h"
#include "util/driconf.h"

#include "swrast/swrast.h"
#include "swrast/s_renderbuffer.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_pipeline.h"
#include "vbo/vbo.h"

#include "drivers/common/driverfuncs.h"
#include "drivers/common/meta.h"

#include "savagecontext.h"
#include "savagedd.h"
#include "savagestate.h"
#include "savagetex.h"
#include "savagespan.h"
#include "savagetris.h"
#include "savageioctl.h"

#include "utils.h"

#include "GL/internal/dri_interface.h"

/* Vertex dwords collected for one primitive packet */
#define SAVAGE_VB_DWORDS	(32 * 1024)

/* DRI2 buffer flags of the X driver: the buffer object is tiled, the
 * buffer starts at an offset of 2 KiB units into it (page flipping)
 */
#define SAVAGE_DRI2_BUFFER_TILED	0x1
#define SAVAGE_DRI2_BUFFER_OFFSET_SHIFT	8

static const driOptionDescription savage_driconf[] = {
    DRI_CONF_SECTION_QUALITY
        DRI_CONF_TEXTURE_DEPTH(DRI_CONF_TEXTURE_DEPTH_FB)
        DRI_CONF_COLOR_REDUCTION(DRI_CONF_COLOR_REDUCTION_DITHER)
        DRI_CONF_FLOAT_DEPTH(false)
    DRI_CONF_SECTION_END
    DRI_CONF_SECTION_PERFORMANCE
        SAVAGE_ENABLE_FASTPATH(true)
        SAVAGE_VERTEX_DMA(false)
        SAVAGE_SYNC_FRAMES(false)
    DRI_CONF_SECTION_END
    DRI_CONF_SECTION_DEBUG
        DRI_CONF_NO_RAST(false)
    DRI_CONF_SECTION_END
};

static char *
savage_driconf_get_xml(const char *driver_name)
{
   return driGetOptionsXml(savage_driconf, ARRAY_SIZE(savage_driconf));
}

static const __DRIconfigOptionsExtension savage_config_options = {
   .base = { __DRI_CONFIG_OPTIONS, 2 },
   .xml = NULL,
   .getXml = savage_driconf_get_xml,
};

static const struct debug_control debug_control[] =
{
    { "fall",  DEBUG_FALLBACKS },
    { "api",   DEBUG_VERBOSE_API },
    { "tex",   DEBUG_VERBOSE_TEX },
    { "verb",  DEBUG_VERBOSE_MSG },
    { "dma",   DEBUG_DMA },
    { "state", DEBUG_STATE },
    { NULL,    0 }
};
#ifndef SAVAGE_DEBUG
int SAVAGE_DEBUG = 0;
#endif

extern struct tnl_pipeline_stage _savage_texnorm_stage;
extern struct tnl_pipeline_stage _savage_render_stage;

static const struct tnl_pipeline_stage *savage_pipeline[] = {

   &_tnl_vertex_transform_stage,
   &_tnl_normal_transform_stage,
   &_tnl_lighting_stage,
   &_tnl_fog_coordinate_stage,
   &_tnl_texgen_stage,
   &_tnl_texture_transform_stage,
   &_savage_texnorm_stage,
   &_savage_render_stage,
   &_tnl_render_stage,
   0,
};


static int
savageGetParam( int fd, uint32_t param, uint64_t *value )
{
   struct drm_savage_getparam gp;
   int ret;

   memset( &gp, 0, sizeof(gp) );
   gp.param = param;
   ret = drmCommandWriteRead( fd, DRM_SAVAGE_GETPARAM, &gp, sizeof(gp) );
   if (ret == 0)
      *value = gp.value;
   return ret;
}

/* RGB565 with 16 bit depth, (A)RGB8888 with 16 or 24 bit depth, 8 bit stencil */
static const __DRIconfig **
savageFillInModes( void )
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
   static const uint8_t depth16[] = { 0, 16 }, stencil16[] = { 0, 0 };
   static const uint8_t depth32[] = { 0, 16, 24, 24 };
   static const uint8_t stencil32[] = { 0, 0, 0, 8 };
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
savageDRI2Flush( __DRIdrawable *drawable )
{
   savageContextPtr imesa;

   if (!drawable->driContextPriv || !drawable->driContextPriv->driverPrivate)
      return;

   imesa = (savageContextPtr) drawable->driContextPriv->driverPrivate;
   savageFlushFrame( imesa );
   imesa->glCtx.Driver.Flush( &imesa->glCtx, 0 );
}

static const struct __DRI2flushExtensionRec savageFlushExtension = {
   .base = { __DRI2_FLUSH, 3 },

   .flush               = savageDRI2Flush,
   .invalidate          = dri2InvalidateDrawable,
};


static int
savageQueryRendererInteger( __DRIscreen *psp, int param, unsigned int *value )
{
   savageScreenPrivate *screen = (savageScreenPrivate *) psp->driverPrivate;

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
savageQueryRendererString( __DRIscreen *psp, int param, const char **value )
{
   savageScreenPrivate *screen = (savageScreenPrivate *) psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = "S3 Graphics Inc.";
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = savageGetRendererString( screen );
      return 0;
   default:
      return -1;
   }
}

static const __DRI2rendererQueryExtension savageRendererQueryExtension = {
   .base = { __DRI2_RENDERER_QUERY, 1 },

   .queryInteger        = savageQueryRendererInteger,
   .queryString         = savageQueryRendererString
};


static const __DRIextension *savageScreenExtensions[] = {
    &dri2ConfigQueryExtension.base,
    &savageFlushExtension.base,
    &savageRendererQueryExtension.base,
    &dri2NoErrorExtension.base,
    NULL
};


static void
savageDestroyScreen( __DRIscreen *sPriv )
{
   savageScreenPrivate *savageScreen = (savageScreenPrivate *) sPriv->driverPrivate;

   if (!savageScreen)
      return;

   savage_bo_manager_fini( &savageScreen->bom );
   driDestroyOptionInfo( &savageScreen->optionCache );

   free( savageScreen );
   sPriv->driverPrivate = NULL;
}


static const __DRIconfig **
savageInitScreen( __DRIscreen *sPriv )
{
   savageScreenPrivate *savageScreen;
   uint64_t value;

#ifndef SAVAGE_DEBUG
   SAVAGE_DEBUG = parse_debug_string( getenv( "SAVAGE_DEBUG" ),
				      debug_control );
#endif

   savageScreen = calloc( 1, sizeof(*savageScreen) );
   if (!savageScreen)
      return NULL;

   savageScreen->sPriv = sPriv;
   sPriv->driverPrivate = savageScreen;

   if (savageGetParam( sPriv->fd, SAVAGE_PARAM_CHIP_ID, &value )) {
      fprintf( stderr, "savage: kernel driver without DRI2 support\n" );
      goto fail;
   }
   savageScreen->chip = value;

   if (savageGetParam( sPriv->fd, SAVAGE_PARAM_FAMILY, &value ) ||
       value < SAVAGE_FAMILY_SAVAGE3D || value > SAVAGE_FAMILY_SUPERSAVAGE)
      goto fail;
   savageScreen->family = value;

   if (savageGetParam( sPriv->fd, SAVAGE_PARAM_VRAM_SIZE,
		       &savageScreen->vram_size ))
      goto fail;

   if (savageGetParam( sPriv->fd, SAVAGE_PARAM_VRAM_AVAIL,
		       &savageScreen->vram_avail ) ||
       !savageScreen->vram_avail)
      savageScreen->vram_avail = savageScreen->vram_size;

   if (savageGetParam( sPriv->fd, SAVAGE_PARAM_AGP_SIZE, &value ) == 0)
      savageScreen->agp_size = value;

   if (savageGetParam( sPriv->fd, SAVAGE_PARAM_APERTURE_SWAP, &value ) == 0)
      savageScreen->aperture_swap = value;

   if (savageGetParam( sPriv->fd, SAVAGE_PARAM_VERTEX_DMA, &value ) == 0)
      savageScreen->vertex_dma = value != 0;

   if (savageGetParam( sPriv->fd, SAVAGE_PARAM_PRIM_RUNS, &value ) == 0)
      savageScreen->prim_runs = value != 0;

   if (!savage_bo_manager_init( &savageScreen->bom, sPriv->fd ))
      goto fail;

   driParseOptionInfo( &savageScreen->optionCache, savage_driconf,
		       ARRAY_SIZE(savage_driconf) );

   sPriv->extensions = savageScreenExtensions;
   sPriv->max_gl_compat_version = 13;

   return savageFillInModes();

fail:
   free( savageScreen );
   sPriv->driverPrivate = NULL;
   return NULL;
}


static GLboolean
savageCreateContext( gl_api api,
		     const struct gl_config *mesaVis,
		     __DRIcontext *driContextPriv,
		     const struct __DriverContextConfig *ctx_config,
		     unsigned *error,
		     void *sharedContextPrivate )
{
   struct gl_context *ctx, *shareCtx;
   savageContextPtr imesa;
   __DRIscreen *sPriv = driContextPriv->driScreenPriv;
   struct dd_function_table functions;
   savageScreenPrivate *savageScreen = (savageScreenPrivate *)sPriv->driverPrivate;
   const GLboolean isS3D = SAVAGE_FAMILY_IS_S3D(savageScreen->family);

   if (ctx_config->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
      *error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
      return GL_FALSE;
   }

   if (ctx_config->attribute_mask) {
      *error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
      return GL_FALSE;
   }

   imesa = align_calloc( sizeof(*imesa), 16 );
   if (!imesa) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   imesa->savageScreen = savageScreen;
   imesa->driContext = driContextPriv;
   imesa->isS3D = isS3D;

   /* Parse configuration files */
   driParseConfigFiles( &imesa->optionCache, &savageScreen->optionCache,
			sPriv->myNum, "savage", NULL, NULL, NULL, 0, NULL, 0 );

   imesa->float_depth = driQueryOptionb(&imesa->optionCache, "float_depth") &&
       !isS3D;
   imesa->no_rast = driQueryOptionb(&imesa->optionCache, "no_rast");
   imesa->enable_fastpath = driQueryOptionb(&imesa->optionCache,
					    "enable_fastpath");
   imesa->vertex_dma = savageScreen->vertex_dma &&
      driQueryOptionb(&imesa->optionCache, "vertex_dma");
   imesa->sync_frames = driQueryOptionb(&imesa->optionCache, "sync_frames");

   /* Init default driver functions then plug in savage-specific texture
    * functions that are needed as early as during context creation. */
   _mesa_init_driver_functions( &functions );
   _tnl_init_driver_draw_function( &functions );
   savageDDInitDriverFuncs( &functions );
   savageDDInitTextureFuncs( &functions );
   savageDDInitIoctlFuncs( &functions );
   savageInitRenderbufferFuncs( &functions );

   if (sharedContextPrivate)
      shareCtx = &((savageContextPtr) sharedContextPrivate)->glCtx;
   else
      shareCtx = NULL;

   if (!_mesa_initialize_context( &imesa->glCtx, api, mesaVis, shareCtx,
				  &functions )) {
      driDestroyOptionCache( &imesa->optionCache );
      align_free( imesa );
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   ctx = &imesa->glCtx;
   driContextPriv->driverPrivate = imesa;
   driContextSetFlags( ctx, ctx_config->flags );

   _mesa_meta_init( ctx );

   ctx->Const.MaxTextureUnits = isS3D ? 1 : 2;
   ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits =
      ctx->Const.MaxTextureUnits;
   ctx->Const.MaxTextureCoordUnits = ctx->Const.MaxTextureUnits;
   ctx->Const.MaxCombinedTextureImageUnits = ctx->Const.MaxTextureUnits;

   /* 2D textures up to 2048x2048 in hardware, GL 1.2 3D textures up to
    * 256x256x256 through swrast, no cube or rectangle textures
    */
   ctx->Const.MaxTextureSize = 1 << SAVAGE_TEX_MAX_LOG2;
   ctx->Const.Max3DTextureLevels = 9;
   ctx->Const.MaxCubeTextureLevels = 1;
   ctx->Const.StripTextureBorder = GL_TRUE;

   /* Framebuffer objects are drawn by swrast, which handles several
    * color attachment points; one draw buffer */
   ctx->Const.MaxDrawBuffers = 1;
   ctx->Const.MaxColorAttachments = 4;
   ctx->Const.MaxRenderbufferSize = SAVAGE_MAX_TARGET;

   imesa->texture_depth = driQueryOptioni (&imesa->optionCache,
					   "texture_depth");
   if (imesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_FB)
      imesa->texture_depth = ( mesaVis->rgbBits >= 24 ) ?
	 DRI_CONF_TEXTURE_DEPTH_32 : DRI_CONF_TEXTURE_DEPTH_16;

   imesa->hw_stencil = mesaVis->stencilBits && mesaVis->depthBits == 24 &&
      !isS3D;

   /* Uninitialized vertex format. Force setting the vertex state in
    * savageRenderStart.
    */
   imesa->vertex_size = 0;
   imesa->new_state = ~0;
   imesa->NewRenderState = ~0;
   imesa->RenderIndex = ~0;
   imesa->dirty = SAVAGE_UPLOAD_ALL;
   imesa->CurrentTexObj[0] = 0;
   imesa->CurrentTexObj[1] = 0;

   _math_matrix_ctr( &imesa->ViewportMatrix );

   /* Initialize the software rasterizer and helper modules.
    */
   _swrast_CreateContext( ctx );
   _vbo_CreateContext( ctx, false );
   _tnl_CreateContext( ctx );
   _swsetup_CreateContext( ctx );

   /* Install the customized pipeline:
    */
   _tnl_destroy_pipeline( ctx );
   _tnl_install_pipeline( ctx, savage_pipeline );

   /* Configure swrast to match hardware characteristics:
    */
   _tnl_allow_pixel_fog( ctx, GL_FALSE );
   _tnl_allow_vertex_fog( ctx, GL_TRUE );
   _swrast_allow_pixel_fog( ctx, GL_FALSE );
   _swrast_allow_vertex_fog( ctx, GL_TRUE );

   /* The engine has no border color, such textures render in software */
   ctx->Extensions.ARB_texture_border_clamp = true;

   /* The engine samples no depth textures, software renders with them */
   ctx->Extensions.ARB_depth_texture = true;

   /* DXT3 and DXT5 need the Savage4 family, S3_s3tc and DXT1 share the
    * extension flag with them
    */
   if (!isS3D) {
      ctx->Extensions.ANGLE_texture_compression_dxt = true;
      ctx->Extensions.EXT_texture_compression_s3tc = true;
   }

   savageDDInitStateFuncs( ctx );
   savageDDInitSpanFuncs( ctx );
   savageInitTriFuncs( ctx );

   savageDDInitState( imesa );

   savage_cmdbuf_init( &imesa->cmdbuf );
   imesa->vb_size = SAVAGE_VB_DWORDS;
   imesa->vb = malloc( imesa->vb_size * sizeof(GLuint) );
   imesa->sync_bo = savage_bo_create( &savageScreen->bom, 4096,
				      SAVAGE_GEM_DOMAIN_VRAM );
   if (!imesa->vb || !imesa->sync_bo) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      goto fail;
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
   savage_bo_unref( imesa->sync_bo );
   savage_cmdbuf_fini( &imesa->cmdbuf );
   free( imesa->vb );
   driDestroyOptionCache( &imesa->optionCache );
   align_free( imesa );
   return GL_FALSE;
}

static void
savageDestroyContext( __DRIcontext *driContextPriv )
{
   savageContextPtr imesa = (savageContextPtr) driContextPriv->driverPrivate;
   GET_CURRENT_CONTEXT(cur);
   struct gl_context *ctx;
   unsigned i;

   if (!imesa)
      return;

   ctx = &imesa->glCtx;

   savageFlushCmdBuf( imesa );

   _mesa_meta_free( ctx );

   if (cur == ctx)
      _mesa_make_current( NULL, NULL, NULL );

   _swsetup_DestroyContext( ctx );
   _tnl_DestroyContext( ctx );
   _vbo_DestroyContext( ctx );
   _swrast_DestroyContext( ctx );

   _mesa_free_context_data( ctx, true );

   savage_cmdbuf_fini( &imesa->cmdbuf );
   savage_bo_unref( imesa->sync_bo );
   for (i = 0; i < 2; i++)
      savage_bo_unref( imesa->throttle_bo[i] );
   for (i = 0; i < imesa->vring.nr; i++)
      savage_bo_unref( imesa->vring.bo[i] );
   free( imesa->strip_idx );
   free( imesa->vb );

   driDestroyOptionCache( &imesa->optionCache );

   align_free( imesa );
   driContextPriv->driverPrivate = NULL;
}


static GLboolean
savageCreateBuffer( __DRIscreen *driScrnPriv,
		    __DRIdrawable *driDrawPriv,
		    const struct gl_config *mesaVis,
		    GLboolean isPixmap )
{
   savageScreenPrivate *screen = (savageScreenPrivate *) driScrnPriv->driverPrivate;
   const GLboolean hwStencil = mesaVis->stencilBits > 0 &&
      mesaVis->depthBits == 24 && !SAVAGE_FAMILY_IS_S3D(screen->family);
   struct savage_framebuffer *sfb;
   mesa_format rgbFormat;

   if (isPixmap)
      return GL_FALSE; /* not implemented */

   sfb = CALLOC_STRUCT( savage_framebuffer );
   if (!sfb)
      return GL_FALSE;

   _mesa_initialize_window_framebuffer( &sfb->base, mesaVis );

   if (mesaVis->redBits == 5)
      rgbFormat = MESA_FORMAT_B5G6R5_UNORM;
   else if (mesaVis->alphaBits == 0)
      rgbFormat = MESA_FORMAT_B8G8R8X8_UNORM;
   else
      rgbFormat = MESA_FORMAT_B8G8R8A8_UNORM;

   sfb->color_rb[0] = savage_create_renderbuffer( rgbFormat, driDrawPriv );
   _mesa_attach_and_own_rb( &sfb->base, BUFFER_FRONT_LEFT,
			    &sfb->color_rb[0]->base.Base );

   if (mesaVis->doubleBufferMode) {
      sfb->color_rb[1] = savage_create_renderbuffer( rgbFormat, driDrawPriv );
      _mesa_attach_and_own_rb( &sfb->base, BUFFER_BACK_LEFT,
			       &sfb->color_rb[1]->base.Base );
   }

   /* The depth buffer is allocated by the driver, depth in the low 24 bits */
   if (mesaVis->depthBits == 24 && hwStencil) {
      sfb->depth_rb = savage_create_renderbuffer( MESA_FORMAT_Z24_UNORM_S8_UINT,
						  driDrawPriv );
      _mesa_attach_and_own_rb( &sfb->base, BUFFER_DEPTH,
			       &sfb->depth_rb->base.Base );
      _mesa_attach_and_reference_rb( &sfb->base, BUFFER_STENCIL,
				     &sfb->depth_rb->base.Base );
   } else if (mesaVis->depthBits == 24) {
      sfb->depth_rb = savage_create_renderbuffer( MESA_FORMAT_Z24_UNORM_X8_UINT,
						  driDrawPriv );
      _mesa_attach_and_own_rb( &sfb->base, BUFFER_DEPTH,
			       &sfb->depth_rb->base.Base );
   } else if (mesaVis->depthBits == 16) {
      sfb->depth_rb = savage_create_renderbuffer( MESA_FORMAT_Z_UNORM16,
						  driDrawPriv );
      _mesa_attach_and_own_rb( &sfb->base, BUFFER_DEPTH,
			       &sfb->depth_rb->base.Base );
   }

   _swrast_add_soft_renderbuffers( &sfb->base,
				   GL_FALSE, /* color */
				   GL_FALSE, /* depth */
				   mesaVis->stencilBits > 0 && !hwStencil,
				   mesaVis->accumRedBits > 0,
				   GL_FALSE /* alpha */ );

   driDrawPriv->driverPrivate = sfb;
   return GL_TRUE;
}

static void
savageDestroyBuffer( __DRIdrawable *driDrawPriv )
{
   _mesa_reference_framebuffer((struct gl_framebuffer **)(&(driDrawPriv->driverPrivate)), NULL);
}


/**
 * Fetch the color buffers from the window system and allocate a tiled
 * depth buffer of the drawable size.
 */
void
savage_update_renderbuffers( __DRIcontext *context, __DRIdrawable *drawable )
{
   __DRIscreen *screen = context->driScreenPriv;
   savageContextPtr imesa = (savageContextPtr) context->driverPrivate;
   savageScreenPrivate *savageScreen = imesa->savageScreen;
   struct savage_framebuffer *sfb = drawable->driverPrivate;
   struct savage_renderbuffer *drb = sfb->depth_rb;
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
   if (imesa->front_buffer_dirty)
      imesa->glCtx.Driver.Flush( &imesa->glCtx, 0 );

   FLUSH_BATCH( imesa );

   /* Buffers may be replaced or resized, CPU copies are written back */
   for (i = 0; i < 2; i++) {
      savageRenderbufferRelease( imesa, sfb->color_rb[i] );
      if (sfb->color_rb[i])
	 sfb->color_rb[i]->fill_known = GL_FALSE;
   }
   savageRenderbufferRelease( imesa, drb );
   if (drb)
      drb->fill_known = GL_FALSE;
   i = 0;

   if (sfb->color_rb[0] &&
       (_mesa_is_front_buffer_drawing(&sfb->base) ||
	_mesa_is_front_buffer_reading(&sfb->base) || !sfb->color_rb[1])) {
      attachments[i++] = __DRI_BUFFER_FRONT_LEFT;
      attachments[i++] = sfb->color_rb[0]->cpp * 8;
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

   for (i = 0; i < count; i++) {
      struct savage_renderbuffer *rb;
      struct savage_bo *bo;

      switch (buffers[i].attachment) {
      case __DRI_BUFFER_FRONT_LEFT:
      case __DRI_BUFFER_FAKE_FRONT_LEFT:
	 rb = sfb->color_rb[0];
	 break;
      case __DRI_BUFFER_BACK_LEFT:
	 rb = sfb->color_rb[1];
	 break;
      default:
	 fprintf(stderr, "savage: unhandled buffer attachment %d\n",
		 buffers[i].attachment);
	 continue;
      }

      if (rb == NULL)
	 continue;

      rb->pitch = buffers[i].pitch;
      rb->cpp = buffers[i].cpp;
      rb->tiled = (buffers[i].flags & SAVAGE_DRI2_BUFFER_TILED) != 0;
      rb->offset = (buffers[i].flags >> SAVAGE_DRI2_BUFFER_OFFSET_SHIFT) <<
		   11;

      if (rb->bo && rb->bo->name == buffers[i].name)
	 continue;

      if (SAVAGE_DEBUG & DEBUG_VERBOSE_MSG)
	 fprintf(stderr, "attaching buffer %d, at %d, cpp %d, pitch %d%s\n",
		 buffers[i].name, buffers[i].attachment,
		 buffers[i].cpp, buffers[i].pitch,
		 rb->tiled ? ", tiled" : "");

      bo = savage_bo_open_name( &savageScreen->bom, buffers[i].name );
      savage_bo_reference( &rb->bo, bo );
      savage_bo_unref( bo );
   }

   if (drb && drawable->w > 0 && drawable->h > 0) {
      const unsigned pitch = ALIGN(drawable->w * drb->cpp, SAVAGE_TILE_PITCH);
      const uint64_t size = ALIGN((uint64_t) pitch *
				  ALIGN(drawable->h, SAVAGE_TILE_ROWS), 4096);

      /* Beyond the 3D engine limits only software renders to it */
      if (!drb->bo || drb->pitch != pitch || drb->bo->size < size) {
	 struct savage_bo *bo = savage_bo_create( &savageScreen->bom, size,
						  SAVAGE_GEM_DOMAIN_VRAM );
	 savage_bo_reference( &drb->bo, bo );
	 savage_bo_unref( bo );
	 drb->pitch = pitch;
	 drb->tiled = GL_TRUE;
      }
   }

   imesa->dirty |= SAVAGE_UPLOAD_TARGET | SAVAGE_UPLOAD_CLIP;
   driUpdateFramebufferSize( &imesa->glCtx, drawable );
}

/*
 * Check if drawable has been invalidated by dri2InvalidateDrawable().
 * Update renderbuffers if so. This prevents a client from accessing
 * a backbuffer that has a swap pending but not yet completed.
 */
void
savagePrepareRender( savageContextPtr imesa )
{
   __DRIcontext *driContext = imesa->driContext;
   __DRIdrawable *drawable;
   __DRIscreen *screen = driContext->driScreenPriv;

   if (!screen->dri2.loader)
      return;

   drawable = driContext->driDrawablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 savage_update_renderbuffers( driContext, drawable );

      savageUpdateDrawBuffer( &imesa->glCtx );
      driContext->dri2.draw_stamp = drawable->dri2.stamp;
   }

   drawable = driContext->driReadablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 savage_update_renderbuffers( driContext, drawable );
      driContext->dri2.read_stamp = drawable->dri2.stamp;
   }
}


static GLboolean
savageUnbindContext( __DRIcontext *driContextPriv )
{
   _mesa_make_current( NULL, NULL, NULL );
   return GL_TRUE;
}

static GLboolean
savageMakeCurrent( __DRIcontext *driContextPriv,
		   __DRIdrawable *driDrawPriv,
		   __DRIdrawable *driReadPriv )
{
   GET_CURRENT_CONTEXT(curCtx);
   struct gl_framebuffer *drfb, *readfb;
   savageContextPtr imesa;

   imesa = driContextPriv ? (savageContextPtr) driContextPriv->driverPrivate
			  : NULL;

   /* Pending commands to the previous context are flushed before it is
    * released.
    */
   if (curCtx && (savageContextPtr) curCtx != imesa)
      _mesa_flush( curCtx );

   if (!imesa) {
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
      savage_update_renderbuffers( driContextPriv, driDrawPriv );
      driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
   }
   if (driReadPriv && driDrawPriv != driReadPriv) {
      savage_update_renderbuffers( driContextPriv, driReadPriv );
      driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
   }

   _mesa_make_current( &imesa->glCtx, drfb, readfb );
   _mesa_update_state( &imesa->glCtx );
   savageUpdateDrawBuffer( &imesa->glCtx );

   return GL_TRUE;
}


static const struct __DriverAPIRec savage_driver_api = {
   .InitScreen      = savageInitScreen,
   .DestroyScreen   = savageDestroyScreen,
   .CreateContext   = savageCreateContext,
   .DestroyContext  = savageDestroyContext,
   .CreateBuffer    = savageCreateBuffer,
   .DestroyBuffer   = savageDestroyBuffer,
   .MakeCurrent     = savageMakeCurrent,
   .UnbindContext   = savageUnbindContext,
};

static const struct __DRIDriverVtableExtensionRec savage_vtable = {
   .base = { __DRI_DRIVER_VTABLE, 1 },
   .vtable = &savage_driver_api,
};

/* This is the table of extensions that the loader will dlsym() for. */
static const __DRIextension *savage_driver_extensions[] = {
    &driCoreExtension.base,
    &driDRI2Extension.base,
    &savage_config_options.base,
    &savage_vtable.base,
    NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_savage(void)
{
   globalDriverAPI = &savage_driver_api;

   return savage_driver_extensions;
}
