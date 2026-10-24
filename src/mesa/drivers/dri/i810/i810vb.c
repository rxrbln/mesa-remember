/*
 * GLX Hardware Device Driver for Intel i810
 * Copyright (C) 1999 Keith Whitwell
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * KEITH WHITWELL, OR ANY OTHER CONTRIBUTORS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE
 * OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 *
 */
 

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "main/state.h"
#include "util/u_endian.h"

#include "tnl/t_context.h"
#include "tnl/t_vertex.h"
#include "swrast/swrast.h"

#include "i810context.h"
#include "i810vb.h"
#include "i810ioctl.h"
#include "i810state.h"

/* The hardware vertex is x y z rhw, the diffuse color, the specular color
 * with the fog factor in alpha and up to two texture coordinate sets, as
 * selected by GFX_OP_VERTEX_FMT.
 */
#define I810_MAX_VERTEX_SIZE	(10 * sizeof(GLfloat))

#define EMIT_ATTR( ATTR, STYLE )					\
do {									\
   imesa->vertex_attrs[imesa->vertex_attr_count].attrib = (ATTR);	\
   imesa->vertex_attrs[imesa->vertex_attr_count].format = (STYLE);	\
   imesa->vertex_attr_count++;						\
} while (0)

#define EMIT_PAD( N )							\
do {									\
   imesa->vertex_attrs[imesa->vertex_attr_count].attrib = 0;		\
   imesa->vertex_attrs[imesa->vertex_attr_count].format = EMIT_PAD;	\
   imesa->vertex_attrs[imesa->vertex_attr_count].offset = (N);		\
   imesa->vertex_attr_count++;						\
} while (0)


/**
 * Select the hardware vertex format for the enabled units and colors.
 */
void i810ChooseVertexState( struct gl_context *ctx )
{
   i810ContextPtr imesa = I810_CONTEXT( ctx );
   GLuint vf = GFX_OP_VERTEX_FMT | VF_RGBA_ENABLE | VF_XYZW;

   if (_mesa_need_secondary_color(ctx) || ctx->Fog.Enabled)
      vf |= VF_SPEC_FOG_ENABLE;

   if (ctx->Texture._EnabledCoordUnits & 0x2)
      vf |= VF_TEXCOORD_COUNT_2;
   else if (ctx->Texture._EnabledCoordUnits & 0x1)
      vf |= VF_TEXCOORD_COUNT_1;
   else
      vf |= VF_TEXCOORD_COUNT_0;

   if (vf != imesa->Setup[I810_CTXREG_VF]) {
      I810_STATECHANGE(imesa, I810_UPLOAD_CTX);
      imesa->Setup[I810_CTXREG_VF] = vf;
   }
}


/**
 * Install the hardware vertex layout for the next primitives.  Returns
 * GL_FALSE if the vertices can not be expressed for the hardware.
 */
GLboolean i810SetVertexFormat( struct gl_context *ctx )
{
   i810ContextPtr imesa = I810_CONTEXT( ctx );
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct vertex_buffer *VB = &tnl->vb;
   GLbitfield64 index_bitset = tnl->render_inputs_bitset;
   const GLuint vf = imesa->Setup[I810_CTXREG_VF];
   const GLuint units = (vf >> VF_TEXCOORD_COUNT_SHIFT) & 0x3;
   GLuint i, size;

   VB->AttribPtr[VERT_ATTRIB_POS] = VB->NdcPtr;
   imesa->vertex_attr_count = 0;

   EMIT_ATTR( _TNL_ATTRIB_POS, EMIT_4F_VIEWPORT );

   /* Vertex dwords are host endian, colors are BGRA in a little-endian
    * dword with the fog factor in the specular alpha.
    */
#if UTIL_ARCH_LITTLE_ENDIAN
   EMIT_ATTR( _TNL_ATTRIB_COLOR0, EMIT_4UB_4F_BGRA );

   if (vf & VF_SPEC_FOG_ENABLE) {
      if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_COLOR1))
	 EMIT_ATTR( _TNL_ATTRIB_COLOR1, EMIT_3UB_3F_BGR );
      else
	 EMIT_PAD( 3 );

      if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_FOG))
	 EMIT_ATTR( _TNL_ATTRIB_FOG, EMIT_1UB_1F );
      else
	 EMIT_PAD( 1 );
   }
#else
   EMIT_ATTR( _TNL_ATTRIB_COLOR0, EMIT_4UB_4F_ARGB );

   if (vf & VF_SPEC_FOG_ENABLE) {
      if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_FOG))
	 EMIT_ATTR( _TNL_ATTRIB_FOG, EMIT_1UB_1F );
      else
	 EMIT_PAD( 1 );

      if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_COLOR1))
	 EMIT_ATTR( _TNL_ATTRIB_COLOR1, EMIT_3UB_3F_RGB );
      else
	 EMIT_PAD( 3 );
   }
#endif

   /* Projective texture coordinates need the software rasterizer */
   for (i = 0; i < units; i++) {
      const GLuint attr = _TNL_ATTRIB_TEX(i);

      if (index_bitset & BITFIELD64_BIT(attr)) {
	 if (VB->AttribPtr[attr]->size > 3)
	    return GL_FALSE;
	 EMIT_ATTR( attr, EMIT_2F );
      } else {
	 EMIT_PAD( 2 * sizeof(GLfloat) );
      }
   }

   size = _tnl_install_attrs( ctx, imesa->vertex_attrs,
			      imesa->vertex_attr_count,
			      imesa->ViewportMatrix.m, 0 ) / 4;

   if (size != imesa->vertex_size)
      FLUSH_BATCH( imesa );

   imesa->vertex_size = size;
   imesa->specoffset = (vf & VF_SPEC_FOG_ENABLE) ? 5 : 0;
   imesa->tnl_index_bitset = index_bitset;
   imesa->verts = (GLubyte *) tnl->clipspace.vertex_buf;
   return GL_TRUE;
}


void i810InitVB( struct gl_context *ctx )
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);

   _tnl_init_vertices( ctx, ctx->Const.MaxArrayLockSize + 12,
		       I810_MAX_VERTEX_SIZE );

   imesa->verts = (GLubyte *) TNL_CONTEXT(ctx)->clipspace.vertex_buf;
   imesa->vertex_size = 0;
}


void i810FreeVB( struct gl_context *ctx )
{
   I810_CONTEXT(ctx)->verts = NULL;
}
