/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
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
 * GARETH HUGHES BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *	Leif Delgass <ldelgass@retinalburn.net>
 *	José Fonseca <j_r_fonseca@yahoo.co.uk>
 */

#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/api_exec.h"
#include "main/context.h"
#include "main/extensions.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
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

#include "mach64_context.h"
#include "mach64_ioctl.h"
#include "mach64_dd.h"
#include "mach64_span.h"
#include "mach64_state.h"
#include "mach64_tex.h"
#include "mach64_tris.h"
#include "mach64_vb.h"

#include "utils.h"

#ifndef MACH64_DEBUG
int MACH64_DEBUG = (0);
#endif

static const struct debug_control debug_control[] =
{
    { "sync",   DEBUG_ALWAYS_SYNC },
    { "api",    DEBUG_VERBOSE_API },
    { "msg",    DEBUG_VERBOSE_MSG },
    { "lru",    DEBUG_VERBOSE_LRU },
    { "dri",    DEBUG_VERBOSE_DRI },
    { "ioctl",  DEBUG_VERBOSE_IOCTL },
    { "prims",  DEBUG_VERBOSE_PRIMS },
    { "count",  DEBUG_VERBOSE_COUNT },
    { "nowait", DEBUG_NOWAIT },
    { "fall",   DEBUG_VERBOSE_FALLBACK },
    { NULL,    0 }
};


/* Create the device specific context.
  */
