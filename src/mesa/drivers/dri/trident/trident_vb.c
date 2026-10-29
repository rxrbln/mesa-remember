// SPDX-License-Identifier: MIT
/*
 * Build the hardware vertex for the Trident classic DRI driver.
 * Copyright 2026 René Rebe <rene@exactco.de>  (modeled on i810 by K. Whitwell)
 *
 * The chip rasterizes with software T&L (tnl + swrast_setup), so the vertex is
 * window-space position + packed diffuse + one texcoord set; trident_tris.c
 * converts each built vertex to struct tr_vertex for the GE.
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

#define TRIDENT_MAX_VERTEX_SIZE (7 * sizeof(GLfloat))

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

	/* packed diffuse: the in-memory dword must read 0xAARRGGBB on the bus */
#if UTIL_ARCH_LITTLE_ENDIAN
	EMIT_ATTR(_TNL_ATTRIB_COLOR0, EMIT_4UB_4F_BGRA);
#else
	EMIT_ATTR(_TNL_ATTRIB_COLOR0, EMIT_4UB_4F_ARGB);
#endif

	/* single TMU, non-projective only (projective -> software) */
	if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_TEX0)) {
		if (VB->AttribPtr[_TNL_ATTRIB_TEX0]->size > 2)
			return GL_FALSE;
		EMIT_ATTR(_TNL_ATTRIB_TEX0, EMIT_2F);
	}

	size = _tnl_install_attrs(ctx, tmesa->vertex_attrs,
				  tmesa->vertex_attr_count,
				  tmesa->ViewportMatrix, 0) / 4;

	if (size != tmesa->vertex_size)
		tridentFlushCmdBuf(tmesa);

	tmesa->vertex_size = size;
	tmesa->tnl_index_bitset = index_bitset;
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
