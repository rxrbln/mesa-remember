/* -*- mode: c; c-basic-offset: 3 -*-
 *
 * Copyright 2000 VA Linux Systems Inc., Fremont, California.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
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
 * VA LINUX SYSTEMS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF
 * OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/**
 * \file tdfx_context.c
 * Context management functions for 3Dfx hardware.
 *
 * \author Gareth Hughes <gareth@valinux.com> (original rewrite 29 Sep - 1 Oct 2000)
 * \author Brian Paul <brianp@valinux.com>
 * \author Daniel Borca <dborca@users.sourceforge.net> (new fixes 19 Jul 2004)
 */

#include <stdlib.h>
#include <string.h>

#include "tdfx_context.h"
#include "tdfx_dd.h"
#include "tdfx_state.h"
#include "tdfx_vb.h"
#include "tdfx_tex.h"
#include "tdfx_tris.h"
#include "tdfx_render.h"
#include "tdfx_span.h"
#include "tdfx_texman.h"

#include "main/api_exec.h"
#include "main/context.h"
#include "main/extensions.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "main/renderbuffer.h"
#include "main/state.h"
#include "main/version.h"
#include "main/vtxfmt.h"
#include "util/u_memory.h"
#include "util/debug.h"

#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "vbo/vbo.h"

#include "tnl/tnl.h"
#include "tnl/t_pipeline.h"

#include "drivers/common/driverfuncs.h"
#include "drivers/common/meta.h"

#include "utils.h"


static const struct debug_control debug_control[] =
{
    { "dri",   DEBUG_VERBOSE_DRI },
    { "sync",  DEBUG_ALWAYS_SYNC },
    { "api",   DEBUG_VERBOSE_API },
    { "fall",  DEBUG_VERBOSE_FALL },
    { "ioctl", DEBUG_VERBOSE_IOCTL },
    { NULL,    0 }
};


static void tdfxInitVertexFormats( tdfxContextPtr fxMesa )
{
   static const struct {
      FxU32 param;
      FxI32 offset;
   } params[] = {
      { GR_PARAM_XY, TDFX_XY_OFFSET },
      { GR_PARAM_Z, TDFX_Z_OFFSET },
      { GR_PARAM_Q, TDFX_Q_OFFSET },
      { GR_PARAM_PARGB, TDFX_ARGB_OFFSET },
      { GR_PARAM_ST0, TDFX_ST0_OFFSET },
      { GR_PARAM_ST1, TDFX_ST1_OFFSET },
      { GR_PARAM_Q0, TDFX_Q0_OFFSET },
      { GR_PARAM_Q1, TDFX_Q1_OFFSET },
   };
#define P(x) (1 << (x))
   /* parameters per layout, as indices into params[] */
   static const unsigned layouts[TDFX_NUM_LAYOUTS] = {
      [TDFX_LAYOUT_TINY] = P(0) | P(1) | P(3),
      [TDFX_LAYOUT_NOTEX] = P(0) | P(1) | P(2) | P(3),
      [TDFX_LAYOUT_SINGLE] = P(0) | P(1) | P(2) | P(3) | P(4),
      [TDFX_LAYOUT_MULTI] = P(0) | P(1) | P(2) | P(3) | P(4) | P(5),
      [TDFX_LAYOUT_PROJ1] = P(0) | P(1) | P(2) | P(3) | P(4) | P(6),
      [TDFX_LAYOUT_PROJ2] = P(0) | P(1) | P(2) | P(3) | P(4) | P(5) |
                            P(6) | P(7),
   };
#undef P
   unsigned i, j;

   for ( i = 0 ; i < TDFX_NUM_LAYOUTS ; i++ ) {
      struct tdfx_vertex_layout empty;

      memset(&empty, 0, sizeof(empty));
      tdfx_grGlideSetVertexLayout( fxMesa, &empty );
      for ( j = 0 ; j < ARRAY_SIZE(params) ; j++ )
         if ( layouts[i] & (1 << j) )
            tdfx_grVertexLayout( fxMesa, params[j].param, params[j].offset,
                                 GR_PARAM_ENABLE );
      tdfx_grGlideGetVertexLayout( fxMesa, &fxMesa->layout[i] );
   }
}


