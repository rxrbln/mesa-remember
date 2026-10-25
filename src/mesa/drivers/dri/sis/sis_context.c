/**************************************************************************

Copyright 2000 Silicon Integrated Systems Corp, Inc., HsinChu, Taiwan.
Copyright 2003 Eric Anholt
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
ERIC ANHOLT OR SILICON INTEGRATED SYSTEMS CORP BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Sung-Ching Lin <sclin@sis.com.tw>
 *   Eric Anholt <anholt@FreeBSD.org>
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sis_context.h"
#include "sis_dd.h"
#include "sis_ioctl.h"
#include "sis_span.h"
#include "sis_state.h"
#include "sis_tex.h"
#include "sis_tris.h"
#include "sis6326_reg.h"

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

#ifndef SIS_DEBUG
int SIS_DEBUG = 0;
#endif

static const struct debug_control debug_control[] =
{
    { "fall",  DEBUG_FALLBACKS },
    { "ioctl", DEBUG_IOCTL },
    { "dri",   DEBUG_DRI },
    { "dump",  DEBUG_DUMP },
    { NULL,    0 }
};

GLboolean
sisCreateContext( gl_api api,
		  const struct gl_config *glVisual,
		  __DRIcontext *driContextPriv,
		  const struct __DriverContextConfig *ctx_config,
		  unsigned *error,
		  void *sharedContextPrivate )
{
   struct gl_context *ctx, *shareCtx;
   __DRIscreen *sPriv = driContextPriv->driScreenPriv;
   sisScreenPtr sisScreen = (sisScreenPtr) sPriv->driverPrivate;
   sisContextPtr smesa;
   struct dd_function_table functions;

   if (ctx_config->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
      *error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
      return GL_FALSE;
   }

   if (ctx_config->attribute_mask) {
      *error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
      return GL_FALSE;
   }

   smesa = align_calloc( sizeof(*smesa), 16 );
   if (smesa == NULL) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   smesa->sisScreen = sisScreen;
   smesa->driContext = driContextPriv;
   smesa->is6326 = sisScreen->chipset == SIS_CHIP_6326;
   smesa->z_scale = smesa->is6326 ? S6326_Z_SCALE : 1.0f;

   /* Parse configuration files */
   driParseConfigFiles( &smesa->optionCache, &sisScreen->optionCache,
			sPriv->myNum, "sis", NULL, NULL, NULL, 0, NULL, 0 );

   /* Init default driver functions then plug in our SIS-specific functions
    * (the texture functions are especially important)
    */
   _mesa_init_driver_functions( &functions );
   _tnl_init_driver_draw_function( &functions );
   sisInitDriverFuncs( &functions );
   sisInitTextureFuncs( &functions );
   sisInitIoctlFuncs( &functions );
   sisInitRenderbufferFuncs( &functions );

   if (sharedContextPrivate)
      shareCtx = &((sisContextPtr) sharedContextPrivate)->glCtx;
   else
      shareCtx = NULL;

   if (!_mesa_initialize_context( &smesa->glCtx, api, glVisual, shareCtx,
				  &functions )) {
      driDestroyOptionCache( &smesa->optionCache );
      align_free( smesa );
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }

   ctx = &smesa->glCtx;
   driContextPriv->driverPrivate = smesa;
   driContextSetFlags( ctx, ctx_config->flags );

   _mesa_meta_init( ctx );

#if DO_DEBUG
   SIS_DEBUG = parse_debug_string( getenv("SIS_DEBUG"), debug_control );
