/**************************************************************************

Copyright 1999, 2000 ATI Technologies Inc. and Precision Insight, Inc.,
                                               Cedar Park, Texas.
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
ATI, PRECISION INSIGHT AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Kevin E. Martin <martin@valinux.com>
 *   Gareth Hughes <gareth@valinux.com>
 *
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

#include "r128_blit.h"
#include "r128_context.h"
#include "r128_ioctl.h"
#include "r128_dd.h"
#include "r128_span.h"
#include "r128_state.h"
#include "r128_tex.h"
#include "r128_tris.h"

#include "utils.h"

/* DRI2 buffer flag of the X driver: the buffer object is a pinned screen
 * image (the reservation or a page flip image)
 */
#define R128_DRI2_BUFFER_PINNED		0x1

#ifndef R128_DEBUG
int R128_DEBUG = (0);
#endif

static const struct debug_control debug_control[] =
{
    { "ioctl", DEBUG_VERBOSE_IOCTL },
    { "verb",  DEBUG_VERBOSE_MSG },
    { "dri",   DEBUG_VERBOSE_DRI },
    { "2d",    DEBUG_VERBOSE_2D },
    { "sync",  DEBUG_ALWAYS_SYNC },
    { "api",   DEBUG_VERBOSE_API },
    { "fall",  DEBUG_VERBOSE_FALL },
    { "nowait", DEBUG_NOWAIT },
    { "noelts", DEBUG_NO_ELTS },
    { "novbo", DEBUG_NO_VBO },
    { NULL,    0 }
};


/* Create the device specific context.
  */
