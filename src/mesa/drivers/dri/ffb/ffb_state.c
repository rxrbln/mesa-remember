/*
 *
 * GLX Hardware Device Driver for Sun Creator/Creator3D
 * Copyright (C) 2000, 2001 David S. Miller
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
#include "main/enums.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/state.h"
#include "main/viewport.h"
#include "main/stencil.h"

#include "vbo/vbo.h"
#include "tnl/tnl.h"
#include "tnl/t_pipeline.h"
#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"

#include "ffb_dd.h"
#include "ffb_span.h"
#include "ffb_context.h"
#include "ffb_tris.h"
#include "ffb_afb.h"
#include "ffb_fog.h"
#include "ffb_state.h"

#undef STATE_TRACE

static unsigned int ffbComputeAlphaFunc(struct gl_context *ctx)
{
	unsigned int xclip;
	GLubyte alphaRef;

#ifdef STATE_TRACE
	fprintf(stderr, "ffbDDAlphaFunc: func(%s) ref(%02x)\n",
		_mesa_enum_to_string(ctx->Color.AlphaFunc),
		ctx->Color.AlphaRef & 0xff);
#endif

	switch (ctx->Color.AlphaFunc) {
	case GL_NEVER: xclip = FFB_XCLIP_TEST_NEVER; break;
	case GL_LESS: xclip = FFB_XCLIP_TEST_LT; break;
	case GL_EQUAL: xclip = FFB_XCLIP_TEST_EQ; break;
	case GL_LEQUAL: xclip = FFB_XCLIP_TEST_LE; break;
	case GL_GREATER: xclip = FFB_XCLIP_TEST_GT; break;
	case GL_NOTEQUAL: xclip = FFB_XCLIP_TEST_NE; break;
	case GL_GEQUAL: xclip = FFB_XCLIP_TEST_GE; break;
	case GL_ALWAYS: xclip = FFB_XCLIP_TEST_ALWAYS; break;

	default:
		return FFB_XCLIP_TEST_ALWAYS | 0x00;
	}

	CLAMPED_FLOAT_TO_UBYTE(alphaRef, ctx->Color.AlphaRef);
	xclip |= (alphaRef & 0xff);

	return xclip;
}

static void ffbDDAlphaFunc(struct gl_context *ctx, GLenum func, GLfloat ref)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);

	if (ctx->Color.AlphaEnabled) {
		unsigned int xclip = ffbComputeAlphaFunc(ctx);

		if (fmesa->xclip != xclip) {
			fmesa->xclip = xclip;
			FFB_MAKE_DIRTY(fmesa, FFB_STATE_XCLIP);
		}
	}
}

static void ffbDDBlendEquationSeparate(struct gl_context *ctx,
				       GLenum modeRGB, GLenum modeA)
{

#ifdef STATE_TRACE
	fprintf(stderr, "ffbDDBlendEquation: mode(%s)\n",
		_mesa_enum_to_string(modeRGB));
#endif
	FALLBACK( ctx, FFB_BADATTR_BLENDEQN,
		  (modeRGB != GL_FUNC_ADD || modeA != GL_FUNC_ADD));
}

/* Elite3D constant alpha blending takes the alpha from FG */
static void ffbDDBlendColor(struct gl_context *ctx, const GLfloat color[4])
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	GLubyte a;

	UNCLAMPED_FLOAT_TO_UBYTE(a, color[3]);
	if (fmesa->fg != (unsigned int) a << 24) {
		fmesa->fg = (unsigned int) a << 24;
		FFB_MAKE_DIRTY(fmesa, FFB_STATE_FG);
	}
}

static void ffbDDBlendFuncSeparate(struct gl_context *ctx, GLenum sfactorRGB,
				   GLenum dfactorRGB, GLenum sfactorA,
				   GLenum dfactorA)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	const GLboolean enabled = ctx->Color.BlendEnabled & 1;
	const GLboolean afb = FFB_IS_AFB(fmesa->ffbScreen);
	unsigned int blendc = 1 << 4, nconst = 0, nalpha = 0;

	fmesa->blend_const = GL_FALSE;

	/* The Elite3D alpha test runs with the blend unit, ONE/ZERO passes */
	if (!enabled) {
		FALLBACK( ctx, (FFB_BADATTR_BLENDFUNC|FFB_BADATTR_BLENDROP), GL_FALSE );
		blendc |= (1 << 0) | (0 << 2);
		goto out;
	}

#ifdef STATE_TRACE
	fprintf(stderr, "ffbDDBlendFuncSeparate: sRGB(%s) dRGB(%s) sA(%s) dA(%s)\n",
		_mesa_enum_to_string(sfactorRGB),
		_mesa_enum_to_string(dfactorRGB),
		_mesa_enum_to_string(sfactorA),
		_mesa_enum_to_string(dfactorA));