GLboolean tdfxCreateContext( gl_api api,
			     const struct gl_config *mesaVis,
			     __DRIcontext *driContextPriv,
			     const struct __DriverContextConfig *ctx_config,
			     unsigned *error,
			     void *sharedContextPrivate )
{
   tdfxContextPtr fxMesa;
   struct gl_context *ctx, *shareCtx;
   __DRIscreen *sPriv = driContextPriv->driScreenPriv;
   tdfxScreenPrivate *fxScreen = (tdfxScreenPrivate *) sPriv->driverPrivate;
   struct dd_function_table functions;

   if (ctx_config->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
      *error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
      return GL_FALSE;
   }

   if (ctx_config->attribute_mask) {
      *error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
      return GL_FALSE;
   }

   /* Allocate tdfx context */
   fxMesa = align_calloc( sizeof(tdfxContextRec), 16 );
   if (!fxMesa) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   fxMesa->driContext = driContextPriv;
   fxMesa->fxScreen = fxScreen;

   /* Parse configuration files */
   driParseConfigFiles( &fxMesa->optionCache, &fxScreen->optionCache,
                        sPriv->myNum, "tdfx", NULL, NULL, NULL, 0, NULL, 0 );

   /* Init default driver functions then plug in our tdfx-specific functions
    * (the texture functions are especially important)
    */
   _mesa_init_driver_functions(&functions);
   _tnl_init_driver_draw_function(&functions);
   tdfxDDInitDriverFuncs(mesaVis, &functions);
   tdfxInitTextureFuncs(&functions);
   tdfxInitRenderFuncs(&functions);
   tdfxInitRenderbufferFuncs(&functions);

   /* Allocate the Mesa context */
   if (sharedContextPrivate)
      shareCtx = &((tdfxContextPtr) sharedContextPrivate)->glCtx;
   else
      shareCtx = NULL;

   if (!_mesa_initialize_context( &fxMesa->glCtx, api, mesaVis, shareCtx,
                                  &functions )) {
      driDestroyOptionCache( &fxMesa->optionCache );
      align_free( fxMesa );
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   ctx = &fxMesa->glCtx;
   driContextPriv->driverPrivate = fxMesa;
   driContextSetFlags( ctx, ctx_config->flags );

   _mesa_meta_init( ctx );

   /*JJJ - really?*/
   fxMesa->haveHwAlpha = ( mesaVis->alphaBits &&
                           ((mesaVis->greenBits == 8) ||
                            (mesaVis->depthBits == 0)) );
   fxMesa->haveHwStencil = ( TDFX_IS_NAPALM( fxMesa ) &&
			     mesaVis->stencilBits &&
			     mesaVis->depthBits == 24 );

   fxMesa->new_gl_state = ~0;
   fxMesa->new_state = ~0;
   fxMesa->dirty = ~0;

   fxMesa->haveTwoTMUs = fxScreen->num_tmus > 1 &&
                         !getenv("FX_EMULATE_SINGLE_TMU");
   fxMesa->tmuSrc = TDFX_TMU_NONE;

   ctx->Const.MaxTextureSize = TDFX_IS_NAPALM( fxMesa ) ? 2048 : 256;
   ctx->Const.MaxTextureUnits = fxMesa->haveTwoTMUs ? 2 : 1;
   ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits =
      ctx->Const.MaxTextureUnits;
   ctx->Const.MaxTextureCoordUnits = ctx->Const.MaxTextureUnits;
   ctx->Const.MaxCombinedTextureImageUnits = ctx->Const.MaxTextureUnits;
   ctx->Const.StripTextureBorder = GL_TRUE;

   /* No wide points.
    */
   ctx->Const.MinPointSize = 1.0;
   ctx->Const.MinPointSizeAA = 1.0;
   ctx->Const.MaxPointSize = 1.0;
   ctx->Const.MaxPointSizeAA = 1.0;

   /* Disable wide lines as we can't antialias them correctly in
    * hardware.
    */
   ctx->Const.MinLineWidth = 1.0;
   ctx->Const.MinLineWidthAA = 1.0;
   ctx->Const.MaxLineWidth = 1.0;
   ctx->Const.MaxLineWidthAA = 1.0;
   ctx->Const.LineWidthGranularity = 1.0;

   ctx->Const.MaxDrawBuffers = 1;
   ctx->Const.MaxColorAttachments = 1;
   ctx->Const.MaxRenderbufferSize = 2048;

   /* Initialize the software rasterizer and helper modules.
    */
   _swrast_CreateContext( ctx );
   _vbo_CreateContext( ctx, false );
   _tnl_CreateContext( ctx );
   _swsetup_CreateContext( ctx );

   /* Configure swrast and T&L to match hardware characteristics:
    */
   _swrast_allow_pixel_fog( ctx, GL_TRUE );
   _swrast_allow_vertex_fog( ctx, GL_FALSE );
   _tnl_allow_pixel_fog( ctx, GL_TRUE );
   _tnl_allow_vertex_fog( ctx, GL_FALSE );

   ctx->Extensions.EXT_blend_func_separate = true;
   if ( TDFX_IS_NAPALM( fxMesa ) ) {
      ctx->Extensions.ARB_texture_env_combine = true;
      ctx->Extensions.EXT_blend_equation_separate = true;
   }

   tdfx_cmdbuf_init( &fxMesa->cmdbuf, fxScreen->max_submit );
   tdfx_hw_init( fxMesa, fxScreen->num_tmus, TDFX_IS_NAPALM( fxMesa ) );
   fxMesa->sync_bo = tdfx_bo_create( &fxScreen->bom, 4096,
                                     TDFX_GEM_DOMAIN_VRAM );
   if (!fxMesa->sync_bo || !fxMesa->hw.null_tex) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      goto fail;
   }

   tdfxDDInitSpanFuncs( ctx );
   tdfxDDInitStateFuncs( ctx );
   tdfxDDInitTriFuncs( ctx );
   tdfxInitVB( ctx );
   tdfxInitState( fxMesa );

   fxMesa->Fog.Table = calloc( TDFX_FOG_TABLE_ENTRIES, sizeof(GrFog_t) );
   if (!fxMesa->Fog.Table) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      goto fail;
   }

   tdfxInitVertexFormats( fxMesa );
   FX_grColorMaskv( ctx, true4 );
   tdfx_grDepthBufferMode( fxMesa, ctx->Visual.depthBits > 0 ?
                           GR_DEPTHBUFFER_ZBUFFER : GR_DEPTHBUFFER_DISABLE );

