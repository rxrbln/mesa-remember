// SPDX-License-Identifier: MIT
/*
 * HP VISUALIZE-FX5/FX10 primitives on the card
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * tnl stages: object space with the 0xc80340 matrix (tnl), Mesa's window space (draw); fixed
 * vertex formats as attribute packets or retargeter slots; the depth DrawPixels stream.
 */
#include <math.h>
#include <stdlib.h>

#include "main/framebuffer.h"
#include "main/image.h"
#include "main/macros.h"
#include "main/pack.h"
#include "main/stencil.h"
#include "main/viewport.h"
#include "math/m_matrix.h"
#include "swrast_setup/swrast_setup.h"
#include "util/u_math.h"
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
static const struct visfx_rt_format *visfx_fmt_select(const struct gl_context *ctx, unsigned tex,
						      unsigned pos, bool normal, bool lit)
{
	const unsigned color = tex || ctx->Color.AlphaEnabled || (ctx->Color.BlendEnabled & 1) ? 4 : 3;
	const bool packed = visfx_has(visfx_context((struct gl_context *)ctx), VISFX_F_PACKED);
	const struct visfx_rt_format *best = NULL;
	unsigned i;

	/*
	 * tex / pos: components the vertices carry; fill formats default the rest (texture r 0,
	 * q 1, legoInitRetargeter), so 2 component texcoords and xyz positions take the short ones
	 */
	for (i = 0; i < ARRAY_SIZE(visfx_rt_formats); i++) {
		const struct visfx_rt_format *f = &visfx_rt_formats[i];

		if ((!lit && f->color != color) || (normal && !f->normal) || (f->packed && !packed) ||
		    (tex ? f->tex < tex || (f->tex < 4 && !f->fill) : f->tex) ||
		    f->pos < pos || (f->pos < 4 && pos == 4) || f->pos < 3)
			continue;
		if (!best || f->wpv < best->wpv)
			best = f;
	}
	return best;
}

/*
 * Immediate mode packets: each attribute its own header, any combination; the fewest words:
 * packed colour, no colour when lighting replaces it, xyz without w
 */
