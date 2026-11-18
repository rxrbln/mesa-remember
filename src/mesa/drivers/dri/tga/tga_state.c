// SPDX-License-Identifier: MIT
/*
 * GL state of the DEC TGA / TGA2 classic DRI driver.
 * Copyright 2026 René Rebe <rene@exactco.de>  (after the trident driver)
 *
 * The engine has colour interpolation, Z test (on boards with Z planes),
 * stencil, logic op and plane mask; texture, blend, alpha test and fog
 * have no registers and run in swrast (docs/tga/3D-NOTES.md section 3).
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

#include "tga_context.h"

/* Window transform with the y flip of window system buffers and z in depth
 * buffer units, the scale swrast uses too */
void tgaCalcViewport(struct gl_context *ctx)
{
	tgaContextPtr tmesa = TGA_CONTEXT(ctx);
	GLfloat *m = tmesa->ViewportMatrix;
	const GLfloat depth_max = ctx->DrawBuffer->_DepthMaxF;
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
	m[MAT_SZ] = scale[2] * depth_max;
	m[MAT_TZ] = translate[2] * depth_max;
}

static GLboolean tga_render_target(const tgaContextPtr tmesa,
				   const struct tga_renderbuffer *rb)
{
	return rb && rb->bo && rb->cpp == tmesa->screen->cpp && !(rb->pitch % 4) &&
	       rb->base.Base.Width <= TGA_MAX_COORD &&
	       rb->base.Base.Height <= TGA_MAX_COORD;
}

