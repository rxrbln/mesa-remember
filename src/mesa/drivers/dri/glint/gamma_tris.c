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

#include <stdio.h>

#include "main/mtypes.h"
#include "main/macros.h"
#include "main/state.h"
#include "main/framebuffer.h"

#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "tnl/t_context.h"
#include "tnl/t_pipeline.h"

#include "gamma_context.h"
#include "gamma_ioctl.h"
#include "gamma_tris.h"
#include "gamma_vb.h"

const GLuint gamma_hw_prim[GL_POLYGON + 1] = {
   B_PrimType_Points,
   B_PrimType_Lines,
   B_PrimType_LineLoop,
   B_PrimType_LineStrip,
   B_PrimType_Triangles,
   B_PrimType_TriangleStrip,
   B_PrimType_TriangleFan,
   B_PrimType_Quads,
   B_PrimType_QuadStrip,
   B_PrimType_Polygon
};

/***********************************************************************
 *                    Begin / End of hardware primitives               *
 ***********************************************************************/

void gammaEndPrimitive( gammaContextPtr gmesa )
{
   uint32_t *p;

   if (!gmesa->hw_primitive)
      return;

   gmesa->hw_primitive = 0;
   p = gamma_cmdbuf_regs_begin( &gmesa->cmdbuf, 4 );
   if (!p)
      return;
   if (gmesa->Begin & B_AntiAliasEnable)
      OUT(p, FlushSpan, 0);
   OUT(p, End, 0);
   gamma_cmdbuf_regs_end( &gmesa->cmdbuf, p );
}

/**
 * Open a hardware primitive with room for ndw dwords of vertex data.
 * Returns GL_FALSE if there is no render target.
 */
GLboolean gammaStartPrimitive( gammaContextPtr gmesa, GLuint prim,
			       unsigned ndw )
{
   struct gamma_cmdbuf *cb = &gmesa->cmdbuf;
   uint32_t *p;

   if (gmesa->hw_primitive == prim && !gmesa->dirty &&
       cb->used + ndw + 4 <= GAMMA_CMDBUF_FLUSH_DWORDS)
      return GL_TRUE;

   gammaEndPrimitive( gmesa );

   if (!gammaEmitState( gmesa, ndw + 6 ))
      return GL_FALSE;

   p = gamma_cmdbuf_regs_begin( cb, 2 );
   if (!p)
      return GL_FALSE;
   OUT(p, Begin, gmesa->Begin | prim);
   gamma_cmdbuf_regs_end( cb, p );
   gmesa->hw_primitive = prim;
   return GL_TRUE;
}

/***********************************************************************
 *                    Primitives from the tnl render stage             *
 ***********************************************************************/

static void gamma_emit_prim( gammaContextPtr gmesa, GLuint prim,
			     const GLuint *elts, GLuint n )
{
   const GLboolean flat = gmesa->glCtx.Light.ShadeModel == GL_FLAT;
   const GLuint color = gamma_vertex( gmesa, elts[n - 1] )[4];
   uint32_t *p;
   GLuint i;

   if (!gammaStartPrimitive( gmesa, prim, n * GAMMA_VERTEX_DWORDS(gmesa) ))
      return;

   p = gamma_cmdbuf_regs_begin( &gmesa->cmdbuf,
				n * GAMMA_VERTEX_DWORDS(gmesa) );
   if (!p)
      return;

   /* The provoking vertex color is sent with every vertex when flat */
   for (i = 0; i < n; i++) {
      const GLuint *v = gamma_vertex( gmesa, elts[i] );

      p = gamma_emit_vertex( gmesa, p, v, flat ? color : v[4] );
   }
   gamma_cmdbuf_regs_end( &gmesa->cmdbuf, p );
}

static void gamma_points( struct gl_context *ctx, GLuint first, GLuint last )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);
   const struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
   GLuint i;

   for (i = first; i < last; i++) {
      const GLuint e = VB->Elts ? VB->Elts[i] : i;

      if (VB->ClipMask[e] == 0)
	 gamma_emit_prim( gmesa, B_PrimType_Points, &e, 1 );
   }
}

static void gamma_line( struct gl_context *ctx, GLuint e0, GLuint e1 )
{
   const GLuint e[2] = { e0, e1 };

   gamma_emit_prim( GAMMA_CONTEXT(ctx), B_PrimType_Lines, e, 2 );
}

static void gamma_triangle( struct gl_context *ctx,
			    GLuint e0, GLuint e1, GLuint e2 )
{
   const GLuint e[3] = { e0, e1, e2 };

   gamma_emit_prim( GAMMA_CONTEXT(ctx), B_PrimType_Triangles, e, 3 );
}

static void gamma_quad( struct gl_context *ctx,
			GLuint e0, GLuint e1, GLuint e2, GLuint e3 )
{
   const GLuint e[4] = { e0, e1, e2, e3 };

   gamma_emit_prim( GAMMA_CONTEXT(ctx), B_PrimType_Quads, e, 4 );
}

static void gammaRenderClippedPoly( struct gl_context *ctx,
				    const GLuint *elts, GLuint n )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   GLuint prim = gmesa->render_primitive;

   _tnl_RenderClippedPolygon( ctx, elts, n );

   if (prim != GL_POLYGON)
      tnl->Driver.Render.PrimitiveNotify( ctx, prim );
}

/***********************************************************************
 *                    Choose render functions                          *
 ***********************************************************************/

/* Two-sided lighting, unfilled polygons and the separate specular color
 * have no hardware vertex attributes, they use the software rasterizer.
 */
