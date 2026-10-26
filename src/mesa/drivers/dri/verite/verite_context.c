/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright 2026 René Rebe <rene@exactco.de>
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

#include "verite_context.h"
#include "verite_ioctl.h"
#include "verite_span.h"
#include "verite_state.h"
#include "verite_tex.h"
#include "verite_tris.h"
#include "verite_vb.h"

#include "utils.h"

/* DRI2 buffer flags of the X driver (as for the other remembered
 * drivers): the buffer object is the pinned screen reservation, the buffer
 * starts at an offset of 16 byte units into it
 */
#define VERITE_DRI2_BUFFER_PINNED		0x1
#define VERITE_DRI2_BUFFER_OFFSET_SHIFT	8

#ifndef VERITE_DEBUG
int VERITE_DEBUG = (0);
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


/* Return various strings for glGetString().
 */
static const GLubyte *veriteDDGetString( struct gl_context *ctx, GLenum name )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);

   switch ( name ) {
   case GL_VENDOR:
      return (GLubyte *) "Rendition";

   case GL_RENDERER:
      return (GLubyte *) veriteGetRendererString( vmesa->veriteScreen );

   default:
      return NULL;
   }
}

/* Largest power of two texture of the visual's texel size the kernel
 * can place beside the screen, limited by the pitch encoding
 */
static GLuint veriteMaxTextureSize( const veriteScreenRec *screen, GLuint cpp )
{
   GLuint size = 1 << VERITE_TEX_MAX_LOG2;

   /* the base level has to be placeable beside the render target; a
    * mipmap chain of the maximum size may still fall back to software
    */
   while ( size > 64 &&
	   ((uint64_t) size * size * cpp + 3 * screen->vram_avail / 8 >
	    screen->vram_avail ||
	    verite_encodable_pitch( size * cpp ) != size * cpp) )
      size >>= 1;
   return size;
}

/* Create the device specific context.
  */