#endif
	switch (ctx->Color.Blend[0].SrcRGB) {
	case GL_ZERO:
		blendc |= (0 << 0);
		break;

	case GL_ONE:
		blendc |= (1 << 0);
		break;

	case GL_ONE_MINUS_SRC_ALPHA:
		blendc |= (2 << 0);
		nalpha++;
		break;

	case GL_SRC_ALPHA:
		blendc |= (3 << 0);
		nalpha++;
		break;

	case GL_ONE_MINUS_CONSTANT_ALPHA:
		blendc |= (2 << 0);
		nconst++;
		break;

	case GL_CONSTANT_ALPHA:
		blendc |= (3 << 0);
		nconst++;
		break;

	default:
		FALLBACK( ctx, FFB_BADATTR_BLENDFUNC, enabled );
		return;
	};

	switch (ctx->Color.Blend[0].DstRGB) {
	case GL_ZERO:
		blendc |= (0 << 2);
		break;

	case GL_ONE:
		blendc |= (1 << 2);
		break;

	case GL_ONE_MINUS_SRC_ALPHA:
		blendc |= (2 << 2);
		nalpha++;
		break;

	case GL_SRC_ALPHA:
		blendc |= (3 << 2);
		nalpha++;
		break;

	case GL_ONE_MINUS_CONSTANT_ALPHA:
		blendc |= (2 << 2);
		nconst++;
		break;

	case GL_CONSTANT_ALPHA:
		blendc |= (3 << 2);
		nconst++;
		break;

	default:
		FALLBACK( ctx, FFB_BADATTR_BLENDFUNC, enabled );
		return;
	};

	/* The X channel carries either the fragment or the constant alpha */
	if (nconst && (!afb || nalpha || ctx->Color.AlphaEnabled)) {
		FALLBACK( ctx, FFB_BADATTR_BLENDFUNC, enabled );
		return;
	}
	fmesa->blend_const = enabled && nconst;

	if (enabled &&
	    ctx->Color.ColorLogicOpEnabled &&
	    ctx->Color._LogicOp != COLOR_LOGICOP_COPY) {
		/* We could avoid this if sfactor is GL_ONE and
		 * dfactor is GL_ZERO.  I do not think that is even
		 * worthwhile to check because if someone is using
		 * blending they use more interesting settings and
		 * also it would add more state tracking to a lot
		 * of the code in this file.
		 */
		FALLBACK(ctx, FFB_BADATTR_BLENDROP, GL_TRUE);
		return;
	}

	FALLBACK( ctx, (FFB_BADATTR_BLENDFUNC|FFB_BADATTR_BLENDROP), GL_FALSE );

out:
	if (blendc != fmesa->blendc) {
		fmesa->blendc = blendc;
		FFB_MAKE_DIRTY(fmesa, FFB_STATE_BLEND);
	}
}

static void ffbDDDepthFunc(struct gl_context *ctx, GLenum func)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	GLuint cmp;

#ifdef STATE_TRACE
	fprintf(stderr, "ffbDDDepthFunc: func(%s)\n",
		_mesa_enum_to_string(func));
#endif

	switch (func) {
	case GL_NEVER:
		cmp = FFB_CMP_MAGN_NEVER;
		break;
	case GL_ALWAYS:
		cmp = FFB_CMP_MAGN_ALWAYS;
		break;
	case GL_LESS:
		cmp = FFB_CMP_MAGN_LT;
		break;
	case GL_LEQUAL:
		cmp = FFB_CMP_MAGN_LE;
		break;
	case GL_EQUAL:
		cmp = FFB_CMP_MAGN_EQ;
		break;
	case GL_GREATER:
		cmp = FFB_CMP_MAGN_GT;
		break;
	case GL_GEQUAL:
		cmp = FFB_CMP_MAGN_GE;
		break;
	case GL_NOTEQUAL:
		cmp = FFB_CMP_MAGN_NE;
		break;
	default:
		return;
	};

	if (! ctx->Depth.Test || !fmesa->depth_rb)
		cmp = FFB_CMP_MAGN_ALWAYS;

	cmp <<= 16;
	cmp = (fmesa->cmp & ~(0xff<<16)) | cmp;
	if (cmp != fmesa->cmp) {
		fmesa->cmp = cmp;
		FFB_MAKE_DIRTY(fmesa, FFB_STATE_CMP);
	}
}

static unsigned int ffbStencilOp(GLenum op)
{
	switch (op) {
	case GL_ZERO: return FFB_STENCIL_OP_ZERO;
	case GL_KEEP: return FFB_STENCIL_OP_KEEP;
	case GL_INVERT: return FFB_STENCIL_OP_INVERT;
	case GL_REPLACE: return FFB_STENCIL_OP_REPLACE;
	case GL_INCR: return FFB_STENCIL_OP_INCR;
	case GL_DECR: return FFB_STENCIL_OP_DECR;
	default: return ~0u;	/* the wrap ops */
	}
}

static unsigned int ffbStencilFunc(GLenum func)
{
	switch (func) {
	case GL_NEVER: return FFB_XCLIP_TEST_NEVER;
	case GL_LESS: return FFB_XCLIP_TEST_LT;
	case GL_EQUAL: return FFB_XCLIP_TEST_EQ;
	case GL_LEQUAL: return FFB_XCLIP_TEST_LE;
	case GL_GREATER: return FFB_XCLIP_TEST_GT;
	case GL_NOTEQUAL: return FFB_XCLIP_TEST_NE;
	case GL_GEQUAL: return FFB_XCLIP_TEST_GE;
	default: return FFB_XCLIP_TEST_ALWAYS;
	}
}

static GLboolean ffbStencilEnabled(struct gl_context *ctx)
{
	return ctx->Stencil.Enabled && ctx->DrawBuffer &&
	       ctx->DrawBuffer->Visual.stencilBits > 0;
}

/*
 * Elite3D hardware stencil in the Y bits of the depth view.  Differing back
 * face state and the wrap ops are left to software.
 */
