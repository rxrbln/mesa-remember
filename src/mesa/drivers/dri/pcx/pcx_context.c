/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pcx_context.c
 * Context creation and binding.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pcx_context.h"
#include "pcx_ioctl.h"
#include "pcx_span.h"
#include "pcx_state.h"
#include "pcx_tex.h"
#include "pcx_tris.h"

#include "main/api_exec.h"
#include "main/context.h"
#include "main/extensions.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "main/state.h"
#include "main/version.h"
#include "main/vtxfmt.h"
#include "util/os_time.h"
#include "util/u_memory.h"
#include "util/debug.h"

#include "drivers/common/driverfuncs.h"
#include "drivers/common/meta.h"

#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "vbo/vbo.h"
#include "tnl/tnl.h"

#include "utils.h"

int PCX_DEBUG = 0;

static const struct debug_control debug_control[] = {
   { "fall",  DEBUG_FALLBACKS },
   { "ioctl", DEBUG_IOCTL },
   { "dri",   DEBUG_DRI },
   { "stats", DEBUG_STATS },
   { NULL,    0 }
};

static const GLubyte *
pcxGetString(struct gl_context *ctx, GLenum name)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);

   switch (name) {
   case GL_VENDOR:
      return (const GLubyte *) "NEC / VideoLogic";
   case GL_RENDERER:
      return (const GLubyte *) pcxGetRendererString(pmesa->screen);
   default:
      return NULL;
   }
}

static void
pcx_print_stats(const struct pcx_context *pmesa)
{
   const struct pcx_stats *st = &pmesa->scene.stats;

   fprintf(stderr, "pcx: %u triangles, %u polygons, %u culled, %u flat depth planes, "
           "%u hue splits, %u renders (%u partial), %u volumes (%u faces), %u non convex\n",
           st->tris, st->polys, st->culled, st->flat_planes, st->splits, st->renders,
           st->partial, pmesa->vstats.volumes, pmesa->vstats.faces, pmesa->vstats.nonconvex);
}

