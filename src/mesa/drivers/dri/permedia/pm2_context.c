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
 * \file pm2_context.c
 * Context creation and the window system buffers of the Permedia 2 driver.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "main/api_exec.h"
#include "main/context.h"
#include "main/extensions.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "main/renderbuffer.h"
#include "main/state.h"
#include "main/version.h"
#include "main/vtxfmt.h"
#include "util/debug.h"
#include "util/u_memory.h"

#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "vbo/vbo.h"
#include "tnl/tnl.h"
#include "tnl/t_pipeline.h"

#include "drivers/common/driverfuncs.h"
#include "drivers/common/meta.h"

#include "drm-uapi/glint_drm.h"
#include "pm2_context.h"
#include "pm2_regs.h"
#include "utils.h"

#if DO_DEBUG
int PM2_DEBUG = 0;
#endif

static const struct debug_control debug_control[] = {
   { "fall",  DEBUG_FALLBACKS },
   { "ioctl", DEBUG_IOCTL },
   { "dri",   DEBUG_DRI },
   { "sync",  DEBUG_SYNC },
   { "tex",   DEBUG_TEX },
   { NULL,    0 }
};


/* glGetString(): the renderer names the chip, the rest is core Mesa's */
static const GLubyte *
pm2GetString(struct gl_context *ctx, GLenum name)
{
   switch (name) {
   case GL_VENDOR:
      return (const GLubyte *) "René Rebe";
   case GL_RENDERER:
      return (const GLubyte *) pm2GetRendererString(PM2_CONTEXT(ctx)->screen);
   default:
      return NULL;
   }
}

