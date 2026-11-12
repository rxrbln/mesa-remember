/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_context.c
 * Context creation and binding.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sis315_context.h"
#include "sis315_ioctl.h"
#include "sis315_pixel.h"
#include "sis315_span.h"
#include "sis315_state.h"
#include "sis315_tex.h"
#include "sis315_tnl.h"
#include "sis315_tris.h"
#include "sis315_xtex.h"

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

/* Soft limit of one submission, the vendor ICD used 128 KB packet buffers */
#define SIS315_STREAM_SOFT_LIMIT	(256 * 1024)

int SIS315_DEBUG = 0;

static const struct debug_control debug_control[] = {
   { "fall",  DEBUG_FALLBACKS },
   { "ioctl", DEBUG_IOCTL },
   { "dri",   DEBUG_DRI },
   { "dump",  DEBUG_DUMP },
   { "blendcolor", DEBUG_BLEND_COLOR },
   { NULL,    0 }
};

static const GLubyte *
sis315GetString(struct gl_context *ctx, GLenum name)
{
   struct sis315_context *smesa = SIS315_CONTEXT(ctx);

   switch (name) {
   case GL_VENDOR:
      return (const GLubyte *) "SiS";
   case GL_RENDERER:
      return (const GLubyte *) sis315GetRendererString(smesa->screen);
   default:
      return NULL;
   }
}

