// SPDX-License-Identifier: MIT
/*
 * SGI VPro (Odyssey) classic DRI driver: contexts and DRI2 buffers
 * Copyright 2026 René Rebe <rene@exactco.de>
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "main/api_exec.h"
#include "main/context.h"
#include "main/extensions.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "main/renderbuffer.h"
#include "main/state.h"
#include "main/version.h"
#include "main/vtxfmt.h"
#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "vbo/vbo.h"
#include "drivers/common/driverfuncs.h"
#include "drivers/common/meta.h"
#include "util/u_memory.h"
#include "utils.h"
#include "drm-uapi/odyssey_drm.h"

#include "odyssey_context.h"

/* render target layout requested from the X server: bits per pixel */
#define ODY_DRI2_FORMAT	(ODY_RT_CPP * 8)

static void ody_flush(struct gl_context *ctx, unsigned gallium_flush_flags)
{
	struct ody_context *octx = ody_context(ctx);
	__DRIcontext *dri = octx->dri;
	__DRIdrawable *draw = dri->driDrawablePriv;
	__DRIscreen *screen = dri->driScreenPriv;
	struct gl_framebuffer *fb = ctx->DrawBuffer;

	(void)gallium_flush_flags;
	if (ctx->Driver.CurrentExecPrimitive == PRIM_OUTSIDE_BEGIN_END)
		_swrast_flush(ctx);
	ody_prim_end(octx);
	if (fb && _mesa_is_winsys_fbo(fb)) {
		unsigned i;

		for (i = 0; i < BUFFER_COUNT; i++) {
			struct gl_renderbuffer *rb = fb->Attachment[i].Renderbuffer;

			if (rb && i <= BUFFER_BACK_LEFT)
				ody_rb_sync_board(octx, ody_renderbuffer(rb));
		}
	}
	ody_cmd_flush(octx);
	/* the X server copies the fake front to the window */
	if (draw && fb && _mesa_is_winsys_fbo(fb) && _mesa_is_front_buffer_drawing(fb) &&
	    screen->dri2.loader && screen->dri2.loader->flushFrontBuffer)
		screen->dri2.loader->flushFrontBuffer(draw, draw->loaderPrivate);
}

static void ody_finish(struct gl_context *ctx)
{
	struct ody_context *octx = ody_context(ctx);

	ody_flush(ctx, 0);
	ody_fence_wait(octx->screen->fd, octx->last_fence);
}

static void ody_update_target(struct ody_context *octx)
{
	struct gl_context *ctx = &octx->ctx;
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	struct ody_renderbuffer *t = NULL;

	if (fb && _mesa_is_winsys_fbo(fb) && fb->_NumColorDrawBuffers == 1 &&
	    fb->_ColorDrawBuffers[0]) {
		struct ody_renderbuffer *orb = ody_renderbuffer(fb->_ColorDrawBuffers[0]);

		if (orb->bo && orb->cpp == ODY_RT_CPP)
			t = orb;
	}
	if (t != octx->target) {
		ody_prim_end(octx);
		octx->target = t;
	}
	ody_update_fallbacks(ctx);
}

static void ody_draw_buffer(struct gl_context *ctx)
{
	struct ody_context *octx = ody_context(ctx);

	/* front rendering needs the fake front from the X server */
	if (ctx->DrawBuffer && _mesa_is_winsys_fbo(ctx->DrawBuffer) && octx->dri->driDrawablePriv)
		dri2InvalidateDrawable(octx->dri->driDrawablePriv);
	ody_update_target(octx);
}

static void ody_viewport(struct gl_context *ctx)
{
	struct ody_context *octx = ody_context(ctx);
	__DRIcontext *dri = octx->dri;

	if (dri->driDrawablePriv)
		dri2InvalidateDrawable(dri->driDrawablePriv);
	if (dri->driReadablePriv && dri->driReadablePriv != dri->driDrawablePriv)
		dri2InvalidateDrawable(dri->driReadablePriv);
}

