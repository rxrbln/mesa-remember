/*
 * Mesa 3-D graphics library
 * Version:  4.1
 *
 * Copyright (C) 1999-2002  Brian Paul   All Rights Reserved.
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
 * BRIAN PAUL BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN
 * AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/* Authors:
 *    Keith Whitwell <keith@tungstengraphics.com>
 *    Daniel Borca <dborca@users.sourceforge.net>
 */

/*
 * Vertices are built in the packet 3 data order: X, Y, ARGB, Z, then Wb
 * (1/w, or the fog value with fog coordinates), W0 (q0/w for projective
 * textures, 1/w when Wb holds the fog value), S0, T0, W1 and S1, T1.
 * A trailing 1/w is kept for software rasterization when no hardware
 * parameter holds it.
 */
#define HAVE_WB		(IND & TDFX_W_BIT)
#define HAVE_FOG	(IND & TDFX_FOGC_BIT)
#define HAVE_T0		(IND & TDFX_TEX0_BIT)
#define HAVE_T1		(IND & TDFX_TEX1_BIT)
#define HAVE_PTEX	(IND & TDFX_PTEX_BIT)
#define HAVE_W0		(HAVE_T0 && (HAVE_PTEX || HAVE_FOG))
#define HAVE_W1		(HAVE_T1 && HAVE_PTEX)
#define O_WB		0
#define O_W0		1
#define O_ST0		(!!HAVE_WB + !!HAVE_W0)
#define O_W1		(O_ST0 + 2)
#define O_ST1		(O_W1 + !!HAVE_W1)
#define O_END		(HAVE_T1 ? O_ST1 + 2 : HAVE_T0 ? O_ST0 + 2 : !!HAVE_WB)
#define O_RHW		(!HAVE_WB ? -1 : !HAVE_FOG ? O_WB : \
			 (HAVE_W0 && !HAVE_PTEX) ? O_W0 : O_END)
#define EXTRA_RHW	(HAVE_WB && O_RHW == O_END)

#define VIEWPORT_X(dst,x) dst = s[0]  * x + s[12]
#define VIEWPORT_Y(dst,y) dst = s[5]  * y + s[13]
#define VIEWPORT_Z(dst,z) dst = s[10] * z + s[14]