GLboolean mach64CreateContext( gl_api api,
			       const struct gl_config *glVisual,
			       __DRIcontext *driContextPriv,
			       const struct __DriverContextConfig *ctx_config,
			       unsigned *error,
			       void *sharedContextPrivate )
{
   struct gl_context *ctx, *shareCtx;
   __DRIscreen *driScreen = driContextPriv->driScreenPriv;
   struct dd_function_table functions;
   mach64ContextPtr mmesa;
   mach64ScreenPtr mach64Screen;

#if DO_DEBUG
   MACH64_DEBUG = parse_debug_string(getenv("MACH64_DEBUG"), debug_control);
#endif

   if (ctx_config->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
      *error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
      return GL_FALSE;
   }

   if (ctx_config->attribute_mask) {
      *error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
      return GL_FALSE;
   }

   /* Allocate the mach64 context */
   mmesa = align_calloc( sizeof(*mmesa), 16 );
   if ( !mmesa ) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   mach64Screen = mmesa->mach64Screen = (mach64ScreenPtr)driScreen->driverPrivate;
   mmesa->driContext = driContextPriv;

   /* Parse configuration files */
   driParseConfigFiles( &mmesa->optionCache, &mach64Screen->optionCache,
			driScreen->myNum, "mach64", NULL, NULL, NULL, 0,
			NULL, 0 );

   /* Init default driver functions then plug in our Mach64-specific functions
    * (the texture functions are especially important)
    */
   _mesa_init_driver_functions( &functions );
   _tnl_init_driver_draw_function( &functions );
   mach64InitDriverFuncs( &functions );
   mach64InitIoctlFuncs( &functions );
   mach64InitTextureFuncs( &functions );
   mach64InitRenderbufferFuncs( &functions );

   /* Allocate the Mesa context */
   if (sharedContextPrivate)
      shareCtx = &((mach64ContextPtr) sharedContextPrivate)->glCtx;
   else
      shareCtx = NULL;

   if (!_mesa_initialize_context( &mmesa->glCtx, api, glVisual, shareCtx,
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

   mmesa->cpp = glVisual->rgbBits > 16 ? 4 : 2;

   mmesa->CurrentTexObj[0] = NULL;
   mmesa->CurrentTexObj[1] = NULL;

   mmesa->RenderIndex = -1;		/* Impossible value */
   mmesa->num_verts = 0;
   mmesa->new_state = MACH64_NEW_ALL;
   mmesa->dirty = MACH64_UPLOAD_ALL;

   /* Only the base level of up to 1024x1024 texels is used, both textures
    * must be in video or AGP memory at once.
    */
   ctx->Const.MaxTextureUnits = 2;
   ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits = 2;
   ctx->Const.MaxTextureCoordUnits = 2;
   ctx->Const.MaxCombinedTextureImageUnits = 2;
   ctx->Const.MaxTextureSize = 1024;
   ctx->Const.Max3DTextureLevels = 9;	/* swrast, GL 1.2 needs 16 */
   ctx->Const.MaxCubeTextureLevels = 1;
   ctx->Const.StripTextureBorder = GL_TRUE;

   ctx->Const.MaxDrawBuffers = 1;
   ctx->Const.MaxColorAttachments = 1;
   ctx->Const.MaxRenderbufferSize = 4088;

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

   mach64InitVB( ctx );
   mach64InitTriFuncs( ctx );
   mach64DDInitStateFuncs( ctx );
   mach64DDInitSpanFuncs( ctx );
   mach64DDInitState( mmesa );

   mach64_cmdbuf_init( &mmesa->cmdbuf );
   mmesa->vert_total = mach64Screen->vertex_max;
   mmesa->vert_used = 0;
   mmesa->vert_buf = malloc( mmesa->vert_total );
   mmesa->sync_bo = mach64_bo_create( &mach64Screen->bom, 4096,
				      MACH64_GEM_DOMAIN_VRAM );
   if ( !mmesa->verts || !mmesa->vert_buf || !mmesa->sync_bo ) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      goto fail;
   }

   if (driQueryOptionb(&mmesa->optionCache, "no_rast")) {
      fprintf(stderr, "disabling 3D acceleration\n");
      FALLBACK(mmesa, MACH64_FALLBACK_DISABLE, 1);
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
   mach64FreeVB( ctx );
   _mesa_meta_free( ctx );
   _mesa_free_context_data( ctx, true );
   mach64_bo_unref( mmesa->sync_bo );
   mach64_cmdbuf_fini( &mmesa->cmdbuf );
   free( mmesa->vert_buf );
   driDestroyOptionCache( &mmesa->optionCache );
   align_free( mmesa );
   return GL_FALSE;
}

/* Destroy the device specific context.
 */
void mach64DestroyContext( __DRIcontext *driContextPriv  )
{
   mach64ContextPtr mmesa = (mach64ContextPtr) driContextPriv->driverPrivate;
   GET_CURRENT_CONTEXT(cur);
   struct gl_context *ctx;
   unsigned i;

   assert(mmesa);  /* should never be null */
   if ( !mmesa )
      return;

   ctx = &mmesa->glCtx;

   mach64FlushCmdBuf( mmesa );

   _mesa_meta_free( ctx );

   if (cur == ctx)
      _mesa_make_current( NULL, NULL, NULL );

   _swsetup_DestroyContext( ctx );
   _tnl_DestroyContext( ctx );
   _vbo_DestroyContext( ctx );
   _swrast_DestroyContext( ctx );

   mach64FreeVB( ctx );

   /* free the Mesa context data */
   _mesa_free_context_data( ctx, true );

   mach64_cmdbuf_fini( &mmesa->cmdbuf );
   mach64_bo_unref( mmesa->sync_bo );
   for (i = 0; i < 2; i++)
      mach64_bo_unref( mmesa->throttle_bo[i] );
   free( mmesa->vert_buf );

   driDestroyOptionCache( &mmesa->optionCache );

   align_free( mmesa );
   driContextPriv->driverPrivate = NULL;
}


/**
 * Fetch the color buffers from the window system and allocate a depth
 * buffer of the drawable size.
 */
void
mach64_update_renderbuffers( __DRIcontext *context, __DRIdrawable *drawable )
{
   __DRIscreen *screen = context->driScreenPriv;
   mach64ContextPtr mmesa = (mach64ContextPtr) context->driverPrivate;
   mach64ScreenPtr mach64Screen = mmesa->mach64Screen;
   struct mach64_framebuffer *mfb = drawable->driverPrivate;
   struct mach64_renderbuffer *drb = mfb->depth_rb;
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
      attachments[i++] = mfb->color_rb[0]->cpp * 8;
   }

   if (mfb->color_rb[1]) {
      attachments[i++] = __DRI_BUFFER_BACK_LEFT;
      attachments[i++] = mfb->color_rb[1]->cpp * 8;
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
      struct mach64_renderbuffer *rb;
      struct mach64_bo *bo;

      switch (buffers[i].attachment) {
      case __DRI_BUFFER_FRONT_LEFT:
      case __DRI_BUFFER_FAKE_FRONT_LEFT:
	 rb = mfb->color_rb[0];
	 break;
      case __DRI_BUFFER_BACK_LEFT:
	 rb = mfb->color_rb[1];
	 break;
      default:
	 fprintf(stderr, "mach64: unhandled buffer attachment %d\n",
		 buffers[i].attachment);
	 continue;
      }

      if (rb == NULL)
	 continue;

      rb->pitch = buffers[i].pitch;
      rb->cpp = buffers[i].cpp;

      if (rb->bo && rb->bo->name == buffers[i].name)
	 continue;

      if (MACH64_DEBUG & DEBUG_VERBOSE_DRI)
	 fprintf(stderr, "attaching buffer %d, at %d, cpp %d, pitch %d\n",
		 buffers[i].name, buffers[i].attachment,
		 buffers[i].cpp, buffers[i].pitch);

      bo = mach64_bo_open_name( &mach64Screen->bom, buffers[i].name );
      mach64_bo_reference( &rb->bo, bo );
      mach64_bo_unref( bo );
   }

   /* The depth buffer has its own pitch, a multiple of 8 pixels */
   if (drb && drawable->w > 0 && drawable->h > 0) {
      const unsigned pitch = ALIGN(drawable->w, 32) * drb->cpp;
      const uint64_t size = (uint64_t) pitch * drawable->h;

      if (!drb->bo || drb->pitch != pitch || drb->bo->size < size) {
	 struct mach64_bo *bo = mach64_bo_create( &mach64Screen->bom,
						  ALIGN(size, 4096),
						  MACH64_GEM_DOMAIN_VRAM );
	 mach64_bo_reference( &drb->bo, bo );
	 mach64_bo_unref( bo );
	 drb->pitch = pitch;
      }
   }

   mmesa->dirty |= MACH64_UPLOAD_CONTEXT | MACH64_UPLOAD_CLIPRECTS;
   driUpdateFramebufferSize( &mmesa->glCtx, drawable );
}

/*
 * Check if drawable has been invalidated by dri2InvalidateDrawable().
 * Update renderbuffers if so. This prevents a client from accessing
 * a backbuffer that has a swap pending but not yet completed.
 */
void
mach64PrepareRender( mach64ContextPtr mmesa )
{
   __DRIcontext *driContext = mmesa->driContext;
   __DRIdrawable *drawable;
   __DRIscreen *screen = driContext->driScreenPriv;

   if (!screen->dri2.loader)
      return;

   drawable = driContext->driDrawablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 mach64_update_renderbuffers( driContext, drawable );

      mach64UpdateDrawBuffer( &mmesa->glCtx );
      driContext->dri2.draw_stamp = drawable->dri2.stamp;
   }

   drawable = driContext->driReadablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 mach64_update_renderbuffers( driContext, drawable );
      driContext->dri2.read_stamp = drawable->dri2.stamp;
   }
}


