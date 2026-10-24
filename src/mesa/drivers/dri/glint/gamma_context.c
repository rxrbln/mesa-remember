/*
 * Copyright 2001 by Alan Hourihane.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission to use, copy, modify, distribute, and sell this software and its
 * documentation for any purpose is hereby granted without fee, provided that
 * the above copyright notice appear in all copies and that both that
 * copyright notice and this permission notice appear in supporting
 * documentation, and that the name of Alan Hourihane not be used in
 * advertising or publicity pertaining to distribution of the software without
 * specific, written prior permission.  Alan Hourihane makes no representations
 * about the suitability of this software for any purpose.  It is provided
 * "as is" without express or implied warranty.
 *
 * ALAN HOURIHANE DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE,
 * INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS, IN NO
 * EVENT SHALL ALAN HOURIHANE BE LIABLE FOR ANY SPECIAL, INDIRECT OR
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE,
 * DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
 * TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 *
 * Authors:  Alan Hourihane, <alanh@tungstengraphics.com>
 *
 * 3DLabs Gamma driver.
 *
 */

#include <stdio.h>
#include <stdlib.h>

#include "main/mtypes.h"
#include "main/context.h"
#include "main/extensions.h"
#include "main/framebuffer.h"
#include "main/state.h"
#include "main/version.h"
#include "main/vtxfmt.h"
#include "main/api_exec.h"
#include "math/m_matrix.h"
#include "util/u_memory.h"

#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "vbo/vbo.h"
#include "tnl/tnl.h"
#include "tnl/t_pipeline.h"

#include "drivers/common/driverfuncs.h"
#include "drivers/common/meta.h"

#include "gamma_context.h"
#include "gamma_ioctl.h"
#include "gamma_tris.h"
#include "gamma_vb.h"

extern const struct tnl_pipeline_stage _gamma_render_stage;

static const struct tnl_pipeline_stage *gamma_pipeline[] = {
   &_tnl_vertex_transform_stage,
   &_tnl_normal_transform_stage,
   &_tnl_lighting_stage,
   &_tnl_texgen_stage,
   &_tnl_texture_transform_stage,
   &_tnl_point_attenuation_stage,
   &_tnl_vertex_program_stage,
   &_tnl_fog_coordinate_stage,
   &_gamma_render_stage,	/* unclipped primitives straight to the Gamma */
   &_tnl_render_stage,
   NULL,
};

