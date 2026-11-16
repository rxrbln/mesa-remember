// SPDX-License-Identifier: MIT
/*
 * HP VISUALIZE-FX5/FX10 classic DRI driver: contexts and DRI2 buffers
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
#include "swrast/swrast.h"
#include "swrast/s_renderbuffer.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "vbo/vbo.h"
#include "drivers/common/driverfuncs.h"
#include "drivers/common/meta.h"
#include "util/debug.h"
#include "util/u_memory.h"
#include "utils.h"

#include "visfx_context.h"

static struct visfx_renderbuffer *visfx_fb_rb(struct gl_framebuffer *fb, gl_buffer_index i)
{
	return fb ? visfx_renderbuffer(fb->Attachment[i].Renderbuffer) : NULL;
}

void visfx_hw_failed(struct visfx_context *vctx, const char *what, int err)
{
	if (!vctx->hw_dead)
		fprintf(stderr, "visfx: %s failed (%s), software rendering from now on\n", what,
			strerror(-err));
	vctx->hw_dead = true;
	vctx->features = 0;
	visfx_update_fallbacks(&vctx->ctx);
}

/* the loader copies the fake front to the window */
static void visfx_flush_front(struct visfx_context *vctx)
{
	__DRIdrawable *drawable = vctx->dri->driDrawablePriv;
	__DRIscreen *screen = vctx->dri->driScreenPriv;

	if (!vctx->front_dirty || !drawable || !screen->dri2.loader ||
	    screen->dri2.loader->base.version < 2 || !screen->dri2.loader->flushFrontBuffer)
		return;
	vctx->front_dirty = false;
	screen->dri2.loader->flushFrontBuffer(drawable, drawable->loaderPrivate);
}

static void visfx_flush(struct gl_context *ctx, unsigned gallium_flush_flags)
{
	struct visfx_context *vctx = visfx_context(ctx);

	(void)gallium_flush_flags;
	if (ctx->Driver.CurrentExecPrimitive == PRIM_OUTSIDE_BEGIN_END)
		_swrast_flush(ctx);
	/* X and other clients see window buffers after a flush */
	visfx_sync_framebuffer(vctx, ctx->WinSysDrawBuffer);
	if (ctx->WinSysReadBuffer != ctx->WinSysDrawBuffer)
		visfx_sync_framebuffer(vctx, ctx->WinSysReadBuffer);
	visfx_cmd_flush(vctx, VISFX_SUBMIT_FLUSH);
	if (ctx->DrawBuffer && _mesa_is_winsys_fbo(ctx->DrawBuffer))
		visfx_flush_front(vctx);
}

static void visfx_finish(struct gl_context *ctx)
{
	struct visfx_context *vctx = visfx_context(ctx);
	int ret;

	visfx_flush(ctx, 0);
	if (vctx->hw_dead)
		return;
	ret = visfx_wait_idle(vctx->screen->fd);
	if (ret)
		visfx_hw_failed(vctx, "WAIT_IDLE", ret);
}

/* a drawable's buffers before X acts on them (swap, copy region) */
void visfx_flush_drawable(struct visfx_context *vctx, __DRIdrawable *drawable)
{
	struct gl_context *ctx = &vctx->ctx;

	if (ctx->Driver.CurrentExecPrimitive == PRIM_OUTSIDE_BEGIN_END)
		_swrast_flush(ctx);
	visfx_sync_framebuffer(vctx, drawable->driverPrivate);
	visfx_cmd_flush(vctx, VISFX_SUBMIT_FLUSH);
	if (vctx->stats && !vctx->st_t0)
		vctx->st_t0 = visfx_ns();
	if (vctx->stats && ++vctx->st_frames == vctx->stats) {
		const uint64_t now = visfx_ns();

		fprintf(stderr, "visfx: %u frames in %.1f ms: draw emission %.1f ms (submit ioctl inside it "
			"and at flushes %.1f ms), restore stream %u words of %u registers\n", vctx->stats,
			(now - vctx->st_t0) / 1e6, vctx->st_draw_ns / 1e6, vctx->st_submit_ns / 1e6,
			vctx->rst_count, vctx->nsh);
		vctx->st_t0 = now;
		vctx->st_draw_ns = vctx->st_submit_ns = 0;
		fprintf(stderr, "visfx: %u frames: %u submissions, %llu words, %u level uploads of %llu "
			"texels; %u card object space, %u card window space, %u software (object space: "
			"%s, window space: %s)\n", vctx->stats, vctx->st_submits,
			(unsigned long long)vctx->st_dw, vctx->st_uploads,
			(unsigned long long)vctx->st_up_dw, vctx->st_tnl, vctx->st_win, vctx->st_sw,
			vctx->st_tnl_why ? vctx->st_tnl_why : "-", vctx->st_win_why ? vctx->st_win_why : "-");
		vctx->st_frames = vctx->st_tnl = vctx->st_win = vctx->st_sw = vctx->st_submits = 0;
		vctx->st_dw = vctx->st_up_dw = 0;
		vctx->st_uploads = 0;
		vctx->st_tnl_why = vctx->st_win_why = NULL;
	}
}

