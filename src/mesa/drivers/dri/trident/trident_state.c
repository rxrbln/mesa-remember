// SPDX-License-Identifier: MIT
/*
 * GL state -> Trident hardware state for the classic DRI driver.
 * Copyright 2026 René Rebe <rene@exactco.de>  (after the s3v driver)
 *
 * The engine depth-tests against its own 16 bit buffer, textures from one
 * unit with mipmaps, blends with the classic factors and tests alpha
 * (docs/trident-3d/SETUP-NOTES.md).  Texture modulate shares its word with
 * blending and alpha test, and 16 bit texels carry no alpha: the alpha
 * resolution below turns texel alpha into a colour key.  Fog, logic ops,
 * stencil, separate specular and partial colour masks have no hardware
 * path and go to swrast.
 * The engine clips only to the render target, so scissors and viewports
 * leaving it are drawn by swrast as well.  The decisions are re-made on
 * every validation, so a fallback ends as soon as its state does.
 */
#include <stdlib.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/macros.h"
#include "main/mtypes.h"
#include "main/state.h"
#include "main/stencil.h"
#include "main/glformats.h"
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
	GLboolean scissor, clip;

	/* the scissor is the engine's clip window, inclusive and flipped */
	scissor = (ctx->Scissor.EnableFlags & 1) &&
		  (fb->_Xmin > 0 || fb->_Ymin > 0 ||
		   fb->_Xmax < (GLint)fb->Width || fb->_Ymax < (GLint)fb->Height);
	clip = scissor && (fb->_Xmax <= fb->_Xmin || fb->_Ymax <= fb->_Ymin);
	clip |= vp->X < 0 || vp->Y < 0 || vp->X + vp->Width > fb->Width ||
		vp->Y + vp->Height > fb->Height;
	FALLBACK(tmesa, TRIDENT_FALLBACK_CLIP, clip);

	tmesa->scissor = scissor && !clip;
	if (tmesa->scissor) {
		tmesa->clip_x0 = fb->_Xmin;
		tmesa->clip_x1 = fb->_Xmax - 1;
		tmesa->clip_y0 = fb->Height - fb->_Ymax;
		tmesa->clip_y1 = fb->Height - fb->_Ymin - 1;
	}
	tmesa->dirty |= TRIDENT_UPLOAD_CONTEXT;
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

/* GL blend factor as the engine's D3DBLEND - 1, or ~0 */
static GLuint trident_blend_factor(GLenum f, GLboolean dst_alpha, GLboolean src)
{
	switch (f) {
	case GL_ZERO:
		return TRIDENT_BLEND_ZERO;
	case GL_ONE:
		return TRIDENT_BLEND_ONE;
	case GL_SRC_COLOR:
		return TRIDENT_BLEND_SRC_COLOR;
	case GL_ONE_MINUS_SRC_COLOR:
		return TRIDENT_BLEND_INV_SRC_COLOR;
	case GL_SRC_ALPHA:
		return TRIDENT_BLEND_SRC_ALPHA;
	case GL_ONE_MINUS_SRC_ALPHA:
		return TRIDENT_BLEND_INV_SRC_ALPHA;
	/* a target without alpha reads 1 */
	case GL_DST_ALPHA:
		return dst_alpha ? TRIDENT_BLEND_DST_ALPHA : TRIDENT_BLEND_ONE;
	case GL_ONE_MINUS_DST_ALPHA:
		return dst_alpha ? TRIDENT_BLEND_INV_DST_ALPHA : TRIDENT_BLEND_ZERO;
	case GL_DST_COLOR:
		return TRIDENT_BLEND_DST_COLOR;
	case GL_ONE_MINUS_DST_COLOR:
		return TRIDENT_BLEND_INV_DST_COLOR;
	case GL_SRC_ALPHA_SATURATE:
		return src ? TRIDENT_BLEND_SRC_ALPHA_SAT : ~0u;
	default:
		return ~0u;
	}
}

