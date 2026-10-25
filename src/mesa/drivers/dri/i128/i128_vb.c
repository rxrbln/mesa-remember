/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * GARETH HUGHES BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * Authors:
 *	Gareth Hughes <gareth@valinux.com>
 *	Leif Delgass <ldelgass@retinalburn.net>
 *	José Fonseca <j_r_fonseca@yahoo.co.uk>
 */

#include "main/mtypes.h"
#include "main/macros.h"
#include "util/u_endian.h"

#include "tnl/t_context.h"
#include "tnl/t_vertex.h"

#include "i128_context.h"
#include "i128_vb.h"

#define I128_MAX_VERTEX_SIZE	(I128_VTX_DWORDS * sizeof(GLfloat))

#define EMIT_ATTR( ATTR, STYLE )					\
do {									\
   mmesa->vertex_attrs[mmesa->vertex_attr_count].attrib = (ATTR);	\
   mmesa->vertex_attrs[mmesa->vertex_attr_count].format = (STYLE);	\
   mmesa->vertex_attr_count++;						\
} while (0)

#define EMIT_PAD( N )							\
do {									\
   mmesa->vertex_attrs[mmesa->vertex_attr_count].attrib = 0;		\
   mmesa->vertex_attrs[mmesa->vertex_attr_count].format = EMIT_PAD;	\
   mmesa->vertex_attrs[mmesa->vertex_attr_count].offset = (N);		\
   mmesa->vertex_attr_count++;						\
} while (0)


/**
 * Install the TRIAN_3D vertex layout x y z rhw, ARGB, {fog, RGB}, u v for
 * the next primitives and select the components the triangle packets
 * carry.  Returns GL_FALSE for projective texture coordinates.
 */
GLboolean i128SetVertexFormat( struct gl_context *ctx )
{
   i128ContextPtr mmesa = I128_CONTEXT( ctx );
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct vertex_buffer *VB = &tnl->vb;
   GLbitfield64 index_bitset = tnl->render_inputs_bitset;
   const GLuint attr = _TNL_ATTRIB_TEX0;
   GLuint fmt = 0;

   VB->AttribPtr[VERT_ATTRIB_POS] = VB->NdcPtr;
   mmesa->vertex_attr_count = 0;

   EMIT_ATTR( _TNL_ATTRIB_POS, EMIT_4F_VIEWPORT );

   /* Vertex dwords are host endian, the colors packed ARGB and {fog, RGB} */
#if UTIL_ARCH_LITTLE_ENDIAN
   EMIT_ATTR( _TNL_ATTRIB_COLOR0, EMIT_4UB_4F_BGRA );

   if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_COLOR1))
      EMIT_ATTR( _TNL_ATTRIB_COLOR1, EMIT_3UB_3F_BGR );
   else
      EMIT_PAD( 3 );

   if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_FOG))
      EMIT_ATTR( _TNL_ATTRIB_FOG, EMIT_1UB_1F );
   else
      EMIT_PAD( 1 );
#else
   EMIT_ATTR( _TNL_ATTRIB_COLOR0, EMIT_4UB_4F_ARGB );

   if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_FOG))
      EMIT_ATTR( _TNL_ATTRIB_FOG, EMIT_1UB_1F );
   else
      EMIT_PAD( 1 );

   if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_COLOR1))
      EMIT_ATTR( _TNL_ATTRIB_COLOR1, EMIT_3UB_3F_RGB );
   else
      EMIT_PAD( 3 );
#endif

   if (mmesa->CurrentTexObj && (index_bitset & BITFIELD64_BIT(attr))) {
      if (VB->AttribPtr[attr]->size > 3)
	 return GL_FALSE;
      EMIT_ATTR( attr, EMIT_2F );
      fmt |= I128_TRI_W | I128_TRI_UV;
   } else {
      EMIT_PAD( 2 * sizeof(GLfloat) );
   }

   if (mmesa->setup.ctrl_3d & (I128_TC_SPE | I128_TC_FEN))
      fmt |= I128_TRI_S;

   mmesa->vertex_size = _tnl_install_attrs( ctx,
					    mmesa->vertex_attrs,
					    mmesa->vertex_attr_count,
					    mmesa->ViewportMatrix.m, 0 ) / 4;
   mmesa->tnl_index_bitset = index_bitset;
   mmesa->verts = (GLubyte *) tnl->clipspace.vertex_buf;

   /* A new vertex format starts a new triangle packet */
   if (fmt != mmesa->tri_fmt) {
      mmesa->tri_fmt = fmt;
      mmesa->tri_hdr = ~0u;
   }
   return GL_TRUE;
}


void i128InitVB( struct gl_context *ctx )
{
   i128ContextPtr mmesa = I128_CONTEXT(ctx);

   _tnl_init_vertices( ctx, ctx->Const.MaxArrayLockSize + 12,
		       I128_MAX_VERTEX_SIZE );

   mmesa->verts = (GLubyte *) TNL_CONTEXT(ctx)->clipspace.vertex_buf;
   mmesa->vertex_size = 0;
   mmesa->tri_fmt = 0;
}


void i128FreeVB( struct gl_context *ctx )
{
   I128_CONTEXT(ctx)->verts = NULL;
}