#if DO_DEBUG
   TDFX_DEBUG = parse_debug_string( getenv( "TDFX_DEBUG" ), debug_control );
#endif

   if (driQueryOptionb(&fxMesa->optionCache, "no_rast")) {
      fprintf(stderr, "disabling 3D acceleration\n");
      FALLBACK(fxMesa, TDFX_FALLBACK_DISABLE, 1);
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
   tdfx_bo_unref( fxMesa->sync_bo );
   tdfx_hw_fini( fxMesa );
   tdfx_cmdbuf_fini( &fxMesa->cmdbuf );
   free( fxMesa->Fog.Table );
   driDestroyOptionCache( &fxMesa->optionCache );
   align_free( fxMesa );
   return GL_FALSE;
}


void
tdfxDestroyContext( __DRIcontext *driContextPriv )
{
   tdfxContextPtr fxMesa = (tdfxContextPtr) driContextPriv->driverPrivate;
   GET_CURRENT_CONTEXT(cur);
   struct gl_context *ctx;
   unsigned i;

   if ( TDFX_DEBUG & DEBUG_VERBOSE_DRI ) {
      fprintf( stderr, "%s( %p )\n", __func__, (void *)fxMesa );
   }

   if ( !fxMesa )
      return;

   ctx = &fxMesa->glCtx;
   tdfxFlushCmdBuf( fxMesa );

   _mesa_meta_free( ctx );

   if (cur == ctx)
      _mesa_make_current( NULL, NULL, NULL );

   _swsetup_DestroyContext( ctx );
   _tnl_DestroyContext( ctx );
   _vbo_DestroyContext( ctx );
   _swrast_DestroyContext( ctx );

   tdfxFreeVB( ctx );

   /* Free Mesa context */
   _mesa_free_context_data( ctx, true );

   for ( i = 0 ; i < TDFX_NUM_TMU ; i++ )
      tdfx_bo_reference( &fxMesa->TexSource[i].bo, NULL );
   tdfx_hw_fini( fxMesa );
   tdfx_cmdbuf_fini( &fxMesa->cmdbuf );
   tdfx_bo_unref( fxMesa->sync_bo );
   for ( i = 0 ; i < 2 ; i++ )
      tdfx_bo_unref( fxMesa->throttle_bo[i] );
   free( fxMesa->Fog.Table );

   driDestroyOptionCache( &fxMesa->optionCache );

   /* free the tdfx context */
   align_free( fxMesa );
   driContextPriv->driverPrivate = NULL;
}