GLboolean gammaCreateContext( gl_api api,
			      const struct gl_config *mesaVis,
			      __DRIcontext *driContextPriv,
			      const struct __DriverContextConfig *ctx_config,
			      unsigned *error,
			      void *sharedContextPrivate )
{
   __DRIscreen *sPriv = driContextPriv->driScreenPriv;
   gammaScreenPtr gammaScreen = (gammaScreenPtr) sPriv->driverPrivate;
   struct dd_function_table functions;
   struct gl_context *ctx, *shareCtx;
   gammaContextPtr gmesa;

   if (ctx_config->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
      *error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
      return GL_FALSE;
   }

   if (ctx_config->attribute_mask) {
      *error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
      return GL_FALSE;
   }

   gmesa = align_calloc( sizeof(*gmesa), 16 );
   if (!gmesa) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   gmesa->gammaScreen = gammaScreen;
   gmesa->driContext = driContextPriv;

   driParseConfigFiles( &gmesa->optionCache, &gammaScreen->optionCache,
			sPriv->myNum, "glint", NULL, NULL, NULL, 0, NULL, 0 );

   _mesa_init_driver_functions( &functions );
   _tnl_init_driver_draw_function( &functions );
   gammaInitDriverFuncs( &functions );
   gammaInitTextureFuncs( &functions );
   gammaInitIoctlFuncs( &functions );
   gammaInitRenderbufferFuncs( &functions );

   shareCtx = sharedContextPrivate ?
      &((gammaContextPtr) sharedContextPrivate)->glCtx : NULL;

   if (!_mesa_initialize_context( &gmesa->glCtx, api, mesaVis, shareCtx,
				  &functions )) {
      driDestroyOptionCache( &gmesa->optionCache );
      align_free( gmesa );
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   ctx = &gmesa->glCtx;
   driContextPriv->driverPrivate = gmesa;
   driContextSetFlags( ctx, ctx_config->flags );

   _mesa_meta_init( ctx );

   ctx->Const.MaxTextureUnits = 1;
   ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits = 1;
   ctx->Const.MaxTextureCoordUnits = 1;
   ctx->Const.MaxCombinedTextureImageUnits = 1;

   ctx->Const.MaxTextureSize = GAMMA_MAX_TEXTURE_SIZE;
   ctx->Const.Max3DTextureLevels = 9;
   ctx->Const.MaxCubeTextureLevels = 9;
   ctx->Const.MaxTextureRectSize = GAMMA_MAX_TEXTURE_SIZE;
   ctx->Const.StripTextureBorder = GL_TRUE;

   ctx->Const.MinLineWidth = 1.0;
   ctx->Const.MaxLineWidth = 255.0;
   ctx->Const.MinLineWidthAA = 1.0;
   ctx->Const.MaxLineWidthAA = 255.0;
   ctx->Const.LineWidthGranularity = 1.0;

   ctx->Const.MinPointSize = 1.0;
   ctx->Const.MaxPointSize = 255.0;
   ctx->Const.MinPointSizeAA = 0.5;	/* 4x4 quality mode */
   ctx->Const.MaxPointSizeAA = 16.0;
   ctx->Const.PointSizeGranularity = 0.25;

   ctx->Const.MaxDrawBuffers = 1;
   ctx->Const.MaxColorAttachments = 1;
   ctx->Const.MaxRenderbufferSize = 2048;

   _swrast_CreateContext( ctx );
   _vbo_CreateContext( ctx, false );
   _tnl_CreateContext( ctx );
   _swsetup_CreateContext( ctx );

   _tnl_destroy_pipeline( ctx );
   _tnl_install_pipeline( ctx, gamma_pipeline );

   _swrast_allow_pixel_fog( ctx, GL_FALSE );
   _swrast_allow_vertex_fog( ctx, GL_TRUE );
   _tnl_allow_pixel_fog( ctx, GL_FALSE );
   _tnl_allow_vertex_fog( ctx, GL_TRUE );

   gammaDDInitStateFuncs( ctx );
   gammaDDInitSpanFuncs( ctx );
   gammaDDInitTriFuncs( ctx );

   gammaInitVB( ctx );
   gammaInitHW( gmesa );

   gamma_cmdbuf_init( &gmesa->cmdbuf );
   gmesa->sync_bo = gamma_bo_create( &gammaScreen->bom, 4096,
				     GLINT_GEM_DOMAIN_FB );
   if (!gmesa->sync_bo) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      goto fail;
   }

   if (driQueryOptionb( &gmesa->optionCache, "no_rast" )) {
      fprintf(stderr, "disabling 3D acceleration\n");
      FALLBACK( gmesa, GAMMA_FALLBACK_DISABLE, GL_TRUE );
   }

   _mesa_override_extensions( ctx );
   _mesa_compute_version( ctx );
   if (ctx->Version < ctx_config->major_version * 10 +
		      ctx_config->minor_version) {
      *error = __DRI_CTX_ERROR_BAD_VERSION;
      goto fail;
   }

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
   gamma_bo_unref( gmesa->sync_bo );
   gamma_cmdbuf_fini( &gmesa->cmdbuf );
   driDestroyOptionCache( &gmesa->optionCache );
   align_free( gmesa );
   return GL_FALSE;
}

void gammaDestroyContext( __DRIcontext *driContextPriv )
{
   gammaContextPtr gmesa = (gammaContextPtr) driContextPriv->driverPrivate;
   GET_CURRENT_CONTEXT(cur);
   struct gl_context *ctx;
   unsigned i;

   if (!gmesa)
      return;

   ctx = &gmesa->glCtx;

   gammaFlushCmdBuf( gmesa );

   _mesa_meta_free( ctx );

   if (cur == ctx)
      _mesa_make_current( NULL, NULL, NULL );

   _swsetup_DestroyContext( ctx );
   _tnl_DestroyContext( ctx );
   _vbo_DestroyContext( ctx );
   _swrast_DestroyContext( ctx );

   gammaFreeVB( ctx );

   _mesa_free_context_data( ctx, true );

   gamma_cmdbuf_fini( &gmesa->cmdbuf );
   gamma_bo_unref( gmesa->sync_bo );
   for (i = 0; i < 2; i++)
      gamma_bo_unref( gmesa->throttle_bo[i] );

   driDestroyOptionCache( &gmesa->optionCache );

   align_free( gmesa );
   driContextPriv->driverPrivate = NULL;
}