static void ffbUpdateStencil(struct gl_context *ctx)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	const GLboolean on = ffbStencilEnabled(ctx);
	unsigned int ctl = FFB_STENCILCTL_OFF, stencil = FFB_STENCIL_DEFAULT;
	unsigned int consty = 0, ypmask = 0xf, cmp, fail, zfail, zpass;
	GLboolean sw = GL_FALSE;

	if (on) {
		fail = ffbStencilOp(ctx->Stencil.FailFunc[0]);
		zfail = ffbStencilOp(ctx->Stencil.ZFailFunc[0]);
		zpass = ffbStencilOp(ctx->Stencil.ZPassFunc[0]);
		sw = !fmesa->stencil_rb || _mesa_stencil_is_two_sided(ctx) ||
		     fail == ~0u || zfail == ~0u || zpass == ~0u;
		if (!sw) {
			ctl = (fail << 28) | (zfail << 24) | (zpass << 20) |
			      ffbStencilFunc(ctx->Stencil.Function[0]);
			stencil |= (ctx->Stencil.ValueMask[0] & 0xf) << 20;
			consty = ctx->Stencil.Ref[0] & 0xf;
			ypmask = ctx->Stencil.WriteMask[0] & 0xf;
		}
	}
	FALLBACK(ctx, FFB_BADATTR_STENCIL, sw);

	cmp = (fmesa->cmp & ~FFB_CMP_MATCHC_MASK) |
	      ((on && !sw ? FFB_CMP_MATCH_EQ : FFB_CMP_MATCH_ALWAYS) << 24);
	if (cmp != fmesa->cmp) {
		fmesa->cmp = cmp;
		FFB_MAKE_DIRTY(fmesa, FFB_STATE_CMP);
	}
	if (ypmask != fmesa->ypmask) {
		fmesa->ypmask = ypmask;
		FFB_MAKE_DIRTY(fmesa, FFB_STATE_YPMASK);
	}
	if (fmesa->stencil_rb && (ctl != fmesa->stencilctl ||
				  stencil != fmesa->stencil ||
				  consty != fmesa->consty)) {
		fmesa->stencilctl = ctl;
		fmesa->stencil = stencil;
		fmesa->consty = consty;
		FFB_MAKE_DIRTY(fmesa, FFB_STATE_STENCIL);
	}
}

/* Plane C writes need the bound depth view: Z with test and mask enabled,
 * Y with the hardware stencil test
 */
static void ffbUpdateDepthWrites(struct gl_context *ctx)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	GLuint fbc = fmesa->fbc & ~(FFB_FBC_ZE_MASK | FFB_FBC_YE_MASK |
				    FFB_FBC_WB_C);
	const GLboolean ys = fmesa->stencil_rb && ffbStencilEnabled(ctx) &&
			     !(fmesa->bad_fragment_attrs & FFB_BADATTR_STENCIL);

	/* the depth test reads plane C also without depth writes (Sun) */
	if (fmesa->depth_rb && ctx->Depth.Test)
		fbc |= FFB_FBC_WB_C;
	if (fmesa->depth_rb && ctx->Depth.Test && ctx->Depth.Mask)
		fbc |= FFB_FBC_ZE_ON;
	else
		fbc |= FFB_FBC_ZE_OFF;
	/* Y writes under YPMASK */
	if (ys)
		fbc |= FFB_FBC_WB_C | FFB_FBC_YE_MASK;
	else
		fbc |= FFB_FBC_YE_OFF;

	if (fbc != fmesa->fbc) {
		fmesa->fbc = fbc;
		FFB_MAKE_DIRTY(fmesa, FFB_STATE_FBC);
	}
}

static void ffbDDStencilFuncSeparate(struct gl_context *ctx, GLenum face,
				     GLenum func, GLint ref, GLuint mask)
{
	ffbUpdateStencil(ctx);
	ffbUpdateDepthWrites(ctx);
}

static void ffbDDStencilMaskSeparate(struct gl_context *ctx, GLenum face,
				     GLuint mask)
{
	ffbUpdateStencil(ctx);
	ffbUpdateDepthWrites(ctx);
}

static void ffbDDStencilOpSeparate(struct gl_context *ctx, GLenum face,
				   GLenum fail, GLenum zfail, GLenum zpass)
{
	ffbUpdateStencil(ctx);
	ffbUpdateDepthWrites(ctx);
}

static void ffbDDDepthMask(struct gl_context *ctx, GLboolean flag)
{
#ifdef STATE_TRACE
	fprintf(stderr, "ffbDDDepthMask: flag(%d)\n", flag);
#endif
	ffbUpdateDepthWrites(ctx);
}

static void ffbCalcViewportRegs(struct gl_context *ctx)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	const struct gl_framebuffer *fb = ctx->DrawBuffer;
	GLint xmin, xmax, ymin, ymax;
	GLuint zmin, zmax;
	unsigned int vcmin, vcmax;

	/* Inclusive bounds of the scissored drawable on the screen */
	xmin = fmesa->draw_x + fb->_Xmin;
	xmax = fmesa->draw_x + fb->_Xmax - 1;
	ymin = fmesa->draw_y + (GLint) fb->Height - fb->_Ymax;
	ymax = fmesa->draw_y + (GLint) fb->Height - fb->_Ymin - 1;
	xmin = MAX2(xmin, 0);
	ymin = MAX2(ymin, 0);
	if (xmax < xmin || ymax < ymin) {
		xmin = ymin = 1;
		xmax = ymax = 0;
	}

	zmin = ((GLdouble)ctx->ViewportArray[0].Near * 0x0fffffff);
	zmax = ((GLdouble)ctx->ViewportArray[0].Far  * 0x0fffffff);

	vcmin = ((ymin & 0xffff) << 16) | (xmin & 0xffff);
	vcmax = ((ymax & 0xffff) << 16) | (xmax & 0xffff);
	if (fmesa->vclipmin != vcmin ||
	    fmesa->vclipmax != vcmax ||
	    fmesa->vclipzmin != zmin ||
	    fmesa->vclipzmax != zmax) {
		fmesa->vclipmin = vcmin;
		fmesa->vclipmax = vcmax;
		fmesa->vclipzmin = zmin;
		fmesa->vclipzmax = zmax;
		FFB_MAKE_DIRTY(fmesa, FFB_STATE_CLIP);
	}
}

