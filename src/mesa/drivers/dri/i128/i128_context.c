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

#include "i128_context.h"
#include "i128_ioctl.h"
#include "i128_dd.h"
#include "i128_span.h"
#include "i128_state.h"
#include "i128_tex.h"
#include "i128_tris.h"
#include "i128_vb.h"

#include "utils.h"

/* DRI2 buffer flags of the X driver: the buffer object is the pinned
 * screen reservation, the buffer starts at an offset of 16 byte units into
 * it (page flip images)
 */
#define I128_DRI2_BUFFER_PINNED		0x1
#define I128_DRI2_BUFFER_OFFSET_SHIFT	8

#ifndef I128_DEBUG
int I128_DEBUG = (0);
#endif

static const struct debug_control debug_control[] =
{
    { "sync",   DEBUG_ALWAYS_SYNC },
    { "api",    DEBUG_VERBOSE_API },
    { "msg",    DEBUG_VERBOSE_MSG },
    { "dri",    DEBUG_VERBOSE_DRI },
    { "ioctl",  DEBUG_VERBOSE_IOCTL },
    { "prims",  DEBUG_VERBOSE_PRIMS },
    { "nowait", DEBUG_NOWAIT },
    { "fall",   DEBUG_VERBOSE_FALLBACK },
    { "dump",   DEBUG_DUMP_CMDS },
    { NULL,    0 }
};


/* Create the device specific context.
  */
GLboolean i128CreateContext( gl_api api,
			       const struct gl_config *glVisual,
			       __DRIcontext *driContextPriv,
			       const struct __DriverContextConfig *ctx_config,
			       unsigned *error,
			       void *sharedContextPrivate )
{
   struct gl_context *ctx, *shareCtx;
   __DRIscreen *driScreen = driContextPriv->driScreenPriv;
   struct dd_function_table functions;
   i128ContextPtr mmesa;
   i128ScreenPtr i128Screen;

#if DO_DEBUG
   I128_DEBUG = parse_debug_string(getenv("I128_DEBUG"), debug_control);
#endif

   if (ctx_config->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
      *error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
      return GL_FALSE;
   }

   if (ctx_config->attribute_mask) {
      *error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
      return GL_FALSE;
   }

   /* Allocate the i128 context */
   mmesa = align_calloc( sizeof(*mmesa), 16 );
   if ( !mmesa ) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   i128Screen = mmesa->i128Screen = (i128ScreenPtr)driScreen->driverPrivate;
   mmesa->driContext = driContextPriv;

   /* Parse configuration files */
   driParseConfigFiles( &mmesa->optionCache, &i128Screen->optionCache,
			driScreen->myNum, "i128", NULL, NULL, NULL, 0,
			NULL, 0 );

   /* Init default driver functions then plug in our I128-specific functions
    * (the texture functions are especially important)
    */
   _mesa_init_driver_functions( &functions );
   _tnl_init_driver_draw_function( &functions );
   i128InitDriverFuncs( &functions );
   i128InitIoctlFuncs( &functions );
   i128InitTextureFuncs( &functions );
   i128InitRenderbufferFuncs( &functions );

   /* Allocate the Mesa context */
   if (sharedContextPrivate)
      shareCtx = &((i128ContextPtr) sharedContextPrivate)->glCtx;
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

   mmesa->RenderIndex = -1;		/* Impossible value */
   mmesa->tri_hdr = ~0u;
   mmesa->new_state = I128_NEW_ALL;
   mmesa->dirty = I128_UPLOAD_ALL;

   /* One texture of up to 512x512 texels with 10 mipmap levels */
   ctx->Const.MaxTextureUnits = 1;
   ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits = 1;
   ctx->Const.MaxTextureCoordUnits = 1;
   ctx->Const.MaxCombinedTextureImageUnits = 1;
   ctx->Const.MaxTextureSize = 512;
   ctx->Const.Max3DTextureLevels = 9;	/* swrast, GL 1.2 needs 16 */
   ctx->Const.MaxCubeTextureLevels = 1;
   ctx->Const.StripTextureBorder = GL_TRUE;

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
   _swrast_allow_pixel_fog( ctx, GL_FALSE );
   _swrast_allow_vertex_fog( ctx, GL_TRUE );
   _tnl_allow_pixel_fog( ctx, GL_FALSE );
   _tnl_allow_vertex_fog( ctx, GL_TRUE );


   i128InitVB( ctx );
   i128InitTriFuncs( ctx );
   i128DDInitStateFuncs( ctx );
   i128DDInitSpanFuncs( ctx );
   i128DDInitState( mmesa );

   i128_cmdbuf_init( &mmesa->cmdbuf );
   mmesa->sync_bo = i128_bo_create( &i128Screen->bom, 4096,
				      I128_GEM_DOMAIN_VRAM );
   if ( !mmesa->verts || !mmesa->sync_bo ) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      goto fail;
   }

   if (driQueryOptionb(&mmesa->optionCache, "no_rast")) {
      fprintf(stderr, "disabling 3D acceleration\n");
      FALLBACK(mmesa, I128_FALLBACK_DISABLE, 1);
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
   i128FreeVB( ctx );
   _mesa_meta_free( ctx );
   _mesa_free_context_data( ctx, true );
   i128_bo_unref( mmesa->sync_bo );
   i128_cmdbuf_fini( &mmesa->cmdbuf );
   driDestroyOptionCache( &mmesa->optionCache );
   align_free( mmesa );
   return GL_FALSE;
}

