// SPDX-License-Identifier: MIT
/* Copyright 2026 René Rebe <rene@exactco.de> */
#include <string.h>

#include "main/context.h"
#include "main/formats.h"
#include "main/format_pack.h"
#include "main/framebuffer.h"
#include "main/glformats.h"
#include "swrast/swrast.h"
#include "utils.h"

#include "trident_context.h"
#include "trident_dd.h"

/*
 * Accelerate glClear of the colour buffer with the verified 2D solid fill
 * (tr_2d_fill); depth/stencil/accum and any masked/scissored/logic-op clear
 * fall back to swrast (depth has no HW buffer anyway).  The dest pitch/bpp
 * encoding in tr_2d_setup is the one 2D value still tuned on hardware
 * (trident-test validates the same path), so this shares that tune point.
 */
static void tridentClear(struct gl_context *ctx, GLbitfield mask)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	struct trident_renderbuffer *rb = tmesa->draw_rb;
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	GLbitfield color = mask & (BUFFER_BIT_FRONT_LEFT | BUFFER_BIT_BACK_LEFT);

	if (color && rb && rb->bo && rb->cpp &&
	    !ctx->Color.ColorLogicOpEnabled &&
	    !(ctx->Scissor.EnableFlags & 1) &&
	    GET_COLORMASK(ctx->Color.ColorMask, 0) == 0xf) {
		uint32_t buf[16 * 2], packed = 0;
		struct tr_cmd tc;
		int bpp_sel = (rb->cpp == 4) ? 2 : 1;

		_mesa_pack_float_rgba_row(rb->base.Base.Format, 1,
			(const GLfloat (*)[4])ctx->Color.ClearColor.f, &packed);
		tr_begin(&tc, buf, 16);
		tr_2d_setup(&tc, (uint32_t)rb->bo->gpu_addr,
			    rb->pitch / rb->cpp, bpp_sel);
		tr_2d_fill(&tc, packed, 0, 0, fb->Width, fb->Height,
			   TGE_ROP_PATCOPY);
		trident_cmdbuf_add_bo(&tmesa->cmdbuf, rb->bo);
		trident_cmdbuf_append(&tmesa->cmdbuf, &tc);
		mask &= ~color;
	}
	if (mask)
		_swrast_Clear(ctx, mask);
}

const char *tridentGetRendererString(void)
{
	static char buffer[128];

	driGetRendererString(buffer, "Trident 3DImage 9750/9850", 0);
	strcat(buffer, " DRI2");
	return buffer;
}

static const GLubyte *tridentDDGetString(struct gl_context *ctx, GLenum name)
{
	switch (name) {
	case GL_VENDOR:
		return (const GLubyte *)"René Rebe";
	case GL_RENDERER:
		return (const GLubyte *)tridentGetRendererString();
	default:
		return NULL;
	}
}

void tridentInitDriverFuncs(struct dd_function_table *functions)
{
	functions->GetString = tridentDDGetString;
	functions->Clear = tridentClear;
}
