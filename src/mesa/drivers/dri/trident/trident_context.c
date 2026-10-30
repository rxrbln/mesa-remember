// SPDX-License-Identifier: MIT
/*
 * Trident 3DImage 9750/9850 classic DRI context.
 * Copyright 2026 René Rebe <rene@exactco.de>  (adapted from mach64 by G. Hughes)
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

#include "drm-uapi/trident_drm.h"
#include "trident_context.h"
#include "trident_dd.h"
#include "trident_ioctl.h"
#include "trident_tex.h"

/* vertices of one triangle packet, about 3000 triangles */
/* one triangle packet, its header holds a 16 bit dword count */
#define TRIDENT_VB_DWORDS	0xffff

GLboolean tridentCreateContext(gl_api api, const struct gl_config *glVisual,
			       __DRIcontext *driContextPriv,
			       const struct __DriverContextConfig *ctx_config,
			       unsigned *error, void *sharedContextPrivate)
{
	struct gl_context *ctx, *shareCtx;
	__DRIscreen *driScreen = driContextPriv->driScreenPriv;
	struct dd_function_table functions;
	tridentContextPtr tmesa;
	tridentScreenPtr screen;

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
	screen = tmesa->screen = (tridentScreenPtr)driScreen->driverPrivate;
	tmesa->driContext = driContextPriv;

	driParseConfigFiles(&tmesa->optionCache, &screen->optionCache,
			    driScreen->myNum, "trident", NULL, NULL, NULL, 0,
			    NULL, 0);

	_mesa_init_driver_functions(&functions);
	_tnl_init_driver_draw_function(&functions);
	tridentInitDriverFuncs(&functions);
	tridentInitIoctlFuncs(&functions);
	tridentInitTextureFuncs(&functions);
	tridentInitRenderbufferFuncs(&functions);

	shareCtx = sharedContextPrivate ?
		   &((tridentContextPtr)sharedContextPrivate)->glCtx : NULL;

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

	tmesa->cpp = glVisual->rgbBits > 16 ? 4 : 2;

	ctx->Const.MaxTextureUnits = 1;
	ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits = 1;
	ctx->Const.MaxTextureCoordUnits = 1;
	ctx->Const.MaxCombinedTextureImageUnits = 1;
	ctx->Const.MaxTextureSize = 1 << TRIDENT_MAX_TEX_LOG2;
	ctx->Const.MaxDrawBuffers = 1;
	ctx->Const.MaxColorAttachments = 1;
	ctx->Const.MaxRenderbufferSize = 2048;

	_swrast_CreateContext(ctx);
	_vbo_CreateContext(ctx, false);
	_tnl_CreateContext(ctx);
	_swsetup_CreateContext(ctx);

	/* no hardware fog table; software fog in both paths */
	_swrast_allow_pixel_fog(ctx, GL_FALSE);
	_swrast_allow_vertex_fog(ctx, GL_TRUE);
	_tnl_allow_pixel_fog(ctx, GL_FALSE);
	_tnl_allow_vertex_fog(ctx, GL_TRUE);

	tridentInitVB(ctx);
	tridentInitTriFuncs(ctx);
	tridentDDInitStateFuncs(ctx);
	tridentDDInitSpanFuncs(ctx);
	tridentDDInitState(tmesa);

	trident_cmdbuf_init(&tmesa->cmdbuf);
	tmesa->vb_size = TRIDENT_VB_DWORDS;
	tmesa->vb = malloc(tmesa->vb_size * sizeof(GLuint));
	if (!tmesa->vb) {
		*error = __DRI_CTX_ERROR_NO_MEMORY;
		goto fail;
	}

	tmesa->alpha_threshold = driQueryOptionb(&tmesa->optionCache,
						 "alpha_threshold");
	tmesa->vertex_alpha_untextured =
		driQueryOptionb(&tmesa->optionCache, "vertex_alpha_untextured");
	tmesa->fog_fold_dark = driQueryOptionb(&tmesa->optionCache,
					       "fog_fold_dark");
	tmesa->exact_color_centers = driQueryOptionb(&tmesa->optionCache,
						     "exact_color_centers");
	tmesa->stats = getenv("TRIDENT_DEBUG_STATS") != NULL;
	tmesa->fast_minify = driQueryOptionb(&tmesa->optionCache, "fast_minify");
	if (driQueryOptionb(&tmesa->optionCache, "no_rast")) {
		fprintf(stderr, "trident: disabling 3D acceleration\n");
		FALLBACK(tmesa, TRIDENT_FALLBACK_DISABLE, 1);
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
	tridentFreeVB(ctx);
	_mesa_meta_free(ctx);
	_mesa_free_context_data(ctx, true);
	trident_bo_reference(&tmesa->strip_bo, NULL);
	trident_cmdbuf_fini(&tmesa->cmdbuf);
	free(tmesa->vb);
	free(tmesa->vb_pass[0]);
	free(tmesa->vb_pass[1]);
	driDestroyOptionCache(&tmesa->optionCache);
	align_free(tmesa);
	return GL_FALSE;
}

void tridentDestroyContext(__DRIcontext *driContextPriv)
{
	tridentContextPtr tmesa = driContextPriv->driverPrivate;
	GET_CURRENT_CONTEXT(cur);
	struct gl_context *ctx;

	if (!tmesa)
		return;
	ctx = &tmesa->glCtx;

	tridentFlushCmdBuf(tmesa);
	if (getenv("TRIDENT_DEBUG_STATS")) {
		const unsigned *p = tmesa->cmdbuf.pkt_count;

		fprintf(stderr, "trident: packets context %u tri %u vtx %u strip %u "
			"multi %u lines %u fill %u blit %u, hw lines %u points %u, "
			"sw tris %u lines %u points %u, fallbacks %u\n",
			p[TRIDENT_PKT_CONTEXT], p[TRIDENT_PKT_TRI], p[TRIDENT_PKT_VTX],
			p[TRIDENT_PKT_STRIP_TRI], p[TRIDENT_PKT_MULTI_TRI],
			p[TRIDENT_PKT_LINES], p[TRIDENT_PKT_FILL], p[TRIDENT_PKT_BLIT],
			tmesa->stat[TRIDENT_STAT_HW_LINE],
			tmesa->stat[TRIDENT_STAT_HW_POINT],
			tmesa->stat[TRIDENT_STAT_SW_TRI],
			tmesa->stat[TRIDENT_STAT_SW_LINE],
			tmesa->stat[TRIDENT_STAT_SW_POINT],
			tmesa->stat[TRIDENT_STAT_FALLBACK]);
		fprintf(stderr, "trident: filtered %.0f pixels, %.1f %% drawn nearest\n",
			tmesa->stat_bil_area, tmesa->stat_bil_area > 0 ?
			100.0 * tmesa->stat_bil_min_area / tmesa->stat_bil_area : 0.0);
	}
	_mesa_meta_free(ctx);
	if (cur == ctx)
		_mesa_make_current(NULL, NULL, NULL);

	_swsetup_DestroyContext(ctx);
	_tnl_DestroyContext(ctx);
	_vbo_DestroyContext(ctx);
	_swrast_DestroyContext(ctx);
	tridentFreeVB(ctx);
	_mesa_free_context_data(ctx, true);
	trident_bo_reference(&tmesa->strip_bo, NULL);
	trident_cmdbuf_fini(&tmesa->cmdbuf);
	free(tmesa->vb);
	free(tmesa->vb_pass[0]);
	free(tmesa->vb_pass[1]);
	driDestroyOptionCache(&tmesa->optionCache);
	align_free(tmesa);
	driContextPriv->driverPrivate = NULL;
}

void trident_update_renderbuffers(__DRIcontext *context, __DRIdrawable *drawable)
{
	__DRIscreen *screen = context->driScreenPriv;
	tridentContextPtr tmesa = context->driverPrivate;
	tridentScreenPtr tscreen = tmesa->screen;
	struct trident_framebuffer *tfb = drawable->driverPrivate;
	struct trident_renderbuffer *drb = tfb->depth_rb;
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
		attachments[i++] = tfb->color_rb[0]->cpp * 8;
	}
	if (tfb->color_rb[1]) {
		attachments[i++] = __DRI_BUFFER_BACK_LEFT;
		attachments[i++] = tfb->color_rb[1]->cpp * 8;
	}

	buffers = screen->dri2.loader->getBuffersWithFormat(drawable,
		&drawable->w, &drawable->h, attachments, i / 2, &count,
		drawable->loaderPrivate);
	if (!buffers)
		return;

	for (i = 0; i < count; i++) {
		struct trident_renderbuffer *rb;
		struct trident_bo *bo;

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
		bo = trident_bo_open_name(&tscreen->bom, buffers[i].name);
		trident_bo_reference(&rb->bo, bo);
		trident_bo_unref(bo);
	}

	/* The engine addresses 16 bit depth with the colour buffer's pixel pitch */
	if (drb && drawable->w > 0 && drawable->h > 0 &&
	    (tfb->color_rb[1] ? tfb->color_rb[1] : tfb->color_rb[0])) {
		const struct trident_renderbuffer *crb = tfb->color_rb[1] ?
			tfb->color_rb[1] : tfb->color_rb[0];
		const unsigned pitch = crb->cpp ?
			crb->pitch / crb->cpp * drb->cpp : 0;
		/* one pixel after the last row, which the kernel asks for */
		const uint64_t size = (uint64_t)pitch * drawable->h + drb->cpp;

		if (pitch && (!drb->bo || drb->pitch != pitch ||
			      drb->bo->size < size)) {
			struct trident_bo *bo = trident_bo_create(&tscreen->bom,
				ALIGN(size, 4096), TRIDENT_GEM_DOMAIN_VRAM);
			trident_bo_reference(&drb->bo, bo);
			trident_bo_unref(bo);
			drb->pitch = pitch;
		}
	}

	tmesa->dirty |= TRIDENT_UPLOAD_ALL;
	tmesa->NewGLState |= _NEW_BUFFERS;
	driUpdateFramebufferSize(&tmesa->glCtx, drawable);
}

