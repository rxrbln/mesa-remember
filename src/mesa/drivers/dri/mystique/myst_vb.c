/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * on the rights to use, copy, modify, merge, publish, distribute, sub
 * license, and/or sell copies of the Software, and to permit persons to whom
 * the Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

/**
 * \file myst_vb.c
 * Vertex layout of the Mystique triangle setup.
 */

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "tnl/t_context.h"

#include "myst_context.h"
#include "myst_vb.h"

#define EMIT_ATTR( ATTR, STYLE )					\
do {									\
   mmesa->vertex_attrs[mmesa->vertex_attr_count].attrib = (ATTR);	\
   mmesa->vertex_attrs[mmesa->vertex_attr_count].format = (STYLE);	\
   mmesa->vertex_attr_count++;						\
} while (0)

/**
 * Install the vertex layout the triangle setup reads: window x y z and
 * 1/w, RGBA bytes and texture coordinate set 0.  Returns GL_FALSE if
 * the vertices can not be expressed for the hardware.
 */
GLboolean mystSetVertexFormat( struct gl_context *ctx )
{
   mystContextPtr mmesa = MYST_CONTEXT( ctx );
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct vertex_buffer *VB = &tnl->vb;
   GLbitfield64 index_bitset = tnl->render_inputs_bitset;

   VB->AttribPtr[VERT_ATTRIB_POS] = VB->NdcPtr;
   mmesa->vertex_attr_count = 0;

   EMIT_ATTR( _TNL_ATTRIB_POS, EMIT_4F_VIEWPORT );
   EMIT_ATTR( _TNL_ATTRIB_COLOR0, EMIT_4UB_4F_RGBA );

   /* q joins 1/w in the perspective divide of the texture unit */
   mmesa->tex_has_q = GL_FALSE;
   if (mmesa->spec_add) {
      EMIT_ATTR( _TNL_ATTRIB_COLOR1, EMIT_4UB_4F_RGBA );
   } else if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_TEX0)) {
      if (VB->AttribPtr[_TNL_ATTRIB_TEX0]->size > 3) {
	 EMIT_ATTR( _TNL_ATTRIB_TEX0, EMIT_3F_XYW );
	 mmesa->tex_has_q = GL_TRUE;
      } else {
	 EMIT_ATTR( _TNL_ATTRIB_TEX0, EMIT_2F );
      }
   }

   mmesa->vertex_size = _tnl_install_attrs( ctx,
					    mmesa->vertex_attrs,
					    mmesa->vertex_attr_count,
					    mmesa->ViewportMatrix.m, 0 ) / 4;
   mmesa->verts = (GLubyte *) tnl->clipspace.vertex_buf;
   return GL_TRUE;
}

void mystInitVB( struct gl_context *ctx )
{
   mystContextPtr mmesa = MYST_CONTEXT(ctx);

   _tnl_init_vertices( ctx, ctx->Const.MaxArrayLockSize + 12,
		       sizeof(mystVertex) );

   mmesa->verts = (GLubyte *) TNL_CONTEXT(ctx)->clipspace.vertex_buf;
   mmesa->vertex_size = 0;
}

void mystFreeVB( struct gl_context *ctx )
{
   MYST_CONTEXT(ctx)->verts = NULL;
}