/* a front buffer of one eye drawn or read */
static bool visfx_front_used(const struct gl_framebuffer *fb, gl_buffer_index front)
{
	unsigned i;

	if (fb->_ColorReadBufferIndex == front)
		return true;
	for (i = 0; i < fb->_NumColorDrawBuffers; i++)
		if (fb->_ColorDrawBufferIndexes[i] == front)
			return true;
	return false;
}

/*
 * per eye: front request when single buffered, the front is drawn / read or holds drawing not
 * yet flushed to the window (a request without it drops the fake front, the next one refills it
 * from the window)
 */
static unsigned visfx_eye_attachments(struct gl_framebuffer *fb, gl_buffer_index front_idx,
				      gl_buffer_index back_idx, unsigned dri_front,
				      unsigned dri_back, bool front_dirty, unsigned *att)
{
	struct visfx_renderbuffer *front = visfx_fb_rb(fb, front_idx);
	struct visfx_renderbuffer *back = visfx_fb_rb(fb, back_idx);
	unsigned n = 0;

	if (front && (!back || front_dirty || visfx_front_used(fb, front_idx))) {
		att[n++] = dri_front;
		att[n++] = 32;
	}
	if (back) {
		att[n++] = dri_back;
		att[n++] = 32;
	}
	return n;
}

/* back, and the fake front when single-buffered or front drawn / read, of both eyes; false:
 * the next prepare_render asks again */
static bool visfx_update_buffers(struct visfx_context *vctx, __DRIdrawable *drawable)
{
	__DRIscreen *screen = vctx->dri->driScreenPriv;
	struct gl_framebuffer *fb = drawable->driverPrivate;
	struct visfx_renderbuffer *front = visfx_fb_rb(fb, BUFFER_FRONT_LEFT);
	struct visfx_renderbuffer *back = visfx_fb_rb(fb, BUFFER_BACK_LEFT);
	struct visfx_renderbuffer *front_r = visfx_fb_rb(fb, BUFFER_FRONT_RIGHT);
	struct visfx_renderbuffer *back_r = visfx_fb_rb(fb, BUFFER_BACK_RIGHT);
	unsigned attachments[8], n;
	__DRIbuffer *buffers;
	bool ok = true, fake = false, fake_r = false;
	int count, k;

	if (!screen->dri2.loader || screen->dri2.loader->base.version < 3 ||
	    !screen->dri2.loader->getBuffersWithFormat) {
		drawable->lastStamp = drawable->dri2.stamp;
		return true;
	}
	visfx_sync_framebuffer(vctx, fb);
	visfx_cmd_flush(vctx, 0);

	n = visfx_eye_attachments(fb, BUFFER_FRONT_LEFT, BUFFER_BACK_LEFT, __DRI_BUFFER_FRONT_LEFT,
				  __DRI_BUFFER_BACK_LEFT, vctx->front_dirty, attachments);
	n += visfx_eye_attachments(fb, BUFFER_FRONT_RIGHT, BUFFER_BACK_RIGHT,
				   __DRI_BUFFER_FRONT_RIGHT, __DRI_BUFFER_BACK_RIGHT, vctx->front_dirty,
				   attachments + n);
	if (!n) {
		drawable->lastStamp = drawable->dri2.stamp;
		return true;
	}
	buffers = screen->dri2.loader->getBuffersWithFormat(drawable, &drawable->w, &drawable->h,
							     attachments, n / 2, &count,
							     drawable->loaderPrivate);
	if (!buffers)
		return false;
	for (k = 0; k < count; k++) {
		fake |= buffers[k].attachment == __DRI_BUFFER_FAKE_FRONT_LEFT;
		fake_r |= buffers[k].attachment == __DRI_BUFFER_FAKE_FRONT_RIGHT;
	}
	for (k = 0; k < count; k++) {
		struct visfx_renderbuffer *vrb = NULL;

		switch (buffers[k].attachment) {
		case __DRI_BUFFER_BACK_LEFT:
			vrb = back;
			break;
		case __DRI_BUFFER_FAKE_FRONT_LEFT:
			vrb = front;
			break;
		case __DRI_BUFFER_FRONT_LEFT:
			/* the real front of a window is the screen: drawn through the fake front */
			vrb = fake ? NULL : front;
			break;
		case __DRI_BUFFER_BACK_RIGHT:
			vrb = back_r;
			break;
		case __DRI_BUFFER_FAKE_FRONT_RIGHT:
			vrb = front_r;
			break;
		case __DRI_BUFFER_FRONT_RIGHT:
			vrb = fake_r ? NULL : front_r;
			break;
		default:
			break;
		}
		if (vrb && !visfx_rb_set_dri2(vctx, vrb, &buffers[k]))
			ok = false;
	}
	driUpdateFramebufferSize(&vctx->ctx, drawable);
	if (ok)
		drawable->lastStamp = drawable->dri2.stamp;
	return ok;
}

