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
#include "nv04_3d.xml.h"
#include "nv04_driver.h"
#include "nv03_3d.h"
#include "nouveau_texture.h"
#include "nouveau_fbo.h"
#include "main/state.h"
#include "main/samplerobj.h"
#include "util/u_math.h"

#include "tnl/tnl.h"
#include "tnl/t_pipeline.h"
#include "tnl/t_vertex.h"
#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"

#define NUM_VERTEX_ATTRS 6

static void
swtnl_update_viewport(struct gl_context *ctx)
{
	float *viewport = to_nv04_context(ctx)->viewport;
	struct gl_framebuffer *fb = ctx->DrawBuffer;

	get_viewport_scale(ctx, viewport);
	get_viewport_translate(ctx, &viewport[MAT_TX]);

	/* It wants normalized Z coordinates. */
	viewport[MAT_SZ] /= fb->_DepthMaxF;
	viewport[MAT_TZ] /= fb->_DepthMaxF;
}

static void
swtnl_emit_attr(struct gl_context *ctx, struct tnl_attr_map *m, int attr, int emit)
{
	TNLcontext *tnl = TNL_CONTEXT(ctx);

	if (tnl->render_inputs_bitset & BITFIELD64_BIT(attr))
		*m = (struct tnl_attr_map) {
			.attrib = attr,
			.format = emit,
		};
	else
		*m = (struct tnl_attr_map) {
			.format = EMIT_PAD,
			.offset = _tnl_format_info[emit].attrsize,
		};
}

static void
swtnl_choose_attrs(struct gl_context *ctx)
{
	TNLcontext *tnl = TNL_CONTEXT(ctx);
	struct nouveau_object *fahrenheit = nv04_context_engine(ctx);
	struct nv04_context *nctx = to_nv04_context(ctx);
	static struct tnl_attr_map map[NUM_VERTEX_ATTRS];
	int n = 0;

	tnl->vb.AttribPtr[VERT_ATTRIB_POS] = tnl->vb.NdcPtr;

	/* NV03: x y z rhw, ARGB, s t, fog factor; the emitter adds the slot
	 * word */
	if (context_chipset(ctx) < 0x04) {
		swtnl_emit_attr(ctx, &map[n++], _TNL_ATTRIB_POS, EMIT_4F_VIEWPORT);
		swtnl_emit_attr(ctx, &map[n++], _TNL_ATTRIB_COLOR0, EMIT_4UB_4F_BGRA);
		swtnl_emit_attr(ctx, &map[n++], _TNL_ATTRIB_TEX0, EMIT_2F);
		swtnl_emit_attr(ctx, &map[n++], _TNL_ATTRIB_FOG, EMIT_1F);
		swtnl_update_viewport(ctx);
		_tnl_install_attrs(ctx, map, n, nctx->viewport, 0);
		return;
	}

	swtnl_emit_attr(ctx, &map[n++], _TNL_ATTRIB_POS, EMIT_4F_VIEWPORT);
	swtnl_emit_attr(ctx, &map[n++], _TNL_ATTRIB_COLOR0, EMIT_4UB_4F_BGRA);
	swtnl_emit_attr(ctx, &map[n++], _TNL_ATTRIB_COLOR1, EMIT_3UB_3F_BGR);
	swtnl_emit_attr(ctx, &map[n++], _TNL_ATTRIB_FOG, EMIT_1UB_1F);
	swtnl_emit_attr(ctx, &map[n++], _TNL_ATTRIB_TEX0, EMIT_2F);
	if (nv04_mtex_engine(fahrenheit))
		swtnl_emit_attr(ctx, &map[n++], _TNL_ATTRIB_TEX1, EMIT_2F);

	swtnl_update_viewport(ctx);

	_tnl_install_attrs(ctx, map, n, nctx->viewport, 0);
}

/* TnL renderer entry points */

static void
swtnl_restart_ttri(struct nv04_context *nv04, struct nouveau_pushbuf *push)
{
	BEGIN_NV04(push, NV04_TTRI(COLORKEY), 7);
	PUSH_DATA (push, nv04->colorkey);
	PUSH_RELOC(push, nv04->texture[0]->bo, nv04->texture[0]->offset,
			 NOUVEAU_BO_LOW, 0, 0);
	PUSH_RELOC(push, nv04->texture[0]->bo, nv04->format[0], NOUVEAU_BO_OR,
			 NV04_TEXTURED_TRIANGLE_FORMAT_DMA_A,
			 NV04_TEXTURED_TRIANGLE_FORMAT_DMA_B);
	PUSH_DATA (push, nv04->filter[0]);
	PUSH_DATA (push, nv04->blend);
	PUSH_DATA (push, nv04->ctrl[0] & ~0x3e000000);
	PUSH_DATA (push, nv04->fog);
}

static void
swtnl_restart_mtri(struct nv04_context *nv04, struct nouveau_pushbuf *push)
{
	BEGIN_NV04(push, NV04_MTRI(OFFSET(0)), 8);
	PUSH_RELOC(push, nv04->texture[0]->bo, nv04->texture[0]->offset,
			 NOUVEAU_BO_LOW, 0, 0);
	PUSH_RELOC(push, nv04->texture[1]->bo, nv04->texture[1]->offset,
			 NOUVEAU_BO_LOW, 0, 0);
	PUSH_RELOC(push, nv04->texture[0]->bo, nv04->format[0], NOUVEAU_BO_OR,
			 NV04_TEXTURED_TRIANGLE_FORMAT_DMA_A,
			 NV04_TEXTURED_TRIANGLE_FORMAT_DMA_B);
	PUSH_RELOC(push, nv04->texture[1]->bo, nv04->format[1], NOUVEAU_BO_OR,
			 NV04_TEXTURED_TRIANGLE_FORMAT_DMA_A,
			 NV04_TEXTURED_TRIANGLE_FORMAT_DMA_B);
	PUSH_DATA (push, nv04->filter[0]);
	PUSH_DATA (push, nv04->filter[1]);
	PUSH_DATA (push, nv04->alpha[0]);
	PUSH_DATA (push, nv04->color[0]);
	BEGIN_NV04(push, NV04_MTRI(COMBINE_ALPHA(1)), 8);
	PUSH_DATA (push, nv04->alpha[1]);
	PUSH_DATA (push, nv04->color[1]);
	PUSH_DATA (push, nv04->factor);
	PUSH_DATA (push, nv04->blend & ~0x0000000f);
	PUSH_DATA (push, nv04->ctrl[0]);
	PUSH_DATA (push, nv04->ctrl[1]);
	PUSH_DATA (push, nv04->ctrl[2]);
	PUSH_DATA (push, nv04->fog);
}

static void
nv03_invalidate_slots(struct nv04_context *nv04)
{
	memset(nv04->nv03_slot, 0xff, sizeof(nv04->nv03_slot));
}

/* NV03 texture environment through the vertex colour (nv3ogl.dll: the
 * hw modulates texel and colour) */
enum {
	NV03_ENV_LIT,		/* modulate */
	NV03_ENV_WHITE,		/* texel only */
	NV03_ENV_WHITE_RGB,	/* texel colour, vertex alpha */
	NV03_ENV_OPAQUE,	/* vertex colour, texel alpha */
};

/* vendor environment table (nv3ogl.dll 0x6958e8dc, agent-nv3-textures.md
 * 3.2); DECAL on RGBA and BLEND are software there, approximated here */
static int
nv03_tex_env(struct gl_context *ctx, struct gl_texture_image *base)
{
	switch (ctx->Texture.FixedFuncUnit[0].EnvMode) {
	case GL_MODULATE:
		return NV03_ENV_LIT;
	case GL_REPLACE:
		if (base->_BaseFormat == GL_RGB)
			return NV03_ENV_WHITE_RGB;
		if (base->_BaseFormat == GL_ALPHA)
			return NV03_ENV_OPAQUE;
		return NV03_ENV_WHITE;
	case GL_BLEND:
		return NV03_ENV_LIT;
	default:	/* DECAL, ADD, COMBINE */
		return NV03_ENV_WHITE;
	}
}

