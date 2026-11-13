/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file lynx3d_context.c
 * Context creation and binding.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lynx3d_context.h"
#include "lynx3d_ioctl.h"
#include "lynx3d_span.h"
#include "lynx3d_state.h"
#include "lynx3d_tex.h"
#include "lynx3d_tris.h"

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

#include "drivers/common/driverfuncs.h"
#include "drivers/common/meta.h"

#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "vbo/vbo.h"
#include "tnl/tnl.h"

#include "utils.h"

/* Soft limit of one submission */
#define LYNX3D_STREAM_SOFT_LIMIT	(128 * 1024)

int LYNX3D_DEBUG = 0;

static const struct debug_control debug_control[] = {
   { "fall",  DEBUG_FALLBACKS },
   { "ioctl", DEBUG_IOCTL },
   { "dri",   DEBUG_DRI },
   { "dump",  DEBUG_DUMP },
   { NULL,    0 }
};

static const GLubyte *
lynx3dGetString(struct gl_context *ctx, GLenum name)
{
   struct lynx3d_context *lmesa = LYNX3D_CONTEXT(ctx);

   switch (name) {
   case GL_VENDOR:
      return (const GLubyte *) "Silicon Motion";
   case GL_RENDERER:
      return (const GLubyte *) lynx3dGetRendererString(lmesa->screen);
   default:
      return NULL;
   }
}