void ffbCalcViewport(struct gl_context *ctx)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	GLfloat *m = fmesa->hw_viewport;
	float scale[3], translate[3];

	_mesa_get_viewport_xform(ctx, 0, scale, translate);

	/* Screen coordinates, top to bottom, Z in [0, 1] */
	m[MAT_SX] =   scale[0];
	m[MAT_TX] =   translate[0] + fmesa->draw_x + SUBPIXEL_X;
	m[MAT_SY] = - scale[1];
	m[MAT_TY] = - translate[1] + (GLfloat) ctx->DrawBuffer->Height +
		      fmesa->draw_y + SUBPIXEL_Y;
	m[MAT_SZ] =   scale[2];
	m[MAT_TZ] =   translate[2];

	fmesa->depth_scale = ((GLdouble)1.0 / (GLdouble)0x0fffffff);

	ffbCalcViewportRegs(ctx);

	fmesa->setupnewinputs |= VERT_BIT_POS;
	fmesa->afb.dirty |= AFB_DIRTY_VIEWPORT;
}

static void ffbDDViewport(struct gl_context *ctx)
{
	ffbCalcViewport(ctx);
}

static void ffbDDDepthRange(struct gl_context *ctx)
{
	ffbCalcViewport(ctx);
}

static void ffbDDScissor(struct gl_context *ctx)
{
	_mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);
	ffbCalcViewportRegs(ctx);
}

/*
 * Select the render targets.  The FBC write/read buffer fields address the
 * bound views: A the draw buffer, B the front buffer for GL_FRONT_AND_BACK,
 * C the depth buffer.
 */
void ffbUpdateDrawBuffer(struct gl_context *ctx)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	struct ffb_renderbuffer *color[2] = { NULL, NULL }, *depth = NULL;
	struct ffb_renderbuffer *stencil = NULL;
	unsigned int fbc = fmesa->fbc;
	GLboolean fallback = GL_FALSE;

	if (fb && _mesa_is_winsys_fbo(fb) && fb->_NumColorDrawBuffers >= 1 &&
	    fb->_NumColorDrawBuffers <= 2) {
		struct gl_renderbuffer *drb =
			fb->Attachment[BUFFER_DEPTH].Renderbuffer;
		GLuint i;

		/* GL_FRONT_AND_BACK draws to two buffers */
		for (i = 0; i < fb->_NumColorDrawBuffers; i++) {
			struct gl_renderbuffer *rb = fb->_ColorDrawBuffers[i];

			if (rb && ffb_is_ffb_renderbuffer(rb))
				color[i] = ffb_renderbuffer(rb);
			else
				fallback = GL_TRUE;
		}

		if (drb && ffb_is_ffb_renderbuffer(drb))
			depth = ffb_renderbuffer(drb);
		drb = fb->Attachment[BUFFER_STENCIL].Renderbuffer;
		if (depth && drb && ffb_is_ffb_renderbuffer(drb))
			stencil = ffb_renderbuffer(drb);
	}

	if (!color[0] || !color[0]->bo)
		fallback = GL_TRUE;
	if (color[1] && !color[1]->bo)
		fallback = GL_TRUE;
	if (depth && !depth->bo)
		fallback = GL_TRUE;

	if (fallback) {
		color[0] = color[1] = depth = stencil = NULL;
	}

	if (color[0] != fmesa->color_rb[0] || color[1] != fmesa->color_rb[1] ||
	    depth != fmesa->depth_rb)
		fmesa->bind_dirty = GL_TRUE;
	fmesa->color_rb[0] = color[0];
	fmesa->color_rb[1] = color[1];
	fmesa->depth_rb = depth;
	fmesa->stencil_rb = stencil;

	fbc &= ~(FFB_FBC_WB_AB | FFB_FBC_RB_MASK);
	fbc |= FFB_FBC_WB_A | FFB_FBC_RB_A;
	if (color[1])
		fbc |= FFB_FBC_WB_B;
	if (fbc != fmesa->fbc) {
		fmesa->fbc = fbc;
		FFB_MAKE_DIRTY(fmesa, FFB_STATE_FBC);
	}

	ffbUpdateStencil(ctx);
	ffbUpdateDepthWrites(ctx);
	ffbDDDepthFunc(ctx, ctx->Depth.Func);
	ffbCalcViewport(ctx);

	FALLBACK(ctx, FFB_BADATTR_DRAWBUFFER, fallback);
}

/* The front buffer is fetched from the window system on first use */
static void ffbDDDrawBuffer( struct gl_context *ctx )
{
	__DRIcontext *driContext = FFB_CONTEXT(ctx)->driContext;

	if (_mesa_is_front_buffer_drawing(ctx->DrawBuffer) &&
	    driContext->driDrawablePriv)
		ffb_update_renderbuffers( driContext, driContext->driDrawablePriv );

	ffbUpdateDrawBuffer( ctx );
}

static void ffbDDReadBuffer( struct gl_context *ctx, GLenum buffer )
{
	__DRIcontext *driContext = FFB_CONTEXT(ctx)->driContext;

	if (_mesa_is_front_buffer_reading(ctx->ReadBuffer) &&
	    driContext->driReadablePriv)
		ffb_update_renderbuffers( driContext, driContext->driReadablePriv );
}

/* XXX Actually, should I be using FBC controls for this? -DaveM */
static void ffbDDColorMask(struct gl_context *ctx,
			   GLboolean r, GLboolean g,
			   GLboolean b, GLboolean a)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	unsigned int new_pmask = 0x0;

#ifdef STATE_TRACE
	fprintf(stderr, "ffbDDColorMask: r(%d) g(%d) b(%d) a(%d)\n",
		r, g, b, a);