/* Blending the engine does: one ADD equation, one pair of classic factors */
static GLboolean trident_update_blend(tridentContextPtr tmesa)
{
	struct gl_context *ctx = &tmesa->glCtx;
	const GLboolean dst_alpha = ctx->DrawBuffer->Visual.alphaBits > 0;
	GLuint src, dst;

	if (!(ctx->Color.BlendEnabled & 1))
		return GL_TRUE;
	if (ctx->Color.Blend[0].EquationRGB != GL_FUNC_ADD ||
	    ctx->Color.Blend[0].EquationA != GL_FUNC_ADD)
		return GL_FALSE;
	/* separate alpha factors only matter with destination alpha */
	if (dst_alpha &&
	    (ctx->Color.Blend[0].SrcRGB != ctx->Color.Blend[0].SrcA ||
	     ctx->Color.Blend[0].DstRGB != ctx->Color.Blend[0].DstA))
		return GL_FALSE;
	src = trident_blend_factor(ctx->Color.Blend[0].SrcRGB, dst_alpha, GL_TRUE);
	dst = trident_blend_factor(ctx->Color.Blend[0].DstRGB, dst_alpha, GL_FALSE);
	if (src == ~0u || dst == ~0u)
		return GL_FALSE;
	tmesa->ctx_flags |= TRIDENT_CTX_BLEND;
	tmesa->blend_src = src;
	tmesa->blend_dst = dst;
	return GL_TRUE;
}

/* GL logic op as the ternary ROP byte, source 0xCC, target 0xAA */
static GLuint trident_rop(GLenum op)
{
	switch (op) {
	case GL_CLEAR:
		return 0x00;
	case GL_AND:
		return 0x88;
	case GL_AND_REVERSE:
		return 0x44;
	case GL_AND_INVERTED:
		return 0x22;
	case GL_NOOP:
		return 0xaa;
	case GL_XOR:
		return 0x66;
	case GL_OR:
		return 0xee;
	case GL_NOR:
		return 0x11;
	case GL_EQUIV:
		return 0x99;
	case GL_INVERT:
		return 0x55;
	case GL_OR_REVERSE:
		return 0xdd;
	case GL_COPY_INVERTED:
		return 0x33;
	case GL_OR_INVERTED:
		return 0xbb;
	case GL_NAND:
		return 0x77;
	case GL_SET:
		return 0xff;
	default:
		return 0xcc;
	}
}

/* Do the blend factors read the source alpha? */
static GLboolean trident_blend_reads_alpha(const tridentContextPtr tmesa)
{
	const GLuint s = tmesa->blend_src, d = tmesa->blend_dst;

	if (!(tmesa->ctx_flags & TRIDENT_CTX_BLEND))
		return GL_FALSE;
	return s == TRIDENT_BLEND_SRC_ALPHA || s == TRIDENT_BLEND_INV_SRC_ALPHA ||
	       s == TRIDENT_BLEND_SRC_ALPHA_SAT ||
	       d == TRIDENT_BLEND_SRC_ALPHA || d == TRIDENT_BLEND_INV_SRC_ALPHA;
}

/* Blend factors for a source alpha of 1, no blending when they cancel */
static void trident_blend_alpha_one(tridentContextPtr tmesa)
{
	const GLboolean dst_alpha =
		tmesa->glCtx.DrawBuffer->Visual.alphaBits > 0;
	GLuint *f[2] = { &tmesa->blend_src, &tmesa->blend_dst };
	GLuint i;

	for (i = 0; i < 2; i++) {
		if (*f[i] == TRIDENT_BLEND_SRC_ALPHA)
			*f[i] = TRIDENT_BLEND_ONE;
		else if (*f[i] == TRIDENT_BLEND_INV_SRC_ALPHA)
			*f[i] = TRIDENT_BLEND_ZERO;
	}
	/* min(As, 1 - Ad) */
	if (tmesa->blend_src == TRIDENT_BLEND_SRC_ALPHA_SAT)
		tmesa->blend_src = dst_alpha ? TRIDENT_BLEND_INV_DST_ALPHA :
					       TRIDENT_BLEND_ZERO;
	if (tmesa->blend_src == TRIDENT_BLEND_ONE &&
	    tmesa->blend_dst == TRIDENT_BLEND_ZERO)
		tmesa->ctx_flags &= ~TRIDENT_CTX_BLEND;
}