/* new buffers after a swap or resize (dri2InvalidateDrawable) */
void visfx_prepare_render(struct visfx_context *vctx)
{
	struct gl_context *ctx = &vctx->ctx;
	__DRIcontext *dri = vctx->dri;
	__DRIdrawable *drawable = dri->driDrawablePriv;
	bool changed = false;

	if (drawable && drawable->dri2.stamp != dri->dri2.draw_stamp) {
		changed = true;
		if (drawable->lastStamp == drawable->dri2.stamp ||
		    visfx_update_buffers(vctx, drawable))
			dri->dri2.draw_stamp = drawable->dri2.stamp;
	}
	drawable = dri->driReadablePriv;
	if (drawable && drawable->dri2.stamp != dri->dri2.read_stamp) {
		changed = true;
		if (drawable->lastStamp == drawable->dri2.stamp ||
		    visfx_update_buffers(vctx, drawable))
			dri->dri2.read_stamp = drawable->dri2.stamp;
	}
	/* new objects and sizes: bounds and card paths of the draw already in progress */
	if (changed && ctx->DrawBuffer) {
		_mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);
		visfx_update_fallbacks(ctx);
	}
}

static void visfx_draw_buffer(struct gl_context *ctx)
{
	struct visfx_context *vctx = visfx_context(ctx);

	/*
	 * front rendering needs the fake front from the X server, which fills a new one from the
	 * window: front drawing reaches the window first (outside any vertex flush here)
	 */
	if (ctx->DrawBuffer && _mesa_is_winsys_fbo(ctx->DrawBuffer) && vctx->dri->driDrawablePriv) {
		visfx_cmd_flush(vctx, 0);
		visfx_flush_front(vctx);
		dri2InvalidateDrawable(vctx->dri->driDrawablePriv);
	}
	visfx_update_fallbacks(ctx);
}

static void visfx_read_buffer(struct gl_context *ctx, GLenum buffer)
{
	struct visfx_context *vctx = visfx_context(ctx);

	(void)buffer;
	if (ctx->ReadBuffer && _mesa_is_winsys_fbo(ctx->ReadBuffer) && vctx->dri->driReadablePriv) {
		visfx_cmd_flush(vctx, 0);
		visfx_flush_front(vctx);
		dri2InvalidateDrawable(vctx->dri->driReadablePriv);
	}
}

static void visfx_viewport(struct gl_context *ctx)
{
	__DRIcontext *dri = visfx_context(ctx)->dri;

	/* loaders with invalidate events report resizes themselves */
	if (dri->driScreenPriv->dri2.useInvalidate)
		return;
	if (dri->driDrawablePriv)
		dri2InvalidateDrawable(dri->driDrawablePriv);
	if (dri->driReadablePriv && dri->driReadablePriv != dri->driDrawablePriv)
		dri2InvalidateDrawable(dri->driReadablePriv);
}

static void visfx_read_pixels(struct gl_context *ctx, GLint x, GLint y, GLsizei w, GLsizei h,
			      GLenum format, GLenum type, const struct gl_pixelstore_attrib *pack,
			      GLvoid *pixels)
{
	visfx_prepare_render(visfx_context(ctx));
	_mesa_readpixels(ctx, x, y, w, h, format, type, pack, pixels);
}

/* Mesa's host accumulation on the current DRI2 buffers (no accumulation hardware) */
static GLboolean visfx_accum(struct gl_context *ctx, GLenum op, GLfloat value, GLint x, GLint y,
			     GLsizei w, GLsizei h)
{
	(void)op;
	(void)value;
	(void)x;
	(void)y;
	(void)w;
	(void)h;
	visfx_prepare_render(visfx_context(ctx));
	return GL_FALSE;
}