static void TAG(emit)( struct gl_context *ctx,
		       GLuint start, GLuint end,
		       void *dest )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
   struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
   const GLuint stride = O_END + EXTRA_RHW + 4;
   GLfloat (*tc0)[4] = NULL, (*tc1)[4] = NULL;
   GLfloat (*col)[4];
   GLuint tc0_stride = 0, tc1_stride = 0, col_stride, col_size;
   GLuint tc0_size = 0, tc1_size = 0;
   GLfloat (*proj)[4] = VB->NdcPtr->data;
   GLuint proj_stride = VB->NdcPtr->stride;
   GLfloat (*fog)[4] = NULL;
   GLuint fog_stride = 0;
   GLuint *dw = (GLuint *)dest;
   GLfloat u0scale = 0, v0scale = 0, u1scale = 0, v1scale = 0;
   const GLubyte *mask = VB->ClipMask;
   const GLfloat *s = fxMesa->hw_viewport;
   GLuint i;

   if (HAVE_T0) {
      const GLvector4f *t =
         VB->AttribPtr[_TNL_ATTRIB_TEX0 + fxMesa->tmu_source[0]];

      tc0 = t->data;
      tc0_stride = t->stride;
      tc0_size = t->size;
      u0scale = fxMesa->sScale0;
      v0scale = fxMesa->tScale0;
   }

   if (HAVE_T1) {
      const GLvector4f *t =
         VB->AttribPtr[_TNL_ATTRIB_TEX0 + fxMesa->tmu_source[1]];

      tc1 = t->data;
      tc1_stride = t->stride;
      tc1_size = t->size;
      u1scale = fxMesa->sScale1;
      v1scale = fxMesa->tScale1;
   }

   col = VB->AttribPtr[_TNL_ATTRIB_COLOR0]->data;
   col_stride = VB->AttribPtr[_TNL_ATTRIB_COLOR0]->stride;
   col_size = VB->AttribPtr[_TNL_ATTRIB_COLOR0]->size;

   if (HAVE_FOG) {
      fog = VB->AttribPtr[_TNL_ATTRIB_FOG]->data;
      fog_stride = VB->AttribPtr[_TNL_ATTRIB_FOG]->stride;
   }

   /* May have nonstandard strides */
   if (start) {
      proj = (GLfloat (*)[4])((GLubyte *)proj + start * proj_stride);
      STRIDE_4F(col, start * col_stride);
      if (HAVE_T0)
	 STRIDE_4F(tc0, start * tc0_stride);
      if (HAVE_T1)
	 STRIDE_4F(tc1, start * tc1_stride);
      if (HAVE_FOG)
	 STRIDE_4F(fog, start * fog_stride);
   }

   for (i = start; i < end; i++, dw += stride) {
      tdfxVertex *v = (tdfxVertex *)dw;
      GLfloat w = 1.0f;
      GLubyte c[4];

      if (mask[i] == 0) {
	 VIEWPORT_X(v->x, proj[0][0]);
	 VIEWPORT_Y(v->y, proj[0][1]);
	 VIEWPORT_Z(v->z, proj[0][2]);
	 w = proj[0][3];
      }
      proj = (GLfloat (*)[4])((GLubyte *)proj + proj_stride);

      UNCLAMPED_FLOAT_TO_UBYTE(c[0], col[0][0]);
      UNCLAMPED_FLOAT_TO_UBYTE(c[1], col[0][1]);
      UNCLAMPED_FLOAT_TO_UBYTE(c[2], col[0][2]);
      if (col_size == 4)
	 UNCLAMPED_FLOAT_TO_UBYTE(c[3], col[0][3]);
      else
	 c[3] = 255;
      v->argb = TDFX_PACK_ARGB(c[0], c[1], c[2], c[3]);
      STRIDE_4F(col, col_stride);

      if (HAVE_WB) {
	 if (HAVE_FOG) {
	    v->data[O_WB] = CLAMP(fog[0][0], 0.0f, 1.0f);
	    STRIDE_4F(fog, fog_stride);
	 } else {
	    v->data[O_WB] = w;
	 }
      }
      if (EXTRA_RHW)
	 v->data[O_END] = w;

      if (HAVE_T0) {
	 v->data[O_ST0] = tc0[0][0] * u0scale * w;
	 v->data[O_ST0 + 1] = tc0[0][1] * v0scale * w;
	 if (HAVE_W0)
	    v->data[O_W0] = (HAVE_PTEX && tc0_size == 4) ? tc0[0][3] * w : w;
	 STRIDE_4F(tc0, tc0_stride);
      }
      if (HAVE_T1) {
	 v->data[O_ST1] = tc1[0][0] * u1scale * w;
	 v->data[O_ST1 + 1] = tc1[0][1] * v1scale * w;
	 if (HAVE_W1)
	    v->data[O_W1] = tc1_size == 4 ? tc1[0][3] * w : w;
	 STRIDE_4F(tc1, tc1_stride);
      }
   }
}


static GLboolean TAG(check_tex_sizes)( struct gl_context *ctx )
{
   if (HAVE_PTEX)
      return GL_TRUE;

   /* the units providing ST0 and ST1, see tdfxChooseVertexState */
   if (HAVE_T0) {
      tdfxContextPtr fxMesa = TDFX_CONTEXT(ctx);
      struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
      const GLvector4f *t0 =
         VB->AttribPtr[_TNL_ATTRIB_TEX0 + fxMesa->tmu_source[0]];
      const GLvector4f *t1 =
         VB->AttribPtr[_TNL_ATTRIB_TEX0 + fxMesa->tmu_source[1]];

      if (t0 && t0->size == 4)
	 return GL_FALSE;
      if (HAVE_T1 && t1 && t1->size == 4)
	 return GL_FALSE;
   }

   return GL_TRUE;
}


