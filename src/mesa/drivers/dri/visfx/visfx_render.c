// SPDX-License-Identifier: MIT
/*
 * HP VISUALIZE-FX5/FX10 primitives on the card
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * tnl stages: object space with the 0xc80340 matrix (tnl), Mesa's window space (draw); fixed
 * vertex formats as attribute packets or retargeter slots; the depth DrawPixels stream.
 */
#include <stdlib.h>

#include "main/framebuffer.h"
#include "main/image.h"
#include "main/macros.h"
#include "main/pack.h"
#include "main/stencil.h"
#include "main/viewport.h"
#include "math/m_matrix.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"

#include "visfx_context.h"

/* [drawable+0x178] y direction (inferred -1); own surfaces have the origin 0 */
#define VISFX_YDIR		-1.0f
/* HP's drawable +0x170 / +0x174 sub-pixel offsets of the window translation (gl-min-draw.md 6) */
#define VISFX_BIAS_X		-0.5f
#define VISFX_BIAS_Y		0.5f

/* fixed vertex formats: retargeter tables of lib35acda30.2 (gl-left.md, verified) */
struct visfx_rt_format {
	uint8_t idx;			/* format id 0x40000000 | idx */
	uint8_t wpp, vpp, cost;		/* words / vertices per packet, retargeterAlloc cost */
	uint8_t wpv, tex, color;	/* words and components per vertex */
	bool packed;			/* colour as one 4ub word */
	uint8_t normal, pos;
	bool fill;			/* program fields default missing components */
	uint8_t nprog;
	const uint32_t *prog;		/* per vertex word destinations, then end / interlock / begin */
	const char *name;
};

#include "visfx_rt_tables.h"

/*
 * The fewest words per vertex (packed 4ub colours, 8 bit channels as the frame buffer);
 * lit: the lighting result replaces the vertex colour (no colour material), any colour layout
 */
static const struct visfx_rt_format *visfx_fmt_select(const struct gl_context *ctx, bool tex,
						      unsigned pos, bool normal, bool lit)
{
	const unsigned color = tex || ctx->Color.AlphaEnabled || (ctx->Color.BlendEnabled & 1) ? 4 : 3;
	const bool packed = visfx_has(visfx_context((struct gl_context *)ctx), VISFX_F_PACKED);
	const struct visfx_rt_format *best = NULL;
	unsigned i;

	for (i = 0; i < ARRAY_SIZE(visfx_rt_formats); i++) {
		const struct visfx_rt_format *f = &visfx_rt_formats[i];

		if ((!lit && f->color != color) || (normal && !f->normal) ||
		    f->tex != (tex ? 4 : 0) || f->pos != (tex ? 4 : pos) || (f->packed && !packed))
			continue;
		if (!best || f->wpv < best->wpv)
			best = f;
	}
	return best;
}

/* per vertex materials (glMaterial inside Begin / End) */
static bool visfx_vb_materials(struct gl_context *ctx)
{
	const struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
	unsigned a;

	for (a = _TNL_FIRST_MAT; a <= _TNL_LAST_MAT; a++)
		if (VB->AttribPtr[a] && VB->AttribPtr[a]->stride)
			return true;
	return false;
}

/* words of a primitive: begin, end and the vertices as attribute packets or slot packets */
static uint64_t visfx_prim_dw(const struct visfx_rt_format *f, bool rt, unsigned count)
{
	if (rt)
		return 4 + 10 + DIV_ROUND_UP(count, f->vpp) + (uint64_t)count * f->wpv;
	return 4 + 10 + (uint64_t)count * (f->wpv + !!f->tex + !!f->color + !!f->normal + 1);
}

static const GLfloat *visfx_attr(const GLvector4f *v, GLuint i)
{
	return (const GLfloat *)((uintptr_t)v->data + (uintptr_t)i * v->stride);
}

/* shadowed state of n <= 16 floats */
static void visfx_state_floats(struct visfx_context *vctx, uint32_t reg, const GLfloat *f,
			       unsigned n)
{
	uint32_t w[16];
	unsigned i;

	for (i = 0; i < n; i++)
		w[i] = visfx_fui(f[i]);
	visfx_state(vctx, VISFX_PKT(n, reg), w, false);
}

/* an attribute widened to 4 components with GL's defaults */
static void visfx_attr4(const GLvector4f *v, GLuint i, GLfloat out[4])
{
	const GLfloat *a = visfx_attr(v, i);

	out[0] = a[0];
	out[1] = v->size > 1 ? a[1] : 0.0f;
	out[2] = v->size > 2 ? a[2] : 0.0f;
	out[3] = v->size > 3 ? a[3] : 1.0f;
}

