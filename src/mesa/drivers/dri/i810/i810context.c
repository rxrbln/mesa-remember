/**************************************************************************

Copyright 1998-1999 Precision Insight, Inc., Cedar Park, Texas.
Copyright (C) 2026 René Rebe <rene@exactco.de>
All Rights Reserved.

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the
"Software"), to deal in the Software without restriction, including
without limitation the rights to use, copy, modify, merge, publish,
distribute, sub license, and/or sell copies of the Software, and to
permit persons to whom the Software is furnished to do so, subject to
the following conditions:

The above copyright notice and this permission notice (including the
next paragraph) shall be included in all copies or substantial portions
of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.
IN NO EVENT SHALL PRECISION INSIGHT AND/OR ITS SUPPLIERS BE LIABLE FOR
ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Keith Whitwell <keith@tungstengraphics.com>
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
#include "main/points.h"
#include "main/state.h"
#include "main/version.h"
#include "main/vtxfmt.h"
#include "util/u_memory.h"
#include "util/debug.h"

#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "vbo/vbo.h"

#include "drivers/common/driverfuncs.h"
#include "drivers/common/meta.h"

#include "i810context.h"
#include "i810state.h"
#include "i810tex.h"
#include "i810span.h"
#include "i810tris.h"
#include "i810vb.h"
#include "i810ioctl.h"

#include "utils.h"

#ifndef I810_DEBUG
int I810_DEBUG = (0);
#endif

static const struct debug_control debug_control[] =
{
    { "fall",   DEBUG_FALLBACKS },
    { "tex",    DEBUG_TEXTURE },
    { "ioctl",  DEBUG_IOCTL },
    { "prim",   DEBUG_PRIMS },
    { "vert",   DEBUG_VERTS },
    { "state",  DEBUG_STATE },
    { "verb",   DEBUG_VERBOSE },
    { "dri",    DEBUG_DRI },
    { "sync",   DEBUG_SYNC },
    { "nowait", DEBUG_NOWAIT },
    { NULL,    0 }
};


/* glGetString(): the renderer names the chipset */
static const GLubyte *i810GetString( struct gl_context *ctx, GLenum name )
{
   switch (name) {
   case GL_VENDOR:
      return (const GLubyte *) "Keith Whitwell";
   case GL_RENDERER:
      return (const GLubyte *) i810GetRendererString( I810_CONTEXT(ctx)->i810Screen );
   default:
      return NULL;
   }
}

GLboolean
i810CreateContext( gl_api api,
		   const struct gl_config *mesaVis,
		   __DRIcontext *driContextPriv,
		   const struct __DriverContextConfig *ctx_config,
		   unsigned *error,
		   void *sharedContextPrivate )
{
   struct gl_context *ctx, *shareCtx;
   i810ContextPtr imesa;
   __DRIscreen *sPriv = driContextPriv->driScreenPriv;
   i810ScreenPrivate *i810Screen = (i810ScreenPrivate *) sPriv->driverPrivate;
   struct dd_function_table functions;

#if DO_DEBUG
   I810_DEBUG = parse_debug_string( getenv( "I810_DEBUG" ), debug_control );
#endif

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

   imesa->i810Screen = i810Screen;
   imesa->driContext = driContextPriv;

   driParseConfigFiles( &imesa->optionCache, &i810Screen->optionCache,
			sPriv->myNum, "i810", NULL, NULL, NULL, 0, NULL, 0 );

   /* Init default driver functions then plug in our I810-specific functions
    * (the texture functions are especially important)
    */
   _mesa_init_driver_functions( &functions );
   functions.GetString = i810GetString;
   _tnl_init_driver_draw_function( &functions );
   i810InitIoctlFuncs( &functions );
   i810InitTextureFuncs( &functions );
   i810InitRenderbufferFuncs( &functions );

   if (sharedContextPrivate)
      shareCtx = &((i810ContextPtr) sharedContextPrivate)->glCtx;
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

   /* Up to 1024x1024 texels with 11 mipmap levels, rectangles have 9 bit
    * exact dimensions.
    */
   ctx->Const.MaxTextureUnits = 2;
   ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits = 2;
   ctx->Const.MaxTextureCoordUnits = 2;
   ctx->Const.MaxCombinedTextureImageUnits = 2;
   ctx->Const.MaxTextureSize = 1 << (I810_TEX_MAXLEVELS - 1);
   ctx->Const.MaxTextureRectSize = 512;
   ctx->Const.Max3DTextureLevels = 9;	/* swrast, GL 1.2 needs 16 */
   ctx->Const.MaxCubeTextureLevels = 1;
   ctx->Const.StripTextureBorder = GL_TRUE;

   ctx->Const.MinLineWidth = 1.0;
   ctx->Const.MinLineWidthAA = 1.0;
   ctx->Const.MaxLineWidth = 3.0;
   ctx->Const.MaxLineWidthAA = 3.0;
   ctx->Const.LineWidthGranularity = 1.0;

   ctx->Const.MinPointSize = 1.0;
   ctx->Const.MinPointSizeAA = 1.0;
   ctx->Const.MaxPointSize = 3.0;
   ctx->Const.MaxPointSizeAA = 3.0;
   ctx->Const.PointSizeGranularity = 1.0;

   ctx->Const.MaxDrawBuffers = 1;
   ctx->Const.MaxColorAttachments = 1;
   ctx->Const.MaxRenderbufferSize = 2048;

   /* reinitialize the context point state, it depends on Const */
   _mesa_init_point( ctx );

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

   ctx->Extensions.ARB_texture_env_combine = true;
   ctx->Extensions.ARB_texture_env_crossbar = true;
   ctx->Extensions.MESA_ycbcr_texture = true;
   ctx->Extensions.NV_texture_rectangle = true;

   imesa->stipple_in_hw = 1;
   imesa->RenderIndex = ~0;
   imesa->dirty = I810_UPLOAD_ALL;
   imesa->CurrentTexObj[0] = NULL;
   imesa->CurrentTexObj[1] = NULL;

   _math_matrix_ctr( &imesa->ViewportMatrix );

   i810InitStateFuncs( ctx );
   i810InitTriFuncs( ctx );
   i810InitSpanFuncs( ctx );
   i810InitVB( ctx );
   i810InitState( ctx );

   i810_cmdbuf_init( &imesa->cmdbuf );
   imesa->vert_total = i810Screen->vertex_max;
   imesa->vert_used = 0;
   imesa->vert_buf = malloc( imesa->vert_total );
   imesa->sync_bo = i810_bo_create( &i810Screen->bom, 4096 );
   if (!imesa->vert_buf || !imesa->sync_bo) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      goto fail;
   }

   if (driQueryOptionb( &imesa->optionCache, "no_rast" )) {
      fprintf( stderr, "disabling 3D acceleration\n" );
      FALLBACK( imesa, I810_FALLBACK_DISABLE, 1 );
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
   i810FreeVB( ctx );
   _mesa_meta_free( ctx );
   _mesa_free_context_data( ctx, true );
   i810_bo_unref( imesa->sync_bo );
   i810_cmdbuf_fini( &imesa->cmdbuf );
   free( imesa->vert_buf );
   driDestroyOptionCache( &imesa->optionCache );
   align_free( imesa );
   return GL_FALSE;
}