/* NV03: one state burst as nv3ogl.dll (fcn 0x6958e640); without a texture
 * the vendor's 4x4 white default */
static void
swtnl_restart_nv03(struct gl_context *ctx, struct nouveau_pushbuf *push,
		   struct nouveau_surface *tex)
{
	struct nv04_context *nv04 = to_nv04_context(ctx);
	struct gl_texture_object *t = ctx->Texture.Unit[0]._Current;
	uint32_t alpha, fog = 0xffffffff, fmt;

	nv04->nv03_ctl = nv03_get_control(ctx, &nv04->nv03_pass2, &alpha);
	nv04->nv03_env = NV03_ENV_LIT;
	nv04->nv03_texbias = 0.0f;
	nv04->nv03_screen_k = 0.0f;
	nv04->nv03_repeat = false;

	if (tex != &nv04->dummy_texture) {
		struct gl_texture_image *base = t->Image[0][t->Attrib.BaseLevel];
		const struct gl_sampler_object *sa = _mesa_get_samplerobj(ctx, 0);
		int l = util_logbase2(tex->width), lmin = l;

		if (sa->Attrib.MinFilter != GL_NEAREST &&
		    sa->Attrib.MinFilter != GL_LINEAR)
			lmin = MAX2(l - (MIN2(t->Attrib.BaseLevel + base->MaxNumLevels - 1,
					      t->Attrib.MaxLevel) - t->Attrib.BaseLevel), 2);
		fmt = l << NV03_D3D_TEXTURE_FORMAT_LEVEL_MAX__SHIFT |
		      lmin << NV03_D3D_TEXTURE_FORMAT_LEVEL_MIN__SHIFT |
		      (tex->format == MESA_FORMAT_B4G4R4A4_UNORM ?
		       NV03_D3D_TEXTURE_FORMAT_A4R4G4B4 :
		       NV03_D3D_TEXTURE_FORMAT_A1R5G5B5);

		/* vendor: filtered texel origin 0.4375, REPEAT coordinates are
		 * shifted per triangle */
		if (nv04->nv03_ctl & NV03_D3D_CONTROL_LINEAR)
			nv04->nv03_texbias = -0.4375f / tex->width;
		nv04->nv03_screen_k = (nv04->nv03_ctl & NV03_D3D_CONTROL_LINEAR) ?
				      0.8f : 0.575f;
		nv04->nv03_repeat = sa->Attrib.WrapS == GL_REPEAT ||
				    sa->Attrib.WrapT == GL_REPEAT;
		nv04->nv03_env = nv03_tex_env(ctx, base);
	} else {
		fmt = 2 << NV03_D3D_TEXTURE_FORMAT_LEVEL_MAX__SHIFT |
		      2 << NV03_D3D_TEXTURE_FORMAT_LEVEL_MIN__SHIFT |
		      NV03_D3D_TEXTURE_FORMAT_X1R5G5B5;
	}

	if (ctx->Fog.Enabled)
		fog = 0xff000000 | pack_rgba_f(MESA_FORMAT_B8G8R8A8_UNORM,
					       ctx->Fog.Color);

	/* luminance lightmap held as alpha: (ZERO, ONE_MINUS_SRC_ALPHA) in one
	 * pass (vendor 0x6958e7c5) */
	if (tex != &nv04->dummy_texture && to_nouveau_texture(t)->nv03_lum_alpha &&
	    nv03_lightmap_blend(ctx)) {
		nv04->nv03_ctl = (nv04->nv03_ctl & 0x0ffff2ff) | 0x80000100;
		nv04->nv03_pass2 = 0;
	}

	BEGIN_NV04(push, NV03_D3D(TEXTURE_OFFSET), 6);
	PUSH_RELOC(push, tex->bo, tex->offset, NOUVEAU_BO_LOW, 0, 0);
	PUSH_DATA (push, fmt);
	PUSH_DATA (push, NV03_D3D_TEXTURE_FILTER_DEFAULT);
	PUSH_DATA (push, fog);
	PUSH_DATA (push, nv04->nv03_ctl);
	PUSH_DATA (push, alpha);
}

static inline bool
swtnl_restart(struct gl_context *ctx, int multi, unsigned vertex_size)
{
	const int tex_flags = NOUVEAU_BO_VRAM | NOUVEAU_BO_GART | NOUVEAU_BO_RD;
	struct nv04_context *nv04 = to_nv04_context(ctx);
	struct nouveau_pushbuf *push = context_push(ctx);

	/* NV03: single texture unit, texture[1] is never set */
	if (context_chipset(ctx) < 0x04) {
		struct nouveau_surface *tex = &nv04->dummy_texture;
		struct nouveau_pushbuf_refn ref;

		if (ctx->Texture.Unit[0]._Current && nv04->texture[0] &&
		    nv04->texture[0]->bo)
			tex = nv04->texture[0];
		ref.bo = tex->bo;
		ref.flags = NOUVEAU_BO_VRAM | NOUVEAU_BO_RD;
		if (nouveau_pushbuf_space(push, 256 + 8 * 8, 1, 0) ||
		    nouveau_pushbuf_refn (push, &ref, 1))
			return false;
		/* a kick lets other channels run, slot contents are lost */
		nv03_invalidate_slots(nv04);
		swtnl_restart_nv03(ctx, push, tex);
		return true;
	}

	struct nouveau_pushbuf_refn refs[] = {
		{ nv04->texture[0]->bo, tex_flags },
		{ nv04->texture[1]->bo, tex_flags },
	};

	/* wait for enough space for state, and at least one whole primitive */
	if (nouveau_pushbuf_space(push, 32 + (4 * vertex_size), 4, 0) ||
	    nouveau_pushbuf_refn (push, refs, multi ? 2 : 1))
		return false;

	/* emit engine state; a kick lets other channels run, the vertex slots
	 * are lost */
	memset(nv04->vslot, 0xff, sizeof(nv04->vslot));
	if (multi)
		swtnl_restart_mtri(nv04, push);
	else
		swtnl_restart_ttri(nv04, push);

	return true;
}

static void swtnl_install_hooks(struct gl_context *ctx);

/* texture combine the combiners cannot do: GL_SUBTRACT (no negation),
 * ADD_SIGNED scaled by 4 (no such map), unit 1 with its own constant
 * colour (one factor register) */
static bool
combine_needs_swrast(struct gl_context *ctx)
{
	int i;

	for (i = 0; i < 2; i++) {
		const struct gl_tex_env_combine_state *c =
			ctx->Texture.FixedFuncUnit[i]._CurrentCombine;
		int j;

		if (!ctx->Texture.Unit[i]._Current || !c)
			continue;
		if (c->ModeRGB == GL_SUBTRACT || c->ModeA == GL_SUBTRACT ||
		    (c->ModeRGB == GL_ADD_SIGNED && c->ScaleShiftRGB == 2) ||
		    (c->ModeA == GL_ADD_SIGNED && c->ScaleShiftA == 2))
			return true;
		if (i == 0)
			continue;
		for (j = 0; j < 4; j++)
			if ((c->SourceRGB[j] == GL_CONSTANT ||
			     c->SourceA[j] == GL_CONSTANT) &&
			    memcmp(ctx->Texture.FixedFuncUnit[0].EnvColor,
				   ctx->Texture.FixedFuncUnit[1].EnvColor,
				   4 * sizeof(GLfloat)))
				return true;
	}
	return false;
}

static bool
constant_blend_factor(GLenum f)
{
	return f == GL_CONSTANT_COLOR || f == GL_ONE_MINUS_CONSTANT_COLOR ||
	       f == GL_CONSTANT_ALPHA || f == GL_ONE_MINUS_CONSTANT_ALPHA;
}

/* state the triangle engines cannot render: logic ops, more than one
 * colour draw buffer (GL_FRONT_AND_BACK), select and feedback render
 * modes, polygon stipple, 3D textures, texture combine beyond the
 * combiners, blend
 * equations other than add,
 * separate alpha blending and constant colour factors (EXT_blend_minmax/
 * _color) */