GLboolean
pcxCreateContext(gl_api api, const struct gl_config *glVisual,
                 __DRIcontext *driContextPriv,
                 const struct __DriverContextConfig *ctx_config,
                 unsigned *error, void *sharedContextPrivate)
{
   __DRIscreen *sPriv = driContextPriv->driScreenPriv;
   struct pcx_screen *screen = sPriv->driverPrivate;
   struct gl_context *ctx, *shareCtx;
   struct pcx_context *pmesa;
   struct dd_function_table functions;

   if (ctx_config->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
      *error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
      return GL_FALSE;
   }
   if (ctx_config->attribute_mask) {
      *error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
      return GL_FALSE;
   }

   pmesa = align_calloc(sizeof(*pmesa), 16);
   if (pmesa == NULL) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }
   pmesa->screen = screen;
   pmesa->caps = &screen->caps;
   pmesa->driContext = driContextPriv;

   if (!pcx_scene_init(&pmesa->scene, &screen->caps, &screen->tex) ||
       !pcxInitParamSets(pmesa)) {
      fprintf(stderr, "pcx: no parameter memory\n");
      pcxFiniParamSets(pmesa);
      pcx_scene_fini(&pmesa->scene);
      align_free(pmesa);
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   driParseConfigFiles(&pmesa->optionCache, &screen->optionCache,
                       sPriv->myNum, "pcx", NULL, NULL, NULL, 0, NULL, 0);

   _mesa_init_driver_functions(&functions);
   _tnl_init_driver_draw_function(&functions);
   functions.GetString = pcxGetString;
   pcxInitTextureFuncs(&functions);
   pcxInitIoctlFuncs(&functions);
   pcxInitRenderbufferFuncs(&functions);
   pcxInitBitmapFuncs(&functions);

   shareCtx = sharedContextPrivate ?
              &((struct pcx_context *) sharedContextPrivate)->glCtx : NULL;
   if (!_mesa_initialize_context(&pmesa->glCtx, api, glVisual, shareCtx,
                                 &functions)) {
      driDestroyOptionCache(&pmesa->optionCache);
      pcxFiniParamSets(pmesa);
      pcx_scene_fini(&pmesa->scene);
      align_free(pmesa);
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   ctx = &pmesa->glCtx;
   driContextPriv->driverPrivate = pmesa;
   driContextSetFlags(ctx, ctx_config->flags);
   _mesa_meta_init(ctx);

   PCX_DEBUG = parse_debug_string(getenv("PCX_DEBUG"), debug_control);
   pmesa->perf.t_last = os_time_get_nano();
   /* swrast's depth buffer starts uncleared: the first depth clear clears it */
   pmesa->soft_depth_used = true;
   pmesa->clear_depth = 1.0f;

   /* one texture per surface (CAPS 2.4) */
   ctx->Const.MaxTextureUnits = 1;
   ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits = 1;
   ctx->Const.MaxTextureCoordUnits = 1;
   ctx->Const.MaxCombinedTextureImageUnits = 1;
   ctx->Const.MaxTextureLodBias = 7.0f;
   ctx->Const.MaxTextureSize = PCX_MAX_TEXTURE_SIZE;
   ctx->Const.Max3DTextureLevels = 1;
   ctx->Const.MaxCubeTextureLevels = 1;
   ctx->Const.StripTextureBorder = GL_TRUE;

   /* lines and points are quads: 1 .. 64 pixels (GUIDE 10a) */
   ctx->Const.MinLineWidth = 1.0;
   ctx->Const.MinLineWidthAA = 1.0;
   ctx->Const.MaxLineWidth = 64.0;
   ctx->Const.MaxLineWidthAA = 64.0;
   ctx->Const.LineWidthGranularity = 1.0;
   ctx->Const.MinPointSize = 1.0;
   ctx->Const.MinPointSizeAA = 1.0;
   ctx->Const.MaxPointSize = 64.0;
   ctx->Const.MaxPointSizeAA = 64.0;
   ctx->Const.PointSizeGranularity = 1.0;

   ctx->Const.MaxDrawBuffers = 1;
   ctx->Const.MaxColorAttachments = 1;
   ctx->Const.MaxRenderbufferSize = PCX_MAX_DIM;
   ctx->Const.MaxViewportWidth = PCX_MAX_DIM;
   ctx->Const.MaxViewportHeight = PCX_MAX_DIM;

   _swrast_CreateContext(ctx);
   _vbo_CreateContext(ctx, false);
   _tnl_CreateContext(ctx);
   _swsetup_CreateContext(ctx);

   /* fog factors per vertex for the fog pass and swrast; the TSP fogs per pixel */
   _swrast_allow_pixel_fog(ctx, GL_FALSE);
   _swrast_allow_vertex_fog(ctx, GL_TRUE);
   _tnl_allow_pixel_fog(ctx, GL_FALSE);
   _tnl_allow_vertex_fog(ctx, GL_TRUE);

   ctx->Extensions.ARB_texture_border_clamp = true;
   /* non power of two images rescaled to square power of two maps */
   ctx->Extensions.ARB_texture_non_power_of_two = true;

   pcxDDInitStateFuncs(ctx);
   pcxDDInitState(pmesa);
   pcxInitTriFuncs(ctx);
   pcxDDInitSpanFuncs(ctx);

   if (driQueryOptionb(&screen->optionCache, "no_rast")) {
      fprintf(stderr, "pcx: disabling 3D acceleration\n");
      FALLBACK(pmesa, PCX_FALLBACK_DISABLE, GL_TRUE);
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
   pcxFiniParamSets(pmesa);
   pcx_scene_fini(&pmesa->scene);
   driDestroyOptionCache(&pmesa->optionCache);
   align_free(pmesa);
   return GL_FALSE;
}

void
pcxDestroyContext(__DRIcontext *driContextPriv)
{
   struct pcx_context *pmesa = driContextPriv->driverPrivate;
   GET_CURRENT_CONTEXT(cur);
   struct gl_context *ctx;

   if (!pmesa)
      return;
   ctx = &pmesa->glCtx;
   pcxRenderScene(pmesa, PCX_R_DESTROY);
   if (PCX_DEBUG & DEBUG_STATS) {
      pcxPerfPrint(pmesa);
      pcx_print_stats(pmesa);
   }

   _mesa_meta_free(ctx);
   if (cur == ctx)
      _mesa_make_current(NULL, NULL, NULL);
   _swsetup_DestroyContext(ctx);
   _tnl_DestroyContext(ctx);
   _vbo_DestroyContext(ctx);
   _swrast_DestroyContext(ctx);
   _mesa_free_context_data(ctx, true);

   pcxFiniParamSets(pmesa);
   pcx_scene_fini(&pmesa->scene);
   free(pmesa->vtris);
   if (pmesa->fold_ht)
      _mesa_hash_table_u64_destroy(pmesa->fold_ht);
   free(pmesa->fold_recs);
   free(pmesa->fold_pos);
   free(pmesa->fold_col);
   pcxBitmapCacheFini(pmesa);
   driDestroyOptionCache(&pmesa->optionCache);
   align_free(pmesa);
   driContextPriv->driverPrivate = NULL;
}

GLboolean
pcxMakeCurrent(__DRIcontext *driContextPriv, __DRIdrawable *driDrawPriv,
               __DRIdrawable *driReadPriv)
{
   GET_CURRENT_CONTEXT(curCtx);
   struct gl_framebuffer *drfb, *readfb;
   struct pcx_context *pmesa;

   pmesa = driContextPriv ? driContextPriv->driverPrivate : NULL;
   if (curCtx && (struct pcx_context *) curCtx != pmesa) {
      pcxRenderScene(PCX_CONTEXT(curCtx), PCX_R_MAKECURRENT);
      _mesa_flush(curCtx);
   }
   if (!pmesa) {
      _mesa_make_current(NULL, NULL, NULL);
      return GL_TRUE;
   }
   /* rebinding the current context to its drawables renders nothing */
   if ((struct pcx_context *) curCtx != pmesa || pmesa->bound_draw != driDrawPriv ||
       pmesa->bound_read != driReadPriv)
      pcxRenderScene(pmesa, PCX_R_MAKECURRENT);
   pmesa->bound_draw = driDrawPriv;
   pmesa->bound_read = driReadPriv;

   if (driDrawPriv == NULL && driReadPriv == NULL) {
      drfb = _mesa_get_incomplete_framebuffer();
      readfb = drfb;
   } else {
      drfb = driDrawPriv->driverPrivate;
      readfb = driReadPriv->driverPrivate;
   }
   if (driDrawPriv) {
      pcx_update_renderbuffers(driContextPriv, driDrawPriv);
      driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
   }
   if (driReadPriv && driDrawPriv != driReadPriv) {
      pcx_update_renderbuffers(driContextPriv, driReadPriv);
      driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
   }

   _mesa_make_current(&pmesa->glCtx, drfb, readfb);
   _mesa_update_state(&pmesa->glCtx);
   pcxUpdateDrawBuffer(&pmesa->glCtx);
   return GL_TRUE;
}

GLboolean
pcxUnbindContext(__DRIcontext *driContextPriv)
{
   struct pcx_context *pmesa = driContextPriv->driverPrivate;

   if (pmesa) {
      pcxRenderScene(pmesa, PCX_R_MAKECURRENT);
      pmesa->bound_draw = pmesa->bound_read = NULL;
   }
   _mesa_make_current(NULL, NULL, NULL);
   return GL_TRUE;
}