/* window space: GL window coordinates, homogeneous for perspective texturing */
static void visfx_win_position(const struct vertex_buffer *VB, GLuint i, const GLfloat scale[3],
			       const GLfloat translate[3], bool homogeneous, GLfloat p[4])
{
	const GLfloat *ndc = visfx_attr(VB->NdcPtr, i);
	const GLfloat w = homogeneous ? visfx_attr(VB->ClipPtr, i)[3] : 1.0f;

	p[0] = (ndc[0] * scale[0] + translate[0]) * w;
	p[1] = (ndc[1] * scale[1] + translate[1]) * w;
	p[2] = (ndc[2] * scale[2] + translate[2]) * w;
	p[3] = w;
}

/* one vertex in program order: texcoord, colour, normal, position; packets of their own unless rt */
static void visfx_emit_vertex(struct visfx_context *vctx, const struct vertex_buffer *VB,
			      const struct visfx_rt_format *f, bool win, bool rt,
			      const GLfloat scale[3], const GLfloat translate[3], GLuint i)
{
	GLfloat v[4][4];
	const uint32_t regs[4] = { VISFX_GA_TEX4, f->color == 4 ? VISFX_GA_RGBA : VISFX_GA_RGB,
				   VISFX_GA_NORMAL, f->pos == 4 ? VISFX_GA_POS4 : VISFX_GA_POS3 };
	const unsigned n[4] = { f->tex, f->packed ? 0 : f->color, f->normal, f->pos == 4 ? 4 : 3 };
	unsigned a, k;

	if (f->tex)
		visfx_attr4(VB->AttribPtr[_TNL_ATTRIB_TEX0], i, v[0]);
	if (f->color) {
		visfx_attr4(VB->AttribPtr[_TNL_ATTRIB_COLOR0], i, v[1]);
		if (VB->AttribPtr[_TNL_ATTRIB_COLOR0]->size < 4)
			v[1][3] = 1.0f;
	}
	if (f->normal)
		visfx_attr4(VB->AttribPtr[_TNL_ATTRIB_NORMAL], i, v[2]);
	if (win)
		visfx_win_position(VB, i, scale, translate, f->pos == 4, v[3]);
	else
		visfx_attr4(VB->AttribPtr[_TNL_ATTRIB_POS], i, v[3]);
	for (a = 0; a < 4; a++) {
		if (a == 1 && f->packed) {
			GLubyte c[4];

			for (k = 0; k < 4; k++)
				UNCLAMPED_FLOAT_TO_UBYTE(c[k], v[1][k]);
			if (!rt)
				visfx_out(vctx, VISFX_PKT(1, f->color == 4 ? VISFX_GA_PACKED_RGBA
									   : VISFX_GA_PACKED_RGB));
			visfx_out(vctx, (uint32_t)c[0] << 24 | (uint32_t)c[1] << 16 |
					(uint32_t)c[2] << 8 | (f->color == 4 ? c[3] : 0));
		}
		if (!n[a])
			continue;
		if (!rt)
			visfx_out(vctx, VISFX_PKT(n[a], regs[a]));
		for (k = 0; k < n[a]; k++)
			visfx_out(vctx, visfx_fui(v[a][k]));
	}
}

/*
 * legoInitRetargeter (misc-final.md): the default program of the 9th unit and the default
 * components (t, r, q, z; material scalars of RGBA visuals) for fill fields
 */
#define VISFX_RT_DEFAULTS_DW	(3 + 12 * 2)

static void visfx_rt_defaults(struct visfx_context *vctx)
{
	/* bits 31..28 of these words are stack garbage in HP's code: written as 0 */
	static const uint32_t prog9[2] = { 0x00028c10, 0x00628c11 };
	static const uint32_t dst[6] = { 0x00328c11, 0x00328c12, 0x00328c13, 0x00328882,
					 0x0032030c, 0x0032034c };
	static const float def[6] = { 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f };
	unsigned k;

	visfx_state(vctx, VISFX_PKT(2, VISFX_RT_PROG(VISFX_RT_SLOTS)), prog9, false);
	/* pow(1/512, 1e6) for the material scalars underflows to 0.0 */
	for (k = 0; k < 6; k++) {
		visfx_state1(vctx, VISFX_RT_DEFAULT_DST(k), dst[k]);
		visfx_state1(vctx, VISFX_RT_DEFAULT_VAL(k), visfx_fui(def[k]));
	}
}

