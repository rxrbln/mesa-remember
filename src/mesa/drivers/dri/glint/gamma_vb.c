/*
 * Copyright 2001 by Alan Hourihane.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission to use, copy, modify, distribute, and sell this software and its
 * documentation for any purpose is hereby granted without fee, provided that
 * the above copyright notice appear in all copies and that both that
 * copyright notice and this permission notice appear in supporting
 * documentation, and that the name of Alan Hourihane not be used in
 * advertising or publicity pertaining to distribution of the software without
 * specific, written prior permission.  Alan Hourihane makes no representations
 * about the suitability of this software for any purpose.  It is provided
 * "as is" without express or implied warranty.
 *
 * ALAN HOURIHANE DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE,
 * INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS, IN NO
 * EVENT SHALL ALAN HOURIHANE BE LIABLE FOR ANY SPECIAL, INDIRECT OR
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE,
 * DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
 * TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 *
 * Authors:  Alan Hourihane, <alanh@tungstengraphics.com>
 *           Keith Whitwell, <keith@tungstengraphics.com>
 *
 * 3DLabs Gamma driver.
 */

#include "main/mtypes.h"
#include "main/macros.h"
#include "util/u_endian.h"

#include "tnl/t_context.h"
#include "tnl/t_vertex.h"

#include "gamma_context.h"
#include "gamma_vb.h"

/* Clip coordinates x y z w, the Gamma divides and applies the viewport,
 * the packed color and up to four texture coordinates.
 */
#define GAMMA_MAX_VERTEX_SIZE	(9 * sizeof(GLfloat))

#define EMIT_ATTR( ATTR, STYLE )					\
do {									\
   gmesa->vertex_attrs[gmesa->vertex_attr_count].attrib = (ATTR);	\
   gmesa->vertex_attrs[gmesa->vertex_attr_count].format = (STYLE);	\
   gmesa->vertex_attr_count++;						\
} while (0)


/**
 * Install the hardware vertex layout for the next primitives.
 */
void gammaSetVertexFormat( struct gl_context *ctx )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT( ctx );
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct vertex_buffer *VB = &tnl->vb;
   GLbitfield64 index_bitset = tnl->render_inputs_bitset;

   VB->AttribPtr[VERT_ATTRIB_POS] = VB->ClipPtr;
   gmesa->vertex_attr_count = 0;
   gmesa->vertex_tex = 0;

   EMIT_ATTR( _TNL_ATTRIB_POS, EMIT_4F );

   /* PackedColor4 holds alpha << 24 | blue << 16 | green << 8 | red */
#if UTIL_ARCH_LITTLE_ENDIAN
   EMIT_ATTR( _TNL_ATTRIB_COLOR0, EMIT_4UB_4F_RGBA );
#else
   EMIT_ATTR( _TNL_ATTRIB_COLOR0, EMIT_4UB_4F_ABGR );
#endif

   if (gmesa->CurrentTexObj &&
       (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_TEX0))) {
      if (VB->AttribPtr[_TNL_ATTRIB_TEX0]->size > 2) {
	 EMIT_ATTR( _TNL_ATTRIB_TEX0, EMIT_4F );
	 gmesa->vertex_tex = 4;
      } else {
	 EMIT_ATTR( _TNL_ATTRIB_TEX0, EMIT_2F );
	 gmesa->vertex_tex = 2;
      }
   }

   gmesa->vertex_size = _tnl_install_attrs( ctx,
					    gmesa->vertex_attrs,
					    gmesa->vertex_attr_count,
					    NULL, 0 ) / 4;
   gmesa->verts = (GLubyte *) tnl->clipspace.vertex_buf;
}


void gammaInitVB( struct gl_context *ctx )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);

   _tnl_init_vertices( ctx, ctx->Const.MaxArrayLockSize + 12,
		       GAMMA_MAX_VERTEX_SIZE );

   gmesa->verts = (GLubyte *) TNL_CONTEXT(ctx)->clipspace.vertex_buf;
   gmesa->vertex_size = 0;
}


void gammaFreeVB( struct gl_context *ctx )
{
   GAMMA_CONTEXT(ctx)->verts = NULL;
}
