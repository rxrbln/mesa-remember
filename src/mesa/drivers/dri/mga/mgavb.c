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
#include "main/state.h"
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

/* Vertex setup of the template for the layout above, the DRI1 driver's */
#define MGA_TEX1_BIT       0x1
#define MGA_TEX0_BIT       0x2
#define MGA_RGBA_BIT       0x4
#define MGA_SPEC_BIT       0x8
#define MGA_FOG_BIT        0x10
#define MGA_XYZW_BIT       0x20
#define MGA_MAX_SETUP      0x40

static struct {
   void                (*emit)( struct gl_context *, GLuint, GLuint, void *, GLuint );
   tnl_interp_func      interp;
   tnl_copy_pv_func     copy_pv;
   GLboolean           (*check_tex_sizes)( struct gl_context *ctx );
   GLuint               vertex_size;
   GLuint               vertex_format;
} setup_tab[MGA_MAX_SETUP];

#define TINY_VERTEX_FORMAT      0
#define NOTEX_VERTEX_FORMAT     0
#define PROJ_TEX1_VERTEX_FORMAT 0
#define TEX2_VERTEX_FORMAT      0
#define TEX3_VERTEX_FORMAT      0
#define PROJ_TEX3_VERTEX_FORMAT 0

#define DO_XYZW (IND & MGA_XYZW_BIT)
#define DO_RGBA (IND & MGA_RGBA_BIT)
#define DO_SPEC (IND & MGA_SPEC_BIT)
#define DO_FOG  (IND & MGA_FOG_BIT)
#define DO_TEX0 (IND & MGA_TEX0_BIT)
#define DO_TEX1 (IND & MGA_TEX1_BIT)
#define DO_TEX2 0
#define DO_TEX3 0
#define DO_PTEX 0

#define VERTEX mgaVertex
#define VERTEX_COLOR mga_color_t
#define LOCALVARS mgaContextPtr mmesa = MGA_CONTEXT(ctx);
#define GET_VIEWPORT_MAT() mmesa->ViewportMatrix.m
#define GET_TEXSOURCE(n)  mmesa->tmu_source[n]
#define GET_VERTEX_FORMAT() mmesa->vertex_format
#define GET_VERTEX_STORE() mmesa->verts
#define GET_VERTEX_SIZE() (mmesa->vertex_size * sizeof(GLuint))

#define HAVE_HW_VIEWPORT    0
#define HAVE_HW_DIVIDE      0
#define HAVE_RGBA_COLOR     0
#define HAVE_TINY_VERTICES  0
#define HAVE_NOTEX_VERTICES 0
#define HAVE_TEX0_VERTICES  1
#define HAVE_TEX1_VERTICES  1
#define HAVE_TEX2_VERTICES  0
#define HAVE_TEX3_VERTICES  0
#define HAVE_PTEX_VERTICES  0

#define PTEX_FALLBACK() FALLBACK(ctx, MGA_FALLBACK_TEXTURE, 1)

#define INTERP_VERTEX setup_tab[mmesa->setup_index].interp
#define COPY_PV_VERTEX setup_tab[mmesa->setup_index].copy_pv

#define TAG(x) mga_##x
#include "tnl_dd/t_dd_vb.c"

#define IND (MGA_XYZW_BIT|MGA_RGBA_BIT)
#define TAG(x) x##_wg
#include "tnl_dd/t_dd_vbtmp.h"

#define IND (MGA_XYZW_BIT|MGA_RGBA_BIT|MGA_SPEC_BIT)
#define TAG(x) x##_wgs
#include "tnl_dd/t_dd_vbtmp.h"

#define IND (MGA_XYZW_BIT|MGA_RGBA_BIT|MGA_TEX0_BIT)
#define TAG(x) x##_wgt0
#include "tnl_dd/t_dd_vbtmp.h"

#define IND (MGA_XYZW_BIT|MGA_RGBA_BIT|MGA_TEX0_BIT|MGA_TEX1_BIT)
#define TAG(x) x##_wgt0t1
#include "tnl_dd/t_dd_vbtmp.h"

#define IND (MGA_XYZW_BIT|MGA_RGBA_BIT|MGA_SPEC_BIT|MGA_TEX0_BIT)
#define TAG(x) x##_wgst0
#include "tnl_dd/t_dd_vbtmp.h"

#define IND (MGA_XYZW_BIT|MGA_RGBA_BIT|MGA_SPEC_BIT|MGA_TEX0_BIT|MGA_TEX1_BIT)
#define TAG(x) x##_wgst0t1
#include "tnl_dd/t_dd_vbtmp.h"

#define IND (MGA_XYZW_BIT|MGA_RGBA_BIT|MGA_FOG_BIT)
#define TAG(x) x##_wgf
#include "tnl_dd/t_dd_vbtmp.h"

