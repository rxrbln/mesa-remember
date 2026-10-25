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

/* One strip of the list's triangles with their windings, runs joined by
 * zero area triangles.  Returns the strip length, 0 if not shorter.
 */
static GLuint savage_list_to_strip( const uint16_t *tri, GLuint n,
				    uint16_t *s )
{
   GLuint i, j, rot, len = 0;

   for (i = 0; i < n; i += 3) {
      const uint16_t *t = tri + i;
      int r = len ? savage_strip_third( s, len, t ) : -1;

      if (r >= 0) {
	 s[len++] = r;
	 continue;
      }

      /* A new run starts rotated so the next triangle continues it */
      rot = 0;
      for (j = 0; i + 3 < n && j < 3; j++) {
	 const uint16_t u[3] = { t[j], t[(j + 1) % 3], t[(j + 2) % 3] };

	 if (savage_strip_third( u, 3, t + 3 ) >= 0) {
	    rot = j;
	    break;
	 }
      }
      if (len) {
	 s[len] = s[len - 1];
	 len++;
	 s[len++] = t[rot];
	 if (len & 1)
	    s[len++] = t[rot];
      }
      s[len++] = t[rot];
      s[len++] = t[(rot + 1) % 3];
      s[len++] = t[(rot + 2) % 3];
   }
   return len < n ? len : 0;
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

static GLboolean savage_run_render( struct gl_context *ctx,
				    struct tnl_pipeline_stage *stage )
{
   savageContextPtr imesa = SAVAGE_CONTEXT(ctx);
   TNLcontext *tnl = TNL_CONTEXT(ctx);
   struct vertex_buffer *VB = &tnl->vb;
   const GLboolean flat = ctx->Light.ShadeModel == GL_FLAT;
   GLuint i, nidx = 0, nverts, vsize, ndw, prim;
   uint16_t *idx;
   uint32_t *pkt;

   /* Don't handle clipping or vertex manipulations.
    */
   if (!imesa->enable_fastpath || imesa->RenderIndex != 0 ||
       imesa->Fallback || (VB->ClipOrMask & ~CLIP_CULL_BIT) ||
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

   /* The kernel expands indices to vertices in the command stream, a
    * strip sends one vertex per triangle instead of three.  Strips keep
    * the windings, not the last vertex of each triangle for flat shading.
    */
   prim = imesa->isS3D && flat ? SAVAGE_PRIM_TRILIST_201 : SAVAGE_PRIM_TRILIST;
   idx = NULL;
   if (!flat) {
      GLuint size = nidx + 1 + 2 * nidx + 3;

      if (size > imesa->strip_idx_size) {
	 uint16_t *p = realloc( imesa->strip_idx, size * sizeof(*p) );

	 if (p) {
	    imesa->strip_idx = p;
	    imesa->strip_idx_size = size;
	 }
      }
      if (size <= imesa->strip_idx_size) {
	 GLuint nstrip;

	 idx = imesa->strip_idx;
	 savage_emit_all_indices( VB, idx, nidx );
	 nstrip = savage_list_to_strip( idx, nidx, idx + nidx + 1 );
	 if (nstrip) {
	    prim = SAVAGE_PRIM_TRISTRIP;
	    idx += nidx + 1;
	    nidx = nstrip;
	 }
      }
   }

   ndw = 3 + nverts * vsize + DIV_ROUND_UP(nidx, 2);
   if (ndw > SAVAGE_PKT_MAX_DWORDS)
      return GL_TRUE;

   /* setup for hardware culling */
   tnl->Driver.Render.PrimitiveNotify( ctx, GL_TRIANGLES );
   FLUSH_BATCH( imesa );

   /* An empty scissor drops the primitives */
   if (savageEmitHwState( imesa, ndw + 1 )) {
      pkt = savage_cmdbuf_packet( &imesa->cmdbuf, SAVAGE_PKT_PRIM_IDX, ndw );
      if (pkt) {
	 uint16_t *dst = (uint16_t *) (pkt + 3 + nverts * vsize);

	 pkt[0] = SAVAGE_PRIM(prim, imesa->skip);
	 pkt[1] = nverts;
	 pkt[2] = nidx;
	 _tnl_emit_vertices_to_buffer( ctx, 0, nverts, pkt + 3 );
	 if (idx) {
	    memcpy( dst, idx, nidx * sizeof(*idx) );
	    if (nidx & 1)
	       dst[nidx] = 0;
	 } else {
	    savage_emit_all_indices( VB, dst, nidx );
	 }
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