GLboolean
pm2CreateContext(gl_api api, const struct gl_config *mesaVis,
                 __DRIcontext *driContextPriv,
                 const struct __DriverContextConfig *ctx_config,
                 unsigned *error, void *sharedContextPrivate)
{
   __DRIscreen *sPriv = driContextPriv->driScreenPriv;
   pm2ScreenPtr screen = (pm2ScreenPtr) sPriv->driverPrivate;
   struct dd_function_table functions;
   struct gl_context *ctx, *shareCtx;
   pm2ContextPtr pm2;

   if (ctx_config->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
      *error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
      return GL_FALSE;
   }
   if (ctx_config->attribute_mask) {
      *error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
      return GL_FALSE;
   }

   pm2 = align_calloc(sizeof(*pm2), 16);
   if (!pm2) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }
   pm2->driContext = driContextPriv;
   pm2->screen = screen;
   pm2->pm3 = screen->pm3;

   driParseConfigFiles(&pm2->optionCache, &screen->optionCache,
                       sPriv->myNum, "permedia", NULL, NULL, NULL, 0, NULL, 0);

   pm2->texture_depth = driQueryOptioni(&pm2->optionCache, "texture_depth");
   if (pm2->texture_depth == DRI_CONF_TEXTURE_DEPTH_FB)
      pm2->texture_depth = mesaVis->rgbBits > 16 ? DRI_CONF_TEXTURE_DEPTH_32 :
                                                   DRI_CONF_TEXTURE_DEPTH_16;

   pm2->subpatch = screen->subpatch &&
                   driQueryOptionb(&pm2->optionCache, "texture_subpatch");

   _mesa_init_driver_functions(&functions);
   functions.GetString = pm2GetString;
   _tnl_init_driver_draw_function(&functions);
   pm2InitTextureFuncs(&functions);
   pm2InitRenderFuncs(&functions);
   pm2InitRenderbufferFuncs(&functions);

   shareCtx = sharedContextPrivate ?
              &((pm2ContextPtr) sharedContextPrivate)->glCtx : NULL;

   if (!_mesa_initialize_context(&pm2->glCtx, api, mesaVis, shareCtx,
                                 &functions)) {
      driDestroyOptionCache(&pm2->optionCache);
      align_free(pm2);
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   ctx = &pm2->glCtx;
   driContextPriv->driverPrivate = pm2;
   driContextSetFlags(ctx, ctx_config->flags);

   _mesa_meta_init(ctx);

   /* 2048 texels per side */
   ctx->Const.MaxTextureSize = 2048;
   ctx->Const.Max3DTextureLevels = 9;
   /* Permedia 3: two texture units */
   ctx->Const.MaxTextureUnits = pm2->pm3 ? 2 : 1;
   ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits = ctx->Const.MaxTextureUnits;
   ctx->Const.MaxTextureCoordUnits = ctx->Const.MaxTextureUnits;
   ctx->Const.MaxCombinedTextureImageUnits = ctx->Const.MaxTextureUnits;
   ctx->Const.StripTextureBorder = GL_TRUE;

   /* aliased points and wide lines are quads, antialiasing is swrast on
    * the Permedia 2; Permedia 3 antialiased points 0.5-16, lines 1-10 (ICD)
    */
   ctx->Const.MinPointSize = 1.0;
   ctx->Const.MaxPointSize = 16.0;
   ctx->Const.MinPointSizeAA = pm2->pm3 ? 0.5 : 1.0;
   ctx->Const.MaxPointSizeAA = pm2->pm3 ? 16.0 : 1.0;
   ctx->Const.PointSizeGranularity = pm2->pm3 ? 0.125 : 1.0;
   ctx->Const.MinLineWidth = 1.0;
   ctx->Const.MaxLineWidth = 16.0;
   ctx->Const.MinLineWidthAA = 1.0;
   ctx->Const.MaxLineWidthAA = pm2->pm3 ? 10.0 : 1.0;
   ctx->Const.LineWidthGranularity = pm2->pm3 ? 0.25 : 1.0;

   ctx->Const.MaxDrawBuffers = 1;
   ctx->Const.MaxColorAttachments = 1;
   ctx->Const.MaxRenderbufferSize = 2048;

   _swrast_CreateContext(ctx);
   _vbo_CreateContext(ctx, false);
   _tnl_CreateContext(ctx);
   _swsetup_CreateContext(ctx);

   /* the Delta unit interpolates per vertex fog factors */
   _swrast_allow_pixel_fog(ctx, GL_FALSE);
   _swrast_allow_vertex_fog(ctx, GL_TRUE);
   _tnl_allow_pixel_fog(ctx, GL_FALSE);
   _tnl_allow_vertex_fog(ctx, GL_TRUE);

   pm2_cmdbuf_init(&pm2->cmdbuf);
   pm2->sync_bo = pm2_bo_create(&screen->bom, 4096, GLINT_GEM_DOMAIN_VRAM);
   if (!pm2->sync_bo) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      goto fail;
   }

   pm2DDInitSpanFuncs(ctx);
   pm2DDInitStateFuncs(ctx);
   pm2InitTriFuncs(ctx);
   pm2InitState(pm2);

#if DO_DEBUG
   PM2_DEBUG = parse_debug_string(getenv("PERMEDIA2_DEBUG"), debug_control);
#endif


   if (driQueryOptionb(&pm2->optionCache, "no_rast")) {
      fprintf(stderr, "permedia: disabling 3D acceleration\n");
      FALLBACK(pm2, PM2_FALLBACK_DISABLE, GL_TRUE);
   }

   /* Permedia 3: 4:2:2 texture types with YUVMode (full range BT.601) */
   ctx->Extensions.MESA_ycbcr_texture = pm2->pm3;
   /* Permedia 3 composite unit: combine and crossbar, DOT3 and color interpolants by swrast */
   ctx->Extensions.ARB_texture_env_combine = pm2->pm3;
   ctx->Extensions.ARB_texture_env_crossbar = pm2->pm3;
   ctx->Extensions.ATI_texture_env_combine3 = pm2->pm3;
   _mesa_override_extensions(ctx);
   _mesa_compute_version(ctx);
   if (ctx->Version < ctx_config->major_version * 10 +
                      ctx_config->minor_version) {
      *error = __DRI_CTX_ERROR_BAD_VERSION;
      goto fail;
   }

   _mesa_initialize_dispatch_tables(ctx);
   _mesa_initialize_vbo_vtxfmt(ctx);

   *error = __DRI_CTX_ERROR_SUCCESS;
   return GL_TRUE;