/* the DRI2 buffers of a drawable; render targets have the pbuffer layout */
void ody_update_buffers(struct ody_context *octx, __DRIdrawable *drawable)
{
	__DRIscreen *screen = octx->dri->driScreenPriv;
	struct gl_framebuffer *fb = drawable->driverPrivate;
	struct ody_renderbuffer *front, *back;
	unsigned attachments[8], i = 0;
	__DRIbuffer *buffers;
	int count, k;

	drawable->lastStamp = drawable->dri2.stamp;
	if (!screen->dri2.loader || screen->dri2.loader->base.version < 3 ||
	    !screen->dri2.loader->getBuffersWithFormat)
		return;
	front = ody_renderbuffer(fb->Attachment[BUFFER_FRONT_LEFT].Renderbuffer);
	back = fb->Attachment[BUFFER_BACK_LEFT].Renderbuffer ?
	       ody_renderbuffer(fb->Attachment[BUFFER_BACK_LEFT].Renderbuffer) : NULL;

	ody_prim_end(octx);
	ody_rb_sync_board(octx, front);
	ody_rb_sync_board(octx, back);
	ody_cmd_flush(octx);

	if (!back || _mesa_is_front_buffer_drawing(fb) || _mesa_is_front_buffer_reading(fb)) {
		attachments[i++] = __DRI_BUFFER_FRONT_LEFT;
		attachments[i++] = 32;
		attachments[i++] = __DRI_BUFFER_FAKE_FRONT_LEFT;
		attachments[i++] = ODY_DRI2_FORMAT;
	}
	if (back) {
		attachments[i++] = __DRI_BUFFER_BACK_LEFT;
		attachments[i++] = ODY_DRI2_FORMAT;
	}
	buffers = screen->dri2.loader->getBuffersWithFormat(drawable, &drawable->w, &drawable->h,
							     attachments, i / 2, &count,
							     drawable->loaderPrivate);
	if (!buffers)
		return;

	/* the fake front replaces the real front where the server gave one */
	for (k = 0; k < count; k++) {
		struct ody_renderbuffer *rb;
		struct ody_bo *bo;

		switch (buffers[k].attachment) {
		case __DRI_BUFFER_FRONT_LEFT:
			if (front->bo && front->fake_front)
				continue;
			rb = front;
			rb->fake_front = false;
			break;
		case __DRI_BUFFER_FAKE_FRONT_LEFT:
			rb = front;
			rb->fake_front = true;
			break;
		case __DRI_BUFFER_BACK_LEFT:
			rb = back;
			break;
		default:
			continue;
		}
		if (!rb)
			continue;
		rb->cpp = buffers[k].cpp;
		rb->pitch = buffers[k].pitch;
		if (rb->bo && rb->bo->name == buffers[k].name)
			continue;
		bo = ody_bo_open_name(octx->screen->fd, buffers[k].name);
		ody_bo_reference(&rb->stage, NULL);
		ody_bo_reference(&rb->bo, bo);
		ody_bo_reference(&bo, NULL);
		rb->host_valid = rb->host_dirty = false;
		if (rb->bo && rb->cpp != ODY_RT_CPP && buffers[k].attachment != __DRI_BUFFER_FRONT_LEFT)
			fprintf(stderr, "odyssey: DRI2 buffer with %u bytes per pixel, "
				"rendering in software\n", rb->cpp);
	}
	driUpdateFramebufferSize(&octx->ctx, drawable);
}

/* new buffers after a swap or resize (dri2InvalidateDrawable) */
void ody_prepare_render(struct ody_context *octx)
{
	__DRIcontext *dri = octx->dri;
	__DRIdrawable *drawable = dri->driDrawablePriv;

	if (drawable && drawable->dri2.stamp != dri->dri2.draw_stamp) {
		if (drawable->lastStamp != drawable->dri2.stamp)
			ody_update_buffers(octx, drawable);
		dri->dri2.draw_stamp = drawable->dri2.stamp;
	}
	drawable = dri->driReadablePriv;
	if (drawable && drawable->dri2.stamp != dri->dri2.read_stamp) {
		if (drawable->lastStamp != drawable->dri2.stamp)
			ody_update_buffers(octx, drawable);
		dri->dri2.read_stamp = drawable->dri2.stamp;
	}
	ody_update_target(octx);
}

static void ody_init_driver_funcs(struct dd_function_table *functions)
{
	functions->Flush = ody_flush;
	functions->Finish = ody_finish;
	functions->Clear = ody_clear;
	functions->DrawBuffer = ody_draw_buffer;
	functions->Viewport = ody_viewport;
}