static unsigned
tdfx_bits_per_pixel( const struct tdfx_renderbuffer *rb )
{
   return _mesa_get_format_bytes( rb->base.Base.Format ) * 8;
}

/**
 * Fetch the color buffers from the window system and allocate an aux
 * buffer with the pitch of the color buffers.
 */
void
tdfx_update_renderbuffers( __DRIcontext *context, __DRIdrawable *drawable )
{
   __DRIscreen *screen = context->driScreenPriv;
   tdfxContextPtr fxMesa = (tdfxContextPtr) context->driverPrivate;
   tdfxScreenPrivate *fxScreen = fxMesa->fxScreen;
   struct tdfx_framebuffer *tfb = drawable->driverPrivate;
   struct tdfx_renderbuffer *crb, *drb = tfb->depth_rb;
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
   if (fxMesa->front_buffer_dirty)
      fxMesa->glCtx.Driver.Flush( &fxMesa->glCtx, 0 );

   if (tfb->color_rb[0] &&
       (_mesa_is_front_buffer_drawing(&tfb->base) ||
	_mesa_is_front_buffer_reading(&tfb->base) || !tfb->color_rb[1])) {
      attachments[i++] = __DRI_BUFFER_FRONT_LEFT;
      attachments[i++] = tdfx_bits_per_pixel(tfb->color_rb[0]);
   }

   if (tfb->color_rb[1]) {
      attachments[i++] = __DRI_BUFFER_BACK_LEFT;
      attachments[i++] = tdfx_bits_per_pixel(tfb->color_rb[1]);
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
      struct tdfx_renderbuffer *rb;
      struct tdfx_bo *bo;

      switch (buffers[i].attachment) {
      case __DRI_BUFFER_FRONT_LEFT:
      case __DRI_BUFFER_FAKE_FRONT_LEFT:
	 rb = tfb->color_rb[0];
	 break;
      case __DRI_BUFFER_BACK_LEFT:
	 rb = tfb->color_rb[1];
	 break;
      default:
	 fprintf(stderr, "tdfx: unhandled buffer attachment %d\n",
		 buffers[i].attachment);
	 continue;
      }

      if (rb == NULL)
	 continue;

      rb->pitch = buffers[i].pitch;
      rb->cpp = buffers[i].cpp;

      if (rb->bo && rb->bo->name == buffers[i].name)
	 continue;

      if (TDFX_DEBUG & DEBUG_VERBOSE_DRI)
	 fprintf(stderr, "attaching buffer %d, at %d, cpp %d, pitch %d\n",
		 buffers[i].name, buffers[i].attachment,
		 buffers[i].cpp, buffers[i].pitch);

      bo = tdfx_bo_open_name( &fxScreen->bom, buffers[i].name );
      tdfx_bo_reference( &rb->bo, bo );
      tdfx_bo_unref( bo );
   }

   /* The aux buffer is addressed with its own stride, keep the layout of
    * the color buffer like Glide's windowed rendering did
    */
   crb = tfb->color_rb[1] ? tfb->color_rb[1] : tfb->color_rb[0];
   if (drb && crb && crb->bo && crb->cpp && drawable->h > 0) {
      const unsigned pitch = ALIGN(crb->pitch / crb->cpp * drb->cpp, 16);
      const uint64_t size = (uint64_t) pitch * drawable->h;

      if (!drb->bo || drb->pitch != pitch || drb->bo->size < size) {
	 struct tdfx_bo *bo = tdfx_bo_create( &fxScreen->bom,
					      ALIGN(size, 4096),
					      TDFX_GEM_DOMAIN_VRAM );
	 tdfx_bo_reference( &drb->bo, bo );
	 tdfx_bo_unref( bo );
	 drb->pitch = pitch;
      }
   }

   fxMesa->dirty |= TDFX_UPLOAD_RENDER_BUFFER | TDFX_UPLOAD_CLIP;
   fxMesa->new_state |= TDFX_NEW_CLIP | TDFX_NEW_VIEWPORT;
   driUpdateFramebufferSize( &fxMesa->glCtx, drawable );
}