fail:
   driContextPriv->driverPrivate = NULL;
   _swsetup_DestroyContext(ctx);
   _tnl_DestroyContext(ctx);
   _vbo_DestroyContext(ctx);
   _swrast_DestroyContext(ctx);
   _mesa_meta_free(ctx);
   _mesa_free_context_data(ctx, true);
   pm2_bo_unref(pm2->sync_bo);
   pm2_cmdbuf_fini(&pm2->cmdbuf);
   driDestroyOptionCache(&pm2->optionCache);
   align_free(pm2);
   return GL_FALSE;
}

void
pm2DestroyContext(__DRIcontext *driContextPriv)
{
   pm2ContextPtr pm2 = (pm2ContextPtr) driContextPriv->driverPrivate;
   GET_CURRENT_CONTEXT(cur);
   struct gl_context *ctx;
   unsigned i;

   if (!pm2)
      return;

   ctx = &pm2->glCtx;
   pm2SwFinish(pm2);
   pm2FlushCmdBuf(pm2);

   _mesa_meta_free(ctx);

   if (cur == ctx)
      _mesa_make_current(NULL, NULL, NULL);

   _swsetup_DestroyContext(ctx);
   _tnl_DestroyContext(ctx);
   _vbo_DestroyContext(ctx);
   _swrast_DestroyContext(ctx);

   _mesa_free_context_data(ctx, true);

   pm2_cmdbuf_fini(&pm2->cmdbuf);
   pm2_bo_unref(pm2->sync_bo);
   for (i = 0; i < 2; i++)
      pm2_bo_unref(pm2->throttle_bo[i]);

   driDestroyOptionCache(&pm2->optionCache);
   align_free(pm2);
   driContextPriv->driverPrivate = NULL;
}


static unsigned
pm2_bits_per_pixel(const struct pm2_renderbuffer *rb)
{
   return _mesa_get_format_bytes(rb->base.Base.Format) * 8;
}

/*
 * Engine pitch in pixels of a window system buffer, 0 if not addressable:
 * a partial product width on the Permedia 2, up to 4095 on the Permedia 3
 */
static GLuint
pm2_hw_pitch(const pm2ContextRec *pm2, GLuint pitch, GLuint cpp)
{
   const GLuint w = cpp ? pitch / cpp : 0;

   if (!cpp || (pitch % cpp))
      return 0;
   if (pm2->pm3)
      return w <= PM3_MAX_COORD ? w : 0;
   return pm2_pp_width(w) == w ? w : 0;
}

/**
 * Fetch the color buffers from the window system and allocate the depth
 * buffer with the engine pitch of the color buffers.
 */