GLboolean veriteCreateContext( gl_api api,
			       const struct gl_config *glVisual,
			       __DRIcontext *driContextPriv,
			       const struct __DriverContextConfig *ctx_config,
			       unsigned *error,
			       void *sharedContextPrivate )
{
   struct gl_context *ctx, *shareCtx;
   __DRIscreen *driScreen = driContextPriv->driScreenPriv;
   struct dd_function_table functions;
   veriteContextPtr vmesa;
   veriteScreenPtr veriteScreen;

#if DO_DEBUG
   VERITE_DEBUG = parse_debug_string(getenv("VERITE_DEBUG"), debug_control);
#endif

   if (ctx_config->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
      *error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
      return GL_FALSE;
   }

   if (ctx_config->attribute_mask) {
      *error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
      return GL_FALSE;
   }

   /* Allocate the verite context */
   vmesa = align_calloc( sizeof(*vmesa), 16 );
   if ( !vmesa ) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   veriteScreen = vmesa->veriteScreen = (veriteScreenPtr)driScreen->driverPrivate;
   vmesa->driContext = driContextPriv;

   /* Parse configuration files */
   driParseConfigFiles( &vmesa->optionCache, &veriteScreen->optionCache,
			driScreen->myNum, "verite", NULL, NULL, NULL, 0,
			NULL, 0 );

   /* Init default driver functions then plug in our VERITE-specific functions
    * (the texture functions are especially important)
    */
   _mesa_init_driver_functions( &functions );
   _tnl_init_driver_draw_function( &functions );
   functions.GetString = veriteDDGetString;
   veriteInitIoctlFuncs( &functions );
   veriteInitTextureFuncs( &functions );
   veriteInitRenderbufferFuncs( &functions );

   /* Allocate the Mesa context */
   if (sharedContextPrivate)
      shareCtx = &((veriteContextPtr) sharedContextPrivate)->glCtx;
   else
      shareCtx = NULL;

   if (!_mesa_initialize_context( &vmesa->glCtx, api, glVisual, shareCtx,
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

   vmesa->cpp = glVisual->rgbBits > 16 ? 4 : 2;

   vmesa->RenderIndex = -1;		/* Impossible value */
   vmesa->prim_hdr = ~0u;
   vmesa->new_state = VERITE_NEW_ALL;
   vmesa->dirty = VERITE_UPLOAD_ALL;

   /* One texture, one level of it in video memory */
   ctx->Const.MaxTextureUnits = 1;
   ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits = 1;
   ctx->Const.MaxTextureCoordUnits = 1;
   ctx->Const.MaxCombinedTextureImageUnits = 1;
   ctx->Const.MaxTextureSize = veriteMaxTextureSize( veriteScreen, vmesa->cpp );
   ctx->Const.Max3DTextureLevels = 9;	/* swrast, GL 1.2 needs 16 */
   ctx->Const.MaxCubeTextureLevels = 1;
   ctx->Const.StripTextureBorder = GL_TRUE;

   ctx->Const.MaxDrawBuffers = 1;
   ctx->Const.MaxColorAttachments = 1;
   ctx->Const.MaxRenderbufferSize = VERITE_MAX_DIM;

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


   veriteInitVB( ctx );
   veriteInitTriFuncs( ctx );
   veriteDDInitStateFuncs( ctx );
   veriteDDInitSpanFuncs( ctx );
   veriteDDInitState( vmesa );

   verite_cmdbuf_init( &vmesa->cmdbuf );
   vmesa->sync_bo = verite_bo_create( &veriteScreen->bom, 4096,
				      VERITE_GEM_DOMAIN_VRAM );
   if ( !vmesa->verts || !vmesa->sync_bo ) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      goto fail;
   }

   if (driQueryOptionb(&vmesa->optionCache, "no_rast")) {
      fprintf(stderr, "disabling 3D acceleration\n");
      FALLBACK(vmesa, VERITE_FALLBACK_DISABLE, 1);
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
   veriteFreeVB( ctx );
   _mesa_meta_free( ctx );
   _mesa_free_context_data( ctx, true );
   verite_bo_unref( vmesa->sync_bo );
   verite_cmdbuf_fini( &vmesa->cmdbuf );
   driDestroyOptionCache( &vmesa->optionCache );
   align_free( vmesa );
   return GL_FALSE;
}

/* Destroy the device specific context.
 */
void veriteDestroyContext( __DRIcontext *driContextPriv  )
{
   veriteContextPtr vmesa = (veriteContextPtr) driContextPriv->driverPrivate;
   GET_CURRENT_CONTEXT(cur);
   struct gl_context *ctx;
   unsigned i;

   assert(vmesa);  /* should never be null */
   if ( !vmesa )
      return;

   ctx = &vmesa->glCtx;

   veriteFlushCmdBuf( vmesa );

   _mesa_meta_free( ctx );

   if (cur == ctx)
      _mesa_make_current( NULL, NULL, NULL );

   _swsetup_DestroyContext( ctx );
   _tnl_DestroyContext( ctx );
   _vbo_DestroyContext( ctx );
   _swrast_DestroyContext( ctx );

   veriteFreeVB( ctx );

   /* free the Mesa context data */
   _mesa_free_context_data( ctx, true );

   verite_cmdbuf_fini( &vmesa->cmdbuf );
   verite_bo_unref( vmesa->sync_bo );
   for (i = 0; i < 2; i++)
      verite_bo_unref( vmesa->throttle_bo[i] );

   driDestroyOptionCache( &vmesa->optionCache );

   align_free( vmesa );
   driContextPriv->driverPrivate = NULL;
}


/**
 * Fetch the color buffers from the window system and allocate a depth
 * buffer of the drawable size.
 */
void
verite_update_renderbuffers( __DRIcontext *context, __DRIdrawable *drawable )
{
   __DRIscreen *screen = context->driScreenPriv;
   veriteContextPtr vmesa = (veriteContextPtr) context->driverPrivate;
   veriteScreenPtr veriteScreen = vmesa->veriteScreen;
   struct verite_framebuffer *mfb = drawable->driverPrivate;
   struct verite_renderbuffer *drb = mfb->depth_rb;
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
      struct verite_renderbuffer *rb;
      struct verite_bo *bo;

      switch (buffers[i].attachment) {
      case __DRI_BUFFER_FRONT_LEFT:
      case __DRI_BUFFER_FAKE_FRONT_LEFT:
	 rb = mfb->color_rb[0];
	 break;
      case __DRI_BUFFER_BACK_LEFT:
	 rb = mfb->color_rb[1];
	 break;
      default:
	 fprintf(stderr, "verite: unhandled buffer attachment %d\n",
		 buffers[i].attachment);
	 continue;
      }

      if (rb == NULL)
	 continue;

      rb->pitch = buffers[i].pitch;
      rb->cpp = buffers[i].cpp;
      rb->offset = (buffers[i].flags >> VERITE_DRI2_BUFFER_OFFSET_SHIFT) << 4;

      if (rb->bo && rb->bo->name == buffers[i].name)
	 continue;

      if (VERITE_DEBUG & DEBUG_VERBOSE_DRI)
	 fprintf(stderr, "attaching buffer %d, at %d, cpp %d, pitch %d\n",
		 buffers[i].name, buffers[i].attachment,
		 buffers[i].cpp, buffers[i].pitch);

      bo = verite_bo_open_name( &veriteScreen->bom, buffers[i].name );
      if (bo && (buffers[i].flags & VERITE_DRI2_BUFFER_PINNED))
	 bo->pinned = true;
      verite_bo_reference( &rb->bo, bo );
      verite_bo_unref( bo );
   }

   /* The 16 bit depth buffer has its own encodable pitch */
   if (drb && drawable->w > 0 && drawable->h > 0 &&
       verite_encodable_pitch(drawable->w * 2)) {
      const unsigned pitch = verite_encodable_pitch(drawable->w * 2);
      const uint64_t size = (uint64_t) pitch * drawable->h;

      if (!drb->bo || drb->pitch != pitch || drb->bo->size < size) {
	 struct verite_bo *bo = verite_bo_create( &veriteScreen->bom,
						  ALIGN(size, 4096),
						  VERITE_GEM_DOMAIN_VRAM );
	 verite_bo_reference( &drb->bo, bo );
	 verite_bo_unref( bo );
	 drb->pitch = pitch;
      }
   }

   vmesa->dirty |= VERITE_UPLOAD_CONTEXT | VERITE_UPLOAD_SCISSOR;
   driUpdateFramebufferSize( &vmesa->glCtx, drawable );
}

/*
 * Check if drawable has been invalidated by dri2InvalidateDrawable().
 * Update renderbuffers if so. This prevents a client from accessing
 * a backbuffer that has a swap pending but not yet completed.
 */
void
veritePrepareRender( veriteContextPtr vmesa )
{
   __DRIcontext *driContext = vmesa->driContext;
   __DRIdrawable *drawable;
   __DRIscreen *screen = driContext->driScreenPriv;

   if (!screen->dri2.loader)
      return;

   drawable = driContext->driDrawablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 verite_update_renderbuffers( driContext, drawable );

      veriteUpdateDrawBuffer( &vmesa->glCtx );
      driContext->dri2.draw_stamp = drawable->dri2.stamp;
   }

   drawable = driContext->driReadablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
	 verite_update_renderbuffers( driContext, drawable );
      driContext->dri2.read_stamp = drawable->dri2.stamp;
   }
}


