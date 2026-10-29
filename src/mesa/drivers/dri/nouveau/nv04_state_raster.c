/*
 * Copyright (C) 2009 Francisco Jerez.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial
 * portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE COPYRIGHT OWNER(S) AND/OR ITS SUPPLIERS BE
 * LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION
 * OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
 * WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 */

#include "nouveau_driver.h"
#include "nouveau_context.h"
#include "nouveau_util.h"
#include "nv_object.xml.h"
#include "nv04_3d.xml.h"
#include "nv04_driver.h"
#include "nv03_3d.h"
#include "nouveau_texture.h"
#include "main/samplerobj.h"
#include "main/stencil.h"

static unsigned
get_comparison_op(unsigned op)
{
	switch (op) {
	case GL_NEVER:
		return 0x1;
	case GL_LESS:
		return 0x2;
	case GL_EQUAL:
		return 0x3;
	case GL_LEQUAL:
		return 0x4;
	case GL_GREATER:
		return 0x5;
	case GL_NOTEQUAL:
		return 0x6;
	case GL_GEQUAL:
		return 0x7;
	case GL_ALWAYS:
		return 0x8;
	default:
		assert(0);
	}
}

static unsigned
get_stencil_op(unsigned op)
{
	switch (op) {
	case GL_KEEP:
		return 0x1;
	case GL_ZERO:
		return 0x2;
	case GL_REPLACE:
		return 0x3;
	case GL_INCR:
		return 0x4;
	case GL_DECR:
		return 0x5;
	case GL_INVERT:
		return 0x6;
	case GL_INCR_WRAP:
		return 0x7;
	case GL_DECR_WRAP:
		return 0x8;
	default:
		assert(0);
	}
}

static unsigned
get_blend_func(unsigned func)
{
	switch (func) {
	case GL_ZERO:
		return 0x1;
	case GL_ONE:
		return 0x2;
	case GL_SRC_COLOR:
		return 0x3;
	case GL_ONE_MINUS_SRC_COLOR:
		return 0x4;
	case GL_SRC_ALPHA:
		return 0x5;
	case GL_ONE_MINUS_SRC_ALPHA:
		return 0x6;
	case GL_DST_ALPHA:
		return 0x7;
	case GL_ONE_MINUS_DST_ALPHA:
		return 0x8;
	case GL_DST_COLOR:
		return 0x9;
	case GL_ONE_MINUS_DST_COLOR:
		return 0xa;
	case GL_SRC_ALPHA_SATURATE:
		return 0xb;
	default:
		/* constant colour factors render through swrast */
		return 0x2;
	}
}

void
nv04_defer_control(struct gl_context *ctx, int emit)
{
	context_dirty(ctx, CONTROL);
}