static bool
swtnl_needs_swrast(struct gl_context *ctx)
{
	return ctx->RenderMode != GL_RENDER ||
	       ctx->Polygon.StippleFlag ||
	       (ctx->DrawBuffer->_ColorDrawBuffers[0] &&
		!to_nouveau_renderbuffer(
			ctx->DrawBuffer->_ColorDrawBuffers[0])->surface.bo) ||
	       (ctx->Texture.Unit[0]._Current &&
		ctx->Texture.Unit[0]._Current->Target == GL_TEXTURE_3D) ||
	       (ctx->Texture.Unit[1]._Current &&
		ctx->Texture.Unit[1]._Current->Target == GL_TEXTURE_3D) ||
	       (context_chipset(ctx) >= 0x04 && combine_needs_swrast(ctx)) ||
	       (ctx->Color.ColorLogicOpEnabled &&
		ctx->Color._LogicOp != COLOR_LOGICOP_COPY) ||
	       ctx->DrawBuffer->_NumColorDrawBuffers > 1 ||
	       (ctx->Color.BlendEnabled &&
		(ctx->Color.Blend[0].EquationRGB != GL_FUNC_ADD ||
		 ctx->Color.Blend[0].EquationA != GL_FUNC_ADD ||
		 ctx->Color.Blend[0].SrcA != ctx->Color.Blend[0].SrcRGB ||
		 ctx->Color.Blend[0].DstA != ctx->Color.Blend[0].DstRGB ||
		 constant_blend_factor(ctx->Color.Blend[0].SrcRGB) ||
		 constant_blend_factor(ctx->Color.Blend[0].DstRGB)));
}

static void
swtnl_start(struct gl_context *ctx)
{
	struct nv04_context *nv04 = to_nv04_context(ctx);
	struct nouveau_object *eng3d = nv04_context_engine(ctx);
	struct nouveau_pushbuf *push = context_push(ctx);
	TNLcontext *tnl = TNL_CONTEXT(ctx);
	unsigned vertex_size;

	if (swtnl_needs_swrast(ctx)) {
		if (!nv04->swrast) {
			nv04->swrast = true;
			_swsetup_Wakeup(ctx);
			nv04->swsetup_start = tnl->Driver.Render.Start;
			tnl->Driver.Render.Start = swtnl_start;
		}
		nv04->swsetup_start(ctx);
		return;
	}
	if (nv04->swrast) {
		nv04->swrast = false;
		_swrast_flush(ctx);
		swtnl_install_hooks(ctx);
		_tnl_invalidate_vertex_state(ctx, ~0);
		_tnl_invalidate_vertices(ctx, ~0);
	}
	/* 2D copies since the last state update (texture uploads) leave the
	 * surface and clip registers dirty */
	nouveau_state_emit(ctx);

	nouveau_pushbuf_bufctx(push, push->user_priv);
	nouveau_pushbuf_validate(push);

	swtnl_choose_attrs(ctx);

	vertex_size = TNL_CONTEXT(ctx)->clipspace.vertex_size / 4;
	if (eng3d->oclass == NV04_MULTITEX_TRIANGLE_CLASS)
		swtnl_restart(ctx, 1, vertex_size);
	else
		swtnl_restart(ctx, 0, vertex_size);
}

static void
swtnl_finish(struct gl_context *ctx)
{
	struct nouveau_pushbuf *push = context_push(ctx);

	nouveau_pushbuf_bufctx(push, NULL);
}

static void
swtnl_primitive(struct gl_context *ctx, GLenum mode)
{
}

static void
swtnl_reset_stipple(struct gl_context *ctx)
{
	to_nv04_context(ctx)->stipple = 0;
}

/* Primitive rendering */

/* contiguous vertex writes overwrite slots 0..n-1 */
static inline void
vslot_clobber(struct nv04_context *nv04, int n)
{
	int i;

	for (i = 0; i < n; i++)
		nv04->vslot[i] = -1;
}

#define BEGIN_PRIMITIVE(n)						\
	struct nouveau_object *eng3d = to_nv04_context(ctx)->eng3d;	\
	struct nouveau_pushbuf *push = context_push(ctx);		\
	int vertex_size = TNL_CONTEXT(ctx)->clipspace.vertex_size / 4;	\
	int multi = (eng3d->oclass == NV04_MULTITEX_TRIANGLE_CLASS);	\
									\
	if (PUSH_AVAIL(push) < 32 + (n * vertex_size)) {		\
		if (!swtnl_restart(ctx, multi, vertex_size))		\
			return;						\
	}								\
	vslot_clobber(to_nv04_context(ctx), n);				\
									\
	BEGIN_NV04(push, NV04_TTRI(TLVERTEX_SX(0)), n * vertex_size);

#define OUT_VERTEX(i)							\
	PUSH_DATAp(push, _tnl_get_vertex(ctx, i), vertex_size);

#define END_PRIMITIVE(draw)						\
	if (multi) {							\
		BEGIN_NV04(push, NV04_MTRI(DRAWPRIMITIVE(0)), 1);	\
		PUSH_DATA (push, draw);					\
	} else {							\
		BEGIN_NV04(push, NV04_TTRI(DRAWPRIMITIVE(0)), 1);	\
		PUSH_DATA (push, draw);					\
	}

/* NV04 rasterizes triangles only: lines and points are quads.  A vertex is
 * x y z rhw, ARGB, specular BGR + fog, then s t per unit (swtnl_choose_attrs). */
#define NV04_VERTEX_DWORDS 16

/* emit the quad q (a fan, draw word 0x213103); lines and points are never
 * culled, so with culling on the quad goes out in both windings */
static void
swtnl_emit_quad(struct gl_context *ctx, float q[4][NV04_VERTEX_DWORDS])
{
	int i, pass, passes = ctx->Polygon.CullFlag &&
		ctx->Polygon.CullFaceMode != GL_FRONT_AND_BACK ? 2 : 1;

	for (pass = 0; pass < passes; pass++) {
		BEGIN_PRIMITIVE(4);
		for (i = 0; i < 4; i++)
			PUSH_DATAp(push, q[pass ? 3 - i : i], vertex_size);
		END_PRIMITIVE(0x213103);
	}
}

static uint32_t
lerp_ubyte4(uint32_t a, uint32_t b, float t)
{
	uint32_t r = 0;
	int i;

	for (i = 0; i < 32; i += 8) {
		float ca = (a >> i) & 0xff, cb = (b >> i) & 0xff;

		r |= (uint32_t)(ca + (cb - ca) * t + 0.5f) << i;
	}
	return r;
}

/* vertex at t along a..b in screen space: x y z linear, the texture
 * coordinates perspective correct through rhw */
static void
lerp_vertex(float *d, const float *a, const float *b, float t, int n)
{
	float qa = a[3], qb = b[3], q = qa + (qb - qa) * t;
	uint32_t ua[2], ub[2], ud[2];
	int k;

	for (k = 0; k < 3; k++)
		d[k] = a[k] + (b[k] - a[k]) * t;
	d[3] = q;
	memcpy(ua, &a[4], 8);
	memcpy(ub, &b[4], 8);
	ud[0] = lerp_ubyte4(ua[0], ub[0], t);
	ud[1] = lerp_ubyte4(ua[1], ub[1], t);
	memcpy(&d[4], ud, 8);
	for (k = 6; k < n; k++)
		d[k] = (a[k] * qa + (b[k] * qb - a[k] * qa) * t) / q;
}

/* flat shading: the provoking vertex's colours, each vertex keeps its fog */
static void
flat_colors(float *d, const float *pv)
{
	uint32_t c[2], own;

	memcpy(c, &pv[4], 8);
	memcpy(&own, &d[5], 4);
	c[1] = (c[1] & 0x00ffffff) | (own & 0xff000000);
	memcpy(&d[4], c, 8);
}

/* scale the vertex colour alpha by a coverage c */
static void
scale_alpha(float *d, float c)
{
	uint32_t argb;

	memcpy(&argb, &d[4], 4);
	argb = (argb & 0x00ffffff) |
	       (uint32_t)((argb >> 24) * c + 0.5f) << 24;
	memcpy(&d[4], &argb, 4);
}

/* the strip of a line between the offsets o0 and o1 along (nx, ny), with
 * coverages c0 and c1 at its two long edges */
