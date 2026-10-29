/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * Vertex layout of the CL-GD5465 DRI2 driver, built with t_vertex, after
 * the s3v driver by Max Lingua <sunmax@libero.it>.
 */

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/macros.h"

#include "tnl/t_context.h"
#include "tnl/t_vertex.h"

#include "lg_context.h"
#include "lg_vb.h"

#define EMIT_ATTR( ATTR, STYLE )					\
do {									\
   lmesa->vertex_attrs[lmesa->vertex_attr_count].attrib = (ATTR);	\
   lmesa->vertex_attrs[lmesa->vertex_attr_count].format = (STYLE);	\
   lmesa->vertex_attr_count++;						\
} while (0)

#define EMIT_PAD( N )							\
do {									\
   lmesa->vertex_attrs[lmesa->vertex_attr_count].attrib = 0;		\
   lmesa->vertex_attrs[lmesa->vertex_attr_count].format = EMIT_PAD;	\
   lmesa->vertex_attrs[lmesa->vertex_attr_count].offset = (N);		\
   lmesa->vertex_attr_count++;						\
} while (0)

/**
 * Install the vertex layout the setup reads: window x y z and 1/w, RGBA
 * bytes, specular RGB with the fog factor in its alpha and texture
 * coordinate set 0.  Returns GL_FALSE if the vertices can not be expressed
 * for the hardware.
 */
GLboolean lgSetVertexFormat( struct gl_context *ctx )
{
   lgContextPtr lmesa = LG_CONTEXT( ctx );
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct vertex_buffer *VB = &tnl->vb;
   GLbitfield64 index_bitset = tnl->render_inputs_bitset;

   VB->AttribPtr[VERT_ATTRIB_POS] = VB->NdcPtr;
   lmesa->vertex_attr_count = 0;

   EMIT_ATTR( _TNL_ATTRIB_POS, EMIT_4F_VIEWPORT );
   EMIT_ATTR( _TNL_ATTRIB_COLOR0, EMIT_4UB_4F_RGBA );
   if (index_bitset & (BITFIELD64_BIT(_TNL_ATTRIB_COLOR1) |
		       BITFIELD64_BIT(_TNL_ATTRIB_FOG))) {
      if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_COLOR1))
	 EMIT_ATTR( _TNL_ATTRIB_COLOR1, EMIT_3UB_3F_RGB );
      else
	 EMIT_PAD( 3 );
      if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_FOG))
	 EMIT_ATTR( _TNL_ATTRIB_FOG, EMIT_1UB_1F );
      else
	 EMIT_PAD( 1 );
   } else {
      EMIT_PAD( 4 );
   }

   lmesa->has_tex = GL_FALSE;
   if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_TEX0)) {
      /* Projective texture coordinates need the software rasterizer */
      if (VB->AttribPtr[_TNL_ATTRIB_TEX0]->size > 3)
	 return GL_FALSE;
      EMIT_ATTR( _TNL_ATTRIB_TEX0, EMIT_2F );
      lmesa->has_tex = GL_TRUE;
   }

   lmesa->vertex_size = _tnl_install_attrs( ctx,
					    lmesa->vertex_attrs,
					    lmesa->vertex_attr_count,
					    lmesa->ViewportMatrix.m, 0 ) / 4;
   lmesa->verts = (GLubyte *) tnl->clipspace.vertex_buf;
   return GL_TRUE;
}

void lgInitVB( struct gl_context *ctx )
{
   lgContextPtr lmesa = LG_CONTEXT(ctx);

   _tnl_init_vertices( ctx, ctx->Const.MaxArrayLockSize + 12,
		       sizeof(lgVertex) );

   lmesa->verts = (GLubyte *) TNL_CONTEXT(ctx)->clipspace.vertex_buf;
   lmesa->vertex_size = 0;
}

void lgFreeVB( struct gl_context *ctx )
{
   LG_CONTEXT(ctx)->verts = NULL;
}