/*
 * Check if drawable has been invalidated by dri2InvalidateDrawable().
 * Update renderbuffers if so. This prevents a client from accessing
 * a backbuffer that has a swap pending but not yet completed.
 */
void
tdfxPrepareRender( tdfxContextPtr fxMesa )
{
   __DRIcontext *driContext = fxMesa->driContext;
   __DRIdrawable *drawable;
   __DRIscreen *screen = driContext->driScreenPriv;

   if (!screen->dri2.loader)
      return;

   drawable = driContext->driDrawablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 tdfx_update_renderbuffers( driContext, drawable );

      tdfxUpdateDrawBuffer( &fxMesa->glCtx );
      driContext->dri2.draw_stamp = drawable->dri2.stamp;
   }

   drawable = driContext->driReadablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 tdfx_update_renderbuffers( driContext, drawable );
      driContext->dri2.read_stamp = drawable->dri2.stamp;
   }
}


GLboolean
tdfxUnbindContext( __DRIcontext *driContextPriv )
{
   /* Unset current context and dispatch table */
   _mesa_make_current( NULL, NULL, NULL );

   return GL_TRUE;
}


GLboolean
tdfxMakeCurrent( __DRIcontext *driContextPriv,
                 __DRIdrawable *driDrawPriv,
                 __DRIdrawable *driReadPriv )
{
   GET_CURRENT_CONTEXT(curCtx);
   struct gl_framebuffer *drfb, *readfb;
   tdfxContextPtr fxMesa;

   if ( TDFX_DEBUG & DEBUG_VERBOSE_DRI ) {
      fprintf( stderr, "%s( %p )\n", __func__, (void *)driContextPriv );
   }

   fxMesa = driContextPriv ? (tdfxContextPtr) driContextPriv->driverPrivate
			   : NULL;

   /* Pending commands to the previous context are flushed before it is
    * released.
    */
   if (curCtx && (tdfxContextPtr) curCtx != fxMesa)
      _mesa_flush( curCtx );

   if (!fxMesa) {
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
      tdfx_update_renderbuffers( driContextPriv, driDrawPriv );
      driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
   }
   if (driReadPriv && driDrawPriv != driReadPriv) {
      tdfx_update_renderbuffers( driContextPriv, driReadPriv );
      driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
   }

   _mesa_make_current( &fxMesa->glCtx, drfb, readfb );
   fxMesa->dirty = ~0;
   _mesa_update_state( &fxMesa->glCtx );
   tdfxUpdateDrawBuffer( &fxMesa->glCtx );

   return GL_TRUE;
}