void
i810DestroyContext( __DRIcontext *driContextPriv )
{
   i810ContextPtr imesa = (i810ContextPtr) driContextPriv->driverPrivate;
   GET_CURRENT_CONTEXT(cur);
   struct gl_context *ctx;
   unsigned i;

   assert(imesa); /* should never be null */
   if (!imesa)
      return;

   ctx = &imesa->glCtx;

   i810FlushCmdBuf( imesa );

   _mesa_meta_free( ctx );

   if (cur == ctx)
      _mesa_make_current( NULL, NULL, NULL );

   _swsetup_DestroyContext( ctx );
   _tnl_DestroyContext( ctx );
   _vbo_DestroyContext( ctx );
   _swrast_DestroyContext( ctx );

   i810FreeVB( ctx );

   _mesa_free_context_data( ctx, true );

   i810_cmdbuf_fini( &imesa->cmdbuf );
   i810_bo_unref( imesa->sync_bo );
   for (i = 0; i < 2; i++)
      i810_bo_unref( imesa->throttle_bo[i] );
   free( imesa->vert_buf );

   driDestroyOptionCache( &imesa->optionCache );

   align_free( imesa );
   driContextPriv->driverPrivate = NULL;
}


/**
 * Fetch the color buffers from the window system and allocate a depth
 * buffer with the pitch of the color buffers.
 */
