/* 
 *
 * GLX Hardware Device Driver for Sun Creator/Creator3D
 * Copyright (C) 2000 David S. Miller
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * DAVID MILLER, OR ANY OTHER CONTRIBUTORS BE LIABLE FOR ANY CLAIM, 
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR 
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE 
 * OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 *
 *    David S. Miller <davem@redhat.com>
 */

#include "main/mtypes.h"
#include "main/macros.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "swrast/swrast.h"

#include "ffb_dd.h"
#include "ffb_span.h"
#include "ffb_context.h"
#include "ffb_vb.h"
#include "ffb_clear.h"
#include "ffb_state.h"
#include "ffb_tris.h"

#undef CLEAR_TRACE

/*
 * Clear the bound render targets with a rectangle.  The window ID planes
 * keep the fill inside the window, the clip covers the scissor box.  With
 * FFB_CAP_FAST_FILL the kernel turns the fill packet into block or page
 * fills while the window is unobscured.
 */
void ffbDDClear(struct gl_context *ctx, GLbitfield mask)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	const bool fast = fmesa->ffbScreen->caps & FFB_CAP_FAST_FILL;
	unsigned int fbc, ppc, color = 0, depth = 0, stencil = 0;
	bool ywrite;
	unsigned int x1, y1, x2, y2;
	GLbitfield done = 0;
	GLint cx, cy, cw, ch;
	GLubyte c[4];
	GLuint i;

#ifdef CLEAR_TRACE
	fprintf(stderr, "ffbDDClear: mask(%08x) \n", mask);