static const GLubyte *visfx_get_string(struct gl_context *ctx, GLenum name)
{
	switch (name) {
	case GL_VENDOR:
		return (const GLubyte *)"HP";
	case GL_RENDERER:
		return (const GLubyte *)visfx_context(ctx)->screen->renderer;
	default:
		return NULL;
	}
}

static void visfx_init_driver_funcs(struct dd_function_table *functions)
{
	functions->GetString = visfx_get_string;
	functions->Flush = visfx_flush;
	functions->Finish = visfx_finish;
	functions->Clear = visfx_clear;
	functions->DrawBuffer = visfx_draw_buffer;
	functions->ReadBuffer = visfx_read_buffer;
	functions->Viewport = visfx_viewport;
	functions->ReadPixels = visfx_read_pixels;
	functions->Accum = visfx_accum;
}

static bool visfx_env(const char *name)
{
	return env_var_as_boolean(name, false);
}

GLboolean visfx_create_context(gl_api api, const struct gl_config *visual, __DRIcontext *dri,
			       const struct __DriverContextConfig *cfg, unsigned *error,
			       void *share)
{
	struct visfx_screen *vs = dri->driScreenPriv->driverPrivate;
	struct dd_function_table functions;
	struct swrast_device_driver *swdd;
	struct visfx_context *vctx;
	struct gl_context *ctx;
	struct gl_renderbuffer *soft;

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
	vctx = align_calloc(sizeof(*vctx), 16);
	if (!vctx) {
		*error = __DRI_CTX_ERROR_NO_MEMORY;
		return GL_FALSE;
	}
	vctx->screen = vs;
	vctx->dri = dri;
	driParseConfigFiles(&vctx->optionCache, &vs->optionCache, dri->driScreenPriv->myNum,
			    "visfx", NULL, NULL, NULL, 0, NULL, 0);

	_mesa_init_driver_functions(&functions);
	_tnl_init_driver_draw_function(&functions);
	visfx_init_driver_funcs(&functions);
	visfx_init_state_funcs(&functions);
	visfx_init_buffer_funcs(&functions);
	visfx_init_texture_funcs(&functions);
	visfx_init_pixel_funcs(&functions);
	visfx_init_query_funcs(&functions);

	ctx = &vctx->ctx;
	if (!_mesa_initialize_context(ctx, api, visual,
				      share ? &((struct visfx_context *)share)->ctx : NULL,
				      &functions)) {
		driDestroyOptionCache(&vctx->optionCache);
		align_free(vctx);
		*error = __DRI_CTX_ERROR_NO_MEMORY;
		return GL_FALSE;
	}
	dri->driverPrivate = vctx;
	driContextSetFlags(ctx, cfg->flags);

	/* one texture object per target, no multitexture (OpenGL 1.1) */
	ctx->Const.MaxTextureUnits = 1;
	ctx->Const.MaxTextureCoordUnits = 1;
	ctx->Const.MaxCombinedTextureImageUnits = 1;
	ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits = 1;
	ctx->Const.MaxDrawBuffers = 1;
	/* the card clamps smooth points to 2 (HP's updatePointSizeAndSmoothEnable) */
	ctx->Const.MaxPointSizeAA = MIN2(ctx->Const.MaxPointSizeAA, 2.0f);
	/* HP's texture stage: REPLACE, MODULATE, BLEND, DECAL only (updateMTB, gl-left.md 6) */
	ctx->Extensions.EXT_texture_env_add = GL_FALSE;
	ctx->Extensions.EXT_texture_env_combine = GL_FALSE;
	_mesa_meta_init(ctx);

	_swrast_CreateContext(ctx);
	/* swrast's renderbuffer storage for host-side buffers */
	soft = _swrast_new_soft_renderbuffer(ctx, 0);
	if (soft) {
		vctx->soft_storage = soft->AllocStorage;
		soft->Delete(ctx, soft);
	}
	_vbo_CreateContext(ctx, false);
	_tnl_CreateContext(ctx);
	_swsetup_CreateContext(ctx);
	swdd = _swrast_GetDeviceDriverReference(ctx);
	swdd->SpanRenderStart = visfx_span_render_start;
	swdd->SpanRenderFinish = visfx_span_render_finish;
	visfx_init_render(ctx);

	vctx->debug = visfx_env("VISFX_DEBUG");
	vctx->dump = visfx_env("VISFX_DUMP");
	vctx->sync = visfx_env("VISFX_SYNC");
	vctx->stats = getenv("VISFX_STATS") ? MAX2(atoi(getenv("VISFX_STATS")), 1) : 0;
	if (!vctx->soft_storage || !visfx_cmd_init(vctx)) {
		visfx_destroy_context(dri);
		*error = __DRI_CTX_ERROR_NO_MEMORY;
		return GL_FALSE;
	}
	if (driQueryOptionb(&vctx->optionCache, "no_rast"))
		fprintf(stderr, "visfx: hardware paths disabled, software rendering\n");
	else
		vctx->features = vs->features;
	if (vctx->features)
		visfx_hw_init_emit(vctx);
	visfx_update_fallbacks(ctx);
	/* query2 needs ARB_occlusion_query: sample counts from swrast plus the card's passed bit */
	if (visfx_has(vctx, VISFX_F_OCCLUSION)) {
		ctx->Extensions.ARB_occlusion_query = GL_TRUE;
		ctx->Extensions.ARB_occlusion_query2 = GL_TRUE;
	}

	_mesa_override_extensions(ctx);
	_mesa_compute_version(ctx);
	if (ctx->Version < cfg->major_version * 10 + cfg->minor_version) {
		visfx_destroy_context(dri);
		*error = __DRI_CTX_ERROR_BAD_VERSION;
		return GL_FALSE;
	}
	_mesa_initialize_dispatch_tables(ctx);
	_mesa_initialize_vbo_vtxfmt(ctx);
	*error = __DRI_CTX_ERROR_SUCCESS;
	return GL_TRUE;
}