GLboolean r128CreateContext( gl_api api,
			       const struct gl_config *glVisual,
			       __DRIcontext *driContextPriv,
			       const struct __DriverContextConfig *ctx_config,
			       unsigned *error,
			       void *sharedContextPrivate )
{
   struct gl_context *ctx, *shareCtx;
   __DRIscreen *driScreen = driContextPriv->driScreenPriv;
   struct dd_function_table functions;
   r128ContextPtr rmesa;
   r128ScreenPtr r128Screen;

#if DO_DEBUG
   R128_DEBUG = parse_debug_string(getenv("R128_DEBUG"), debug_control);
#endif

   if (ctx_config->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
      *error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
      return GL_FALSE;
   }

   if (ctx_config->attribute_mask) {
      *error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
      return GL_FALSE;
   }

   /* Allocate the r128 context */
   rmesa = align_calloc( sizeof(*rmesa), 16 );
   if ( !rmesa ) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   r128Screen = rmesa->r128Screen = (r128ScreenPtr)driScreen->driverPrivate;
   rmesa->driContext = driContextPriv;

   /* Parse configuration files */
   driParseConfigFiles( &rmesa->optionCache, &r128Screen->optionCache,
			driScreen->myNum, "r128", NULL, NULL, NULL, 0,
			NULL, 0 );

   /* Init default driver functions then plug in our R128-specific functions
    * (the texture functions are especially important)
    */
   _mesa_init_driver_functions( &functions );
   _tnl_init_driver_draw_function( &functions );
   r128InitDriverFuncs( &functions );
   r128InitIoctlFuncs( &functions );
   r128InitTextureFuncs( &functions );
   r128InitRenderbufferFuncs( &functions );
   r128InitFboFuncs( &functions );

   /* Allocate the Mesa context */
   if (sharedContextPrivate)
      shareCtx = &((r128ContextPtr) sharedContextPrivate)->glCtx;
   else
      shareCtx = NULL;

   if (!_mesa_initialize_context( &rmesa->glCtx, api, glVisual, shareCtx,
				  &functions )) {
      driDestroyOptionCache( &rmesa->optionCache );
      align_free( rmesa );
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   ctx = &rmesa->glCtx;
   driContextPriv->driverPrivate = rmesa;
   driContextSetFlags( ctx, ctx_config->flags );

   _mesa_meta_init( ctx );

   rmesa->CurrentTexObj[0] = NULL;
   rmesa->CurrentTexObj[1] = NULL;

   rmesa->RenderIndex = -1;		/* Impossible value */
   rmesa->num_verts = 0;
   rmesa->new_state = R128_NEW_ALL;
   rmesa->dirty = R128_UPLOAD_ALL;

   rmesa->texture_depth = driQueryOptioni( &rmesa->optionCache,
					   "texture_depth" );
   rmesa->depth_tile = r128Screen->depth_tile &&
		       driQueryOptionb( &rmesa->optionCache, "depth_tiling" );
   if (rmesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_FB)
      rmesa->texture_depth = ( glVisual->rgbBits > 16 ) ?
	 DRI_CONF_TEXTURE_DEPTH_32 : DRI_CONF_TEXTURE_DEPTH_16;

   /* Up to 1024x1024 texels with 11 mip levels, both textures must be in
    * video or bus master memory at once.
    */
   ctx->Const.MaxTextureUnits = 2;
   ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits = 2;
   ctx->Const.MaxTextureCoordUnits = 2;
   ctx->Const.MaxCombinedTextureImageUnits = 2;
   ctx->Const.MaxTextureSize = 1024;
   ctx->Const.Max3DTextureLevels = 9;	/* swrast, GL 1.2 needs 16 */
   ctx->Const.MaxCubeTextureLevels = 1;
   ctx->Const.StripTextureBorder = GL_TRUE;

   /* No wide points.
    */
   ctx->Const.MinPointSize = 1.0;
   ctx->Const.MinPointSizeAA = 1.0;
   ctx->Const.MaxPointSize = 1.0;
   ctx->Const.MaxPointSizeAA = 1.0;

   /* No wide lines.
    */
   ctx->Const.MinLineWidth = 1.0;
   ctx->Const.MinLineWidthAA = 1.0;
   ctx->Const.MaxLineWidth = 1.0;
   ctx->Const.MaxLineWidthAA = 1.0;
   ctx->Const.LineWidthGranularity = 1.0;

   ctx->Const.MaxDrawBuffers = 1;
   ctx->Const.MaxColorAttachments = 1;
   ctx->Const.MaxRenderbufferSize = 4096;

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
   ctx->Extensions.ARB_texture_env_combine = true;
   ctx->Extensions.ARB_texture_border_clamp = true;

   r128InitTriFuncs( ctx );
   r128DDInitStateFuncs( ctx );
   r128DDInitSpanFuncs( ctx );
   r128DDInitState( rmesa );

   r128_cmdbuf_init( &rmesa->cmdbuf );
   rmesa->vert_total = r128Screen->vertex_max;
   rmesa->vert_used = 0;
   rmesa->vert_buf = malloc( rmesa->vert_total );
   rmesa->sync_bo = r128_bo_create( &r128Screen->bom, 4096,
				      R128_GEM_DOMAIN_VRAM );
   if ( !rmesa->verts || !rmesa->vert_buf || !rmesa->sync_bo ) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      goto fail;
   }

   r128InitVertexBos( rmesa );

   if (driQueryOptionb(&rmesa->optionCache, "no_rast")) {
      fprintf(stderr, "disabling 3D acceleration\n");
      FALLBACK(rmesa, R128_FALLBACK_DISABLE, 1);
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
   r128_bo_unref( rmesa->sync_bo );
   r128_cmdbuf_fini( &rmesa->cmdbuf );
   r128FreeVertexBos( rmesa );
   free( rmesa->vert_buf );
   free( rmesa->elt_buf );
   driDestroyOptionCache( &rmesa->optionCache );
   align_free( rmesa );
   return GL_FALSE;
}

/* Destroy the device specific context.
 */
void r128DestroyContext( __DRIcontext *driContextPriv  )
{
   r128ContextPtr rmesa = (r128ContextPtr) driContextPriv->driverPrivate;
   GET_CURRENT_CONTEXT(cur);
   struct gl_context *ctx;
   unsigned i;

   assert(rmesa);  /* should never be null */
   if ( !rmesa )
      return;

   ctx = &rmesa->glCtx;

   r128FlushCmdBuf( rmesa );
   r128ReferenceRenderbuffer( &rmesa->draw_rb, NULL );
   r128ReferenceRenderbuffer( &rmesa->depth_rb, NULL );

   _mesa_meta_free( ctx );

   if (cur == ctx)
      _mesa_make_current( NULL, NULL, NULL );

   _swsetup_DestroyContext( ctx );
   _tnl_DestroyContext( ctx );
   _vbo_DestroyContext( ctx );
   _swrast_DestroyContext( ctx );


   /* free the Mesa context data */
   _mesa_free_context_data( ctx, true );

   r128_cmdbuf_fini( &rmesa->cmdbuf );
   r128FreeStaging( rmesa );
   r128_bo_unref( rmesa->sync_bo );
   for (i = 0; i < 2; i++)
      r128_bo_unref( rmesa->throttle_bo[i] );
   r128FreeVertexBos( rmesa );
   free( rmesa->vert_buf );
   free( rmesa->ptex_q );
   free( rmesa->elt_buf );

   driDestroyOptionCache( &rmesa->optionCache );

   align_free( rmesa );
   driContextPriv->driverPrivate = NULL;
}


/**
 * Fetch the color buffers from the window system and allocate a depth
 * buffer of the drawable size.
 */
void
r128_update_renderbuffers( __DRIcontext *context, __DRIdrawable *drawable )
{
   __DRIscreen *screen = context->driScreenPriv;
   r128ContextPtr rmesa = (r128ContextPtr) context->driverPrivate;
   r128ScreenPtr r128Screen = rmesa->r128Screen;
   struct r128_framebuffer *rfb = drawable->driverPrivate;
   struct r128_renderbuffer *drb = rfb->depth_rb;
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
   if (rmesa->front_buffer_dirty)
      rmesa->glCtx.Driver.Flush( &rmesa->glCtx, 0 );

   FLUSH_BATCH( rmesa );

   if (rfb->color_rb[0] &&
       (_mesa_is_front_buffer_drawing(&rfb->base) ||
	_mesa_is_front_buffer_reading(&rfb->base) || !rfb->color_rb[1])) {
      attachments[i++] = __DRI_BUFFER_FRONT_LEFT;
      attachments[i++] = rfb->color_rb[0]->cpp * 8;
   }

   if (rfb->color_rb[1]) {
      attachments[i++] = __DRI_BUFFER_BACK_LEFT;
      attachments[i++] = rfb->color_rb[1]->cpp * 8;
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
      struct r128_renderbuffer *rb;
      struct r128_bo *bo;

      switch (buffers[i].attachment) {
      case __DRI_BUFFER_FRONT_LEFT:
      case __DRI_BUFFER_FAKE_FRONT_LEFT:
	 rb = rfb->color_rb[0];
	 break;
      case __DRI_BUFFER_BACK_LEFT:
	 rb = rfb->color_rb[1];
	 break;
      default:
	 fprintf(stderr, "r128: unhandled buffer attachment %d\n",
		 buffers[i].attachment);
	 continue;
      }

      if (rb == NULL)
	 continue;

      rb->pitch = buffers[i].pitch;
      rb->cpp = buffers[i].cpp;

      if (rb->bo && rb->bo->name == buffers[i].name)
	 continue;

      if (R128_DEBUG & DEBUG_VERBOSE_DRI)
	 fprintf(stderr, "attaching buffer %d, at %d, cpp %d, pitch %d\n",
		 buffers[i].name, buffers[i].attachment,
		 buffers[i].cpp, buffers[i].pitch);

      bo = r128_bo_open_name( &r128Screen->bom, buffers[i].name );
      if (bo && (buffers[i].flags & R128_DRI2_BUFFER_PINNED))
	 bo->pinned = true;
      r128_bo_reference( &rb->bo, bo );
      r128_bo_unref( bo );
   }

   /* The depth buffer has its own pitch, a multiple of 8 pixels; a tiled
    * one is accessed in whole tile rows
    */
   if (drb && drawable->w > 0 && drawable->h > 0) {
      const bool tiled = rmesa->depth_tile;
      const unsigned pitch = ALIGN(drawable->w, tiled ? R128_TILE_PITCH : 32) *
			     drb->cpp;
      const uint64_t size = (uint64_t) pitch *
			    (tiled ? ALIGN(drawable->h, R128_TILE_LINES) :
				     drawable->h);

      if (!drb->bo || drb->pitch != pitch || drb->bo->size < size ||
	  drb->tiled != tiled) {
	 struct r128_bo *bo = r128_bo_create( &r128Screen->bom,
						  ALIGN(size, 4096),
						  R128_GEM_DOMAIN_VRAM |
						  (tiled ? R128_GEM_TILED : 0) );
	 r128_bo_reference( &drb->bo, bo );
	 r128_bo_unref( bo );
	 drb->pitch = pitch;
	 drb->tiled = tiled;
      }
   }

   rmesa->dirty |= R128_UPLOAD_CONTEXT | R128_UPLOAD_CLIPRECTS;
   driUpdateFramebufferSize( &rmesa->glCtx, drawable );
}

/*
 * Check if drawable has been invalidated by dri2InvalidateDrawable().
 * Update renderbuffers if so. This prevents a client from accessing
 * a backbuffer that has a swap pending but not yet completed.
 */
void
r128PrepareRender( r128ContextPtr rmesa )
{
   __DRIcontext *driContext = rmesa->driContext;
   __DRIdrawable *drawable;
   __DRIscreen *screen = driContext->driScreenPriv;

   if (!screen->dri2.loader)
      return;

   drawable = driContext->driDrawablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 r128_update_renderbuffers( driContext, drawable );

      r128UpdateDrawBuffer( &rmesa->glCtx );
      driContext->dri2.draw_stamp = drawable->dri2.stamp;
   }

   drawable = driContext->driReadablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 r128_update_renderbuffers( driContext, drawable );
      driContext->dri2.read_stamp = drawable->dri2.stamp;
   }
}