void
i810_update_renderbuffers( __DRIcontext *context, __DRIdrawable *drawable )
{
   __DRIscreen *screen = context->driScreenPriv;
   i810ContextPtr imesa = (i810ContextPtr) context->driverPrivate;
   i810ScreenPrivate *i810Screen = imesa->i810Screen;
   struct i810_framebuffer *ifb = drawable->driverPrivate;
   struct i810_renderbuffer *crb, *drb = ifb->depth_rb;
   unsigned int attachments[2 * 2];
   __DRIbuffer *buffers;
   GLboolean fake_front = GL_FALSE;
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

   if (ifb->color_rb[0] &&
       (_mesa_is_front_buffer_drawing(&ifb->base) ||
	_mesa_is_front_buffer_reading(&ifb->base) || !ifb->color_rb[1])) {
      attachments[i++] = __DRI_BUFFER_FRONT_LEFT;
      attachments[i++] = ifb->color_rb[0]->cpp * 8;
   }

   if (ifb->color_rb[1]) {
      attachments[i++] = __DRI_BUFFER_BACK_LEFT;
      attachments[i++] = ifb->color_rb[1]->cpp * 8;
   }

   buffers = screen->dri2.loader->getBuffersWithFormat(drawable,
						       &drawable->w,
						       &drawable->h,
						       attachments, i / 2,
						       &count,
						       drawable->loaderPrivate);
   if (buffers == NULL)
      return;

   /* Front buffer rendering goes to the fake front of windows */
   for (i = 0; i < count; i++)
      if (buffers[i].attachment == __DRI_BUFFER_FAKE_FRONT_LEFT)
	 fake_front = GL_TRUE;

   for (i = 0; i < count; i++) {
      struct i810_renderbuffer *rb;
      struct i810_bo *bo;

      switch (buffers[i].attachment) {
      case __DRI_BUFFER_FRONT_LEFT:
	 rb = fake_front ? NULL : ifb->color_rb[0];
	 break;
      case __DRI_BUFFER_FAKE_FRONT_LEFT:
	 rb = ifb->color_rb[0];
	 break;
      case __DRI_BUFFER_BACK_LEFT:
	 rb = ifb->color_rb[1];
	 break;
      default:
	 fprintf(stderr, "i810: unhandled buffer attachment %d\n",
		 buffers[i].attachment);
	 continue;
      }

      if (rb == NULL)
	 continue;

      rb->pitch = buffers[i].pitch;
      rb->cpp = buffers[i].cpp;

      if (rb->bo && rb->bo->name == buffers[i].name)
	 continue;

      if (I810_DEBUG & DEBUG_DRI)
	 fprintf(stderr, "attaching buffer %d, at %d, cpp %d, pitch %d\n",
		 buffers[i].name, buffers[i].attachment,
		 buffers[i].cpp, buffers[i].pitch);

      bo = i810_bo_open_name( &i810Screen->bom, buffers[i].name );
      i810_bo_reference( &rb->bo, bo );
      i810_bo_unref( bo );
   }

   /* Color and depth buffer share the pitch */
   crb = ifb->color_rb[1] ? ifb->color_rb[1] : ifb->color_rb[0];
   if (drb && crb && crb->bo && crb->cpp && drawable->h > 0) {
      const unsigned pitch = crb->pitch / crb->cpp * drb->cpp;
      const uint64_t size = (uint64_t) pitch * drawable->h;

      if (!drb->bo || drb->pitch != pitch || drb->bo->size < size) {
	 struct i810_bo *bo = i810_bo_create( &i810Screen->bom,
					      ALIGN(size, 4096) );
	 i810_bo_reference( &drb->bo, bo );
	 i810_bo_unref( bo );
	 drb->pitch = pitch;
      }
   }

   imesa->dirty |= I810_UPLOAD_ALL;
   driUpdateFramebufferSize( &imesa->glCtx, drawable );
}

/*
 * Check if drawable has been invalidated by dri2InvalidateDrawable().
 * Update renderbuffers if so. This prevents a client from accessing
 * a backbuffer that has a swap pending but not yet completed.
 */
void
i810PrepareRender( i810ContextPtr imesa )
{
   __DRIcontext *driContext = imesa->driContext;
   __DRIdrawable *drawable;
   __DRIscreen *screen = driContext->driScreenPriv;

   if (!screen->dri2.loader)
      return;

   drawable = driContext->driDrawablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 i810_update_renderbuffers( driContext, drawable );

      i810UpdateDrawBuffer( &imesa->glCtx );
      driContext->dri2.draw_stamp = drawable->dri2.stamp;
   }

   drawable = driContext->driReadablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 i810_update_renderbuffers( driContext, drawable );
      driContext->dri2.read_stamp = drawable->dri2.stamp;
   }
}


GLboolean
i810UnbindContext( __DRIcontext *driContextPriv )
{
   /* Unset current context and dispatch table */
   _mesa_make_current( NULL, NULL, NULL );

   return GL_TRUE;
}


GLboolean
i810MakeCurrent( __DRIcontext *driContextPriv,
		 __DRIdrawable *driDrawPriv,
		 __DRIdrawable *driReadPriv )
{
   GET_CURRENT_CONTEXT(curCtx);
   struct gl_framebuffer *drfb, *readfb;
   i810ContextPtr imesa;

   imesa = driContextPriv ? (i810ContextPtr) driContextPriv->driverPrivate
			  : NULL;

   /* Pending commands to the previous context are flushed before it is
    * released.
    */
   if (curCtx && (i810ContextPtr) curCtx != imesa)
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
      i810_update_renderbuffers( driContextPriv, driDrawPriv );
      driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
   }
   if (driReadPriv && driDrawPriv != driReadPriv) {
      i810_update_renderbuffers( driContextPriv, driReadPriv );
      driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
   }

   imesa->dirty = I810_UPLOAD_ALL;

   _mesa_make_current( &imesa->glCtx, drfb, readfb );
   _mesa_update_state( &imesa->glCtx );
   i810UpdateDrawBuffer( &imesa->glCtx );

   return GL_TRUE;
}