void visfx_destroy_context(__DRIcontext *dri)
{
	struct visfx_context *vctx = dri->driverPrivate;
	struct gl_context *ctx;
	GET_CURRENT_CONTEXT(cur);

	if (!vctx)
		return;
	ctx = &vctx->ctx;
	/* texture and renderbuffer objects go through the current context's functions */
	if (cur != ctx)
		_mesa_make_current(ctx, NULL, NULL);
	FLUSH_VERTICES(ctx, 0, 0);
	if (vctx->cmd)
		visfx_cmd_flush(vctx, VISFX_SUBMIT_FLUSH);
	visfx_bo_reference(&vctx->scratch, NULL);
	_mesa_meta_free(ctx);
	/* _mesa_free_context_data flushes after swrast is gone */
	ctx->Driver.Flush = NULL;
	_swsetup_DestroyContext(ctx);
	_tnl_DestroyContext(ctx);
	_vbo_DestroyContext(ctx);
	_swrast_DestroyContext(ctx);
	_mesa_free_context_data(ctx, true);
	if (cur && cur != ctx)
		_mesa_make_current(cur, cur->WinSysDrawBuffer, cur->WinSysReadBuffer);
	visfx_cmd_fini(vctx);
	driDestroyOptionCache(&vctx->optionCache);
	align_free(vctx);
	dri->driverPrivate = NULL;
}

GLboolean visfx_make_current(__DRIcontext *dri, __DRIdrawable *draw, __DRIdrawable *read)
{
	struct visfx_context *vctx = dri ? dri->driverPrivate : NULL;
	struct gl_framebuffer *drfb, *readfb;
	GET_CURRENT_CONTEXT(cur);

	if (cur && (!vctx || cur != &vctx->ctx ||
		    cur->WinSysDrawBuffer != (draw ? draw->driverPrivate : NULL) ||
		    cur->WinSysReadBuffer != (read ? read->driverPrivate : NULL)))
		_mesa_flush(cur);
	if (!vctx) {
		_mesa_make_current(NULL, NULL, NULL);
		return GL_TRUE;
	}
	if (!draw || !read) {
		drfb = readfb = _mesa_get_incomplete_framebuffer();
	} else {
		drfb = draw->driverPrivate;
		readfb = read->driverPrivate;
	}
	if (draw && read) {
		if (visfx_update_buffers(vctx, draw))
			dri->dri2.draw_stamp = draw->dri2.stamp;
		if (read != draw && visfx_update_buffers(vctx, read))
			dri->dri2.read_stamp = read->dri2.stamp;
	}
	_mesa_make_current(&vctx->ctx, drfb, readfb);
	_mesa_update_state(&vctx->ctx);
	visfx_update_fallbacks(&vctx->ctx);
	return GL_TRUE;
}

GLboolean visfx_unbind_context(__DRIcontext *dri)
{
	struct visfx_context *vctx = dri->driverPrivate;

	if (vctx)
		_mesa_flush(&vctx->ctx);
	_mesa_make_current(NULL, NULL, NULL);
	return GL_TRUE;
}
