// SPDX-License-Identifier: MIT
/*
 * GL state -> Trident hardware state for the classic DRI driver.
 * Copyright 2026 René Rebe <rene@exactco.de>  (after the s3v driver)
 *
 * The engine depth-tests against its own 16 bit buffer and textures from
 * one unit; blending, alpha test, fog, logic ops, stencil, separate specular
 * and partial colour masks have no traced hardware path and go to swrast.
 * The engine clips only to the render target, so scissors and viewports
 * leaving it are drawn by swrast as well.  The decisions are re-made on
 * every validation, so a fallback ends as soon as its state does.
 */
#include "main/glheader.h"
#include "main/context.h"
#include "main/macros.h"
#include "main/mtypes.h"
#include "main/state.h"
#include "main/stencil.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "main/viewport.h"
#include "math/m_matrix.h"

#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_pipeline.h"

#include "trident_context.h"
#include "trident_ioctl.h"
#include "trident_state.h"
#include "trident_tex.h"
#include "trident_tris.h"
#include "trident_vb.h"

/* Window transform with the y-flip baked in for a window-system buffer, so
 * EMIT_4F_VIEWPORT produces final screen coords (see trident_tris.c, r128).
 */
void tridentCalcViewport(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	GLfloat *m = tmesa->ViewportMatrix;
	float scale[3], translate[3];

	_mesa_get_viewport_xform(ctx, 0, scale, translate);

	m[MAT_SX] = scale[0];
	m[MAT_TX] = translate[0];
	if (_mesa_is_winsys_fbo(ctx->DrawBuffer)) {
		m[MAT_SY] = -scale[1];
		m[MAT_TY] = -translate[1] + ctx->DrawBuffer->Height;
	} else {
		m[MAT_SY] = scale[1];
		m[MAT_TY] = translate[1];
	}
	m[MAT_SZ] = scale[2];
	m[MAT_TZ] = translate[2];
}

/* A buffer the kernel interface can render into */
static GLboolean trident_render_target(const struct trident_renderbuffer *rb)
{
	return rb && rb->bo && (rb->cpp == 2 || rb->cpp == 4) &&
	       !(rb->pitch % 8) && !(rb->pitch % rb->cpp) &&
	       rb->pitch / rb->cpp <= 4096 && rb->base.Base.Width <= 2048 &&
	       rb->base.Base.Height <= 2048;
}

void tridentUpdateDrawBuffer(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	struct trident_renderbuffer *rb = NULL;

	FLUSH_BATCH(tmesa);

	if (_mesa_is_winsys_fbo(fb) && fb->_NumColorDrawBuffers == 1 &&
	    fb->_ColorDrawBuffers[0])
		rb = trident_renderbuffer(fb->_ColorDrawBuffers[0]);

	tmesa->draw_rb = trident_render_target(rb) ? rb : NULL;
	tmesa->depth_rb = _mesa_is_winsys_fbo(fb) ?
		((struct trident_framebuffer *)fb)->depth_rb : NULL;
	FALLBACK(tmesa, TRIDENT_FALLBACK_DRAW_BUFFER, !tmesa->draw_rb);

	tmesa->dirty |= TRIDENT_UPLOAD_ALL;
	tridentCalcViewport(ctx);
}

/* The engine clips to the render target only */
static void tridentUpdateClipping(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	const struct gl_framebuffer *fb = ctx->DrawBuffer;
	const struct gl_viewport_attrib *vp = &ctx->ViewportArray[0];
	GLboolean clip;

	clip = (ctx->Scissor.EnableFlags & 1) &&
	       (fb->_Xmin > 0 || fb->_Ymin > 0 ||
		fb->_Xmax < (GLint)fb->Width || fb->_Ymax < (GLint)fb->Height);
	clip |= vp->X < 0 || vp->Y < 0 || vp->X + vp->Width > fb->Width ||
		vp->Y + vp->Height > fb->Height;
	FALLBACK(tmesa, TRIDENT_FALLBACK_CLIP, clip);
}