/* Destroy the device specific context.
 */
void i128DestroyContext( __DRIcontext *driContextPriv  )
{
   i128ContextPtr mmesa = (i128ContextPtr) driContextPriv->driverPrivate;
   GET_CURRENT_CONTEXT(cur);
   struct gl_context *ctx;
   unsigned i;

   assert(mmesa);  /* should never be null */
   if ( !mmesa )
      return;

   ctx = &mmesa->glCtx;

   i128FlushCmdBuf( mmesa );

   _mesa_meta_free( ctx );

   if (cur == ctx)
      _mesa_make_current( NULL, NULL, NULL );

   _swsetup_DestroyContext( ctx );
   _tnl_DestroyContext( ctx );
   _vbo_DestroyContext( ctx );
   _swrast_DestroyContext( ctx );

   i128FreeVB( ctx );

   /* free the Mesa context data */
   _mesa_free_context_data( ctx, true );

   i128_cmdbuf_fini( &mmesa->cmdbuf );
   i128_bo_unref( mmesa->sync_bo );
   for (i = 0; i < 2; i++)
      i128_bo_unref( mmesa->throttle_bo[i] );

   driDestroyOptionCache( &mmesa->optionCache );

   align_free( mmesa );
   driContextPriv->driverPrivate = NULL;
}


/**
 * Fetch the color buffers from the window system and allocate a depth
 * buffer of the drawable size.
 */