static void
line_strip_quad(struct gl_context *ctx, const float *a, const float *b,
		const float *pv, float nx, float ny,
		float o0, float o1, float c0, float c1)
{
	int n = TNL_CONTEXT(ctx)->clipspace.vertex_size / 4;
	float q[4][NV04_VERTEX_DWORDS];
	int i;

	memcpy(q[0], a, n * 4);
	memcpy(q[1], b, n * 4);
	memcpy(q[2], b, n * 4);
	memcpy(q[3], a, n * 4);
	for (i = 0; i < 4; i++) {
		float o = i < 2 ? o0 : o1;

		q[i][0] += nx * o;
		q[i][1] += ny * o;
		if (pv)
			flat_colors(q[i], pv);
		if ((i < 2 ? c0 : c1) < 1.0f)
			scale_alpha(q[i], i < 2 ? c0 : c1);
	}
	swtnl_emit_quad(ctx, q);
}

/* the quad of a line from a to b: aliased w/2 wide across the minor axis;
 * smooth as a full coverage core across the line direction and two fringes
 * whose alpha falls to zero one pixel out, which Gouraud alpha interpolates
 * as the box filtered coverage */
static void
swtnl_line_quad(struct gl_context *ctx, const float *a, const float *b,
		const float *pv)
{
	float dx = b[0] - a[0], dy = b[1] - a[1], w;

	if (ctx->Line.SmoothFlag) {
		w = CLAMP(ctx->Line.Width, ctx->Const.MinLineWidthAA,
				ctx->Const.MaxLineWidthAA) / 2;
		float len = sqrtf(dx * dx + dy * dy);
		float nx = -dy / len, ny = dx / len;
		float in = MAX2(w - 0.5f, 0.0f), out = w + 0.5f;
		float cin = MIN2(w * 2, 1.0f);

		if (in > 0)
			line_strip_quad(ctx, a, b, pv, nx, ny, -in, in, 1, 1);
		line_strip_quad(ctx, a, b, pv, nx, ny, in, out, cin, 0);
		line_strip_quad(ctx, a, b, pv, nx, ny, -out, -in, 0, cin);
		return;
	}

	w = CLAMP(roundf(ctx->Line.Width), 1.0f, ctx->Const.MaxLineWidth) / 2;
	if (fabsf(dx) >= fabsf(dy))
		line_strip_quad(ctx, a, b, pv, 0, 1, -w, w, 1, 1);
	else
		line_strip_quad(ctx, a, b, pv, 1, 0, -w, w, 1, 1);
}

static void
swtnl_point_v(struct gl_context *ctx, const float *v)
{
	int n = TNL_CONTEXT(ctx)->clipspace.vertex_size / 4;
	float r = CLAMP(ctx->Point.Size, 1.0f, ctx->Const.MaxPointSize) / 2;
	float q[4][NV04_VERTEX_DWORDS];
	int k;

	for (k = 0; k < 4; k++) {
		memcpy(q[k], v, n * 4);
		q[k][0] = v[0] + (k == 1 || k == 2 ? r : -r);
		q[k][1] = v[1] + (k >= 2 ? r : -r);
	}

	/* point sprites: s, t across the quad on the replacing units, t from
	 * the upper (or lower) edge in GL window orientation */
	if (ctx->Point.PointSprite) {
		bool top_small = to_nv04_context(ctx)->viewport[MAT_SY] < 0;
		bool upper = ctx->Point.SpriteOrigin != GL_LOWER_LEFT;
		int u;

		for (u = 0; u < 2 && 6 + 2 * u + 1 < n; u++) {
			if (!(ctx->Point.CoordReplace & (1 << u)))
				continue;
			for (k = 0; k < 4; k++) {
				q[k][6 + 2 * u] = k == 1 || k == 2 ? 1.0f : 0.0f;
				q[k][7 + 2 * u] = (k >= 2) == (top_small == upper) ?
						  1.0f : 0.0f;
			}
		}
	}
	swtnl_emit_quad(ctx, q);
}

/* vertex at distance d (major axis units) along a..b of length len, the
 * attributes clamped to the segment, the position extended past its ends */
static void
line_point(float *d, const float *a, const float *b, float len, float dist,
	   int n)
{
	float t = dist / len;
	int k;

	lerp_vertex(d, a, b, CLAMP(t, 0.0f, 1.0f), n);
	for (k = 0; k < 3; k++)
		d[k] = a[k] + (b[k] - a[k]) * t;
}

/* a strip of a smooth line between the along distances e0 and e1 with the
 * along coverage ca, the core and two fringes across */