static GLuint trident_zfunc(GLenum func)
{
	switch (func) {
	case GL_NEVER:
		return TRIDENT_ZCMP_NEVER;
	case GL_LESS:
		return TRIDENT_ZCMP_LESS;
	case GL_EQUAL:
		return TRIDENT_ZCMP_EQUAL;
	case GL_LEQUAL:
		return TRIDENT_ZCMP_LEQUAL;
	case GL_GREATER:
		return TRIDENT_ZCMP_GREATER;
	case GL_NOTEQUAL:
		return TRIDENT_ZCMP_NOTEQUAL;
	case GL_GEQUAL:
		return TRIDENT_ZCMP_GEQUAL;
	default:
		return TRIDENT_ZCMP_ALWAYS;
	}
}

/* In the flipped window space a GL counter-clockwise triangle has negative
 * area (see AREA_IS_CCW in trident_tris.c)
 */
static void trident_update_cull(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	GLboolean cull_front = GL_FALSE, cull_back = GL_FALSE, front_is_neg;

	tmesa->cull_neg_area = tmesa->cull_pos_area = GL_FALSE;
	if (!ctx->Polygon.CullFlag)
		return;

	switch (ctx->Polygon.CullFaceMode) {
	case GL_FRONT:
		cull_front = GL_TRUE;
		break;
	case GL_BACK:
		cull_back = GL_TRUE;
		break;
	case GL_FRONT_AND_BACK:
		tmesa->cull_neg_area = tmesa->cull_pos_area = GL_TRUE;
		return;
	}
	front_is_neg = ctx->Polygon.FrontFace == GL_CCW;
	tmesa->cull_neg_area = front_is_neg ? cull_front : cull_back;
	tmesa->cull_pos_area = front_is_neg ? cull_back : cull_front;
}

/* Depth pitch the kernel accepts: 16 bit, colour pixel pitch, 8 byte rows */
static GLboolean trident_depth_ok(const tridentContextPtr tmesa)
{
	const struct trident_renderbuffer *drb = tmesa->depth_rb;
	const struct trident_renderbuffer *rb = tmesa->draw_rb;

	return drb && drb->bo && rb && !(drb->pitch % 8) &&
	       drb->pitch == rb->pitch / rb->cpp * 2;
}

/* Recompute the latched hardware state, called with no triangles pending */
static void tridentUpdateHwState(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	/* without a depth buffer the test passes (GL 1.5 4.1.5) */
	const GLboolean ztest = ctx->Depth.Test &&
				ctx->DrawBuffer->Visual.depthBits > 0;
	GLuint flags = 0, zfunc = TRIDENT_ZCMP_ALWAYS;
	GLboolean depth = GL_FALSE;

	flags |= tridentUpdateTextureState(ctx);

	if (ztest) {
		depth = trident_depth_ok(tmesa);
		zfunc = trident_zfunc(ctx->Depth.Func);
		if (ctx->Depth.Mask)
			flags |= TRIDENT_CTX_ZWRITE;
	}
	FALLBACK(tmesa, TRIDENT_FALLBACK_DEPTH, ztest && !depth);

	FALLBACK(tmesa, TRIDENT_FALLBACK_BLEND, ctx->Color.BlendEnabled);
	FALLBACK(tmesa, TRIDENT_FALLBACK_ALPHA_TEST, ctx->Color.AlphaEnabled);
	FALLBACK(tmesa, TRIDENT_FALLBACK_LOGICOP,
		 ctx->Color.ColorLogicOpEnabled && ctx->Color.LogicOp != GL_COPY);
	FALLBACK(tmesa, TRIDENT_FALLBACK_COLORMASK,
		 GET_COLORMASK(ctx->Color.ColorMask, 0) != 0xf);
	FALLBACK(tmesa, TRIDENT_FALLBACK_FOG, ctx->Fog.Enabled);
	FALLBACK(tmesa, TRIDENT_FALLBACK_STENCIL, _mesa_stencil_is_enabled(ctx));
	FALLBACK(tmesa, TRIDENT_FALLBACK_SPECULAR,
		 _mesa_need_secondary_color(ctx));

	trident_update_cull(ctx);

	if (flags != tmesa->ctx_flags || zfunc != tmesa->zfunc ||
	    depth != tmesa->depth_test || tmesa->tex_bo) {
		tmesa->ctx_flags = flags;
		tmesa->zfunc = zfunc;
		tmesa->depth_test = depth;
		tmesa->dirty |= TRIDENT_UPLOAD_CONTEXT;
	}
}

