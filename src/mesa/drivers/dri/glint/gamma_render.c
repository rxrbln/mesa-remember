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
 *
 * 3DLabs Gamma driver.
 *
 */

#include "main/mtypes.h"
#include "main/macros.h"

#include "tnl/t_context.h"

#include "gamma_context.h"
#include "gamma_tris.h"
#include "gamma_vb.h"

/* Unclipped primitives are sent whole, the Gamma assembles strips, fans,
 * quads and polygons itself.
 */
static GLboolean gamma_run_render( struct gl_context *ctx,
				   struct tnl_pipeline_stage *stage )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct vertex_buffer *VB = &tnl->vb;
   unsigned max_dwords;
   GLuint i;

   if (gmesa->Fallback || VB->ClipOrMask || VB->Elts ||
       ctx->Light.ShadeModel == GL_FLAT)
      return GL_TRUE;

   tnl->Driver.Render.Start( ctx );

   /* Primitives continued over several vertex buffers and those not
    * fitting one submission take the generic path.
    */
   max_dwords = GAMMA_CMDBUF_FLUSH_DWORDS / 2;
   for (i = 0; i < VB->PrimitiveCount; i++) {
      const struct _mesa_prim *prim = &VB->Primitive[i];

      if (!prim->begin || !prim->end || prim->mode > GL_POLYGON ||
	  prim->count * GAMMA_VERTEX_DWORDS(gmesa) > max_dwords)
	 return GL_TRUE;
   }

   tnl->Driver.Render.BuildVertices( ctx, 0, VB->Count, ~0 );

   for (i = 0; i < VB->PrimitiveCount; i++) {
      const struct _mesa_prim *prim = &VB->Primitive[i];
      const unsigned ndw = prim->count * GAMMA_VERTEX_DWORDS(gmesa);
      uint32_t *p;
      GLuint j;

      if (!prim->count)
	 continue;

      if (!gammaStartPrimitive( gmesa, gamma_hw_prim[prim->mode], ndw ))
	 break;

      p = gamma_cmdbuf_regs_begin( &gmesa->cmdbuf, ndw );
      if (!p)
	 break;
      for (j = prim->start; j < prim->start + prim->count; j++) {
	 const GLuint *v = gamma_vertex( gmesa, j );

	 p = gamma_emit_vertex( gmesa, p, v, v[4] );
      }
      gamma_cmdbuf_regs_end( &gmesa->cmdbuf, p );
      gammaEndPrimitive( gmesa );
   }

   tnl->Driver.Render.Finish( ctx );

   return GL_FALSE;		/* finished the pipe */
}


const struct tnl_pipeline_stage _gamma_render_stage =
{
   "gamma render",
   NULL,
   NULL,
   NULL,
   NULL,
   gamma_run_render
};
