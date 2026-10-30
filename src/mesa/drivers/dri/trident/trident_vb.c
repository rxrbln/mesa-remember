// SPDX-License-Identifier: MIT
/*
 * Build the hardware vertex for the Trident classic DRI driver.
 * Copyright 2026 René Rebe <rene@exactco.de>  (modeled on i810 by K. Whitwell)
 *
 * The chip rasterizes with software T&L (tnl + swrast_setup), so the vertex is
 * window-space position, packed diffuse, packed specular with the vertex fog
 * factor in its alpha, one texcoord set; trident_tris.c computes the setup.
 */
#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "main/state.h"
#include "util/u_endian.h"

#include "tnl/t_context.h"
#include "tnl/t_vertex.h"
#include "swrast/swrast.h"

#include "trident_context.h"
#include "trident_vb.h"
#include "trident_tris.h"
#include "trident_state.h"

#define TRIDENT_MAX_VERTEX_SIZE (8 * sizeof(GLfloat))

#define EMIT_ATTR(ATTR, STYLE)						\
do {									\
	tmesa->vertex_attrs[tmesa->vertex_attr_count].attrib = (ATTR);	\
	tmesa->vertex_attrs[tmesa->vertex_attr_count].format = (STYLE);	\
	tmesa->vertex_attr_count++;					\
} while (0)

#define EMIT_PAD(N)							\
do {									\
	tmesa->vertex_attrs[tmesa->vertex_attr_count].attrib = 0;	\
	tmesa->vertex_attrs[tmesa->vertex_attr_count].format = EMIT_PAD;	\
	tmesa->vertex_attrs[tmesa->vertex_attr_count].offset = (N);	\
	tmesa->vertex_attr_count++;					\
} while (0)

void tridentChooseVertexState(struct gl_context *ctx)
{
	/* The actual layout is installed in tridentSetVertexFormat at render
	 * start; nothing to precompute here (no hardware vertex-format reg).
	 */
	(void)ctx;
}

GLboolean tridentSetVertexFormat(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);
	TNLcontext *tnl = TNL_CONTEXT(ctx);
	struct vertex_buffer *VB = &tnl->vb;
	GLbitfield64 index_bitset = tnl->render_inputs_bitset;
	GLuint size;

	VB->AttribPtr[VERT_ATTRIB_POS] = VB->NdcPtr;
	tmesa->vertex_attr_count = 0;

	EMIT_ATTR(_TNL_ATTRIB_POS, EMIT_4F_VIEWPORT);

	/* packed diffuse: the dword holds 0xAARRGGBB as a host value */
#if UTIL_ARCH_LITTLE_ENDIAN
	EMIT_ATTR(_TNL_ATTRIB_COLOR0, EMIT_4UB_4F_BGRA);
#else
	EMIT_ATTR(_TNL_ATTRIB_COLOR0, EMIT_4UB_4F_ARGB);
#endif

	/* the specular dword the same way; the fog factor as a float, so the
	 * clipper interpolates it unclamped (a vertex behind the eye has a
	 * factor above 1) and the setup clamps it */
	tmesa->vertex_spec = !!(index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_COLOR1));
	tmesa->vertex_fog = !!(index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_FOG));
#if UTIL_ARCH_LITTLE_ENDIAN
	if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_COLOR1))
		EMIT_ATTR(_TNL_ATTRIB_COLOR1, EMIT_3UB_3F_BGR);
	else
		EMIT_PAD(3);
	EMIT_PAD(1);
#else
	EMIT_PAD(1);
	if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_COLOR1))
		EMIT_ATTR(_TNL_ATTRIB_COLOR1, EMIT_3UB_3F_RGB);
	else
		EMIT_PAD(3);
#endif
	if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_FOG))
		EMIT_ATTR(_TNL_ATTRIB_FOG, EMIT_1F);
	else
		EMIT_PAD(4);

	/* single TMU, non-projective only (projective -> software) */
	tmesa->vertex_tex = GL_FALSE;
	if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_TEX0)) {
		if (VB->AttribPtr[_TNL_ATTRIB_TEX0]->size > 2)
			return GL_FALSE;
		EMIT_ATTR(_TNL_ATTRIB_TEX0, EMIT_2F);
		tmesa->vertex_tex = GL_TRUE;
	}

	size = _tnl_install_attrs(ctx, tmesa->vertex_attrs,
				  tmesa->vertex_attr_count,
				  tmesa->ViewportMatrix, 0) / 4;

	tmesa->vertex_size = size;
	tmesa->verts = (GLubyte *)tnl->clipspace.vertex_buf;
	return GL_TRUE;
}

void tridentInitVB(struct gl_context *ctx)
{
	tridentContextPtr tmesa = TRIDENT_CONTEXT(ctx);

	_tnl_init_vertices(ctx, ctx->Const.MaxArrayLockSize + 12,
			   TRIDENT_MAX_VERTEX_SIZE);
	tmesa->verts = (GLubyte *)TNL_CONTEXT(ctx)->clipspace.vertex_buf;
	tmesa->vertex_size = 0;
}

void tridentFreeVB(struct gl_context *ctx)
{
	TRIDENT_CONTEXT(ctx)->verts = NULL;
}