static const struct visfx_rt_format *visfx_rt_by_idx(int idx)
{
	unsigned i;

	if (idx == visfx_rt_pixel_format.idx)
		return &visfx_rt_pixel_format;
	for (i = 0; i < ARRAY_SIZE(visfx_rt_formats); i++)
		if (visfx_rt_formats[i].idx == idx)
			return &visfx_rt_formats[i];
	return NULL;
}

/*
 * The first of the consecutive units holding f's program, loaded into a ring as HP's
 * allocator does (wraps to unit 0, overwritten programs are gone); room reserved by the caller.
 */
static unsigned visfx_rt_unit(struct visfx_context *vctx, const struct visfx_rt_format *f)
{
	unsigned n, start;

	for (n = 0; n < VISFX_RT_SLOTS; n++)
		if (vctx->rt_owner[n] == f->idx)
			return n;
	start = vctx->rt_next + f->cost > VISFX_RT_SLOTS ? 0 : vctx->rt_next;
	for (n = 0; n < VISFX_RT_SLOTS; n++) {
		const struct visfx_rt_format *o = vctx->rt_owner[n] >= 0 ? visfx_rt_by_idx(vctx->rt_owner[n])
									  : NULL;

		if (o && n < start + f->cost && start < n + o->cost) {
			vctx->rt_owner[n] = -1;
			visfx_shadow_forget(vctx, VISFX_RT_PROG(n));
		}
	}
	visfx_state(vctx, VISFX_PKT(f->nprog, VISFX_RT_PROG(start)), f->prog, true);
	vctx->rt_owner[start] = f->idx;
	vctx->rt_next = start + f->cost;
	return start;
}

/* rt: vertex packets to the input of retargeter unit rt_unit, else attribute packets */
static void visfx_emit_prim(struct visfx_context *vctx, const struct vertex_buffer *VB,
			    const struct visfx_rt_format *f, const struct _mesa_prim *prim, bool win,
			    bool rt, unsigned rt_unit, const GLfloat scale[3], const GLfloat translate[3])
{
	GLuint i, j;

	visfx_prim_state(vctx, prim->mode);
	visfx_reg(vctx, VISFX_GA_PRIM, prim->mode);
	for (i = prim->start; i < prim->start + prim->count; i += rt ? f->vpp : 1) {
		const GLuint nv = rt ? MIN2(f->vpp, prim->start + prim->count - i) : 1;

		if (rt)
			visfx_out(vctx, VISFX_PKT(nv * f->wpv, VISFX_RT_INPUT(rt_unit)));
		for (j = i; j < i + nv; j++)
			visfx_emit_vertex(vctx, VB, f, win, rt, scale, translate,
					  VB->Elts ? VB->Elts[j] : j);
	}
	visfx_reg(vctx, VISFX_GA_END, VISFX_GA_END_WORD);
}

/* column major m = a * b */
static void visfx_matmul(GLfloat m[16], const GLfloat a[16], const GLfloat b[16])
{
	unsigned r, c, k;

	for (c = 0; c < 4; c++)
		for (r = 0; r < 4; r++) {
			GLfloat s = 0.0f;

			for (k = 0; k < 4; k++)
				s += a[4 * k + r] * b[4 * c + k];
			m[4 * c + r] = s;
		}
}

/* V of _hpPcm_validateNdcWcGa: GL viewport and depth range into card window space */
static void visfx_viewport_matrix(struct gl_context *ctx, GLfloat V[16])
{
	const struct gl_viewport_attrib *vp = &ctx->ViewportArray[0];
	const GLfloat zmax = visfx_context(ctx)->zmax;
	unsigned i;

	for (i = 0; i < 16; i++)
		V[i] = i % 5 ? 0.0f : 1.0f;
	V[0] = 0.5f * vp->Width;
	V[12] = vp->X + 0.5f * vp->Width + VISFX_BIAS_X;
	V[5] = VISFX_YDIR * 0.5f * vp->Height;
	V[13] = VISFX_YDIR * (vp->Y + 0.5f * vp->Height) + VISFX_BIAS_Y;
	V[10] = 0.5f * zmax * (vp->Far - vp->Near);
	V[14] = 0.5f * zmax * (vp->Far + vp->Near);
}

/* GL window coordinates (z in [0, 1]) into card window space */
static void visfx_window_matrix(GLfloat W[16], GLfloat zmax)
{
	unsigned i;

	for (i = 0; i < 16; i++)
		W[i] = i % 5 ? 0.0f : 1.0f;
	W[5] = VISFX_YDIR;
	W[12] = VISFX_BIAS_X;
	W[13] = VISFX_BIAS_Y;
	W[10] = zmax;
}

