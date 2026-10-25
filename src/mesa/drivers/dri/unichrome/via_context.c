/*
 * Copyright 1998-2003 VIA Technologies, Inc. All Rights Reserved.
 * Copyright 2001-2003 S3 Graphics, Inc. All Rights Reserved.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sub license,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
 * VIA, S3 GRAPHICS, AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

/**
 * \file via_context.c
 *
 * \author John Sheng (presumably of either VIA Technologies or S3 Graphics)
 * \author Others at VIA Technologies?
 * \author Others at S3 Graphics?
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "main/api_exec.h"
#include "main/context.h"
#include "main/extensions.h"
#include "main/fbobject.h"
#include "main/formats.h"
#include "main/framebuffer.h"
#include "main/renderbuffer.h"
#include "main/state.h"
#include "main/version.h"
#include "main/vtxfmt.h"
#include "util/debug.h"
#include "util/u_memory.h"

#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_pipeline.h"
#include "vbo/vbo.h"

#include "drivers/common/driverfuncs.h"
#include "drivers/common/meta.h"

#include "via_context.h"
#include "via_ioctl.h"
#include "via_screen.h"
#include "via_span.h"
#include "via_state.h"
#include "via_tex.h"
#include "via_tris.h"

#include "utils.h"

GLuint VIA_DEBUG = 0;

/**
 * Return various strings for \c glGetString.
 *
 * \sa glGetString
 */
static const GLubyte *viaGetString(struct gl_context *ctx, GLenum name)
{
   static char buffer[128];

   switch (name) {
   case GL_VENDOR:
      return (GLubyte *)"VIA Technology";

   case GL_RENDERER:
      driGetRendererString(buffer,
                           viaGetRendererString(VIA_CONTEXT(ctx)->viaScreen),
                           0);
      strcat(buffer, " DRI2");
      return (GLubyte *)buffer;

   default:
      return NULL;
   }
}


extern const struct tnl_pipeline_stage _via_fastrender_stage;

static const struct tnl_pipeline_stage *via_pipeline[] = {
    &_tnl_vertex_transform_stage,
    &_tnl_normal_transform_stage,
    &_tnl_lighting_stage,
    &_tnl_fog_coordinate_stage,
    &_tnl_texgen_stage,
    &_tnl_texture_transform_stage,
    &_via_fastrender_stage,     /* unclipped rastersetup-to-dma */
    &_tnl_render_stage,
    0,
};


static const struct debug_control debug_control[] =
{
    { "fall",  DEBUG_FALLBACKS },
    { "tex",   DEBUG_TEXTURE },
    { "ioctl", DEBUG_IOCTL },
    { "prim",  DEBUG_PRIMS },
    { "vert",  DEBUG_VERTS },
    { "state", DEBUG_STATE },
    { "verb",  DEBUG_VERBOSE },
    { "dri",   DEBUG_DRI },
    { "dma",   DEBUG_DMA },
    { "san",   DEBUG_SANITY },
    { "sync",  DEBUG_SYNC },
    { "sleep", DEBUG_SLEEP },
    { "pix",   DEBUG_PIXEL },
    { "2d",    DEBUG_2D },
    { NULL,    0 }
};