#define IND (MGA_XYZW_BIT|MGA_RGBA_BIT|MGA_FOG_BIT|MGA_SPEC_BIT)
#define TAG(x) x##_wgfs
#include "tnl_dd/t_dd_vbtmp.h"

#define IND (MGA_XYZW_BIT|MGA_RGBA_BIT|MGA_FOG_BIT|MGA_TEX0_BIT)
#define TAG(x) x##_wgft0
#include "tnl_dd/t_dd_vbtmp.h"

#define IND (MGA_XYZW_BIT|MGA_RGBA_BIT|MGA_FOG_BIT|MGA_TEX0_BIT|MGA_TEX1_BIT)
#define TAG(x) x##_wgft0t1
#include "tnl_dd/t_dd_vbtmp.h"

#define IND (MGA_XYZW_BIT|MGA_RGBA_BIT|MGA_FOG_BIT|MGA_SPEC_BIT|MGA_TEX0_BIT)
#define TAG(x) x##_wgfst0
#include "tnl_dd/t_dd_vbtmp.h"

#define IND (MGA_XYZW_BIT|MGA_RGBA_BIT|MGA_FOG_BIT|MGA_SPEC_BIT|MGA_TEX0_BIT|\
             MGA_TEX1_BIT)
#define TAG(x) x##_wgfst0t1
#include "tnl_dd/t_dd_vbtmp.h"

static void init_setup_tab( void )
{
   init_wg();
   init_wgs();
   init_wgt0();
   init_wgt0t1();
   init_wgst0();
   init_wgst0t1();
   init_wgf();
   init_wgfs();
   init_wgft0();
   init_wgft0t1();
   init_wgfst0();
   init_wgfst0t1();
}

void mgaEmitVertices( struct gl_context *ctx, GLuint start, GLuint end )
{
   mgaContextPtr mmesa = MGA_CONTEXT( ctx );
   const GLuint stride = mmesa->vertex_size * sizeof(GLuint);

   setup_tab[mmesa->setup_index].emit( ctx, start, end,
                                       mmesa->verts + start * stride, stride );
}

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
 * Select the WARP pipe for the enabled texture units.  The G200 pipes
 * without fog or specular set up fewer gradients per triangle (loop of
 * 135 words for TGZA against 158 for TGZSAF, docs/mga-200/WARP.md) with
 * the same vertex layout.  Alpha stays: blending toggles often and every
 * pipe change drains the engine (kernel mga_pipe_ready).
 */
void mgaChooseVertexState( struct gl_context *ctx )
{
   mgaContextPtr mmesa = MGA_CONTEXT( ctx );
   GLuint format = (ctx->Texture._EnabledCoordUnits & 0x3) == 0x3
      ? TEX1_VERTEX_FORMAT : TEX0_VERTEX_FORMAT;

   if (MGA_IS_G200(mmesa) && mmesa->setup_pipe_min) {
      format &= ~(MGA_S | MGA_F);
      if (_mesa_need_secondary_color(ctx))
         format |= MGA_S;
      if (ctx->Fog.Enabled)
         format |= MGA_F;
   }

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
   GLuint i, ind;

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

   /* The same layout from the template setup where it has one */
   ind = MGA_XYZW_BIT | MGA_RGBA_BIT;
   if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_COLOR1))
      ind |= MGA_SPEC_BIT;
   if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_FOG))
      ind |= MGA_FOG_BIT;
   for (i = 0; i < units; i++) {
      if (index_bitset & BITFIELD64_BIT(_TNL_ATTRIB_TEX(mmesa->tmu_source[i])))
         ind |= i ? MGA_TEX1_BIT : MGA_TEX0_BIT;
   }
   if (((ind & MGA_TEX1_BIT) && !(ind & MGA_TEX0_BIT)) ||
       !setup_tab[ind].emit || setup_tab[ind].vertex_size != mmesa->vertex_size)
      ind = 0;
   mmesa->setup_index = ind;

   if (!ind) {
      tnl->Driver.Render.Interp = _tnl_interp;
      tnl->Driver.Render.CopyPV = _tnl_copy_pv;
   } else if ((ctx->Light.Enabled && ctx->Light.Model.TwoSide) ||
              ctx->Polygon.FrontMode != GL_FILL ||
              ctx->Polygon.BackMode != GL_FILL) {
      tnl->Driver.Render.Interp = mga_interp_extras;
      tnl->Driver.Render.CopyPV = mga_copy_pv_extras;
   } else {
      tnl->Driver.Render.Interp = setup_tab[ind].interp;
      tnl->Driver.Render.CopyPV = setup_tab[ind].copy_pv;
   }
   return GL_TRUE;
}


void mgaInitVB( struct gl_context *ctx )
{
   mgaContextPtr mmesa = MGA_CONTEXT(ctx);
   static GLboolean firsttime = GL_TRUE;

   if (firsttime) {
      init_setup_tab();
      firsttime = GL_FALSE;
   }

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