GLboolean
lynx3dCreateContext(gl_api api, const struct gl_config *glVisual,
                    __DRIcontext *driContextPriv,
                    const struct __DriverContextConfig *ctx_config,
                    unsigned *error, void *sharedContextPrivate)
{
   __DRIscreen *sPriv = driContextPriv->driScreenPriv;
   struct lynx3d_screen *screen = sPriv->driverPrivate;
   struct gl_context *ctx, *shareCtx;
   struct lynx3d_context *lmesa;
   struct dd_function_table functions;

   if (ctx_config->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
      *error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
      return GL_FALSE;
   }
   if (ctx_config->attribute_mask) {
      *error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
      return GL_FALSE;
   }

   lmesa = align_calloc(sizeof(*lmesa), 16);
   if (lmesa == NULL) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   lmesa->screen = screen;
   lmesa->chip = screen->chip;
   lmesa->driContext = driContextPriv;
   lmesa->stream_limit = MIN2(screen->max_submit, LYNX3D_STREAM_SOFT_LIMIT) / 4;
   lmesa->gen = 1;

   driParseConfigFiles(&lmesa->optionCache, &screen->optionCache,
                       sPriv->myNum, "lynx3d", NULL, NULL, NULL, 0, NULL, 0);

   _mesa_init_driver_functions(&functions);
   _tnl_init_driver_draw_function(&functions);
   functions.GetString = lynx3dGetString;
   lynx3dInitTextureFuncs(&functions);
   lynx3dInitIoctlFuncs(&functions);
   lynx3dInitRenderbufferFuncs(&functions);

   shareCtx = sharedContextPrivate ?
              &((struct lynx3d_context *) sharedContextPrivate)->glCtx : NULL;

   if (!_mesa_initialize_context(&lmesa->glCtx, api, glVisual, shareCtx,
                                 &functions)) {
      driDestroyOptionCache(&lmesa->optionCache);
      align_free(lmesa);
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   ctx = &lmesa->glCtx;
   driContextPriv->driverPrivate = lmesa;
   driContextSetFlags(ctx, ctx_config->flags);

   _mesa_meta_init(ctx);

   LYNX3D_DEBUG = parse_debug_string(getenv("LYNX3D_DEBUG"), debug_control);

   /* Texture 2 only with lynx3d_tex2 where the kernel accepts it */
   ctx->Const.MaxTextureUnits = screen->q.tex2 ? 2 : 1;
   ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits =
      ctx->Const.MaxTextureUnits;
   ctx->Const.MaxTextureCoordUnits = ctx->Const.MaxTextureUnits;
   ctx->Const.MaxCombinedTextureImageUnits = ctx->Const.MaxTextureUnits;
   ctx->Const.MaxTextureLodBias = 7.0f;

   ctx->Const.MaxTextureSize = LYNX3D_MAX_TEXTURE_SIZE;
   ctx->Const.Max3DTextureLevels = 1;
   ctx->Const.MaxCubeTextureLevels = 1;
   ctx->Const.StripTextureBorder = GL_TRUE;

   /* Lines and points are drawn as triangles */
   ctx->Const.MinLineWidth = 1.0;
   ctx->Const.MinLineWidthAA = 1.0;
   ctx->Const.MaxLineWidth = 16.0;
   ctx->Const.MaxLineWidthAA = 16.0;
   ctx->Const.LineWidthGranularity = 1.0;
   ctx->Const.MinPointSize = 1.0;
   ctx->Const.MinPointSizeAA = 1.0;
   ctx->Const.MaxPointSize = 16.0;
   ctx->Const.MaxPointSizeAA = 16.0;
   ctx->Const.PointSizeGranularity = 1.0;

   ctx->Const.MaxDrawBuffers = 1;
   ctx->Const.MaxColorAttachments = 1;
   ctx->Const.MaxRenderbufferSize = LYNX3D_MAX_TEXTURE_SIZE;

   lmesa->texture_depth = driQueryOptioni(&lmesa->optionCache, "texture_depth");
   if (lmesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_FB)
      lmesa->texture_depth = glVisual->rgbBits >= 24 ?
                             DRI_CONF_TEXTURE_DEPTH_32 :
                             DRI_CONF_TEXTURE_DEPTH_16;
   lmesa->strips = driQueryOptionb(&lmesa->optionCache, "lynx3d_strips");

   _swrast_CreateContext(ctx);
   _vbo_CreateContext(ctx, false);
   _tnl_CreateContext(ctx);
   _swsetup_CreateContext(ctx);

   /* Fog factors per vertex in the specular alpha (local fog) */
   _swrast_allow_pixel_fog(ctx, GL_FALSE);
   _swrast_allow_vertex_fog(ctx, GL_TRUE);
   _tnl_allow_pixel_fog(ctx, GL_FALSE);
   _tnl_allow_vertex_fog(ctx, GL_TRUE);

   ctx->Extensions.ARB_texture_border_clamp = true;
   /* GL 1.3: cube maps and the combiner ops the DPRC8 unit lacks by swrast */
   ctx->Extensions.ARB_texture_cube_map = true;
   ctx->Extensions.ARB_texture_env_combine = true;
   ctx->Extensions.ARB_texture_env_dot3 = true;
   if (screen->q.dxt) {
      ctx->Extensions.ANGLE_texture_compression_dxt = true;
      ctx->Extensions.EXT_texture_compression_s3tc = true;
   }

   lynx3dDDInitStateFuncs(ctx);
   lynx3dDDInitState(lmesa);
   lynx3dInitTriFuncs(ctx);
   lynx3dDDInitSpanFuncs(ctx);

   lynx3d_cmdbuf_init(&lmesa->cmdbuf);

   if (driQueryOptionb(&lmesa->optionCache, "no_rast")) {
      fprintf(stderr, "lynx3d: disabling 3D acceleration\n");
      FALLBACK(lmesa, LYNX3D_FALLBACK_DISABLE, GL_TRUE);
   }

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
   lynx3d_cmdbuf_fini(&lmesa->cmdbuf);
   driDestroyOptionCache(&lmesa->optionCache);
   align_free(lmesa);
   return GL_FALSE;
}

void
lynx3dDestroyContext(__DRIcontext *driContextPriv)
{
   struct lynx3d_context *lmesa = driContextPriv->driverPrivate;
   GET_CURRENT_CONTEXT(cur);
   struct gl_context *ctx;

   if (!lmesa)
      return;

   ctx = &lmesa->glCtx;
   lynx3dFlushCmdBuf(lmesa);

   _mesa_meta_free(ctx);
   if (cur == ctx)
      _mesa_make_current(NULL, NULL, NULL);

   _swsetup_DestroyContext(ctx);
   _tnl_DestroyContext(ctx);
   _vbo_DestroyContext(ctx);
   _swrast_DestroyContext(ctx);
   _mesa_free_context_data(ctx, true);

   lynx3d_cmdbuf_fini(&lmesa->cmdbuf);
   lynx3dStagingFini(lmesa);
   free(lmesa->scratch);
   free(lmesa->clip_verts);
   driDestroyOptionCache(&lmesa->optionCache);
   align_free(lmesa);
   driContextPriv->driverPrivate = NULL;
}

GLboolean
lynx3dMakeCurrent(__DRIcontext *driContextPriv, __DRIdrawable *driDrawPriv,
                  __DRIdrawable *driReadPriv)
{
   GET_CURRENT_CONTEXT(curCtx);
   struct gl_framebuffer *drfb, *readfb;
   struct lynx3d_context *lmesa;

   lmesa = driContextPriv ? driContextPriv->driverPrivate : NULL;

   if (curCtx && (struct lynx3d_context *) curCtx != lmesa)
      _mesa_flush(curCtx);

   if (!lmesa) {
      _mesa_make_current(NULL, NULL, NULL);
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
      lynx3d_update_renderbuffers(driContextPriv, driDrawPriv);
      driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
   }
   if (driReadPriv && driDrawPriv != driReadPriv) {
      lynx3d_update_renderbuffers(driContextPriv, driReadPriv);
      driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
   }

   _mesa_make_current(&lmesa->glCtx, drfb, readfb);
   _mesa_update_state(&lmesa->glCtx);
   lynx3dUpdateDrawBuffer(&lmesa->glCtx);

   return GL_TRUE;
}

GLboolean
lynx3dUnbindContext(__DRIcontext *driContextPriv)
{
   _mesa_make_current(NULL, NULL, NULL);
   return GL_TRUE;
}