void gammaChooseRenderState( struct gl_context *ctx )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);
   const GLboolean tri_fallback =
      (ctx->Light.Enabled && ctx->Light.Model.TwoSide) ||
      ctx->Polygon.FrontMode != GL_FILL ||
      ctx->Polygon.BackMode != GL_FILL ||
      _mesa_need_secondary_color(ctx);

   FALLBACK( gmesa, GAMMA_FALLBACK_TRI, tri_fallback );
}

static void gammaRenderPrimitive( struct gl_context *ctx, GLenum prim )
{
   GAMMA_CONTEXT(ctx)->render_primitive = prim;
}

static void gammaRenderStart( struct gl_context *ctx )
{
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);

   gammaSetVertexFormat( ctx );

   if (_mesa_is_front_buffer_drawing( ctx->DrawBuffer ))
      gmesa->front_buffer_dirty = GL_TRUE;
}

static void gammaRenderFinish( struct gl_context *ctx )
{
   if (GAMMA_CONTEXT(ctx)->Fallback)
      _swrast_flush( ctx );
}

/***********************************************************************
 *               Manage total rasterization fallbacks                  *
 ***********************************************************************/

static const char * const fallbackStrings[] = {
   "Texture mode",
   "Render target",
   "Software depth buffer",
   "Stencil",
   "glRenderMode(selection or feedback)",
   "Fog",
   "Two-sided lighting, unfilled polygons or separate specular",
   "Blend mode",
   "Rasterization disabled by option"
};

static const char *getFallbackString( GLuint bit )
{
   int i = 0;

   while (bit > 1) {
      i++;
      bit >>= 1;
   }
   return fallbackStrings[i];
}

void gammaFallback( gammaContextPtr gmesa, GLuint bit, GLboolean mode )
{
   struct gl_context *ctx = &gmesa->glCtx;
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   GLuint oldfallback = gmesa->Fallback;

   if (mode) {
      gmesa->Fallback |= bit;
      if (oldfallback == 0) {
	 FLUSH_BATCH( gmesa );
	 _swsetup_Wakeup( ctx );
	 gmesa->RenderIndex = ~0;
	 if (GAMMA_DEBUG & DEBUG_VERBOSE_FALLBACK)
	    fprintf(stderr, "glint begin rasterization fallback: 0x%x %s\n",
		    bit, getFallbackString( bit ));
      }
   } else {
      gmesa->Fallback &= ~bit;
      if (oldfallback == bit) {
	 _swrast_flush( ctx );
	 tnl->Driver.Render.Start = gammaRenderStart;
	 tnl->Driver.Render.PrimitiveNotify = gammaRenderPrimitive;
	 tnl->Driver.Render.Finish = gammaRenderFinish;
	 tnl->Driver.Render.BuildVertices = _tnl_build_vertices;
	 tnl->Driver.Render.CopyPV = _tnl_copy_pv;
	 tnl->Driver.Render.Interp = _tnl_interp;
	 tnl->Driver.Render.Points = gamma_points;
	 tnl->Driver.Render.Line = gamma_line;
	 tnl->Driver.Render.Triangle = gamma_triangle;
	 tnl->Driver.Render.Quad = gamma_quad;
	 tnl->Driver.Render.PrimTabVerts = _tnl_render_tab_verts;
	 tnl->Driver.Render.PrimTabElts = _tnl_render_tab_elts;
	 tnl->Driver.Render.ClippedLine = _tnl_RenderClippedLine;
	 tnl->Driver.Render.ClippedPolygon = gammaRenderClippedPoly;
	 _tnl_need_projected_coords( ctx, GL_FALSE );
	 _tnl_invalidate_vertex_state( ctx, ~0 );
	 _tnl_invalidate_vertices( ctx, ~0 );
	 gmesa->vertex_size = 0;
	 gmesa->RenderIndex = 0;
	 if (GAMMA_DEBUG & DEBUG_VERBOSE_FALLBACK)
	    fprintf(stderr, "glint end rasterization fallback: 0x%x %s\n",
		    bit, getFallbackString( bit ));
      }
   }
}


void gammaDDInitTriFuncs( struct gl_context *ctx )
{
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   gammaContextPtr gmesa = GAMMA_CONTEXT(ctx);

   gmesa->RenderIndex = 0;

   tnl->Driver.Render.Start              = gammaRenderStart;
   tnl->Driver.Render.Finish             = gammaRenderFinish;
   tnl->Driver.Render.PrimitiveNotify    = gammaRenderPrimitive;
   tnl->Driver.Render.ResetLineStipple   = _swrast_ResetLineStipple;
   tnl->Driver.Render.BuildVertices      = _tnl_build_vertices;
   tnl->Driver.Render.CopyPV             = _tnl_copy_pv;
   tnl->Driver.Render.Interp             = _tnl_interp;
   tnl->Driver.Render.Points             = gamma_points;
   tnl->Driver.Render.Line               = gamma_line;
   tnl->Driver.Render.Triangle           = gamma_triangle;
   tnl->Driver.Render.Quad               = gamma_quad;
   tnl->Driver.Render.PrimTabVerts       = _tnl_render_tab_verts;
   tnl->Driver.Render.PrimTabElts        = _tnl_render_tab_elts;
   tnl->Driver.Render.ClippedLine        = _tnl_RenderClippedLine;
   tnl->Driver.Render.ClippedPolygon     = gammaRenderClippedPoly;

   _tnl_need_projected_coords( ctx, GL_FALSE );
}