void
pm2_update_renderbuffers(__DRIcontext *context, __DRIdrawable *drawable)
{
   __DRIscreen *screen = context->driScreenPriv;
   pm2ContextPtr pm2 = (pm2ContextPtr) context->driverPrivate;
   pm2ScreenPtr pm2Screen = pm2->screen;
   struct pm2_framebuffer *pfb = drawable->driverPrivate;
   struct pm2_renderbuffer *crb, *drb = pfb->depth_rb;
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

   /* the server fills a fake front from the real front */
   if (pm2->front_buffer_dirty)
      pm2->glCtx.Driver.Flush(&pm2->glCtx, 0);

   if (pfb->color_rb[0] &&
       (_mesa_is_front_buffer_drawing(&pfb->base) ||
        _mesa_is_front_buffer_reading(&pfb->base) || !pfb->color_rb[1])) {
      attachments[i++] = __DRI_BUFFER_FRONT_LEFT;
      attachments[i++] = pm2_bits_per_pixel(pfb->color_rb[0]);
   }

   if (pfb->color_rb[1]) {
      attachments[i++] = __DRI_BUFFER_BACK_LEFT;
      attachments[i++] = pm2_bits_per_pixel(pfb->color_rb[1]);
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
      struct pm2_renderbuffer *rb;
      struct pm2_bo *bo;

      switch (buffers[i].attachment) {
      case __DRI_BUFFER_FRONT_LEFT:
      case __DRI_BUFFER_FAKE_FRONT_LEFT:
         rb = pfb->color_rb[0];
         break;
      case __DRI_BUFFER_BACK_LEFT:
         rb = pfb->color_rb[1];
         break;
      default:
         fprintf(stderr, "permedia: unhandled buffer attachment %d\n",
                 buffers[i].attachment);
         continue;
      }

      if (rb == NULL)
         continue;

      rb->pitch = buffers[i].pitch;
      rb->cpp = buffers[i].cpp;
      rb->hw_pitch = pm2_hw_pitch(pm2, rb->pitch, rb->cpp);

      if (rb->bo && rb->bo->name == buffers[i].name)
         continue;

      if (PM2_DEBUG & DEBUG_DRI)
         fprintf(stderr, "attaching buffer %d, at %d, cpp %d, pitch %d%s\n",
                 buffers[i].name, buffers[i].attachment, buffers[i].cpp,
                 buffers[i].pitch, rb->hw_pitch ? "" : " (software)");

      bo = pm2_bo_open_name(&pm2Screen->bom, buffers[i].name);
      pm2_bo_reference(&rb->bo, bo);
      pm2_bo_unref(bo);
   }

   /* the depth buffer shares the pitch in pixels of the color buffers */
   crb = pfb->color_rb[1] ? pfb->color_rb[1] : pfb->color_rb[0];
   if (drb && crb && crb->bo && crb->hw_pitch && drawable->h > 0) {
      const uint64_t size = (uint64_t) crb->hw_pitch * drb->cpp * drawable->h;

      if (!drb->bo || drb->hw_pitch != crb->hw_pitch || drb->bo->size < size) {
         struct pm2_bo *bo = pm2_bo_create(&pm2Screen->bom, ALIGN(size, 4096),
                                           GLINT_GEM_DOMAIN_VRAM);

         pm2_bo_reference(&drb->bo, bo);
         pm2_bo_unref(bo);
         drb->hw_pitch = crb->hw_pitch;
         drb->pitch = crb->hw_pitch * drb->cpp;
      }
      if (pfb->stencil_rb) {
         pm2_bo_reference(&pfb->stencil_rb->bo, drb->bo);
         pfb->stencil_rb->hw_pitch = drb->hw_pitch;
         pfb->stencil_rb->pitch = drb->pitch;
      }
   }

   pm2->new_gl_state |= _NEW_BUFFERS;
   driUpdateFramebufferSize(&pm2->glCtx, drawable);
}

/*
 * Check if drawable has been invalidated by dri2InvalidateDrawable().
 * Update renderbuffers if so. This prevents a client from accessing
 * a backbuffer that has a swap pending but not yet completed.
 */
void
pm2PrepareRender(pm2ContextPtr pm2)
{
   __DRIcontext *driContext = pm2->driContext;
   __DRIdrawable *drawable;
   __DRIscreen *screen = driContext->driScreenPriv;

   if (!screen->dri2.loader)
      return;

   drawable = driContext->driDrawablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
         pm2_update_renderbuffers(driContext, drawable);

      pm2UpdateDrawBuffer(&pm2->glCtx);
      driContext->dri2.draw_stamp = drawable->dri2.stamp;
   }

   drawable = driContext->driReadablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
         pm2_update_renderbuffers(driContext, drawable);
      driContext->dri2.read_stamp = drawable->dri2.stamp;
   }
}
