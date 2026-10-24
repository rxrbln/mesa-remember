/*
 * Copyright 2000-2001 VA Linux Systems, Inc.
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
 * VA LINUX SYSTEMS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors:
 *    Keith Whitwell <keith@tungstengraphics.com>
 */

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "util/u_endian.h"

#include "tnl/t_context.h"
#include "tnl/t_vertex.h"
#include "swrast/swrast.h"

#include "mgacontext.h"
#include "mgavb.h"
#include "mgatris.h"
#include "mgaioctl.h"
#include "mga_xmesa.h"


/* The WARP setup pipes take a fixed vertex layout:  x y z rhw, diffuse
 * BGRA, specular BGR with the fog factor in alpha, s0 t0 and for the
 * dual texture pipes s1 t1.
 */
#define TEX0_VERTEX_FORMAT      (MGA_A|MGA_S|MGA_F)
#define TEX1_VERTEX_FORMAT      (MGA_A|MGA_S|MGA_F|MGA_T2)

#define MGA_MAX_VERTEX_SIZE	(10 * sizeof(GLfloat))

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
 * Select the WARP pipe for the enabled texture units.
 */
void mgaChooseVertexState( struct gl_context *ctx )
{
   mgaContextPtr mmesa = MGA_CONTEXT( ctx );
   GLuint format = (ctx->Texture._EnabledCoordUnits & 0x3) == 0x3
      ? TEX1_VERTEX_FORMAT : TEX0_VERTEX_FORMAT;

   if (format != mmesa->vertex_format) {
      FLUSH_BATCH(mmesa);
      mmesa->dirty |= MGA_UPLOAD_PIPE;
      mmesa->vertex_format = format;
   }
}


/**
 * Install the hardware vertex layout for the next primitives.  Returns
 * GL_FALSE if the vertices can not be expressed for the hardware.
 */
GLboolean mgaSetVertexFormat( struct gl_context *ctx )
{
   mgaContextPtr mmesa = MGA_CONTEXT( ctx );
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct vertex_buffer *VB = &tnl->vb;
   GLbitfield64 index_bitset = tnl->render_inputs_bitset;
   GLuint units = (mmesa->vertex_format & MGA_T2) ? 2 : 1;
   GLuint i;

   VB->AttribPtr[VERT_ATTRIB_POS] = VB->NdcPtr;
   mmesa->vertex_attr_count = 0;

   EMIT_ATTR( _TNL_ATTRIB_POS, EMIT_4F_VIEWPORT );

   /* Vertex dwords are host endian, colors are BGRA in a little-endian
    * dword with the fog factor in the specular alpha.
    */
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

   /* Texture coordinates go in hardware unit order, see tmu_source */
   for (i = 0; i < units; i++) {
      const GLuint attr = _TNL_ATTRIB_TEX(mmesa->tmu_source[i]);

      if (index_bitset & BITFIELD64_BIT(attr)) {
	 if (VB->AttribPtr[attr]->size > 3)
	    return GL_FALSE;
	 EMIT_ATTR( attr, EMIT_2F );
      } else {
	 EMIT_PAD( 2 * sizeof(GLfloat) );
      }
   }

   mmesa->vertex_size = _tnl_install_attrs( ctx,
					    mmesa->vertex_attrs,
					    mmesa->vertex_attr_count,
					    mmesa->ViewportMatrix.m, 0 ) / 4;
   mmesa->tnl_index_bitset = index_bitset;

   mmesa->verts = (GLubyte *) tnl->clipspace.vertex_buf;
   return GL_TRUE;
}


void mgaInitVB( struct gl_context *ctx )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);

   _tnl_init_vertices( ctx, ctx->Const.MaxArrayLockSize + 12,
		       MGA_MAX_VERTEX_SIZE );

   mmesa->verts = (GLubyte *) TNL_CONTEXT(ctx)->clipspace.vertex_buf;
   mmesa->dirty |= MGA_UPLOAD_PIPE;
   mmesa->vertex_format = TEX0_VERTEX_FORMAT;
   mmesa->vertex_size = 0;
}


void mgaFreeVB( struct gl_context *ctx )
{
   MGA_CONTEXT(ctx)->verts = NULL;
}