GLboolean
viaCreateContext(gl_api api,
		 const struct gl_config *visual,
                 __DRIcontext *driContextPriv,
                 const struct __DriverContextConfig *ctx_config,
                 unsigned *error,
                 void *sharedContextPrivate)
{
    struct gl_context *ctx, *shareCtx;
    struct via_context *vmesa;
    __DRIscreen *sPriv = driContextPriv->driScreenPriv;
    viaScreenPrivate *viaScreen = (viaScreenPrivate *)sPriv->driverPrivate;
    struct dd_function_table functions;

    if (ctx_config->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
       *error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
       return GL_FALSE;
    }

    if (ctx_config->attribute_mask) {
       *error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
       return GL_FALSE;
    }

    /* Allocate via context */
    vmesa = align_calloc(sizeof(*vmesa), 16);
    if (!vmesa) {
       *error = __DRI_CTX_ERROR_NO_MEMORY;
       return GL_FALSE;
    }

    vmesa->viaScreen = viaScreen;
    vmesa->driContext = driContextPriv;

    /* Parse configuration files.
     */
    driParseConfigFiles(&vmesa->optionCache, &viaScreen->optionCache,
			sPriv->myNum, "unichrome", NULL, NULL, NULL, 0, NULL, 0);

    switch(visual->depthBits) {
    case 0:
       vmesa->hasDepth = GL_FALSE;
       vmesa->depthBits = 0;
       vmesa->depth_max = 1.0;
       break;
    case 16:
       vmesa->hasDepth = GL_TRUE;
       vmesa->depthBits = visual->depthBits;
       vmesa->have_hw_stencil = GL_FALSE;
       vmesa->depth_max = (GLfloat)0xffff;
       vmesa->depth_clear_mask = 0x3;
       vmesa->ClearDepth = 0xffff;
       vmesa->polygon_offset_scale = 1.0 / vmesa->depth_max;
       break;
    case 24:
       vmesa->hasDepth = GL_TRUE;
       vmesa->depthBits = visual->depthBits;
       vmesa->depth_max = (GLfloat) 0xffffff;
       vmesa->depth_clear_mask = 0xe;
       vmesa->ClearDepth = 0xffffff00;
       vmesa->have_hw_stencil = visual->stencilBits == 8;
       vmesa->stencilBits = visual->stencilBits;
       vmesa->stencil_clear_mask = 0x1;
       vmesa->polygon_offset_scale = 2.0 / vmesa->depth_max;
       break;
    case 32:
       vmesa->hasDepth = GL_TRUE;
       vmesa->depthBits = visual->depthBits;
       vmesa->have_hw_stencil = GL_FALSE;
       vmesa->depth_max = (GLfloat)0xffffffff;
       vmesa->depth_clear_mask = 0xf;
       vmesa->ClearDepth = 0xffffffff;
       vmesa->polygon_offset_scale = 2.0 / vmesa->depth_max;
       break;
    default:
       assert(0);
       break;
    }
    vmesa->hasStencil = vmesa->have_hw_stencil;

    _mesa_init_driver_functions(&functions);
    _tnl_init_driver_draw_function(&functions);
    functions.GetString = viaGetString;
    viaInitTextureFuncs(&functions);
    viaInitIoctlFuncs(&functions);
    viaInitRenderbufferFuncs(&functions);

    /* Allocate the Mesa context */
    if (sharedContextPrivate)
        shareCtx = &((struct via_context *) sharedContextPrivate)->glCtx;
    else
        shareCtx = NULL;

    if (!_mesa_initialize_context(&vmesa->glCtx, api, visual, shareCtx,
                                  &functions)) {
       driDestroyOptionCache(&vmesa->optionCache);
       align_free(vmesa);
       *error = __DRI_CTX_ERROR_NO_MEMORY;
       return GL_FALSE;
    }

    ctx = &vmesa->glCtx;
    driContextPriv->driverPrivate = vmesa;
    driContextSetFlags(ctx, ctx_config->flags);

    _mesa_meta_init(ctx);

    /* Ten hardware levels, the excess level is dropped when sampling */
    if (driQueryOptionb(&vmesa->optionCache, "excess_mipmap"))
        ctx->Const.MaxTextureSize = 1024;
    else
        ctx->Const.MaxTextureSize = 512;
    ctx->Const.Max3DTextureLevels = 9;
    ctx->Const.StripTextureBorder = GL_TRUE;

    ctx->Const.MaxTextureUnits = 2;
    ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits =
       ctx->Const.MaxTextureUnits;
    ctx->Const.MaxTextureCoordUnits = ctx->Const.MaxTextureUnits;
    ctx->Const.MaxCombinedTextureImageUnits = ctx->Const.MaxTextureUnits;

    ctx->Const.MinLineWidth = 1.0;
    ctx->Const.MinLineWidthAA = 1.0;
    ctx->Const.MaxLineWidth = 1.0;
    ctx->Const.MaxLineWidthAA = 1.0;
    ctx->Const.LineWidthGranularity = 1.0;

    ctx->Const.MinPointSize = 1.0;
    ctx->Const.MinPointSizeAA = 1.0;
    ctx->Const.MaxPointSize = 1.0;
    ctx->Const.MaxPointSizeAA = 1.0;
    ctx->Const.PointSizeGranularity = 1.0;

    ctx->Const.MaxDrawBuffers = 1;
    ctx->Const.MaxColorAttachments = 1;
    ctx->Const.MaxRenderbufferSize = VIA_MAX_SURFACE;

    /* Initialize the software rasterizer and helper modules.
     */
    _swrast_CreateContext(ctx);
    _vbo_CreateContext(ctx, false);
    _tnl_CreateContext(ctx);
    _swsetup_CreateContext(ctx);

    /* Install the customized pipeline:
     */
    _tnl_destroy_pipeline(ctx);
    _tnl_install_pipeline(ctx, via_pipeline);

    /* Configure swrast and T&L to match hardware characteristics:
     */
    _swrast_allow_pixel_fog(ctx, GL_FALSE);
    _swrast_allow_vertex_fog(ctx, GL_TRUE);
    _tnl_allow_pixel_fog(ctx, GL_FALSE);
    _tnl_allow_vertex_fog(ctx, GL_TRUE);

    ctx->Extensions.ARB_texture_env_combine = true;

    vmesa->renderIndex = ~0;
    vmesa->setupIndex = ~0;
    vmesa->hwPrimitive = GL_POLYGON+1;

    _math_matrix_ctr(&vmesa->ViewportMatrix);

    via_cmdbuf_init(&vmesa->cmdbuf);
    vmesa->dma = malloc(VIA_DMA_BUFSIZ);
    vmesa->sync_bo = via_bo_create(&viaScreen->bom, 4096, VIA_GEM_DOMAIN_VRAM);
    if (!vmesa->dma || !vmesa->sync_bo) {
       *error = __DRI_CTX_ERROR_NO_MEMORY;
       goto fail;
    }
    vmesa->emitDirty = VIA_EMIT_SURFACE | VIA_EMIT_STATE;

    viaInitStateFuncs(ctx);
    viaInitTriFuncs(ctx);
    viaInitSpanFuncs(ctx);
    viaInitState(ctx);

    if (getenv("VIA_DEBUG"))
       VIA_DEBUG = parse_debug_string(getenv("VIA_DEBUG"), debug_control);

    if (getenv("VIA_NO_RAST") ||
        driQueryOptionb(&vmesa->optionCache, "no_rast"))
       FALLBACK(vmesa, VIA_FALLBACK_USER_DISABLE, 1);

    _mesa_override_extensions(ctx);
    _mesa_compute_version(ctx);
    if (ctx->Version < ctx_config->major_version * 10 +
                       ctx_config->minor_version) {
       *error = __DRI_CTX_ERROR_BAD_VERSION;
       goto fail;
    }

    /* Exec table initialization requires the version to be computed */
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
    via_bo_unref(vmesa->sync_bo);
    via_cmdbuf_fini(&vmesa->cmdbuf);
    free(vmesa->dma);
    driDestroyOptionCache(&vmesa->optionCache);
    align_free(vmesa);
    return GL_FALSE;
}