void tgaUpdateDrawBuffer(struct gl_context *ctx)
{
	tgaContextPtr tmesa = TGA_CONTEXT(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	struct tga_renderbuffer *rb = NULL;

	if (_mesa_is_winsys_fbo(fb) && fb->_NumColorDrawBuffers == 1 &&
	    fb->_ColorDrawBuffers[0])
		rb = tga_renderbuffer(fb->_ColorDrawBuffers[0]);

	tmesa->draw_rb = tga_render_target(tmesa, rb) ? rb : NULL;
	tmesa->depth_rb = _mesa_is_winsys_fbo(fb) ?
		((struct tga_framebuffer *)fb)->depth_rb : NULL;
	FALLBACK(tmesa, TGA_FALLBACK_DRAW_BUFFER, !tmesa->draw_rb);

	tmesa->dirty |= TGA_UPLOAD_STATE;
	tgaCalcViewport(ctx);
}

/* Scissor and target bounds in buffer rows from the top, x1/y1 exclusive;
 * the CPU clips every span against them */
static void tgaUpdateClipping(struct gl_context *ctx)
{
	tgaContextPtr tmesa = TGA_CONTEXT(ctx);
	const struct gl_framebuffer *fb = ctx->DrawBuffer;
	GLint w = fb->Width, h = fb->Height;

	if (tmesa->draw_rb) {
		w = MIN2(w, (GLint)tmesa->draw_rb->base.Base.Width);
		h = MIN2(h, (GLint)tmesa->draw_rb->base.Base.Height);
	}
	tmesa->clip_x0 = MAX2(fb->_Xmin, 0);
	tmesa->clip_x1 = MIN2(fb->_Xmax, w);
	tmesa->clip_y0 = MAX2((GLint)fb->Height - fb->_Ymax, 0);
	tmesa->clip_y1 = MIN2((GLint)fb->Height - fb->_Ymin, h);
}

static void tga_update_cull(struct gl_context *ctx)
{
	tgaContextPtr tmesa = TGA_CONTEXT(ctx);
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
	/* window y points down: counter-clockwise has a negative area */
	front_is_neg = ctx->Polygon.FrontFace == GL_CCW;
	tmesa->cull_neg_area = front_is_neg ? cull_front : cull_back;
	tmesa->cull_pos_area = front_is_neg ? cull_back : cull_front;
}

/* GL NEVER .. ALWAYS -> 2..7, 0, 1 (GL server tables 0x10134730/0x101347c8) */
static GLuint tga_func(GLenum func)
{
	return (func - GL_NEVER + 2) & 7;
}

/* KEEP, ZERO, REPLACE, INCR, DECR, INVERT -> 0..5 (glGet tables 0x10001c04..) */
static int tga_stencil_op(GLenum op)
{
	switch (op) {
	case GL_KEEP:		return 0;
	case GL_ZERO:		return 1;
	case GL_REPLACE:	return 2;
	case GL_INCR:		return 3;
	case GL_DECR:		return 4;
	case GL_INVERT:		return 5;
	default:		return -1;
	}
}

/* Stencil mode register (func_1004c0f0): value mask 7:0, write mask 15:8,
 * function 18:16, fail 21:19, Z fail 24:22, Z pass 27:25, Z function 30:28 */
static GLboolean tga_update_stencil(tgaContextPtr tmesa, GLuint zfunc)
{
	struct gl_context *ctx = &tmesa->glCtx;
	const int face = 0;
	int fail, zfail, zpass;

	tmesa->stencil = zfunc << 28;
	tmesa->stencil_ref = 0;
	if (!_mesa_stencil_is_enabled(ctx))
		return GL_TRUE;

	fail = tga_stencil_op(ctx->Stencil.FailFunc[face]);
	zfail = tga_stencil_op(ctx->Stencil.ZFailFunc[face]);
	zpass = tga_stencil_op(ctx->Stencil.ZPassFunc[face]);
	if (fail < 0 || zfail < 0 || zpass < 0 || _mesa_stencil_is_two_sided(ctx))
		return GL_FALSE;

	tmesa->stencil |= (ctx->Stencil.ValueMask[face] & 0xff) |
			  (ctx->Stencil.WriteMask[face] & 0xff) << 8 |
			  tga_func(ctx->Stencil.Function[face]) << 16 |
			  fail << 19 | zfail << 22 | zpass << 25;
	tmesa->stencil_ref = _mesa_get_stencil_ref(ctx, face) &
			     ctx->Stencil.ValueMask[face] & 0xff;
	return GL_TRUE;
}

void tgaUpdateHwState(struct gl_context *ctx)
{
	tgaContextPtr tmesa = TGA_CONTEXT(ctx);
	const GLboolean zplanes = tmesa->screen->board == TGA_BOARD_24PLUSZ;
	const GLboolean have_z = tmesa->depth_rb && tmesa->depth_rb->bo &&
				 ctx->DrawBuffer->Visual.depthBits;
	const GLboolean stencil = _mesa_stencil_is_enabled(ctx) &&
				  ctx->DrawBuffer->Visual.stencilBits;
	const GLuint mask = GET_COLORMASK(ctx->Color.ColorMask, 0);
	GLboolean blend;
	GLuint mode, zfunc = 1;

	blend = (ctx->Color.BlendEnabled & 1) &&
		!(ctx->Color.Blend[0].EquationRGB == GL_FUNC_ADD &&
		  ctx->Color.Blend[0].SrcRGB == GL_ONE &&
		  ctx->Color.Blend[0].DstRGB == GL_ZERO);
	FALLBACK(tmesa, TGA_FALLBACK_TEXTURE,
		 ctx->Texture._MaxEnabledTexImageUnit != -1);
	FALLBACK(tmesa, TGA_FALLBACK_BLEND, blend);
	FALLBACK(tmesa, TGA_FALLBACK_ALPHA_TEST,
		 ctx->Color.AlphaEnabled && ctx->Color.AlphaFunc != GL_ALWAYS);
	FALLBACK(tmesa, TGA_FALLBACK_FOG, ctx->Fog.Enabled);
	FALLBACK(tmesa, TGA_FALLBACK_SPECULAR, _mesa_need_secondary_color(ctx));
	FALLBACK(tmesa, TGA_FALLBACK_STIPPLE, ctx->Polygon.StippleFlag);
	FALLBACK(tmesa, TGA_FALLBACK_SMOOTH, ctx->Polygon.SmoothFlag);

	tmesa->depth_test = ctx->Depth.Test && have_z;
	tmesa->depth_write = ctx->Depth.Mask;
	tmesa->zfunc = ctx->Depth.Func;
	tmesa->hw_z = zplanes && (tmesa->depth_test || stencil);
	/* no Z write mask register is known: the engine writes every passing
	 * Z, so a Z mode without Z writes or without the depth test is left
	 * to swrast */
	FALLBACK(tmesa, TGA_FALLBACK_DEPTH_MASK, tmesa->hw_z &&
		 (!ctx->Depth.Mask || !tmesa->depth_test));
	if (tmesa->hw_z)
		zfunc = tga_func(ctx->Depth.Func);
	FALLBACK(tmesa, TGA_FALLBACK_STENCIL, stencil &&
		 (!zplanes || !tga_update_stencil(tmesa, zfunc)));
	if (!stencil)
		tga_update_stencil(tmesa, zfunc);

	/* transparent line mode on the vendor's WIN32 base, 24-bit pixels */
	mode = TGA_MODE_WIN32 | TGA_MODE_LINE_TRANSPARENT;
	if (tmesa->hw_z)
		mode |= TGA_MODE_Z;
	tmesa->mode = mode;
	tmesa->flat = ctx->Light.ShadeModel == GL_FLAT;
	tmesa->rop = ctx->Color.ColorLogicOpEnabled ?
		     ctx->Color.LogicOp - GL_CLEAR : 3;
	/* 3/3/2 at 8 bpp: R 7:5, G 4:2, B 1:0 in every byte */
	tmesa->dither = tmesa->screen->cpp == 1;
	if (tmesa->dither)
		tmesa->planemask = (((mask & 1) ? 0xe0 : 0) | ((mask & 2) ? 0x1c : 0) |
				    ((mask & 4) ? 0x03 : 0)) * 0x01010101;
	else
		tmesa->planemask = ((mask & 1) ? 0xff0000 : 0) |
				   ((mask & 2) ? 0x00ff00 : 0) |
				   ((mask & 4) ? 0x0000ff : 0);

	tga_update_cull(ctx);
	tmesa->dirty |= TGA_UPLOAD_STATE;
}

static void tgaRenderMode(struct gl_context *ctx, GLenum mode)
{
	FALLBACK(TGA_CONTEXT(ctx), TGA_FALLBACK_RENDER_MODE, mode != GL_RENDER);
}

static void tgaDDDrawBuffer(struct gl_context *ctx)
{
	__DRIcontext *driContext = TGA_CONTEXT(ctx)->driContext;

	if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer) &&
	    driContext->driDrawablePriv)
		tga_update_renderbuffers(driContext, driContext->driDrawablePriv);
	tgaFlushCmdBuf(TGA_CONTEXT(ctx));
	tgaUpdateDrawBuffer(ctx);
}

