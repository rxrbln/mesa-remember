/*
 * Copyright 2005  Felix Kuehling
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sub license,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NON-INFRINGEMENT. IN NO EVENT SHALL FELIX KUEHLING BE LIABLE FOR
 * ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF
 * CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
 * WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * Render unclipped vertex buffers as one indexed triangle list: the
 * vertices are sent once, strips, fans, quads and polygons become 16-bit
 * indices, also for indexed (Elts) vertex buffers.  8 dword vertices go
 * to a bus master vertex buffer (VTX_IDX), others inline (PRIM_IDX).
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "main/glheader.h"
#include "main/context.h"
#include "main/macros.h"
#include "main/mtypes.h"
#include "main/fbobject.h"
#include "main/samplerobj.h"
#include "util/u_endian.h"

#include "math/m_vector.h"
#include "math/m_xform.h"

#include "tnl/t_context.h"
#include "tnl/t_vertex.h"

#include "savagecontext.h"
#include "savagestate.h"
#include "savageioctl.h"

/* Indices of the triangles of one primitive, -1 if not a triangle type */
static int savage_prim_indices( GLenum mode, GLuint count )
{
   switch (mode) {
   case GL_TRIANGLES:
      return count / 3 * 3;
   case GL_TRIANGLE_STRIP:
   case GL_TRIANGLE_FAN:
   case GL_POLYGON:
      return count >= 3 ? (count - 2) * 3 : 0;
   case GL_QUADS:
      return count / 4 * 6;
   case GL_QUAD_STRIP:
      return count >= 4 ? (count / 2 - 1) * 6 : 0;
   default:
      return -1;
   }
}

/* The flat shading color comes from the last vertex of each triangle,
 * the GL provoking vertex, keeping the winding of the primitive.
 */
static uint16_t *savage_emit_prim_indices( uint16_t *idx, GLenum mode,
					   GLuint start, GLuint count,
					   const GLuint *elts )
{
#define I(x) (elts ? elts[start + (x)] : start + (x))
#define TRI(a, b, c) do { *idx++ = I(a); *idx++ = I(b); *idx++ = I(c); } while (0)
   GLuint i;

   switch (mode) {
   case GL_TRIANGLES:
      for (i = 0; i + 2 < count; i += 3)
	 TRI(i, i + 1, i + 2);
      break;
   case GL_TRIANGLE_STRIP:
      for (i = 0; i + 2 < count; i++) {
	 if (i & 1)
	    TRI(i + 1, i, i + 2);
	 else
	    TRI(i, i + 1, i + 2);
      }
      break;
   case GL_TRIANGLE_FAN:
      for (i = 1; i + 1 < count; i++)
	 TRI(0, i, i + 1);
      break;
   case GL_POLYGON:
      for (i = 1; i + 1 < count; i++)
	 TRI(i, i + 1, 0);
      break;
   case GL_QUADS:
      for (i = 0; i + 3 < count; i += 4) {
	 TRI(i, i + 1, i + 3);
	 TRI(i + 1, i + 2, i + 3);
      }
      break;
   case GL_QUAD_STRIP:
      for (i = 0; i + 3 < count; i += 2) {
	 TRI(i, i + 1, i + 3);
	 TRI(i + 2, i, i + 3);
      }
      break;
   }
   return idx;
#undef TRI
#undef I
}


/* Indices of all primitives of the vertex buffer, the last dword padded */
static void savage_emit_all_indices( const struct vertex_buffer *VB,
				     uint16_t *idx, GLuint nidx )
{
   GLuint i;

   for (i = 0 ; i < VB->PrimitiveCount ; i++) {
      if (VB->Primitive[i].count)
	 idx = savage_emit_prim_indices( idx, VB->Primitive[i].mode,
					 VB->Primitive[i].start,
					 VB->Primitive[i].count,
					 VB->Elts );
   }
   if (nidx & 1)
      *idx = 0;
}

/* The vertex completing triangle t on a strip of len indices, -1 if the
 * strip's last edge in its alternating orientation is not an edge of t
 */
static int savage_strip_third( const uint16_t *s, GLuint len,
			       const uint16_t *t )
{
   const GLuint p = len & 1 ? s[len - 1] : s[len - 2];
   const GLuint q = len & 1 ? s[len - 2] : s[len - 1];
   int i;

   for (i = 0; i < 3; i++) {
      if (t[i] == p && t[(i + 1) % 3] == q)
	 return t[(i + 2) % 3];
   }
   return -1;
}