GLboolean ody_create_context(gl_api api, const struct gl_config *visual, __DRIcontext *dri,
			     const struct __DriverContextConfig *cfg, unsigned *error,
			     void *share)
{
	struct ody_screen *os = dri->driScreenPriv->driverPrivate;
	struct drm_odyssey_ctx_create cc = { 0 };
	struct dd_function_table functions;
	struct swrast_device_driver *swdd;
	struct ody_context *octx;
	struct gl_context *ctx;

	if (api != API_OPENGL_COMPAT) {
		*error = __DRI_CTX_ERROR_BAD_API;
		return GL_FALSE;
	}
	if (cfg->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
		*error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
		return GL_FALSE;
	}
	if (cfg->attribute_mask) {
		*error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
		return GL_FALSE;
	}
	octx = align_calloc(sizeof(*octx), 16);
	if (!octx) {
		*error = __DRI_CTX_ERROR_NO_MEMORY;
		return GL_FALSE;
	}
	octx->screen = os;
	octx->dri = dri;
	driParseConfigFiles(&octx->optionCache, &os->optionCache, dri->driScreenPriv->myNum,
			    "odyssey", NULL, NULL, NULL, 0, NULL, 0);

	_mesa_init_driver_functions(&functions);
	_tnl_init_driver_draw_function(&functions);
	ody_init_driver_funcs(&functions);
	ody_init_state_funcs(&functions);
	ody_init_texture_funcs(&functions);
	ody_init_pixel_funcs(&functions);

	ctx = &octx->ctx;
	if (!_mesa_initialize_context(ctx, api, visual,
				      share ? &((struct ody_context *)share)->ctx : NULL,
				      &functions)) {
		driDestroyOptionCache(&octx->optionCache);
		align_free(octx);
		*error = __DRI_CTX_ERROR_NO_MEMORY;
		return GL_FALSE;
	}
	dri->driverPrivate = octx;
	driContextSetFlags(ctx, cfg->flags);

	/* one texture unit (3D 12b traces one), levels of 3D 12b */
	ctx->Const.MaxTextureUnits = 1;
	ctx->Const.MaxTextureCoordUnits = 1;
	ctx->Const.MaxCombinedTextureImageUnits = 1;
	ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits = 1;
	ctx->Const.MaxTextureSize = 2048;
	ctx->Const.StripTextureBorder = GL_TRUE;
	ctx->Const.MaxDrawBuffers = 1;
	ctx->Const.MaxColorAttachments = 1;
	/* 12 bit fields of the scissor word (3D 9) */
	ctx->Const.MaxViewportWidth = 4096;
	ctx->Const.MaxViewportHeight = 4096;
	ctx->Const.MaxRenderbufferSize = 4096;
	/* widths in 1/128 (0x1084a, T) */
	ctx->Const.MinLineWidth = 1.0f;
	ctx->Const.MaxLineWidth = 10.0f;
	ctx->Const.MinLineWidthAA = 1.0f;
	ctx->Const.MaxLineWidthAA = 10.0f;
	ctx->Const.LineWidthGranularity = 1.0f / 128;
	ctx->Const.MinPointSize = 1.0f;
	ctx->Const.MaxPointSize = 10.0f;
	ctx->Const.MinPointSizeAA = 1.0f;
	ctx->Const.MaxPointSizeAA = 10.0f;
	ctx->Const.PointSizeGranularity = 1.0f / 128;
	ctx->Const.MaxClipPlanes = 6;
	_mesa_meta_init(ctx);

	_swrast_CreateContext(ctx);
	_vbo_CreateContext(ctx, false);
	_tnl_CreateContext(ctx);
	_swsetup_CreateContext(ctx);
	swdd = _swrast_GetDeviceDriverReference(ctx);
	swdd->SpanRenderStart = ody_span_render_start;
	swdd->SpanRenderFinish = ody_span_render_finish;
	_swrast_allow_pixel_fog(ctx, GL_TRUE);
	_swrast_allow_vertex_fog(ctx, GL_FALSE);
	_tnl_allow_pixel_fog(ctx, GL_TRUE);
	_tnl_allow_vertex_fog(ctx, GL_FALSE);
	ody_init_render(ctx);

	ody_hw_defaults(&octx->hw);
	if (!ody_cmd_init(octx) || drmIoctl(os->fd, DRM_IOCTL_ODYSSEY_CTX_CREATE, &cc)) {
		fprintf(stderr, "odyssey: no hardware context: %s\n", strerror(errno));
		ody_destroy_context(dri);
		*error = __DRI_CTX_ERROR_NO_MEMORY;
		return GL_FALSE;
	}
	octx->hwctx = cc.ctx;
	if (!os->ucode || driQueryOptionb(&octx->optionCache, "no_rast")) {
		if (os->ucode)
			fprintf(stderr, "odyssey: 3D acceleration disabled\n");
		ody_fallback(octx, ODY_FALLBACK_DISABLE, true);
	}
	octx->no_tcl = driQueryOptionb(&octx->optionCache, "odyssey_no_tcl");

	/* the traced blend factors, equations and constant colour (3D 9) */
	ctx->Extensions.EXT_blend_color = true;
	ctx->Extensions.EXT_blend_minmax = true;

	_mesa_override_extensions(ctx);
	_mesa_compute_version(ctx);
	if (ctx->Version < cfg->major_version * 10 + cfg->minor_version) {
		ody_destroy_context(dri);
		*error = __DRI_CTX_ERROR_BAD_VERSION;
		return GL_FALSE;
	}
	_mesa_initialize_dispatch_tables(ctx);
	_mesa_initialize_vbo_vtxfmt(ctx);
	*error = __DRI_CTX_ERROR_SUCCESS;
	return GL_TRUE;
}