void
nv04_emit_control(struct gl_context *ctx, int emit)
{
	struct nv04_context *nv04 = to_nv04_context(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	int cull = ctx->Polygon.CullFaceMode;
	int front = ctx->Polygon.FrontFace;

	nv04->ctrl[0] = NV04_TEXTURED_TRIANGLE_CONTROL_Z_FORMAT_FIXED |
			NV04_TEXTURED_TRIANGLE_CONTROL_ORIGIN_CORNER;
	nv04->ctrl[1] = 0;
	nv04->ctrl[2] = 0;

	/* Dithering. */
	if (ctx->Color.DitherFlag)
		nv04->ctrl[0] |= NV04_TEXTURED_TRIANGLE_CONTROL_DITHER_ENABLE;

	/* Cull mode.  The hardware takes no BOTH (0 is BAD_ARGUMENT): front and
	 * back culling drops the polygons in swtnl_triangle/quad instead. */
	if (!ctx->Polygon.CullFlag || cull == GL_FRONT_AND_BACK)
		nv04->ctrl[0] |= NV04_TEXTURED_TRIANGLE_CONTROL_CULL_MODE_NONE;
	else
		nv04->ctrl[0] |= (cull == GL_FRONT) ^ (front == GL_CCW) ?
				 NV04_TEXTURED_TRIANGLE_CONTROL_CULL_MODE_CW :
				 NV04_TEXTURED_TRIANGLE_CONTROL_CULL_MODE_CCW;

	/* Depth test. */
	if (ctx->Depth.Test && fb->Visual.depthBits > 0)
		nv04->ctrl[0] |= NV04_TEXTURED_TRIANGLE_CONTROL_Z_ENABLE;
	if (ctx->Depth.Mask && fb->Visual.depthBits > 0)
		nv04->ctrl[0] |= NV04_TEXTURED_TRIANGLE_CONTROL_Z_WRITE;

	nv04->ctrl[0] |= get_comparison_op(ctx->Depth.Func) << 16;

	/* Alpha test. */
	if (ctx->Color.AlphaEnabled)
		nv04->ctrl[0] |= NV04_TEXTURED_TRIANGLE_CONTROL_ALPHA_ENABLE;

	nv04->ctrl[0] |= get_comparison_op(ctx->Color.AlphaFunc) << 8 |
			 FLOAT_TO_UBYTE(ctx->Color.AlphaRef);

	/* Color mask; GL_NONE writes no colour at all. */
	if (fb->_ColorDrawBuffers[0]) {
		if (GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 0))
			nv04->ctrl[0] |= NV04_MULTITEX_TRIANGLE_CONTROL0_RED_WRITE;
		if (GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 1))
			nv04->ctrl[0] |= NV04_MULTITEX_TRIANGLE_CONTROL0_GREEN_WRITE;
		if (GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 2))
			nv04->ctrl[0] |= NV04_MULTITEX_TRIANGLE_CONTROL0_BLUE_WRITE;
		if (GET_COLORMASK_BIT(ctx->Color.ColorMask, 0, 3))
			nv04->ctrl[0] |= NV04_MULTITEX_TRIANGLE_CONTROL0_ALPHA_WRITE;
	}

	/* Stencil test. */
	if (ctx->Stencil.WriteMask[0])
		nv04->ctrl[0] |= NV04_MULTITEX_TRIANGLE_CONTROL0_STENCIL_WRITE;

	if (_mesa_stencil_is_enabled(ctx))
		nv04->ctrl[1] |= NV04_MULTITEX_TRIANGLE_CONTROL1_STENCIL_ENABLE;

	nv04->ctrl[1] |= get_comparison_op(ctx->Stencil.Function[0]) << 4 |
			 _mesa_get_stencil_ref(ctx, 0) << 8 |
			 ctx->Stencil.ValueMask[0] << 16 |
			 ctx->Stencil.WriteMask[0] << 24;

	nv04->ctrl[2] |= get_stencil_op(ctx->Stencil.ZPassFunc[0]) << 8 |
			 get_stencil_op(ctx->Stencil.ZFailFunc[0]) << 4 |
			 get_stencil_op(ctx->Stencil.FailFunc[0]);
}

void
nv04_defer_blend(struct gl_context *ctx, int emit)
{
	context_dirty(ctx, BLEND);
}

void
nv04_emit_blend(struct gl_context *ctx, int emit)
{
	struct nv04_context *nv04 = to_nv04_context(ctx);

	nv04->blend &= NV04_TEXTURED_TRIANGLE_BLEND_TEXTURE_MAP__MASK;
	nv04->blend |= NV04_TEXTURED_TRIANGLE_BLEND_MASK_BIT_MSB |
		       NV04_TEXTURED_TRIANGLE_BLEND_TEXTURE_PERSPECTIVE_ENABLE;

	/* Alpha blending. */
	nv04->blend |= get_blend_func(ctx->Color.Blend[0].DstRGB) << 28 |
		       get_blend_func(ctx->Color.Blend[0].SrcRGB) << 24;

	if (ctx->Color.BlendEnabled)
		nv04->blend |= NV04_TEXTURED_TRIANGLE_BLEND_BLEND_ENABLE;

	/* Shade model. */
	if (ctx->Light.ShadeModel == GL_SMOOTH)
		nv04->blend |= NV04_TEXTURED_TRIANGLE_BLEND_SHADE_MODE_GOURAUD;
	else
		nv04->blend |= NV04_TEXTURED_TRIANGLE_BLEND_SHADE_MODE_FLAT;

	/* Secondary color */
	if (_mesa_need_secondary_color(ctx))
		nv04->blend |= NV04_TEXTURED_TRIANGLE_BLEND_SPECULAR_ENABLE;

	/* Fog. */
	if (ctx->Fog.Enabled) {
		nv04->blend |= NV04_TEXTURED_TRIANGLE_BLEND_FOG_ENABLE;
		nv04->fog = pack_rgba_f(MESA_FORMAT_B8G8R8A8_UNORM, ctx->Fog.Color);
	}

	if (context_chipset(ctx) < 0x04)
		nv03_update_lightmap(ctx);
}

/* NV03 blend: nv3ogl.dll table 0x695a7b88, [src][dst] = control bits and the
 * second pass override (0 = single pass); factor index ZERO, ONE, SRC_COLOR
 * .. SRC_ALPHA_SATURATE as GL 0x300..0x308 */