/* Triangles from tri[3k] on continuing the fan of tri[3k] rotated by rot */
static GLuint savage_fan_len( const uint16_t *tri, GLuint ntri, GLuint k,
			      GLuint rot )
{
   const GLuint a = tri[3 * k + rot];
   GLuint last = tri[3 * k + (rot + 2) % 3], m, i;

   for (m = k + 1; m < ntri; m++) {
      const uint16_t *u = tri + 3 * m;

      for (i = 0; i < 3; i++) {
	 if (u[i] == a && u[(i + 1) % 3] == last)
	    break;
      }
      if (i == 3)
	 break;
      last = u[(i + 2) % 3];
   }
   return m - k;
}

/* Triangles from tri[3k] on continuing the strip of tri[3k] rotated by
 * rot, its indices written to s when not NULL */
static GLuint savage_strip_len( const uint16_t *tri, GLuint ntri, GLuint k,
				GLuint rot, uint16_t *s )
{
   const uint16_t *t = tri + 3 * k;
   uint16_t run[3];
   GLuint len = 3, m;
   int r;

   run[0] = t[rot];
   run[1] = t[(rot + 1) % 3];
   run[2] = t[(rot + 2) % 3];
   if (s)
      memcpy( s, run, sizeof(run) );
   for (m = k + 1; m < ntri; m++, len++) {
      /* only the last two indices and the parity decide */
      r = savage_strip_third( run + 3 - 2 - (len & 1), 2 + (len & 1),
			      tri + 3 * m );
      if (r < 0)
	 break;
      run[0] = run[1];
      run[1] = run[2];
      run[2] = r;
      if (s)
	 s[len] = r;
   }
   return m - k;
}

/*
 * The triangles of a list in order and with their windings as runs: a fan
 * or strip of two or more triangles each, single triangles gathered in
 * lists.  Returns the number of indices written to out, the run
 * descriptors to runs and their number to nruns.
 */
static GLuint savage_list_to_runs( const uint16_t *tri, GLuint n,
				   uint16_t *out, uint32_t *runs,
				   GLuint *nruns )
{
   const GLuint ntri = n / 3;
   GLuint k = 0, len = 0, nr = 0;

   while (k < ntri) {
      const uint16_t *t = tri + 3 * k;
      GLuint best = 1, type = SAVAGE_PRIM_TRILIST, rot = 0, j, m;

      for (j = 0; j < 3; j++) {
	 m = savage_fan_len( tri, ntri, k, j );
	 if (m > best) {
	    best = m;
	    type = SAVAGE_PRIM_TRIFAN;
	    rot = j;
	 }
	 m = savage_strip_len( tri, ntri, k, j, NULL );
	 if (m > best) {
	    best = m;
	    type = SAVAGE_PRIM_TRISTRIP;
	    rot = j;
	 }
      }

      if (type == SAVAGE_PRIM_TRIFAN) {
	 GLuint last = t[(rot + 2) % 3], i;

	 out[len++] = t[rot];
	 out[len++] = t[(rot + 1) % 3];
	 out[len++] = last;
	 for (m = k + 1; m < k + best; m++) {
	    const uint16_t *u = tri + 3 * m;

	    for (i = 0; u[i] != t[rot] || u[(i + 1) % 3] != last; i++)
	       ;
	    last = u[(i + 2) % 3];
	    out[len++] = last;
	 }
	 runs[nr++] = SAVAGE_RUN(type, best + 2);
      } else if (type == SAVAGE_PRIM_TRISTRIP) {
	 savage_strip_len( tri, ntri, k, rot, out + len );
	 len += best + 2;
	 runs[nr++] = SAVAGE_RUN(type, best + 2);
      } else {
	 if (!nr || SAVAGE_RUN_PRIM(runs[nr - 1]) != SAVAGE_PRIM_TRILIST)
	    runs[nr++] = SAVAGE_RUN(SAVAGE_PRIM_TRILIST, 0);
	 runs[nr - 1] += 3;
	 out[len++] = t[0];
	 out[len++] = t[1];
	 out[len++] = t[2];
      }
      k += best;
   }
   *nruns = nr;
   return len;
}