#define VISFX_XFORM_DW	(16 * 2 + 6 + 3 + 2 * 17 + 3 + 5 + 2 + 2)

/*
 * legoSetupHardwareAccess (gl-buffers.md): colour descriptor D as the 2D destination
 * (format 0: D & ~3 plus 0xa008a0), origin at the bottom row; Z words per buffer record
 */
static void visfx_emit_binding(struct visfx_context *vctx, struct visfx_renderbuffer *const *t,
			       unsigned n, struct visfx_renderbuffer *ds)
{
	const struct visfx_renderbuffer *target = t[0];
	const uint32_t d = target->bo->bmap, origin = (target->base.Base.Height - 1) << 16;
	uint32_t z[5];
	unsigned k;

	/* ctx+0x170: the 3D fragment path command word (gl-min-draw.md section 5) */
	visfx_state1(vctx, VISFX_CMD, VISFX_CMD_3D | VISFX_CMD_EXTRA_BUFFERS(n - 1));
	/* legoUpdateBufferDrawBuffer: further buffers at page distances to the first (inferred for 3D) */
	for (k = 1; k < n; k++)
		visfx_state1(vctx, VISFX_BUF_DISTANCE(k), visfx_buf_distance(t[k], target));
	visfx_state1(vctx, VISFX_SRC_FMT, target->bo->fmt << 24);
	visfx_state1(vctx, VISFX_REG_9211E8, 0);
	if (!((d >> 2) & 7)) {
		visfx_state1(vctx, VISFX_DST_BMAP, d & ~3u);
		visfx_state1(vctx, VISFX_DST_DESC, d);
	} else {
		visfx_state1(vctx, VISFX_DST_BMAP, d);
		visfx_state1(vctx, VISFX_SRC_BMAP, d);
	}
	visfx_state1(vctx, VISFX_FRAG_SRC, vctx->frag_src);
	visfx_state1(vctx, VISFX_PIX_OFFSET, origin);
	visfx_state1(vctx, VISFX_ORIGIN3D, origin);
	/* HP derives the Z words, depth range and matrix z from one zmax (gl-min-draw.md) */
	vctx->zmax = ds ? VISFX_ZMAX : 1.0f;
	visfx_state1(vctx, VISFX_INIT_ZMAX, ds ? 0xffffff00 : 0x100);
	if (!ds)
		visfx_state1(vctx, VISFX_ZCLEAR, 0x100);
	/* record word 1 as the Z descriptor of all five records, 0x921108 the clear word */
	if (ds) {
		/* fast clear words 0 as HP's init; the Z surface itself through 0x92113c */
		for (k = 0; k < 5; k++)
			z[k] = 0;
		visfx_state(vctx, VISFX_PKT(5, VISFX_ZBUF(0)), z, false);
		visfx_reg(vctx, VISFX_REG_9211E8, 0);
		visfx_reg(vctx, VISFX_ZBIND, ds->bo->bmap);
		vctx->z_bound = true;
		visfx_state1(vctx, VISFX_ZCLEAR,
			     VISFX_ZWORD((uint32_t)(vctx->ctx.Depth.Clear * 16777215.0 + 0.5),
					 vctx->ctx.Stencil.Clear & 0xf));
	}
}

/*
 * Window setup and transform of a batch (gl-xform.md sections 1, 2, 5):
 * 0xc80340 object to window, 0xc802c0 modelview (texgen eye planes are host transformed).
 */