static const uint32_t nv03_blend[11][11][2] = {
	{ { 0xc0000100 }, { 0x20000100 }, { 0x60000100 }, { 0x60000500 },
	  { 0x80000900 }, { 0x80000100 }, { 0x60000500, 0x20000100 },
	  { 0x60000500, 0x20000100 }, { 0x60000100 }, { 0xa0000100 },
	  { 0x80000500, 0xa0000100 } },
	{ { 0x40000d00 }, { 0x10000000 }, { 0x60000100, 0x10000000 },
	  { 0x60000500, 0x10000000 }, { 0x80000900, 0x10000000 },
	  { 0x80000100, 0x10000000 }, { 0x20000100, 0x10000000 },
	  { 0x20000100, 0x10000000 }, { 0x60000500, 0x10000000 },
	  { 0xa0000100, 0x10000000 }, { 0x10000000, 0x00000900 } },
	{ { 0x00000d00, 0x60000100 }, { 0x60000500, 0x10000000 },
	  { 0x10000000, 0x60000100 }, { 0x60000500, 0x10000000 },
	  { 0x10000000, 0x00000900 }, { 0x10000000, 0x00000100 },
	  { 0x00000900, 0x00000100 }, { 0x00000900, 0x00000100 },
	  { 0x60000500, 0x10000000 }, { 0x10000000, 0x20000100 },
	  { 0x10000000, 0x60000100 } },
	{ { 0x00000d00, 0x60000500 }, { 0x60000500, 0x10000000 },
	  { 0x10000500, 0x60000100 }, { 0x10000000, 0x60000500 },
	  { 0x80000500 }, { 0x80000100 }, { 0x20000500, 0x20000100 },
	  { 0x20000500, 0x20000100 }, { 0x00000100 }, { 0x20000500, 0x20000100 },
	  { 0x60000500, 0x20000100 } },
	{ { 0x40000100 }, { 0x00000100 }, { 0x60000100, 0x00000100 },
	  { 0x60000500, 0x00000100 }, { 0x10000000, 0x80000500 },
	  { 0x00000100 }, { 0x60000500, 0x00000100 }, { 0x60000500, 0x00000100 },
	  { 0x00000100 }, { 0xa0000100, 0x00000100 }, { 0x10000000, 0x80000500 } },
	{ { 0x40000900 }, { 0x60000500, 0x10000000 }, { 0x60000100, 0x00000900 },
	  { 0x60000500, 0x00000900 }, { 0x00000900 }, { 0x10000000, 0x80000100 },
	  { 0x60000500, 0x00000900 }, { 0x60000500, 0x00000900 }, { 0x00000900 },
	  { 0xa0000100, 0x00000900 }, { 0x60000100, 0x00000900 } },
	{ { 0xa0000100, 0x20000100 }, { 0x60000500, 0x10000000 },
	  { 0x10000500, 0x20000100 }, { 0x20000500 }, { 0x00000900 },
	  { 0x00000100 }, { 0x20000100 }, { 0x20000100, 0x20000100 },
	  { 0x00000100 }, { 0x20000500, 0x20000100 }, { 0x60000100, 0x00000100 } },
	{ { 0xa0000100, 0x20000100 }, { 0x60000500, 0x10000000 },
	  { 0x60000500, 0x20000100 }, { 0x20000500 }, { 0x00000900 },
	  { 0x00000100 }, { 0x20000100, 0x20000100 }, { 0x20000100 },
	  { 0x00000900 }, { 0x20000500, 0x20000100 }, { 0x10000500, 0x60000100 } },
	{ { 0x60000100 }, { 0x60000500, 0x10000000 }, { 0x20000100, 0x20000100 },
	  { 0x20000100 }, { 0x20000100 }, { 0x20000900 }, { 0x20000100 },
	  { 0x20000100 }, { 0x20000100 }, { 0x20000100 }, { 0x20000100 } },
	{ { 0x10000500, 0xa0000100 }, { 0x60000500, 0x10000000 }, { 0x40000d00 },
	  { 0x10000000, 0x60000500 }, { 0x10000000, 0x80000500 },
	  { 0x10000000, 0x80000100 }, { 0x10000000, 0x20000100 },
	  { 0x10000000, 0x20000100 }, { 0x60000500, 0x10000000 },
	  { 0x40000900, 0x00000100 }, { 0xa0000100, 0x00000100 } },
	{ { 0x40000100, 0xa0000100 }, { 0x00000100 }, { 0x60000100, 0x00000100 },
	  { 0x20000500 }, { 0x10000000, 0x80000500 }, { 0x00000100 },
	  { 0x60000500, 0x00000100 }, { 0x60000500, 0x00000100 }, { 0x00000100 },
	  { 0xa0000100, 0x00000100 }, { 0x80000500, 0x20000100 } },
};

