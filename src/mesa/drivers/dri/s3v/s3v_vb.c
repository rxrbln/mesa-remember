/*
 * Author: Max Lingua <sunmax@libero.it>
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * Vertex layout of the DRI2 port, built with t_vertex.
 */

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/macros.h"

#include "tnl/t_context.h"
#include "tnl/t_vertex.h"

#include "s3v_context.h"
#include "s3v_vb.h"

#define EMIT_ATTR( ATTR, STYLE )					\
do {									\
   vmesa->vertex_attrs[vmesa->vertex_attr_count].attrib = (ATTR);	\
   vmesa->vertex_attrs[vmesa->vertex_attr_count].format = (STYLE);	\
   vmesa->vertex_attr_count++;						\
} while (0)

/**
 * Install the vertex layout the triangle setup reads: window x y z and
 * 1/w, RGBA bytes and texture coordinate set 0.  Returns GL_FALSE if
 * the vertices can not be expressed for the hardware.
 */
GLboolean s3vSetVertexFormat( struct gl_context *ctx )
{
   s3vContextPtr vmesa = S3V_CONTEXT( ctx );
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct vertex_buffer *VB = &tnl->vb;
   GLbitfield64 index_bitset = tnl->render_inputs_bitset;

   VB->AttribPtr[VERT_ATTRIB_POS] = VB->NdcPtr;
   vmesa->vertex_attr_count = 0;

   EMIT_ATTR( _TNL_ATTRIB_POS, EMIT_4F_VIEWPORT );
   EMIT_ATTR( _TNL_ATTRIB_COLOR0, EMIT_4UB_4F_RGBA );

   if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_TEX0)) {
      /* Projective texture coordinates need the software rasterizer */
      if (VB->AttribPtr[_TNL_ATTRIB_TEX0]->size > 3)
	 return GL_FALSE;
      EMIT_ATTR( _TNL_ATTRIB_TEX0, EMIT_2F );
   }

   vmesa->vertex_size = _tnl_install_attrs( ctx,
					    vmesa->vertex_attrs,
					    vmesa->vertex_attr_count,
					    vmesa->ViewportMatrix.m, 0 ) / 4;
   vmesa->verts = (GLubyte *) tnl->clipspace.vertex_buf;
   return GL_TRUE;
}

void s3vInitVB( struct gl_context *ctx )
{
   s3vContextPtr vmesa = S3V_CONTEXT(ctx);

   _tnl_init_vertices( ctx, ctx->Const.MaxArrayLockSize + 12,
		       sizeof(s3vVertex) );

   vmesa->verts = (GLubyte *) TNL_CONTEXT(ctx)->clipspace.vertex_buf;
   vmesa->vertex_size = 0;
}

void s3vFreeVB( struct gl_context *ctx )
{
   S3V_CONTEXT(ctx)->verts = NULL;
}