void
viaDestroyContext(__DRIcontext *driContextPriv)
{
    GET_CURRENT_CONTEXT(cur);
    struct via_context *vmesa =
       (struct via_context *)driContextPriv->driverPrivate;
    struct gl_context *ctx;
    unsigned i;

    assert(vmesa); /* should never be null */
    if (!vmesa)
       return;

    ctx = &vmesa->glCtx;

    viaFlushCmdBuf(vmesa);

    _mesa_meta_free(ctx);

    if (cur == ctx)
       _mesa_make_current(NULL, NULL, NULL);

    _swsetup_DestroyContext(ctx);
    _tnl_DestroyContext(ctx);
    _vbo_DestroyContext(ctx);
    _swrast_DestroyContext(ctx);

    /* free the Mesa context */
    _mesa_free_context_data(ctx, true);

    via_cmdbuf_fini(&vmesa->cmdbuf);
    via_bo_unref(vmesa->sync_bo);
    for (i = 0; i < 2; i++)
       via_bo_unref(vmesa->throttle_bo[i]);
    free(vmesa->dma);

    driDestroyOptionCache(&vmesa->optionCache);

    align_free(vmesa);
    driContextPriv->driverPrivate = NULL;
}


GLboolean
viaUnbindContext(__DRIcontext *driContextPriv)
{
   /* Unset current context and dispatch table */
   _mesa_make_current(NULL, NULL, NULL);

   return GL_TRUE;
}

GLboolean
viaMakeCurrent(__DRIcontext *driContextPriv,
               __DRIdrawable *driDrawPriv,
               __DRIdrawable *driReadPriv)
{
    GET_CURRENT_CONTEXT(curCtx);
    struct gl_framebuffer *drfb, *readfb;
    struct via_context *vmesa;

    vmesa = driContextPriv ? (struct via_context *) driContextPriv->driverPrivate
                           : NULL;

    /* Pending commands to the previous context are flushed before it is
     * released.
     */
    if (curCtx && VIA_CONTEXT(curCtx) != vmesa)
       _mesa_flush(curCtx);

    if (!vmesa) {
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
       via_update_renderbuffers(driContextPriv, driDrawPriv);
       driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
    }
    if (driReadPriv && driDrawPriv != driReadPriv) {
       via_update_renderbuffers(driContextPriv, driReadPriv);
       driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
    }

    _mesa_make_current(&vmesa->glCtx, drfb, readfb);
    _mesa_update_state(&vmesa->glCtx);
    viaUpdateDrawBuffer(&vmesa->glCtx);

    return GL_TRUE;
}