#endif
	if (r)
		new_pmask |= 0x000000ff;
	if (g)
		new_pmask |= 0x0000ff00;
	if (b)
		new_pmask |= 0x00ff0000;
	if (a)
		new_pmask |= 0xff000000;

	if (fmesa->pmask != new_pmask) {
		fmesa->pmask = new_pmask;
		FFB_MAKE_DIRTY(fmesa, FFB_STATE_PMASK);
	}
}

static void ffbUpdateLogicOp(struct gl_context *ctx)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	unsigned int rop = FFB_ROP_NEW;

	if (ctx->Color.ColorLogicOpEnabled) {
		switch (ctx->Color._LogicOp) {
		case COLOR_LOGICOP_CLEAR: rop = FFB_ROP_ZERO; break;
		case COLOR_LOGICOP_SET: rop = FFB_ROP_ONES; break;
		case COLOR_LOGICOP_COPY: rop = FFB_ROP_NEW; break;
		case COLOR_LOGICOP_AND: rop = FFB_ROP_NEW_AND_OLD; break;
		case COLOR_LOGICOP_NAND: rop = FFB_ROP_NNEW_OR_NOLD; break;
		case COLOR_LOGICOP_OR: rop = FFB_ROP_NEW_OR_OLD; break;
		case COLOR_LOGICOP_NOR: rop = FFB_ROP_NNEW_AND_NOLD; break;
		case COLOR_LOGICOP_XOR: rop = FFB_ROP_NEW_XOR_OLD; break;
		case COLOR_LOGICOP_NOOP: rop = FFB_ROP_OLD; break;
		case COLOR_LOGICOP_COPY_INVERTED: rop = FFB_ROP_NNEW; break;
		case COLOR_LOGICOP_INVERT: rop = FFB_ROP_NOLD; break;
		case COLOR_LOGICOP_EQUIV: rop = FFB_ROP_NNEW_XOR_NOLD; break;
		case COLOR_LOGICOP_AND_REVERSE: rop = FFB_ROP_NEW_AND_NOLD; break;
		case COLOR_LOGICOP_AND_INVERTED: rop = FFB_ROP_NNEW_AND_OLD; break;
		case COLOR_LOGICOP_OR_REVERSE: rop = FFB_ROP_NEW_OR_NOLD; break;
		case COLOR_LOGICOP_OR_INVERTED: rop = FFB_ROP_NNEW_OR_OLD; break;
		}
	}

	rop |= fmesa->rop & ~0xff;
	if (rop != fmesa->rop) {
		fmesa->rop = rop;
		FFB_MAKE_DIRTY(fmesa, FFB_STATE_ROP);
	}

	/* Blending is checked against the logic op */
	ffbDDBlendFuncSeparate(ctx, 0, 0, 0, 0);
}

static void ffbDDLogicOp(struct gl_context *ctx, enum gl_logicop_mode op)
{
#ifdef STATE_TRACE
	fprintf(stderr, "ffbDDLogicOp: op(%d)\n", op);
#endif
	ffbUpdateLogicOp(ctx);
}

static void ffbDDFogfv(struct gl_context *ctx, GLenum pname, const GLfloat *param)
{
#ifdef STATE_TRACE
	fprintf(stderr, "ffbDDFogfv: pname(%s)\n", _mesa_enum_to_string(pname));
#endif
}

static void ffbDDLineStipple(struct gl_context *ctx, GLint factor, GLushort pattern)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);

#ifdef STATE_TRACE
	fprintf(stderr, "ffbDDLineStipple: factor(%d) pattern(%04x)\n",
		factor, pattern);
#endif
	if (ctx->Line.StippleFlag) {
		factor = ctx->Line.StippleFactor;
		pattern = ctx->Line.StipplePattern;
		if ((GLuint) factor > 15) {
			fmesa->lpat = FFB_LPAT_BAD;
		} else {
			fmesa->lpat = ((factor << FFB_LPAT_SCALEVAL_SHIFT) |
				       (0 << FFB_LPAT_PATLEN_SHIFT) |
				       ((pattern & 0xffff) << FFB_LPAT_PATTERN_SHIFT));
		}
	} else {
		fmesa->lpat = 0;
	}
}

/* The area pattern is aligned to the screen */
void ffbXformAreaPattern(ffbContextPtr fmesa, const GLubyte *mask)
{
	struct gl_context *ctx = &fmesa->glCtx;
	int i, lines, xoff;

	lines = 0;
	i = (fmesa->draw_y + (int) ctx->DrawBuffer->Height) & (32 - 1);
	xoff = fmesa->draw_x & (32 - 1);
	while (lines++ < 32) {
		GLuint raw =
			(((GLuint)mask[0] << 24) |
			 ((GLuint)mask[1] << 16) |
			 ((GLuint)mask[2] <<  8) |
			 ((GLuint)mask[3] <<  0));

		fmesa->pattern[i] = xoff ? (raw << xoff) | (raw >> (32 - xoff)) : raw;
		i = (i - 1) & (32 - 1);
		mask += 4;
	}

	FFB_MAKE_DIRTY(fmesa, FFB_STATE_APAT);
}

static void ffbDDPolygonStipple(struct gl_context *ctx, const GLubyte *mask)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);

#ifdef STATE_TRACE
	fprintf(stderr, "ffbDDPolygonStipple: state(%d)\n",
		ctx->Polygon.StippleFlag);
#endif
	ffbXformAreaPattern(fmesa, mask);
}

static void ffbDDEnable(struct gl_context *ctx, GLenum cap, GLboolean state)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	unsigned int tmp;

#ifdef STATE_TRACE
	fprintf(stderr, "ffbDDEnable: %s state(%d)\n",
		_mesa_enum_to_string(cap), state);