static void visfx_emit_xform(struct visfx_context *vctx, struct visfx_renderbuffer *target,
			     const GLfloat *obj_to_win, const GLfloat *mv)
{
	struct gl_context *ctx = &vctx->ctx;
	const struct gl_viewport_attrib *vp = &ctx->ViewportArray[0];
	const GLfloat bw = target->base.Base.Width, bh = target->base.Base.Height;
	const GLfloat x0 = CLAMP(vp->X, 0.0f, bw), y0 = CLAMP(vp->Y, 0.0f, bh);
	const GLfloat x1 = CLAMP(vp->X + vp->Width, 0.0f, bw), y1 = CLAMP(vp->Y + vp->Height, 0.0f, bh);
	/* the viewport clamped to the buffer as x min / max, y min / max negated, pixel centres */
	const GLfloat box[4] = { x0 - 0.5f, x1 - 0.5f, 0.5f - y1, 0.5f - y0 };
	const GLfloat zr[2] = { vctx->zmax * vp->Near, vctx->zmax * vp->Far };

	static const uint32_t clip_open[2] = { 0, VISFX_CLIP_OPEN_MAX };

	/* 2D clip extents fully open as legoWindowSetup */
	visfx_state(vctx, VISFX_PKT(2, VISFX_CLIP_MIN), clip_open, false);
	visfx_state_floats(vctx, VISFX_GA_MATRIX_A, obj_to_win, 16);
	visfx_state_floats(vctx, VISFX_GA_MATRIX_B, mv, 16);
	visfx_state_floats(vctx, VISFX_GA_DEPTH_RANGE, zr, 2);
	visfx_state_floats(vctx, VISFX_GA_VIEWPORT, box, 4);
	visfx_state1(vctx, VISFX_GA_LIGHT_FOG, vctx->hw.light_fog);
	/* inferred: per buffer plane mask ctx+0x1a4 taken as all planes */
	visfx_state1(vctx, VISFX_GL_CMASK, vctx->hw.cmask);
}

/* the vertex buffer on the card; false: tnl / swrast draw it */
static bool visfx_hw_draw(struct gl_context *ctx, bool win)
{
	static const GLfloat ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	struct visfx_context *vctx = visfx_context(ctx);
	struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	const bool tex = ctx->Texture._MaxEnabledTexImageUnit >= 0;
	const bool rt = visfx_has(vctx, VISFX_F_RETARGET);
	const bool lit = !win && ctx->Light.Enabled;
	struct visfx_renderbuffer *t[VISFX_MAX_TARGETS], *target, *ds;
	const struct visfx_rt_format *f;
	bool sphere;
	GLfloat scale[3] = { 0 }, translate[3] = { 0 }, m[16], V[16];
	uint64_t total;
	unsigned p, unit, nt, k;

	vctx->texgen_hw = !win && tex ? ctx->Texture.FixedFuncUnit[0].TexGenEnabled : 0;
	sphere = visfx_tex_sphere_bits(ctx) != 0;
	f = visfx_fmt_select(ctx, tex, win || VB->AttribPtr[_TNL_ATTRIB_POS]->size <= 3 ? 3 : 4,
			     lit || sphere, lit && !ctx->Light.ColorMaterialEnabled);
	if (!f)
		return false;
	total = visfx_state_emit_dw() + VISFX_XFORM_DW + visfx_tex_emit_dw(ctx) + 1 + f->nprog +
		VISFX_RT_DEFAULTS_DW + (win ? 0 : visfx_light_dw());
	for (p = 0; p < VB->PrimitiveCount; p++) {
		const struct _mesa_prim *prim = &VB->Primitive[p];

		/* loops continued across vertex buffers close in software */
		if (prim->mode > GL_POLYGON ||
		    (prim->mode == GL_LINE_LOOP && (!prim->begin || !prim->end)))
			return false;
		total += visfx_prim_dw(f, rt, prim->count);
	}
	if (total > vctx->max_dw)
		return false;
	nt = visfx_fb_card_targets(vctx, fb, t);
	ds = visfx_fb_card_ds(vctx, fb);
	if (!nt)
		return false;
	target = t[0];
	for (k = 0; k < nt; k++) {
		visfx_rb_make_real(vctx, t[k]);
		visfx_rb_push(vctx, t[k]);
	}
	visfx_rb_make_real(vctx, ds);
	visfx_rb_z_paint(vctx, ds);
	visfx_rb_push(vctx, ds);
	if (tex && !visfx_tex_prepare(vctx))
		return false;
	if (!visfx_cmd_space(vctx, total))
		return false;

	visfx_state_compute(ctx, &vctx->hw, !win && ctx->Fog.Enabled, ds != NULL, tex);
	vctx->frag_src = tex ? visfx_tex_frag_word(ctx) : VISFX_FRAG_SRC_DEFAULT;
	if (lit)
		visfx_light_bits(ctx, &vctx->hw);
	if (!win)
		vctx->hw.rast |= visfx_clip_rast_bits(ctx);
	visfx_state_emit(vctx);
	visfx_emit_binding(vctx, t, nt, ds);
	if (win) {
		_mesa_get_viewport_xform(ctx, 0, scale, translate);
		visfx_window_matrix(m, vctx->zmax);
		visfx_emit_xform(vctx, target, m, ident);
		visfx_tex_emit(vctx, ident);
	} else {
		visfx_viewport_matrix(ctx, V);
		visfx_matmul(m, V, ctx->_ModelProjectMatrix.m);
		visfx_emit_xform(vctx, target, m, ctx->ModelviewMatrixStack.Top->m);
		if (lit)
			visfx_light_emit(vctx);
		if (lit || sphere)
			visfx_normal_matrix_emit(vctx);
		visfx_clip_planes_emit(vctx);
		visfx_tex_emit(vctx, ctx->TextureMatrixStack[0].Top->m);
	}
	if (rt)
		visfx_rt_defaults(vctx);
	unit = rt ? visfx_rt_unit(vctx, f) : 0;
	for (p = 0; p < VB->PrimitiveCount; p++)
		if (VB->Primitive[p].count)
			visfx_emit_prim(vctx, VB, f, &VB->Primitive[p], win, rt, unit, scale, translate);
	for (k = 0; k < nt; k++) {
		const gl_buffer_index b = fb->_ColorDrawBufferIndexes[k];

		visfx_rb_card_drawn(t[k]);
		if (t[k]->winsys && visfx_is_front(b))
			vctx->front_dirty = true;
	}
	if (ds && ((ctx->Depth.Test && ctx->Depth.Mask) || _mesa_stencil_is_enabled(ctx)))
		visfx_rb_card_drawn(ds);
	return true;
}