void tridentPrepareRender(tridentContextPtr tmesa)
{
	__DRIcontext *driContext = tmesa->driContext;
	__DRIdrawable *drawable;
	__DRIscreen *screen = driContext->driScreenPriv;

	if (!screen->dri2.loader)
		return;
	drawable = driContext->driDrawablePriv;
	if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
		if (drawable->lastStamp != drawable->dri2.stamp)
			trident_update_renderbuffers(driContext, drawable);
		tridentUpdateDrawBuffer(&tmesa->glCtx);
		driContext->dri2.draw_stamp = drawable->dri2.stamp;
	}
	drawable = driContext->driReadablePriv;
	if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
		if (drawable->lastStamp != drawable->dri2.stamp)
			trident_update_renderbuffers(driContext, drawable);
		driContext->dri2.read_stamp = drawable->dri2.stamp;
	}
}

GLboolean tridentMakeCurrent(__DRIcontext *driContextPriv,
			     __DRIdrawable *driDrawPriv,
			     __DRIdrawable *driReadPriv)
{
	GET_CURRENT_CONTEXT(curCtx);
	struct gl_framebuffer *drfb, *readfb;
	tridentContextPtr tmesa = driContextPriv ?
		driContextPriv->driverPrivate : NULL;

	if (curCtx && (tridentContextPtr)curCtx != tmesa)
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
		trident_update_renderbuffers(driContextPriv, driDrawPriv);
		driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
	}
	if (driReadPriv && driDrawPriv != driReadPriv) {
		trident_update_renderbuffers(driContextPriv, driReadPriv);
		driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
	}
	tmesa->dirty |= TRIDENT_UPLOAD_ALL;
	tmesa->NewGLState = ~0;
	_mesa_make_current(&tmesa->glCtx, drfb, readfb);
	_mesa_update_state(&tmesa->glCtx);
	tridentUpdateDrawBuffer(&tmesa->glCtx);
	return GL_TRUE;
}

GLboolean tridentUnbindContext(__DRIcontext *driContextPriv)
{
	_mesa_make_current(NULL, NULL, NULL);
	return GL_TRUE;
}
