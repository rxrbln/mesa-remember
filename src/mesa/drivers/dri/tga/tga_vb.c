// SPDX-License-Identifier: MIT
/*
 * Vertex building of the DEC TGA / TGA2 classic DRI driver.
 * Copyright 2026 René Rebe <rene@exactco.de>  (after the trident driver)
 *
 * Window position with z in depth buffer units (tgaCalcViewport) and the
 * packed diffuse colour: the engine interpolates only colour and Z.
 */
#include "main/glheader.h"
#include "main/mtypes.h"
#include "util/u_endian.h"

#include "tnl/t_context.h"
#include "tnl/t_vertex.h"

#include "tga_context.h"

#define EMIT_ATTR(ATTR, STYLE)						\
do {									\
	tmesa->vertex_attrs[tmesa->vertex_attr_count].attrib = (ATTR);	\
	tmesa->vertex_attrs[tmesa->vertex_attr_count].format = (STYLE);	\
	tmesa->vertex_attr_count++;					\
} while (0)

GLboolean tgaSetVertexFormat(struct gl_context *ctx)
{
	tgaContextPtr tmesa = TGA_CONTEXT(ctx);
	TNLcontext *tnl = TNL_CONTEXT(ctx);
	struct vertex_buffer *VB = &tnl->vb;

	VB->AttribPtr[VERT_ATTRIB_POS] = VB->NdcPtr;
	tmesa->vertex_attr_count = 0;

	EMIT_ATTR(_TNL_ATTRIB_POS, EMIT_4F_VIEWPORT);
#if UTIL_ARCH_LITTLE_ENDIAN
	EMIT_ATTR(_TNL_ATTRIB_COLOR0, EMIT_4UB_4F_BGRA);
#else
	EMIT_ATTR(_TNL_ATTRIB_COLOR0, EMIT_4UB_4F_ARGB);
#endif

	tmesa->vertex_size = _tnl_install_attrs(ctx, tmesa->vertex_attrs,
						tmesa->vertex_attr_count,
						tmesa->ViewportMatrix, 0) / 4;
	tmesa->verts = (GLubyte *)tnl->clipspace.vertex_buf;
	return GL_TRUE;
}

void tgaInitVB(struct gl_context *ctx)
{
	tgaContextPtr tmesa = TGA_CONTEXT(ctx);

	_tnl_init_vertices(ctx, ctx->Const.MaxArrayLockSize + 12,
			   sizeof(tgaVertex));
	tmesa->verts = (GLubyte *)TNL_CONTEXT(ctx)->clipspace.vertex_buf;
	tmesa->vertex_size = 0;
}

void tgaFreeVB(struct gl_context *ctx)
{
	TGA_CONTEXT(ctx)->verts = NULL;
}