static void TAG(interp)( struct gl_context *ctx,
			 GLfloat t,
			 GLuint edst, GLuint eout, GLuint ein,
			 GLboolean force_boundary )
{
   tdfxContextPtr fxMesa = TDFX_CONTEXT( ctx );
   struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
   const GLfloat *dstclip = VB->ClipPtr->data[edst];
   const GLfloat oow = (dstclip[3] == 0.0F) ? 1.0F : (1.0F / dstclip[3]);
   const GLfloat *s = fxMesa->hw_viewport;
   tdfxVertex *dst = TDFX_VERTEX(fxMesa, edst);
   const tdfxVertex *out = TDFX_VERTEX(fxMesa, eout);
   const tdfxVertex *in = TDFX_VERTEX(fxMesa, ein);
   const GLfloat wout = HAVE_WB ? oow / out->data[O_RHW] : 0.0f;
   const GLfloat win = HAVE_WB ? oow / in->data[O_RHW] : 0.0f;
   GLuint i;

   (void) force_boundary;

   VIEWPORT_X(dst->x, dstclip[0] * oow);
   VIEWPORT_Y(dst->y, dstclip[1] * oow);
   VIEWPORT_Z(dst->z, dstclip[2] * oow);

   dst->argb = 0;
   for (i = 0; i < 32; i += 8) {
      GLfloat f = LINTERP(t, UBYTE_TO_FLOAT((out->argb >> i) & 0xff),
			  UBYTE_TO_FLOAT((in->argb >> i) & 0xff));
      GLubyte c;

      UNCLAMPED_FLOAT_TO_UBYTE(c, f);
      dst->argb |= (GLuint) c << i;
   }

   if (HAVE_FOG)
      dst->data[O_WB] = LINTERP(t, out->data[O_WB], in->data[O_WB]);

   if (HAVE_T0) {
      INTERP_F(t, dst->data[O_ST0], out->data[O_ST0] * wout,
	       in->data[O_ST0] * win);
      INTERP_F(t, dst->data[O_ST0 + 1], out->data[O_ST0 + 1] * wout,
	       in->data[O_ST0 + 1] * win);
      if (HAVE_PTEX)
	 INTERP_F(t, dst->data[O_W0], out->data[O_W0] * wout,
		  in->data[O_W0] * win);
   }
   if (HAVE_T1) {
      INTERP_F(t, dst->data[O_ST1], out->data[O_ST1] * wout,
	       in->data[O_ST1] * win);
      INTERP_F(t, dst->data[O_ST1 + 1], out->data[O_ST1 + 1] * wout,
	       in->data[O_ST1 + 1] * win);
      if (HAVE_PTEX)
	 INTERP_F(t, dst->data[O_W1], out->data[O_W1] * wout,
		  in->data[O_W1] * win);
   }

   /* the 1/w copies are written last, they were read above */
   if (HAVE_WB) {
      dst->data[O_RHW] = oow;
      if (!HAVE_FOG)
	 dst->data[O_WB] = oow;
      if (HAVE_W0 && !HAVE_PTEX)
	 dst->data[O_W0] = oow;
   }
}


static void TAG(init)( void )
{
   struct tdfx_vertex_format *f = &setup_tab[IND].fmt;

   setup_tab[IND].emit = TAG(emit);
   setup_tab[IND].check_tex_sizes = TAG(check_tex_sizes);
   setup_tab[IND].interp = TAG(interp);
   setup_tab[IND].copy_pv = copy_pv;

   f->size = 4 + O_END;
   f->stride = f->size + EXTRA_RHW;
   f->pmask = SST_SETUP_RGB | SST_SETUP_A | SST_SETUP_Z |
	      (HAVE_WB ? SST_SETUP_Wfbi : 0) |
	      (HAVE_W0 ? SST_SETUP_W0 : 0) |
	      (HAVE_T0 ? SST_SETUP_ST0 : 0) |
	      (HAVE_W1 ? SST_SETUP_W1 : 0) |
	      (HAVE_T1 ? SST_SETUP_ST1 : 0);
   f->rhw = O_RHW;
   f->fog = HAVE_FOG ? O_WB : -1;
   f->w0 = HAVE_W0 ? O_W0 : -1;
   f->st0 = HAVE_T0 ? O_ST0 : -1;
   f->w1 = HAVE_W1 ? O_W1 : -1;
   f->st1 = HAVE_T1 ? O_ST1 : -1;
}


#undef HAVE_WB
#undef HAVE_FOG
#undef HAVE_T0
#undef HAVE_T1
#undef HAVE_PTEX
#undef HAVE_W0
#undef HAVE_W1
#undef O_WB
#undef O_W0
#undef O_ST0
#undef O_W1
#undef O_ST1
#undef O_END
#undef O_RHW
#undef EXTRA_RHW
#undef IND
#undef TAG