/* The engine fetches bus master vertices as little-endian dwords */
static void savage_emit_dma_vertices( struct gl_context *ctx, GLuint nverts,
				      GLubyte *dst )
{
#if UTIL_ARCH_BIG_ENDIAN
   const GLuint ndw = nverts * SAVAGE_VERTEX_DMA_DWORDS;
   uint32_t *tmp = malloc(ndw * 4), *d = (uint32_t *) dst;
   GLuint i;

   if (!tmp)
      return;
   _tnl_emit_vertices_to_buffer( ctx, 0, nverts, tmp );
   for (i = 0; i < ndw; i++)
      d[i] = __builtin_bswap32(tmp[i]);
   free(tmp);
#else
   _tnl_emit_vertices_to_buffer( ctx, 0, nverts, dst );
#endif
}


/**********************************************************************/
/*                          Render pipeline stage                     */
/**********************************************************************/

/*
 * Guard band: a vertex buffer clipped only by the side planes is drawn
 * whole, the scissor drops the pixels outside, when the clip rectangle
 * lies inside the viewport and the vertices stay within the margin around
 * the buffer.  The Savage4 rasterizes vertices up to 32768 pixels outside
 * like clipped geometry (measured); it still walks the parts outside, a
 * smaller margin draws the farthest triangles clipped instead.  The clip
 * test leaves clipped vertices unprojected.
 */
#define SAVAGE_GUARD_BAND	1024.0f

static GLboolean savage_guard_band( struct gl_context *ctx )
{
   savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
   struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
   const struct gl_viewport_attrib *vp = &ctx->ViewportArray[0];
   const GLfloat *m = imesa->ViewportMatrix.m;
   const GLfloat fbw = ctx->DrawBuffer->Width;
   const GLfloat fbh = ctx->DrawBuffer->Height;
   const GLvector4f *clip = VB->ClipPtr, *ndc = VB->NdcPtr;
   GLuint i;

   if (imesa->isS3D || (VB->ClipOrMask & ~(CLIP_RIGHT_BIT | CLIP_LEFT_BIT |
				   CLIP_TOP_BIT | CLIP_BOTTOM_BIT |
				   CLIP_CULL_BIT)) ||
       !_mesa_is_winsys_fbo(ctx->DrawBuffer) || VB->ClipPtr->size != 4 ||
       imesa->clip.x1 < vp->X || imesa->clip.x2 > vp->X + vp->Width ||
       imesa->clip.y1 < fbh - (vp->Y + vp->Height) ||
       imesa->clip.y2 > fbh - vp->Y)
      return GL_FALSE;

   for (i = 0; i < VB->Count; i++) {
      const GLfloat *c = (const GLfloat *)
	 ((const GLubyte *) clip->start + i * clip->stride);
      GLfloat x, y;

      if (!(VB->ClipMask[i] & ~CLIP_CULL_BIT))
	 continue;
      if (!(c[3] > 0.0f))
	 return GL_FALSE;
      x = m[0] * c[0] / c[3] + m[12];
      y = m[5] * c[1] / c[3] + m[13];
      if (!(x >= -SAVAGE_GUARD_BAND && x <= fbw + SAVAGE_GUARD_BAND) ||
	  !(y >= -SAVAGE_GUARD_BAND && y <= fbh + SAVAGE_GUARD_BAND))
	 return GL_FALSE;
   }

   for (i = 0; i < VB->Count; i++) {
      const GLfloat *c = (const GLfloat *)
	 ((const GLubyte *) clip->start + i * clip->stride);
      GLfloat *p = (GLfloat *) ((GLubyte *) ndc->start + i * ndc->stride);
      const GLfloat oow = 1.0f / c[3];

      if (!(VB->ClipMask[i] & ~CLIP_CULL_BIT))
	 continue;
      p[0] = c[0] * oow;
      p[1] = c[1] * oow;
      p[2] = c[2] * oow;
      p[3] = oow;
   }
   return GL_TRUE;
}

static GLboolean savage_run_render( struct gl_context *ctx,
				    struct tnl_pipeline_stage *stage )
{
   savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct vertex_buffer *VB = &tnl->vb;
   const GLboolean flat = ctx->Light.ShadeModel == GL_FLAT;
   GLuint i, nidx = 0, nverts, vsize, ndw, prim, nruns;
   uint16_t *idx;
   uint32_t *pkt, *runs;