static void
smooth_strip(struct gl_context *ctx, const float *a, const float *b,
	     const float *pv, float len, float e0, float e1, float ca)
{
	int n = TNL_CONTEXT(ctx)->clipspace.vertex_size / 4;
	float w = CLAMP(ctx->Line.Width, ctx->Const.MinLineWidthAA,
			ctx->Const.MaxLineWidthAA) / 2;
	float dx = b[0] - a[0], dy = b[1] - a[1];
	float l = sqrtf(dx * dx + dy * dy);
	float nx = -dy / l, ny = dx / l;
	float in = MAX2(w - 0.5f, 0.0f), out = w + 0.5f, cin = MIN2(w * 2, 1.0f);
	float across[4] = { -out, -in, in, out }, cx[4] = { 0, cin, cin, 0 };
	float p[2][NV04_VERTEX_DWORDS], q[4][NV04_VERTEX_DWORDS];
	static const int ci[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
	int j, c;

	line_point(p[0], a, b, len, e0, n);
	line_point(p[1], a, b, len, e1, n);
	for (j = 0; j < 3; j++) {
		if (across[j] == across[j + 1])
			continue;
		for (c = 0; c < 4; c++) {
			int u = ci[c][0], v = j + ci[c][1];

			memcpy(q[c], p[u], n * 4);
			q[c][0] += nx * across[v];
			q[c][1] += ny * across[v];
			if (pv)
				flat_colors(q[c], pv);
			if (ca * cx[v] < 1.0f)
				scale_alpha(q[c], ca * cx[v]);
		}
		swtnl_emit_quad(ctx, q);
	}
}

/* one on-run [d0, d1) of a smooth stippled line, box filtered like the
 * line's width: along the major axis each pixel column [c - 0.5, c + 0.5]
 * around a centre c gets the run's exact coverage as a constant, the
 * columns of full coverage one strip; no steep alpha gradients */
static void
swtnl_smooth_run(struct gl_context *ctx, const float *a, const float *b,
		 const float *pv, float len, float d0, float d1)
{
	int k = fabsf(b[0] - a[0]) >= fabsf(b[1] - a[1]) ? 0 : 1;
	float s = b[k] >= a[k] ? 1.0f : -1.0f;
	/* along distance of the pixel centre before d0 - 0.5 */
	float off = (floorf(a[k] + s * (d0 - 0.5f)) + 0.5f - a[k]) * s;
	float dc, full0 = -1, full1 = -1;

	if (s < 0)
		off = (ceilf(a[k] + s * (d0 - 0.5f)) - 0.5f - a[k]) * s;
	for (dc = off; dc < d1 + 0.5f; dc += 1.0f) {
		float cov = MIN2(dc + 0.5f, d1) - MAX2(dc - 0.5f, d0);

		if (cov <= 0.0f)
			continue;
		if (cov >= 1.0f) {
			if (full0 < 0)
				full0 = dc - 0.5f;
			full1 = dc + 0.5f;
			continue;
		}
		smooth_strip(ctx, a, b, pv, len, dc - 0.5f, dc + 0.5f, cov);
	}
	if (full0 >= -0.5f)
		smooth_strip(ctx, a, b, pv, len, full0, full1, 1.0f);
}

static void
swtnl_points(struct gl_context *ctx, GLuint first, GLuint last)
{
	struct vertex_buffer *vb = &TNL_CONTEXT(ctx)->vb;
	GLuint i;

	for (i = first; i < last; i++) {
		GLuint e = vb->Elts ? vb->Elts[i] : i;

		if (!vb->ClipMask[e])
			swtnl_point_v(ctx, _tnl_get_vertex(ctx, e));
	}
}

/* the line a..b, pv the flat shading provoking vertex or NULL */
static void
swtnl_line_v(struct gl_context *ctx, const float *a, const float *b,
	     const float *pv)
{
	struct nv04_context *nv04 = to_nv04_context(ctx);
	int n = TNL_CONTEXT(ctx)->clipspace.vertex_size / 4;
	float dx = b[0] - a[0], dy = b[1] - a[1];
	float len = MAX2(fabsf(dx), fabsf(dy));
	unsigned npix = (unsigned)(len + 0.5f), i, j, k;
	float sa[NV04_VERTEX_DWORDS], sb[NV04_VERTEX_DWORDS];
	float ha[NV04_VERTEX_DWORDS], hb[NV04_VERTEX_DWORDS];

	if (len == 0.0f)
		return;
	if (ctx->Line.SmoothFlag && !ctx->Line.StippleFlag) {
		swtnl_line_quad(ctx, a, b, pv);
		return;
	}
	if (ctx->Line.SmoothFlag) {
		/* stipple runs over the continuous distance, box filtered */
		float d0;

		for (d0 = 0; d0 < len; ) {
			unsigned bit = (ctx->Line.StipplePattern >>
					((nv04->stipple / ctx->Line.StippleFactor) & 15)) & 1;
			float d1 = d0;

			while (d1 < len &&
			       ((ctx->Line.StipplePattern >>
				 ((nv04->stipple / ctx->Line.StippleFactor) & 15)) & 1) == bit) {
				d1 += 1.0f;
				nv04->stipple++;
			}
			if (bit)
				swtnl_smooth_run(ctx, a, b, pv, len, d0,
						 MIN2(d1, len));
			d0 = d1;
		}
		return;
	}

	/* aliased lines cover the pixel centres in [start, end) along the major
	 * axis: an eighth pixel back keeps a centre on the start inside the
	 * quad and one on the end outside, on a 1/8 or 1/16 subpixel grid */
	if (!ctx->Line.SmoothFlag) {
		k = fabsf(dx) >= fabsf(dy) ? 0 : 1;
		memcpy(ha, a, n * 4);
		memcpy(hb, b, n * 4);
		ha[k] -= copysignf(0.125f, k ? dy : dx);
		hb[k] -= copysignf(0.125f, k ? dy : dx);
		a = ha;
		b = hb;
	}
	if (!npix)
		return;
	if (!ctx->Line.StippleFlag) {
		swtnl_line_quad(ctx, a, b, pv);
		return;
	}

	/* stipple: one quad per run of set pattern bits along the major axis */
	for (i = 0; i < npix; i = j) {
		unsigned bit = (ctx->Line.StipplePattern >>
				((nv04->stipple / ctx->Line.StippleFactor) & 15)) & 1;

		for (j = i; j < npix; j++, nv04->stipple++)
			if (((ctx->Line.StipplePattern >>
			      ((nv04->stipple / ctx->Line.StippleFactor) & 15)) & 1) != bit)
				break;
		if (!bit)
			continue;
		lerp_vertex(sa, a, b, (float)i / npix, n);
		lerp_vertex(sb, a, b, (float)j / npix, n);
		swtnl_line_quad(ctx, sa, sb, pv);
	}
}

static void
swtnl_line(struct gl_context *ctx, GLuint v1, GLuint v2)
{
	const float *a = _tnl_get_vertex(ctx, v1), *b = _tnl_get_vertex(ctx, v2);

	swtnl_line_v(ctx, a, b, ctx->Light.ShadeModel != GL_FLAT ? NULL :
		     ctx->Light.ProvokingVertex == GL_FIRST_VERTEX_CONVENTION ?
		     a : b);
}

/* NV03: a vertex is its slot word then ARGB and x y z rhw s t from TNL; the
 * vertex is stored in slot [3:0] of its word, a word naming three slots
 * [3:0], [7:4], [11:8] draws them (vendor 0x000, 0x001, 0x102); a degenerate
 * word only stores (hw verified with tools/nv03-3dtest).  The 16 slots cache TNL vertices within a pipeline run so strips
 * and fans send one vertex per triangle. */
/* one 8 dword record from TNL vertex data f[] (x y z rhw, ARGB, s t, fog),
 * position and z possibly replaced */
static inline void
nv03_record(struct gl_context *ctx, struct nouveau_pushbuf *push,
	    const float *f, uint32_t word, uint32_t c, float x, float y,
	    float z, float ds, float dt)
{
	struct nv04_context *nv04 = to_nv04_context(ctx);

	switch (nv04->nv03_env) {
	case NV03_ENV_WHITE:
		c = 0xffffffff;
		break;
	case NV03_ENV_WHITE_RGB:
		c |= 0x00ffffff;
		break;
	case NV03_ENV_OPAQUE:
		c |= 0xff000000;
		break;
	}

	/* fog byte = 255 - 255 * fog factor (vendor), 0 is unfogged */
	if (ctx->Fog.Enabled)
		word |= (uint32_t)(255.0f - CLAMP(f[7], 0.0f, 1.0f) * 255.0f)
			<< NV03_D3D_TLVERTEX_FOG__SHIFT;

	PUSH_DATA (push, word);
	PUSH_DATA (push, c);
	PUSH_DATAf(push, x);
	PUSH_DATAf(push, y);
	PUSH_DATAf(push, z);
	PUSH_DATAf(push, f[3]);
	PUSH_DATAf(push, f[5] + nv04->nv03_texbias - ds);
	PUSH_DATAf(push, f[6] + nv04->nv03_texbias - dt);
}

static inline void
nv03_vertex(struct gl_context *ctx, struct nouveau_pushbuf *push, GLuint i,
	    uint32_t word, const uint32_t *colour, float ds, float dt, float dz)
{
	const float *f = (const float *)_tnl_get_vertex(ctx, i);

	nv03_record(ctx, push, f, word, colour ? *colour : ((const uint32_t *)f)[4],
		    f[0], f[1], CLAMP(f[2] + dz, 0.0f, 1.0f), ds, dt);
}

static bool
nv03_culled(struct gl_context *ctx, const GLuint *v)
{
	const float *a = (const float *)_tnl_get_vertex(ctx, v[0]);
	const float *b = (const float *)_tnl_get_vertex(ctx, v[1]);
	const float *c = (const float *)_tnl_get_vertex(ctx, v[2]);
	float cc = (a[0] - c[0]) * (b[1] - c[1]) - (a[1] - c[1]) * (b[0] - c[0]);
	bool back;

	/* the vendor never sends exactly zero area triangles (nv3ogl.dll
	 * 0x69591a72), they trap in PGRAPH setup */
	if (cc == 0.0f)
		return true;

	if (!ctx->Polygon.CullFlag)
		return false;
	if (ctx->Polygon.CullFaceMode == GL_FRONT_AND_BACK)
		return true;

	/* window system buffers are drawn y flipped */
	back = (cc < 0.0f) ^ _mesa_polygon_get_front_bit(ctx) ^
	       !ctx->DrawBuffer->Name;
	return back == (ctx->Polygon.CullFaceMode == GL_BACK);
}

static int
nv03_find_slot(struct nv04_context *nv04, GLuint v, unsigned busy)
{
	int s;

	for (s = 0; s < 16; s++) {
		if (nv04->nv03_slot[s] == (int)v)
			return s;
	}
	do
		s = nv04->nv03_next++ & 15;
	while (busy & 1 << s);
	nv04->nv03_slot[s] = -1;
	return s | 0x100;
}

/* one triangle of TNL vertices v[0..2] */
static void
nv03_triangle(struct gl_context *ctx, const GLuint *v)
{
	struct nv04_context *nv04 = to_nv04_context(ctx);
	struct nouveau_pushbuf *push = context_push(ctx);
	GLuint count = TNL_CONTEXT(ctx)->vb.Count;
	const uint32_t *flat = NULL;
	unsigned busy = 0, last = 2;
	int s[3], i, n = 0;
	bool uncached = false;
	float ds = 0.0f, dt = 0.0f, dz = 0.0f;
	uint32_t pv;

	if (nv03_culled(ctx, v))
		return;

	if (PUSH_AVAIL(push) < 32 + 4 * NV03_D3D_TLVERTEX_SIZE &&
	    !swtnl_restart(ctx, 0, 0))
		return;

	/* REPEAT coordinates are shifted towards 0 per triangle (vendor) */
	if (nv04->nv03_repeat) {
		const float *a = (const float *)_tnl_get_vertex(ctx, v[0]);
		const float *b = (const float *)_tnl_get_vertex(ctx, v[1]);
		const float *c = (const float *)_tnl_get_vertex(ctx, v[2]);

		ds = floorf(MIN3(a[5], b[5], c[5]));
		dt = floorf(MIN3(a[6], b[6], c[6]));
	}

	/* screen-aligned triangles (all rhw 1, 2D overlays) sample further
	 * along +x/+y: 0.575 (nearest) / 0.8 (bilinear) of the coordinate
	 * gradients (vendor 0x69591edb) */
	if (nv04->nv03_screen_k != 0.0f) {
		const float *a = (const float *)_tnl_get_vertex(ctx, v[0]);
		const float *b = (const float *)_tnl_get_vertex(ctx, v[1]);
		const float *c = (const float *)_tnl_get_vertex(ctx, v[2]);

		if (a[3] == 1.0f && b[3] == 1.0f && c[3] == 1.0f) {
			float ex = a[0] - c[0], ey = a[1] - c[1];
			float fx = b[0] - c[0], fy = b[1] - c[1];
			float cc = ex * fy - ey * fx;

			if (cc != 0.0f) {
				float es = a[5] - c[5], fs = b[5] - c[5];
				float et = a[6] - c[6], ft = b[6] - c[6];

				ds -= nv04->nv03_screen_k *
				      ((es * fy - ey * fs) + (ex * fs - es * fx)) / cc;
				dt -= nv04->nv03_screen_k *
				      ((et * fy - ey * ft) + (ex * ft - et * fx)) / cc;
			}
		}
	}

	/* flat shading puts the provoking colour into all three vertices and a
	 * shift makes the coordinates triangle specific: no slot reuse */
	if (ctx->Light.ShadeModel == GL_FLAT) {
		pv = ((const uint32_t *)_tnl_get_vertex(ctx, v[2]))[4];
		flat = &pv;
	}
	/* polygon offset in software like the vendor and swrast: window depth
	 * units + factor * max depth slope, normalized like the emitted z */
	if (ctx->Polygon.OffsetFill) {
		const float *a = (const float *)_tnl_get_vertex(ctx, v[0]);
		const float *b = (const float *)_tnl_get_vertex(ctx, v[1]);
		const float *c = (const float *)_tnl_get_vertex(ctx, v[2]);
		float ex = a[0] - c[0], ey = a[1] - c[1], ez = a[2] - c[2];
		float fx = b[0] - c[0], fy = b[1] - c[1], fz = b[2] - c[2];
		float cc = ex * fy - ey * fx, max = ctx->DrawBuffer->_DepthMaxF;

		dz = ctx->Polygon.OffsetUnits;
		if (cc * cc > 1e-16f)
			dz += MAX2(fabsf((ey * fz - ez * fy) / cc),
				   fabsf((ez * fx - ex * fz) / cc)) * max *
			      ctx->Polygon.OffsetFactor;
		dz /= max;
	}

	if (flat || ds != 0.0f || dt != 0.0f || dz != 0.0f) {
		uncached = true;
		nv03_invalidate_slots(nv04);
	}

	for (i = 0; i < 3; i++) {
		s[i] = nv03_find_slot(nv04, v[i], busy);
		busy |= 1 << (s[i] & 15);
		if (s[i] & 0x100) {
			n++;
			last = i;
		}
	}
	if (!n)
		n = 1;	/* all resident: resend one to draw */

	/* the slot is the word's [3:0], the records go to 0x1000.. as the vendor
	 * burst (hw verified: records above 0x1080 are dropped) */
	BEGIN_NV04(push, NV03_D3D(TLVERTEX(0)), n * NV03_D3D_TLVERTEX_SIZE);
	for (i = 0; i < 3; i++) {
		int slot = s[i] & 15;

		if (i != last && !(s[i] & 0x100))
			continue;
		if (i == last)
			nv03_vertex(ctx, push, v[i], slot |
				    (s[(i + 1) % 3] & 15) << 4 |
				    (s[(i + 2) % 3] & 15) << 8, flat, ds, dt, dz);
		else
			nv03_vertex(ctx, push, v[i],
				    slot | slot << 4 | slot << 8, flat, ds, dt, dz);
		if (!uncached && v[i] < count)
			nv04->nv03_slot[slot] = v[i];
	}

	/* blend second pass: redraw with the override (vendor 0x695932..) */
	if (nv04->nv03_pass2) {
		BEGIN_NV04(push, NV03_D3D(CONTROL), 1);
		PUSH_DATA (push, (nv04->nv03_ctl & 0x0ffff2ff) | nv04->nv03_pass2);
		BEGIN_NV04(push, NV03_D3D(TLVERTEX(0)), NV03_D3D_TLVERTEX_SIZE);
		nv03_vertex(ctx, push, v[last], (s[last] & 15) |
			    (s[(last + 1) % 3] & 15) << 4 |
			    (s[(last + 2) % 3] & 15) << 8, flat, ds, dt, dz);
		BEGIN_NV04(push, NV03_D3D(CONTROL), 1);
		PUSH_DATA (push, nv04->nv03_ctl);
	}
}

/* NV03 has only the triangle class: the vendor draws points and lines as
 * quads with the sprite words 0x000, 0x001, 0x102, 0x123 (corners
 * (x0,y0) (x1,y0) (x0,y1) (x1,y1), triangles (2,0,1) (3,2,1)) */
static void
nv03_quad(struct gl_context *ctx, const float *va, const float *vb,
	  const float x[4], const float y[4])
{
	static const uint32_t word[4] = { 0x000, 0x001, 0x102, 0x123 };
	struct nv04_context *nv04 = to_nv04_context(ctx);
	struct nouveau_pushbuf *push = context_push(ctx);
	int i;

	if (PUSH_AVAIL(push) < 32 + 4 * NV03_D3D_TLVERTEX_SIZE &&
	    !swtnl_restart(ctx, 0, 0))
		return;
	nv03_invalidate_slots(nv04);

	BEGIN_NV04(push, NV03_D3D(TLVERTEX(0)), 4 * NV03_D3D_TLVERTEX_SIZE);
	for (i = 0; i < 4; i++) {
		const float *f = (i & 1) ? vb : va;

		nv03_record(ctx, push, f, word[i], ((const uint32_t *)f)[4],
			    x[i], y[i], f[2], 0.0f, 0.0f);
	}
}

static void
swtnl_points_nv03(struct gl_context *ctx, GLuint first, GLuint last)
{
	float h = MAX2(ctx->Point.Size, 1.0f) / 2.0f;
	GLuint i;

	for (i = first; i < last; i++) {
		const float *f = (const float *)_tnl_get_vertex(ctx, i);
		const float x[4] = { f[0] - h, f[0] + h, f[0] - h, f[0] + h };
		const float y[4] = { f[1] - h, f[1] - h, f[1] + h, f[1] + h };

		nv03_quad(ctx, f, f, x, y);
	}
}

static void
swtnl_line_nv03(struct gl_context *ctx, GLuint v1, GLuint v2)
{
	const float *a = (const float *)_tnl_get_vertex(ctx, v1);
	const float *b = (const float *)_tnl_get_vertex(ctx, v2);
	float dx = b[0] - a[0], dy = b[1] - a[1];
	float len = sqrtf(dx * dx + dy * dy);
	float w = MAX2(ctx->Line.Width, 1.0f) / 2.0f, nx, ny;

	if (len == 0.0f)
		return;
	nx = -dy / len * w;
	ny = dx / len * w;
	{
		const float x[4] = { a[0] + nx, b[0] + nx, a[0] - nx, b[0] - nx };
		const float y[4] = { a[1] + ny, b[1] + ny, a[1] - ny, b[1] - ny };

		/* flat lines take the provoking (last) colour */
		nv03_quad(ctx, ctx->Light.ShadeModel == GL_FLAT ? b : a, b, x, y);
	}
}

static void
swtnl_triangle_nv03(struct gl_context *ctx, GLuint v1, GLuint v2, GLuint v3)
{
	const GLuint v[3] = { v1, v2, v3 };

	nv03_triangle(ctx, v);
}

static void
swtnl_quad_nv03(struct gl_context *ctx, GLuint v1, GLuint v2, GLuint v3,
		GLuint v4)
{
	const GLuint a[3] = { v1, v2, v4 }, b[3] = { v2, v3, v4 };

	/* split as swrast does, both halves keep the provoking v4 */
	nv03_triangle(ctx, a);
	nv03_triangle(ctx, b);
}

static inline uint32_t
pack_float_bgr(const float *c, uint32_t high)
{
	return high |
	       (uint32_t)(CLAMP(c[0], 0.0f, 1.0f) * 255.0f + 0.5f) << 16 |
	       (uint32_t)(CLAMP(c[1], 0.0f, 1.0f) * 255.0f + 0.5f) << 8 |
	       (uint32_t)(CLAMP(c[2], 0.0f, 1.0f) * 255.0f + 0.5f);
}

/* two-sided lighting: the polygon v[0..n-1] faces back, by the diagonals'
 * cross product in GL window orientation */
static bool
swtnl_back_facing(struct gl_context *ctx, const GLuint *v, int n)
{
	const float *a = _tnl_get_vertex(ctx, v[0]);
	const float *b = _tnl_get_vertex(ctx, v[1]);
	const float *c = _tnl_get_vertex(ctx, v[2]);
	const float *d = _tnl_get_vertex(ctx, v[n - 1]);
	float area = n == 3 ?
		(b[0] - a[0]) * (c[1] - a[1]) - (c[0] - a[0]) * (b[1] - a[1]) :
		(c[0] - a[0]) * (d[1] - b[1]) - (d[0] - b[0]) * (c[1] - a[1]);

	if (to_nv04_context(ctx)->viewport[MAT_SY] < 0)
		area = -area;
	return (area > 0) != (ctx->Polygon.FrontFace == GL_CCW);
}

/* replace the colours of v, a copy of vertex i, by the lighting stage's
 * back face colours */
static void
back_colors(struct gl_context *ctx, float *v, GLuint i)
{
	struct vertex_buffer *vb = &TNL_CONTEXT(ctx)->vb;
	uint32_t c[2];
	const float *col = (const float *)((const char *)vb->BackfaceColorPtr->data +
					   i * vb->BackfaceColorPtr->stride);

	memcpy(c, &v[4], 8);
	c[0] = pack_float_bgr(col, (uint32_t)(CLAMP(col[3], 0.0f, 1.0f) *
					       255.0f + 0.5f) << 24);
	if (vb->BackfaceSecondaryColorPtr)
		c[1] = pack_float_bgr((const float *)
			((const char *)vb->BackfaceSecondaryColorPtr->data +
			 i * vb->BackfaceSecondaryColorPtr->stride),
			c[1] & 0xff000000);
	memcpy(&v[4], c, 8);
}

/* polygon offset in software like the vendor and swrast: units of the
 * minimum resolvable difference + factor * max depth slope, normalized like
 * the emitted z; the engines resolve two depth steps (piglit
 * gl-1.4-polygon-offset), so a unit is two steps */
static float
swtnl_offset(struct gl_context *ctx, const float *a, const float *b,
	     const float *c)
{
	float ex = a[0] - c[0], ey = a[1] - c[1], ez = a[2] - c[2];
	float fx = b[0] - c[0], fy = b[1] - c[1], fz = b[2] - c[2];
	float cc = ex * fy - ey * fx, max = ctx->DrawBuffer->_DepthMaxF;
	float dz = ctx->Polygon.OffsetUnits * 2;

	if (cc * cc > 1e-16f)
		dz += MAX2(fabsf((ey * fz - ez * fy) / cc),
			   fabsf((ez * fx - ex * fz) / cc)) * max *
		      ctx->Polygon.OffsetFactor;
	return dz / max;
}

/* slot of TNL vertex v among nslots; a new slot (not in busy) when the
 * vertex is not resident, *upload set */
static int
swtnl_slot(struct nv04_context *nv04, GLuint v, unsigned nslots,
	   unsigned *busy, bool *upload)
{
	unsigned s;

	for (s = 0; s < nslots; s++) {
		if (nv04->vslot[s] == (int)v) {
			*busy |= 1 << s;
			*upload = false;
			return s;
		}
	}
	do
		s = nv04->vslot_next++ % nslots;
	while (*busy & 1 << s);
	*busy |= 1 << s;
	nv04->vslot[s] = -1;
	*upload = true;
	return s;
}

/* a triangle or quad through the vertex slots: strips and fans upload one
 * vertex per triangle; I0 is the provoking vertex.  Clip vertices are
 * never cached, their TNL indices are reused per clipped polygon. */
static void
swtnl_cached(struct gl_context *ctx, const GLuint *v, int n)
{
	struct nv04_context *nv04 = to_nv04_context(ctx);
	struct nouveau_pushbuf *push = context_push(ctx);
	int vertex_size = TNL_CONTEXT(ctx)->clipspace.vertex_size / 4;
	int multi = nv04->eng3d->oclass == NV04_MULTITEX_TRIANGLE_CLASS;
	unsigned nslots = multi ? 8 : 16, busy = 0, count;
	unsigned s[4];
	bool up;
	int i;

	if (PUSH_AVAIL(push) < 32 + n * (vertex_size + 1) &&
	    !swtnl_restart(ctx, multi, vertex_size))
		return;

	count = TNL_CONTEXT(ctx)->vb.Count;

	/* nothing resident (separate triangles): consecutive slots in one
	 * burst, the slot stride is the vertex size on both objects */
	for (i = 0; i < n; i++) {
		unsigned k;

		for (k = 0; k < nslots; k++)
			if (nv04->vslot[k] == (int)v[i])
				break;
		if (k < nslots)
			break;
	}
	if (i == n) {
		unsigned base = nv04->vslot_next % nslots;

		if (base + n > nslots)
			base = 0;
		nv04->vslot_next = base + n;
		if (multi)
			BEGIN_NV04(push, NV04_MTRI(TLMTVERTEX_SX(base)),
				   n * vertex_size);
		else
			BEGIN_NV04(push, NV04_TTRI(TLVERTEX_SX(base)),
				   n * vertex_size);
		for (i = 0; i < n; i++) {
			s[i] = base + i;
			PUSH_DATAp(push, _tnl_get_vertex(ctx, v[i]), vertex_size);
			nv04->vslot[s[i]] = v[i] < count ? (int)v[i] : -1;
		}
		goto draw;
	}

	for (i = 0; i < n; i++) {
		s[i] = swtnl_slot(nv04, v[i], nslots, &busy, &up);
		if (!up)
			continue;
		if (multi)
			BEGIN_NV04(push, NV04_MTRI(TLMTVERTEX_SX(s[i])),
				   vertex_size);
		else
			BEGIN_NV04(push, NV04_TTRI(TLVERTEX_SX(s[i])),
				   vertex_size);
		PUSH_DATAp(push, _tnl_get_vertex(ctx, v[i]), vertex_size);
		if (v[i] < count)
			nv04->vslot[s[i]] = v[i];
	}

draw:
	if (multi)
		BEGIN_NV04(push, NV04_MTRI(DRAWPRIMITIVE(0)), 1);
	else
		BEGIN_NV04(push, NV04_TTRI(DRAWPRIMITIVE(0)), 1);
	if (n == 3)
		PUSH_DATA (push, s[2] | s[0] << 4 | s[1] << 8 |
				 s[2] << 12 | s[2] << 16 | s[2] << 20);
	else
		PUSH_DATA (push, s[3] | s[0] << 4 | s[1] << 8 |
				 s[3] << 12 | s[1] << 16 | s[2] << 20);
}

static void
swtnl_polygon(struct gl_context *ctx, const GLuint *v, int n, uint32_t draw)
{
	struct vertex_buffer *vb = &TNL_CONTEXT(ctx)->vb;
	bool twoside = ctx->Light.Enabled && ctx->Light.Model.TwoSide &&
		       vb->BackfaceColorPtr;
	bool unfilled = ctx->Polygon.FrontMode != GL_FILL ||
			ctx->Polygon.BackMode != GL_FILL;
	bool back = (twoside || unfilled) && swtnl_back_facing(ctx, v, n);
	GLenum mode = back ? ctx->Polygon.BackMode : ctx->Polygon.FrontMode;
	bool offset = mode == GL_FILL ? ctx->Polygon.OffsetFill :
		      mode == GL_LINE ? ctx->Polygon.OffsetLine :
		      ctx->Polygon.OffsetPoint;
	int vsize = TNL_CONTEXT(ctx)->clipspace.vertex_size / 4;
	float q[4][NV04_VERTEX_DWORDS];
	int i;

	if (ctx->Polygon.CullFlag &&
	    (ctx->Polygon.CullFaceMode == GL_FRONT_AND_BACK ||
	     (unfilled && (ctx->Polygon.CullFaceMode == GL_BACK) == back)))
		return;

	if (!(back && twoside) && !offset && mode == GL_FILL) {
		swtnl_cached(ctx, v, n);
		return;
	}

	for (i = 0; i < n; i++) {
		memcpy(q[i], _tnl_get_vertex(ctx, v[i]), vsize * 4);
		if (back && twoside)
			back_colors(ctx, q[i], v[i]);
	}
	if (offset) {
		float dz = swtnl_offset(ctx, q[0], q[1], q[2]);

		for (i = 0; i < n; i++)
			q[i][2] += dz;
	}

	if (mode == GL_FILL) {
		BEGIN_PRIMITIVE(n);
		for (i = 0; i < n; i++)
			PUSH_DATAp(push, q[i], vertex_size);
		END_PRIMITIVE(draw);
		return;
	}

	/* unfilled: the edges or vertices with their edge flags set */
	for (i = 0; i < n; i++) {
		if (vb->EdgeFlag && !vb->EdgeFlag[v[i]])
			continue;
		if (mode == GL_LINE)
			swtnl_line_v(ctx, q[i], q[(i + 1) % n],
				     ctx->Light.ShadeModel == GL_FLAT ?
				     q[n - 1] : NULL);
		else
			swtnl_point_v(ctx, q[i]);
	}
}

static void
swtnl_triangle(struct gl_context *ctx, GLuint v1, GLuint v2, GLuint v3)
{
	const GLuint v[3] = { v1, v2, v3 };

	swtnl_polygon(ctx, v, 3, 0x102);
}

static void
swtnl_quad(struct gl_context *ctx, GLuint v1, GLuint v2, GLuint v3, GLuint v4)
{
	const GLuint v[4] = { v1, v2, v3, v4 };

	swtnl_polygon(ctx, v, 4, 0x213103);
}

/* TnL initialization. */
/* clipping interpolates the emitted vertex, whose fog factor byte is
 * clamped: interpolate the fog stage's unclamped factor instead, which is
 * exact for linear fog across the eye plane (specular dword 5, byte 3) */
static void
swtnl_interp(struct gl_context *ctx, GLfloat t, GLuint edst, GLuint eout,
	     GLuint ein, GLboolean force_boundary)
{
	struct vertex_buffer *vb = &TNL_CONTEXT(ctx)->vb;
	GLvector4f *fog = vb->AttribPtr[_TNL_ATTRIB_FOG];
	float f;
	uint8_t *v;

	_tnl_interp(ctx, t, edst, eout, ein, force_boundary);
	if (!ctx->Fog.Enabled || !fog || fog->stride != 4 * sizeof(GLfloat))
		return;

	f = LINTERP(t, fog->data[eout][0], fog->data[ein][0]);
	fog->data[edst][0] = f;
	v = (uint8_t *)_tnl_get_vertex(ctx, edst);
	v[5 * 4 + 3] = (uint8_t)(CLAMP(f, 0.0f, 1.0f) * 255.0f + 0.5f);
}

/* projective texture coordinates: the hardware interpolates s, t with
 * rhw, so s/q, t/q with rhw * q interpolate s/q exactly; the other
 * unit's coordinates are divided by q to stay unchanged */
static void
swtnl_build_vertices(struct gl_context *ctx, GLuint start, GLuint end,
		     GLuint newinputs)
{
	TNLcontext *tnl = TNL_CONTEXT(ctx);
	struct vertex_buffer *vb = &tnl->vb;
	int multi = to_nv04_context(ctx)->eng3d->oclass ==
		    NV04_MULTITEX_TRIANGLE_CLASS;
	GLvector4f *tc = NULL;
	GLuint i;

	_tnl_build_vertices(ctx, start, end, newinputs);

	if (ctx->Texture.Unit[0]._Current &&
	    vb->AttribPtr[_TNL_ATTRIB_TEX0]->size == 4)
		tc = vb->AttribPtr[_TNL_ATTRIB_TEX0];
	else if (multi && ctx->Texture.Unit[1]._Current &&
		 vb->AttribPtr[_TNL_ATTRIB_TEX1]->size == 4)
		tc = vb->AttribPtr[_TNL_ATTRIB_TEX1];
	if (!tc)
		return;

	for (i = start; i < end; i++) {
		float q = ((const float *)((const char *)tc->data +
					   i * tc->stride))[3];
		float *v = (float *)_tnl_get_vertex(ctx, i);

		if (q == 1.0f || q == 0.0f)
			continue;
		v[3] *= q;
		v[6] /= q;
		v[7] /= q;
		if (multi) {
			v[8] /= q;
			v[9] /= q;
		}
	}
}

static void
swtnl_install_hooks(struct gl_context *ctx)
{
	TNLcontext *tnl = TNL_CONTEXT(ctx);

	tnl->Driver.Render.Interp = context_chipset(ctx) < 0x04 ? _tnl_interp :
				    swtnl_interp;
	tnl->Driver.Render.CopyPV = _tnl_copy_pv;
	tnl->Driver.Render.ClippedPolygon = _tnl_RenderClippedPolygon;
	tnl->Driver.Render.ClippedLine = _tnl_RenderClippedLine;
	tnl->Driver.Render.BuildVertices = context_chipset(ctx) < 0x04 ?
		_tnl_build_vertices : swtnl_build_vertices;

	tnl->Driver.Render.Start = swtnl_start;
	tnl->Driver.Render.Finish = swtnl_finish;
	tnl->Driver.Render.PrimitiveNotify = swtnl_primitive;
	tnl->Driver.Render.ResetLineStipple = swtnl_reset_stipple;

	tnl->Driver.Render.Points = swtnl_points;
	tnl->Driver.Render.Line = swtnl_line;
	tnl->Driver.Render.Triangle = swtnl_triangle;
	tnl->Driver.Render.Quad = swtnl_quad;
	if (context_chipset(ctx) < 0x04) {
		tnl->Driver.Render.Triangle = swtnl_triangle_nv03;
		tnl->Driver.Render.Quad = swtnl_quad_nv03;
		tnl->Driver.Render.Points = swtnl_points_nv03;
		tnl->Driver.Render.Line = swtnl_line_nv03;
	}
	tnl->Driver.Render.PrimTabVerts = _tnl_render_tab_verts;
	tnl->Driver.Render.PrimTabElts = _tnl_render_tab_elts;
	tnl->Driver.Render.Multipass = NULL;
}

void
nv04_render_init(struct gl_context *ctx)
{
	TNLcontext *tnl = TNL_CONTEXT(ctx);

	tnl->Driver.RunPipeline = _tnl_run_pipeline;
	_swsetup_CreateContext(ctx);
	swtnl_install_hooks(ctx);

	_tnl_need_projected_coords(ctx, GL_TRUE);
	_tnl_init_vertices(ctx, tnl->vb.Size,
			   NUM_VERTEX_ATTRS * 4 * sizeof(GLfloat));
	_tnl_allow_pixel_fog(ctx, GL_FALSE);
}

void
nv04_render_destroy(struct gl_context *ctx)
{
	_swsetup_DestroyContext(ctx);
}