#endif
	ffbPrepareRender(fmesa);

	if (!_mesa_is_winsys_fbo(fb) ||
	    (fmesa->bad_fragment_attrs & (FFB_BADATTR_SWONLY |
					  FFB_BADATTR_DRAWBUFFER))) {
		_swrast_Clear(ctx, mask);
		return;
	}

	cx = fb->_Xmin;
	cy = fb->_Ymin;
	cw = fb->_Xmax - cx;
	ch = fb->_Ymax - cy;
	if (cw <= 0 || ch <= 0)
		return;

	/* The draw buffers are the bound color views */
	for (i = 0; i < fb->_NumColorDrawBuffers && i < 2; i++) {
		gl_buffer_index idx = fb->_ColorDrawBufferIndexes[i];

		if (fmesa->color_rb[i] && (mask & BITFIELD_BIT(idx))) {
			color |= i ? FFB_FBC_WB_B : FFB_FBC_WB_A;
			done |= BITFIELD_BIT(idx);
		}
	}

	if ((mask & BUFFER_BIT_DEPTH) && fmesa->depth_rb) {
		if (ctx->Depth.Mask)
			depth = FFB_FBC_WB_C;
		done |= BUFFER_BIT_DEPTH;
	}

	/* Elite3D stencil: the Y bits of the depth view, under YPMASK */
	if ((mask & BUFFER_BIT_STENCIL) && fmesa->stencil_rb) {
		if (ctx->Stencil.WriteMask[0] & 0xf)
			stencil = FFB_FBC_WB_C;
		done |= BUFFER_BIT_STENCIL;
	}

	/* Page fills need all of plane C: unused Y bits are cleared along */
	ywrite = stencil || (depth && fast && !fmesa->stencil_rb &&
			     (fmesa->ffbScreen->caps & FFB_CAP_STENCIL));

	if (color || depth || stencil) {
		fbc = (color | depth | stencil | FFB_FBC_RB_A |
		       FFB_FBC_WE_FORCEON | FFB_FBC_WM_COMBINED |
		       FFB_FBC_SB_BOTH | FFB_FBC_XE_OFF |
		       (ywrite ? FFB_FBC_YE_MASK : FFB_FBC_YE_OFF) |
		       (color ? FFB_FBC_RGBE_MASK : FFB_FBC_RGBE_OFF) |
		       (depth ? FFB_FBC_ZE_ON : FFB_FBC_ZE_OFF));
		ppc = (FFB_PPC_ACE_DISABLE | FFB_PPC_DCE_DISABLE |
		       FFB_PPC_ABE_DISABLE | FFB_PPC_VCE_2D |
		       FFB_PPC_APE_DISABLE | FFB_PPC_TBE_OPAQUE |
		       FFB_PPC_XS_WID | FFB_PPC_YS_CONST |
		       FFB_PPC_ZS_CONST | FFB_PPC_CS_CONST);

		for (i = 0; i < 4; i++)
			UNCLAMPED_FLOAT_TO_UBYTE(c[i], ctx->Color.ClearColor.f[i]);

		/* Screen rectangle, top to bottom, inclusive clip */
		x1 = MAX2(fmesa->draw_x + cx, 0);
		y1 = MAX2(fmesa->draw_y + (GLint) fb->Height - cy - ch, 0);
		x2 = fmesa->draw_x + cx + cw;
		y2 = fmesa->draw_y + (GLint) fb->Height - cy;

		if ((GLint) x2 > (GLint) x1 && (GLint) y2 > (GLint) y1) {
			ffbPrimBegin(fmesa, 21);
			if (ywrite) {
				FFB_WRITE(fmesa, STENCIL, FFB_STENCIL_DEFAULT);
				FFB_WRITE(fmesa, STENCILCTL, FFB_STENCILCTL_REPLACE);
				FFB_WRITE(fmesa, CONSTY, stencil ? ctx->Stencil.Clear & 0xf : 0);
				FFB_WRITE(fmesa, YPMASK, stencil ? ctx->Stencil.WriteMask[0] & 0xf : 0xf);
			}
			FFB_WRITE(fmesa, FBC, fbc);
			FFB_WRITE(fmesa, PPC, ppc);
			FFB_WRITE(fmesa, XCLIP, FFB_XCLIP_TEST_ALWAYS);
			FFB_WRITE(fmesa, CMP, (FFB_CMP_MATCH_ALWAYS << 24) |
				  (FFB_CMP_MAGN_ALWAYS << 16) |
				  (FFB_CMP_MATCH_EQ << 8) |
				  FFB_CMP_MAGN_ALWAYS);
			FFB_WRITE(fmesa, ROP, (FFB_ROP_NEW << 16) |
				  (FFB_ROP_NEW << 8) | FFB_ROP_NEW);
			FFB_WRITE(fmesa, PMASK, fmesa->pmask);
			FFB_WRITE(fmesa, ZPMASK, 0x0fffffff);
			FFB_WRITE(fmesa, FG, (c[0] << 0) | (c[1] << 8) |
				  (c[2] << 16));
			FFB_WRITE(fmesa, CONSTZ,
				  Z_FROM_MESA(ctx->Depth.Clear * 4294967295.0));
			FFB_WRITE(fmesa, VCLIPMIN, (y1 << 16) | x1);
			FFB_WRITE(fmesa, VCLIPMAX, ((y2 - 1) << 16) | (x2 - 1));
			if (fast) {
				struct drm_ffb_pkt_fill *fill = (struct drm_ffb_pkt_fill *)
					ffb_cmdbuf_packet(&fmesa->cmdbuf, FFB_PKT_FILL,
							  sizeof(*fill) / 4);

				if (fill) {
					fill->x = x1;
					fill->y = y1;
					fill->width = x2 - x1;
					fill->height = y2 - y1;
				}
			} else {
				FFB_WRITE(fmesa, DRAWOP, FFB_DRAWOP_RECTANGLE);
				FFB_WRITE(fmesa, BY, y1);
				FFB_WRITE(fmesa, BX, x1);
				FFB_WRITE(fmesa, BH, y2 - y1);
				FFB_WRITE(fmesa, BW, x2 - x1);
			}
			ffb_clear_known(fmesa, fb, color, depth,
					stencil && (ctx->Stencil.WriteMask[0] & 0xf) == 0xf,
					cx == 0 && cy == 0 && cw == (GLint) fb->Width &&
					ch == (GLint) fb->Height,
					(c[0] << 0) | (c[1] << 8) | (c[2] << 16),
					(Z_FROM_MESA(ctx->Depth.Clear * 4294967295.0) &
					 0x0fffffff) << 4,
					ctx->Stencil.Clear & 0xf);

			/* Restore the rendering state */
			FFB_MAKE_DIRTY(fmesa, FFB_STATE_FBC | FFB_STATE_PPC |
				       FFB_STATE_XCLIP | FFB_STATE_CMP |
				       FFB_STATE_ROP | FFB_STATE_PMASK |
				       FFB_STATE_ZPMASK | FFB_STATE_CLIP |
				       FFB_STATE_DRAWOP | FFB_STATE_FG |
				       (ywrite ? FFB_STATE_STENCIL |
						 FFB_STATE_YPMASK : 0));
		}

		if (_mesa_is_front_buffer_drawing(fb))
			fmesa->front_buffer_dirty = GL_TRUE;
	}

	mask &= ~done;
	if (mask)
		_swrast_Clear(ctx, mask);
}