void ody_destroy_context(__DRIcontext *dri)
{
	struct ody_context *octx = dri->driverPrivate;
	struct gl_context *ctx;
	GET_CURRENT_CONTEXT(cur);

	if (!octx)
		return;
	ctx = &octx->ctx;
	if (octx->cmd)
		ody_cmd_finish(octx);
	if (octx->hwctx) {
		struct drm_odyssey_ctx_destroy cd = { .ctx = octx->hwctx };

		drmIoctl(octx->screen->fd, DRM_IOCTL_ODYSSEY_CTX_DESTROY, &cd);
	}
	_mesa_meta_free(ctx);
	if (cur == ctx)
		_mesa_make_current(NULL, NULL, NULL);
	_swsetup_DestroyContext(ctx);
	_tnl_DestroyContext(ctx);
	_vbo_DestroyContext(ctx);
	_swrast_DestroyContext(ctx);
	_mesa_free_context_data(ctx, true);
	ody_cmd_fini(octx);
	driDestroyOptionCache(&octx->optionCache);
	align_free(octx);
	dri->driverPrivate = NULL;
}

GLboolean ody_make_current(__DRIcontext *dri, __DRIdrawable *draw, __DRIdrawable *read)
{
	struct ody_context *octx = dri ? dri->driverPrivate : NULL;
	struct gl_framebuffer *drfb, *readfb;
	GET_CURRENT_CONTEXT(cur);

	if (cur && cur != &octx->ctx)
		_mesa_flush(cur);
	if (!octx) {
		_mesa_make_current(NULL, NULL, NULL);
		return GL_TRUE;
	}
	if (!draw && !read) {
		drfb = readfb = _mesa_get_incomplete_framebuffer();
	} else {
		drfb = draw->driverPrivate;
		readfb = read->driverPrivate;
	}
	if (draw) {
		ody_update_buffers(octx, draw);
		dri->dri2.draw_stamp = draw->dri2.stamp;
	}
	if (read && read != draw) {
		ody_update_buffers(octx, read);
		dri->dri2.read_stamp = read->dri2.stamp;
	}
	_mesa_make_current(&octx->ctx, drfb, readfb);
	_mesa_update_state(&octx->ctx);
	octx->hw_valid = false;
	ody_update_target(octx);
	return GL_TRUE;
}

GLboolean ody_unbind_context(__DRIcontext *dri)
{
	struct ody_context *octx = dri->driverPrivate;

	if (octx)
		ody_flush(&octx->ctx, 0);
	_mesa_make_current(NULL, NULL, NULL);
	return GL_TRUE;
}