/* =============================================================
 * Driver hooks
 */

static void tridentRenderMode(struct gl_context *ctx, GLenum mode)
{
	FALLBACK(TRIDENT_CONTEXT(ctx), TRIDENT_FALLBACK_RENDER_MODE,
		 mode != GL_RENDER);
}

/* The front buffer is fetched from the window system on first use */
static void tridentDDDrawBuffer(struct gl_context *ctx)
{
	__DRIcontext *driContext = TRIDENT_CONTEXT(ctx)->driContext;

	if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer) &&
	    driContext->driDrawablePriv)
		trident_update_renderbuffers(driContext,
					     driContext->driDrawablePriv);

	tridentUpdateDrawBuffer(ctx);
}

static void tridentDDReadBuffer(struct gl_context *ctx, GLenum mode)
{
	__DRIcontext *driContext = TRIDENT_CONTEXT(ctx)->driContext;

	if (_mesa_is_front_buffer_reading(ctx->ReadBuffer) &&
	    driContext->driReadablePriv)
		trident_update_renderbuffers(driContext,
					     driContext->driReadablePriv);
}

static void tridentViewport(struct gl_context *ctx)
{
	tridentCalcViewport(ctx);
}

static void tridentDDValidateState(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);

	FLUSH_BATCH(tmesa);

	if (tmesa->NewGLState & _NEW_BUFFERS)
		tridentUpdateDrawBuffer(ctx);

	if (tmesa->NewGLState & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT)) {
		tridentUpdateClipping(ctx);
		tridentCalcViewport(ctx);
	}

	tridentUpdateHwState(ctx);

	if (!tmesa->Fallback)
		tridentChooseRenderState(ctx);

	tmesa->NewGLState = 0;
}

static void tridentDDInvalidateState(struct gl_context *ctx)
{
	GLuint new_state = ctx->NewState;

	if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
		_mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);

	_swrast_InvalidateState(ctx, new_state);
	_swsetup_InvalidateState(ctx, new_state);
	_tnl_InvalidateState(ctx, new_state);
	TRIDENT_CONTEXT(ctx)->NewGLState |= new_state;
}

static void tridentRunPipeline(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);

	tridentPrepareRender(tmesa);

	if (tmesa->NewGLState)
		tridentDDValidateState(ctx);

	_tnl_run_pipeline(ctx);
}

void tridentDDInitState(tridentContextPtr tmesa)
{
	tmesa->zfunc = TRIDENT_ZCMP_ALWAYS;
	tmesa->dirty = TRIDENT_UPLOAD_ALL;
	tmesa->NewGLState = ~0;
	tmesa->cull_neg_area = tmesa->cull_pos_area = GL_FALSE;
}

void tridentDDInitStateFuncs(struct gl_context *ctx)
{
	ctx->Driver.UpdateState = tridentDDInvalidateState;
	ctx->Driver.DrawBuffer = tridentDDDrawBuffer;
	ctx->Driver.ReadBuffer = tridentDDReadBuffer;
	ctx->Driver.DepthRange = tridentViewport;
	ctx->Driver.Viewport = tridentViewport;
	ctx->Driver.RenderMode = tridentRenderMode;

	TNL_CONTEXT(ctx)->Driver.RunPipeline = tridentRunPipeline;
}