#endif
	switch (cap) {
	case GL_ALPHA_TEST:
		if (state)
			tmp = ffbComputeAlphaFunc(ctx);
		else
			tmp = FFB_XCLIP_TEST_ALWAYS;

		if (tmp != fmesa->xclip) {
			fmesa->xclip = tmp;
			FFB_MAKE_DIRTY(fmesa, FFB_STATE_XCLIP);
		}
		/* constant alpha blending and the alpha test exclude each other */
		ffbDDBlendFuncSeparate(ctx, 0, 0, 0, 0);
		break;

	case GL_BLEND:
		tmp = (fmesa->ppc & ~FFB_PPC_ABE_MASK);
		if (state) {
			tmp |= FFB_PPC_ABE_ENABLE;
		} else {
			tmp |= FFB_PPC_ABE_DISABLE;
		}
		if (fmesa->ppc != tmp) {
			fmesa->ppc = tmp;
			FFB_MAKE_DIRTY(fmesa, FFB_STATE_PPC);
		}
		ffbDDBlendFuncSeparate(ctx, 0, 0, 0, 0 );
		break;

	case GL_COLOR_LOGIC_OP:
		ffbUpdateLogicOp(ctx);
		break;

	case GL_DEPTH_TEST:
		tmp = (state && fmesa->depth_rb) ? 0x0fffffff : 0x00000000;
		if (tmp != fmesa->magnc) {
			fmesa->magnc = tmp;
			FFB_MAKE_DIRTY(fmesa, FFB_STATE_MAGNC);
		}
		ffbUpdateDepthWrites(ctx);
		ffbDDDepthFunc(ctx, ctx->Depth.Func);
		break;

	case GL_SCISSOR_TEST:
		ffbDDScissor(ctx);
		break;

	case GL_STENCIL_TEST:
		ffbUpdateStencil(ctx);
		ffbUpdateDepthWrites(ctx);
		break;

	case GL_FOG:
		/* Elite3D depth cue, otherwise software */
		FALLBACK( ctx, FFB_BADATTR_FOG, !ffbUpdateFog(ctx) );
		break;

	case GL_LINE_STIPPLE:
		if (! state)
			fmesa->lpat = 0;
		else
			ffbDDLineStipple(ctx,
					 ctx->Line.StippleFactor,
					 ctx->Line.StipplePattern);
		break;

	case GL_POLYGON_STIPPLE:
		/* Do nothing, we interrogate the state during
		 * reduced primitive changes.  Since our caller
		 * will set NEW_POLYGON in the ctx NewState this
		 * will cause the driver rasterization functions
		 * to be reevaluated, which will cause us to force
		 * a reduced primitive change next rendering pass
		 * and it all works out.
		 */
		break;

	default:
		break;
	};
}

/* Bind the render targets for the following register writes */
static void ffbEmitBind(ffbContextPtr fmesa)
{
	struct ffb_cmdbuf *cb = &fmesa->cmdbuf;
	struct drm_ffb_pkt_bind *bind;
	uint32_t idx[3] = { FFB_NO_BO, FFB_NO_BO, FFB_NO_BO };

	if (fmesa->color_rb[0])
		idx[0] = ffb_cmdbuf_add_bo(cb, fmesa->color_rb[0]->bo->handle);
	if (fmesa->color_rb[1])
		idx[1] = ffb_cmdbuf_add_bo(cb, fmesa->color_rb[1]->bo->handle);
	if (fmesa->depth_rb)
		idx[2] = ffb_cmdbuf_add_bo(cb, fmesa->depth_rb->bo->handle);

	bind = (struct drm_ffb_pkt_bind *)
		ffb_cmdbuf_packet(cb, FFB_PKT_BIND, sizeof(*bind) / 4);
	if (!bind)
		return;
	bind->color[0] = idx[0];
	bind->color[1] = idx[1];
	bind->depth = idx[2];
	fmesa->bind_dirty = GL_FALSE;
}