static const struct visfx_rt_format *visfx_fmt_immediate(struct visfx_context *vctx,
							 struct visfx_rt_format *f, bool tex,
							 unsigned pos, bool normal, bool lit)
{
	struct gl_context *ctx = &vctx->ctx;
	const unsigned color = tex || ctx->Color.AlphaEnabled || (ctx->Color.BlendEnabled & 1) ? 4 : 3;

	memset(f, 0, sizeof(*f));
	f->vpp = 1;
	f->tex = tex ? 4 : 0;
	f->color = lit ? 0 : color;
	f->packed = f->color && visfx_has(vctx, VISFX_F_PACKED);
	f->normal = normal ? 3 : 0;
	f->pos = pos;
	f->wpv = f->tex + (f->packed ? 1 : f->color) + f->normal + f->pos;
	return f;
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

/* Mesa's normal stage on the host: (MV^-1)^T n, rescaled or normalized */
static void visfx_eye_normal(const struct visfx_context *vctx, GLfloat n[4])
{
	const GLfloat *m = vctx->eye_nrm;
	GLfloat e[3], l;
	unsigned k;

	for (k = 0; k < 3; k++)
		e[k] = (m[3 * k] * n[0] + m[3 * k + 1] * n[1] + m[3 * k + 2] * n[2]) * vctx->eye_scale;
	if (vctx->eye_normalize) {
		l = e[0] * e[0] + e[1] * e[1] + e[2] * e[2];
		if (l > 1e-30f) {
			l = 1.0f / sqrtf(l);
			e[0] *= l;
			e[1] *= l;
			e[2] *= l;
		}
	}
	n[0] = e[0];
	n[1] = e[1];
	n[2] = e[2];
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
	if (f->normal) {
		visfx_attr4(VB->AttribPtr[_TNL_ATTRIB_NORMAL], i, v[2]);
		if (vctx->eye_normals)
			visfx_eye_normal(vctx, v[2]);
	}
	if (win)
		visfx_win_position(VB, i, scale, translate, f->pos == 4, v[3]);
	else
		visfx_attr4(VB->AttribPtr[_TNL_ATTRIB_POS], i, v[3]);
	for (a = 0; a < 4; a++) {
		if (a == 1 && f->packed) {
			GLubyte c[4];
			uint32_t w;

			for (k = 0; k < 4; k++)
				UNCLAMPED_FLOAT_TO_UBYTE(c[k], v[1][k]);
			w = (uint32_t)c[0] << 24 | (uint32_t)c[1] << 16 | (uint32_t)c[2] << 8 |
			    (f->color == 4 ? c[3] : 0);
			if (rt) {
				visfx_out(vctx, w);
			} else {
				const uint32_t hdr = VISFX_PKT(1, f->color == 4 ? VISFX_GA_PACKED_RGBA
									     : VISFX_GA_PACKED_RGB);

				if (vctx->att_hdr[1] != hdr || vctx->att_w[1][0] != w) {
					visfx_out(vctx, hdr);
					visfx_out(vctx, w);
					vctx->att_hdr[1] = hdr;
					vctx->att_w[1][0] = w;
				}
			}
		}
		if (!n[a])
			continue;
		if (rt) {
			for (k = 0; k < n[a]; k++)
				visfx_out(vctx, visfx_fui(v[a][k]));
			continue;
		}
		{
			const uint32_t hdr = VISFX_PKT(n[a], regs[a]);
			uint32_t w[4];

			for (k = 0; k < n[a]; k++)
				w[k] = visfx_fui(v[a][k]);
			/* positions always: their write starts the vertex */
			if (a < 3 && vctx->att_hdr[a] == hdr &&
			    !memcmp(vctx->att_w[a], w, n[a] * sizeof(w[0])))
				continue;
			visfx_out(vctx, hdr);
			for (k = 0; k < n[a]; k++)
				visfx_out(vctx, w[k]);
			if (a < 3) {
				vctx->att_hdr[a] = hdr;
				memcpy(vctx->att_w[a], w, n[a] * sizeof(w[0]));
			}
		}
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
/* one primitive's emitter state across submissions */
struct visfx_prim_out {
	struct visfx_context *vctx;
	const struct vertex_buffer *VB;
	const struct visfx_rt_format *f;
	bool win, rt;
	unsigned rt_unit;
	const GLfloat *scale, *translate;
	struct visfx_renderbuffer *ds;	/* rebound after each submission */
	bool tex;
	const GLuint *list;		/* vertex positions of a rearranged primitive, NULL: VB order */
};

/* n vertices: idx[] when given, else first .. first + n - 1 */
static void visfx_out_verts(struct visfx_prim_out *o, const GLuint *idx, GLuint first, GLuint n)
{
	GLuint i, j;

	for (i = 0; i < n; i += o->rt ? o->f->vpp : 1) {
		const GLuint nv = o->rt ? MIN2(o->f->vpp, n - i) : 1;

		if (o->rt)
			visfx_out(o->vctx, VISFX_PKT(nv * o->f->wpv, VISFX_RT_INPUT(o->rt_unit)));
		for (j = i; j < i + nv; j++) {
			GLuint v = idx ? idx[j] : first + j;

			if (o->list)
				v = o->list[v];

			visfx_emit_vertex(o->vctx, o->VB, o->f, o->win, o->rt, o->scale, o->translate,
					  o->VB->Elts ? o->VB->Elts[v] : v);
		}
	}
}

/* words of n vertices in one run */
static unsigned visfx_verts_dw(const struct visfx_rt_format *f, bool rt, GLuint n)
{
	return rt ? DIV_ROUND_UP(n, f->vpp) + n * f->wpv
		  : n * (f->wpv + !!f->tex + !!f->color + !!f->normal + 1);
}

/*
 * After a submission in the middle of a draw: the card keeps the state, the batch end gave
 * 0x92113c back to fbm 2, another client may have used the texture unit
 */
static void visfx_draw_resume(struct visfx_prim_out *o)
{
	struct visfx_context *vctx = o->vctx;

	/* the batch end turned the 3D fragment state off for X: the draw's words again */
	visfx_state_emit(vctx);
	visfx_state1(vctx, VISFX_FRAG_SRC, vctx->frag_src);
	vctx->need_2d_reset = true;
	vctx->reset_tex |= o->tex;
	if (o->ds) {
		visfx_reg(o->vctx, VISFX_REG_9211E8, 0);
		visfx_reg(o->vctx, VISFX_ZBIND, o->ds->bo->bmap);
		o->vctx->z_bound = true;
		/* the batch end turned the tag compare off: fast cleared Z read stale otherwise */
		visfx_state1(vctx, VISFX_FC_MODE, VISFX_FC_TAGS);
		vctx->fc_tags_on = true;
	}
	if (o->tex) {
		visfx_reg(o->vctx, VISFX_TEX_COMMIT0, 0);
		visfx_reg(o->vctx, VISFX_TEX_COMMIT1, 1);
	}
}

#define VISFX_RESUME_DW		(visfx_state_emit_dw() + 2 + 10)
/* begin, end; raster control and latch, polygon mode, cull interlock (visfx_prim_state) */
#define VISFX_PRIM_FRAME_DW	(2 * 2 + 2 * 2 + 2 + 4 + 2)

/* restart of a split primitive: vertices repeated, the split step and the first new vertex */
static void visfx_prim_restart(GLenum mode, GLuint start, GLuint i, GLuint *rep, GLuint *nrep,
			       GLuint *step)
{
	*nrep = 0;
	*step = 1;
	switch (mode) {
	case GL_LINES: *step = 2; break;
	case GL_TRIANGLES: *step = 3; break;
	case GL_QUADS: *step = 4; break;
	case GL_LINE_STRIP:
	case GL_LINE_LOOP:
		rep[(*nrep)++] = i - 1;
		break;
	case GL_TRIANGLE_STRIP:
	case GL_QUAD_STRIP:
		/* even offsets keep the winding */
		*step = 2;
		rep[(*nrep)++] = i - 2;
		rep[(*nrep)++] = i - 1;
		break;
	case GL_TRIANGLE_FAN:
	case GL_POLYGON:
		rep[(*nrep)++] = start;
		rep[(*nrep)++] = i - 1;
		break;
	}
}

/*
 * the most vertices from the current command count that fit with a primitive frame (a split
 * draw's frames have no room reserved by visfx_hw_draw: each write reserves its own)
 */
static GLuint visfx_verts_fit(const struct visfx_prim_out *o)
{
	const unsigned used = o->vctx->cmd_count + VISFX_PRIM_FRAME_DW;
	const unsigned per = o->rt ? o->f->wpv + 1 : visfx_verts_dw(o->f, false, 1);

	return used >= o->vctx->vert_dw ? 0 : (o->vctx->vert_dw - used) / per;
}

/* a new submission inside a draw: resume words and the primitive begun again */
static bool visfx_prim_resubmit(struct visfx_prim_out *o, GLenum mode)
{
	visfx_cmd_flush(o->vctx, 0);
	if (!visfx_cmd_space(o->vctx, MIN2(o->vctx->max_dw, VISFX_RESUME_DW + VISFX_PRIM_FRAME_DW)))
		return false;
	visfx_draw_resume(o);
	visfx_prim_state(o->vctx, mode);
	visfx_reg(o->vctx, VISFX_GA_PRIM, mode);
	return true;
}

/*
 * One primitive, split over submissions where it does not fit: the open primitive is ended,
 * the batch submitted, and the primitive restarted with the vertices it continues from
 */
static void visfx_emit_prim(struct visfx_prim_out *o, const struct _mesa_prim *prim)
{
	struct visfx_context *vctx = o->vctx;
	const GLuint end = prim->start + prim->count;
	GLenum mode = prim->mode;
	GLuint rep[2], nrep, step, i, n;

	/* GL_LINE_LOOP over several submissions: strips and the closing segment */
	if (mode == GL_LINE_LOOP && visfx_verts_fit(o) < prim->count)
		mode = GL_LINE_STRIP;
	/* no primitive opened without room for its first step */
	if (visfx_verts_fit(o) < MIN2(prim->count, 4)) {
		if (!visfx_prim_resubmit(o, mode))
			return;
	} else {
		if (!visfx_cmd_space(vctx, VISFX_PRIM_FRAME_DW))
			return;
		visfx_prim_state(vctx, mode);
		visfx_reg(vctx, VISFX_GA_PRIM, mode);
	}
	for (i = prim->start; i < end; i += n) {
		visfx_prim_restart(mode, prim->start, i, rep, &nrep, &step);
		n = MIN2(visfx_verts_fit(o), end - i);
		/* a split only at a step boundary, after at least the restart vertices */
		if (n < end - i) {
			n -= (i + n - prim->start) % step;
			if (i + n - prim->start < 2 && step < 3)
				n = 0;
		}
		if (!visfx_cmd_space(vctx, (n ? visfx_verts_dw(o->f, o->rt, n) : 0) + 2))
			return;
		visfx_out_verts(o, NULL, i, n);
		if (i + n == end)
			break;
		visfx_reg(vctx, VISFX_GA_END, VISFX_GA_END_WORD);
		visfx_prim_restart(mode, prim->start, i + n, rep, &nrep, &step);
		if (!visfx_prim_resubmit(o, mode))
			return;
		if (i + n > prim->start && nrep && visfx_cmd_space(vctx, visfx_verts_dw(o->f, o->rt, nrep)))
			visfx_out_verts(o, rep, 0, nrep);
	}
	visfx_reg(vctx, VISFX_GA_END, VISFX_GA_END_WORD);
	/* the closing segment of a split loop */
	if (mode != prim->mode && prim->count > 1) {
		const GLuint seg[2] = { end - 1, prim->start };

		if (vctx->cmd_count + VISFX_PRIM_FRAME_DW + visfx_verts_dw(o->f, o->rt, 2) > vctx->vert_dw) {
			if (!visfx_prim_resubmit(o, GL_LINE_STRIP))
				return;
		} else {
			if (!visfx_cmd_space(vctx, 2))
				return;
			visfx_reg(vctx, VISFX_GA_PRIM, GL_LINE_STRIP);
		}
		if (!visfx_cmd_space(vctx, visfx_verts_dw(o->f, o->rt, 2) + 2))
			return;
		visfx_out_verts(o, seg, 0, 2);
		visfx_reg(vctx, VISFX_GA_END, VISFX_GA_END_WORD);
	}
}

#define VISFX_STRIP_MIN		3	/* quads a strip saves words from, against its primitive frame */

static void visfx_emit_list(struct visfx_prim_out *o, struct _mesa_prim *sub, GLenum mode, GLuint n)
{
	if (!n)
		return;
	sub->mode = mode;
	sub->start = 0;
	sub->count = n;
	visfx_emit_prim(o, sub);
}

/*
 * nq quads (a, b, c) (a, c, d) from t: rows where the next quad's (a, b) is (d, c), as a
 * triangle strip b b a c d c' d' ...: the same triangles and winding (the leading b b a is
 * empty), half the vertices; the rest as GL_QUADS, all in their order
 */
static void visfx_emit_quad_run(struct visfx_prim_out *o, struct _mesa_prim *sub, GLuint t,
				GLuint nq)
{
	const GLuint *e = o->VB->Elts;
	GLuint *l = o->vctx->fan_list;
	GLuint n = 0, s, k;

	while (nq) {
		for (s = 1; s < nq && e[t + 6 * s] == e[t + 6 * s - 1] &&
			    e[t + 6 * s + 1] == e[t + 6 * s - 4]; s++)
			;
		if (s < VISFX_STRIP_MIN) {
			for (k = 0; k < s; k++, t += 6) {
				l[n++] = t;
				l[n++] = t + 1;
				l[n++] = t + 2;
				l[n++] = t + 5;
			}
			nq -= s;
			continue;
		}
		visfx_emit_list(o, sub, GL_QUADS, n);
		n = 0;
		l[n++] = t + 1;
		l[n++] = t + 1;
		l[n++] = t;
		l[n++] = t + 2;
		l[n++] = t + 5;
		for (k = 1; k < s; k++) {
			l[n++] = t + 6 * k + 2;
			l[n++] = t + 6 * k + 5;
		}
		visfx_emit_list(o, sub, GL_TRIANGLE_STRIP, n);
		n = 0;
		t += 6 * s;
		nq -= s;
	}
	visfx_emit_list(o, sub, GL_QUADS, n);
}

/*
 * Indexed GL_TRIANGLES built from polygons, (a, b, c) (a, c, d) (a, d, e) ..., as triangle
 * fans: the same triangles in the same order, winding and provoking vertex, a third of the
 * vertices of a quad list
 */
static void visfx_emit_tris_as_fans(struct visfx_prim_out *o, const struct _mesa_prim *prim)
{
	struct visfx_context *vctx = o->vctx;
	const GLuint *e = o->VB->Elts;
	const GLuint end = prim->start + prim->count - prim->count % 3;
	struct _mesa_prim sub = *prim;
	const struct gl_context *ctx = &vctx->ctx;
	const bool quads = ctx->Light.ShadeModel == GL_SMOOTH && ctx->Polygon.FrontMode == GL_FILL &&
			   ctx->Polygon.BackMode == GL_FILL;
	GLuint t, k, n, nt;

	if (prim->mode != GL_TRIANGLES || !e || prim->count < 6) {
		visfx_emit_prim(o, prim);
		return;
	}
	if (vctx->fan_size < prim->count + 2) {
		GLuint *p = realloc(vctx->fan_list, (prim->count + 2) * sizeof(*p));

		if (!p) {
			visfx_emit_prim(o, prim);
			return;
		}
		vctx->fan_list = p;
		vctx->fan_size = prim->count + 2;
	}
	o->list = vctx->fan_list;
	for (t = prim->start; t < end; t += 3 * nt) {
		/* the run of triangles sharing the first index and chaining the last edge */
		for (nt = 1; t + 3 * (nt + 1) <= end; nt++) {
			const GLuint q = t + 3 * nt;

			if (e[q] != e[t] || e[q + 1] != e[q - 1])
				break;
		}
		n = 0;
		if (nt == 1) {
			/* single triangles gathered until the next fan */
			GLuint s0 = t;

			while (t < end) {
				const GLuint q = t + 3;

				if (q + 3 <= end && e[q] == e[t] && e[q + 1] == e[t + 2])
					break;
				for (k = 0; k < 3; k++)
					vctx->fan_list[n++] = t + k;
				t += 3;
			}
			sub.mode = GL_TRIANGLES;
			sub.start = 0;
			sub.count = n;
			if (n)
				visfx_emit_prim(o, &sub);
			nt = 0;
			if (t == s0)
				nt = 1;
			else
				continue;
		}
		/*
		 * two triangle fans in a row: one GL_QUADS primitive; the card splits a quad along
		 * the a-c diagonal as GL (C3700: pixel exact against swrast), the provoking vertex
		 * differs, so smooth shading and filled polygons only
		 */
		if (nt == 2 && quads) {
			const GLuint q0 = t;

			while (t < end) {
				const GLuint q = t + 3;

				if (q + 3 > end || e[q] != e[t] || e[q + 1] != e[t + 2])
					break;
				t += 6;
				/* the next pair must be a quad too, not the start of a longer fan */
				if (t + 9 <= end && e[t + 6] == e[t] && e[t + 7] == e[t + 5])
					break;
			}
			visfx_emit_quad_run(o, &sub, q0, (t - q0) / 6);
			nt = 0;
			continue;
		}
		vctx->fan_list[n++] = t;
		vctx->fan_list[n++] = t + 1;
		for (k = 0; k < nt; k++)
			vctx->fan_list[n++] = t + 3 * k + 2;
		sub.mode = GL_TRIANGLE_FAN;
		sub.start = 0;
		sub.count = n;
		visfx_emit_prim(o, &sub);
	}
	o->list = NULL;
	/* an incomplete last triangle draws nothing */
}

/*
 * 2D (ours and X's) runs with X's 0xa00858 = 0 (HP's context switch restores it), the 2D
 * aliases of X's setupHardware and the texture enables off (HP's pixel paths): fills and
 * texel uploads take them otherwise.  Lazily before 2D work and at the batch end, not per draw.
 */
void visfx_3d_end(struct visfx_context *vctx)
{
	if (!vctx->need_2d_reset || !visfx_cmd_room(vctx, VISFX_3D_END_DW))
		return;
	visfx_state1(vctx, VISFX_FRAG_SRC, 0);
	visfx_state1(vctx, VISFX_2D_TEX_CTRL, 0);
	visfx_state1(vctx, VISFX_2D_RAST_ENABLE, 1);
	/* the 3D words at the +0x400000 alias now hold these: sent again by the next draw */
	visfx_shadow_forget(vctx, VISFX_TEX_CTRL);
	visfx_shadow_forget(vctx, VISFX_GL_RAST_ENABLE);
	if (vctx->reset_tex) {
		const uint32_t rctl = vctx->hw.rast_ctrl & ~VISFX_RCTL_TEX;

		visfx_state1(vctx, VISFX_TEX_CTRL, VISFX_TEXC_FOG(vctx->hw.fog_code));
		visfx_state1(vctx, VISFX_GL_RAST_ENABLE, vctx->hw.rast_enable & ~VISFX_RENA_TEX);
		visfx_state1(vctx, VISFX_RAST_CTRL, rctl);
		visfx_reg(vctx, VISFX_RAST_CTRL_LATCH, 2);
		vctx->tex_commit_needed = true;
	}
	vctx->need_2d_reset = vctx->reset_tex = false;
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

#define VISFX_XFORM_DW	(16 * 2 + 6 + 3 + 2 * 18 + 3 + 5 + 2 + 2)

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
		/* the surface's clear word and the tag compare (initFastClears) */
		visfx_state1(vctx, VISFX_ZCLEAR, ds->z_cw | VISFX_Z_TAG(ds->z_tag));
		/* stale tags read as 0xa0083c as well, which 2D fills overwrite */
		visfx_state1(vctx, VISFX_FG, ds->z_cw | VISFX_Z_TAG(ds->z_tag));
		visfx_state1(vctx, VISFX_FC_MODE, VISFX_FC_TAGS);
		vctx->fc_tags_on = true;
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
/* libHpGL's projective flag: the w row of the projection or the modelview not (0, 0, 0, 1) */
static bool visfx_projective(struct gl_context *ctx)
{
	const GLfloat *m[2] = { ctx->ProjectionMatrixStack.Top->m, ctx->ModelviewMatrixStack.Top->m };
	unsigned k;

	for (k = 0; k < 2; k++)
		if (m[k][3] != 0.0f || m[k][7] != 0.0f || m[k][11] != 0.0f || m[k][15] != 1.0f)
			return true;
	return false;
}

static bool visfx_hw_draw(struct gl_context *ctx, bool win)
{
	static const GLfloat ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	struct visfx_context *vctx = visfx_context(ctx);
	struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	const bool tex = ctx->Texture._MaxEnabledTexImageUnit >= 0;
	bool rt = visfx_has(vctx, VISFX_F_RETARGET);
	const bool lit = !win && ctx->Light.Enabled;
	struct visfx_renderbuffer *t[VISFX_MAX_TARGETS], *target, *ds;
	struct visfx_rt_format imm;
	const struct visfx_rt_format *f;
	bool sphere;
	GLfloat scale[3] = { 0 }, translate[3] = { 0 }, m[16], V[16], vp_inv[16];
	uint64_t total, setup;
	unsigned p, unit, nt, k;

	/* an empty scissor rasterizes nothing: the card's clip rectangle has no empty form */
	if (ctx->Scissor.EnableFlags && (fb->_Xmin >= fb->_Xmax || fb->_Ymin >= fb->_Ymax))
		return true;
	vctx->texgen_hw = !win && tex ? ctx->Texture.FixedFuncUnit[0].TexGenEnabled : 0;
	sphere = visfx_tex_sphere_bits(ctx) != 0;
	f = !rt ? NULL : visfx_fmt_select(ctx, !tex ? 0 : win || vctx->texgen_hw ||
					  VB->AttribPtr[_TNL_ATTRIB_TEX0]->size > 2 ? 4 : 2,
					  win || VB->AttribPtr[_TNL_ATTRIB_POS]->size <= 3 ? 3 : 4,
					  lit || sphere, lit && !ctx->Light.ColorMaterialEnabled);
	/* no retargeter format (xyzw without texture): HP's immediate packets take any layout */
	rt = f != NULL;
	if (!rt)
		f = visfx_fmt_immediate(vctx, &imm, tex, win ? (tex ? 4 : 3) :
					VB->AttribPtr[_TNL_ATTRIB_POS]->size <= 3 ? 3 : 4,
					lit || sphere, lit && !ctx->Light.ColorMaterialEnabled);
	if (!f) {
		vctx->draw_why = "no vertex format";
		return false;
	}
	if (!win && (ctx->Transform.ClipPlanesEnabled & 0x3f)) {
		GLfloat VP[16];

		visfx_viewport_matrix(ctx, V);
		visfx_matmul(VP, V, ctx->ProjectionMatrixStack.Top->m);
		if (!util_invert_mat4x4(vp_inv, VP)) {
			vctx->draw_why = "clip planes with a singular projection or depth range";
			return false;
		}
	}
	setup = visfx_state_emit_dw() + VISFX_XFORM_DW + visfx_tex_emit_dw(ctx) + 1 + f->nprog +
		VISFX_RT_DEFAULTS_DW + (win ? 0 : visfx_light_dw());
	if (setup + VISFX_RESUME_DW + VISFX_PRIM_FRAME_DW + visfx_prim_dw(f, rt, 4) > vctx->max_dw) {
		vctx->draw_why = "state larger than one submission";
		return false;
	}
	total = setup;
	for (p = 0; p < VB->PrimitiveCount; p++) {
		const struct _mesa_prim *prim = &VB->Primitive[p];
		const bool lines = prim->mode >= GL_LINES && prim->mode <= GL_LINE_STRIP;

		/* loops continued across vertex buffers close in software */
		if (prim->mode > GL_POLYGON ||
		    (prim->mode == GL_LINE_LOOP && (!prim->begin || !prim->end))) {
			vctx->draw_why = "primitive mode";
			return false;
		}
		/*
		 * smooth lines come out as one byte (blue x coverage, red and green 0) on the card,
		 * with HP's own packets too; the RGBA AA output state is open (hp-visualize gl-raster2)
		 */
		if (ctx->Line.SmoothFlag &&
		    (lines || (prim->mode >= GL_TRIANGLES &&
			       (ctx->Polygon.FrontMode == GL_LINE || ctx->Polygon.BackMode == GL_LINE)))) {
			vctx->draw_why = "smooth lines";
			return false;
		}
		/* restarts would reset the line stipple and add interior edges to unfilled polygons */
		if (setup + VISFX_PRIM_FRAME_DW + visfx_prim_dw(f, rt, prim->count) > vctx->max_dw &&
		    ((lines && ctx->Line.StippleFlag) ||
		     (prim->mode == GL_POLYGON && (ctx->Polygon.FrontMode != GL_FILL ||
						   ctx->Polygon.BackMode != GL_FILL)))) {
			vctx->draw_why = "stippled line or unfilled polygon larger than one submission";
			return false;
		}
		total += visfx_prim_dw(f, rt, prim->count);
	}
	nt = visfx_fb_card_targets(vctx, fb, t);
	ds = visfx_fb_card_ds(vctx, fb);
	if (!nt) {
		vctx->draw_why = "no card target";
		return false;
	}
	target = t[0];
	for (k = 0; k < nt; k++) {
		visfx_rb_make_real(vctx, t[k]);
		visfx_rb_push(vctx, t[k]);
	}
	visfx_rb_make_real(vctx, ds);
	visfx_rb_z_paint(vctx, ds);
	visfx_rb_push(vctx, ds);
	if (tex && !visfx_tex_prepare(vctx)) {
		vctx->draw_why = "texture upload";
		return false;
	}
	/* the attribute cache starts empty for every draw */
	memset(vctx->att_hdr, 0, sizeof(vctx->att_hdr));
	if (!visfx_cmd_space(vctx, MIN2(total, (uint64_t)vctx->max_dw))) {
		vctx->draw_why = "command space";
		return false;
	}

	visfx_state_compute(ctx, &vctx->hw, !win && ctx->Fog.Enabled, ds != NULL, tex);
	vctx->frag_src = tex ? visfx_tex_frag_word(ctx) : VISFX_FRAG_SRC_DEFAULT;
	if (lit)
		visfx_light_bits(ctx, &vctx->hw);
	if (!win) {
		vctx->hw.rast |= visfx_clip_rast_bits(ctx);
		if (visfx_projective(ctx))
			vctx->hw.polymode |= VISFX_POLY_PROJECTIVE;
	}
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
		visfx_clip_planes_emit(vctx, vp_inv);
		visfx_tex_emit(vctx, ctx->TextureMatrixStack[0].Top->m);
	}
	if (rt)
		visfx_rt_defaults(vctx);
	unit = rt ? visfx_rt_unit(vctx, f) : 0;
	{
		struct visfx_prim_out o = { vctx, VB, f, win, rt, unit, scale, translate, ds, tex };

		for (p = 0; p < VB->PrimitiveCount; p++)
			if (VB->Primitive[p].count)
				visfx_emit_tris_as_fans(&o, &VB->Primitive[p]);
	}
	vctx->need_2d_reset = true;
	vctx->reset_tex |= tex;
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
 * The Ga normalises (cb0010 bit 6 clear) for GL_NORMALIZE; GL_RESCALE_NORMAL under a scaling
 * modelview is transformed here (the card's rescale factor word 0xc8077c is untested)
 */
static bool visfx_normals_sw(struct gl_context *ctx)
{
	const struct gl_fixedfunc_texture_unit *u = &ctx->Texture.FixedFuncUnit[0];
	const bool sphere = ctx->Texture._MaxEnabledTexImageUnit >= 0 &&
			    (((u->TexGenEnabled & S_BIT) && u->GenS.Mode == GL_SPHERE_MAP) ||
			     ((u->TexGenEnabled & T_BIT) && u->GenT.Mode == GL_SPHERE_MAP));

	if (!ctx->Light.Enabled && !sphere)
		return false;
	return !ctx->Transform.Normalize && ctx->Transform.RescaleNormals &&
	       !_math_matrix_is_length_preserving(ctx->ModelviewMatrixStack.Top);
}

static void visfx_eye_normals_setup(struct visfx_context *vctx)
{
	struct gl_context *ctx = &vctx->ctx;
	GLmatrix *mv = ctx->ModelviewMatrixStack.Top;
	unsigned i, k;

	vctx->eye_normals = visfx_normals_sw(ctx);
	if (!vctx->eye_normals)
		return;
	_math_matrix_analyse(mv);
	for (i = 0; i < 3; i++)
		for (k = 0; k < 3; k++)
			vctx->eye_nrm[3 * i + k] = mv->inv[4 * i + k];
	vctx->eye_normalize = ctx->Transform.Normalize;
	vctx->eye_scale = !ctx->Transform.Normalize && ctx->Transform.RescaleNormals ?
			  ctx->_ModelViewInvScale : 1.0f;
}

/*
 * the card's fog distance is per vertex and taken before clipping (gl-min-fog.md): a vertex at
 * or behind the eye plane over-fogs what the near plane cuts off, those draws take Mesa's fog
 */
static bool visfx_fog_behind_eye(struct gl_context *ctx)
{
	const struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
	const GLvector4f *pos = VB->AttribPtr[_TNL_ATTRIB_POS];
	const GLfloat *m = ctx->ModelviewMatrixStack.Top->m;
	GLuint i;

	for (i = 0; i < VB->Count; i++) {
		const GLfloat *v = (const GLfloat *)((const GLubyte *)pos->data + i * pos->stride);
		GLfloat z = m[2] * v[0] + m[14];

		if (pos->size > 1)
			z += m[6] * v[1];
		if (pos->size > 2)
			z += m[10] * v[2];
		if (pos->size > 3)
			z += m[14] * (v[3] - 1.0f);
		if (z >= 0.0f)
			return true;
	}
	return false;
}

/* object space: lighting, clip planes and texgen on the card where it can do them */
static GLboolean visfx_tnl_stage_run(struct gl_context *ctx, struct tnl_pipeline_stage *stage)
{
	struct visfx_context *vctx = visfx_context(ctx);

	const char *why = NULL;

	(void)stage;
	if (!visfx_has(vctx, VISFX_F_TNL))
		why = "feature tnl off";
	else if (vctx->fallback)
		why = "state fallback";
	else if (!visfx_texgen_hw_ok(ctx))
		why = "texgen";
	else if (ctx->Light.Enabled && !visfx_light_hw_ok(ctx))
		why = "lighting state";
	else if (ctx->Light.Enabled && visfx_vb_materials(ctx))
		why = "per vertex materials";
	else if (ctx->Fog.Enabled && visfx_fog_behind_eye(ctx))
		why = "fog with a vertex behind the eye plane";
	else {
		const uint64_t t0 = vctx->stats ? visfx_ns() : 0;

		visfx_eye_normals_setup(vctx);
		if (!visfx_hw_draw(ctx, false))
			why = vctx->draw_why;
		if (vctx->stats)
			vctx->st_draw_ns += visfx_ns() - t0;
	}
	if (!why) {
		vctx->st_tnl++;
		return GL_FALSE;
	}
	vctx->eye_normals = false;
	if (!vctx->st_tnl_why)
		vctx->st_tnl_why = why;
	return GL_TRUE;
}

/* window space after Mesa's transform; clipped buffers go through tnl's clipper, fog needs eye distance */
static GLboolean visfx_win_stage_run(struct gl_context *ctx, struct tnl_pipeline_stage *stage)
{
	struct visfx_context *vctx = visfx_context(ctx);
	const struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;

	const char *why = NULL;

	(void)stage;
	if (!visfx_has(vctx, VISFX_F_DRAW))
		why = "feature draw off";
	else if (vctx->fallback)
		why = "state fallback";
	else if (ctx->Fog.Enabled)
		why = "fog";
	else if (ctx->Light.Enabled && ctx->Light.Model.TwoSide)
		why = "two sided lighting";
	else if (!VB->NdcPtr || VB->ClipOrMask)
		why = "clipped";
	else if (!visfx_hw_draw(ctx, true))
		why = vctx->draw_why;
	if (!why) {
		vctx->st_win++;
		return GL_FALSE;
	}
	if (!vctx->st_win_why)
		vctx->st_win_why = why;
	vctx->st_sw++;
	return GL_TRUE;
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
