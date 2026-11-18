// SPDX-License-Identifier: MIT
/*
 * DEC TGA / TGA2 classic DRI context.
 * Copyright 2026 René Rebe <rene@exactco.de>  (after the trident driver)
 */
#include <stdio.h>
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

#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "vbo/vbo.h"
#include "tnl/tnl.h"
#include "tnl/t_pipeline.h"
#include "drivers/common/driverfuncs.h"
#include "drivers/common/meta.h"
#include "utils.h"

#include "tga_context.h"

GLboolean tgaCreateContext(gl_api api, const struct gl_config *glVisual,
			   __DRIcontext *driContextPriv,
			   const struct __DriverContextConfig *ctx_config,
			   unsigned *error, void *sharedContextPrivate)
{
	struct gl_context *ctx, *shareCtx;
	__DRIscreen *driScreen = driContextPriv->driScreenPriv;
	struct dd_function_table functions;
	tgaContextPtr tmesa;

	if (ctx_config->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
		*error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
		return GL_FALSE;
	}
	if (ctx_config->attribute_mask) {
		*error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
		return GL_FALSE;
	}

	tmesa = align_calloc(sizeof(*tmesa), 16);
	if (!tmesa) {
		*error = __DRI_CTX_ERROR_NO_MEMORY;
		return GL_FALSE;
	}
	tmesa->screen = (tgaScreenPtr)driScreen->driverPrivate;
	tmesa->driContext = driContextPriv;
	tmesa->stats = getenv("TGA_DEBUG_STATS") != NULL;

	driParseConfigFiles(&tmesa->optionCache, &tmesa->screen->optionCache,
			    driScreen->myNum, "tga", NULL, NULL, NULL, 0, NULL, 0);

	_mesa_init_driver_functions(&functions);
	_tnl_init_driver_draw_function(&functions);
	tgaInitDriverFuncs(&functions);
	tgaInitIoctlFuncs(&functions);
	tgaInitRenderbufferFuncs(&functions);

	shareCtx = sharedContextPrivate ?
		   &((tgaContextPtr)sharedContextPrivate)->glCtx : NULL;

	if (!_mesa_initialize_context(&tmesa->glCtx, api, glVisual, shareCtx,
				      &functions)) {
		driDestroyOptionCache(&tmesa->optionCache);
		align_free(tmesa);
		*error = __DRI_CTX_ERROR_NO_MEMORY;
		return GL_FALSE;
	}

	ctx = &tmesa->glCtx;
	driContextPriv->driverPrivate = tmesa;
	driContextSetFlags(ctx, ctx_config->flags);
	_mesa_meta_init(ctx);

	/* no texture hardware: swrast textures, one unit is plenty */
	ctx->Const.MaxTextureUnits = 1;
	ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits = 1;
	ctx->Const.MaxTextureCoordUnits = 1;
	ctx->Const.MaxCombinedTextureImageUnits = 1;
	ctx->Const.MaxDrawBuffers = 1;
	ctx->Const.MaxColorAttachments = 1;
	ctx->Const.MaxRenderbufferSize = TGA_MAX_COORD;
	ctx->Const.MaxViewportWidth = TGA_MAX_COORD;
	ctx->Const.MaxViewportHeight = TGA_MAX_COORD;

	_swrast_CreateContext(ctx);
	_vbo_CreateContext(ctx, false);
	_tnl_CreateContext(ctx);
	_swsetup_CreateContext(ctx);

	_swrast_allow_pixel_fog(ctx, GL_FALSE);
	_swrast_allow_vertex_fog(ctx, GL_TRUE);
	_tnl_allow_pixel_fog(ctx, GL_FALSE);
	_tnl_allow_vertex_fog(ctx, GL_TRUE);

	tgaInitVB(ctx);
	tgaInitTriFuncs(ctx);
	tgaDDInitStateFuncs(ctx);
	tgaDDInitSpanFuncs(ctx);
	tgaDDInitState(tmesa);

	tga_cmdbuf_init(&tmesa->cmdbuf);

	if (driQueryOptionb(&tmesa->optionCache, "no_rast")) {
		fprintf(stderr, "tga: disabling 3D acceleration\n");
		FALLBACK(tmesa, TGA_FALLBACK_DISABLE, 1);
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
	tgaFreeVB(ctx);
	_mesa_meta_free(ctx);
	_mesa_free_context_data(ctx, true);
	tga_cmdbuf_fini(&tmesa->cmdbuf);
	driDestroyOptionCache(&tmesa->optionCache);
	align_free(tmesa);
	return GL_FALSE;
}

void tgaDestroyContext(__DRIcontext *driContextPriv)
{
	tgaContextPtr tmesa = driContextPriv->driverPrivate;
	GET_CURRENT_CONTEXT(cur);
	struct gl_context *ctx;

	if (!tmesa)
		return;
	ctx = &tmesa->glCtx;

	tgaFlushCmdBuf(tmesa);
	if (tmesa->stats) {
		const unsigned *p = tmesa->cmdbuf.pkt_count;

		fprintf(stderr, "tga: packets state %u spans %u lines %u trap %u "
			"fill %u copy %u\n", p[TGA_PKT_STATE], p[TGA_PKT_SPANS],
			p[TGA_PKT_LINES], p[TGA_PKT_TRAP], p[TGA_PKT_FILL],
			p[TGA_PKT_COPY]);
	}
	_mesa_meta_free(ctx);
	if (cur == ctx)
		_mesa_make_current(NULL, NULL, NULL);

	_swsetup_DestroyContext(ctx);
	_tnl_DestroyContext(ctx);
	_vbo_DestroyContext(ctx);
	_swrast_DestroyContext(ctx);
	tgaFreeVB(ctx);
	_mesa_free_context_data(ctx, true);
	tga_cmdbuf_fini(&tmesa->cmdbuf);
	driDestroyOptionCache(&tmesa->optionCache);
	align_free(tmesa);
	driContextPriv->driverPrivate = NULL;
}

/*
 * Colour buffers from the X server; the depth buffer is our own: video
 * memory on boards with Z planes (hardware Z test), system memory where
 * the CPU tests Z as the vendor does it there.
 */
void tga_update_renderbuffers(__DRIcontext *context, __DRIdrawable *drawable)
{
	__DRIscreen *screen = context->driScreenPriv;
	tgaContextPtr tmesa = context->driverPrivate;
	tgaScreenPtr tscreen = tmesa->screen;
	struct tga_framebuffer *tfb = drawable->driverPrivate;
	struct tga_renderbuffer *drb = tfb->depth_rb;
	unsigned int attachments[4];
	__DRIbuffer *buffers;
	int i = 0, count;

	drawable->lastStamp = drawable->dri2.stamp;
	if (!screen->dri2.loader || screen->dri2.loader->base.version < 3 ||
	    !screen->dri2.loader->getBuffersWithFormat)
		return;

	if (tmesa->front_buffer_dirty)
		tmesa->glCtx.Driver.Flush(&tmesa->glCtx, 0);

	if (tfb->color_rb[0] &&
	    (_mesa_is_front_buffer_drawing(&tfb->base) ||
	     _mesa_is_front_buffer_reading(&tfb->base) || !tfb->color_rb[1])) {
		attachments[i++] = __DRI_BUFFER_FRONT_LEFT;
		attachments[i++] = tscreen->cpp * 8;
	}
	if (tfb->color_rb[1]) {
		attachments[i++] = __DRI_BUFFER_BACK_LEFT;
		attachments[i++] = tscreen->cpp * 8;
	}

	buffers = screen->dri2.loader->getBuffersWithFormat(drawable,
		&drawable->w, &drawable->h, attachments, i / 2, &count,
		drawable->loaderPrivate);
	if (!buffers)
		return;

	for (i = 0; i < count; i++) {
		struct tga_renderbuffer *rb;
		struct tga_bo *bo;

		switch (buffers[i].attachment) {
		case __DRI_BUFFER_FRONT_LEFT:
		case __DRI_BUFFER_FAKE_FRONT_LEFT:
			rb = tfb->color_rb[0]; break;
		case __DRI_BUFFER_BACK_LEFT:
			rb = tfb->color_rb[1]; break;
		default:
			continue;
		}
		if (!rb)
			continue;
		rb->pitch = buffers[i].pitch;
		rb->cpp = buffers[i].cpp;
		if (rb->bo && rb->bo->name == buffers[i].name)
			continue;
		bo = tga_bo_open_name(&tscreen->bom, buffers[i].name);
		tga_bo_reference(&rb->bo, bo);
		tga_bo_unref(bo);
	}

	if (drb && drawable->w > 0 && drawable->h > 0) {
		const unsigned pitch = ALIGN(drawable->w, 8) * 4;
		const uint64_t size = ALIGN((uint64_t)pitch * drawable->h, 4096);

		if (!drb->bo || drb->pitch != pitch || drb->bo->size < size) {
			struct tga_bo *bo = tga_bo_create(&tscreen->bom, size,
				tscreen->board == TGA_BOARD_24PLUSZ ?
				TGA_GEM_DOMAIN_VRAM : TGA_GEM_DOMAIN_SYSTEM);
			tga_bo_reference(&drb->bo, bo);
			tga_bo_unref(bo);
			drb->pitch = pitch;
			drb->cpp = 4;
			drb->zgen = 0;
		}
	}

	tmesa->dirty |= TGA_UPLOAD_STATE;
	tmesa->NewGLState |= _NEW_BUFFERS;
	driUpdateFramebufferSize(&tmesa->glCtx, drawable);
}

void tgaPrepareRender(tgaContextPtr tmesa)
{
	__DRIcontext *driContext = tmesa->driContext;
	__DRIdrawable *drawable;
	__DRIscreen *screen = driContext->driScreenPriv;

	if (!screen->dri2.loader)
		return;
	drawable = driContext->driDrawablePriv;
	if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
		if (drawable->lastStamp != drawable->dri2.stamp)
			tga_update_renderbuffers(driContext, drawable);
		tgaUpdateDrawBuffer(&tmesa->glCtx);
		driContext->dri2.draw_stamp = drawable->dri2.stamp;
	}
	drawable = driContext->driReadablePriv;
	if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
		if (drawable->lastStamp != drawable->dri2.stamp)
			tga_update_renderbuffers(driContext, drawable);
		driContext->dri2.read_stamp = drawable->dri2.stamp;
	}
}