/*
 * Fragment alpha the engine has: none from 16 bpp texels and, besides the
 * untextured constant alpha, none from the vertices next to a texture.
 * With a vertex alpha of 1 (checked per draw, assume_alpha_one) and texels
 * that are opaque, the alpha test and the alpha blend factors are resolved
 * here; texels with alpha become a colour key (exact for alpha test, and
 * for blending with alpha 0 or 1; partial alpha blended is thresholded at
 * 0.5 with driconf alpha_threshold).  Returns GL_FALSE for swrast.
 */
static GLboolean trident_resolve_alpha(tridentContextPtr tmesa)
{
	struct gl_context *ctx = &tmesa->glCtx;
	struct trident_texture_object *t = tmesa->CurrentTexObj;
	struct trident_key_req *k = &tmesa->key_req;
	const GLboolean atest = tmesa->ctx_flags & TRIDENT_CTX_ALPHA_TEST;
	const GLboolean blend = trident_blend_reads_alpha(tmesa);
	const GLenum env = ctx->Texture.FixedFuncUnit[0].EnvMode;
	const GLfloat ref = CLAMP(ctx->Color.AlphaRefUnclamped, 0.0f, 1.0f);
	GLboolean tex_alpha = GL_FALSE;

	tmesa->vertex_alpha_read = GL_FALSE;
	tmesa->drop_texture = GL_FALSE;
	k->on = GL_FALSE;
	if (!atest && !blend)
		return GL_TRUE;

	if (t) {
		const struct gl_texture_image *img =
			t->base.Image[0][t->base.Attrib.BaseLevel];

		tex_alpha = _mesa_base_format_has_channel(img->_BaseFormat,
							  GL_TEXTURE_ALPHA_TYPE) &&
			    (env == GL_REPLACE || env == GL_MODULATE);
	}

	/* REPLACE of an alpha texture is the only state without vertex alpha */
	if (!t || env != GL_REPLACE || !tex_alpha) {
		tmesa->vertex_alpha_read = GL_TRUE;
		if (!tmesa->assume_alpha_one) {
			/* textured and translucent by vertex alpha (particles):
			 * an approximation untextured with the engine's one
			 * alpha per triangle (driconf vertex_alpha_untextured) */
			if (t && tmesa->vertex_alpha_untextured && !atest &&
			    (tmesa->ctx_flags & TRIDENT_CTX_BLEND) &&
			    tmesa->blend_src == TRIDENT_BLEND_SRC_ALPHA &&
			    tmesa->blend_dst == TRIDENT_BLEND_INV_SRC_ALPHA) {
				tmesa->drop_texture = GL_TRUE;
				return GL_TRUE;
			}
			return !t;
		}
	}

	if (tex_alpha && !t->alpha_opaque) {
		/* 32 bpp texels carry their alpha */
		if (tmesa->cpp != 2)
			return GL_TRUE;
		/* partial alpha under blending: opaque from 0.5 on, an
		 * approximation (driconf alpha_threshold), else swrast */
		if (blend && !t->alpha_binary && !tmesa->alpha_threshold)
			return GL_FALSE;
		k->on = GL_TRUE;
		k->func = atest ? ctx->Color.AlphaFunc : GL_ALWAYS;
		k->ref = ref;
		k->cut = blend;
		tmesa->ctx_flags &= ~TRIDENT_CTX_ALPHA_TEST;
		/* the drawn texels have alpha 1, or blending reads none */
		if (blend)
			trident_blend_alpha_one(tmesa);
		return GL_TRUE;
	}

	/* the fragment alpha is 1 */
	if (atest) {
		if (!((ctx->Color.AlphaFunc == GL_ALWAYS) ||
		      (ctx->Color.AlphaFunc == GL_GREATER && ref < 1.0f) ||
		      (ctx->Color.AlphaFunc == GL_GEQUAL) ||
		      (ctx->Color.AlphaFunc == GL_LEQUAL && ref >= 1.0f) ||
		      (ctx->Color.AlphaFunc == GL_EQUAL && ref >= 1.0f) ||
		      (ctx->Color.AlphaFunc == GL_NOTEQUAL && ref < 1.0f)))
			return GL_FALSE;
		tmesa->ctx_flags &= ~TRIDENT_CTX_ALPHA_TEST;
	}
	if (blend)
		trident_blend_alpha_one(tmesa);
	return GL_TRUE;
}