GLboolean
sis315CreateContext(gl_api api, const struct gl_config *glVisual,
                    __DRIcontext *driContextPriv,
                    const struct __DriverContextConfig *ctx_config,
                    unsigned *error, void *sharedContextPrivate)
{
   __DRIscreen *sPriv = driContextPriv->driScreenPriv;
   struct sis315_screen *screen = sPriv->driverPrivate;
   struct gl_context *ctx, *shareCtx;
   struct sis315_context *smesa;
   struct dd_function_table functions;
   unsigned units;

   if (ctx_config->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
      *error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
      return GL_FALSE;
   }
   if (ctx_config->attribute_mask) {
      *error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
      return GL_FALSE;
   }

   smesa = align_calloc(sizeof(*smesa), 16);
   if (smesa == NULL) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   smesa->screen = screen;
   smesa->chip = screen->chip;
   smesa->driContext = driContextPriv;
   smesa->burst = SIS315_BURST_CLOSED;
   smesa->stream_limit = MIN2(screen->max_submit, SIS315_STREAM_SOFT_LIMIT) / 4;

   driParseConfigFiles(&smesa->optionCache, &screen->optionCache,
                       sPriv->myNum, "sis315", NULL, NULL, NULL, 0, NULL, 0);

   _mesa_init_driver_functions(&functions);
   _tnl_init_driver_draw_function(&functions);
   functions.GetString = sis315GetString;
   sis315InitTextureFuncs(&functions);
   sis315InitIoctlFuncs(&functions);
   sis315InitPixelFuncs(&functions);
   sis315InitRenderbufferFuncs(&functions);

   shareCtx = sharedContextPrivate ?
              &((struct sis315_context *) sharedContextPrivate)->glCtx : NULL;

   if (!_mesa_initialize_context(&smesa->glCtx, api, glVisual, shareCtx,
                                 &functions)) {
      driDestroyOptionCache(&smesa->optionCache);
      align_free(smesa);
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   ctx = &smesa->glCtx;
   driContextPriv->driverPrivate = smesa;
   driContextSetFlags(ctx, ctx_config->flags);

   _mesa_meta_init(ctx);

   SIS315_DEBUG = parse_debug_string(getenv("SIS315_DEBUG"), debug_control);

   /* Stage 1 is known for the 315 family only, the 660 slot ids for stage 0 */
   units = sis315_is_330(smesa->chip) ? 1 : SIS315_MAX_TEXTURES;
   ctx->Const.MaxTextureUnits = units;
   ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits = units;
   ctx->Const.MaxTextureCoordUnits = units;
   ctx->Const.MaxCombinedTextureImageUnits = units;

   ctx->Const.MaxTextureSize = SIS315_MAX_TEXTURE_SIZE;
   ctx->Const.Max3DTextureLevels = 1;
   ctx->Const.MaxCubeTextureLevels = 1;
   ctx->Const.StripTextureBorder = GL_TRUE;

   /* Wide lines and points are drawn as triangles */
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
   ctx->Const.MaxRenderbufferSize = SIS315_MAX_TEXTURE_SIZE;

   smesa->texture_depth = driQueryOptioni(&smesa->optionCache, "texture_depth");
   if (smesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_FB)
      smesa->texture_depth = glVisual->rgbBits >= 24 ?
                             DRI_CONF_TEXTURE_DEPTH_32 :
                             DRI_CONF_TEXTURE_DEPTH_16;
   smesa->dxt = driQueryOptionb(&smesa->optionCache, "sis315_dxt");
   smesa->coarse_z = smesa->screen->coarse_z && glVisual->depthBits &&
                     driQueryOptionb(&smesa->optionCache, "sis315_coarsez");
   smesa->zfill = driQueryOptionb(&smesa->optionCache, "sis315_zfill");
   smesa->strips = driQueryOptioni(&smesa->optionCache, "sis315_strips");
   sis315VbufInit(smesa);
   if (!sis315_is_330(smesa->chip)) {
      smesa->tex_swizzle = driQueryOptioni(&smesa->optionCache, "sis315_texswizzle");
      smesa->z_swizzle = glVisual->depthBits ?
                         driQueryOptioni(&smesa->optionCache, "sis315_zswizzle") : 0;
   }

   _swrast_CreateContext(ctx);
   _vbo_CreateContext(ctx, false);
   _tnl_CreateContext(ctx);
   _swsetup_CreateContext(ctx);

   /* Fog factors per vertex in the specular alpha (0x8b04 bit 25) */
   _swrast_allow_pixel_fog(ctx, GL_FALSE);
   _swrast_allow_vertex_fog(ctx, GL_TRUE);
   _tnl_allow_pixel_fog(ctx, GL_FALSE);
   _tnl_allow_vertex_fog(ctx, GL_TRUE);

   ctx->Extensions.ARB_texture_border_clamp = true;
   ctx->Extensions.ARB_texture_env_combine = true;
   /* GL_TEXTUREn = combiner source 6 + stage (TRACE-NOTES "Crossbar") */
   ctx->Extensions.ARB_texture_env_crossbar = true;
   ctx->Extensions.ARB_texture_env_dot3 = true;
   ctx->Extensions.EXT_texture_env_dot3 = true;
   ctx->Extensions.EXT_blend_minmax = true;
   if (smesa->dxt) {
      ctx->Extensions.ANGLE_texture_compression_dxt = true;
      ctx->Extensions.EXT_texture_compression_s3tc = true;
   }

   sis315DDInitStateFuncs(ctx);
   sis315DDInitState(smesa);
   sis315InitTriFuncs(ctx);
   sis315InitTnl(ctx);
   sis315XtexInit(smesa);
   sis315DDInitSpanFuncs(ctx);

   sis315_cmdbuf_init(&smesa->cmdbuf);

   if (driQueryOptionb(&smesa->optionCache, "no_rast")) {
      fprintf(stderr, "sis315: disabling 3D acceleration\n");
      sis315Fallback(ctx, SIS315_FALLBACK_DISABLE, GL_TRUE);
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
   sis315_cmdbuf_fini(&smesa->cmdbuf);
   sis315DestroyTnl(smesa);
   sis315XtexDestroy(smesa);
   sis315VbufDestroy(smesa);
   driDestroyOptionCache(&smesa->optionCache);
   align_free(smesa);
   return GL_FALSE;
}

void
sis315DestroyContext(__DRIcontext *driContextPriv)
{
   struct sis315_context *smesa = driContextPriv->driverPrivate;
   GET_CURRENT_CONTEXT(cur);
   struct gl_context *ctx;

   if (!smesa)
      return;

   ctx = &smesa->glCtx;
   sis315FlushCmdBuf(smesa);

   _mesa_meta_free(ctx);
   if (cur == ctx)
      _mesa_make_current(NULL, NULL, NULL);

   _swsetup_DestroyContext(ctx);
   _tnl_DestroyContext(ctx);
   _vbo_DestroyContext(ctx);
   _swrast_DestroyContext(ctx);
   _mesa_free_context_data(ctx, true);

   sis315_cmdbuf_fini(&smesa->cmdbuf);
   sis315DestroyTnl(smesa);
   sis315XtexDestroy(smesa);
   sis315_bo_reference(&smesa->bitmap_bo, NULL);
   free(smesa->bitmap_texels);
   free(smesa->scratch);
   sis315VbufDestroy(smesa);
   driDestroyOptionCache(&smesa->optionCache);
   align_free(smesa);
   driContextPriv->driverPrivate = NULL;
}

GLboolean
sis315MakeCurrent(__DRIcontext *driContextPriv, __DRIdrawable *driDrawPriv,
                  __DRIdrawable *driReadPriv)
{
   GET_CURRENT_CONTEXT(curCtx);
   struct gl_framebuffer *drfb, *readfb;
   struct sis315_context *smesa;

   smesa = driContextPriv ? driContextPriv->driverPrivate : NULL;

   if (curCtx && (struct sis315_context *) curCtx != smesa)
      _mesa_flush(curCtx);

   if (!smesa) {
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
      sis315_update_renderbuffers(driContextPriv, driDrawPriv);
      driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
   }
   if (driReadPriv && driDrawPriv != driReadPriv) {
      sis315_update_renderbuffers(driContextPriv, driReadPriv);
      driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
   }

   _mesa_make_current(&smesa->glCtx, drfb, readfb);
   _mesa_update_state(&smesa->glCtx);
   sis315UpdateDrawBuffer(&smesa->glCtx);

   return GL_TRUE;
}

GLboolean
sis315UnbindContext(__DRIcontext *driContextPriv)
{
   _mesa_make_current(NULL, NULL, NULL);
   return GL_TRUE;
}