/* Queue the binding and the changed register state */
void ffbSyncHardware(ffbContextPtr fmesa)
{
	unsigned int dirty;
	int i;

	if (fmesa->bind_dirty || !fmesa->cmdbuf.used) {
		ffbEmitBind(fmesa);
		/* The kernel validates the FBC against the binding */
		fmesa->state_dirty |= FFB_STATE_FBC;
	}

	dirty = fmesa->state_dirty;
	if (dirty & FFB_STATE_FBC)
		FFB_WRITE(fmesa, FBC, fmesa->fbc);
	if (dirty & FFB_STATE_PPC)
		FFB_WRITE(fmesa, PPC, fmesa->ppc);
	if (dirty & FFB_STATE_DRAWOP)
		FFB_WRITE(fmesa, DRAWOP, fmesa->drawop);
	if (dirty & FFB_STATE_ROP)
		FFB_WRITE(fmesa, ROP, fmesa->rop);
	if (dirty & FFB_STATE_LPAT)
		FFB_WRITE(fmesa, LPAT, fmesa->lpat);
	if (dirty & FFB_STATE_PMASK)
		FFB_WRITE(fmesa, PMASK, fmesa->pmask);
	if (dirty & FFB_STATE_YPMASK)
		FFB_WRITE(fmesa, YPMASK, fmesa->ypmask);
	if (dirty & FFB_STATE_ZPMASK)
		FFB_WRITE(fmesa, ZPMASK, fmesa->zpmask);
	if (dirty & FFB_STATE_XCLIP)
		FFB_WRITE(fmesa, XCLIP, fmesa->xclip);
	if (dirty & FFB_STATE_CMP)
		FFB_WRITE(fmesa, CMP, fmesa->cmp);
	if (dirty & FFB_STATE_MAGNAB)
		FFB_WRITE(fmesa, MAGNAB, fmesa->magnab);
	if (dirty & FFB_STATE_MATCHC)
		FFB_WRITE(fmesa, MATCHC, fmesa->matchc);
	if (dirty & FFB_STATE_MAGNC)
		FFB_WRITE(fmesa, MAGNC, fmesa->magnc);
	if ((dirty & FFB_STATE_STENCIL) &&
	    (fmesa->ffbScreen->caps & FFB_CAP_STENCIL)) {
		FFB_WRITE(fmesa, STENCIL, fmesa->stencil);
		FFB_WRITE(fmesa, STENCILCTL, fmesa->stencilctl);
		FFB_WRITE(fmesa, CONSTY, fmesa->consty);
	}

	if (dirty & FFB_STATE_DCUE) {
		FFB_WRITE(fmesa, DCSS, fmesa->dcss);
		FFB_WRITE(fmesa, DCSF, fmesa->dcsf);
		FFB_WRITE(fmesa, DCSB, fmesa->dcsb);
		FFB_WRITE(fmesa, DCZF, fmesa->dczf);
		FFB_WRITE(fmesa, DCZB, fmesa->dczb);
		if (FFB_IS_FFB2(fmesa->ffbScreen)) {
			FFB_WRITE(fmesa, DCSS1, fmesa->dcss1);
			FFB_WRITE(fmesa, DCSS2, fmesa->dcss2);
			FFB_WRITE(fmesa, DCSS3, fmesa->dcss3);
			FFB_WRITE(fmesa, DCS2, fmesa->dcs2);
			FFB_WRITE(fmesa, DCS3, fmesa->dcs3);
			FFB_WRITE(fmesa, DCS4, fmesa->dcs4);
			FFB_WRITE(fmesa, DCD2, fmesa->dcd2);
			FFB_WRITE(fmesa, DCD3, fmesa->dcd3);
			FFB_WRITE(fmesa, DCD4, fmesa->dcd4);
		}
	}

	if (dirty & FFB_STATE_FG)
		FFB_WRITE(fmesa, FG, fmesa->fg);

	if (dirty & FFB_STATE_BLEND) {
		FFB_WRITE(fmesa, BLENDC, fmesa->blendc);
		FFB_WRITE(fmesa, BLENDC1, fmesa->blendc1);
		FFB_WRITE(fmesa, BLENDC2, fmesa->blendc2);
	}

	if (dirty & FFB_STATE_CLIP) {
		FFB_WRITE(fmesa, VCLIPMIN, fmesa->vclipmin);
		FFB_WRITE(fmesa, VCLIPMAX, fmesa->vclipmax);
		FFB_WRITE(fmesa, VCLIPZMIN, fmesa->vclipzmin);
		FFB_WRITE(fmesa, VCLIPZMAX, fmesa->vclipzmax);
		for (i = 0; i < 4; i++) {
			ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AUXCLIP(i),
				       fmesa->aux_clips[i].min);
			ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_AUXCLIP(i) + 4,
				       fmesa->aux_clips[i].max);
		}
	}

	if (dirty & FFB_STATE_APAT) {
		for (i = 0; i < 32; i++)
			ffb_cmdbuf_reg(&fmesa->cmdbuf, FFB_REG_PATTERN(i),
				       fmesa->pattern[i]);
	}

	fmesa->state_dirty = 0;
}

static void ffbDDUpdateState(struct gl_context *ctx)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	GLuint newstate = ctx->NewState;

	if (newstate & (_NEW_SCISSOR | _NEW_BUFFERS | _NEW_VIEWPORT))
		_mesa_update_draw_buffer_bounds(ctx, ctx->DrawBuffer);

	_swrast_InvalidateState( ctx, newstate );
	_swsetup_InvalidateState( ctx, newstate );
	_tnl_InvalidateState( ctx, newstate );
	ffbAfbUpdateState( ctx, newstate );

	/* user framebuffers are software, binding one switches the targets */
	if (newstate & _NEW_BUFFERS)
		ffbUpdateDrawBuffer(ctx);
	else if (newstate & (_NEW_SCISSOR | _NEW_VIEWPORT))
		ffbCalcViewportRegs(ctx);

	/* the fog table depends on the projection and the depth range */
	if (newstate & (_NEW_FOG | _NEW_PROJECTION | _NEW_VIEWPORT))
		FALLBACK( ctx, FFB_BADATTR_FOG, !ffbUpdateFog(ctx) );

	/* the texture unit also depends on the geometry engine state */
	if (ctx->Texture._MaxEnabledTexImageUnit != -1 ||
	    (fmesa->bad_fragment_attrs & FFB_BADATTR_TEXTURE))
		FALLBACK( ctx, FFB_BADATTR_TEXTURE,
			  ctx->Texture._MaxEnabledTexImageUnit != -1 &&
			  !ffbAfbTextureOk(ctx));

	/* There is a single color per vertex */
	if (newstate & (_NEW_LIGHT_STATE | _NEW_FOG | _NEW_PROGRAM))
		FALLBACK( ctx, FFB_BADATTR_SPECULAR,
			  _mesa_need_secondary_color(ctx));

#ifdef STATE_TRACE
	fprintf(stderr, "ffbDDUpdateState: newstate(%08x)\n", newstate);
#endif

	fmesa->new_gl_state |= newstate;

	/* Force a reduced primitive change next rendering
	 * pass.
	 */
	fmesa->raster_primitive = GL_POLYGON + 1;
}


