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
#include "main/readpix.h"
#include "main/renderbuffer.h"
#include "main/state.h"
#include "main/version.h"
#include "main/vtxfmt.h"
#include "main/texobj.h"
#include "swrast/swrast.h"
#include "swrast/s_renderbuffer.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "vbo/vbo.h"
#include "drivers/common/driverfuncs.h"
#include "drivers/common/meta.h"
#include "util/debug.h"
#include "util/os_misc.h"
#include "util/u_memory.h"
#include "utils.h"
#include "drm-uapi/odyssey_drm.h"

#include "odyssey_context.h"
#include "dri_imaging.h"
#include "main/glformats.h"

static void ody_flush(struct gl_context *ctx, unsigned gallium_flush_flags)
{
	struct ody_context *octx = ody_context(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;

	(void)gallium_flush_flags;
	if (ctx->Driver.CurrentExecPrimitive == PRIM_OUTSIDE_BEGIN_END)
		_swrast_flush(ctx);
	ody_prim_end(octx);
	/*
	 * Host copies of every bound window and pixmap to the board; dropped
	 * after: swaps exchange the physical buffers, the X server and other
	 * contexts draw into them before the next batch.
	 */
	ody_sync_framebuffer(octx, ctx->WinSysDrawBuffer, true);
	if (ctx->WinSysReadBuffer != ctx->WinSysDrawBuffer)
		ody_sync_framebuffer(octx, ctx->WinSysReadBuffer, true);
	if (fb && _mesa_is_winsys_fbo(fb) && fb != ctx->WinSysDrawBuffer)
		ody_sync_framebuffer(octx, fb, true);
	ody_cmd_flush(octx);
	/*
	 * X and other clients act on the drawable after a flush; a window's
	 * back buffers are seen only after the swap, which the frame end orders
	 * (Quake 2 flushes before every swap)
	 */
	if (!(octx->target && ody_rb_window(octx->target) && !(octx->draw_buffers & ODY_BUF_FRONT) &&
	      !octx->no_frame_end && (octx->screen->submit_flags & ODYSSEY_SUBMIT_FLAG_FRAME_END)))
		ody_cmd_drain(octx);
}

static struct ody_renderbuffer *ody_fb_rb(struct gl_framebuffer *fb, gl_buffer_index i);

/*
 * The flush before a DRI2 swap of fb's window: the batch carries
 * SUBMIT_FLAG_FRAME_END and the kernel orders X's swap after it, so the
 * GL thread does not wait for the queue to reach the kernel.  The first
 * frame end into a window still drains (the kernel learns its client
 * there).  false: an ordinary flush is needed.
 */
bool ody_flush_frame_end(struct ody_context *octx, struct gl_framebuffer *fb)
{
	struct gl_context *ctx = &octx->ctx;
	struct ody_renderbuffer *rb = fb ? ody_fb_rb(fb, BUFFER_BACK_LEFT) : NULL;

	if (octx->no_frame_end || !octx->async || !rb || !rb->bo || !ody_rb_window(rb) ||
	    !(octx->screen->submit_flags & ODYSSEY_SUBMIT_FLAG_FRAME_END))
		return false;
	if (ctx->Driver.CurrentExecPrimitive == PRIM_OUTSIDE_BEGIN_END)
		_swrast_flush(ctx);
	ody_prim_end(octx);
	ody_sync_framebuffer(octx, ctx->WinSysDrawBuffer, true);
	if (ctx->WinSysReadBuffer != ctx->WinSysDrawBuffer)
		ody_sync_framebuffer(octx, ctx->WinSysReadBuffer, true);
	/* the frame end names the window: a batch of its own when the last one drew elsewhere */
	if (octx->batch_draw != rb->bo->handle)
		ody_cmd_select(octx, rb->bo, rb->bo, ODYSSEY_BUF_BACK_LEFT);
	if (!octx->cmd_count)
		ody_emit_sync(octx);
	ody_cmd_wait_frame_end(octx);
	octx->frame_end_next = true;
	ody_cmd_flush(octx);
	if (octx->fe_bo != rb->bo) {
		ody_cmd_drain(octx);
		octx->fe_bo = rb->bo;
	}
	return true;
}

static void ody_finish(struct gl_context *ctx)
{
	struct ody_context *octx = ody_context(ctx);

	ody_flush(ctx, 0);
	ody_cmd_drain(octx);
	ody_fence_wait(octx->screen->fd, octx->last_fence);
}

static struct ody_renderbuffer *ody_fb_rb(struct gl_framebuffer *fb, gl_buffer_index i)
{
	return fb->Attachment[i].Renderbuffer ? ody_renderbuffer(fb->Attachment[i].Renderbuffer)
					      : NULL;
}

/*
 * A buffer the board draws into: a WINDOW object or an FBO colour buffer,
 * a render-to-texture level once a full clear made the board copy valid.
 */
bool ody_rb_board_target(const struct ody_renderbuffer *orb)
{
	return orb && orb->base.Base.ClassID == ODY_RB_CLASS && orb->kind == ODY_RB_COLOR &&
	       orb->bo && (ody_rb_window(orb) || (orb->fbo && (!orb->rtt_image || orb->board_valid)));
}

/*
 * The drawable and logical buffers of the next batches.  Windows take
 * SetDrawBuffer's request m: FRONT_AND_BACK draws primitives into the
 * front only unless the octbytes option is set or the window's w2 field
 * 12..10 is not 3 (8-byte layer), glClear does both (libGLcore
 * __glOdyim_DrawBuffer, memory reference 2a.1, S + T).
 */
void ody_update_target(struct ody_context *octx)
{
	struct gl_context *ctx = &octx->ctx;
	struct gl_framebuffer *fb = ctx->DrawBuffer, *rfb = ctx->ReadBuffer;
	struct ody_renderbuffer *t = NULL, *r;
	uint32_t m = 0;
	unsigned i;

	if (fb && (_mesa_is_winsys_fbo(fb) || _mesa_is_user_fbo(fb))) {
		for (i = 0; i < fb->_NumColorDrawBuffers; i++) {
			struct ody_renderbuffer *orb = fb->_ColorDrawBuffers[i] ?
				ody_renderbuffer(fb->_ColorDrawBuffers[i]) : NULL;

			if (!orb)
				continue;
			if (!ody_rb_board_target(orb) || (t && t->bo != orb->bo)) {
				t = NULL;
				m = 0;
				break;
			}
			if (!t || orb->logical == ODYSSEY_BUF_FRONT_LEFT)
				t = orb;
			m |= orb->logical;
		}
		/* GL_NONE: the window stays bound, no buffer written */
		if (!t && !m && fb->_NumColorDrawBuffers == 1 && !fb->_ColorDrawBuffers[0] &&
		    _mesa_is_winsys_fbo(fb) && ody_rb_board_target(ody_fb_rb(fb, BUFFER_FRONT_LEFT)))
			t = ody_fb_rb(fb, BUFFER_FRONT_LEFT);
		/* FRONT_AND_BACK as the front of each eye drawn (mono FL | BL, stereo all four) */
		if (t && ody_rb_window(t) && (m & ODY_BUF_FRONT) &&
		    (m & ODY_BUF_BACK) == (m & ODY_BUF_FRONT) << 2 && !ody_frontback_one_pass(octx, t))
			m &= ODY_BUF_FRONT;
	}
	if (fb && _mesa_is_user_fbo(fb))
		ody_fbo_pair_ds(octx, fb, t);
	if (t != octx->target) {
		ody_prim_end(octx);
		octx->target = t;
		octx->state_dirty = octx->full_dirty = true;
	}
	if (octx->draw_buffers != m)
		octx->state_dirty = octx->full_dirty = true;
	octx->draw_handle = t ? t->bo->handle : 0;
	octx->draw_bo = t ? t->bo : NULL;
	octx->draw_buffers = m;
	r = rfb && rfb->_ColorReadBuffer ? ody_renderbuffer(rfb->_ColorReadBuffer) : NULL;
	octx->read_handle = ody_rb_board_target(r) ? r->bo->handle : octx->draw_handle;
	octx->read_bo = ody_rb_board_target(r) ? r->bo : octx->draw_bo;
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

	/* loaders with invalidate events report resizes themselves */
	if (dri->driScreenPriv->dri2.useInvalidate)
		return;
	if (dri->driDrawablePriv)
		dri2InvalidateDrawable(dri->driDrawablePriv);
	if (dri->driReadablePriv && dri->driReadablePriv != dri->driDrawablePriv)
		dri2InvalidateDrawable(dri->driReadablePriv);
}

/*
 * The DRI2 buffers of a drawable: a GL window's WINDOW object for front,
 * back, depth and stencil, X pixmaps for GLX pixmaps/pbuffers.  false:
 * the query failed, the next prepare_render asks again.
 */
bool ody_update_buffers(struct ody_context *octx, __DRIdrawable *drawable)
{
	__DRIscreen *screen = octx->dri->driScreenPriv;
	struct gl_framebuffer *fb = drawable->driverPrivate;
	struct ody_renderbuffer *front, *ds, *col[4];
	static const unsigned names[4] = { __DRI_BUFFER_FRONT_LEFT, __DRI_BUFFER_BACK_LEFT,
					   __DRI_BUFFER_FRONT_RIGHT, __DRI_BUFFER_BACK_RIGHT };
	static const gl_buffer_index idx[4] = { BUFFER_FRONT_LEFT, BUFFER_BACK_LEFT,
						BUFFER_FRONT_RIGHT, BUFFER_BACK_RIGHT };
	unsigned attachments[8], i = 0, j;
	__DRIbuffer *buffers;
	bool ok = true;
	int count, k;

	if (!screen->dri2.loader || screen->dri2.loader->base.version < 3 ||
	    !screen->dri2.loader->getBuffersWithFormat) {
		drawable->lastStamp = drawable->dri2.stamp;
		return true;
	}
	for (j = 0; j < 4; j++)
		col[j] = ody_fb_rb(fb, idx[j]);
	front = col[0];

	ody_prim_end(octx);
	ody_sync_framebuffer(octx, fb, false);
	ody_cmd_flush(octx);

	/* a GL window: all names are its WINDOW object (DESIGN "GL windows"), stereo 4 */
	for (j = 0; j < 4; j++) {
		if (!col[j])
			continue;
		attachments[i++] = names[j];
		attachments[i++] = 32;
	}
	buffers = screen->dri2.loader->getBuffersWithFormat(drawable, &drawable->w, &drawable->h,
							     attachments, i / 2, &count,
							     drawable->loaderPrivate);
	if (!buffers)
		return false;

	for (k = 0; k < count; k++) {
		struct ody_renderbuffer *rb = NULL, *other = NULL;
		struct ody_bo *bo = NULL;

		for (j = 0; j < 4; j++)
			if (buffers[k].attachment == names[j])
				rb = col[j];
		/* single-buffered windows get the fake front: the same WINDOW object */
		if (buffers[k].attachment == __DRI_BUFFER_FAKE_FRONT_LEFT)
			rb = col[0];
		else if (buffers[k].attachment == __DRI_BUFFER_FAKE_FRONT_RIGHT)
			rb = col[2];
		if (!rb)
			continue;
		/* another buffer of the window already holds the object */
		for (j = 0; j < 4; j++)
			if (col[j] && col[j] != rb && col[j]->bo &&
			    col[j]->bo->name == buffers[k].name)
				other = col[j];
		rb->cpp = buffers[k].cpp;
		rb->pitch = buffers[k].pitch;
		if (rb->bo && rb->bo->name == buffers[k].name)
			continue;
		rb->fbo = false;
		if (other && other->bo && other->bo->name == buffers[k].name)
			ody_bo_reference(&bo, other->bo);
		else
			bo = ody_bo_open_name(octx->screen->fd, buffers[k].name);
		if (!bo)
			ok = false;
		ody_rb_detach(octx, rb);
		ody_bo_reference(&rb->stage, NULL);
		ody_bo_reference(&rb->bo, bo);
		ody_bo_reference(&bo, NULL);
		rb->host_valid = rb->host_dirty = rb->noxfer = false;
		free(rb->base.Buffer);
		rb->base.Buffer = NULL;
		/* the host copy layout of the buffer kind */
		rb->base.Base.Format = ody_rb_ximage(rb) ? ODY_FORMAT_XBGR :
				       fb->Visual.alphaBits ? ODY_FORMAT_RGBA : ODY_FORMAT_RGBX;
		if (rb->bo && !ody_rb_board_target(rb) && !ody_rb_ximage(rb))
			fprintf(stderr, "odyssey: DRI2 buffer of domain %u, %u bytes per pixel: "
				"no CPU access\n", rb->bo->domain, rb->cpp);
	}
	/* depth and stencil: the front buffer's WINDOW object (main pixel) */
	for (k = BUFFER_DEPTH; front && k <= BUFFER_STENCIL; k++) {
		ds = ody_fb_rb(fb, k);
		if (!ds || ds->base.Base.ClassID != ODY_RB_CLASS || ds->bo == front->bo)
			continue;
		ody_bo_reference(&ds->bo, front->bo);
		ody_bo_reference(&ds->stage, NULL);
		ds->host_valid = ds->host_dirty = false;
	}
	driUpdateFramebufferSize(&octx->ctx, drawable);
	if (ok)
		drawable->lastStamp = drawable->dri2.stamp;
	return ok;
}

/* new buffers after a swap or resize (dri2InvalidateDrawable) */
void ody_prepare_render(struct ody_context *octx)
{
	__DRIcontext *dri = octx->dri;
	__DRIdrawable *drawable = dri->driDrawablePriv;

	if (drawable && drawable->dri2.stamp != dri->dri2.draw_stamp) {
		if (drawable->lastStamp == drawable->dri2.stamp ||
		    ody_update_buffers(octx, drawable))
			dri->dri2.draw_stamp = drawable->dri2.stamp;
	}
	drawable = dri->driReadablePriv;
	if (drawable && drawable->dri2.stamp != dri->dri2.read_stamp) {
		if (drawable->lastStamp == drawable->dri2.stamp ||
		    ody_update_buffers(octx, drawable))
			dri->dri2.read_stamp = drawable->dri2.stamp;
	}
	ody_update_target(octx);
}

static void ody_draw(struct gl_context *ctx, const struct _mesa_prim *prims, unsigned nr_prims,
		     const struct _mesa_index_buffer *ib, bool index_bounds_valid,
		     bool primitive_restart, unsigned restart_index, unsigned min_index,
		     unsigned max_index, unsigned num_instances, unsigned base_instance)
{
	struct ody_context *octx = ody_context(ctx);

	if (unlikely(octx->trace_marks) && nr_prims) {
		unsigned i, count = 0;

		for (i = 0; i < nr_prims; i++)
			count += prims[i].count;
		ody_mark_emit(octx, "draw %u %u", prims[0].mode, count);
	}
	if (ody_draw_direct(ctx, prims, nr_prims, ib, primitive_restart, num_instances))
		return;
	_tnl_draw(ctx, prims, nr_prims, ib, index_bounds_valid, primitive_restart, restart_index,
		  min_index, max_index, num_instances, base_instance);
}

static void ody_read_pixels(struct gl_context *ctx, GLint x, GLint y, GLsizei w, GLsizei h,
			    GLenum format, GLenum type, const struct gl_pixelstore_attrib *pack,
			    GLvoid *pixels)
{
	ody_mark(ody_context(ctx), "readpixels %dx%d 0x%x 0x%x", w, h, format, type);
	/* the buffers after a resize or swap */
	ody_prepare_render(ody_context(ctx));
	if (ody_context(ctx)->imaging && _mesa_is_color_format(format) && format != GL_COLOR_INDEX &&
	    dri_imaging_active(ctx)) {
		/* libGLcore reads back and applies imaging on the host */
		dri_imaging_read_pixels(ctx, x, y, w, h, format, type, pack, pixels);
		return;
	}
	_mesa_readpixels(ctx, x, y, w, h, format, type, pack, pixels);
}

/* hinv model names (variants reference): Buzz A V6/V8, Buzz B V10/V12 by memory */
static const GLubyte *ody_get_string(struct gl_context *ctx, GLenum name)
{
	struct ody_screen *os = ody_context(ctx)->screen;
	unsigned mib = os->board_mem >> 20;
	bool b = ody_buzz_b(os);
	const char *model = mib == 32 ? (b ? "V10" : "V6") : mib == 128 ? (b ? "V12" : "V8") :
			    (b ? "VPro+" : "VPro");

	switch (name) {
	case GL_VENDOR:
		return (const GLubyte *)"SGI";
	case GL_EXTENSIONS:
		return ody_context(ctx)->imaging ? (const GLubyte *)dri_imaging_extensions(ctx) : NULL;
	case GL_RENDERER:
		if (!os->renderer[0])
			snprintf(os->renderer, sizeof(os->renderer), "Mesa DRI SGI VPro %s (Buzz %c%u, %u MiB)",
				 model, b ? 'B' : 'A', os->buzz & 0xff, mib);
		return (const GLubyte *)os->renderer;
	default:
		return NULL;
	}
}

static void ody_init_driver_funcs(struct dd_function_table *functions)
{
	functions->GetString = ody_get_string;
	functions->Draw = ody_draw;
	functions->ReadPixels = ody_read_pixels;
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
	ody_init_accum_funcs(&functions);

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
	/* 512 below 128 MiB, 2048 at 128 MiB (variants reference 3.2, S + T) */
	ctx->Const.MaxTextureSize = octx->screen->board_mem < (128ull << 20) ? 512 : 2048;
	ctx->Const.StripTextureBorder = GL_TRUE;
	/* one texture of at most an eighth of the host memory: larger ones exhausted Octanes without swap */
	{
		uint64_t ram;

		if (os_get_total_physical_memory(&ram))
			ctx->Const.MaxTextureMbytes = MIN2(ctx->Const.MaxTextureMbytes, MAX2(ram >> 23, 16));
	}
	/* one drawn colour buffer; any of the attachments through glDrawBuffer */
	ctx->Const.MaxDrawBuffers = 1;
	ctx->Const.MaxColorAttachments = MAX_COLOR_ATTACHMENTS;
	/* 12 bit fields of the scissor word (3D 9) */
	ctx->Const.MaxViewportWidth = 4096;
	ctx->Const.MaxViewportHeight = 4096;
	ctx->Const.MaxRenderbufferSize = 4096;
	/* widths in 1/128 (0x1084a, T) */
	ctx->Const.MinLineWidth = 1.0f;
	ctx->Const.MaxLineWidth = 10.0f;
	/* LINE_WIDTH_RANGE / POINT_SIZE_RANGE 0.5..10 step 0.125 (texture reference 0) */
	ctx->Const.MinLineWidthAA = 0.5f;
	ctx->Const.MaxLineWidthAA = 10.0f;
	ctx->Const.LineWidthGranularity = 0.125f;
	ctx->Const.MinPointSize = 1.0f;
	ctx->Const.MaxPointSize = 10.0f;
	ctx->Const.MinPointSizeAA = 0.5f;
	ctx->Const.MaxPointSizeAA = 10.0f;
	ctx->Const.PointSizeGranularity = 0.125f;
	/* LOD fields s5.8, the vendor's clamp at +-15 */
	ctx->Const.MaxTextureLodBias = 15.0f;
	ctx->Const.MaxClipPlanes = 6;
	_mesa_meta_init(ctx);

	_swrast_CreateContext(ctx);
	{
		/* swrast's renderbuffer storage for the formats the board does not hold */
		struct gl_renderbuffer *soft = _swrast_new_soft_renderbuffer(ctx, 0);

		if (soft) {
			octx->soft_storage = soft->AllocStorage;
			soft->Delete(ctx, soft);
		}
	}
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
	octx->stats_on = getenv("ODYSSEY_STATS") && atoi(getenv("ODYSSEY_STATS"));
	octx->stats_every = octx->stats_on && atoi(getenv("ODYSSEY_STATS")) > 1 ?
			     atoi(getenv("ODYSSEY_STATS")) : 256;
	octx->tex_downscale = driQueryOptionb(&octx->optionCache, "odyssey_tex_downscale");
	octx->tex_reduce = driQueryOptionb(&octx->optionCache, "odyssey_tex_reduce");
	octx->trace_marks = env_var_as_boolean("ODYSSEY_TRACE_MARKS", false);
	octx->stats = octx->stats_on;
	octx->dump = env_var_as_boolean("ODYSSEY_DUMP", false);
	octx->fbo_board = env_var_as_boolean("ODYSSEY_FBO_BOARD", true);
	octx->no_direct = !env_var_as_boolean("ODYSSEY_DIRECT", true);
	octx->gen_mipmap = getenv("ODYSSEY_GENMIPMAP") ? atoi(getenv("ODYSSEY_GENMIPMAP")) : 2;
	octx->join = env_var_as_boolean("ODYSSEY_JOIN", false);
	octx->no_frame_end = !env_var_as_boolean("ODYSSEY_FRAME_END", true);
	octx->no_fast_validate = !env_var_as_boolean("ODYSSEY_FAST_VALIDATE", true);
	octx->frontback_octbytes = driQueryOptionb(&octx->optionCache,
						   "odyssey_frontback_octbytes");
	octx->setprogram_vendor = driQueryOptionb(&octx->optionCache,
						  "odyssey_setprogram_vendor");

	/* the traced blend factors, equations and constant colour (3D 9) */
	ctx->Extensions.EXT_blend_color = true;
	ctx->Extensions.EXT_blend_minmax = true;
	ctx->Extensions.ARB_texture_border_clamp = true;
	/* decompressed into RGBA8 at the upload (odyssey_tex.c), swrast samples them too */
	ctx->Extensions.EXT_texture_compression_s3tc = true;
	/* RGB/RGBA colour buffers on the board, the rest through swrast (odyssey_pixel.c) */
	ctx->Extensions.ARB_framebuffer_object = true;

	_mesa_override_extensions(ctx);
	_mesa_compute_version(ctx);
	if (ctx->Version < cfg->major_version * 10 + cfg->minor_version) {
		ody_destroy_context(dri);
		*error = __DRI_CTX_ERROR_BAD_VERSION;
		return GL_FALSE;
	}
	_mesa_initialize_dispatch_tables(ctx);
	_mesa_initialize_vbo_vtxfmt(ctx);
	/* the imaging subset of libGLcore's extension list (ODYSSEY_IMAGING=0: off) */
	if (env_var_as_boolean("ODYSSEY_IMAGING", true))
		octx->imaging = dri_imaging_init(ctx);
	octx->imaging_board = octx->imaging && env_var_as_boolean("ODYSSEY_IMAGING_BOARD", true);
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
	/* texture objects go through the current context's DeleteTexture */
	if (cur != ctx)
		_mesa_make_current(ctx, NULL, NULL);
	/* vertices still in vbo now: the unbind in _mesa_free_context_data flushed them after _vbo_DestroyContext */
	FLUSH_VERTICES(ctx, 0, 0);
	if (octx->cmd)
		ody_cmd_finish(octx);
	ody_stats_print(octx, true);
	ody_bo_reference(&octx->scratch, NULL);
	free(octx->direct_elts);
	ody_bo_reference(&octx->rgba4_stage, NULL);
	_mesa_reference_texobj(&octx->tex_bound, NULL);
	if (octx->hwctx) {
		struct drm_odyssey_ctx_destroy cd = { .ctx = octx->hwctx };

		drmIoctl(octx->screen->fd, DRM_IOCTL_ODYSSEY_CTX_DESTROY, &cd);
	}
	_mesa_meta_free(ctx);
	/* _mesa_free_context_data flushes after swrast is gone */
	ctx->Driver.Flush = NULL;
	if (octx->imaging)
		dri_imaging_destroy(ctx);
	ody_bo_reference(&octx->lut_stage, NULL);
	free(octx->join_idx);
	_swsetup_DestroyContext(ctx);
	_tnl_DestroyContext(ctx);
	_vbo_DestroyContext(ctx);
	_swrast_DestroyContext(ctx);
	_mesa_free_context_data(ctx, true);
	if (cur && cur != ctx)
		_mesa_make_current(cur, cur->WinSysDrawBuffer, cur->WinSysReadBuffer);
	ody_cmd_fini(octx);
	free(octx->speclut);
	driDestroyOptionCache(&octx->optionCache);
	align_free(octx);
	dri->driverPrivate = NULL;
}

GLboolean ody_make_current(__DRIcontext *dri, __DRIdrawable *draw, __DRIdrawable *read)
{
	struct ody_context *octx = dri ? dri->driverPrivate : NULL;
	struct gl_framebuffer *drfb, *readfb;
	GET_CURRENT_CONTEXT(cur);

	if (cur && (cur != &octx->ctx ||
		    (octx && (cur->WinSysDrawBuffer != (draw ? draw->driverPrivate : NULL) ||
			      cur->WinSysReadBuffer != (read ? read->driverPrivate : NULL)))))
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
	if (draw && ody_update_buffers(octx, draw))
		dri->dri2.draw_stamp = draw->dri2.stamp;
	if (read && read != draw && ody_update_buffers(octx, read))
		dri->dri2.read_stamp = read->dri2.stamp;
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