static void tgaDDReadBuffer(struct gl_context *ctx, GLenum mode)
{
	__DRIcontext *driContext = TGA_CONTEXT(ctx)->driContext;

	if (_mesa_is_front_buffer_reading(ctx->ReadBuffer) &&
	    driContext->driReadablePriv)
		tga_update_renderbuffers(driContext, driContext->driReadablePriv);
}

static void tgaViewport(struct gl_context *ctx)
{
	tgaCalcViewport(ctx);
}

static void tgaDDValidateState(struct gl_context *ctx)
{
	tgaContextPtr tmesa = TGA_CONTEXT(ctx);

	if (tmesa->NewGLState & _NEW_BUFFERS)
		tgaUpdateDrawBuffer(ctx);
	if (tmesa->NewGLState & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT)) {
		tgaUpdateClipping(ctx);
		tgaCalcViewport(ctx);
	}

	tgaUpdateHwState(ctx);

	if (!tmesa->Fallback)
		tgaChooseRenderState(ctx);

	tmesa->NewGLState = 0;
}

static void tgaDDInvalidateState(struct gl_context *ctx)
{
	GLuint new_state = ctx->NewState;

	if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
		_mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);

	_swrast_InvalidateState(ctx, new_state);
	_swsetup_InvalidateState(ctx, new_state);
	_tnl_InvalidateState(ctx, new_state);
	TGA_CONTEXT(ctx)->NewGLState |= new_state;
}

static void tgaRunPipeline(struct gl_context *ctx)
{
	tgaContextPtr tmesa = TGA_CONTEXT(ctx);

	tgaPrepareRender(tmesa);

	if (tmesa->NewGLState)
		tgaDDValidateState(ctx);

	_tnl_run_pipeline(ctx);
}

void tgaDDInitState(tgaContextPtr tmesa)
{
	tmesa->rop = 3;
	tmesa->planemask = 0xffffff;
	tmesa->stencil = 1 << 28;
	tmesa->mode = TGA_MODE_WIN32 | TGA_MODE_LINE_TRANSPARENT;
	tmesa->state_mode = ~0u;
	tmesa->dirty = TGA_UPLOAD_STATE;
	tmesa->NewGLState = ~0;
}

void tgaDDInitStateFuncs(struct gl_context *ctx)
{
	ctx->Driver.UpdateState = tgaDDInvalidateState;
	ctx->Driver.DrawBuffer = tgaDDDrawBuffer;
	ctx->Driver.ReadBuffer = tgaDDReadBuffer;
	ctx->Driver.DepthRange = tgaViewport;
	ctx->Driver.Viewport = tgaViewport;
	ctx->Driver.RenderMode = tgaRenderMode;

	TNL_CONTEXT(ctx)->Driver.RunPipeline = tgaRunPipeline;
}