   /* Don't handle clipping or vertex manipulations.
    */
   if (!imesa->enable_fastpath || imesa->RenderIndex != 0 ||
       imesa->Fallback ||
       ((VB->ClipOrMask & ~CLIP_CULL_BIT) && !savage_guard_band( ctx )) ||
       (flat && ctx->Light.ProvokingVertex != GL_LAST_VERTEX_CONVENTION))
      return GL_TRUE;

   for (i = 0 ; i < VB->PrimitiveCount ; i++) {
      int n;

      if (!VB->Primitive[i].count)
	 continue;
      n = savage_prim_indices(VB->Primitive[i].mode, VB->Primitive[i].count);
      if (n < 0)
	 return GL_TRUE;
      nidx += n;
   }
   if (!nidx)
      return GL_TRUE;

   tnl->Driver.Render.Start( ctx );
   /* Check RenderIndex again. The ptexHack is detected late in RenderStart.
    * Also check for ptex fallbacks detected late.
    */
   if (imesa->RenderIndex != 0 || imesa->Fallback != 0 ||
       imesa->vertex_size != imesa->HwVertexSize)
      return GL_TRUE;

   nverts = VB->Count;
   vsize = imesa->HwVertexSize;
   if (nverts > 0xffff)
      return GL_TRUE;

   /* Bus master vertices: written once, fetched by the engine */
   if (imesa->vertex_dma && vsize == SAVAGE_VERTEX_DMA_DWORDS &&
       5 + DIV_ROUND_UP(nidx, 2) <= SAVAGE_PKT_MAX_DWORDS &&
       nverts * 32 <= SAVAGE_VTX_BO_SIZE) {
      struct savage_bo *vbo;
      GLubyte *vmap;
      GLuint voff;

      tnl->Driver.Render.PrimitiveNotify( ctx, GL_TRIANGLES );
      FLUSH_BATCH( imesa );

      vmap = savageAllocVertexDMA( imesa, nverts * 32, &vbo, &voff );
      if (vmap) {
	 savage_emit_dma_vertices( ctx, nverts, vmap );

	 ndw = 5 + DIV_ROUND_UP(nidx, 2);
	 if (savageEmitHwState( imesa, ndw + 1 )) {
	    int bo = savage_cmdbuf_add_bo( &imesa->cmdbuf, vbo,
					   SAVAGE_SUBMIT_BO_READ, false );

	    pkt = bo < 0 ? NULL :
	       savage_cmdbuf_packet( &imesa->cmdbuf, SAVAGE_PKT_VTX_IDX, ndw );
	    if (pkt) {
	       pkt[0] = SAVAGE_PRIM(imesa->isS3D && flat ?
				    SAVAGE_PRIM_TRILIST_201 :
				    SAVAGE_PRIM_TRILIST, imesa->skip);
	       pkt[1] = bo;
	       pkt[2] = voff;
	       pkt[3] = nverts;
	       pkt[4] = nidx;
	       savage_emit_all_indices( VB, (uint16_t *) (pkt + 5), nidx );
	    }
	 }

	 tnl->Driver.Render.Finish( ctx );
	 return GL_FALSE;
      }
   }

   /* The kernel expands indices to vertices in the command stream: fans
    * and strips send one vertex per triangle instead of three.  They keep
    * the windings, not the last vertex of each triangle for flat shading.
    */
   prim = imesa->isS3D && flat ? SAVAGE_PRIM_TRILIST_201 : SAVAGE_PRIM_TRILIST;
   idx = NULL;
   runs = NULL;
   nruns = 0;
   if (!flat && imesa->savageScreen->prim_runs) {
      /* list, runs and their indices */
      const size_t size = (nidx + 1) * 2 * sizeof(uint16_t) +
			  (nidx / 3 + 1) * sizeof(uint32_t);

      if (size > imesa->strip_idx_size) {
	 void *p = realloc( imesa->strip_idx, size );

	 if (p) {
	    imesa->strip_idx = p;
	    imesa->strip_idx_size = size;
	 }
      }
      if (size <= imesa->strip_idx_size) {
	 uint16_t *list = imesa->strip_idx;

	 idx = list + nidx + 1;
	 runs = (uint32_t *) (idx + nidx + 1);
	 savage_emit_all_indices( VB, list, nidx );
	 nidx = savage_list_to_runs( list, nidx, idx, runs, &nruns );
      }
   }