void
i128_update_renderbuffers( __DRIcontext *context, __DRIdrawable *drawable )
{
   __DRIscreen *screen = context->driScreenPriv;
   i128ContextPtr mmesa = (i128ContextPtr) context->driverPrivate;
   i128ScreenPtr i128Screen = mmesa->i128Screen;
   struct i128_framebuffer *mfb = drawable->driverPrivate;
   struct i128_renderbuffer *drb = mfb->depth_rb;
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
      struct i128_renderbuffer *rb;
      struct i128_bo *bo;

      switch (buffers[i].attachment) {
      case __DRI_BUFFER_FRONT_LEFT:
      case __DRI_BUFFER_FAKE_FRONT_LEFT:
	 rb = mfb->color_rb[0];
	 break;
      case __DRI_BUFFER_BACK_LEFT:
	 rb = mfb->color_rb[1];
	 break;
      default:
	 fprintf(stderr, "i128: unhandled buffer attachment %d\n",
		 buffers[i].attachment);
	 continue;
      }

      if (rb == NULL)
	 continue;

      rb->pitch = buffers[i].pitch;
      rb->cpp = buffers[i].cpp;
      rb->offset = (buffers[i].flags >> I128_DRI2_BUFFER_OFFSET_SHIFT) << 4;

      if (rb->bo && rb->bo->name == buffers[i].name)
	 continue;

      if (I128_DEBUG & DEBUG_VERBOSE_DRI)
	 fprintf(stderr, "attaching buffer %d, at %d, cpp %d, pitch %d\n",
		 buffers[i].name, buffers[i].attachment,
		 buffers[i].cpp, buffers[i].pitch);

      bo = i128_bo_open_name( &i128Screen->bom, buffers[i].name );
      if (bo && (buffers[i].flags & I128_DRI2_BUFFER_PINNED))
	 bo->pinned = true;
      i128_bo_reference( &rb->bo, bo );
      i128_bo_unref( bo );
   }

   /* The depth buffer has its own pitch, a multiple of 16 pixels */
   if (drb && drawable->w > 0 && drawable->h > 0) {
      const unsigned pitch = ALIGN(drawable->w, 16) * drb->cpp;
      const uint64_t size = (uint64_t) pitch * drawable->h;

      if (!drb->bo || drb->pitch != pitch || drb->bo->size < size) {
	 struct i128_bo *bo = i128_bo_create( &i128Screen->bom,
						  ALIGN(size, 4096),
						  I128_GEM_DOMAIN_VRAM );
	 i128_bo_reference( &drb->bo, bo );
	 i128_bo_unref( bo );
	 drb->pitch = pitch;
      }
   }

   mmesa->dirty |= I128_UPLOAD_CONTEXT | I128_UPLOAD_CLIPRECTS;
   driUpdateFramebufferSize( &mmesa->glCtx, drawable );
}

/*
 * Check if drawable has been invalidated by dri2InvalidateDrawable().
 * Update renderbuffers if so. This prevents a client from accessing
 * a backbuffer that has a swap pending but not yet completed.
 */
void
i128PrepareRender( i128ContextPtr mmesa )
{
   __DRIcontext *driContext = mmesa->driContext;
   __DRIdrawable *drawable;
   __DRIscreen *screen = driContext->driScreenPriv;

   if (!screen->dri2.loader)
      return;

   drawable = driContext->driDrawablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 i128_update_renderbuffers( driContext, drawable );

      i128UpdateDrawBuffer( &mmesa->glCtx );
      driContext->dri2.draw_stamp = drawable->dri2.stamp;
   }

   drawable = driContext->driReadablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 i128_update_renderbuffers( driContext, drawable );
      driContext->dri2.read_stamp = drawable->dri2.stamp;
   }
}


/* Force the context `c' to be the current context and associate with it
 * buffer `b'.
 */
GLboolean
i128MakeCurrent( __DRIcontext *driContextPriv,
                 __DRIdrawable *driDrawPriv,
                 __DRIdrawable *driReadPriv )
{
   GET_CURRENT_CONTEXT(curCtx);
   struct gl_framebuffer *drfb, *readfb;
   i128ContextPtr mmesa;

   mmesa = driContextPriv ? (i128ContextPtr) driContextPriv->driverPrivate
			  : NULL;

   /* Pending commands to the previous context are flushed before it is
    * released.
    */
   if (curCtx && (i128ContextPtr) curCtx != mmesa)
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
      i128_update_renderbuffers( driContextPriv, driDrawPriv );
      driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
   }
   if (driReadPriv && driDrawPriv != driReadPriv) {
      i128_update_renderbuffers( driContextPriv, driReadPriv );
      driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
   }

   mmesa->new_state |= I128_NEW_CONTEXT | I128_NEW_CLIP;
   mmesa->dirty = I128_UPLOAD_ALL;

   _mesa_make_current( &mmesa->glCtx, drfb, readfb );
   _mesa_update_state( &mmesa->glCtx );
   i128UpdateDrawBuffer( &mmesa->glCtx );

   return GL_TRUE;
}


/* Force the context `c' to be unbound from its buffer.
 */
GLboolean
i128UnbindContext( __DRIcontext *driContextPriv )
{
   /* Unset current context and dispatch table */
   _mesa_make_current( NULL, NULL, NULL );

   return GL_TRUE;
}