/* Force the context `c' to be the current context and associate with it
 * buffer `b'.
 */
GLboolean
mach64MakeCurrent( __DRIcontext *driContextPriv,
                 __DRIdrawable *driDrawPriv,
                 __DRIdrawable *driReadPriv )
{
   GET_CURRENT_CONTEXT(curCtx);
   struct gl_framebuffer *drfb, *readfb;
   mach64ContextPtr mmesa;

   mmesa = driContextPriv ? (mach64ContextPtr) driContextPriv->driverPrivate
			  : NULL;

   /* Pending commands to the previous context are flushed before it is
    * released.
    */
   if (curCtx && (mach64ContextPtr) curCtx != mmesa)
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
      mach64_update_renderbuffers( driContextPriv, driDrawPriv );
      driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
   }
   if (driReadPriv && driDrawPriv != driReadPriv) {
      mach64_update_renderbuffers( driContextPriv, driReadPriv );
      driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
   }

   mmesa->new_state |= MACH64_NEW_CONTEXT | MACH64_NEW_CLIP;
   mmesa->dirty = MACH64_UPLOAD_ALL;

   _mesa_make_current( &mmesa->glCtx, drfb, readfb );
   _mesa_update_state( &mmesa->glCtx );
   mach64UpdateDrawBuffer( &mmesa->glCtx );

   return GL_TRUE;
}


/* Force the context `c' to be unbound from its buffer.
 */
GLboolean
mach64UnbindContext( __DRIcontext *driContextPriv )
{
   /* Unset current context and dispatch table */
   _mesa_make_current( NULL, NULL, NULL );

   return GL_TRUE;
}