   ndw = (runs ? 4 + nruns : 3) + nverts * vsize + DIV_ROUND_UP(nidx, 2);
   if (ndw > SAVAGE_PKT_MAX_DWORDS)
      return GL_TRUE;

   /* setup for hardware culling */
   tnl->Driver.Render.PrimitiveNotify( ctx, GL_TRIANGLES );
   FLUSH_BATCH( imesa );

   /* An empty scissor drops the primitives */
   if (savageEmitHwState( imesa, ndw + 1 )) {
      pkt = savage_cmdbuf_packet( &imesa->cmdbuf, runs ? SAVAGE_PKT_PRIM_RUNS :
				  SAVAGE_PKT_PRIM_IDX, ndw );
      if (pkt && runs) {
	 uint16_t *dst = (uint16_t *) (pkt + 4 + nverts * vsize + nruns);

	 pkt[0] = SAVAGE_PRIM(0, imesa->skip);
	 pkt[1] = nverts;
	 pkt[2] = nruns;
	 pkt[3] = nidx;
	 _tnl_emit_vertices_to_buffer( ctx, 0, nverts, pkt + 4 );
	 memcpy( pkt + 4 + nverts * vsize, runs, nruns * sizeof(*runs) );
	 memcpy( dst, idx, nidx * sizeof(*idx) );
	 if (nidx & 1)
	    dst[nidx] = 0;
      } else if (pkt) {
	 pkt[0] = SAVAGE_PRIM(prim, imesa->skip);
	 pkt[1] = nverts;
	 pkt[2] = nidx;
	 _tnl_emit_vertices_to_buffer( ctx, 0, nverts, pkt + 3 );
	 savage_emit_all_indices( VB, (uint16_t *) (pkt + 3 + nverts * vsize),
				  nidx );
      }
   }

   tnl->Driver.Render.Finish( ctx );

   return GL_FALSE;		/* finished the pipe */
}

struct tnl_pipeline_stage _savage_render_stage =
{
   "savage render",
   NULL,
   NULL,
   NULL,
   NULL,
   savage_run_render		/* run */
};


/**********************************************************************/
/*         Pipeline stage for texture coordinate normalization        */
/**********************************************************************/
struct texnorm_stage_data {
   GLboolean active;
   GLvector4f texcoord[MAX_TEXTURE_UNITS];
};

#define TEXNORM_STAGE_DATA(stage) ((struct texnorm_stage_data *)stage->privatePtr)

/* Repeat wrap modes of the coordinates of an enabled 1D/2D unit */
static void savage_texnorm_unit( struct gl_context *ctx, GLuint unit,
				 GLboolean *normalizeS, GLboolean *normalizeT )
{
   const struct gl_texture_object *texObj = ctx->Texture.Unit[unit]._Current;
   const struct gl_sampler_object *samp;

   *normalizeS = *normalizeT = GL_FALSE;
   if (!texObj ||
       (texObj->Target != GL_TEXTURE_1D && texObj->Target != GL_TEXTURE_2D))
      return;

   samp = _mesa_get_samplerobj(ctx, unit);
   *normalizeS = samp->Attrib.WrapS == GL_REPEAT;
   *normalizeT = texObj->Target == GL_TEXTURE_2D &&
      samp->Attrib.WrapT == GL_REPEAT;
}

static GLboolean run_texnorm_stage( struct gl_context *ctx,
				    struct tnl_pipeline_stage *stage )
{
   struct texnorm_stage_data *store = TEXNORM_STAGE_DATA(stage);
   savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct vertex_buffer *VB = &tnl->vb;
   GLuint i;

   if (imesa->Fallback || !store->active)
      return GL_TRUE;