GLboolean tgaMakeCurrent(__DRIcontext *driContextPriv,
			 __DRIdrawable *driDrawPriv, __DRIdrawable *driReadPriv)
{
	GET_CURRENT_CONTEXT(curCtx);
	struct gl_framebuffer *drfb, *readfb;
	tgaContextPtr tmesa = driContextPriv ? driContextPriv->driverPrivate : NULL;

	if (curCtx && (tgaContextPtr)curCtx != tmesa)
		_mesa_flush(curCtx);
	if (!tmesa) {
		_mesa_make_current(NULL, NULL, NULL);
		return GL_TRUE;
	}
	if (!driDrawPriv && !driReadPriv) {
		drfb = _mesa_get_incomplete_framebuffer();
		readfb = drfb;
	} else {
		drfb = driDrawPriv->driverPrivate;
		readfb = driReadPriv->driverPrivate;
	}
	if (driDrawPriv) {
		tga_update_renderbuffers(driContextPriv, driDrawPriv);
		driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
	}
	if (driReadPriv && driDrawPriv != driReadPriv) {
		tga_update_renderbuffers(driContextPriv, driReadPriv);
		driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
	}
	tmesa->dirty |= TGA_UPLOAD_STATE;
	tmesa->NewGLState = ~0;
	_mesa_make_current(&tmesa->glCtx, drfb, readfb);
	_mesa_update_state(&tmesa->glCtx);
	tgaUpdateDrawBuffer(&tmesa->glCtx);
	return GL_TRUE;
}

GLboolean tgaUnbindContext(__DRIcontext *driContextPriv)
{
	_mesa_make_current(NULL, NULL, NULL);
	return GL_TRUE;
}