/* Recompute the latched hardware state, called with no triangles pending */
void tridentUpdateHwState(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	struct tr_setup_state *st = &tmesa->setup;
	/* without a depth buffer the test passes (GL 1.5 4.1.5) */
	const GLboolean ztest = ctx->Depth.Test &&
				ctx->DrawBuffer->Visual.depthBits > 0;
	GLuint old_flags = tmesa->ctx_flags, old_zfunc = tmesa->zfunc;
	GLuint old_blend = (tmesa->blend_src << 4) | tmesa->blend_dst;
	GLuint old_alpha = (tmesa->alpha_func << 8) | tmesa->alpha_ref;
	GLuint old_key = tmesa->tex_keyed ? tmesa->tex_key : ~0u;
	GLuint old_fog = tmesa->fog_color, old_rop = tmesa->rop;
	GLboolean depth = GL_FALSE, blend_ok, alpha_ok, tex;

	/* factors and reference stay latched while switched off, as the vendor's */
	tmesa->ctx_flags = 0;
	tmesa->zfunc = TRIDENT_ZCMP_ALWAYS;
	tmesa->modulate_white = GL_FALSE;
	tmesa->tex_keyed = GL_FALSE;

	if (ztest) {
		depth = trident_depth_ok(tmesa);
		tmesa->zfunc = trident_zfunc(ctx->Depth.Func);
		if (ctx->Depth.Mask)
			tmesa->ctx_flags |= TRIDENT_CTX_ZWRITE;
	}
	FALLBACK(tmesa, TRIDENT_FALLBACK_DEPTH, ztest && !depth);

	blend_ok = trident_update_blend(tmesa);
	if (ctx->Color.AlphaEnabled) {
		tmesa->ctx_flags |= TRIDENT_CTX_ALPHA_TEST;
		tmesa->alpha_func = trident_zfunc(ctx->Color.AlphaFunc);
		tmesa->alpha_ref = (GLuint)_mesa_lroundevenf(
			CLAMP(ctx->Color.AlphaRefUnclamped, 0.0f, 1.0f) * 255.0f);
	}
	if (ctx->Color.DitherFlag && tmesa->cpp == 2)
		tmesa->ctx_flags |= TRIDENT_CTX_DITHER;

	tmesa->ctx_flags |= tridentUpdateTextureState(ctx);
	tex = tmesa->CurrentTexObj != NULL;
	alpha_ok = trident_resolve_alpha(tmesa);
	if (tmesa->drop_texture) {
		tmesa->CurrentTexObj = NULL;
		tmesa->tex_bo = NULL;
		tmesa->ctx_flags &= ~(TRIDENT_CTX_PERSPECTIVE | TRIDENT_CTX_MODULATE |
				      TRIDENT_CTX_BILINEAR | TRIDENT_CTX_MIPMAP |
				      TRIDENT_CTX_CLAMP);
		tex = GL_FALSE;
	}
	if (tex && !tridentUploadCurrentTexture(ctx)) {
		FALLBACK(tmesa, TRIDENT_FALLBACK_TEXTURE, GL_TRUE);
		tex = GL_FALSE;
		tmesa->CurrentTexObj = NULL;
	}

	/* modulating white is replace in GL (the engine scales by 31/32, and
	 * under blending modulate needs two passes): drawn as replace for
	 * white vertex colours, checked per draw */
	tmesa->modulate_read = tex && (tmesa->ctx_flags & TRIDENT_CTX_MODULATE);
	if (tmesa->modulate_read && tmesa->assume_white)
		tmesa->ctx_flags &= ~TRIDENT_CTX_MODULATE;

	/* the combine shares its word with blending and alpha test: modulate
	 * under blending takes the vendor's two passes through the strip,
	 * exact for 16 bpp when the factors read no source alpha (the strip
	 * has none); else modulate works as replace, for white colours */
	tmesa->two_pass = GL_FALSE;
	if ((tmesa->ctx_flags & TRIDENT_CTX_MODULATE) &&
	    (tmesa->ctx_flags & (TRIDENT_CTX_BLEND | TRIDENT_CTX_ALPHA_TEST))) {
		if (tex && tmesa->cpp == 2 && !tmesa->tex_keyed &&
		    !(tmesa->ctx_flags & TRIDENT_CTX_ALPHA_TEST) &&
		    !trident_blend_reads_alpha(tmesa)) {
			if (!tmesa->strip_bo)
				tmesa->strip_bo = trident_bo_create(&tmesa->screen->bom,
					TRIDENT_STRIP_SIZE, TRIDENT_GEM_DOMAIN_VRAM);
			tmesa->two_pass = tmesa->strip_bo != NULL;
		}
		if (!tmesa->two_pass) {
			tmesa->ctx_flags &= ~TRIDENT_CTX_MODULATE;
			tmesa->modulate_white = GL_TRUE;
		}
	}
	if (tex && tmesa->tex_keyed)
		tmesa->ctx_flags |= TRIDENT_CTX_TEX_KEY;
	tmesa->const_alpha = !tex && (tmesa->ctx_flags & TRIDENT_CTX_BLEND) &&
			     tmesa->blend_src == TRIDENT_BLEND_SRC_ALPHA &&
			     tmesa->blend_dst == TRIDENT_BLEND_INV_SRC_ALPHA;

	/* the vendor's fog and specular (docs/trident-3d/FOGSPEC-NOTES.md):
	 * untextured fog lerps by the fog factor in the colour alpha, so no
	 * blending or alpha test; textured, both are extra passes after the
	 * texture, none with blending, alpha test or the texture key */
	{
		const GLboolean fog = ctx->Fog.Enabled;
		const GLboolean spec = _mesa_need_secondary_color(ctx);
		const GLboolean fragment = tmesa->ctx_flags &
			(TRIDENT_CTX_BLEND | TRIDENT_CTX_ALPHA_TEST);
		const GLboolean passes = tex && (fog || spec) &&
			!fragment && !tmesa->tex_keyed && !tmesa->two_pass;

		tmesa->fog_color =
			(GLuint)_mesa_lroundevenf(CLAMP(ctx->Fog.Color[0], 0.0f, 1.0f) * 255.0f) << 16 |
			(GLuint)_mesa_lroundevenf(CLAMP(ctx->Fog.Color[1], 0.0f, 1.0f) * 255.0f) << 8 |
			(GLuint)_mesa_lroundevenf(CLAMP(ctx->Fog.Color[2], 0.0f, 1.0f) * 255.0f);
		/* the kernel packs the fog colour by truncation like the vendor:
		 * black there, the fog pass only scales by f, as modulating
		 * with the colour times f does in the textured pass; a colour
		 * one step from black drops at most that step (fog_fold_dark) */
		const GLuint dark = tmesa->fog_fold_dark ?
			(tmesa->cpp == 2 ? 0xf0f8f0 : 0xfefefe) :
			(tmesa->cpp == 2 ? 0xf8fcf8 : 0xffffff);
		const GLboolean black = (tmesa->fog_color & dark) == 0;

		tmesa->untex_fog = !tex && fog;
		tmesa->add_specular = !tex && spec;
		tmesa->fold_fog = passes && fog && !spec && black;
		tmesa->fold_white = tmesa->fold_fog &&
				    !(tmesa->ctx_flags & TRIDENT_CTX_MODULATE);
		tmesa->pass_fog = passes && fog && !tmesa->fold_fog;
		tmesa->pass_specular = passes && spec;
		if (tmesa->fold_fog)
			tmesa->ctx_flags |= TRIDENT_CTX_MODULATE;
		else if (fog)
			tmesa->ctx_flags |= TRIDENT_CTX_FOG;
		FALLBACK(tmesa, TRIDENT_FALLBACK_FOG, fog &&
			 (tex ? !passes : fragment));
		FALLBACK(tmesa, TRIDENT_FALLBACK_SPECULAR, spec && tex && !passes);
	}

	/* logic ops are the ROP word; GL leaves blending off then */
	if (ctx->Color.ColorLogicOpEnabled && ctx->Color.LogicOp != GL_COPY) {
		tmesa->ctx_flags &= ~TRIDENT_CTX_BLEND;
		tmesa->ctx_flags |= TRIDENT_CTX_LOGIC_OP;
		tmesa->rop = trident_rop(ctx->Color.LogicOp);
	}
	if (tmesa->scissor)
		tmesa->ctx_flags |= TRIDENT_CTX_SCISSOR;

	/* the vendor's vertex setup path: single pass, no constant alpha or
	 * texture key; filtered and mipmapped textures too, the engine finds
	 * the level (tools/trident/vsetup-mip-probe.py), but not of an
	 * enlarged small texture (the setup's LOD word shifts it) */
	tmesa->vtx_ok = !getenv("TRIDENT_NO_VTX") &&
			!tmesa->two_pass && !tmesa->pass_specular &&
			!tmesa->pass_fog && !tmesa->const_alpha &&
			!(tex && (tmesa->tex_keyed ||
				  (tmesa->CurrentTexObj->scale &&
				   (tmesa->ctx_flags & TRIDENT_CTX_MIPMAP))));

	/* lines and points: one pixel, single pass, no LOD word, points no W */
	tmesa->hw_lines = !tmesa->two_pass && !tmesa->pass_specular &&
			  !tmesa->pass_fog && !tmesa->modulate_white &&
			  !(tmesa->ctx_flags & TRIDENT_CTX_MIPMAP) &&
			  ctx->Line.Width == 1.0f && !ctx->Line.SmoothFlag &&
			  !ctx->Line.StippleFlag;
	tmesa->hw_points = tmesa->hw_lines && ctx->Point.Size == 1.0f &&
			   !ctx->Point.SmoothFlag && !ctx->Point.PointSprite &&
			   !(tex && (tmesa->ctx_flags & TRIDENT_CTX_PERSPECTIVE));

	FALLBACK(tmesa, TRIDENT_FALLBACK_ALPHA_TEST, !alpha_ok);
	FALLBACK(tmesa, TRIDENT_FALLBACK_BLEND, !blend_ok);
	FALLBACK(tmesa, TRIDENT_FALLBACK_COLORMASK,
		 GET_COLORMASK(ctx->Color.ColorMask, 0) != 0xf);
	FALLBACK(tmesa, TRIDENT_FALLBACK_STENCIL, _mesa_stencil_is_enabled(ctx));

	trident_update_cull(ctx);

	/* setup words of the triangles */
	st->z = depth;
	st->tex = tex;
	st->perspective = tex && (tmesa->ctx_flags & TRIDENT_CTX_PERSPECTIVE);
	st->clamp = tex && (tmesa->ctx_flags & TRIDENT_CTX_CLAMP);
	st->color = !tex || (tmesa->ctx_flags & TRIDENT_CTX_MODULATE);
	st->flat = ctx->Light.ShadeModel == GL_FLAT;
	st->fog = tmesa->untex_fog || tmesa->pass_fog || tmesa->fold_fog;
	tmesa->filter_per_tri = tex && (tmesa->min_linear || tmesa->mag_linear);
	st->provoking = 2;
	if (tex) {
		st->log2w = tmesa->CurrentTexObj->log2w;
		st->log2h = tmesa->CurrentTexObj->log2h;
		st->levels = tmesa->tex_levels;
		st->lod_shift = tmesa->CurrentTexObj->scale;
	} else {
		st->lod_shift = 0;
	}

	if (tmesa->ctx_flags != old_flags || tmesa->zfunc != old_zfunc ||
	    depth != tmesa->depth_test || tmesa->tex_bo ||
	    old_key != (tmesa->tex_keyed ? tmesa->tex_key : ~0u) ||
	    old_fog != tmesa->fog_color || old_rop != tmesa->rop ||
	    old_blend != ((tmesa->blend_src << 4) | tmesa->blend_dst) ||
	    old_alpha != ((tmesa->alpha_func << 8) | tmesa->alpha_ref)) {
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
	tmesa->blend_src = TRIDENT_BLEND_ONE;
	tmesa->blend_dst = TRIDENT_BLEND_ZERO;
	tmesa->alpha_func = TRIDENT_ZCMP_ALWAYS;
	tmesa->tex_levels = 1;
	tmesa->assume_alpha_one = GL_TRUE;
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