   for (i = 0 ; i < ctx->Const.MaxTextureUnits ; i++) {
      GLboolean normalizeS, normalizeT;
      const GLboolean is2D = ctx->Texture.Unit[i]._Current &&
	 ctx->Texture.Unit[i]._Current->Target == GL_TEXTURE_2D;
      const GLfloat *in;
      GLint instride;
      GLfloat (*out)[4] = store->texcoord[i].data;
      GLint j;

      savage_texnorm_unit( ctx, i, &normalizeS, &normalizeT );

      /* Never try to normalize homogenous tex coords! */
      if (!(normalizeS || normalizeT) || !VB->Count ||
	  VB->AttribPtr[_TNL_ATTRIB_TEX0 + i]->size == 4)
	 continue;

      in = (GLfloat *)VB->AttribPtr[_TNL_ATTRIB_TEX0 + i]->data;
      instride = VB->AttribPtr[_TNL_ATTRIB_TEX0 + i]->stride;

      if (normalizeS && normalizeT) {
	 /* take first texcoords as rough estimate of mean value */
	 GLfloat correctionS = -floorf(in[0]+0.5f);
	 GLfloat correctionT = -floorf(in[1]+0.5f);
	 for (j = 0; j < (GLint) VB->Count; ++j) {
	    out[j][0] = in[0] + correctionS;
	    out[j][1] = in[1] + correctionT;
	    in = (GLfloat *)((GLubyte *)in + instride);
	 }
      } else if (normalizeS) {
	 /* take first texcoords as rough estimate of mean value */
	 GLfloat correctionS = -floorf(in[0]+0.5f);
	 if (is2D) {
	    for (j = 0; j < (GLint) VB->Count; ++j) {
	       out[j][0] = in[0] + correctionS;
	       out[j][1] = in[1];
	       in = (GLfloat *)((GLubyte *)in + instride);
	    }
	 } else {
	    for (j = 0; j < (GLint) VB->Count; ++j) {
	       out[j][0] = in[0] + correctionS;
	       in = (GLfloat *)((GLubyte *)in + instride);
	    }
	 }
      } else {
	 /* take first texcoords as rough estimate of mean value */
	 GLfloat correctionT = -floorf(in[1]+0.5f);
	 for (j = 0; j < (GLint) VB->Count; ++j) {
	    out[j][0] = in[0];
	    out[j][1] = in[1] + correctionT;
	    in = (GLfloat *)((GLubyte *)in + instride);
	 }
      }

      store->texcoord[i].size = VB->AttribPtr[_TNL_ATTRIB_TEX0 + i]->size;
      store->texcoord[i].count = VB->Count;
      VB->AttribPtr[_TNL_ATTRIB_TEX0 + i] = &store->texcoord[i];
   }

   return GL_TRUE;
}

/* Called the first time stage->run() is invoked.
 */
static GLboolean alloc_texnorm_data( struct gl_context *ctx,
				     struct tnl_pipeline_stage *stage )
{
   struct vertex_buffer *VB = &TNL_CONTEXT(ctx)->vb;
   struct texnorm_stage_data *store;
   GLuint i;

   stage->privatePtr = calloc(1, sizeof(*store));
   store = TEXNORM_STAGE_DATA(stage);
   if (!store)
      return GL_FALSE;

   for (i = 0 ; i < ctx->Const.MaxTextureUnits ; i++)
      _mesa_vector4f_alloc( &store->texcoord[i], 0, VB->Size, 32 );

   return GL_TRUE;
}

static void validate_texnorm( struct gl_context *ctx,
			      struct tnl_pipeline_stage *stage )
{
   struct texnorm_stage_data *store = TEXNORM_STAGE_DATA(stage);
   GLboolean active = GL_FALSE;
   GLuint i;

   for (i = 0 ; i < ctx->Const.MaxTextureUnits ; i++) {
      GLboolean normalizeS, normalizeT;

      savage_texnorm_unit( ctx, i, &normalizeS, &normalizeT );
      active |= normalizeS || normalizeT;
   }

   store->active = active;
}

static void free_texnorm_data( struct tnl_pipeline_stage *stage )
{
   struct texnorm_stage_data *store = TEXNORM_STAGE_DATA(stage);
   GLuint i;

   if (store) {
      for (i = 0 ; i < MAX_TEXTURE_UNITS ; i++)
	 if (store->texcoord[i].data)
	    _mesa_vector4f_free( &store->texcoord[i] );
      free( store );
      stage->privatePtr = NULL;
   }
}

struct tnl_pipeline_stage _savage_texnorm_stage =
{
   "savage texture coordinate normalization stage", /* name */
   NULL,				/* private data */
   alloc_texnorm_data,			/* run -- initially set to init */
   free_texnorm_data,			/* destructor */
   validate_texnorm,
   run_texnorm_stage
};
