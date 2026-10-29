// SPDX-License-Identifier: MIT
/*
 * GL state -> Trident GE state for the classic DRI driver.
 * Copyright 2026 René Rebe <rene@exactco.de>  (modeled on i810/mach64)
 *
 * The 3DImage 9750/9850 has no hardware depth buffer, and no verified hardware
 * blend/stencil/logic-op path, so those GL states drop to swrast (documented
 * limits, correct output).  Accelerated triangles need depth/blend/stencil off.
 */
#include "main/glheader.h"
#include "main/context.h"
#include "main/macros.h"
#include "main/mtypes.h"
#include "main/colormac.h"
#include "main/state.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "main/viewport.h"
#include "math/m_matrix.h"

#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"

#include "trident_context.h"
#include "trident_state.h"
#include "trident_tris.h"
#include "trident_vb.h"

/* GE expects top-left origin screen coords; refine on hardware if needed */
#define TRIDENT_SUBPIXEL_X 0.0f
#define TRIDENT_SUBPIXEL_Y 0.0f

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
	m[MAT_TX] = translate[0] + TRIDENT_SUBPIXEL_X;
	if (_mesa_is_winsys_fbo(ctx->DrawBuffer)) {
		m[MAT_SY] = -scale[1];
		m[MAT_TY] = -translate[1] + ctx->DrawBuffer->Height +
			    TRIDENT_SUBPIXEL_Y;
	} else {
		m[MAT_SY] = scale[1];
		m[MAT_TY] = translate[1] + TRIDENT_SUBPIXEL_Y;
	}
	m[MAT_SZ] = scale[2];		/* z in [0,1]; depth is software */
	m[MAT_TZ] = translate[2];
}

static void tridentViewport(struct gl_context *ctx)
{
	tridentCalcViewport(ctx);
}

void tridentUpdateDrawBuffer(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	struct gl_renderbuffer *rb = NULL;

	if (ctx->DrawBuffer->_NumColorDrawBuffers == 1)
		rb = ctx->DrawBuffer->_ColorDrawBuffers[0];

	FALLBACK(tmesa, TRIDENT_FALLBACK_DRAW_BUFFER,
		 ctx->DrawBuffer->_NumColorDrawBuffers != 1);

	if (rb && rb->ClassID) {	/* one of ours */
		tmesa->draw_rb = trident_renderbuffer(rb);
		tmesa->draw_offset = tmesa->draw_rb->bo ?
			(uint32_t)tmesa->draw_rb->bo->gpu_addr : 0;
	} else {
		tmesa->draw_rb = NULL;
	}
	tmesa->new_state |= TRIDENT_NEW_CONTEXT;
	tridentCalcViewport(ctx);
}

void tridentEmitRenderTarget(tridentContextPtr tmesa)
{
	uint32_t buf[8 * 2];
	struct tr_cmd tc;
	int bpp_sel;

	if (!tmesa->draw_rb || !tmesa->draw_rb->bo)
		return;

	bpp_sel = (tmesa->draw_rb->cpp == 4) ? 2 : 1;	/* 16bpp=1, 32bpp=2 */
	tr_begin(&tc, buf, 8);
	tr_3d_target(&tc, (uint32_t)tmesa->draw_rb->bo->gpu_addr, bpp_sel);
	trident_cmdbuf_add_bo(&tmesa->cmdbuf, tmesa->draw_rb->bo);
	trident_cmdbuf_append(&tmesa->cmdbuf, &tc);
}

static void trident_update_cull(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	GLboolean cull_front = GL_FALSE, cull_back = GL_FALSE, front_is_pos;

	tmesa->cull_neg_area = tmesa->cull_pos_area = GL_FALSE;
	if (!ctx->Polygon.CullFlag)
		return;

	switch (ctx->Polygon.CullFaceMode) {
	case GL_FRONT: cull_front = GL_TRUE; break;
	case GL_BACK: cull_back = GL_TRUE; break;
	case GL_FRONT_AND_BACK:
		tmesa->cull_neg_area = tmesa->cull_pos_area = GL_TRUE;
		return;
	}
	/* AREA_IS_CCW(a) is (a > 0) in window space (see trident_tris.c) */
	front_is_pos = (ctx->Polygon.FrontFace == GL_CCW);
	tmesa->cull_pos_area = front_is_pos ? cull_front : cull_back;
	tmesa->cull_neg_area = front_is_pos ? cull_back : cull_front;
}

void tridentDDUpdateHWState(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);

	/* hardware limits -> swrast where needed (documented, not silent) */
	/* HW texture (0x2340 block) is a later milestone; texture -> swrast */
	FALLBACK(tmesa, TRIDENT_FALLBACK_TEXTURE,
		 ctx->Texture._EnabledCoordUnits != 0);
	FALLBACK(tmesa, TRIDENT_FALLBACK_DEPTH, ctx->Depth.Test);
	FALLBACK(tmesa, TRIDENT_FALLBACK_BLEND, ctx->Color.BlendEnabled & 0x1);
	FALLBACK(tmesa, TRIDENT_FALLBACK_STENCIL, ctx->Stencil.Enabled);
	FALLBACK(tmesa, TRIDENT_FALLBACK_LOGICOP,
		 ctx->Color.ColorLogicOpEnabled &&
		 ctx->Color.LogicOp != GL_COPY);
	FALLBACK(tmesa, TRIDENT_FALLBACK_RENDER_MODE,
		 ctx->RenderMode != GL_RENDER);

	trident_update_cull(ctx);
	tmesa->new_state = 0;
}

static void tridentInvalidateState(struct gl_context *ctx)
{
	GLuint new_state = ctx->NewState;

	if (new_state & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
		_mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);

	_swrast_InvalidateState(ctx, new_state);
	_swsetup_InvalidateState(ctx, new_state);
	_tnl_InvalidateState(ctx, new_state);

	TRIDENT_CONTEXT(ctx)->NewGLState |= new_state;
	TRIDENT_CONTEXT(ctx)->new_state |= TRIDENT_NEW_STATE;
}

void tridentDDInitState(tridentContextPtr tmesa)
{
	tmesa->new_state = TRIDENT_NEW_ALL;
	tmesa->NewGLState = ~0;
	tmesa->cull_neg_area = tmesa->cull_pos_area = GL_FALSE;
	tmesa->draw_rb = NULL;
	tmesa->depth_rb = NULL;
	memset(&tmesa->hw, 0, sizeof(tmesa->hw));
}

void tridentDDInitStateFuncs(struct gl_context *ctx)
{
	ctx->Driver.UpdateState = tridentInvalidateState;
	ctx->Driver.Viewport = tridentViewport;
	ctx->Driver.DepthRange = tridentViewport;
}