static unsigned
nv03_blend_factor(GLenum f)
{
	return f == GL_ZERO ? 0 : f == GL_ONE ? 1 : f - GL_SRC_COLOR + 2;
}

/* NV03 D3D control word as nv3ogl.dll builds it (fcn 0x6958e640): depth,
 * alpha test, blend, then texture addressing/filter; *pass2 is the blend
 * second pass override or 0, *alpha the alpha test word */
uint32_t
nv03_get_control(struct gl_context *ctx, uint32_t *pass2, uint32_t *alpha)
{
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	struct gl_texture_object *t = ctx->Texture.Unit[0]._Current;
	uint32_t ctl;

	if (ctx->Depth.Test && fb->Visual.depthBits > 0) {
		ctl = NV03_D3D_CONTROL_ZTEST | NV03_D3D_CONTROL_BASE |
		      get_comparison_op(ctx->Depth.Func) << NV03_D3D_CONTROL_ZFUNC__SHIFT;
		if (ctx->Depth.Mask)
			ctl |= ctx->Color.AlphaEnabled ? NV03_D3D_CONTROL_ZWRITE_ALPHA :
							 NV03_D3D_CONTROL_ZWRITE;
	} else {
		ctl = NV03_D3D_CONTROL_NO_ZTEST;
	}

	if (ctx->Color.AlphaEnabled) {
		ctl &= 0xfbfffcff;
		ctl |= NV03_D3D_CONTROL_ALPHA_TEST;
		ctl ^= 0x01000000;
		*alpha = FLOAT_TO_UBYTE(ctx->Color.AlphaRef) |
			 get_comparison_op(ctx->Color.AlphaFunc) << NV03_D3D_ALPHA_FUNC__SHIFT;
	} else {
		*alpha = NV03_D3D_ALPHA_OFF;
	}

	*pass2 = 0;
	if (ctx->Color.BlendEnabled) {
		unsigned src = nv03_blend_factor(ctx->Color.Blend[0].SrcRGB);
		unsigned dst = nv03_blend_factor(ctx->Color.Blend[0].DstRGB);

		if (src < 11 && dst < 11) {
			ctl |= nv03_blend[src][dst][0];
			*pass2 = nv03_blend[src][dst][1];
			if (src == 0 && dst == 1)
				ctl &= 0xf8ffffff;
		} else {
			ctl |= NV03_D3D_CONTROL_BLEND_OFF;
		}
	} else {
		ctl |= NV03_D3D_CONTROL_BLEND_OFF;
	}

	if (t) {
		const struct gl_sampler_object *sa = _mesa_get_samplerobj(ctx, 0);

		ctl |= sa->Attrib.WrapS == GL_REPEAT ? NV03_D3D_CONTROL_WRAP_S_REPEAT :
						      NV03_D3D_CONTROL_WRAP_S_CLAMP;
		ctl |= sa->Attrib.WrapT == GL_REPEAT ? NV03_D3D_CONTROL_WRAP_T_REPEAT :
						      NV03_D3D_CONTROL_WRAP_T_CLAMP;
		if (sa->Attrib.MagFilter != GL_NEAREST ||
		    (sa->Attrib.MinFilter != GL_NEAREST &&
		     sa->Attrib.MinFilter != GL_NEAREST_MIPMAP_NEAREST &&
		     sa->Attrib.MinFilter != GL_NEAREST_MIPMAP_LINEAR))
			ctl |= NV03_D3D_CONTROL_LINEAR;
	} else {
		ctl |= NV03_D3D_CONTROL_WRAP_S_CLAMP | NV03_D3D_CONTROL_WRAP_T_CLAMP;
	}

	return ctl;
}

/* the vendor lightmap trick applies to luminance textures blended with
 * (ZERO, ONE_MINUS_SRC_COLOR) (nv3ogl.dll 0x6958e7c5) */
bool
nv03_lightmap_blend(struct gl_context *ctx)
{
	return ctx->Color.BlendEnabled &&
	       ctx->Color.Blend[0].SrcRGB == GL_ZERO &&
	       ctx->Color.Blend[0].DstRGB == GL_ONE_MINUS_SRC_COLOR;
}

void
nv03_update_lightmap(struct gl_context *ctx)
{
	struct gl_texture_object *t = ctx->Texture.Unit[0]._Current;
	struct gl_texture_image *base;

	if (!t)
		return;
	base = t->Image[0][t->Attrib.BaseLevel];
	if (base && base->_BaseFormat == GL_LUMINANCE)
		nv03_texture_lum_alpha(ctx, t, nv03_lightmap_blend(ctx));
}