#endif

   /* One 512x512 texture unit on the 6326 */
   ctx->Const.MaxTextureUnits = smesa->is6326 ? 1 : SIS_MAX_TEXTURES;
   ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits =
      ctx->Const.MaxTextureUnits;
   ctx->Const.MaxTextureCoordUnits = ctx->Const.MaxTextureUnits;
   ctx->Const.MaxCombinedTextureImageUnits = ctx->Const.MaxTextureUnits;

   ctx->Const.MaxTextureSize = smesa->is6326 ? 512 : SIS_MAX_TEXTURE_SIZE / 2;
   ctx->Const.Max3DTextureLevels = 9;
   ctx->Const.StripTextureBorder = GL_TRUE;

   /* Points and lines wider than one pixel use the software rasterizer */
   ctx->Const.MinLineWidth = 1.0;
   ctx->Const.MinLineWidthAA = 1.0;
   ctx->Const.MaxLineWidth = 10.0;
   ctx->Const.MaxLineWidthAA = 10.0;
   ctx->Const.LineWidthGranularity = 1.0;

   ctx->Const.MaxDrawBuffers = 1;
   ctx->Const.MaxColorAttachments = 1;
   ctx->Const.MaxRenderbufferSize = SIS_MAX_TEXTURE_SIZE;

   smesa->texture_depth = driQueryOptioni( &smesa->optionCache,
					   "texture_depth" );
   if (smesa->texture_depth == DRI_CONF_TEXTURE_DEPTH_FB)
      smesa->texture_depth = (glVisual->rgbBits >= 24) ?
	 DRI_CONF_TEXTURE_DEPTH_32 : DRI_CONF_TEXTURE_DEPTH_16;

   /* support ARGB8888 and RGB565 */
   if (glVisual->redBits == 5) {
      smesa->redMask = 0xf800;
      smesa->greenMask = 0x07e0;
      smesa->blueMask = 0x001f;
      smesa->alphaMask = 0;
   } else {
      smesa->redMask = 0x00ff0000;
      smesa->greenMask = 0x0000ff00;
      smesa->blueMask = 0x000000ff;
      smesa->alphaMask = 0xff000000;
   }

   /* Initialize the software rasterizer and helper modules.
    */
   _swrast_CreateContext( ctx );
   _vbo_CreateContext( ctx, false );
   _tnl_CreateContext( ctx );
   _swsetup_CreateContext( ctx );

   /* The 6326 fogs with per vertex factors in the specular alpha, the
    * software fallback has to take them alike
    */
   _swrast_allow_pixel_fog( ctx, !smesa->is6326 );
   _swrast_allow_vertex_fog( ctx, smesa->is6326 );
   _tnl_allow_pixel_fog( ctx, !smesa->is6326 );
   _tnl_allow_vertex_fog( ctx, smesa->is6326 );

   ctx->Extensions.ARB_texture_border_clamp = true;
   ctx->Extensions.MESA_ycbcr_texture = true;

   sisDDInitStateFuncs( ctx );
   sisDDInitState( smesa );	/* Initializes smesa->zFormat, important */
   sisInitTriFuncs( ctx );
   sisDDInitSpanFuncs( ctx );

   sis_cmdbuf_init( &smesa->cmdbuf );
   smesa->vb_size = sisScreen->vertex_max;
   smesa->vb = malloc( smesa->vb_size );
   smesa->sync_bo = sis_bo_create( &sisScreen->bom, 4096,
				   SIS_GEM_DOMAIN_VRAM );
   if (!smesa->vb || !smesa->sync_bo) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      goto fail;
   }

   if (driQueryOptionb( &smesa->optionCache, "no_rast" )) {
      fprintf(stderr, "disabling 3D acceleration\n");
      FALLBACK(smesa, SIS_FALLBACK_DISABLE, 1);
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
   sis_bo_unref( smesa->sync_bo );
   sis_cmdbuf_fini( &smesa->cmdbuf );
   free( smesa->vb );
   driDestroyOptionCache( &smesa->optionCache );
   align_free( smesa );
   return GL_FALSE;
}

void
sisDestroyContext ( __DRIcontext *driContextPriv )
{
   sisContextPtr smesa = (sisContextPtr) driContextPriv->driverPrivate;
   GET_CURRENT_CONTEXT(cur);
   struct gl_context *ctx;
   unsigned i;

   assert( smesa != NULL );
   if (!smesa)
      return;

   ctx = &smesa->glCtx;

   sisFlushCmdBuf( smesa );

   _mesa_meta_free( ctx );

   if (cur == ctx)
      _mesa_make_current( NULL, NULL, NULL );

   _swsetup_DestroyContext( ctx );
   _tnl_DestroyContext( ctx );
   _vbo_DestroyContext( ctx );
   _swrast_DestroyContext( ctx );

   _mesa_free_context_data( ctx, true );

   sis_cmdbuf_fini( &smesa->cmdbuf );
   sis_bo_unref( smesa->sync_bo );
   for (i = 0; i < 2; i++)
      sis_bo_unref( smesa->throttle_bo[i] );
   free( smesa->vb );

   driDestroyOptionCache( &smesa->optionCache );
   align_free( smesa );
   driContextPriv->driverPrivate = NULL;
}

GLboolean
sisMakeCurrent( __DRIcontext *driContextPriv,
                __DRIdrawable *driDrawPriv,
                __DRIdrawable *driReadPriv )
{
   GET_CURRENT_CONTEXT(curCtx);
   struct gl_framebuffer *drfb, *readfb;
   sisContextPtr smesa;

   smesa = driContextPriv ? (sisContextPtr) driContextPriv->driverPrivate
			  : NULL;

   /* Pending commands of the previous context are flushed first */
   if (curCtx && (sisContextPtr) curCtx != smesa)
      _mesa_flush( curCtx );

   if (!smesa) {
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
      sis_update_renderbuffers( driContextPriv, driDrawPriv );
      driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
   }
   if (driReadPriv && driDrawPriv != driReadPriv) {
      sis_update_renderbuffers( driContextPriv, driReadPriv );
      driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
   }

   _mesa_make_current( &smesa->glCtx, drfb, readfb );
   _mesa_update_state( &smesa->glCtx );
   sisUpdateDrawBuffer( &smesa->glCtx );

   return GL_TRUE;
}

GLboolean
sisUnbindContext( __DRIcontext *driContextPriv )
{
   _mesa_make_current( NULL, NULL, NULL );
   return GL_TRUE;
}