/* GL_DEPTH_COMPONENT pixels: frame of a chunk (state, binding, program, colour) and words per pixel */
#define VISFX_DEPTHPIX_TAIL_DW	4
#define VISFX_DEPTHPIX_DW	5

static unsigned visfx_depthpix_setup_dw(void)
{
	return visfx_state_emit_dw() + VISFX_XFORM_DW + VISFX_RT_DEFAULTS_DW + 1 +
	       visfx_rt_pixel_format.nprog + 5 + 2;
}

/* output rows [r0, r1) of source row j as swrast's compute_zoomed_bounds, clipped; 0: none */
static unsigned visfx_zoom_rows(const struct gl_context *ctx, GLint y, GLint j, GLint *r0, GLint *r1)
{
	const struct gl_framebuffer *fb = ctx->DrawBuffer;
	GLint a = y + (GLint)(j * ctx->Pixel.ZoomY), b = y + (GLint)((j + 1) * ctx->Pixel.ZoomY);

	if (b < a) {
		const GLint t = a;

		a = b;
		b = t;
	}
	*r0 = CLAMP(a, fb->_Ymin, fb->_Ymax);
	*r1 = CLAMP(b, fb->_Ymin, fb->_Ymax);
	return *r1 - *r0;
}

static void visfx_depthpix_setup(struct visfx_context *vctx, struct visfx_renderbuffer *target,
				 struct visfx_renderbuffer *ds, unsigned *unit)
{
	static const uint32_t clip_open[2] = { 0, VISFX_CLIP_OPEN_MAX };
	struct gl_context *ctx = &vctx->ctx;
	unsigned k;

	visfx_state_compute(ctx, &vctx->hw, false, ds != NULL, false);
	vctx->frag_src = VISFX_FRAG_SRC_DEFAULT;
	visfx_state_emit(vctx);
	visfx_emit_binding(vctx, &target, 1, ds);
	visfx_state(vctx, VISFX_PKT(2, VISFX_CLIP_MIN), clip_open, false);
	visfx_state1(vctx, VISFX_GL_CMASK, vctx->hw.cmask);
	visfx_rt_defaults(vctx);
	*unit = visfx_rt_unit(vctx, &visfx_rt_pixel_format);
	/* the current raster colour (inferred source) for the RGBA fragments */
	visfx_out(vctx, VISFX_PKT(4, VISFX_PIX_FRAG_COLOR));
	for (k = 0; k < 4; k++)
		visfx_out(vctx, visfx_fui(ctx->Current.RasterColor[k]));
	visfx_reg(vctx, VISFX_PIX_RAST_CTRL, 0);
}

static void visfx_depthpix_tail(struct visfx_context *vctx, struct visfx_renderbuffer *target)
{
	const uint32_t d = target->bo->bmap;

	visfx_reg(vctx, VISFX_PIX_RAST_CTRL, vctx->hw.rast_ctrl);
	visfx_reg(vctx, VISFX_DST_BMAP, (d >> 2) & 7 ? d : d & ~3u);
}

/*
 * glDrawPixels(GL_DEPTH_COMPONENT) as legoDrawPixelsPipe / dsmPixelDrawZoomDepthColor: through
 * the index 0 program one 4 word packet per window pixel, row << 16, column << 16, the depth
 * word Z24 << 8 of dsmPixelDrawTransferDepth shifted right by 2, and 6; zoom as swrast
 */