/* Force the context `c' to be the current context and associate with it
 * buffer `b'.
 */
GLboolean
veriteMakeCurrent( __DRIcontext *driContextPriv,
                 __DRIdrawable *driDrawPriv,
                 __DRIdrawable *driReadPriv )
{
   GET_CURRENT_CONTEXT(curCtx);
   struct gl_framebuffer *drfb, *readfb;
   veriteContextPtr vmesa;

   vmesa = driContextPriv ? (veriteContextPtr) driContextPriv->driverPrivate
			  : NULL;

   /* Pending commands to the previous context are flushed before it is
    * released.
    */
   if (curCtx && (veriteContextPtr) curCtx != vmesa)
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
      verite_update_renderbuffers( driContextPriv, driDrawPriv );
      driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
   }
   if (driReadPriv && driDrawPriv != driReadPriv) {
      verite_update_renderbuffers( driContextPriv, driReadPriv );
      driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
   }

   vmesa->new_state |= VERITE_NEW_CONTEXT | VERITE_NEW_CLIP;
   vmesa->dirty = VERITE_UPLOAD_ALL;

   _mesa_make_current( &vmesa->glCtx, drfb, readfb );
   _mesa_update_state( &vmesa->glCtx );
   veriteUpdateDrawBuffer( &vmesa->glCtx );

   return GL_TRUE;
}


/* Force the context `c' to be unbound from its buffer.
 */
GLboolean
veriteUnbindContext( __DRIcontext *driContextPriv )
{
   /* Unset current context and dispatch table */
   _mesa_make_current( NULL, NULL, NULL );

   return GL_TRUE;
}