/* Force the context `c' to be the current context and associate with it
 * buffer `b'.
 */
GLboolean
r128MakeCurrent( __DRIcontext *driContextPriv,
                 __DRIdrawable *driDrawPriv,
                 __DRIdrawable *driReadPriv )
{
   GET_CURRENT_CONTEXT(curCtx);
   struct gl_framebuffer *drfb, *readfb;
   r128ContextPtr rmesa;

   rmesa = driContextPriv ? (r128ContextPtr) driContextPriv->driverPrivate
			  : NULL;

   /* Pending commands to the previous context are flushed before it is
    * released.
    */
   if (curCtx && (r128ContextPtr) curCtx != rmesa)
      _mesa_flush( curCtx );

   if (!rmesa) {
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
      r128_update_renderbuffers( driContextPriv, driDrawPriv );
      driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
   }
   if (driReadPriv && driDrawPriv != driReadPriv) {
      r128_update_renderbuffers( driContextPriv, driReadPriv );
      driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
   }

   rmesa->new_state |= R128_NEW_CONTEXT | R128_NEW_CLIP;
   rmesa->dirty = R128_UPLOAD_ALL;

   _mesa_make_current( &rmesa->glCtx, drfb, readfb );
   _mesa_update_state( &rmesa->glCtx );
   r128UpdateDrawBuffer( &rmesa->glCtx );

   return GL_TRUE;
}


/* Force the context `c' to be unbound from its buffer.
 */
GLboolean
r128UnbindContext( __DRIcontext *driContextPriv )
{
   /* Unset current context and dispatch table */
   _mesa_make_current( NULL, NULL, NULL );

   return GL_TRUE;
}