void ffbDDInitStateFuncs(struct gl_context *ctx)
{
	ctx->Driver.UpdateState = ffbDDUpdateState;

	ctx->Driver.Enable = ffbDDEnable;
	ctx->Driver.AlphaFunc = ffbDDAlphaFunc;
	ctx->Driver.BlendEquationSeparate = ffbDDBlendEquationSeparate;
	ctx->Driver.BlendFuncSeparate = ffbDDBlendFuncSeparate;
	ctx->Driver.BlendColor = ffbDDBlendColor;
	ctx->Driver.DepthFunc = ffbDDDepthFunc;
	ctx->Driver.DepthMask = ffbDDDepthMask;
	ctx->Driver.StencilFuncSeparate = ffbDDStencilFuncSeparate;
	ctx->Driver.StencilMaskSeparate = ffbDDStencilMaskSeparate;
	ctx->Driver.StencilOpSeparate = ffbDDStencilOpSeparate;
	ctx->Driver.Fogfv = ffbDDFogfv;
	ctx->Driver.LineStipple = ffbDDLineStipple;
	ctx->Driver.PolygonStipple = ffbDDPolygonStipple;
	ctx->Driver.Scissor = ffbDDScissor;
	ctx->Driver.ColorMask = ffbDDColorMask;
	ctx->Driver.LogicOpcode = ffbDDLogicOp;
	ctx->Driver.Viewport = ffbDDViewport;
	ctx->Driver.DepthRange = ffbDDDepthRange;

	ctx->Driver.DrawBuffer = ffbDDDrawBuffer;
	ctx->Driver.ReadBuffer = ffbDDReadBuffer;
}

void ffbDDInitContextHwState(struct gl_context *ctx)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	int i;

	fmesa->bad_fragment_attrs = 0;
	fmesa->state_dirty = FFB_STATE_ALL;
	fmesa->new_gl_state = ~0;
	fmesa->bind_dirty = GL_TRUE;

	/* WB/RB select the bound views, the draw buffer is view A */
	fmesa->fbc = (FFB_FBC_WE_FORCEON | FFB_FBC_WM_COMBINED |
		      FFB_FBC_SB_BOTH | FFB_FBC_ZE_OFF |
		      FFB_FBC_YE_OFF | FFB_FBC_XE_OFF |
		      FFB_FBC_RGBE_MASK | FFB_FBC_WB_A | FFB_FBC_RB_A);

	fmesa->ppc = (FFB_PPC_ACE_DISABLE | FFB_PPC_DCE_DISABLE |
		      FFB_PPC_ABE_DISABLE | FFB_PPC_VCE_3D |
		      FFB_PPC_APE_DISABLE | FFB_PPC_TBE_OPAQUE |
		      FFB_PPC_ZS_CONST | FFB_PPC_YS_CONST |
		      FFB_PPC_XS_WID | FFB_PPC_CS_VAR);

	fmesa->drawop = FFB_DRAWOP_RECTANGLE;

	/* GL_COPY is the default LogicOp. */
	fmesa->rop = (FFB_ROP_NEW << 16) | (FFB_ROP_NEW << 8) | FFB_ROP_NEW;

	/* No line patterning enabled. */
	fmesa->lpat = 0x00000000;

	/* ColorMask, all enabled. */
	fmesa->pmask  = 0xffffffff;
	fmesa->ypmask = 0x0000000f;
	fmesa->zpmask = 0x0fffffff;

	/* AlphaFunc GL_ALWAYS, AlphaRef 0 */
	fmesa->xclip  = FFB_XCLIP_TEST_ALWAYS | 0x00;

	/* The kernel keeps the A/B match against the window ID planes,
	 * the WID clipping of the DRI1 driver.  All other match and
	 * magnitude tests are set to pass.
	 */
	fmesa->cmp = ((FFB_CMP_MATCH_ALWAYS << 24) |	/* MATCH C  */
		      (FFB_CMP_MAGN_ALWAYS  << 16) |	/* MAGN  C  */
		      (FFB_CMP_MATCH_EQ     <<  8) |	/* MATCH AB */
		      (FFB_CMP_MAGN_ALWAYS  <<  0));	/* MAGN  AB */
	fmesa->magnab  = 0x00000000;
	fmesa->matchc  = 0x00000000;
	fmesa->magnc   = 0x00000000;

	fmesa->stencil = FFB_STENCIL_DEFAULT;
	fmesa->stencilctl = FFB_STENCILCTL_OFF;
	fmesa->consty = 0;

	/* Depth cue parameters, all zeros to start. */
	fmesa->dcss  = 0x00000000;
	fmesa->dcsf  = 0x00000000;
	fmesa->dcsb  = 0x00000000;
	fmesa->dczf  = 0x00000000;
	fmesa->dczb  = 0x00000000;
	fmesa->dcss1 = 0x00000000;
	fmesa->dcss2 = 0x00000000;
	fmesa->dcss3 = 0x00000000;
	fmesa->dcs2  = 0x00000000;
	fmesa->dcs3  = 0x00000000;
	fmesa->dcs4  = 0x00000000;
	fmesa->dcd2  = 0x00000000;
	fmesa->dcd3  = 0x00000000;
	fmesa->dcd4  = 0x00000000;

	/* Alpha blending unit state. */
	fmesa->fg = 0;
	fmesa->blend_const = GL_FALSE;
	fmesa->blendc  = (1 << 0) | (0 << 2);  /* src(GL_ONE) | dst(GL_ZERO) */
	fmesa->blendc1 = 0x00000000;
	fmesa->blendc2 = 0x00000000;

	/* ViewPort clip state. */
	fmesa->vclipmin  = 0x00000000;
	fmesa->vclipmax  = 0x7fff7fff;
	fmesa->vclipzmin = 0x00000000;
	fmesa->vclipzmax = 0x0fffffff;
	for (i = 0; i < 4; i++) {
		fmesa->aux_clips[i].min = 0x00000000;
		fmesa->aux_clips[i].max = 0x00000000;
	}

	/* Area pattern, used for polygon stipples. */
	for (i = 0; i < 32; i++)
		fmesa->pattern[i] = 0x00000000;
}