bool visfx_draw_depth_pixels(struct gl_context *ctx, GLint x, GLint y, GLsizei width,
			     GLsizei height, GLenum type, const struct gl_pixelstore_attrib *unpack,
			     const GLvoid *pixels)
{
	struct visfx_context *vctx = visfx_context(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	struct visfx_renderbuffer *target = visfx_renderbuffer(fb->_ColorDrawBuffers[0]);
	struct visfx_renderbuffer *ds = visfx_fb_card_ds(vctx, fb);
	/* primitive only state; the scissor is in the host clip to the draw bounds */
	const unsigned prim_only = VISFX_FB_TWOSIDE | VISFX_FB_CULL | VISFX_FB_UNFILLED |
				   VISFX_FB_STIPPLE | VISFX_FB_SPECULAR | VISFX_FB_POFS_POINT |
				   VISFX_FB_SCISSOR;
	const GLfloat zx = ctx->Pixel.ZoomX;
	unsigned row_dw, per, left = 0, unit = 0;
	uint64_t total = 0;
	GLint c0, c1, c, j, r, r0, r1;
	uint32_t *zrow, hdr = 0;
	GLint *col;
	bool open = false;

	if (!visfx_has(vctx, VISFX_F_DRAWDEPTH) || (vctx->fallback & ~prim_only) ||
	    ctx->Texture._MaxEnabledTexImageUnit >= 0 || ctx->Fog.Enabled || unpack->BufferObj ||
	    !ds || fb->_NumColorDrawBuffers != 1 || !visfx_rb_card(target))
		return false;
	c0 = x;
	c1 = x + (GLint)(width * zx);
	if (c1 < c0) {
		c = c0;
		c0 = c1;
		c1 = c;
	}
	c0 = CLAMP(c0, fb->_Xmin, fb->_Xmax);
	c1 = CLAMP(c1, fb->_Xmin, fb->_Xmax);
	if (c0 == c1 || width <= 0 || height <= 0)
		return true;
	row_dw = VISFX_DEPTHPIX_DW * (unsigned)(c1 - c0);
	if (visfx_depthpix_setup_dw() + row_dw + VISFX_DEPTHPIX_TAIL_DW > vctx->max_dw)
		return false;
	per = (vctx->max_dw - visfx_depthpix_setup_dw() - VISFX_DEPTHPIX_TAIL_DW) / row_dw;
	for (j = 0; j < height; j++)
		total += visfx_zoom_rows(ctx, y, j, &r0, &r1);
	if (!total)
		return true;
	zrow = malloc(sizeof(*zrow) * width);
	col = malloc(sizeof(*col) * (c1 - c0));
	if (!zrow || !col) {
		free(zrow);
		free(col);
		return false;
	}
	/* source column of each window column, unzoom_x of s_zoom.c */
	for (c = c0; c < c1; c++)
		col[c - c0] = CLAMP(x + (GLint)((c + (zx < 0.0f) - x) / zx), x, x + width - 1) - x;

	visfx_rb_make_real(vctx, target);
	visfx_rb_make_real(vctx, ds);
	visfx_rb_z_paint(vctx, ds);
	visfx_rb_push(vctx, target);
	visfx_rb_push(vctx, ds);
	for (j = 0; j < height; j++) {
		if (!visfx_zoom_rows(ctx, y, j, &r0, &r1))
			continue;
		_mesa_unpack_depth_span(ctx, width, GL_UNSIGNED_INT, zrow, 0xffffff, type,
					_mesa_image_address2d(unpack, pixels, width, height,
							      GL_DEPTH_COMPONENT, type, j, 0),
					unpack);
		for (r = r0; r < r1; r++) {
			const uint32_t row = (uint32_t)(target->base.Base.Height - 1 - r) << 16;

			if (!left) {
				const unsigned n = (unsigned)MIN2((uint64_t)per, total);

				if (open)
					visfx_depthpix_tail(vctx, target);
				if (!visfx_cmd_space(vctx, visfx_depthpix_setup_dw() + n * row_dw +
							       VISFX_DEPTHPIX_TAIL_DW))
					goto done;
				visfx_depthpix_setup(vctx, target, ds, &unit);
				hdr = VISFX_PKT(4, VISFX_RT_INPUT(unit));
				left = n;
				open = true;
			}
			for (c = c0; c < c1; c++) {
				visfx_out(vctx, hdr);
				visfx_out(vctx, row);
				visfx_out(vctx, (uint32_t)c << 16);
				visfx_out(vctx, zrow[col[c - c0]] << 6);
				visfx_out(vctx, VISFX_PIX_DEPTH_CMD);
			}
			left--;
			total--;
		}
	}
done:
	if (open) {
		visfx_depthpix_tail(vctx, target);
		visfx_rb_card_drawn(target);
		if ((ctx->Depth.Test && ctx->Depth.Mask) || _mesa_stencil_is_enabled(ctx))
			visfx_rb_card_drawn(ds);
		if (target->winsys && visfx_is_front(fb->_ColorDrawBufferIndexes[0]))
			vctx->front_dirty = true;
	}
	free(zrow);
	free(col);
	return open;
}

/*
 * The card transforms normals by the 0xc80380 matrix with no known normalize / rescale
 * control: GL_NORMALIZE, and GL_RESCALE_NORMAL under a scaling modelview, need Mesa's T&L
 */
static bool visfx_normals_sw(struct gl_context *ctx)
{
	const struct gl_fixedfunc_texture_unit *u = &ctx->Texture.FixedFuncUnit[0];
	const bool sphere = ctx->Texture._MaxEnabledTexImageUnit >= 0 &&
			    (((u->TexGenEnabled & S_BIT) && u->GenS.Mode == GL_SPHERE_MAP) ||
			     ((u->TexGenEnabled & T_BIT) && u->GenT.Mode == GL_SPHERE_MAP));

	if (!ctx->Light.Enabled && !sphere)
		return false;
	return ctx->Transform.Normalize ||
	       (ctx->Transform.RescaleNormals &&
		!_math_matrix_is_length_preserving(ctx->ModelviewMatrixStack.Top));
}

/* object space: lighting, clip planes and texgen on the card where it can do them */
static GLboolean visfx_tnl_stage_run(struct gl_context *ctx, struct tnl_pipeline_stage *stage)
{
	struct visfx_context *vctx = visfx_context(ctx);

	(void)stage;
	if (!visfx_has(vctx, VISFX_F_TNL) || vctx->fallback || !visfx_texgen_hw_ok(ctx) ||
	    visfx_normals_sw(ctx) ||
	    (ctx->Light.Enabled && (!visfx_light_hw_ok(ctx) || visfx_vb_materials(ctx))))
		return GL_TRUE;
	return !visfx_hw_draw(ctx, false);
}

/* window space after Mesa's transform; clipped buffers go through tnl's clipper, fog needs eye distance */
static GLboolean visfx_win_stage_run(struct gl_context *ctx, struct tnl_pipeline_stage *stage)
{
	struct visfx_context *vctx = visfx_context(ctx);
	const struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;

	(void)stage;
	if (!visfx_has(vctx, VISFX_F_DRAW) || vctx->fallback || ctx->Fog.Enabled ||
	    (ctx->Light.Enabled && ctx->Light.Model.TwoSide) || !VB->NdcPtr || VB->ClipOrMask)
		return GL_TRUE;
	return !visfx_hw_draw(ctx, true);
}

static const struct tnl_pipeline_stage visfx_tnl_stage = {
	"visfx object space primitives", NULL, NULL, NULL, NULL, visfx_tnl_stage_run,
};

static const struct tnl_pipeline_stage visfx_win_stage = {
	"visfx window space primitives", NULL, NULL, NULL, NULL, visfx_win_stage_run,
};

static const struct tnl_pipeline_stage *visfx_pipeline[] = {
	&visfx_tnl_stage,
	&_tnl_vertex_transform_stage,
	&_tnl_normal_transform_stage,
	&_tnl_lighting_stage,
	&_tnl_texgen_stage,
	&_tnl_texture_transform_stage,
	&_tnl_point_attenuation_stage,
	&_tnl_vertex_program_stage,
	&_tnl_fog_coordinate_stage,
	&visfx_win_stage,
	&_tnl_render_stage,
	NULL
};

static void visfx_run_pipeline(struct gl_context *ctx)
{
	visfx_prepare_render(visfx_context(ctx));
	_tnl_run_pipeline(ctx);
}

void visfx_init_render(struct gl_context *ctx)
{
	TNLcontext *tnl = TNL_CONTEXT(ctx);

	tnl->Driver.RunPipeline = visfx_run_pipeline;
	_tnl_destroy_pipeline(ctx);
	_tnl_install_pipeline(ctx, visfx_pipeline);
	_swsetup_Wakeup(ctx);
}
