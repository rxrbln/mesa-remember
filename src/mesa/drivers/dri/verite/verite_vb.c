/* -*- mode: c; c-basic-offset: 3 -*- */
/*
 * Copyright 2000 Gareth Hughes
 * Copyright 2026 René Rebe <rene@exactco.de>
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
#include "main/state.h"

#include "tnl/t_context.h"
#include "tnl/t_vertex.h"

#include "verite_context.h"
#include "verite_ioctl.h"
#include "verite_vb.h"

#define VERITE_MAX_VERTEX_SIZE	(VERITE_VTX_DWORDS * sizeof(GLfloat))

#define EMIT_ATTR( ATTR, STYLE )					\
do {									\
   vmesa->vertex_attrs[vmesa->vertex_attr_count].attrib = (ATTR);	\
   vmesa->vertex_attrs[vmesa->vertex_attr_count].format = (STYLE);	\
   vmesa->vertex_attr_count++;						\
} while (0)

#define EMIT_PAD( N )							\
do {									\
   vmesa->vertex_attrs[vmesa->vertex_attr_count].attrib = 0;		\
   vmesa->vertex_attrs[vmesa->vertex_attr_count].format = EMIT_PAD;	\
   vmesa->vertex_attrs[vmesa->vertex_attr_count].offset = (N);		\
   vmesa->vertex_attr_count++;						\
} while (0)


/**
 * Install the vertex layout of verite_vertex_t for the next primitives and
 * select the microcode vertex format and its contents.
 */
GLboolean veriteSetVertexFormat( struct gl_context *ctx )
{
   static const GLubyte attr_words[6] = { 0, 3, 4, 1, 4, 5 };
   static const GLubyte geom_words[4] = { 2, 3, 5, 6 };
   veriteContextPtr vmesa = VERITE_CONTEXT( ctx );
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct vertex_buffer *VB = &tnl->vb;
   const GLbitfield64 index_bitset = tnl->render_inputs_bitset;
   const GLuint tex = _TNL_ATTRIB_TEX0;
   GLuint emit = 0, geom, attr, fmt;

   VB->AttribPtr[VERT_ATTRIB_POS] = VB->NdcPtr;
   vmesa->vertex_attr_count = 0;

   /* X Y Z 1/w, colour and specular bytes in memory order on any host */
   EMIT_ATTR( _TNL_ATTRIB_POS, EMIT_4F_VIEWPORT );
   EMIT_ATTR( _TNL_ATTRIB_COLOR0, EMIT_4UB_4F_RGBA );

   if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_COLOR1))
      EMIT_ATTR( _TNL_ATTRIB_COLOR1, EMIT_3UB_3F_RGB );
   else
      EMIT_PAD( 3 );

   if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_FOG))
      EMIT_ATTR( _TNL_ATTRIB_FOG, EMIT_1UB_1F );
   else
      EMIT_PAD( 1 );

   if (vmesa->CurrentTexObj && (index_bitset & BITFIELD64_BIT(tex))) {
      if (VB->AttribPtr[tex]->size == 4) {
	 EMIT_ATTR( tex, EMIT_3F_XYW );
	 emit |= VERITE_EMIT_UV | VERITE_EMIT_PROJ;
      } else {
	 EMIT_ATTR( tex, EMIT_2F );
	 EMIT_PAD( sizeof(GLfloat) );
	 emit |= VERITE_EMIT_UV;
      }
      emit |= vmesa->emit_tex;
   } else {
      EMIT_PAD( 3 * sizeof(GLfloat) );
   }

   if (vmesa->need_alpha)
      emit |= VERITE_EMIT_ALPHA;
   if (ctx->Fog.Enabled && (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_FOG)))
      emit |= VERITE_EMIT_FOG;
   if (ctx->Depth.Test && vmesa->depth_rb)
      emit |= VERITE_EMIT_Z;
   if (!(emit & VERITE_EMIT_UV) && _mesa_need_secondary_color(ctx) &&
       (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_COLOR1)))
      emit |= VERITE_EMIT_SPEC;

   geom = ((emit & VERITE_EMIT_UV) ? VERITE_GEOM_XYUVQ : VERITE_GEOM_XY) +
	  ((emit & VERITE_EMIT_Z) ? 1 : 0);
   if (emit & VERITE_EMIT_FOG)
      attr = (emit & VERITE_EMIT_ALPHA) ? VERITE_ATTR_KAF : VERITE_ATTR_KF;
   else
      attr = (emit & VERITE_EMIT_ALPHA) ? VERITE_ATTR_KA : VERITE_ATTR_K;
   fmt = VERITE_VTX_FMT(geom, attr);

   vmesa->vertex_size = _tnl_install_attrs( ctx,
					    vmesa->vertex_attrs,
					    vmesa->vertex_attr_count,
					    vmesa->ViewportMatrix.m, 0 ) / 4;
   vmesa->verts = (GLubyte *) tnl->clipspace.vertex_buf;

   /* A new vertex format starts a new primitive packet */
   if (fmt != vmesa->vtx_fmt || emit != vmesa->emit) {
      vmesa->vtx_fmt = fmt;
      vmesa->vtx_words = attr_words[attr] + geom_words[geom];
      vmesa->emit = emit;
      FLUSH_BATCH( vmesa );
   }
   return GL_TRUE;
}


void veriteInitVB( struct gl_context *ctx )
{
   veriteContextPtr vmesa = VERITE_CONTEXT(ctx);

   _tnl_init_vertices( ctx, ctx->Const.MaxArrayLockSize + 12,
		       VERITE_MAX_VERTEX_SIZE );

   vmesa->verts = (GLubyte *) TNL_CONTEXT(ctx)->clipspace.vertex_buf;
   vmesa->vertex_size = 0;
   vmesa->vtx_fmt = 0;
}


void veriteFreeVB( struct gl_context *ctx )
{
   VERITE_CONTEXT(ctx)->verts = NULL;
}
